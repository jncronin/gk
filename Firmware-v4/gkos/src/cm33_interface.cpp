#include <stm32mp2xx.h>
#include "vmem.h"
#include "gic.h"
#include "cm33_interface.h"
#include "cm33_data.h"
#include "pins.h"
#include <cstring>
#include "osqueue.h"
#include "process.h"
#include "supervisor.h"
#include "gk_conf.h"
#include "screen.h"
#include <cmath>

#define RISAF2_VMEM ((RISAF_TypeDef *)PMEM_TO_VMEM(RISAF2_BASE))
#define RAMCFG_VMEM ((RAMCFG_TypeDef *)PMEM_TO_VMEM(RAMCFG_BASE))
#define RCC_VMEM ((RCC_TypeDef *)PMEM_TO_VMEM(RCC_BASE))
#define RISAB1_VMEM ((RISAB_TypeDef *)PMEM_TO_VMEM(RISAB1_BASE))
#define RISAB2_VMEM ((RISAB_TypeDef *)PMEM_TO_VMEM(RISAB2_BASE))
#define RISAB3_VMEM ((RISAB_TypeDef *)PMEM_TO_VMEM(RISAB3_BASE))
#define RISAB4_VMEM ((RISAB_TypeDef *)PMEM_TO_VMEM(RISAB4_BASE))
#define RISAB5_VMEM ((RISAB_TypeDef *)PMEM_TO_VMEM(RISAB5_BASE))
#define RISC_VMEM ((RISC_TypeDef *)PMEM_TO_VMEM(RISC_BASE))
#define CA35SYSCFG_VMEM ((CA35SYSCFG_TypeDef *)PMEM_TO_VMEM(CA35SYSCFG_BASE))
#define EXTI1_VMEM ((EXTI_TypeDef *)PMEM_TO_VMEM(EXTI1_BASE))
#define PWR_VMEM ((PWR_TypeDef *)PMEM_TO_VMEM(PWR_BASE))
#define RAMCFG_SRAM1_VMEM ((RAMCFG_TypeDef *)PMEM_TO_VMEM(RAMCFG_SRAM1_BASE))
#define RAMCFG_SRAM2_VMEM ((RAMCFG_TypeDef *)PMEM_TO_VMEM(RAMCFG_SRAM2_BASE))

#define GPIOB_VMEM ((GPIO_TypeDef *)PMEM_TO_VMEM(GPIOB_BASE))
#define GPIOC_VMEM ((GPIO_TypeDef *)PMEM_TO_VMEM(GPIOC_BASE))
#define GPIOF_VMEM ((GPIO_TypeDef *)PMEM_TO_VMEM(GPIOF_BASE))
#define GPIOG_VMEM ((GPIO_TypeDef *)PMEM_TO_VMEM(GPIOG_BASE))
#define GPIOH_VMEM ((GPIO_TypeDef *)PMEM_TO_VMEM(GPIOH_BASE))
#define GPIOJ_VMEM ((GPIO_TypeDef *)PMEM_TO_VMEM(GPIOJ_BASE))

static volatile cm33_data_kernel *dk = (volatile cm33_data_kernel *)0xfffffd0030060000;
static SimpleSignal cm33_event;

extern WPProcess p_gksupervisor;

/* Store current log buffer */
static std::vector<char> cm33_log_buffer;

cm33_joy_calib input_joy_calib[4] =
{
    { .left = -32767, .right = 32767, .top = 32767, .bottom = -32767, .middle_x = 0, .middle_y = 0, .digital_dz = 12000, .analog_dz = 1000 },
    { .left = -32767, .right = 32767, .top = 32767, .bottom = -32767, .middle_x = 0, .middle_y = 0, .digital_dz = 12000, .analog_dz = 1000 },
    { .left = -32767, .right = 32767, .top = 32767, .bottom = -32767, .middle_x = 0, .middle_y = 0, .digital_dz = 12000, .analog_dz = 1000 },
    { .left = -32767, .right = 32767, .top = 32767, .bottom = -32767, .middle_x = 0, .middle_y = 0, .digital_dz = 0, .analog_dz = 0 },
};
static bool input_tilt_enable = false;
static bool input_touch_enable = false;
static bool input_left_stick_mouse = false;
static bool input_right_stick_mouse = false;
static bool input_tilt_stick_mouse = false;
static bool input_throttle_stick_mouse = false;
static int input_throttle_stick_ndetents = 0;
static bool input_left_stick_4way = false;
static bool input_right_stick_4way = false;
static bool input_tilt_stick_4way = false;

