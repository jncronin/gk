#include "virtio.h"
#include "logger.h"
#include "vmem.h"
#include "gic.h"
#include "osnet.h"
#include <memory>

#define NUM_VIRTIOS     32U
#define MMIO_BASE       0x200000000ULL
#define IRQ_BASE        416

static volatile virtio_mmio_dev *mmios = (volatile virtio_mmio_dev *)(PMEM_TO_VMEM_DEVICE(MMIO_BASE));
static std::shared_ptr<VirtioDevice> vdevs[NUM_VIRTIOS] = { 0 };
extern std::shared_ptr<BlockDevice> sd_dev;

std::vector<std::shared_ptr<NetInterface>> virtio_ifs;

// as per https://docs.oasis-open.org/virtio/virtio/v1.1/virtio-v1.1.html

int init_virtio()
{
    for(unsigned int i = 0; i < NUM_VIRTIOS; i++)
    {
        if(mmios[i].magic != 0x74726976U)
        {
            continue;
        }
        if(mmios[i].version < 2)
        {
            continue;
        }
        if(mmios[i].deviceid == 0)
        {
            continue;
        }

        klog("virtio: idx: %u, found devtype: %u, vendorid: %x, maxqueue: %u, features:%x\n",
            i, mmios[i].deviceid, mmios[i].vendorid, mmios[i].queuenummax, mmios[i].devicefeatures);

        // perform init based upon dev type

        switch(mmios[i].deviceid)
        {
            case 1:
                {
                    auto netdev = std::make_shared<VirtioNetDevice>(i);
                    virtio_ifs.push_back(netdev);
                    vdevs[i] = netdev;
                }
                break;

            case 2:
                {
                    auto blkdev = std::make_shared<VirtioBlkDevice>(i);

                    // the first virtio_blk device is used as the sd card
                    if(!sd_dev)
                        sd_dev = blkdev;
                    vdevs[i] = blkdev;
                }
                break;
        }

        if(vdevs[i])
        {
            vdevs[i]->Reset();
        }
    }

    return 0;
}

static void virtio_irq_handler(exception_regs *, uint64_t, void *opaque)
{
    if(opaque)
    {
        ((VirtioDevice *)opaque)->Interrupt();
    }
}

VirtioDevice::VirtioDevice(unsigned int mmio_id)
{
    if(mmio_id >= NUM_VIRTIOS)
    {
        id = -1;
        d = nullptr;
    }
    else
    {
        id = (int)mmio_id;
        d = &mmios[mmio_id];
        m = MutexList.Create();

        gic_set_handler(IRQ_BASE + mmio_id, virtio_irq_handler, this);
        gic_set_target(IRQ_BASE + mmio_id, GIC_ENABLED_CORES);
    }
}

int VirtioDevice::Reset()
{
    return -1;
}

int VirtioDevice::Status()
{
    return -1;
}

std::string VirtioDevice::Name()
{
    return "unknown";
}

int VirtioDevice::Interrupt()
{
    //klog("virtio: blk: IRQ\n");

    auto stat = d->interruptstatus;

    if(stat & 0x1)
    {
        for(auto &dq : q)
        {
            while(true)
            {
                auto ur = dq.pop_used();
                if(!ur.avail)
                {
                    break;
                }
                //klog("virtio: blk: popped idx %u, len %u\n", idx, len);
                dq.assert_signal(ur.idx, ur.len);
            }
        }
    }

    d->interruptack = stat;
    DMB();

    return 0;
}

void VirtioDevice::EnableInterrupt(bool en)
{
    if(en)
    {
        gic_set_enable(IRQ_BASE + id);
    }
    else
    {
        gic_clear_enable(IRQ_BASE + id);
    }
}

int VirtioDevice::InitQueues(unsigned int nq)
{
    q.clear();
    for(auto i = 0u; i < nq; i++)
    {
        d->queuesel = i;

        VirtQueue vq(std::min((size_t)d->queuenummax, (size_t)2048U));
        if(!vq.paddr_avail())
            return -1;

        d->queuenum = vq.total_len();
        d->queuedesc = vq.paddr_descs();
        d->queuedriver = vq.paddr_avail();
        d->queuedevice = vq.paddr_used();
        d->queueready = 1;

        klog("virtio: virtqueue %d of length %u\n", i, vq.total_len());
        q.push_back(std::move(vq));
    }

    return (int)nq;
}

int VirtioDevice::NegotiateFeatures(const uint32_t *handled_features,
    size_t npages)
{
    for(size_t i = 0; i < npages; i++)
    {
        d->devicefeaturessel = i;
        d->driverfeaturessel = i;

        auto cur_act_features = d->devicefeatures & handled_features[i];
        d->driverfeatures = cur_act_features;

        act_features.push_back(cur_act_features);
    }

    return 0;
}
