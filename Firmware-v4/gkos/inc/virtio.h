#ifndef VIRTIO_H
#define VIRTIO_H

#include "pmem.h"
#include "block_dev.h"
#include "osmutex.h"
#include "sync_primitive_locks.h"
#include "bitmap.h"
#include "osnet.h"

#ifndef DMB
#define DMB() __asm__ volatile("dmb st\n" ::: "memory")
#endif
#ifndef DSB
#define DSB() __asm__ volatile("dsb sy\n" ::: "memory")
#endif

#define VIRTIO_STATUS_ACKNOWLEDGE           1
#define VIRTIO_STATUS_DRIVER                2
#define VIRTIO_STATUS_FAILED                128
#define VIRTIO_STATUS_FEATURES_OK           8
#define VIRTIO_STATUS_DRIVER_OK             4
#define VIRTIO_STATUS_DEVICE_NEEDS_RESET    64

// page 2 flags
#define VIRTIO_F_VERSION_1  (1U << 0)

struct virtio_mmio_dev
{
    uint32_t            magic;
    uint32_t            version;
    uint32_t            deviceid;
    uint32_t            vendorid;

    uint32_t            devicefeatures;
    uint32_t            devicefeaturessel;
    uint32_t            res1[2];

    uint32_t            driverfeatures;
    uint32_t            driverfeaturessel;
    uint32_t            res2[2];

    uint32_t            queuesel;
    uint32_t            queuenummax;
    uint32_t            queuenum;
    uint32_t            res3;

    uint32_t            res4;
    uint32_t            queueready;
    uint32_t            res5[2];

    uint32_t            queuenotify;
    uint32_t            res6[3];

    uint32_t            interruptstatus;
    uint32_t            interruptack;
    uint32_t            res7[2];

    uint32_t            status;
    uint32_t            res8[3];

    uint64_t            queuedesc;
    uint32_t            res9[2];

    uint64_t            queuedriver;
    uint32_t            res10[2];

    uint64_t            queuedevice;
    uint32_t            res11[2];

    uint32_t            res12[4];

    uint32_t            res13[4];

    uint32_t            res14[4];

    uint32_t            res15[4];

    uint32_t            res16[3];
    uint32_t            configgeneration;

    union
    {
        struct {
            uint8_t     mac[6];
            uint16_t    status;
            uint16_t    max_virtqueue_pairs;
            uint16_t    mtu;
        } __attribute__((packed)) virtio_net_config;

        struct {
            uint64_t    capacity;
            uint32_t    size_max;
            uint32_t    seg_max;
            struct virtio_blk_geometry {
                uint16_t    cylinders;
                uint8_t     heads;
                uint8_t     sectors;
            } __attribute__((packed)) geometry;
            uint32_t    blk_size;
            struct virtio_blk_topology {
                uint8_t     physical_block_exp;
                uint8_t     alignment_offset;
                uint16_t    min_io_size;
                uint32_t    opt_io_size;
            } __attribute__((packed)) topology;
            uint8_t     writeback;
            uint8_t     unused[3];
            uint32_t    max_discard_sectors;
            uint32_t    max_discard_seg;
            uint32_t    discard_sector_alignment;
            uint32_t    max_write_zeroes_sector;
            uint32_t    max_write_zeroes_seg;
            uint8_t     write_zeroes_may_unmap;
            uint8_t     unused1[3];
        } __attribute__((packed)) virtio_block_config;

        uint32_t        res_align[(65536 - 0x100) / 4];
    };
} __attribute__((packed));

static_assert(sizeof(virtio_mmio_dev) == 65536);

int init_virtio();

#define VIRTQ_DESC_F_NEXT       1
#define VIRTQ_DESC_F_WRITE      2
#define VIRTQ_DESC_F_INDIRECT   4

class VirtQueue
{
    public:
        struct used_ret
        {
            bool avail = false;
            uint32_t idx;
            uint32_t len;

            used_ret() = default;
            used_ret(uint32_t idx, uint32_t len);
        };
        using used_q_t = Queue<used_ret>;

    protected:
        Spinlock sl_desc, sl_used, sl_avail, sl_waits;

        PMemBlock pmb = InvalidPMemBlock();
        uintptr_t vaddr = 0;
        Bitmap<0> bmp;
        size_t nentries = 0;

        uintptr_t off_desc = 0;
        uintptr_t off_avail = 0;
        uintptr_t off_used = 0;

        uint16_t last_used_val = 0;

        std::unique_ptr<SimpleSignal*[]> wait_signals;
        std::unique_ptr<used_q_t*[]> wait_queues;

    public:        
        VirtQueue(size_t queue_entries);
        ~VirtQueue();

        VirtQueue(const VirtQueue &) = delete;
        VirtQueue(VirtQueue &&);

        uint64_t paddr_descs() const;
        uint64_t paddr_avail() const;
        uint64_t paddr_used() const;
        size_t total_len() const;

        int alloc_descs(unsigned int n, uint16_t *res);
        int free_descs(unsigned int n, const uint16_t *res);

        int set_desc(uint16_t idx, uint64_t addr, uint32_t len, uint16_t flags, uint16_t next = 0);
        int set_signal(uint16_t idx, SimpleSignal *ss);
        int set_queue(uint16_t idx, used_q_t *q);
        int assert_signal(uint16_t idx, uint32_t len = 0);
        int push_avail(uint16_t idx);
        int push_avail(const std::vector<uint16_t> &idxs);
        uint32_t used_flags();

        used_ret pop_used();
};

class VirtioDevice
{
    protected:
        PMutex m;

        volatile virtio_mmio_dev *d;
        int id;
        std::vector<VirtQueue> q;
        void EnableInterrupt(bool enable = true);

        int InitQueues(unsigned int nqueues = 1);

        bool is_ready = false;

        std::vector<uint32_t> act_features;
        int NegotiateFeatures(const uint32_t *handled_features,
            size_t npages);

    public:
        virtual int Reset();
        virtual int Status();
        virtual std::string Name();
        virtual int Interrupt();
        VirtQueue &GetQueue(unsigned int qno);

        VirtioDevice(unsigned int mmio_id);
};

class VirtioBlkDevice : public VirtioDevice,
    public BlockDevice
{
    protected:
        uint64_t capacity;
        unsigned int vblk_id;
        std::string vblk_name;
        bool ro = false;

        PMemBlock pmb_headers = InvalidPMemBlock(), pmb_results = InvalidPMemBlock();

    public:
        VirtioBlkDevice(unsigned int mmio_id);
        ~VirtioBlkDevice();
        int Reset();
        int Status();
        std::string Name();

        bool ready();
        std::string name();
        size_t block_size();
        size_t block_count();
        int transfer(size_t block_start, size_t block_count, void *mem_address, bool is_read);
};

class VirtioNetDevice : public VirtioDevice, public NetInterface
{
    protected:
        unsigned int vnet_id;
        std::string vnet_name;

        id_t recv_thread = 0, send_thread = 0;

        VirtQueue::used_q_t recv_q, send_complete_q;

        std::map<uint16_t, pbuf_t> recv_map;
        std::map<uint16_t, pbuf_t> send_map;

        int QueueRecvBuffer();

    public:
        int Reset();
        int Status();
        int Activate();

        int SendEthernetPacket(pbuf_t, const HwAddr &dest, uint16_t ethertype,
            bool release_buffer);
        std::string DeviceName() const;

        int RecvThread();
        int SendThread();

        VirtioNetDevice(unsigned int mmio_id);
};

#endif