static FixedQueue<int, 8> q_oleden;
static FixedQueue<uint32_t, 64> q_oledbrightness;

static void cm33_irq(exception_regs *, uint64_t, void *);

static void sram_setup()
{
    // Enable SRAM1 and 2
    RCC_VMEM->SRAM1CFGR |= RCC_SRAM1CFGR_SRAM1EN;
    RCC_VMEM->SRAM2CFGR |= RCC_SRAM2CFGR_SRAM2EN;
    __asm__ volatile ("dsb sy\n" ::: "memory");

    // RISAB3 (SRAM1) and RISAB4 (SRAM2) each have 32 pages of 8 blocks each
    for(auto risab : { RISAB1_VMEM, RISAB2_VMEM, RISAB3_VMEM, RISAB4_VMEM
#if GK_CM33_ACCESS_RISAB5
        , RISAB5_VMEM
#endif
    })
    {
        for(unsigned int page = 0; page < 32; page++)
        {
            // Secure accesses only
            risab->PGSECCFGR[page] = 0xffU;
            // Privileged accesses only
            risab->PGPRIVCFGR[page] = 0xffU;
            // CID filtering
            risab->PGCIDCFGR[page] = RISAB_PGCIDCFGR_CFEN;
        }

        // Give unprivileged (SRAM1) or privileged (SRAM2) read/write access to CIDs 0,1,2
        //  RISAB5 (RETRAM) is read only if access is enabled
        for(unsigned int cid = 0; cid < 3; cid++)
        {
            risab->CID[cid].PRIVCFGR = (risab == RISAB3_VMEM) ? 0U : 0xffffffffU;
            risab->CID[cid].RDCFGR = 0xffffffffU;
            risab->CID[cid].WRCFGR = (risab == RISAB5_VMEM && cid == 2) ? 0U : 0xffffffffU;
        }
    }

    // Wipe SRAM1 and SRAM2
    RAMCFG_SRAM1_VMEM->ERKEYR = 0xca;
    __asm__ volatile("dsb sy\n" ::: "memory");
    RAMCFG_SRAM1_VMEM->ERKEYR = 0x53;
    __asm__ volatile("dsb sy\n" ::: "memory");
    RAMCFG_SRAM1_VMEM->CR = RAMCFG_CR_SRAMER;
    __asm__ volatile("dsb sy\n" ::: "memory");
    while(RAMCFG_SRAM1_VMEM->ISR & RAMCFG_ISR_SRAMBUSY);
    __asm__ volatile("dsb sy\n" ::: "memory");

    RAMCFG_SRAM2_VMEM->ERKEYR = 0xca;
    __asm__ volatile("dsb sy\n" ::: "memory");
    RAMCFG_SRAM2_VMEM->ERKEYR = 0x53;
    __asm__ volatile("dsb sy\n" ::: "memory");
    RAMCFG_SRAM2_VMEM->CR = RAMCFG_CR_SRAMER;
    __asm__ volatile("dsb sy\n" ::: "memory");
    while(RAMCFG_SRAM2_VMEM->ISR & RAMCFG_ISR_SRAMBUSY);
    __asm__ volatile("dsb sy\n" ::: "memory");
}

