#include "virtio.h"
#include "vmem.h"
#include "linux_types.h"
#include "cpu.h"

/* Virtqueues occupy space in physical memory for 3 arrays:

    16 byte descriptors
    2 byte available indices
    8 byte used structure to return results

    Plus additional 4 bytes each for the available and used flags/next idx data

    If we allocate 1 page we can provide ~2520 entries.  Round down to 2048 for
        alignment purposes and to allow the index to wrap easily
*/

struct vq_desc
{
    uint64_t        addr;
    uint32_t        len;
    uint16_t        flags;
    uint16_t        next;
} __attribute__((packed));

struct vq_avail
{
    uint16_t        flags;
    uint16_t        idx;
    uint16_t        ring[];
} __attribute__((packed));

struct vq_used_elem
{
    uint32_t        id;
    uint32_t        len;
} __attribute__((packed));

struct vq_used
{
    uint16_t        flags;
    uint16_t        idx;
    vq_used_elem    ring[];
} __attribute__((packed));

VirtQueue::VirtQueue(size_t _nentries)
{
    nentries = _nentries;
    off_desc = 0;

    off_avail = ALIGN(off_desc + nentries * sizeof(vq_desc), CACHE_LINE_SIZE);
    off_used = ALIGN(off_avail + sizeof(vq_avail) + nentries * sizeof(uint16_t), CACHE_LINE_SIZE);
    auto sz_req = ALIGN(off_used + sizeof(vq_used) + nentries * sizeof(vq_used_elem), CACHE_LINE_SIZE);

    pmb = Pmem.acquire(PAGE_ALIGN(sz_req));
    if(!pmb.valid)
        return;

    wait_signals = std::make_unique<SimpleSignal *[]>(nentries);
    wait_queues = std::make_unique<used_q_t *[]>(nentries);
    if(!wait_signals || !wait_queues)
    {
        Pmem.release(pmb);
        return;
    }

    bmp = Bitmap(nentries);
    for(auto i = 0u; i < nentries; i++)
    {
        bmp.SetBit(i);
    }

    vaddr = PMEM_TO_VMEM_DEVICE(pmb.base);

    auto descs = (volatile vq_desc *)(vaddr + off_desc);
    auto avail = (volatile vq_avail *)(vaddr + off_avail);
    auto used = (volatile vq_used *)(vaddr + off_used);

    // zero in a way that is safe for Device nGnRnE memory
    for(auto i = 0u; i < nentries; i++)
    {
        descs[i].addr = 0;
        descs[i].flags = 0;
        descs[i].len = 0;
        descs[i].next = 0;

        avail->ring[i] = 0;

        used->ring[i].id = 0;
        used->ring[i].len = 0;
    }
    avail->flags = 0;
    avail->idx = 0;
    used->flags = 0;
    used->idx = 0;
}

VirtQueue::~VirtQueue()
{
    if(pmb.valid)
    {
        Pmem.release(pmb);
    }
}

VirtQueue::VirtQueue(VirtQueue &&other)
{
    pmb = other.pmb;
    other.pmb = InvalidPMemBlock();
    bmp = other.bmp;
    other.bmp = Bitmap();
    vaddr = other.vaddr;
    other.vaddr = 0;
    last_used_val = other.last_used_val;
    other.last_used_val = 0;
    wait_signals = std::move(other.wait_signals);
    wait_queues = std::move(other.wait_queues);
    nentries = other.nentries;
    other.nentries = 0;
    off_avail = other.off_avail;
    off_used = other.off_used;
    off_desc = other.off_desc;
    other.off_avail = 0;
    other.off_desc = 0;
    other.off_used = 0;
}

uint64_t VirtQueue::paddr_descs() const
{
    if(!pmb.valid)
        return 0;
    
    return pmb.base + off_desc;
}

uint64_t VirtQueue::paddr_avail() const
{
    if(!pmb.valid)
        return 0;

    return pmb.base + off_avail;
}

uint64_t VirtQueue::paddr_used() const
{
    if(!pmb.valid)
        return 0;
    
    return pmb.base + off_used;
}

size_t VirtQueue::total_len() const
{
    return nentries;
}

