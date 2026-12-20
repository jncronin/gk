#include "osfile.h"
#include <functional>
#include "kernel_time.h"
#include "clocks.h"
#include "thread.h"
#include "ipi.h"
#include "syscalls_int.h"
#include "process.h"
#include "_gk_poll.h"

/* The event wait system (used for epoll/poll/select etc) is implemented here.
    Each fd exposes 0 or more FileEvent objects which are set/reset internally
        by the relevant fd handlers.  These have edge and level semantics which
        are tracked internally.

    To wait on one of these, code creates a shared_ptr<EventWaiter> object, which
        can optionally be stored in a separate fd (this is used for epoll) or
        simply created on-the-fly in the syscall (for poll/select).

    The EventWaiter contains a list of fds (actually WPFiles), the associated
        event(s) to wait for and whether or not the event is level/edge triggered.

    It has a Wait function to do the actual waiting, which will return -1 (error),
        0 (success) or -EAGAIN.  For the latter, the calling code will need to
        do the actual Block() with a timeout as appropriate.

    The Wait function takes an optional argument PEventWaiterResult, which is
        filled in with the actual fds and events that were triggered.  If this
        is not filled in, it can be assumed the wait timed out.

    To support epoll semantics, we also pass an opaque 64-bit data around that
        is returned in the EventWaiterResult.  This is the epoll_data_t used
        in epoll_event.
*/

int FileEvent::Signal(bool high)
{
#if DEBUG_POLL
    klog("event: signal %u: %d\n", evtype, high ? 1 : 0);
#endif
    CriticalGuard cg(sl);
    if(!high)
    {
        level = false;
        return 0;
    }

    level = true;
    if(waiting_objects.empty())
    {
        return 0;
    }

    // TODO: have an exlcusive flag on WaiterResp objects and stop the enumeration there if true
    for(auto &resp : waiting_objects)
    {
        auto rw = resp.w.lock();
        if(rw)
        {
            rw->Signal(resp.f.lock(), evtype, resp.opaque_user_data);
        }
    }
    waiting_objects.clear();

    return 0;
}

int FileEvent::Wait(PFileEventWaiter w,
            PFile f,
            uint64_t opaque_user_data,
            bool check_level_first)
{
    CriticalGuard cg(sl);
    if(check_level_first && level)
    {
        w->_Signal(f, evtype, opaque_user_data);
        return 0;
    }

    WaiterResp wr { .w = w, .f = f, .opaque_user_data = opaque_user_data };
    waiting_objects.insert(wr);
    return EAGAIN;
}

bool FileEvent::WaiterResp::operator<(const FileEvent::WaiterResp &other) const
{
    if(w.owner_before(other.w)) return true;
    if(f.owner_before(other.f)) return true;
    return false;
}

int EventWaiter::Signal(PFile f, unsigned int ev_type, uint64_t opaque_user_data)
{
    CriticalGuard cg(sl);
    return _Signal(f, ev_type, opaque_user_data);
}

int EventWaiter::_Signal(PFile f, unsigned int ev_type, uint64_t opaque_user_data)
{
    CriticalGuard cg(ThreadList.sl);
    auto tnow = clock_cur();

    // store a list of threads to wake here, then wake them all up at the end
    //  this ensures we update all event structures first, before waking the
    //  threads
    std::vector<PThread> threads_to_wake;
    for(auto wthrd : waiting_threads)
    {
        if(kernel_time_is_valid(wthrd.second.tout) &&
            tnow > wthrd.second.tout)
        {
            // timed out - clear
            continue;
        }

        auto pwt = ThreadList._get(wthrd.first).v;
        if(pwt)
        {
            if(wthrd.second.res)
            {   
                EventWaiterResult::EWR_Desc ewr;
                ewr.f = f;
                ewr.ev_type = ev_type;
                ewr.opaque_user_data = opaque_user_data;
                wthrd.second.res->res.push_back(ewr);
            }
            threads_to_wake.push_back(pwt);
        }        
    }
    waiting_threads.clear();
    
    cg.unlockone(0);    // unlock but don't re-enable interrupts yet
    for(auto ttw : threads_to_wake)
    {
        ttw->blocking.unblock();
        signal_thread_woken(ttw);
    }
    return 0;
}

int EventWaiter::Wait(kernel_time tout, PEventWaiterResult res)
{
    CriticalGuard cg(sl);
    bool is_signalled = false;

    for(auto &[wf, evs] : v)
    {
        auto f = wf.lock();
        if(!f)
            continue;

        for(auto ewf : evs)
        {
            auto fev = f->GetEvent(ewf.ev_type);
            bool cur_signalled = fev ? (fev->Wait(std::static_pointer_cast<EventWaiter>(shared_from_this()),
                    f, ewf.opaque_user_data, ewf.is_level) == 0) :
                    f->GetDefaultEventResp(ewf.ev_type);
            if(cur_signalled)
            {
                if(res)
                {
                    EventWaiterResult::EWR_Desc ewr;
                    ewr.f = f;
                    ewr.ev_type = ewf.ev_type;
                    ewr.opaque_user_data = ewf.opaque_user_data;
                    res->res.push_back(ewr);
                }
                is_signalled = true;
            }
        }
    }

    if(!is_signalled)
    {
        auto t = GetCurrentThreadForCore();
        timeout to { tout, res };
        waiting_threads.insert_or_assign(t->id, to);
        Block(tout);
    }

    return 0;
}

