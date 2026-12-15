#include <osnet.h>
#include <osmutex.h>
#include <stdlib.h>
#include "osspinlock.h"
#include "pmem.h"
#include "vmem.h"
#include "vblock.h"
#include "linux_types.h"
#include "logger.h"

int PBufAllocator::init(size_t bufsize, size_t bufcount)
{
    bsize = bufsize;
    nbufs = bufcount;
    bmp = Bitmap(nbufs);

    pmb = Pmem.acquire(bsize * nbufs);
    if(!pmb.valid)
    {
        klog("net: pbuf: pmb invalid\n");
        return -1;
    }
    vmb = vblock_alloc(vblock_size_for(pmb.length), false, true, false);
    if(!vmb.valid)
    {
        klog("net: pbuv: vmb invalid\n");
        return -1;
    }
    
    if(vmem_map(vmb, pmb) != 0)
    {
        klog("net: pbuf: vmem_map failed\n");
        return -1;
    }

    for(size_t i = 0; i < bufcount; i++)
    {
        bmp.SetBit(i);
    }

    klog("net: pbufs: %u of size %u at %p virt/%p phys\n",
        nbufs, bsize, (void *)vmb.base, (void *)pmb.base);
    return 0;
}

void *PBufAllocator::alloc()
{
    CriticalGuard cg(sl);

    auto bmp_id = bmp.FindFirstSet();
    if(bmp_id == -1)
        return nullptr;

    auto ret = vmb.base + bmp_id * bsize;

    bmp.ClearBit(bmp_id);
    nalloc++;
    cg.unlock();

    //klog("net: pbuf: alloc bit %u: %p\n", bmp_id, (void *)ret);
    return (char *)ret;
}

bool PBufAllocator::free(void *p)
{
    if((uintptr_t)p < vmb.base)
    {
        //klog("net: pbuf: invalid address passed to free (too low): %p vs %p\n", p,
        //    (void *)vmb.base);
        return false;
    }
    unsigned int cgid = ((uintptr_t)p - vmb.base) / bsize;
    if(cgid >= nbufs)
    {
        //klog("net: pbuf: invalid address passed to free (too high): %p (cgid=%u)\n", p, cgid);
        return false;
    }

    CriticalGuard cg(sl);
    if(!bmp.TestBit(cgid))
    {
        bmp.SetBit(cgid);
        nalloc--;
        return true;
    }
    else
    {
        klog("net: pbuf: double free\n");
        return false;
    }
}

size_t PBufAllocator::nfree()
{
    CriticalGuard cg(sl);
    return nbufs - nalloc;
}

constexpr const unsigned int npbufs = 4 * 1024 * 1024 / PBUF_SIZE;
constexpr const unsigned int nspbufs = PAGE_SIZE / SPBUF_SIZE;
constexpr const size_t nbufpools = NET_PBUF_POOL_COUNT;

static PBufAllocator ba[NET_PBUF_POOL_COUNT];
static PBufAllocator sba[NET_PBUF_POOL_COUNT];

int init_pbufs()
{
    for(auto i = 0u; i < NET_PBUF_POOL_COUNT; i++)
    {
        new (&ba[i]) PBufAllocator();
        new (&sba[i]) PBufAllocator();

        if(ba[i].init(PBUF_SIZE, npbufs) != 0)
        {
            klog("net: pbuf: ba.init() failed\n");
            return -1;
        }
        if(sba[i].init(SPBUF_SIZE, nspbufs) != 0)
        {
            klog("net: pbuf: sba.init() failed\n");
            return -1;
        }
    }
    return 0;
}

pbuf_t net_allocate_pbuf(size_t n, unsigned int pool, size_t offset)
{
    if(pool >= NET_PBUF_POOL_COUNT)
        return nullptr;

    auto ret = std::make_shared<PBuf>(n, pool, offset);
    if(!ret->Valid())
        return nullptr;
    else
        return ret;
}

PBuf::PBuf(size_t n, unsigned int pool, size_t offset)
{
    if(pool >= NET_PBUF_POOL_COUNT)
    {
        iptr = nullptr;
        return;
    }
    iptr = std::make_shared<PBufInternal>(n + offset + NET_SIZE_ETHERNET_FOOTER, pool);
    if(iptr)
    {
        off = offset;
        len = n;
    }
}

