#include "sd.h"
#include "usb_class.h"
#include "fs_provision.h"
#include "block_dev.h"
#include <cstring>

extern bool usb_israwsd;
extern std::shared_ptr<BlockDevice> root_dev;

uint64_t usb_msc_cb_get_num_blocks()
{
    auto size = usb_israwsd ? (uint64_t)(root_dev->block_count()) : fake_mbr_get_sector_count();
    return static_cast<uint64_t>(size);
}

uint32_t usb_msc_cb_get_block_size()
{
    return 512U;
}

bool usb_msc_cb_get_is_ready()
{
    return root_dev->ready();
}

int usb_msc_cb_write_data(uint32_t lba, size_t nbytes, const void *buf, size_t *nwritten)
{
    auto nsectors = nbytes / usb_msc_cb_get_block_size();
    if(lba == 0 && !usb_israwsd)
    {
        // handle fake mbr separately - silent fail
        nsectors = 1;

        if(nwritten) *nwritten = 512U;
        return 0;
    }

    auto ret = sd_transfer(lba, nsectors, (void *)buf, false);
    if(ret == 0)
    {
        if(nwritten) *nwritten = nsectors * usb_msc_cb_get_block_size();
    }
    return ret;
}

int usb_msc_cb_read_data(uint32_t lba, size_t nbytes, void *buf, size_t *nread)
{
    auto nsectors = nbytes / usb_msc_cb_get_block_size();
    if(lba == 0 && !usb_israwsd)
    {
        // handle fake mbr separately
        nsectors = 1;

        memcpy(buf, fake_mbr_get_mbr(), 512U);
        if(nread) *nread = 512U;
        return 0;
    }

    auto ret = sd_transfer(lba, nsectors, buf, true);
    if(ret == 0)
    {
        if(nread) *nread = nsectors * usb_msc_cb_get_block_size();
    }
    return ret;
}
