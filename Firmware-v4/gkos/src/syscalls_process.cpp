#include "syscalls_int.h"
#include "process.h"
#include "elf.h"
#include "threadproclist.h"
#include <fcntl.h>
#include <sys/wait.h>
#include "gk_conf.h"
#include "supervisor.h"
#include "screen.h"

bool is_parent_of(id_t child, id_t parent);

int syscall_proccreate(const char *fname, const proccreate_t *proc_info, pid_t *pid, int *_errno)
{
    ADDR_CHECK_BUFFER_R(fname, 1);
    ADDR_CHECK_STRUCT_R(proc_info);
    if(pid)
    {
        ADDR_CHECK_STRUCT_W(pid);
    }

    // get last part of path to use as process name
    const char *pname = fname;
    auto lastslash = strrchr(fname, '/');
    if(lastslash && strlen(lastslash + 1))
        pname = lastslash + 1;

    // open the file
    auto fd = OpenFile(fname, O_RDONLY, 0, _errno);
    if(fd == nullptr)
    {
        klog("process_create: open(%s) failed %d\n", fname, _errno);
        return -1;
    }

    // create process object
    auto proc = Process::Create(pname, proc_info->is_priv != 0, GetCurrentPProcessForCore());
    if(!proc)
    {
        klog("process_create: Process::Create failed\n");
        *_errno = EFAULT;
        fd->Close(_errno);
        fd->Close2(_errno);
        return -1;
    }

    // parse elf file
    Thread::threadstart_t proc_ep;
    auto ret = elf_load_fildes(fd, *proc, &proc_ep);
    if(ret != 0)
    {
        klog("process_create: elf_load_fildes failed: ret: %d\n", ret);
        *_errno = EFAULT;
        Process::Kill(proc->id, -1);
        return -1;
    }

    // set arguments
    {
        CriticalGuard cg(proc->screen.sl);

        proc->screen.screen_pf = proc_info->pixel_format;
        proc->screen.screen_w = proc_info->screen_w;
        proc->screen.screen_h = proc_info->screen_h;
        proc->screen.screen_refresh = proc_info->screen_refresh;
        proc->screen.updates_each_frame = proc_info->screen_overwritten_each_frame;

        if(proc->screen.screen_w == 0)
            proc->screen.screen_w = GK_SCREEN_WIDTH;
        if(proc->screen.screen_w > GK_MAX_SCREEN_WIDTH)
            proc->screen.screen_w = GK_MAX_SCREEN_WIDTH;
        proc->screen.screen_w = (proc->screen.screen_w + 3) & ~3;

        if(proc->screen.screen_h == 0)
            proc->screen.screen_h = GK_SCREEN_HEIGHT;
        if(proc->screen.screen_h > GK_MAX_SCREEN_HEIGHT)
            proc->screen.screen_h = GK_MAX_SCREEN_HEIGHT;
        proc->screen.screen_h = (proc->screen.screen_h + 3) & ~3;

        proc->screen.cursor_x = proc->screen.screen_w / 2;
        proc->screen.cursor_y = proc->screen.screen_h / 2;

        /* Set default cursor */
        extern PFile f_cursor48;
        proc->screen.cursor_file = f_cursor48;
        proc->screen.cursor_w = 48;
        proc->screen.cursor_h = 48;
        proc->screen.cursor_stride = 48*4;
        proc->screen.cursor_pf = GK_PIXELFORMAT_ARGB8888;
        proc->screen.cursor_hx = 1;
        proc->screen.cursor_hy = 20;
        proc->screen.cursor_alpha = 0;

        /* Show cursor if some stick mouse input is enabled */
        if(proc_info->keymap.left_stick == GK_STICK_MOUSE ||
            proc_info->keymap.right_stick == GK_STICK_MOUSE ||
            proc_info->keymap.tilt_stick == GK_STICK_MOUSE ||
            proc_info->keymap.throttle_stick == GK_STICK_MOUSE)
        {
            proc->screen.cursor_alpha = 255;
        }

        if(!screen_refresh_valid(proc->screen.screen_refresh))
        {
            proc->screen.screen_refresh = GK_SCREEN_REFRESH;
        }
            
        if(proc->screen.screen_pf > GK_PIXELFORMAT_MAX)
            proc->screen.screen_pf = 0;

        if(proc->screen.updates_each_frame < 0 ||
            proc->screen.updates_each_frame >= 3)
        {
            proc->screen.updates_each_frame = 0;
        }
    }

    {
        CriticalGuard cg(proc->env.sl);
        proc->env.cwd = (proc_info->cwd != nullptr) ? std::string(proc_info->cwd) : "";
        for(auto i = 0; i < proc_info->argc; i++)
        {
            std::string carg(proc_info->argv[i]);
            proc->env.args.push_back(carg);
        }
    }

    // keymap
    proc->keymap = proc_info->keymap;

#if GK_OVERCLOCK_MHZ
    const unsigned int max_cpu_freq = GK_OVERCLOCK_MHZ * 1000000U;
#else
    const unsigned int max_cpu_freq = 1500000000U;
#endif
    if(proc_info->cpu_freq >= 400000000U && proc_info->cpu_freq <= max_cpu_freq)
    {
        proc->cpu_freq = proc_info->cpu_freq;
    }
    else
    {
        proc->cpu_freq = 1200000000U;
    }

    // Create startup thread
    auto t_t0 = Thread::Create(proc->name, proc_ep, nullptr, false, GK_PRIORITY_NORMAL, proc);
    if(!t_t0)
    {
        klog("process_create: Thread::Create failed\n");
        Process::Kill(proc->id, -1);
        return -1;
    }

    // Preload processdata, if set
    if(proc_info->processdata && proc_info->nprocessdata && proc_info->nprocessdata < GK_PROCESS_DATA_MAX)
    {
        ADDR_CHECK_BUFFER_R(proc_info->processdata, proc_info->nprocessdata);
        for(auto i = 0U; i < proc_info->nprocessdata; i++)
        {
            proc->userspace_data.d.push_back(proc_info->processdata[i]);
        }
    }

    // Return pid, if requested
    if(pid)
        *pid = proc->id;

    // Set with focus
    if(proc_info->with_focus)
    {
        SetFocusProcess(proc);
    }

    // Schedule thread
    sched.Schedule(t_t0);

    return 0;
}

