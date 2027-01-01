#include "cleanup.h"
#include "process.h"
#include "scheduler.h"
#include "sync_primitive_locks.h"
#include "syscalls_int.h"
#include "scheduler.h"
//#include "reset.h"

CleanupQueue_t CleanupQueue;

static void *cleanup_thread(void *);

void init_cleanup()
{
    Schedule(Thread::Create("cleanup", cleanup_thread, nullptr, true, GK_PRIORITY_LOW, p_kernel));
}

void *cleanup_thread(void *)
{
    while(true)
    {
        cleanup_message msg;
        if(CleanupQueue.Pop(&msg))
        {
            if(msg.is_thread)
            {
                klog("cleanup: thread: %d begin cleanup\n", msg.id);
                ThreadList.Release(msg.id);
            }
            else
            {
                // Ensure the threads have completed before releasing a process
                auto pproc = ProcessList.Get(msg.id).v;
                if(pproc)
                {
                    klog("cleanup: proc: %s begin cleanup\n", pproc->name.c_str());
                    while(true)
                    {
                        std::vector<id_t> proc_threads;

                        {
                            CriticalGuard cg(pproc->sl);
                            proc_threads = pproc->threads;
                        }

                        klog("cleanup: proc: %s has %zu remaining threads\n", pproc->name.c_str(),
                            proc_threads.size());

                        if(proc_threads.empty())
                        {
                            break;
                        }

                        /* Check all threads are not running and have no delete guards */
                        std::vector<id_t> finished_threads;
                        std::vector<id_t> unfinished_threads;
                        for(auto tid : proc_threads)
                        {
                            auto ct = ThreadList.Get(tid);
                            bool has_finished = false;
                            if(ct.v)
                            {
                                CriticalGuard cg(ct.v->sl, sched.sl_cur_next);
                                bool is_running = false;
                                for(auto ccore = 0u; ccore < GK_NUM_CORES; ccore++)
                                {
                                    if(sched.current_thread[ccore] == ct.v || sched.next_thread[ccore] == ct.v)
                                    {
                                        is_running = true;
                                        klog("cleanup: proc %s thread %d still running on core %u\n",
                                            pproc->name.c_str(), ct.v->id, ccore);
                                        break;
                                    }
                                }
                                if(ct.v->delete_guards == 0 && !is_running)
                                {
                                    has_finished = true;
                                }
                                if(ct.v->delete_guards)
                                {
                                    klog("cleanup: proc %s thread %d (%p) still has delete guards\n",
                                        pproc->name.c_str(), ct.v->id, ct.v.get());
                                    // let all threads with delete guards run to exit of the guard
                                    ct.v->blocking.unblock();
                                }

                                klog("cleanup: proc %s thread %d (%s) is %s\n",
                                    pproc->name.c_str(), ct.v->id, ct.v->name.c_str(),
                                    has_finished ? "finished" : "still running");
                            }
                            else
                            {
                                has_finished = true;
                            }

                            if(has_finished)
                            {
                                finished_threads.push_back(tid);
                            }
                            else
                            {
                                unfinished_threads.push_back(tid);
                            }
                        }

                        {
                            CriticalGuard cg(pproc->sl);
                            for(auto tid : finished_threads)
                            {
                                for(auto iter = pproc->threads.begin(); iter != pproc->threads.end(); iter++)
                                {
                                    if(*iter == tid)
                                    {
                                        pproc->threads.erase(iter);
                                        break;
                                    }
                                }
                            }
                        }

                        // let the unfinished threads run
                        for(auto tid : unfinished_threads)
                        {
                            auto ctid = ThreadList.Get(tid);
                            if(ctid.v)
                            {
                                ctid.v->blocking.unblock();
                                signal_thread_woken(ctid.v);
                            }
                        }
                    }
                    klog("cleanup: proc %s cleanup complete\n", pproc->name.c_str());
                    pproc = nullptr;
                    ProcessList.Release(msg.id);
                }
            }
        }
    }
}
