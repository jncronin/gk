#include <ext4.h>
#include <ext4_mbr.h>
#include <ext4_blockdev.h>
#include <ext4_mkfs.h>

#include <cstring>
#include <cstdlib>

#include "scheduler.h"
#include "sd.h"
#include "osqueue.h"
#include "ext4_thread.h"
#include "cache.h"
#include "gk_conf.h"
#include "process.h"

#include "vblock.h"
#include "vmem.h"
#include "pmem.h"

#include "sdif.h"

#include "block_dev.h"

#include <sys/stat.h>
#include <_sys_dirent.h>

#define EXT4_DEBUG      0

// checks lwext remains in sync with our exported dir types
static_assert(EXT4_DE_UNKNOWN == DT_UNKNOWN);
static_assert(EXT4_DE_REG_FILE == DT_REG);
static_assert(EXT4_DE_DIR == DT_DIR);
static_assert(EXT4_DE_CHRDEV == DT_CHR);
static_assert(EXT4_DE_BLKDEV == DT_BLK);
static_assert(EXT4_DE_FIFO == DT_FIFO);
static_assert(EXT4_DE_SOCK == DT_SOCK);
static_assert(EXT4_DE_SYMLINK == DT_LNK);

extern char _sext4_data, _eext4_data;

static bool unmounted = true;

static unsigned int n_open_files = 0;

static int sd_open(struct ext4_blockdev *bdev);
static int sd_bread(struct ext4_blockdev *bdev, void *buf, uint64_t blk_id,
    uint32_t blk_cnt);
static int sd_bwrite(struct ext4_blockdev *bdev, const void *buf, uint64_t blk_id,
    uint32_t blk_cnt);
static int sd_close(struct ext4_blockdev *bdev);

// override the definition from lwext4 here
#define static __attribute__((aligned(64))) static
EXT4_BLOCKDEV_STATIC_INSTANCE(sd, 512, 0, sd_open, sd_bread, sd_bwrite, sd_close, nullptr, nullptr);
#undef static

extern std::shared_ptr<BlockDevice> ext_dev;

static Mutex m_ext4;

extern "C" void *ext4_user_buf_alloc(size_t n)
{
    return malloc(n);
}

extern "C" void ext4_user_buf_free(void *ptr, size_t n)
{
    free(ptr);
}

static int do_mount();

static int prepare_ext4()
{
    if(!ext_dev)
        return -1;

    sd.part_offset = 0;

    // now check for valid fs
    klog("ext4: registering partition %s\n", ext_dev->name().c_str());
    int r = ext4_device_register(&sd, "sd");
    if(r != EOK && r != EEXIST)
    {
        klog("ext4: register failed %d\n", r);
        return r;
    }

    return do_mount();
}

static int do_mount()
{
#if GK_EXT_READONLY
    const bool readonly = true;
#else
    const bool readonly = false;
#endif

    klog("ext4: mounting on / %s\n", readonly ? "RO" : "RW");

    int r = ext4_mount("sd", "/", readonly);
    if(r != EOK)
    {
        klog("ext4: mount failed %d\n", r);
        return r;
    }

    klog("ext4: mount complete\n");

#if !GK_EXT_READONLY
#if GK_EXT_USE_JOURNAL 
    r = ext4_recover("/");
    if(r != EOK)
    {
        klog("ext4: recover failed %d\n", r);
        return r;
    }

    r = ext4_journal_start("/");
    if(r != EOK)
    {
        klog("ext4: journal_start failed %d\n", r);
        return r;
    }
#endif
#endif

    // ensure we have appropriate directories
    ext4_dir_mk("/etc");
    ext4_dir_mk("/home");
    ext4_dir_mk("/home/user");
    ext4_dir_mk("/var");
    ext4_dir_mk("/var/log");

    unmounted = false;

    {
        klog("ext4: mounted /\n");
        return 0;
    }
}

static int check_mounted()
{
    extern bool usb_israwsd;
    if(usb_israwsd)
        return -1;
    if(unmounted)
    {
        if(prepare_ext4())
            return -1;
    }
    if(unmounted)
        return -1;
    else
        return 0;
}