int syscall_waitpid(pid_t pid, int *retval, int options, int *_errno)
{
    if(retval)
        ADDR_CHECK_STRUCT_W(retval);

    while(true)
    {
        // ensure pid is a child of ours
        auto pproc = ProcessList.Get(pid);
        auto cp = GetCurrentProcessForCore();
        if(!cp)
        {
            *_errno = EFAULT;
            return -1;
        }
        if(!is_parent_of(pid, cp->id))
        {
            klog("waitpid: request for a process (%d) which is not a child of the calling process (%d: %s)\n",
                pid, cp->id, cp->name.c_str());
            *_errno = ECHILD;
            return -1;
        }

        if(pproc.has_ended)
        {
            if(retval)
                *retval = pproc.retval;
            return pid;
        }
        {
            if(options & WNOHANG)
            {
                return 0;
            }
            else
            {
                {
                    CriticalGuard cg(pproc.v->sl);
                    pproc.v->waiting_threads.insert(GetCurrentThreadForCore()->id);
                }
                Block();
            }
        }
    }
}

pid_t syscall_get_proc_ppid(pid_t pid, int *_errno)
{
    auto p = ProcessList.Get(pid).v;
    if(p)
    {
        return p->id;
    }
    else
    {
        *_errno = ESRCH;
        return (pid_t)-1;
    }
}

int syscall_kill(pid_t pid, int sig, int *_errno)
{
    auto p = ProcessList.Get(pid).v;
    if(!p)
    {
        *_errno = ESRCH;
        return -1;
    }

    auto cp = GetCurrentProcessForCore();

    klog("kill: send %d to %s from %s\n", sig, p->name.c_str(),
        cp ? cp->name.c_str() : "unknown");

    switch(sig)
    {
        case SIGKILL:
        case SIGABRT:
            Process::Kill(pid, 128 + sig);
            break;

        default:
            break;
    }

    return 0;
}

int syscall_setwindowtitle(const char *title, int *_errno)
{
    klog("windowtitle: %s\n", title);

    auto p = GetCurrentProcessForCore();
    if(p)
    {
        CriticalGuard cg(p->sl);
        p->window_title = std::string(title);
        cg.unlock();

        extern WPProcess p_gksupervisor;
        Event ev;
        ev.type = Event::event_type_t::CaptionChange;
        auto pp_sup = p_gksupervisor.lock();
        if(pp_sup)
            pp_sup->events.Push(ev);
    }

    return 0;
}

bool is_parent_of(id_t child, id_t parent)
{
    if(child == parent)
        return true;
    {
        auto p = ProcessList.Get(child);
        if(!p.ppid)
            return false;
        child = p.ppid;
    }
    return is_parent_of(child, parent);
}

