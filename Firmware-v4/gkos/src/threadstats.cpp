#include "thread.h"
#include "scheduler.h"
#include "process.h"
#include <algorithm>

/* Dump various statistics to log */
static void *threadstats_thread(void *);
static void dump_threadstats();

int init_threadstats()
{
    sched.Schedule(Thread::Create("threadstats", threadstats_thread, nullptr, true,
        GK_PRIORITY_VHIGH, p_kernel));
    return 0;
}

void *threadstats_thread(void *)
{
    while(true)
    {
        dump_threadstats();
        Block(clock_cur() + kernel_time_from_ms(1000));
    }
}

void dump_threadstats()
{
    auto tids = ThreadList.All();

    static uint64_t last_dump_us = 0;
    auto now = clock_cur_us();

    auto dump_quantum = now - last_dump_us;
    last_dump_us = now;

    struct threadinfo
    {
        id_t id;
        std::string name;
        uint64_t timeslice;
        double usage;
        id_t pid;
        std::string proc;
    };

    std::vector<threadinfo> tis;
    for(auto ctid : tids)
    {
        auto ct = ThreadList.Get(ctid);
        if(ct.v)
        {
            threadinfo cti;
            cti.id = ctid;
            cti.name = ct.v->name;
            cti.pid = ct.v->p;
            
            auto cp = ProcessList.Get(cti.pid);
            if(cp.v)
            {
                cti.proc = cp.v->name;
            }
            else
            {
                cti.proc = "UNKNOWN";
            }
            
            if(ct.v->is_golden)
            {
                cti.timeslice = dump_quantum;
                ct.v->thread_time_us_current_quantum = 0;
            }
            else
            {
                cti.timeslice = ct.v->thread_time_us_current_quantum.exchange(0);
            }

            cti.usage = (double)cti.timeslice / (double)dump_quantum;

            tis.push_back(cti);
        }
    }

    std::sort(tis.begin(), tis.end(), [](const auto &a, const auto &b) { return a.usage < b.usage; });

#if GK_DUMP_THREADSTATS
    for(const auto &ctis : tis)
    {
        klog("%d:%d: %s:%s %s\n", ctis.id, ctis.pid, ctis.name.c_str(), ctis.proc.c_str(),
            std::to_string(ctis.usage).c_str());
    }
#endif
}
