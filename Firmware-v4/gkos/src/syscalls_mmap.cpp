#include "syscalls_int.h"
#include "process.h"
#include "osspinlock.h"
#include "vmem.h"
#include "screen.h"
#include "drifile.h"

int syscall_mmapv4(size_t len, void **retaddr, int is_sync,
    int is_read, int is_write, int is_exec, int fd, int is_fixed, size_t foffset, int *_errno)
{
    ADDR_CHECK_STRUCT_W(retaddr);

    len = (len + (PAGE_SIZE - 1)) & ~(PAGE_SIZE - 1);
    if((uintptr_t)*retaddr & (PAGE_SIZE - 1))
    {
        *_errno = EINVAL;
        return -1;
    }
    if((fd >= 0) && (foffset & (PAGE_SIZE - 1)))
    {
        *_errno = EINVAL;
        return -1;
    }

    auto p = GetCurrentProcessForCore();
    // try allocating a vblock
    if(!p || !p->user_mem)
    {
        *_errno = EFAULT;
        return -1;
    }
    MutexGuard mg(p->user_mem->m);
    MemBlock pmb;

    // Whether to map memory that already exists directly
    bool map_direct = false;
    PMemBlock map_direct_pmem = InvalidPMemBlock();

    if(fd >= 0)
    {
        CriticalGuard cgf(p->open_files.sl);
        if(p->open_files.f.size() <= (size_t)fd)
        {
            *_errno = EBADF;
            return -1;
        }
        if(foffset & (VBLOCK_64k - 1))
        {
            *_errno = EINVAL;
            return -1;
        }
        if(!p->open_files.f[fd])
        {
            *_errno = EBADF;
            return -1;
        }

        if(p->open_files.f[fd]->GetType() == FileType::FT_DRI)
        {
            return dri_mmap(len, retaddr, is_sync, is_read, is_write, is_exec,
                (DRIFile &)p->open_files.f[fd], is_fixed, foffset, _errno);
        }
        else if(p->open_files.f[fd]->GetType() == FileType::FT_DMABuf)
        {
            map_direct = true;
            map_direct_pmem = ((DMABufFile *)p->open_files.f[fd].get())->GetMem();

            // for the rest of the mmap area, just zero out
            pmb = MemBlock::ZeroBackedReadWriteMemory((uintptr_t)*retaddr, len, true, is_exec != 0, 0,
                is_sync ? MT_NORMAL_WT : MT_NORMAL);
            pmb.pmem_is_shared = true;
        }
        else
        {
            /* Normal file with Read()/Write() methods */
            if(is_write)
            {
                pmb = MemBlock::FileBackedReadWriteMemory((uintptr_t)*retaddr, len, p->open_files.f[fd], foffset,
                    ~0, true, is_exec != 0);
            }
            else
            {
                pmb = MemBlock::FileBackedReadOnlyMemory((uintptr_t)*retaddr, len, p->open_files.f[fd], foffset,
                    ~0, true, is_exec != 0);
            }
        }
    }
    else if(fd < -1)
    {
        switch(fd)
        {
            case GK_MMAP_FD_OVERLAY_FB1:
            case GK_MMAP_FD_OVERLAY_FB2:
            case GK_MMAP_FD_OVERLAY_FB3:
                if(p->priv_overlay_fb)
                {
                    if(len < scr_layer_size_bytes)
                    {
                        klog("mmap: overlay screen buffer: size too small %llu vs %llu\n",
                            len, scr_layer_size_bytes);
                        return -1;
                    }

                    auto scr = -(fd - GK_MMAP_FD_OVERLAY_FB1);
                    auto bb = screen_get_buf(1, scr);
                    bb.is_shared = true;

                    map_direct = true;
                    map_direct_pmem = bb;

                    // for the rest of the mmap area, just zero out
                    pmb = MemBlock::ZeroBackedReadWriteMemory((uintptr_t)*retaddr, len, true, is_exec != 0, 0,
                        is_sync ? MT_NORMAL_WT : MT_NORMAL);
                    pmb.pmem_is_shared = true;

                    {
                        CriticalGuard cg(p->owned_pages.sl);
                        p->owned_pages.add(bb);
                    }
                }
                else
                {
                    klog("mmap: unauthorised request to access overlay screen buffer\n");
                    return -1;
                }
                break;

            default:
                klog("mmap: unknown fd: %d\n", fd);
                return -1;
        }
    }
    else
    {
        if(is_write)
        {
            pmb = MemBlock::ZeroBackedReadWriteMemory((uintptr_t)*retaddr, len, true, is_exec != 0, 0,
                is_sync ? MT_NORMAL_WT : MT_NORMAL);
        }
        else
        {
            pmb = MemBlock::ZeroBackedReadOnlyMemory((uintptr_t)*retaddr, len, true, is_exec != 0, 0,
                is_sync ? MT_NORMAL_WT : MT_NORMAL);
        }
    }

    VMemBlock vb = InvalidVMemBlock();
    if(*retaddr)
    {
        // try fixed alloc
        vb = p->user_mem->vblocks.AllocFixed(pmb);
    }
    if(!vb.valid)
    {
        if(is_fixed)
        {
            klog("mmap: fixed %x @ %p failed.  Current allocs:\n", len, *retaddr);
            p->user_mem->vblocks.Traverse([](MemBlock &mb) { klog("mmap: %p - %p\n", mb.b.base, mb.b.end()); return 0; });

            // fail if we don't deliver the exact block if MAP_FIXED specified
            // also fail if MAP_FIXED and *retaddr = 0 - cannot allocate 0
            *_errno = EEXIST;
            return -1;
        }
        // otherwise, try and allocate anywhere
        vb = p->user_mem->vblocks.AllocAny(pmb, false);
    }

    if(vb.valid)
    {
        *retaddr = (void *)vb.data_start();

#if DEBUG_MMAP
        klog("mmap: %p - %p R%s%s\n", (void *)vb.data_start(), (void *)vb.data_end(),
            vb.write ? "W" : "", vb.exec ? "X" : "");
#endif

        if(map_direct)
        {
#if DEBUG_MMAP
            klog("mmap: direct: %p paddr to %p vaddr, vb.size: %zu, pb.size: %zu\n",
                (void *)map_direct_pmem.base, (void *)vb.base,
                (size_t)vb.length, (size_t)map_direct_pmem.length);
#endif
            vmem_map(vb, map_direct_pmem, p->user_mem->ttbr0);
        }
        return 0;
    }
    else
    {
        *_errno = ENOMEM;
        return -1;
    }
}