EventWaiterFile::EventWaiterFile()
{
    type = FileType::FT_EventWaiter;
}

int EventWaiter::DelEvents(PFile f)
{
    CriticalGuard cg(sl);
    auto iter = v.find(f);
    if(iter == v.end())
        return -1;
    v.erase(iter);
    return 0;
}

int EventWaiter::SetEvents(PFile f, const std::vector<EventWaiter::EWF_Desc> &evs)
{
    CriticalGuard cg(sl);
    v.insert_or_assign(f, evs);
    return 0;
}

std::map<uint64_t, std::vector<EventWaiterResult::EWR_Desc>> EventWaiterResult::GroupByUserdata() const
{
    std::map<uint64_t, std::vector<EventWaiterResult::EWR_Desc>> ret;
    for(const auto &cr : res)
    {
        auto iter = ret.find(cr.opaque_user_data);
        if(iter == ret.end())
        {
            std::vector<EventWaiterResult::EWR_Desc> newv;
            newv.push_back(cr);
            ret.insert_or_assign(cr.opaque_user_data, newv);
        }
        else
        {
            iter->second.push_back(cr);
        }
    }
    return ret;
}

int syscall_epoll_create(int *_errno)
{
    ThreadDeletionPreventionGuard tpdg;

    auto p = GetCurrentProcessForCore();
    if(!p)
    {
        *_errno = EFAULT;
        return -1;
    }
    auto ew = std::make_shared<EventWaiter>();
    if(!ew)
    {
        *_errno = ENOMEM;
        return -1;
    }

    CriticalGuard cg(p->open_files.sl);
    auto fd = p->open_files.get_free_fildes();
    if(fd == -1)
    {
        *_errno = EMFILE;
        return -1;
    }

    auto ewf = std::make_shared<EventWaiterFile>();
    ewf->ew = ew;
    cg.unlock();

    return fd;
}

int syscall_epoll_ctl(int epfd, int op, int fd, struct epoll_event *event, int *_errno)
{
    ThreadDeletionPreventionGuard tdpg;
    if(epfd < 0 || fd < 0)
    {
        *_errno = EBADF;
        return -1;
    }
    if(!event || epfd == fd)
    {
        *_errno = EINVAL;
        return -1;
    }

    auto p = GetCurrentProcessForCore();
    if(!p)
    {
        *_errno = EFAULT;
        return -1;
    }
    CriticalGuard cg(p->open_files.sl);
    if((size_t)epfd >= p->open_files.f.size() ||
        (size_t)fd >= p->open_files.f.size())
    {
        *_errno = EBADF;
        return -1;
    }
    auto epff = p->open_files.f[epfd];
    if(!epff)
    {
        *_errno = EBADF;
        return -1;
    }
    if(epff->GetType() != FT_EventWaiter)
    {
        *_errno = EINVAL;
        return -1;
    }
    auto epf = std::static_pointer_cast<EventWaiterFile>(epff);
    auto f = p->open_files.f[fd];
    if(!f)
    {
        *_errno = EINVAL;
        return -1;
    }

    int ret = -1;
    switch(op)
    {
        case EPOLL_CTL_ADD:
        case EPOLL_CTL_MOD:
            {
                std::vector<EventWaiter::EWF_Desc> evs;
                
                bool is_level = (event->events & EPOLLET) == 0;
                for(unsigned int supported_ev : { EPOLLIN, EPOLLOUT })
                {
                    if(event->events & supported_ev)
                    {
                        evs.push_back({ supported_ev, is_level, event->data.u64 });
                    }
                }
                // always watch for event and hup
                evs.push_back({ EPOLLHUP, true, event->data.u64 });
                evs.push_back({ EPOLLERR, true, event->data.u64 });

                ret = epf->ew->SetEvents(f, evs);
                if(ret != 0)
                {
                    *_errno = EINVAL;
                }
            }
            break;

        case EPOLL_CTL_DEL:
            ret = epf->ew->DelEvents(f);
            if(ret != 0)
            {
                *_errno = ENOENT;
            }
            break;

        default:
            *_errno = EINVAL;
            ret = -1;
            break;
    }

    return ret;
}