static void reset_cm33()
{
    klog("cm33: reset\n");

    /* CM33 runs code from OSPI and uses SRAM2 as data area and SRAM1 for comms with A35

        It uses TIM6 as a 200 Hz/5 ms timer (it sets this up itself)

        It has access to I2C1 for interface with the IO expander and LSM6DSL

        It has access to ADC1 for joystick readings (we save ADC2 for the CA35 because
            it allows VCORE/CPU etc voltage readings too)
    */

    /* Hold CM33 in reset */
    RCC_VMEM->CPUBOOTCR &= ~RCC_CPUBOOTCR_BOOT_CPU2;
    (void)RCC_VMEM->CPUBOOTCR;
    RCC_VMEM->C2RSTCSETR = RCC_C2RSTCSETR_C2RST;
    __asm__ volatile("dsb sy\n" ::: "memory");
    while(RCC_VMEM->C2RSTCSETR & RCC_C2RSTCSETR_C2RST)
    {
        Block(clock_cur() + kernel_time_from_ms(10));
    }

    // Give CM33 secure access to OSPI
    RISAF2_VMEM->REG[0].CFGR = 0;
    RISAF2_VMEM->REG[0].STARTR = 0x380000;
    RISAF2_VMEM->REG[0].ENDR = 0x3fffff;
    RISAF2_VMEM->REG[0].CIDCFGR = 7U;    // TRACE/CPU0/CPU1
    RISAF2_VMEM->REG[0].CFGR = 0xf0101;  // all privilege, secure, enable

    sram_setup();

    // Enable the ADC, use root clock 46 (HSI64)
    PWR_VMEM->CR1 |= PWR_CR1_ASV;
    __asm__ volatile("dsb sy\n" ::: "memory");

    RCC_VMEM->FINDIVxCFGR[46] = 0;       // disable
    RCC_VMEM->PREDIVxCFGR[46] = 0;       // div 1
    RCC_VMEM->XBARxCFGR[46] = 0x48;      // enabled, hsi64_ker_ck
    RCC_VMEM->FINDIVxCFGR[46] = 0x40;    // enabled, div 1
    __asm__ volatile("dsb sy\n" ::: "memory");

    RCC_VMEM->ADC12CFGR |= RCC_ADC12CFGR_ADC12RST;
    __asm__ volatile("dsb sy\n" ::: "memory");
    RCC_VMEM->ADC12CFGR &= ~RCC_ADC12CFGR_ADC12RST;
    __asm__ volatile("dsb sy\n" ::: "memory");
    RCC_VMEM->ADC12CFGR |= RCC_ADC12CFGR_ADC12EN;
    __asm__ volatile("dsb sy\n" ::: "memory");

    /* Pins for CM33 to use:
        JOY_A_X             ANA0        V5          ADC1_INP0, ADC2_INP0
        JOY_A_Y             ANA1        V6          ADC1_INP1, ADC2_INP1

        JOY_B_X             PC9         U8          ADC1_INP8, ADC2_INP8
        JOY_B_Y             PG4         AA4         ADC1_INP4, ADC2_INP4

        THROTTLE            PF0         V12         ADC[123]_INP11

        BTN_MCU_VOLUP       PH2         V13
        BTN_MCU_VOLDOWN     PJ0         U15
        BTN_MCU_LB          PB0         C11
        BTN_MCU_RB          PB10        A11
    */
    const pin JOY_B_X { GPIOC_VMEM, 9 };
    const pin JOY_B_Y { GPIOG_VMEM, 4 };
    const pin THROTTLE { GPIOF_VMEM, 0 };
    const pin BTN_MCU_VOLUP { GPIOH_VMEM, 2 };
    const pin BTN_MCU_VOLDOWN { GPIOJ_VMEM, 0 };
    const pin BTN_MCU_LB { GPIOB_VMEM, 0 };
    const pin BTN_MCU_RB { GPIOB_VMEM, 10 };

    RCC_VMEM->GPIOBCFGR |= RCC_GPIOBCFGR_GPIOxEN;
    RCC_VMEM->GPIOCCFGR |= RCC_GPIOCCFGR_GPIOxEN;
    RCC_VMEM->GPIOFCFGR |= RCC_GPIOFCFGR_GPIOxEN;
    RCC_VMEM->GPIOGCFGR |= RCC_GPIOGCFGR_GPIOxEN;
    RCC_VMEM->GPIOHCFGR |= RCC_GPIOHCFGR_GPIOxEN;
    RCC_VMEM->GPIOJCFGR |= RCC_GPIOJCFGR_GPIOxEN;
    __asm__ volatile("dsb sy\n" ::: "memory");

    JOY_B_X.set_secure(false);
    JOY_B_Y.set_secure(false);
    THROTTLE.set_secure(false);
    JOY_B_X.set_as_analog();
    JOY_B_Y.set_as_analog();
    THROTTLE.set_as_analog();
    BTN_MCU_VOLUP.set_as_input();
    BTN_MCU_VOLDOWN.set_as_input();
    BTN_MCU_LB.set_as_input();
    BTN_MCU_RB.set_as_input();

    // Start up the CM33 code running from QSPI @ 0x60380000
    // Boot in secure mode
    RCC_VMEM->SYSCPU1CFGR |= RCC_SYSCPU1CFGR_SYSCPU1EN;
    (void)RCC_VMEM->SYSCPU1CFGR;
    CA35SYSCFG_VMEM->M33_TZEN_CR |= CA35SYSCFG_M33_TZEN_CR_CFG_SECEXT;
    CA35SYSCFG_VMEM->M33_INITSVTOR_CR = 0x60380000;

    /* Start CPU2 */
    RCC_VMEM->CPUBOOTCR |= RCC_CPUBOOTCR_BOOT_CPU2;

    /* Allow CM33 to send interrupts to us - EXTI1 channel 64 */
    EXTI1_VMEM->RTSR3 |= (1U << 0);
    EXTI1_VMEM->C1IMR3 |= (1U << 0);

    unsigned int cm33_sev_irq = 252U;
    gic_set_handler(cm33_sev_irq, cm33_irq);
    gic_set_target(cm33_sev_irq, GIC_ENABLED_CORES);
    gic_set_enable(cm33_sev_irq);
}