static int gk_ext4_open_int(const char *pathname, int flags, int mode, PFile *fd, int nlinks, int *_errno)
{
    if(nlinks > 4)
    {
        klog("open: too many symlinks followed: %s\n", pathname);
        *_errno = EMLINK;
        return -1;
    }

    MutexGuard mg(m_ext4);
    if(check_mounted() != 0)
    {
        *_errno = ENOSYS;
        return -1;
    }

    // try and load in file system
    ext4_file f;
    ext4_dir d;

    // convert newlib flags to lwext4 flags
    bool is_opendir = (mode == S_IFDIR) && ((flags & O_ACCMODE) == O_RDONLY);

    auto extret = ext4_fopen2(&f, pathname, flags & ~O_NOFOLLOW);
    {
        if(extret == EOK)
        {
            if(is_opendir)
            {
#if EXT4_DEBUG
            klog("ext4: opendir(%s) - %s is not a dir\n", pathname);
#endif

                *_errno = ENOTDIR;
                return -1;
            }

            if(f.imode == EXT4_INODE_MODE_SOFTLINK && !(flags & O_NOFOLLOW))
            {
                // get and follow symlink
                constexpr size_t starget_size = 1024;
                auto symlink_target = new char[starget_size];
                size_t nsymlink;
                auto slink_err = ext4_fread(&f, symlink_target, starget_size, &nsymlink);
                ext4_fclose(&f);

                if(slink_err != EOK)
                {
                    klog("open: failed to read symlink from %s (%d)\n", pathname, slink_err);
                    *_errno = EFAULT;
                    return -1;
                }
                if(nsymlink >= starget_size)
                {
                    klog("open: symlink target too long\n");
                    *_errno = E2BIG;
                    return -1;
                }
                symlink_target[nsymlink] = 0;

                // follow it
                mg.unlock();
                klog("open: symlink %s targets %s\n", pathname, symlink_target);
                auto sret = gk_ext4_open_int(symlink_target, flags, mode, fd, nlinks + 1, _errno);
                delete[] symlink_target;
                return sret;
            }

            auto lwfile = std::make_shared<LwextFile>();
            lwfile->f = f;
            *fd = std::move(lwfile);    
#if EXT4_DEBUG
            klog("ext4: opened %s\n", pathname);
#endif
            n_open_files++;
            return 0;
        }
        else
        {
            if(extret == ENOENT)
            {
                // try and open as directory
                extret = ext4_dir_open(&d, pathname);
            }
            {
                if(extret == EOK)
                {
                    auto lwfile = std::make_shared<LwextFile>();
                    lwfile->d = d;
                    lwfile->is_dir = true;
                    *fd = std::move(lwfile);
#if EXT4_DEBUG
                    klog("ext4: opened %s as directory\n", pathname);
#endif
                    n_open_files++;
                    return 0;
                }
                else
                {
#if EXT4_DEBUG
                    {
                        klog("ext4_fopen: open(%s) failing with %d\n",
                            pathname, extret);
                    }
#endif

                    *_errno = extret;
                    return -1;
                }
            }
        }
    }
}

int gk_ext4_open(const char *pathname, int flags, int mode, PFile *fd, int *_errno)
{
    return gk_ext4_open_int(pathname, flags, mode, fd, 0, _errno);
}

int gk_ext4_read(ext4_file &e4f, char *buf, int nbytes, int *_errno)
{
    MutexGuard mg(m_ext4);
    if(check_mounted() != 0)
    {
        *_errno = ENOSYS;
        return -1;
    }

    size_t br;
    int extret;

#if EXT4_DEBUG
    {
        klog("ext4: read(%p, %d)\n", (uint32_t)(uintptr_t)buf,
            nbytes);
    }

#endif

    extret = ext4_fread(&e4f, buf, nbytes, &br);

    if(extret == EOK)
    {
        return static_cast<int>(br);
    }
    else
    {
        *_errno = extret;
        return -1;
    }
}

int gk_ext4_write(ext4_file &e4f, const char *buf, int nbytes, int *_errno)
{
    MutexGuard mg(m_ext4);
    if(check_mounted() != 0)
    {
        *_errno = ENOSYS;
        return -1;
    }

    size_t bw;
    int extret;

    extret = ext4_fwrite(&e4f, buf, nbytes, &bw);

    if(extret == EOK)
    {
        return static_cast<int>(bw);
    }
    else
    {
        *_errno = extret;
        return -1;
    }
}