int syscall_getscreenmodeforprocess(pid_t pid, size_t *w, size_t *h, unsigned int *pf, int *refresh, int *_errno)
{
    // ensure we are a parent of pid
    auto pp = GetCurrentProcessForCore();
    if(pp == nullptr)
    {
        *_errno = EINVAL;
        return -1;
    }
    if(pid < 0)
    {
        *_errno = EINVAL;
        return -1;
    }
    if((id_t)pid != pp->id && !is_parent_of(pid, pp->id))
    {
        *_errno = EPERM;
        klog("syscall: invalid request for pid %d which is not a child of %d\n", pid, pp->id);
        return -1;
    }

    auto p = ProcessList.Get(pid);
    if(!p.v)
    {
        *_errno = EINVAL;
        return -1;
    }

    CriticalGuard cg(p.v->screen.sl);
    if(w)
    {
        ADDR_CHECK_STRUCT_W(w);
        *w = p.v->screen.screen_w;
    }
    if(h)
    {
        ADDR_CHECK_STRUCT_W(h);
        *h = p.v->screen.screen_h;
    }
    if(pf)
    {
        ADDR_CHECK_STRUCT_W(pf);
        *pf = p.v->screen.screen_pf;
    }
    if(refresh)
    {
        ADDR_CHECK_STRUCT_W(refresh);
        *refresh = p.v->screen.screen_refresh;
    }

    return 0;    
}

int syscall_getprocessname(pid_t pid, char *name, size_t len, int *_errno)
{
    // ensure we are a parent of pid
    auto pp = GetCurrentProcessForCore();
    if(pp == nullptr)
    {
        *_errno = EINVAL;
        return -1;
    }
    if(pid < 0)
    {
        *_errno = EINVAL;
        return -1;
    }
    if((id_t)pid != pp->id && !is_parent_of(pid, pp->id))
    {
        *_errno = EPERM;
        klog("syscall: invalid request for pid %d which is not a child of %d\n", pid, pp->id);
        return -1;
    }

    auto p = ProcessList.Get(pid);
    if(!p.v)
    {
        *_errno = EINVAL;
        return -1;
    }

    ADDR_CHECK_BUFFER_W(name, len);
    strncpy(name, p.v->name.c_str(), len);

    return 0;
}

int syscall_setsupervisorvisibleex(int visible, const gk_supervisor_visible_region *regs, size_t nregs,
    int *_errno)
{
    auto p = GetCurrentProcessForCore();
    if(!p)
    {
        *_errno = EINVAL;
        return -1;
    }
    if(!p->priv_overlay_fb)
    {
        *_errno = EPERM;
        return -1;
    }

    if(regs)
    {
        if(!visible)
        {
            *_errno = EINVAL;
            return -1;
        }

        ADDR_CHECK_BUFFER_R(regs, sizeof(regs[0]) * nregs);
    }

    supervisor_set_active(visible != 0, regs, nregs);
    return 0;
}

int syscall_setprocessdata(pid_t pid, const char *d, size_t len, int *_errno)
{
    if(!d)
    {
        *_errno = EINVAL;
        return -1;
    }

    if(len > GK_PROCESS_DATA_MAX)
    {
        *_errno = E2BIG;
        return -1;
    }

    auto pp = GetCurrentProcessForCore();
    if(pp == nullptr)
    {
        *_errno = EINVAL;
        return -1;
    }
    if(pid < 0)
    {
        *_errno = EINVAL;
        return -1;
    }
    if((id_t)pid != pp->id && !is_parent_of(pid, pp->id))
    {
        *_errno = EPERM;
        klog("syscall: invalid request for pid %d which is not a child of %d\n", pid, pp->id);
        return -1;
    }

    auto p = ProcessList.Get(pid);
    if(!p.v)
    {
        *_errno = EINVAL;
        return -1;
    }

    ADDR_CHECK_BUFFER_R(d, len);

    CriticalGuard cg(p.v->userspace_data.sl);
    p.v->userspace_data.d.clear();
    while(len--)
        p.v->userspace_data.d.push_back(*d++);
    return 0;
}

int syscall_getprocessdata(pid_t pid, char *d, size_t len, int *_errno)
{
    if(!d)
    {
        *_errno = EINVAL;
        return -1;
    }

    if(len > GK_PROCESS_DATA_MAX)
    {
        *_errno = E2BIG;
        return -1;
    }

    auto pp = GetCurrentProcessForCore();
    if(pp == nullptr)
    {
        *_errno = EINVAL;
        return -1;
    }
    if(pid < 0)
    {
        *_errno = EINVAL;
        return -1;
    }
    if((id_t)pid != pp->id && !is_parent_of(pid, pp->id))
    {
        *_errno = EPERM;
        klog("syscall: invalid request for pid %d which is not a child of %d\n", pid, pp->id);
        return -1;
    }

    auto p = ProcessList.Get(pid);
    if(!p.v)
    {
        *_errno = EINVAL;
        return -1;
    }

    ADDR_CHECK_BUFFER_W(d, len);

    CriticalGuard cg(p.v->userspace_data.sl);
    if(len > p.v->userspace_data.d.size())
        len = p.v->userspace_data.d.size();
    memcpy(d, p.v->userspace_data.d.data(), len);

    return (int)len;
}