static void cm33_send_cmd(uint32_t cmd)
{
    while(dk->cr)
    {
        if(dk->sr & CM33_DK_SR_FAIL)
            return;
    }
    dk->cr = cmd;
    while(dk->cr)
    {
        if(dk->sr & CM33_DK_SR_FAIL)
            return;
    }
}

static void cm33_handle_message(uint32_t msg)
{
    switch(msg & CM33_DK_MSG_MASK)
    {
        case CM33_DK_MSG_PRESS:
        case CM33_DK_MSG_RELEASE:
        case CM33_DK_MSG_LONGPRESS:
        case CM33_DK_MSG_REPEAT:
            {
                auto pp_sup = p_gksupervisor.lock();
                auto p = (supervisor_is_active() && pp_sup) ? pp_sup : GetFocusProcess();
                if(p)
                {
                    p->HandleInputEvent(msg);
                }
            }
            break;

        case CM33_DK_MSG_TOUCHPRESS:
        case CM33_DK_MSG_TOUCHRELEASE:
        case CM33_DK_MSG_TOUCHMOVE:
            {
                auto key = msg & CM33_DK_MSG_CONTENTS;
                auto x = key & 1023U;
                auto y = (key >> 10) & 1023U;
                auto pp_sup = p_gksupervisor.lock();
                auto p = (supervisor_is_active_for_point(x, y) && pp_sup) ? pp_sup : GetFocusProcess();
                if(p && p->keymap.touch_is_mouse)
                {
                    p->HandleInputEvent(msg);
                }
            }
            break;

        case CM33_DK_MSG_MOUSEMOVE:
            {
                auto p = GetFocusProcess();
                if(p)
                {
                    p->HandleInputEvent(msg);
                }
            }
            break;

        case CM33_DK_MSG_LOG:
            cm33_log_buffer.push_back((char)(msg & ~CM33_DK_MSG_MASK));
            break;

        case CM33_DK_MSG_LOGEND:
            klog("cm33: %.*s", (int)cm33_log_buffer.size(), (const char *)cm33_log_buffer.data());
            cm33_log_buffer.clear();
            break;

        default:
            klog("cm33: unhandled message: %x\n", msg);
            break;
    }
}