struct timespec lwext_time_to_timespec(uint32_t t)
{
    timespec ret;
    ret.tv_nsec = 0;
    ret.tv_sec = t;
    return ret;
}

int gk_ext4_ftruncate(ext4_file &e4f, off_t length, int *_errno)
{
    MutexGuard mg(m_ext4);
    if(check_mounted() != 0)
    {
        *_errno = ENOSYS;
        return -1;
    }

    auto extret = ext4_ftruncate(&e4f, length);

    if(extret == EOK)
    {
        return 0;
    }
    else
    {
        *_errno = extret;
        return -1;
    }
}

int gk_ext4_fstat(ext4_file &e4f, ext4_dir &e4d, bool is_dir, struct stat *st, const char *pathname, int *_errno)
{
    MutexGuard mg(m_ext4);
    if(check_mounted() != 0)
    {
        *_errno = ENOSYS;
        return -1;
    }

    int extret;

    uint32_t t;
    auto fname = pathname;
    auto f = is_dir ? nullptr : &e4f;
    auto d = is_dir ? &e4d : nullptr;

    [[maybe_unused]] auto ino = f ? f->inode : d->f.inode;
    {
        if((extret = ext4_atime_get(fname, &t)) != EOK)
            goto _err;
        st->st_atim = lwext_time_to_timespec(t);

        if((extret = ext4_ctime_get(fname, &t)) != EOK)
            goto _err;
        st->st_ctim = lwext_time_to_timespec(t);

        if((extret = ext4_mtime_get(fname, &t)) != EOK)
            goto _err;
        st->st_mtim = lwext_time_to_timespec(t);

        st->st_dev = 0;
        st->st_ino = f ? f->inode : d->f.inode;
        st->st_mode = f ? _IFREG : _IFDIR;
        
        uint32_t mode;
        if((extret = ext4_mode_get(fname, &mode)) != EOK)
            goto _err;
        st->st_mode |= mode;
        st->st_nlink = 1;
        
        uint32_t uid;
        uint32_t gid;
        if((extret = ext4_owner_get(fname, &uid, &gid)) != EOK)
            goto _err;
        st->st_uid = static_cast<uid_t>(uid);
        st->st_gid = static_cast<gid_t>(gid);

        st->st_rdev = 0;
        st->st_size = f ? f->fsize : d->f.fsize;
        st->st_blksize = 512;
        st->st_blocks = f ? ((f->fsize + 511) / 512) : 0; // round up
    }

#if DEBUG_EXT
    {
        klog("fstat: %s: blksize: %d, blocks: %d, ino: %d, mode: %x, size: %d\n",
            pathname,
            st->st_blksize,
            st->st_blocks,
            st->st_ino,
            st->st_mode,
            st->st_size);
    }
#endif
    
    return 0;

_err:
    {
        klog("ext4_fstat: fstat(%s) failing\n", pathname);
    }
    *_errno = extret;
    return -1;
}

int gk_ext4_lseek(ext4_file &e4f, off_t offset, int whence, int *_errno)
{
    MutexGuard mg(m_ext4);
    if(check_mounted() != 0)
    {
        *_errno = ENOSYS;
        return -1;
    }

    auto f = &e4f;
    auto extret = ext4_fseek(f, offset, whence);

    if(extret == EOK)
    {
        return f->fpos;
    }
    else
    {
        *_errno = extret;
        return -1;
    }
}

int gk_ext4_close(ext4_file &e4f, int *_errno)
{
    MutexGuard mg(m_ext4);
    if(check_mounted() != 0)
    {
        *_errno = ENOSYS;
        return -1;
    }

    auto &f = e4f;
    auto extret = ext4_fclose(&f);
    if(extret == EOK)
    {
        n_open_files--;
        return 0;
    }
    else
    {
        *_errno = extret;
        return -1;
    }
}

int gk_ext4_mkdir(const char *pathname, int mode, int *_errno)
{
    MutexGuard mg(m_ext4);
    if(check_mounted() != 0)
    {
        *_errno = ENOSYS;
        return -1;
    }

    auto extret = ext4_dir_mk(pathname);
    if(extret == EOK)
    {
        return 0;
    }
    else
    {
        *_errno = extret;
        return -1;
    }
}

