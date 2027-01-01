#ifndef GK_CONF_H
#define GK_CONF_H

#define GK_NUM_CORES                2

#define GK_OVERCLOCK_MHZ            2200
#define GK_GPU_MHZ                  900

#define GK_ENABLE_NETWORK           1
#define GK_ENABLE_WIFI              1
#define GK_ENABLE_USB               1
#define GK_ENABLE_USB_MASS_STORAGE  1
#define GK_ENABLE_USB_NETWORK       0
#define GK_ENABLE_TEST_THREADS      0
#define GK_ENABLE_TOUCH             1
#define GK_ENABLE_TILT              1
#define GK_ENABLE_USB_CDC           0

#define GK_ENABLE_PWR_DUMP          0
#define GK_ENABLE_MEM_DUMP          0

#define GK_ALLOW_USERSPACE_CACHE_MAINTENANCE    1
#define GK_CHECK_USER_ADDRESSES     1
#define GK_USE_IRQ_PRIORITIES       0
#define GK_USE_CACHE                1
#define GK_USE_LSE_RTC              1
#define GK_EXT_READONLY             0
#define GK_EXT_USE_JOURNAL          1
#define GK_SD_USE_HS_SDR25_MODE     1
#define GK_SD_USE_HS_DDR50_MODE     1
#define GK_SD_VERIFY_WRITES         0
#define GK_GPU_SHOW_FPS             0
#define GK_COUNT_SYSCALLS           0
#define GK_PROFILE_SYSCALLS         0
#define GK_TICKLESS                 1
#define GK_CUR_THREAD_IN_SYSRAM     1
#define GK_THREAD_LIST_IN_SYSRAM    0
#define GK_DYNAMIC_SYSTICK          1
#define GK_MAXTIMESLICE_US          200000
#define GK_MEMBLK_STATS             1
#define GK_ENABLE_PROFILE           0
#define GK_AUDIO_LATENCY_LIMIT_MS   50
#define GK_PIPESIZE                 65536
#define GK_SCREEN_WIDTH             800
#define GK_SCREEN_HEIGHT            480
#define GK_MAX_SCREEN_WIDTH         1024
#define GK_MAX_SCREEN_HEIGHT        768
#define GK_SCREEN_REFRESH           60
#define GK_MAX_SCREEN_REFRESH       90
#define GK_MIN_SCREEN_REFRESH       24
#define GK_MAX_IRQS                 512
#define GK_PROCESS_DATA_MAX         1024
#define GK_MAX_FILES                65536
#define GK_KLOG_IMMEDIATE           0
#define GK_DMABUF_MAXSIZE           0x400000
#define GK_DMAFENCE_BUSYWAIT_US     1000

#define GK_OLED_COUNT               8
#define GK_OLED_W                   48
#define GK_OLED_H                   48

/* Set to allow CM33 to access RETRAM so debuggers attached to it can see log messages */
#define GK_CM33_ACCESS_RISAB5       1

#define GK_TLBI_AFTER_TTBR_CHANGE   0

#define GK_DEBUG_BLOCKING           1

#define GK_LOG_PERSISTENT           0
#define GK_LOG_RTT                  1
#define GK_LOG_USB                  1
#define GK_LOG_FILE                 1

#define GK_LOG_SIZE                 (64*1024)

#define GK_NUM_EVENTS_PER_PROCESS   128
#define GK_PRIORITY_IDLE    0
#define GK_PRIORITY_LOW     1
#define GK_PRIORITY_NORMAL  2
#define GK_PRIORITY_GAME    GK_PRIORITY_NORMAL
#define GK_PRIORITY_APP     GK_PRIORITY_NORMAL
#define GK_PRIORITY_HIGH    3
#define GK_PRIORITY_VHIGH   4
#define GK_PRIORITY_VERYHIGH    GK_PRIORITY_VHIGH

#define GK_NPRIORITIES      (GK_PRIORITY_VHIGH + 1)

#define GK_MAX_WINDOW_TITLE 32

#define GK_REBOOTFLAG_RAWSD         1
#define GK_REBOOTFLAG_AUDIOTEST     2
#define GK_REBOOTFLAG_VIDEOTEST     4
#define GK_REBOOTFLAG_DELAYBOOT     8

#endif
