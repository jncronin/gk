#include "gic.h"
#include <cstdint>
#include "logger.h"
#include "gk_conf.h"
#include "scheduler.h"
#include "klog_buffer.h"
#include "gkos_boot_interface.h"

uint64_t iar_offset = 0x20;     // non-secure iar offset
uint64_t eoi_offset = 0x24;     // non-secure eoi offset

void gic_set_offsets(const gkos_boot_interface &gbi)
{
    switch(gbi.btype)
    {
        case gkos_boot_interface::board_type::QEMU:
            iar_offset = 0x0c;  // secure versions - QEMU does not support NS offsets
            eoi_offset = 0x10;
            break;

        default:
            iar_offset = 0x20;
            eoi_offset = 0x24;
            break;
    }
}

consteval uint32_t valid_cores()
{
    uint32_t v = 0;
    for(uint32_t i = 0U; i < GK_NUM_CORES; i++)
    {
        v |= 1UL << i;
    }
    return v;
}

static void *opaque_data[GK_MAX_IRQS] = { 0 };
static gic_irqhandler_t handlers[GK_MAX_IRQS] = { 0 };

void SDMMC1_IRQHandler();
void USB3DR_IRQHandler();
void LTDC_IRQHandler();

void gic_irq_handler(uint32_t iar, exception_regs *regs, uint64_t elr_el1)
{
    auto irq_no = iar & 0x3ff;
    bool do_switch = false;

    switch(irq_no)
    {
        case GIC_SGI_YIELD:
        case 30:
            klog("GIC: unfiltered task switch interrupt detected\n");
            break;

        case 155:
            SDMMC1_IRQHandler();
            break;

        case 190:
            LTDC_IRQHandler();
            break;

        case 259:
        case 260:
            USB3DR_IRQHandler();
            break;

        case 1022:
            return;

        default:
            if(handlers[irq_no])
            {
                auto hndl_addr = (uint64_t)(uintptr_t)handlers[irq_no];
                if(hndl_addr < 0xffffffff80000000)
                {
                    klog("GIC: invalid handler for irq %d: %p\n", irq_no, hndl_addr);
                    klogbuffer_purge_uart();
                }
                else
                {
                    handlers[irq_no](regs, elr_el1, opaque_data[irq_no]);
                }
            }
            else
                klog("GIC: spurious interrupt: %d, opaque: %p\n", irq_no, opaque_data[irq_no]);
            break;
    }

    // EOI
    *(volatile uint32_t *)(GIC_INTERFACE_BASE + eoi_offset) = iar;
    __asm__ volatile("dmb st\n" ::: "memory");

    if(do_switch)
    {
        __asm__ volatile("svc #1\n" ::: "memory");
    }
}

int gic_set_handler(unsigned int irq_no, gic_irqhandler_t handler, void *opaque)
{
    if(irq_no < 32 || irq_no >= GK_MAX_IRQS)
    {
        klog("gic: register_handler: invalid irq_no: %u\n", irq_no);
        return -1;
    }
    klog("gic: register_handler %d\n", irq_no);
    opaque_data[irq_no] = opaque;
    handlers[irq_no] = handler;
    return 0;
}

int gic_send_sgi(unsigned int sgi_no, int core_id)
{
    if(sgi_no >= 8)
        return -1;
    
    unsigned int filter = 0;
    unsigned int core_list = 0;
    if(core_id == GIC_TARGET_SELF)
    {
        filter = 2U;
    }
    else if(core_id == GIC_TARGET_ALL_BUT_SELF)
    {
        filter = 1U;
    }
    else if(core_id == GIC_TARGET_ALL)
    {
        filter = 0U;
        core_list = valid_cores();
    }
    else if(core_id < GK_NUM_CORES)
    {
        filter = 0U;
        core_list = 1U << core_id;
    }
    else
    {
        // invalid core_id
        return -1;
    }

    *(volatile uint32_t *)(GIC_DISTRIBUTOR_BASE + 0xf00) = sgi_no |
        (1U << 15) |
        (core_list << 16) |
        (filter << 24);

    return 0;
}

static void gic_set_bit(unsigned int irq_n, uintptr_t base);
static void gic_set_8bit(unsigned int irq_n, unsigned int val, uintptr_t base);
static void gic_set_2bit(unsigned int irq_n, unsigned int val, uintptr_t base);
static void gic_set_priority(unsigned int irq_n, unsigned int priority);
static void gic_set_cfg(unsigned int irq_n, unsigned int cfg);

int gic_set_enable(unsigned int irq_n)
{
    gic_set_bit(irq_n, GIC_DISTRIBUTOR_BASE + 0x100);
    return 0;
}

int gic_clear_enable(unsigned int irq_n)
{
    gic_set_bit(irq_n, GIC_DISTRIBUTOR_BASE + 0x180);
    return 0;
}

int gic_set_target(unsigned int irq_n, int cpu_id)
{
    unsigned int ucpu_id = (cpu_id == GIC_TARGET_SELF) ? (1U << GetCoreID()) : (unsigned int)cpu_id;

    gic_set_8bit(irq_n, ucpu_id & 0xfU, GIC_DISTRIBUTOR_BASE + 0x800);
    return 0;
}

[[maybe_unused]] void gic_set_priority(unsigned int irq_n, unsigned int priority)
{
    gic_set_8bit(irq_n, priority << 3, GIC_DISTRIBUTOR_BASE + 0x400);
}

[[maybe_unused]] void gic_set_cfg(unsigned int irq_n, unsigned int cfg)
{
    gic_set_2bit(irq_n, cfg & 0x3U, GIC_DISTRIBUTOR_BASE + 0xc00);
}

[[maybe_unused]] void gic_set_bit(unsigned int irq_n, uintptr_t base)
{
    auto dword = irq_n / 32;
    auto bit = irq_n % 32;
    *(volatile uint32_t *)(base + dword * 4) = 1UL << bit;
}

void gic_set_8bit(unsigned int irq_n, unsigned int val, uintptr_t base)
{
    auto dword = irq_n / 4;
    auto bit = (irq_n % 4) * 8;
    auto mask = 0xffU << bit;
    val <<= bit;

    *(volatile uint32_t *)(base + dword * 4) =
        (*(volatile uint32_t *)(base + dword * 4) & ~mask) | val;
}

void gic_set_2bit(unsigned int irq_n, unsigned int val, uintptr_t base)
{
    auto dword = irq_n / 16;
    auto bit = (irq_n % 16) * 2;
    auto mask = 0x3U << bit;
    val <<= bit;

    *(volatile uint32_t *)(base + dword * 4) =
        (*(volatile uint32_t *)(base + dword * 4) & ~mask) | val;
}