int VirtQueue::alloc_descs(unsigned int n, uint16_t *res)
{
    CriticalGuard cg(sl_desc);
    bool success = true;

    // store all allocated descriptors somewhere (the out *res argument), so we
    //  can free them afterwards if one failed
    for(auto i = 0u; i < n; i++)
    {
        auto cret = success ? bmp.FindFirstSet() : -1;
        res[i] = (cret >= 0) ? (uint16_t)cret : 0xffffu;
        if(cret < 0)
            success = false;
        else
            bmp.ClearBit(cret);
    }

    if(!success)
    {
        for(auto i = 0u; i < n; i++)
        {
            if(res[i] != 0xffffu)
            {
                bmp.SetBit(res[i]);
            }
        }
        return -1;
    }
    else
    {
        return (int)n;
    }
}

int VirtQueue::free_descs(unsigned int n, const uint16_t *res)
{
    CriticalGuard cg(sl_desc);
    for(auto i = 0u; i < n; i++)
        bmp.SetBit(res[i]);
    return (int)n;
}

uint32_t VirtQueue::used_flags()
{
    CriticalGuard cg(sl_used);
    auto used = (volatile vq_used *)(vaddr + off_used);
    return used->flags;
}

int VirtQueue::push_avail(uint16_t idx)
{
    CriticalGuard cg(sl_avail);
    if(!pmb.valid)
        return -1;
    
    auto avail = (volatile vq_avail *)(vaddr + off_avail);

    avail->ring[avail->idx % nentries] = idx;
    uint16_t next_idx = avail->idx + 1U;
    avail->idx = next_idx;  // don't wrap avail on queue size, it wraps on uint16_t size instead

    return 0;
}

int VirtQueue::push_avail(const std::vector<uint16_t> &idxs)
{
    CriticalGuard cg(sl_avail);
    if(!pmb.valid)
        return -1;
    
    auto avail = (volatile vq_avail *)(vaddr + off_avail);

    auto cur_idx = avail->idx;
    for(const auto idx : idxs)
    {
        avail->ring[cur_idx % nentries] = idx;
        cur_idx++;
    }
    avail->idx = cur_idx;  // don't wrap avail on queue size, it wraps on uint16_t size instead

    return 0;
}

int VirtQueue::set_desc(uint16_t idx, uint64_t addr, uint32_t len, uint16_t flags, uint16_t next)
{
    if(!pmb.valid)
        return -1;
    
    auto descs = (volatile vq_desc *)(vaddr + off_desc);

    descs[idx].addr = addr;
    descs[idx].len = len;
    descs[idx].flags = flags;
    descs[idx].next = next;

    return 0;
}

int VirtQueue::set_signal(uint16_t idx, SimpleSignal *ss)
{
    CriticalGuard cs(sl_waits);
    if(!wait_signals)
        return -1;
    if(idx >= total_len())
        return -1;
    wait_signals[idx] = ss;
    return 0;
}

int VirtQueue::set_queue(uint16_t idx, used_q_t *q)
{
    CriticalGuard cs(sl_waits);
    if(!wait_signals)
        return -1;
    if(idx >= total_len())
        return -1;
    wait_queues[idx] = q;
    return 0;
}

VirtQueue::used_ret VirtQueue::pop_used()
{
    CriticalGuard cg(sl_used);
    if(!pmb.valid)
        return used_ret();
    
    auto used = (volatile vq_used *)(vaddr + off_used);

    if(last_used_val == used->idx)
    {
        return used_ret();
    }
    //klog("virtio: queue: pop last_used: %u -> used: %u\n", last_used_val, used->idx);
    auto ret_idx = last_used_val;
    last_used_val++;

    return used_ret(used->ring[ret_idx % nentries].id,
        used->ring[ret_idx % nentries].len);
}

VirtQueue::used_ret::used_ret(uint32_t _idx, uint32_t _len) : avail(true), idx(_idx), len(_len) {}

int VirtQueue::assert_signal(uint16_t idx, uint32_t len)
{
    CriticalGuard cg(sl_waits);
    if(idx >= total_len())
        return -1;
    
    auto css = wait_signals[idx];
    if(css)
    {
        wait_signals[idx] = nullptr;
        css->Signal();
    }

    auto cq = wait_queues[idx];
    if(cq)
    {
        wait_queues[idx] = nullptr;
        used_ret ur(idx, len);
        cq->Push(ur);
    }

    return 0;
}
