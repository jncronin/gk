#include "virtio.h"
#include "vmem.h"

/* Virtqueues occupy space in physical memory for 3 arrays:

    16 byte descriptors
    2 byte available indices
    8 byte used structure to return results

    Plus additional 4 bytes each for the available and used flags/next idx data

    If we allocate 1 page we can provide ~2520 entries.  Round down to 2048 for
        alignment purposes and to allow the index to wrap easily
*/

#define VQUEUE_ENTRIES  (2048U)
#define INDEX_MASK  (VQUEUE_ENTRIES - 1U)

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
    uint16_t        ring[VQUEUE_ENTRIES];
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
    vq_used_elem    ring[VQUEUE_ENTRIES];
} __attribute__((packed));

struct vq_mmio
{
    vq_desc         desc[VQUEUE_ENTRIES];
    vq_avail        avail;
    vq_used         used;
};

#define VQ_SIZE sizeof(vq_mmio)
#define VQ_SIZE_ALIGNED (((VQ_SIZE) + (PAGE_SIZE - 1)) & ~(PAGE_SIZE - 1))

VirtQueue::VirtQueue()
{
    pmb = Pmem.acquire(VQ_SIZE_ALIGNED);
    if(!pmb.valid)
        return;

    wait_signals = std::make_unique<SimpleSignal *[]>(VQUEUE_ENTRIES);
    if(!wait_signals)
    {
        Pmem.release(pmb);
        return;
    }

    bmp = Bitmap(VQUEUE_ENTRIES);
    for(auto i = 0u; i < VQUEUE_ENTRIES; i++)
    {
        bmp.SetBit(i);
    }

    vaddr = (void *)PMEM_TO_VMEM_DEVICE(pmb.base);

    auto m = (volatile vq_mmio *)vaddr;

    // zero in a way that is safe for Device nGnRnE memory
    for(auto i = 0u; i < VQUEUE_ENTRIES; i++)
    {
        m->desc[i].addr = 0;
        m->desc[i].flags = 0;
        m->desc[i].len = 0;
        m->desc[i].next = 0;

        m->avail.ring[i] = 0;

        m->used.ring[i].id = 0;
        m->used.ring[i].len = 0;
    }
    m->avail.flags = 0;
    m->avail.idx = 0;
    m->used.flags = 0;
    m->used.idx = 0;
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
    other.vaddr = nullptr;
    last_used_val = other.last_used_val;
    other.last_used_val = 0;
    wait_signals = std::move(other.wait_signals);
}

uint64_t VirtQueue::paddr_descs() const
{
    if(!pmb.valid)
        return 0;
    
    auto m = (volatile vq_mmio *)vaddr;
    return pmb.base + (uint8_t *)&m->desc[0] - (uint8_t *)m;
}

uint64_t VirtQueue::paddr_avail() const
{
    if(!pmb.valid)
        return 0;
    
    auto m = (volatile vq_mmio *)vaddr;
    return pmb.base + (uint8_t *)&m->avail - (uint8_t *)m;
}

uint64_t VirtQueue::paddr_used() const
{
    if(!pmb.valid)
        return 0;
    
    auto m = (volatile vq_mmio *)vaddr;
    return pmb.base + (uint8_t *)&m->used - (uint8_t *)m;
}

size_t VirtQueue::total_len() const
{
    return VQUEUE_ENTRIES;
}

int VirtQueue::alloc_descs(unsigned int n, uint16_t *res)
{
    bool success = true;

    // store all allocated descriptors somewhere, so we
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
    for(auto i = 0u; i < n; i++)
        bmp.SetBit(res[i]);
    return (int)n;
}

int VirtQueue::push_avail(uint16_t idx)
{
    if(!pmb.valid)
        return -1;
    
    auto m = (volatile vq_mmio *)vaddr;
    m->avail.ring[m->avail.idx] = idx;
    m->avail.idx = m->avail.idx + 1;
    if(m->avail.idx >= total_len())
        m->avail.idx = 0;

    return 0;
}

int VirtQueue::set_desc(uint16_t idx, uint64_t addr, uint32_t len, uint16_t flags, uint16_t next)
{
    if(!pmb.valid)
        return -1;
    
    auto m = (volatile vq_mmio *)vaddr;
    m->desc[idx].addr = addr;
    m->desc[idx].len = len;
    m->desc[idx].flags = flags;
    m->desc[idx].next = next;

    return 0;
}

int VirtQueue::set_signal(uint16_t idx, SimpleSignal *ss)
{
    if(!wait_signals)
        return -1;
    if(idx >= total_len())
        return -1;
    wait_signals[idx] = ss;
    return 0;
}

std::pair<ssize_t, uint32_t> VirtQueue::pop_used()
{
    if(!pmb.valid)
        return std::make_pair(-1, 0);
    
    auto m = (volatile vq_mmio *)vaddr;
    if(last_used_val == m->used.idx)
    {
        return std::make_pair(-1, 0);
    }
    auto ret_idx = last_used_val;
    last_used_val++;
    if(last_used_val >= total_len())
        last_used_val = 0;

    return std::make_pair((ssize_t)m->used.ring[ret_idx].id,
        (uint32_t)m->used.ring[ret_idx].len);
}

int VirtQueue::assert_signal(uint16_t idx)
{
    if(idx >= total_len())
        return -1;
    
    auto css = wait_signals[idx];
    if(css)
    {
        wait_signals[idx] = nullptr;
        css->Signal();
    }

    return 0;
}