PBuf::PBufInternal::PBufInternal(size_t act_size, unsigned int pool)
{
    if(act_size <= SPBUF_SIZE)
    {
        auto ret = sba[pool].alloc();
        if(ret)
        {
            if((uintptr_t)ret & 0x3)
            {
                klog("ERROR: unaligned spbuf\n");
            }
            ptr = ret;
            total_len = SPBUF_SIZE;
            pba = &sba[pool];
            //klog("net: pbuf: allocate size %u @ %p: %p\n", act_size, this, ptr);
            return;
        }
    }
    if(act_size <= PBUF_SIZE)
    {
        auto ret = ba[pool].alloc();
        if(ret)
        {
            if((uintptr_t)ret & 0x3)
            {
                klog("ERROR: unaligned pbuf\n");
            }
            ptr = ret;
            total_len = PBUF_SIZE;
            pba = &ba[pool];
            //klog("net: pbuf: allocate size %u @ %p: %p\n", act_size, this, ptr);
            return;
        }
    }

    // fail to allocate
    klog("net: pbuf: fail to allocate size %u\n", act_size);
    ptr = nullptr;
}

PBuf::PBufInternal::~PBufInternal()
{
    if(ptr && pba)
    {
        [[maybe_unused]] auto fret = pba->free(ptr);
        //klog("net: pbuf: deallocate %p: %p: %s\n", this, ptr, fret ? "success" : "fail");
    }
}

size_t net_pbuf_nfree(unsigned int pool)
{
    return ba[pool].nfree();
}

bool PBuf::Valid() const
{
    return iptr && iptr->Valid();
}

bool PBuf::PBufInternal::Valid() const
{
    return ptr != nullptr;
}

size_t PBuf::GetSize()
{
    CriticalGuard cg(sl);
    return len;
}

void *PBuf::Ptr()
{
    CriticalGuard cg(sl);
    if(!iptr)
        return nullptr;
    return (void *)((uint8_t *)iptr->ptr + off);
}

char *PBuf::Ptr(size_t offset)
{
    return (char *)Ptr() + offset;
}

int PBuf::AdjustStart(ssize_t amount)
{
    CriticalGuard cg(sl);
    if(amount > 0)
    {
        // decrease the space at front i.e. move offset forward
        auto decr_amount = (size_t)amount;
        if(decr_amount > len)
        {
            decr_amount = len;
        }
        off += decr_amount;
        len -= decr_amount;

        return 0;
    }
    else
    {
        auto incr_amount = (size_t)(-amount);
        // increase the space at front, i.e. move offset backwards, increase len
        if(incr_amount > off)
        {
            klog("net: pbuf: adjust_start: add_remove_amount (-%u) too negative\n",
                incr_amount);
            return -1;
        }
        else
        {
            off -= incr_amount;
            len += incr_amount;
            //klog("net: buffer %p: new_front (off: %lu, len: %lu, tot_size: %lu)\n",
            //    cb, cb->off, cb->len, cb->tot_size);

            return 0;
        }
    }
}

int PBuf::SetSize(size_t new_size)
{
    CriticalGuard cg(sl);
    if(!iptr)
        return -1;

    if((off + new_size) > iptr->total_len)
    {
        // cannot allocate here.  TODO: reallocate and copy
        klog("net: pbuf: SetSize failed for new size %u\n", new_size);
        return -1;
    }
    else
    {
        len = new_size;
        return 0;
    }
}

void net_dump_pbuf(const std::string &intro, const pbuf_t buf)
{
    char dumpbuf[NET_MAX_PACKET_SIZE * 3 + 256];
    char *dbptr = dumpbuf;
    dbptr += sprintf(dbptr, "%s", intro.c_str());
    for(size_t i = 0u; i < buf->GetSize(); i++)
    {
        dbptr += sprintf(dbptr, "%02x ", *buf->Ptr(i));
    }
    klog("%s\n", dumpbuf);
}
