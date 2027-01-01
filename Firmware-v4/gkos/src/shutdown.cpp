#include "supervisor.h"
#include "ext4_thread.h"
#include "screen.h"
#include "sd.h"
#include "pwr.h"
#include "pmic.h"
#include "sound.h"
//#include "reset.h"
#include "vmem.h"
#include "klog_file.h"
#include "persistent.h"
#include "syscalls_int.h"
#include "klog_buffer.h"
#include <stm32mp2xx.h>

#define USART6_VMEM ((USART_TypeDef *)PMEM_TO_VMEM(USART6_BASE))

static void supervisor_graceful_close()
{
    // in case shutdown doesn't complete properly - set a flag so we delay the next startup
    auto delay_start_set = persistent_reboot_flags_get(GK_REBOOTFLAG_DELAYBOOT);
    persistent_reboot_flags_set(GK_REBOOTFLAG_DELAYBOOT);

    /* First, switch off the screen and sound */
    screen_set_brightness(0, false);
    sound_set_volume(0, false);
    
    //LTDC->GCR = 0;
    klog("shutdown: screen off\n");

    /* Close all processes */
    while(true)
    {
        auto open_procs = ProcessList.All();
        std::vector<std::shared_ptr<SimpleSignal>> ss_waits;
        for(auto op : open_procs)
        {
            auto cp = ProcessList.Get(op);
            if(cp.v && cp.v->is_privileged == false)
            {
                auto ss_wait = std::make_shared<SimpleSignal>();
                ss_waits.push_back(ss_wait);
                {
                    CriticalGuard cg(cp.v->sl);
                    cp.v->dtor_signal.push_back(ss_wait);
                }
                Process::Kill(op);
            }
        }

        if(!ss_waits.empty())
        {
            for(auto &ss_wait : ss_waits)
            {
                ss_wait->Wait();
            }
        }
        else
        {
            break;
        }
    }
    klog("shutdown: user processes closed\n");
    klogbuffer_purge_uart();

    /* Disable logging to file */
    klogfile_close();

    /* To shut down, we need to make sure there are no SD card transactions ongoing */
    extern bool usb_israwsd;
    if(!usb_israwsd)
    {
        int errno_ext4 = 0;
        klog("shutdown: unmounting file system\n");
        klogbuffer_purge_uart();
        gk_ext4_unmount(&errno_ext4);
        klog("shutdown: ext4 unmounted: %d\n", errno_ext4);
        klogbuffer_purge_uart();
    }

    sd_unmount();
    klog("shutdown: sd disabled\n");
    while(!(USART6_VMEM->ISR & USART_ISR_TXFE));

    if(!delay_start_set)
        persistent_reboot_flags_clear(GK_REBOOTFLAG_DELAYBOOT);
}

void supervisor_shutdown_system()
{
    klog("shutdown: begin shutdown\n");

    supervisor_graceful_close();

    /* Pull the power plug */
    pmic_switchoff();
    Block(clock_cur() + kernel_time_from_ms(500));

    /* Shouldn't get this far */
    klog("shutdown: power did not switch off.  Resetting...\n");
    while(!(USART6_VMEM->ISR & USART_ISR_TXFE));
    pmic_reset();
    while(true);
}

void supervisor_reboot_system()
{
    klog("shutdown: begin reset\n");
    supervisor_graceful_close();

    pmic_reset();
    while(true);
}
