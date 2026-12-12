#include "virtio.h"
#include "vmem.h"
#include "cache.h"

static std::atomic_uint next_vnet_id = 0;

// page 1 flags
#define VIRTIO_NET_F_CSUM  (1U << 0)
#define VIRTIO_NET_F_GUEST_CSUM  (1U << 1)
#define VIRTIO_NET_F_CTRL_GUEST_OFFLOADS  (1U << 2)
#define VIRTIO_NET_F_MTU (1U << 3)
#define VIRTIO_NET_F_MAC  (1U << 5)
#define VIRTIO_NET_F_GUEST_TSO4  (1U << 7)
#define VIRTIO_NET_F_GUEST_TSO6  (1U << 8)
#define VIRTIO_NET_F_GUEST_ECN  (1U << 9)
#define VIRTIO_NET_F_GUEST_UFO  (1U << 10)
#define VIRTIO_NET_F_HOST_TSO4  (1U << 11)
#define VIRTIO_NET_F_HOST_TSO6  (1U << 12)
#define VIRTIO_NET_F_HOST_ECN  (1U << 13)
#define VIRTIO_NET_F_HOST_UFO  (1U << 14)
#define VIRTIO_NET_F_MRG_RXBUF  (1U << 15)
#define VIRTIO_NET_F_STATUS  (1U << 16)
#define VIRTIO_NET_F_CTRL_VQ  (1U << 17)
#define VIRTIO_NET_F_CTRL_RX  (1U << 18)
#define VIRTIO_NET_F_CTRL_VLAN  (1U << 19)
#define VIRTIO_NET_F_GUEST_ANNOUNCE (1U << 21)
#define VIRTIO_NET_F_MQ (1U << 22)
#define VIRTIO_NET_F_CTRL_MAC_ADDR (1U << 23)

// page 2
#define VIRTIO_NET_F_RSC_EXT (1U << 29)
#define VIRTIO_NET_F_STANDBY (1U << 30)

struct virtio_net_hdr { 
#define VIRTIO_NET_HDR_F_NEEDS_CSUM    1 
#define VIRTIO_NET_HDR_F_DATA_VALID    2 
#define VIRTIO_NET_HDR_F_RSC_INFO      4 
        uint8_t flags; 
#define VIRTIO_NET_HDR_GSO_NONE        0 
#define VIRTIO_NET_HDR_GSO_TCPV4       1 
#define VIRTIO_NET_HDR_GSO_UDP         3 
#define VIRTIO_NET_HDR_GSO_TCPV6       4 
#define VIRTIO_NET_HDR_GSO_ECN      0x80 
        uint8_t gso_type; 
        uint16_t hdr_len; 
        uint16_t gso_size; 
        uint16_t csum_start; 
        uint16_t csum_offset; 
        uint16_t num_buffers; 
} __attribute__((packed));

const constexpr uint32_t handled_features[] =
{
    VIRTIO_NET_F_MAC,
    VIRTIO_F_VERSION_1
};

VirtioNetDevice::VirtioNetDevice(unsigned int mmio_id) :
    VirtioDevice(mmio_id),
    recv_q(2048),
    send_complete_q(2048)
{
    vnet_id = next_vnet_id++;
    name = "vnet" + std::to_string(vnet_id);
}

int VirtioNetDevice::Status()
{
    if(!active)
        return -1;
    if(!connected)
        return 0;
    if(!has_ip)
        return 1;
    return 2;
}

int VirtioNetDevice::Reset()
{
    d->status = 0;
    DSB();

    d->status = VIRTIO_STATUS_ACKNOWLEDGE;
    d->status = VIRTIO_STATUS_DRIVER;

    // Negotiate features
    if(NegotiateFeatures(handled_features,
        sizeof(handled_features) / sizeof(handled_features)[0]) < 0)
    {
        klog("virtio: net: NegotiateFeatures failed\n");
        return -1;
    }

    d->status = VIRTIO_STATUS_FEATURES_OK;

    if(!(d->status & VIRTIO_STATUS_FEATURES_OK))
    {
        klog("virtio: net: device failed to honour features_ok\n");
        return -1;
    }

    // Init virtqueues.  1 for rx, 1 for tx
    if(InitQueues(2) != 2)
    {
        klog("virtio: net: failed to initialise virtqueues\n");
        return -1;
    }

    // Get MAC address if present
    if(act_features[0] & VIRTIO_NET_F_MAC)
    {
        hwaddr = HwAddr((const char *)d->virtio_net_config.mac);
    }
    else
    {
        uint32_t rnd_hwaddr[2];
        rnd_hwaddr[0] = rand();
        rnd_hwaddr[1] = rand();
        hwaddr = HwAddr((const char *)rnd_hwaddr);
    }

    // Report success
    klog("virtio: net: added one device with mac %s\n", hwaddr.ToString().c_str());

    is_ready = true;

    EnableInterrupt(true);
    d->status = VIRTIO_STATUS_DRIVER_OK;

    return 0;
}