static void *cm33_manager_thread(void *)
{
    bool is_init = false;
    reset_cm33();

    int nattempts = 0;

    while(true)
    {
        if(!is_init)
        {
            // variable backoff
            auto cm33_timeout = 100u * nattempts * nattempts;
            if(cm33_timeout >= 30000u)
                cm33_timeout = 30000u;
            
            if(cm33_event.Wait(SimpleSignal::Set, 0, clock_cur() + kernel_time_from_ms(cm33_timeout)))
            {
                if(dk->sr & CM33_DK_SR_READY)
                {
                    is_init = true;
                    nattempts = 0;
                    klog("cm33: status %x\n", dk->sr);
                }
                else if(dk->sr & CM33_DK_SR_FAIL)
                {
                    nattempts++;
                    klog("cm33: FAIL: %08x %08x %08x %08x\n",
                        dk->fail[0], dk->fail[1], dk->fail[2], dk->fail[3]);
                }
                else
                {
                    continue;
                }
            }
            else
            {
                nattempts++;
                klog("cm33: did not reset, trying again\n");
                reset_cm33();
                continue;
            }
        }

        cm33_event.Wait(SimpleSignal::Set, 0, clock_cur() + kernel_time_from_ms(20));
        if(dk->sr & CM33_DK_SR_FAIL)
        {
            klog("cm33: fail, resetting\n");
            is_init = false;
            reset_cm33();
        }

        // program calibration data, if necessary
        if(input_tilt_enable && !(dk->sr & CM33_DK_SR_TILT_ENABLE) &&
            (dk->sr & CM33_DK_SR_TILT_AVAILABLE))
        {
            cm33_send_cmd(CM33_DK_CMD_TILT_ENABLE);
        }
        else if(!input_tilt_enable && (dk->sr & CM33_DK_SR_TILT_ENABLE))
        {
            cm33_send_cmd(CM33_DK_CMD_TILT_DISABLE);
        }
        if(input_touch_enable && !(dk->sr & CM33_DK_SR_TOUCH_ENABLE) &&
            (dk->sr & CM33_DK_SR_TOUCH_AVAILABLE))
        {
            cm33_send_cmd(CM33_DK_CMD_TOUCH_ENABLE);
        }
        else if(!input_touch_enable && (dk->sr & CM33_DK_SR_TOUCH_ENABLE))
        {
            cm33_send_cmd(CM33_DK_CMD_TOUCH_DISABLE);
        }
        if(input_left_stick_mouse && !(dk->sr & CM33_DK_SR_LEFT_STICK_MOUSE))
        {
            cm33_send_cmd(CM33_DK_CMD_SET_LEFT_STICK_MOUSE);
        }
        else if(!input_left_stick_mouse && (dk->sr & CM33_DK_SR_LEFT_STICK_MOUSE))
        {
            cm33_send_cmd(CM33_DK_CMD_CLEAR_LEFT_STICK_MOUSE);
        }
        if(input_right_stick_mouse && !(dk->sr & CM33_DK_SR_RIGHT_STICK_MOUSE))
        {
            cm33_send_cmd(CM33_DK_CMD_SET_RIGHT_STICK_MOUSE);
        }
        else if(!input_right_stick_mouse && (dk->sr & CM33_DK_SR_RIGHT_STICK_MOUSE))
        {
            cm33_send_cmd(CM33_DK_CMD_CLEAR_RIGHT_STICK_MOUSE);
        }
        if(input_tilt_stick_mouse && !(dk->sr & CM33_DK_SR_TILT_STICK_MOUSE))
        {
            cm33_send_cmd(CM33_DK_CMD_SET_TILT_STICK_MOUSE);
        }
        else if(!input_tilt_stick_mouse && (dk->sr & CM33_DK_SR_TILT_STICK_MOUSE))
        {
            cm33_send_cmd(CM33_DK_CMD_CLEAR_TILT_STICK_MOUSE);
        }
        if(input_throttle_stick_mouse && !(dk->sr & CM33_DK_SR_THROTTLE_STICK_MOUSE))
        {
            cm33_send_cmd(CM33_DK_CMD_SET_THROTTLE_STICK_MOUSE);
        }
        else if(!input_throttle_stick_mouse && (dk->sr & CM33_DK_SR_THROTTLE_STICK_MOUSE))
        {
            cm33_send_cmd(CM33_DK_CMD_CLEAR_THROTTLE_STICK_MOUSE);
        }
        if(input_left_stick_4way && !(dk->sr & CM33_DK_SR_LEFT_STICK_4WAY))
        {
            cm33_send_cmd(CM33_DK_CMD_LEFT_STICK_4WAY);
        }
        else if(!input_left_stick_4way && (dk->sr & CM33_DK_SR_LEFT_STICK_4WAY))
        {
            cm33_send_cmd(CM33_DK_CMD_LEFT_STICK_8WAY);
        }
        if(input_right_stick_4way && !(dk->sr & CM33_DK_SR_RIGHT_STICK_4WAY))
        {
            cm33_send_cmd(CM33_DK_CMD_RIGHT_STICK_4WAY);
        }
        else if(!input_right_stick_4way && (dk->sr & CM33_DK_SR_RIGHT_STICK_4WAY))
        {
            cm33_send_cmd(CM33_DK_CMD_RIGHT_STICK_8WAY);
        }
        if(input_tilt_stick_4way && !(dk->sr & CM33_DK_SR_TILT_STICK_4WAY))
        {
            cm33_send_cmd(CM33_DK_CMD_TILT_STICK_4WAY);
        }
        else if(!input_tilt_stick_4way && (dk->sr & CM33_DK_SR_TILT_STICK_4WAY))
        {
            cm33_send_cmd(CM33_DK_CMD_TILT_STICK_8WAY);
        }

        auto sr_ndetents = (int)((dk->sr & CM33_DK_SR_THROTTLE_STICK_DETENT_MASK) >>
            CM33_DK_SR_THROTTLE_STICK_DETENT_SHIFT);
        if(sr_ndetents != input_throttle_stick_ndetents)
        {
            cm33_send_cmd(CM33_DK_CMD_THROTTLE_STICK_DETENT + input_throttle_stick_ndetents);
        }

        if(dk->joy_a_calib.left != input_joy_calib[0].left)
            dk->joy_a_calib.left = input_joy_calib[0].left;
        if(dk->joy_a_calib.right != input_joy_calib[0].right)
            dk->joy_a_calib.right = input_joy_calib[0].right;
        if(dk->joy_a_calib.top != input_joy_calib[0].top)
            dk->joy_a_calib.top = input_joy_calib[0].top;
        if(dk->joy_a_calib.bottom != input_joy_calib[0].bottom)
            dk->joy_a_calib.bottom = input_joy_calib[0].bottom;
        if(dk->joy_a_calib.middle_x != input_joy_calib[0].middle_x)
            dk->joy_a_calib.middle_x = input_joy_calib[0].middle_x;
        if(dk->joy_a_calib.middle_y != input_joy_calib[0].middle_y)
            dk->joy_a_calib.middle_y = input_joy_calib[0].middle_y;
        if(dk->joy_a_calib.digital_dz != input_joy_calib[0].digital_dz)
            dk->joy_a_calib.digital_dz = input_joy_calib[0].digital_dz;
        if(dk->joy_a_calib.analog_dz != input_joy_calib[0].analog_dz)
            dk->joy_a_calib.analog_dz = input_joy_calib[0].analog_dz;

        if(dk->joy_b_calib.left != input_joy_calib[1].left)
            dk->joy_b_calib.left = input_joy_calib[1].left;
        if(dk->joy_b_calib.right != input_joy_calib[1].right)
            dk->joy_b_calib.right = input_joy_calib[1].right;
        if(dk->joy_b_calib.top != input_joy_calib[1].top)
            dk->joy_b_calib.top = input_joy_calib[1].top;
        if(dk->joy_b_calib.bottom != input_joy_calib[1].bottom)
            dk->joy_b_calib.bottom = input_joy_calib[1].bottom;
        if(dk->joy_b_calib.middle_x != input_joy_calib[1].middle_x)
            dk->joy_b_calib.middle_x = input_joy_calib[1].middle_x;
        if(dk->joy_b_calib.middle_y != input_joy_calib[1].middle_y)
            dk->joy_b_calib.middle_y = input_joy_calib[1].middle_y;
        if(dk->joy_b_calib.digital_dz != input_joy_calib[1].digital_dz)
            dk->joy_b_calib.digital_dz = input_joy_calib[1].digital_dz;
        if(dk->joy_b_calib.analog_dz != input_joy_calib[1].analog_dz)
            dk->joy_b_calib.analog_dz = input_joy_calib[1].analog_dz;

        if(dk->tilt_calib.left != input_joy_calib[2].left)
            dk->tilt_calib.left = input_joy_calib[2].left;
        if(dk->tilt_calib.right != input_joy_calib[2].right)
            dk->tilt_calib.right = input_joy_calib[2].right;
        if(dk->tilt_calib.top != input_joy_calib[2].top)
            dk->tilt_calib.top = input_joy_calib[2].top;
        if(dk->tilt_calib.bottom != input_joy_calib[2].bottom)
            dk->tilt_calib.bottom = input_joy_calib[2].bottom;
        if(dk->tilt_calib.middle_x != input_joy_calib[2].middle_x)
            dk->tilt_calib.middle_x = input_joy_calib[2].middle_x;
        if(dk->tilt_calib.middle_y != input_joy_calib[2].middle_y)
            dk->tilt_calib.middle_y = input_joy_calib[2].middle_y;
        if(dk->tilt_calib.digital_dz != input_joy_calib[2].digital_dz)
            dk->tilt_calib.digital_dz = input_joy_calib[2].digital_dz;
        if(dk->tilt_calib.analog_dz != input_joy_calib[2].analog_dz)
            dk->tilt_calib.analog_dz = input_joy_calib[2].analog_dz;

        if(dk->throttle_calib.left != input_joy_calib[3].left)
            dk->throttle_calib.left = input_joy_calib[3].left;
        if(dk->throttle_calib.right != input_joy_calib[3].right)
            dk->throttle_calib.right = input_joy_calib[3].right;
        if(dk->throttle_calib.top != input_joy_calib[3].top)
            dk->throttle_calib.top = input_joy_calib[3].top;
        if(dk->throttle_calib.bottom != input_joy_calib[3].bottom)
            dk->throttle_calib.bottom = input_joy_calib[3].bottom;
        if(dk->throttle_calib.middle_x != input_joy_calib[3].middle_x)
            dk->throttle_calib.middle_x = input_joy_calib[3].middle_x;
        if(dk->throttle_calib.middle_y != input_joy_calib[3].middle_y)
            dk->throttle_calib.middle_y = input_joy_calib[3].middle_y;
        if(dk->throttle_calib.digital_dz != input_joy_calib[3].digital_dz)
            dk->throttle_calib.digital_dz = input_joy_calib[3].digital_dz;
        if(dk->throttle_calib.analog_dz != input_joy_calib[3].analog_dz)
            dk->throttle_calib.analog_dz = input_joy_calib[3].analog_dz;

        int oled_cmd;
        while(q_oleden.TryPop(&oled_cmd))
        {
            if(oled_cmd)
            {
                klog("oled: send enable command\n");
                cm33_send_cmd(CM33_DK_CMD_OLED_ENABLE);
            }
            else
            {
                klog("oled: send disable command\n");
                cm33_send_cmd(CM33_DK_CMD_OLED_DISABLE);
            }
        }

        uint32_t oled_brightness;
        while(q_oledbrightness.TryPop(&oled_brightness))
        {
            oled_brightness &= 0xffu;
            //klog("oled: sent brightness command %u\n", oled_brightness);
            cm33_send_cmd(CM33_DK_CMD_OLED_SETBRIGHTNESS | oled_brightness);
        }

        // check for messages
        if(dk->rb_paddr)
        {
            auto msgs = (volatile uint32_t *)(0xfffffd0000000000ULL + (uintptr_t)dk->rb_paddr);

            while(dk->rb_r_ptr != dk->rb_w_ptr)
            {
                cm33_handle_message(msgs[dk->rb_r_ptr]);
                auto new_r_ptr = dk->rb_r_ptr + 1;
                if(new_r_ptr >= dk->rb_size)
                    new_r_ptr = 0;
                dk->rb_r_ptr = new_r_ptr;
            }
        }
    }
}

