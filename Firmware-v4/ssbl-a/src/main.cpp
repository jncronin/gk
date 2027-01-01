#include <stm32mp2xx.h>
#include <cstring>

#include "pins.h"
#include "logger.h"
#include <cstdio>
#include "i2c_poll.h"
#include "pmic.h"
#include "ddr.h"
#include "gic.h"
#include "vmem.h"
#include "elf.h"
#include "gkos_boot_interface.h"
#include "elf_get_symbol.h"
#include "clocks.h"
#include "../../gkos/inc/gk_conf.h"

#define persistent ((volatile uint32_t *)0x46010100UL)

static const constexpr pin EV_BLUE      { GPIOJ, 7 };
static const constexpr pin EV_RED       { GPIOH, 4 };
static const constexpr pin EV_GREEN     { GPIOD, 8 };
static const constexpr pin EV_ORANGE    { GPIOJ, 6 };
static const constexpr pin GK_BTNLED_R  { GPIOJ, 6 };
static const constexpr pin GK_BTNLED_G  { GPIOK, 6 };
static const constexpr pin GK_BTNLED_B  { GPIOK, 3 };

class invertable_pin
{
    public:
        const pin *p = nullptr;
        bool invert = false;

        void set_as_output() { if(p) p->set_as_output(); }
        void set() { if(!p) return; if(invert) p->clear(); else p->set(); }
        void clear() { if(!p) return; if(invert) p->set(); else p->clear(); }
};

invertable_pin pin_R, pin_G, pin_B;

gkos_boot_interface gbi{};

// a stack to catch very early el1 exceptions
uint64_t el1_stack[128];

// data for AP
uintptr_t ap_entry = 0;
extern uintptr_t AP_Target;

void init_clocks();
void ap_main();