std::string VirtioNetDevice::DeviceName() const
{
    return "virtio";
}

int VirtioNetDevice::SendEthernetPacket(pbuf_t buf, const HwAddr &dest, uint16_t ethertype,
            bool release_buffer)
{
    // Build ethernet frame, no footer needed
    net_ethernet_decorate_packet(buf, hwaddr, dest, ethertype, false);

    // Add virtio header
    buf->AdjustStart(-sizeof(virtio_net_hdr));
    auto hdr = reinterpret_cast<virtio_net_hdr *>(buf->Ptr());
    hdr->flags = 0;
    hdr->gso_type = VIRTIO_NET_HDR_GSO_NONE;
    hdr->hdr_len = 0;
    hdr->gso_size = 0;
    hdr->csum_start = 0;
    hdr->csum_offset = 0;
    hdr->num_buffers = 0;

    // Make sure the device can see the data
    CleanA35Cache((uintptr_t)buf->Ptr(), buf->GetSize(), CacheType_t::Data, true);

#ifdef DEBUG_NET
    klog("virtio: net: sending packet at %p virt, %p phys, len %zu\n",
        buf->Ptr(), vmem_vaddr_to_paddr_quick((uintptr_t)buf->Ptr()), buf->GetSize());
#endif

    // Get free descriptor and send to device, if able
    MutexGuard mg(*m);
    auto &tq = q[1];
    uint16_t desc;
    if(tq.alloc_descs(1, &desc) != 1)
    {
        klog("virtio: net: alloc_desc failed\n");
        if(release_buffer)
            net_deallocate_pbuf(buf);
        return -1;
    }

    tq.set_desc(desc, vmem_vaddr_to_paddr_quick((uintptr_t)buf->Ptr()),
        buf->GetSize(), 0);

    if(release_buffer)
    {
        // need to store a reference to this pbuf so we can release it
        // once the send is complete
        send_map[desc] = buf;
    }

    // regardless of whether to perform delayed deletion of the pbuf or not,
    // we still perform delayed deletion of the virtqueue desc
    tq.set_queue(desc, &send_complete_q);

    // update the avail buffer
    tq.push_avail(desc);

    // ping the device
    if(tq.used_flags() == 0)
    {
        d->queuenotify = 1;
    }
    DSB();

    return 0;
}

static void *net_recv_start(void *iface)
{
    auto vif = reinterpret_cast<VirtioNetDevice *>(iface);
    return (void *)(intptr_t)vif->RecvThread();
}

static void *net_send_start(void *iface)
{
    auto vif = reinterpret_cast<VirtioNetDevice *>(iface);
    return (void *)(intptr_t)vif->SendThread();
}

int VirtioNetDevice::Activate()
{
    auto ret = NetInterface::Activate();
    if(ret != 0)
        return ret;
    
    // spawn a handler thread for receive packets
    extern PProcess p_net;
    auto rthread = Thread::Create(vnet_name + "_recv", net_recv_start, this, true, GK_PRIORITY_HIGH,
        p_net);
    auto sthread = Thread::Create(vnet_name + "_send", net_send_start, this, true, GK_PRIORITY_HIGH,
        p_net);
    if(!rthread)
    {
        klog("virtio: net: recv_thread creation failed\n");
        return -1;
    }
    if(!sthread)
    {
        klog("virtio: net: send_thread creation failed\n");
        return -1;
    }
    recv_thread = rthread->id;
    send_thread = sthread->id;

    sched.Schedule(rthread);
    sched.Schedule(sthread);

    return 0;
}