int syscall_epoll_wait(int epfd, struct epoll_event *event, int n,
    const struct timespec *tout, int *_errno)
{
    ThreadDeletionPreventionGuard tdpg;
    auto [t, p] = GetCurrentThreadProcessForCore();
    if(!p)
    {
        *_errno = EFAULT;
        return -1;
    }
    if(!event)
    {
        *_errno = EFAULT;
        return -1;
    }
    if(epfd < 0)
    {
        *_errno = EBADF;
        return -1;
    }
    CriticalGuard cg(p->open_files.sl);
    if((size_t)epfd >= p->open_files.f.size())
    {
        *_errno = EBADF;
        return -1;
    }
    auto epff = p->open_files.f[epfd];
    if(!epff)
    {
        *_errno = EBADF;
        return -1;
    }
    if(epff->GetType() != FT_EventWaiter)
    {
        *_errno = EINVAL;
        return -1;
    }
    auto epf = std::static_pointer_cast<EventWaiterFile>(epff);

    auto epr = std::make_shared<EventWaiterResult>();
    if(!epr)
    {
        *_errno = ENOMEM;
        return -1;
    }

    auto ktout = tout ? (clock_cur() + *tout) : kernel_time_invalid();
    while(true)
    {
        epf->ew->Wait(ktout, epr);
        // handle early wakeups by re-waiting
        if(!epr->res.empty())   // if we have a result, then return
            break;
        if(kernel_time_is_valid(ktout) && (clock_cur() > ktout))    // if timed out, then return
            break;
        if(t && t->for_deletion)
        {
            return -1;      // thread deleted with ThreadDeletionPreventionGuard active
        }
    }

    /* update userspace results structure */
    int uidx = 0;
    auto sres = epr->GroupByUserdata();
    for(const auto &[opaque_user_data, cres] : sres)
    {
        if(uidx >= n)
        {
            break;
        }

        event[uidx].data.u64 = opaque_user_data;
        for(const auto &cres_ev : cres)
        {
            event[uidx].events |= cres_ev.ev_type;
        }

        uidx++;
    }

    return sres.size();
}

int syscall_poll(struct pollfd *fds, nfds_t nfds, const struct timespec *tout, int *_errno)
{
    if(!fds)
    {
        *_errno = EFAULT;
        return -1;
    }

    auto [t, p] = GetCurrentThreadProcessForCore();
    if(!p)
    {
        *_errno = EFAULT;
        return -1;
    }

    ThreadDeletionPreventionGuard tdpg;

    auto ew = std::make_shared<EventWaiter>();

    CriticalGuard cg(p->open_files.sl);
    for(nfds_t i = 0; i < nfds; i++)
    {
        auto pfd = &fds[i];
        pfd->revents = 0;

        if((size_t)pfd->fd >= p->open_files.f.size())
        {
            pfd->revents |= POLLNVAL;
        }
        else
        {
            auto f = p->open_files.f[pfd->fd];
            if(!f)
            {
                pfd->revents |= POLLNVAL;
            }
            else
            {
                std::vector<EventWaiter::EWF_Desc> evs;
                
                const bool is_level = true;
                for(unsigned int supported_ev : { POLLIN, POLLOUT })
                {
                    if(pfd->events & supported_ev)
                    {
                        evs.push_back({ supported_ev, is_level, (uint64_t)pfd->fd });
                    }
                }
                // always watch for event and hup
                evs.push_back({ POLLHUP, true, (uint64_t)pfd->fd });
                evs.push_back({ POLLERR, true, (uint64_t)pfd->fd });

                auto ret = ew->SetEvents(f, evs);
                if(ret != 0)
                {
                    pfd->revents |= POLLERR;
                }
            }
        }
    }
    cg.unlock();

    auto epr = std::make_shared<EventWaiterResult>();
    if(!epr)
    {
        *_errno = ENOMEM;
        return -1;
    }

    auto ktout = tout ? (clock_cur() + *tout) : kernel_time_invalid();
#if DEBUG_POLL
    klog("poll: begin wait\n");
#endif
    while(true)
    {
        ew->Wait(ktout, epr);
        // handle early wakeups by re-waiting
        if(!epr->res.empty())   // if we have a result, then return
            break;
        if(kernel_time_is_valid(ktout) && (clock_cur() > ktout))    // if timed out, then return
            break;
        if(t && t->for_deletion)
        {
            return -1;      // thread deleted with ThreadDeletionPreventionGuard active
        }
    }

    /* update userspace results structure */    
    auto sres = epr->GroupByUserdata();
    int nres = 0;
    for(nfds_t i = 0; i < nfds; i++)
    {
        auto iter = sres.find((uint64_t)fds[i].fd);
        if(iter != sres.end())
        {
            for(const auto &cres_ev : iter->second)
            {
                fds[i].revents |= cres_ev.ev_type;
            }
        }
        if(fds[i].revents)
            nres++;
    }
#if DEBUG_POLL
    klog("poll: end wait.  nres: %d\n", nres);
    for(nfds_t i = 0; i < nfds; i++)
    {
        klog("poll: %zu: %d = %u\n", i, fds[i].fd, fds[i].revents);
    }
#endif

    return nres;
}