int gk_ext4_rmdir(const char *pathname, int *_errno)
{
    MutexGuard mg(m_ext4);
    if(check_mounted() != 0)
    {
        *_errno = ENOSYS;
        return -1;
    }

    auto extret = ext4_dir_rm(pathname);
    if(extret == EOK)
    {
        return 0;
    }
    else
    {
        *_errno = extret;
        return -1;
    }
}

int gk_ext4_readdir(ext4_dir &e4d, struct dirent *de, int *_errno)
{
    MutexGuard mg(m_ext4);
    if(check_mounted() != 0)
    {
        *_errno = ENOSYS;
        return -1;
    }

    auto extret = ext4_dir_entry_next(&e4d);
    if(extret == nullptr)
    {
        // 0 = end of stream without errno set
        return 0;
    }
    else
    {
        de->d_ino = extret->inode;
        de->d_off = 0;
        de->d_reclen = sizeof(dirent);
        de->d_type = extret->inode_type;
        strncpy(de->d_name, (const char *)extret->name, 255);
        de->d_name[255] = 0;
        return 1;
    }
}

int gk_ext4_unlink(const char *pathname, int *_errno)
{
    MutexGuard mg(m_ext4);
    if(check_mounted() != 0)
    {
        *_errno = ENOSYS;
        return -1;
    }

    auto extret = ext4_fremove(pathname);
    if(extret == EOK)
    {
        return 0;
    }
    else
    {
        *_errno = extret;
        return -1;
    }
}

int gk_ext4_link(const char *oldname, const char *newname, int *_errno)
{
    MutexGuard mg(m_ext4);
    if(check_mounted() != 0)
    {
        *_errno = ENOSYS;
        return -1;
    }

    auto extret = ext4_flink(oldname, newname);
    if(extret == EOK)
    {
        return 0;
    }
    else
    {
        *_errno = extret;
        return -1;
    }
}

unsigned int gk_ext4_nopenfiles()
{
    MutexGuard mg(m_ext4);
    return n_open_files;
}

int gk_ext4_symlink(const char *target, const char *path, int *_errno)
{
    MutexGuard mg(m_ext4);
    if(check_mounted() != 0)
    {
        *_errno = ENOSYS;
        return -1;
    }

    auto extret = ext4_fsymlink(target, path);
    if(extret == EOK)
    {
        return 0;
    }
    else
    {
        *_errno = extret;
        return -1;
    }
}

int gk_ext4_unmount(int *_errno)    
{
    MutexGuard mg(m_ext4);
    if(check_mounted() != 0)
    {
        *_errno = ENOSYS;
        return -1;
    }

    auto extret = ext4_umount("/");
    unmounted = true;
    if(extret == EOK)
    {
        return 0;
    }
    else
    {
        *_errno = extret;
        return -1;
    }
}

int sd_open(ext4_blockdev *bdev)
{
    extern bool usb_israwsd;
    if(usb_israwsd)
    {
        return ENXIO;
    }
    bdev->part_size = ext_dev->block_size() * ext_dev->block_count();
    bdev->bdif->ph_bcnt = ext_dev->block_count();

    return EOK;
}

int sd_bread(struct ext4_blockdev *bdev, void *buf, uint64_t blk_id,
    uint32_t blk_cnt)
{
    (void)bdev;
    if(!blk_cnt)
        return EOK;
    
#if EXT4_DEBUG >= 2
    {
        klog("sd_bread: %x, %u, %u\n", (uint32_t)(uintptr_t)buf,
            (uint32_t)blk_id, blk_cnt);
    }
#endif

    auto sdr = ext_dev->transfer(blk_id, blk_cnt, buf, true);
    if(sdr)
    {
        return EIO;
    }
    else
    {
        return EOK;
    }
}

int sd_bwrite(struct ext4_blockdev *bdev, const void *buf, uint64_t blk_id,
    uint32_t blk_cnt)
{
    (void)bdev;
    if(!blk_cnt)
        return EOK;

    auto sdr = ext_dev->transfer(blk_id, blk_cnt, (void *)buf, false);
    if(sdr)
    {
        return EIO;
    }
    else
    {
        return EOK;
    }
}

int sd_close(struct ext4_blockdev *bdev)
{
    (void)bdev;
    return EOK;
}