int syscall_setprot(const void *addr, int is_read, int is_write, int is_exec, int *_errno)
{
    auto p = GetCurrentProcessForCore();
    if(!p || !p->user_mem)
    {
        *_errno = EFAULT;
        return -1;
    }

    // try allocating a vblock
    MutexGuard mg(p->user_mem->m);

    auto &reg = p->user_mem->vblocks.IsAllocated((uintptr_t)addr);
    if(reg.b.valid)
    {
        /* Because we do not allow to mprotect only part of a region, ensure that
            we only add permissions here */
        reg.b.write = reg.b.write || (is_write != 0);
        reg.b.exec = reg.b.exec || (is_exec != 0);

#if DEBUG_MMAP
        klog("setprot: %p set to R%s%s\n", addr, reg.b.write ? "W" : "", reg.b.exec ? "X" : "");
#endif
        return 0;
    }
    else
    {
        klog("setprot: address not mapped %p\n", addr);
        *_errno = ENOMEM;
        return -1;
    }
}

int syscall_memdealloc(size_t len, const void *addr, int *_errno)
{
    auto p = GetCurrentProcessForCore();
    if(!p || !p->user_mem)
    {
        *_errno = EFAULT;
        return -1;
    }
    MutexGuard mg(p->user_mem->m);

    auto mb = p->user_mem->vblocks.IsAllocated((uintptr_t)addr);
    if(mb.b.valid)
    {
        p->user_mem->vblocks.Dealloc(mb);
        /* Shared and DRM objects handle their own physical memory release */
        vmem_unmap(mb.b, p->user_mem->ttbr0, ~0ULL, mb.pmem_is_shared == false && mb.pmem_is_drm_object == false);
        return 0;
    }
    else
    {
        *_errno = EINVAL;
        return -1;
    }
}