void cm33_irq(exception_regs *, uint64_t, void *)
{
    cm33_event.Signal();
    EXTI1_VMEM->RPR3 = (1U << 0);
    __DMB();
}

void init_cm33_interface()
{
    sram_setup();

    Schedule(Thread::Create("cm33", cm33_manager_thread, nullptr, true, GK_PRIORITY_HIGH,
        p_kernel));
}

int cm33_set_tilt(bool en)
{
    input_tilt_enable = en;
    return 0;
}

int cm33_set_touch(bool en)
{
    input_touch_enable = en;
    return 0;
}

int cm33_set_left_stick_mouse(bool en)
{
    input_left_stick_mouse = en;
    return 0;
}

int cm33_set_right_stick_mouse(bool en)
{
    input_right_stick_mouse = en;
    return 0;
}

int cm33_set_tilt_stick_mouse(bool en)
{
    input_tilt_stick_mouse = en;
    return 0;
}

int cm33_set_throttle_stick_mouse(bool en)
{
    input_throttle_stick_mouse = en;
    return 0;
}

int cm33_set_left_stick_4way(bool en)
{
    input_tilt_stick_4way = en;
    return 0;
}

int cm33_set_right_stick_4way(bool en)
{
    input_right_stick_4way = en;
    return 0;
}

