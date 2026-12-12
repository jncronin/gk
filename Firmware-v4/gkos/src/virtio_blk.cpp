#include "virtio.h"
#include <atomic>
#include "vmem.h"
#include "osspinlock.h"
#include "thread.h"
#include "clocks.h"
#include "kernel_time.h"

static std::atomic_uint next_vblk_id = 0;

#define VIRTIO_BLK_F_RO                 (1U << 5)

#define VIRTIO_BLK_T_IN                 0 
#define VIRTIO_BLK_T_OUT                1 
#define VIRTIO_BLK_T_FLUSH              4 
#define VIRTIO_BLK_T_DISCARD            11 
#define VIRTIO_BLK_T_WRITE_ZEROES       13

#define HANDLED_FEATURES        (VIRTIO_BLK_F_RO)

struct virtio_blk_mmio_header
{
    uint32_t            type;
    uint32_t            res;
    uint64_t            sector;
} __attribute__((packed));

VirtioBlkDevice::VirtioBlkDevice(unsigned int mmio_id) :
    VirtioDevice(mmio_id)
{ 
    vblk_id = next_vblk_id++;
    vblk_name = "vblk" + std::to_string(vblk_id);
}

int VirtioBlkDevice::Reset()
{
    d->status = 0;
    DSB();

    // we support these
    d->status = VIRTIO_STATUS_ACKNOWLEDGE;
    d->status = VIRTIO_STATUS_DRIVER;

    /* Negotiate features in page 0 */
    d->devicefeaturessel = 0;
    d->driverfeaturessel = 0;

    auto act_features = d->devicefeatures & HANDLED_FEATURES;
    if(act_features & VIRTIO_BLK_F_RO)
        ro = true;
    else
        ro = false;

    // For now, just handle the default
    d->driverfeatures = act_features;

    capacity = d->virtio_block_config.capacity;
    if(!capacity)
    {
        klog("virtio: blk: capacity is zero\n");
        return -1;
    }
    
    d->status = VIRTIO_STATUS_FEATURES_OK;

    if(!(d->status & VIRTIO_STATUS_FEATURES_OK))
    {
        klog("virtio: blk: device failed to honour features_ok\n");
        return -1;
    }

    // Init 1 virtqueue and associated header/footer structures
    if(InitQueues(1) < 0)
    {
        klog("virtio: blk: failed to initialise virtqueues\n");
        return -1;
    }

    if(!pmb_headers.valid)
        pmb_headers = Pmem.acquire(q[0].total_len() * 16);
    if(!pmb_results.valid)
        pmb_results = Pmem.acquire(q[0].total_len() * 4);   // only really needs 1, but use 4 for alignment purposes
    if(!pmb_headers.valid || !pmb_results.valid)
    {
        klog("virtio: blk: failed to allocate headers/results buffers\n");
        return -1;
    }

    // Report success
    klog("virtio: blk: added one device of %llu sectors (%llu bytes)\n",
        capacity, capacity * 512ULL);

    is_ready = true;

    // enable irq
    EnableInterrupt(true);

    d->status = VIRTIO_STATUS_DRIVER_OK;

    return 0;   
}

VirtioBlkDevice::~VirtioBlkDevice()
{
    if(pmb_headers.valid)
        Pmem.release(pmb_headers);
    if(pmb_results.valid)
        Pmem.release(pmb_results);
}

std::string VirtioBlkDevice::Name()
{
    return vblk_name;
}

std::string VirtioBlkDevice::name()
{
    return vblk_name;
}

int VirtioBlkDevice::Interrupt()
{
    //klog("virtio: blk: IRQ\n");

    auto stat = d->interruptstatus;

    if(stat & 0x1)
    {
        for(auto &dq : q)
        {
            while(true)
            {
                auto [ idx, len ] = dq.pop_used();
                if(idx < 0)
                {
                    break;
                }
                //klog("virtio: blk: popped idx %u, len %u\n", idx, len);
                dq.assert_signal(idx);
            }
        }
    }

    d->interruptack = stat;
    DMB();

    return 0;
}

bool VirtioBlkDevice::ready()
{
    return is_ready;
}

int VirtioBlkDevice::Status()
{
    return is_ready ? 0 : -1;
}

size_t VirtioBlkDevice::block_count()
{
    return capacity;
}

size_t VirtioBlkDevice::block_size()
{
    return 512U;
}

int VirtioBlkDevice::transfer(size_t block_start, size_t block_count, void *mem_address, bool is_read)
{
    MutexGuard mg(*m);
    if(!is_ready)
    {
        if(Reset() < 0)
        {
            return -1;
        }
    }

    //klog("virtio: blk: begin %s @ block %zu, count: %zu\n", is_read ? "read" : "write", block_start, block_count);

    ThreadDeletionPreventionGuard tdpg;

    if(!is_read && ro)
    {
        klog("virtio: blk: attemped write to read only device\n");
        return -1;
    }

    // allocate 3 descriptors
    auto &dq = q[0];
    uint16_t desc[3];
    if(dq.alloc_descs(3, desc) != 3)
    {
        klog("virtio: blk: alloc_descs failed\n");
        return -1;
    }
    //klog("virtio: blk: alloc desc %u, %u, %u\n", desc[0], desc[1], desc[2]);

    // populate the header first
    auto paddr_hdr = pmb_headers.base + desc[0] * sizeof(virtio_blk_mmio_header);
    auto paddr_res = pmb_results.base + desc[0] * 4;
    auto hdr = (volatile virtio_blk_mmio_header *)PMEM_TO_VMEM_DEVICE(paddr_hdr);

    hdr->type = is_read ? VIRTIO_BLK_T_IN : VIRTIO_BLK_T_OUT;
    hdr->sector = block_start;

    // then each individual descriptor
    dq.set_desc(desc[0], paddr_hdr, sizeof(virtio_blk_mmio_header), VIRTQ_DESC_F_NEXT, desc[1]);
    dq.set_desc(desc[1], (uint64_t)(uintptr_t)mem_address,
        block_count * 512ULL,
        VIRTQ_DESC_F_NEXT | (is_read ? VIRTQ_DESC_F_WRITE : 0), desc[2]);
    dq.set_desc(desc[2], paddr_res, 1, VIRTQ_DESC_F_WRITE);

    // set our wait object
    SimpleSignal ss;
    dq.set_signal(desc[0], &ss);

    // update the avail buffer (driver -> device) with the head of the desc chain
    dq.push_avail(desc[0]);
    DSB();

    // ping the device
    if(dq.used_flags() == 0)
    {
        d->queuenotify = 0;
    }
    DSB();

    mg.unlock();

    // wait for completion
    while(true) {
        auto wret = ss.Wait(SimpleSignal::Set, 0U, clock_cur() +
            kernel_time_from_ms(500));
        if(wret)
        {
            // extract the result code from desc[2]
            auto res = *(volatile uint8_t *)PMEM_TO_VMEM_DEVICE(paddr_res);

            //klog("virtio: blk: transfer complete.  res: %u\n", res);

            // free out descriptor chain
            dq.free_descs(3, desc);
            //klog("virtio: blk: free desc %u, %u, %u\n", desc[0], desc[1], desc[2]);

            return res;
        }
        else
        {
            // timeout
            klog("virtio: blk: timeout\n");
            is_ready = false;
            return -1;
        }
    }
}