int VirtioNetDevice::RecvThread()
{
    /* Queue a reasonable amount of receive buffers, then wait for signals */
    const size_t recv_buf_count = 8;
    while(true)
    {
        // we allocate pbufs on the stack here, so don't destroy the thread until they are saved
        ThreadDeletionPreventionGuard tdpg; 
        MutexGuard mg(*m);
        while(recv_map.size() < recv_buf_count)
        {
            std::vector<uint16_t> new_buffer_descs;
            auto n_to_allocate = recv_buf_count - recv_map.size();
            while(new_buffer_descs.size() < n_to_allocate)
            {
                auto navail = QueueRecvBuffer();
                if(navail < 0)
                    break;
                new_buffer_descs.push_back((uint16_t)navail);
            }

            if(new_buffer_descs.empty())
            {
                // try again after injected packets have been processed
                if(GetCurrentThreadForCore()->for_deletion)
                    return -1;
                Block(clock_cur() + kernel_time_from_ms(5));
            }
            else
            {
                auto &rq = q[0];
                rq.push_avail(new_buffer_descs);
                DSB();

                if(rq.used_flags() == 0)
                {
                    d->queuenotify = 0;
                }
                DSB();

                break;
            }
        }
        tdpg.~ThreadDeletionPreventionGuard();

        mg.unlock();

        VirtQueue::used_ret ur;
        if(recv_q.Pop(&ur))
        {
#if DEBUG_NET
            klog("virtio: net: packet received: %u, %u\n",
                ur.idx, ur.len);
#endif

            mg.relock();
            // release the virtqueue desc
            auto &rq = q[0];
            rq.free_descs(1, (const uint16_t *)&ur.idx);

            // process packet
            auto iter = recv_map.find((uint16_t)ur.idx);
            if(iter != recv_map.end())
            {
                // found a valid receive pbuf - process it
                auto pbuf = iter->second;

#if DEBUG_NET
                klog("virtio: net: packet pbuf %p virt, %p phys\n", pbuf->Ptr(),
                    vmem_vaddr_to_paddr_quick((uintptr_t)pbuf->Ptr()));
#endif

                InvalidateA35Cache((uintptr_t)pbuf->Ptr(), ur.len, CacheType_t::Data, true);
                
                pbuf->SetSize(ur.len);
                pbuf->AdjustStart(sizeof(virtio_net_hdr));
                net_inject_ethernet_packet(pbuf, this);
                recv_map.erase(iter);
            }
            else
            {
                klog("virtio: net: error - receive pbuf not found for desc %u\n", ur.idx);
            }
        }
    }
}

int VirtioNetDevice::QueueRecvBuffer()
{
    // allocate so that Ptr(0) is cache line aligned - this is so we can invalidate the
    //  data received from the device without affecting the pbuf header
    auto pbuf = net_allocate_pbuf(1526, NET_PBUF_POOL_READDATA,
        CACHE_LINE_SIZE - sizeof(PBuf));
    if(!pbuf)
    {
        return -1;
    }

    auto &rq = q[0];
    uint16_t desc;
    if(rq.alloc_descs(1, &desc) != 1)
    {
        klog("virtio: net: alloc_descs failed\n");
        return -1;
    }

    rq.set_desc(desc, vmem_vaddr_to_paddr_quick((uintptr_t)pbuf->Ptr()), pbuf->GetSize(),
        VIRTQ_DESC_F_WRITE, 0);

    rq.set_queue(desc, &recv_q);
    recv_map[desc] = pbuf;

    return (int)desc;
}

int VirtioNetDevice::SendThread()
{
    // this thread monitors send packet messages, and deletes them
    //  if appropriate
    while(true)
    {
        VirtQueue::used_ret ur;
        if(send_complete_q.Pop(&ur))
        {
#if DEBUG_NET
            klog("virtio: net: packet send completed: %u, %u\n", ur.idx, ur.len);
#endif

            MutexGuard mg(*m);
            auto iter = send_map.find((uint16_t)ur.idx);
            if(iter != send_map.end())
            {
#if DEBUG_NET
                klog("virtio: net: releasing pbuf %p\n", iter->second);
#endif
                net_deallocate_pbuf(iter->second);
                send_map.erase(iter);
            }

            auto &tq = q[1];
            tq.free_descs(1, (const uint16_t *)&ur.idx);
        }
    }
}