int cm33_set_tilt_stick_4way(bool en)
{
    input_tilt_stick_4way = en;
    return 0;
}

int cm33_set_throttle_stick_detent(bool en, int ndetents)
{
    if(en)
    {
        if(ndetents < 1 || ndetents > (CM33_DK_CMD_THROTTLE_STICK_DETENT_END - CM33_DK_CMD_THROTTLE_STICK_DETENT))
        {
            return -1;
        }

        input_throttle_stick_ndetents = ndetents;
    }
    else
    {
        input_throttle_stick_ndetents = 0;
    }

    return 0;
}

int cm33_set_oled(bool en)
{
    klog("oled: %s oleds\n", en ? "enable" : "disable");
    if(en)
        q_oleden.Push(1);
    else
        q_oleden.Push(0);
    return 0;
}

int cm33_set_oled_scr(int scr_id, bool en)
{
    klog("oled: %s scr %d\n", en ? "enable" : "disable", scr_id);
    if(scr_id < 0 || scr_id >= GK_OLED_COUNT)
        return -1;
    if(en)
    {
        dk->oleds_to_enable |= 1u << scr_id;
    }
    else
    {
        dk->oleds_to_enable &= ~(1u << scr_id);
    }
    return 0;
}

void *cm33_get_oled_buffer(int scr_id)
{
    if(scr_id < 0 || scr_id >= GK_OLED_COUNT)
        return nullptr;
    return (void *)dk->oled_img[scr_id];
}

int cm33_set_oled_brightness(uint32_t v)
{
    auto ret = q_oledbrightness.Push(v) ? 0 : -1;
    //klog("oled: queue brightness command %u %s\n", v, (ret == 0) ? "succeeded" : "failed");
    return ret;
}

int cm33_set_oled_brightness()
{
    auto sbright = screen_get_brightness();

    const double minimum = 0.01;
    const double fsr = 1.0 - minimum;       // scale to this * ARR
    const double gamma = 2.2;

    double vin = (double)sbright / 100.0;
    double vout = std::pow(vin, gamma);

    double vout_sc = vout * fsr + minimum;
    auto obright = (int)std::round(vout_sc * 255.0);
    if(obright < 0) obright = 0;
    if(obright > 255) obright = 255;

    return cm33_set_oled_brightness((uint32_t)obright);
}