int main(uint32_t bootrom_val)
{
    // detect qemu
    if((RCC->IDR & 0x80000000u) != 0)
        gbi.btype = gkos_boot_interface::board_type::QEMU;
    else
        gbi.btype = (gkos_boot_interface::board_type)0;     // fill in later
    
    // Set up clocks for CPU1
    klog("SSBL: start\n");
    init_gic();
    init_clocks();
    
    /* We use certain ADC channels that can come from several pins.  To stop them being connected
        together internally (default pin mode is analog) we set them as input here */
    const constexpr pin analog_pins[] {
        { GPIOG, 4 },
        { GPIOH, 9 },
        { GPIOH, 10 },
        { GPIOC, 9 }
    };
    for(const auto &p : analog_pins)
        p.set_as_input();

    /* Only allow access to SRAMs for CA35.  We later (in gkos) give CM33 access to some */
    // Cannot access RISAB3/4 without the relevant SRAM being clocked
    RCC->SRAM1CFGR |= RCC_SRAM1CFGR_SRAM1EN;
    RCC->SRAM2CFGR |= RCC_SRAM2CFGR_SRAM2EN;
    __asm__ volatile("dsb sy\n" ::: "memory");
    
    for(auto risab : (RISAB_TypeDef *[]){ RISAB1, RISAB2, RISAB3, RISAB4, RISAB5, RISAB6 })
    {
        // Give privileged read/write access to CIDs 0,1
        for(unsigned int cid = 0; cid <= 6; cid++)
        {
            //klog("risab @ %p, cid %u\n", risab, cid);
            auto enable_val = (cid <= 2) ? 0xffffffffU : 0U;
            risab->CID[cid].PRIVCFGR = enable_val;
            risab->CID[cid].RDCFGR = enable_val;
            risab->CID[cid].WRCFGR = enable_val;
        }

        for(unsigned int page = 0; page < 32; page++)
        {
            // Secure accesses only
            risab->PGSECCFGR[page] = 0xffU;
            // Privileged accesses only
            risab->PGPRIVCFGR[page] = 0xffU;
            // CID filtering
            risab->PGCIDCFGR[page] = RISAB_PGCIDCFGR_CFEN;
        }
    }

    // get some details from STPMIC25
    if(gbi.btype != gkos_boot_interface::board_type::QEMU)
    {
        klog("SSBL: PMIC PRODUCT_ID: %08x, VERSION_SR: %08x\n",
            pmic_read_register(0), pmic_read_register(1));

        if(pmic_read_register(0) == 0x22)
        {
            pin_R = invertable_pin { &GK_BTNLED_R, false };
            pin_G = invertable_pin { &GK_BTNLED_G, false };
            pin_B = invertable_pin { &GK_BTNLED_B, false };
        }
        else
        {
            pin_R = invertable_pin { &EV_ORANGE, true };
            pin_G = invertable_pin { &EV_GREEN, true };
            pin_B = invertable_pin { &EV_BLUE, true };
        }
        pin_R.set_as_output();
        pin_G.set_as_output();
        pin_B.set_as_output();

        // start buck 7 if not already on
        pmic_vreg buck7 { pmic_vreg::Buck, 7, true, 3300, pmic_vreg::HP };
        pmic_set(buck7);
        
        pmic_dump_status();

        // Why did we just switch on?
        auto sw_on_reason = pmic_read_register(0x02);
        auto reset_sr = pmic_read_register(0x04);
        klog("SSBL: TURN_ON_SR: %02x, TURN_OFF_SR: %02x, RESTART_SR: %02x\n", sw_on_reason,
            pmic_read_register(0x03), reset_sr);
        klog("SSBL: PADS_PULL_CR: %02x, INT_SRC_R1: %02x\n",
            pmic_read_register(0x18), pmic_read_register(0x7c));

        if(sw_on_reason == 0x08 || sw_on_reason == 0x04 || reset_sr == 0x02)
        {
            // AUTO turn on by VIN going high or VBUS turn on - just switch off again
            // or reset by long press PONKEY - again just switch off
            klog("SSBL: auto turn on - shutting down\n");
            while(!(USART6->ISR & USART_ISR_TXFE));
            pmic_write_register(0x10, 0x81);
            while(true);
        }

        /* Set ponkey longpress delay to 3s */
        auto pkey_lkp_cr = pmic_read_register(0x12);
        pkey_lkp_cr = (pkey_lkp_cr & ~0xfu) | 0x2u;
        pmic_write_register(0x12, pkey_lkp_cr);

        // say hi if reset via CPU or via NRST
        if(reset_sr == 0x40 || reset_sr == 0x01)
        {
            pin_R.set();
            udelay(2000000);
            pin_R.clear();
        }

        // also say hi if reboot flag set
        if(persistent[0] & GK_REBOOTFLAG_DELAYBOOT)
        {
            pin_G.set();
            udelay(2000000);
            pin_G.clear();
        }
    }

    if(gbi.btype != gkos_boot_interface::board_type::QEMU)
        init_ddr();

    /* Give everything access to all of DDR, in privileged and unprivileged modes (still secure though) */
    RISAF4->REG[0].CFGR = 0;
    RISAF4->REG[0].STARTR = 0;
    RISAF4->REG[0].ENDR = (uint32_t)(ddr_get_size() - 1);
    RISAF4->REG[0].CIDCFGR = 0x00ff00ffU;
    RISAF4->REG[0].CFGR = 0x101;

    init_vmem();

    // load secure monitor into a paged EL3
    epoint el3_ept = nullptr;
    if(elf_load((const void *)0x60300000, &el3_ept, 1) != 0)
    {
        klog("elf: secure monitor failed to load\n");
        while(true);
    }

    // do we have an AP entry point?
    ap_entry = elf_get_symbol((const void *)0x60300000, "_ap_kstart");
    if(ap_entry)
    {
        klog("elf: AP entry point found at %llx\n", ap_entry);
    }

    gbi.ddr_start = pmem_get_cur_brk();
    gbi.ddr_end = 0x80000000ULL + ddr_get_size();

    void (*sm_ep)(const gkos_boot_interface *, uint64_t) =
        (void (*)(const gkos_boot_interface *, uint64_t))el3_ept;

    // bring AP online
    AP_Target = (uintptr_t)ap_main;
    
    // disable irqs/fiqs, enable paging
    __asm__ volatile (
        "msr daifset, #0x3\n"

        "mrs x0, S3_1_C15_C2_1\n"       // CPUECTRL_EL1
        "orr x0, x0, #(0x1 << 6)\n"     // SMPEN
        "msr S3_1_C15_C2_1, x0\n"

        "bl invcache\n"

        "isb\n"
        "tlbi alle3\n"
        "dsb ish\n"
        "isb\n"
        
        "mrs x0, sctlr_el3\n"
        "orr x0, x0, #(0x1 << 0)\n"     // M
        "orr x0, x0, #(0x1 << 2)\n"     // C
        "orr x0, x0, #(0x1 << 12)\n"    // I
        "msr sctlr_el3, x0\n"
    : : : "memory", "x0", "x1", "x2", "x3", "x4", "x5", "x6");

    sm_ep(&gbi, gkos_ssbl_magic);
    while(true);

    return 0;
}

void ap_main()
{
    if(!ap_entry)
    {
        klog("AP: no sm entry point found, halting AP\n");
        while(true)
        {
            __asm__ volatile("wfi \n" ::: "memory");
        }
    }

    void init_vmem_ap();
    init_vmem_ap();

    // disable irqs/fiqs, enable paging
    __asm__ volatile (
        "msr daifset, #0x3\n"

        "mrs x0, S3_1_C15_C2_1\n"       // CPUECTRL_EL1
        "orr x0, x0, #(0x1 << 6)\n"     // SMPEN
        "msr S3_1_C15_C2_1, x0\n"

        "bl invcache\n"

        "isb\n"
        "tlbi alle3\n"
        "dsb ish\n"
        "isb\n"
        
        "mrs x0, sctlr_el3\n"
        "orr x0, x0, #(0x1 << 0)\n"     // M
        "orr x0, x0, #(0x1 << 2)\n"     // C
        "orr x0, x0, #(0x1 << 12)\n"    // I
        "msr sctlr_el3, x0\n"
    : : : "memory", "x0", "x1", "x2", "x3", "x4", "x5", "x6");

    klog("AP: running sm entry point\n");
    auto sm_ap_ep = (void (*)(uint64_t))ap_entry;
    sm_ap_ep(gkos_ssbl_magic);
    while(true);
}
