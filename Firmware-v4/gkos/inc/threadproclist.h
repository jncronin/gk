#ifndef THREADLIST_H
#define THREADLIST_H

#include "osspinlock.h"
#include <memory>
#include <map>
#include <ranges>
#include <vector>
#include "ostypes.h"

class Thread;
class Process;
class Mutex;
class Condition;
class RwLock;
class UserspaceSemaphore;
class Barrier;

template <class T, class ret_T> struct ThreadProcListMember
{
    using PT = std::shared_ptr<T>;
    PT v{};
    ret_T retval = (ret_T)0;
    bool has_ended = false;

    typedef T value_type;
    typedef PT pointer_type;
    typedef ret_T return_type;

    operator PT() { return v; }
};

struct ProcessListMember : public ThreadProcListMember<Process, int>
{
    id_t ppid = 0;
};

using ThreadListMember = ThreadProcListMember<Thread, void *>;

template <class T> class IDList
{    
    public:
        std::map<id_t, T> list;
        id_t next_id = 1;

    public:
        Spinlock sl;

        id_t _register(T v)
        {
            auto ret = next_id;
            list[next_id++] = v;
            return ret;
        }

        id_t Register(T v)
        {
            CriticalGuard cg(sl);
            return _register(v);
        }

        T _get(id_t id)
        {
            if(!id)
                return T();
            auto iter = list.find(id);
            if(iter == list.end())
            {
                return T();
            }
            return iter->second;
        }

        T Get(id_t id)
        {
            if(!id)
                return T();
            CriticalGuard cg(sl);
            return _get(id);
        }

        bool _exists(id_t id)
        {
            if(!id)
                return false;
            auto iter = list.find(id);
            return iter != list.end();
        }

        bool Exists(id_t id)
        {
            if(!id)
                return false;
            CriticalGuard cg(sl);
            return _exists(id);
        }

        T _delete(id_t id)
        {
            auto iter = this->list.find(id);
            if(iter == this->list.end())
            {
                return T();
            }
            else
            {
                auto ret = iter->second;
                this->list.erase(iter);
                return ret;
            }
        }

        void Delete(id_t id)
        {
            CriticalGuard cg(this->sl);
            auto iter = this->list.find(id);
            if(iter == this->list.end())
            {
                return;
            }
            // ensure the destructor is called outside the lock
            auto val = iter->second;
            this->list.erase(iter);
            cg.unlock();
        }

        std::vector<id_t> _All()
        {
            auto keys = std::views::keys(this->list);
            return std::vector<id_t>(keys.begin(), keys.end());
        }

        std::vector<id_t> All()
        {
            CriticalGuard cg(this->sl);
            return _All();
        }
};

template <typename T> class TIDList : public IDList<T>
{
    public:
        using PT = T::pointer_type;

        template <class... Args> PT Create(Args... a)
        {
            auto p = std::make_shared<typename T::value_type>(a...);
            T container_val;
            container_val.v = p;
            
            p->id = this->Register(container_val);
            return p;
        }

        void _setexitcode(id_t id, const T::return_type &ret)
        {
            auto iter = this->list.find(id);
            if(iter != this->list.end())
            {
                //iter->second.v = nullptr;
                iter->second.retval = ret;
                iter->second.has_ended = true;
            }
        }

        void SetExitCode(id_t id, const T::return_type &ret)
        {
            CriticalGuard cg(this->sl);
            _setexitcode(id, ret);
        }

        /* Don't remove the return value, parent etc, but do delete the
            pointer */
        void Release(id_t id)
        {
            CriticalGuard cg(this->sl);
            auto iter = this->list.find(id);
            if(iter == this->list.end())
            {
                return;
            }

            // delete member outside lock
            PT member = nullptr;
            std::swap(iter->second.v, member);
            cg.unlock();
            member = nullptr;
        }
};

template <typename T> class PIDList : public TIDList<T>
{
    public:
        void _setppid(id_t id, id_t ppid)
        {
            auto iter = this->list.find(id);
            if(iter != this->list.end())
            {
                //iter->second.v = nullptr;
                iter->second.ppid = ppid;
            }
        }

        void SetPPID(id_t id, id_t ppid)
        {
            CriticalGuard cg(this->sl);
            _setppid(id, ppid);
        }
};

template <typename T> class SyncPrimIDList : public IDList<std::shared_ptr<T>>
{
    public:
        using PT = std::shared_ptr<T>;
        
        template <class... Args> PT Create(Args... a)
        {
            auto p = std::make_shared<T>(a...);
            p->id = this->Register(p);
            return p;
        }
};

using ThreadList_t = TIDList<ThreadListMember>;
using ProcessList_t = PIDList<ProcessListMember>;
using MutexList_t = SyncPrimIDList<Mutex>;
using CondList_t = SyncPrimIDList<Condition>;
using RwLockList_t = SyncPrimIDList<RwLock>;
using UserspaceSemaphoreList_t = SyncPrimIDList<UserspaceSemaphore>;
using BarrierList_t = SyncPrimIDList<Barrier>;

extern ThreadList_t ThreadList;
extern ProcessList_t ProcessList;
extern MutexList_t MutexList;
extern CondList_t ConditionList;
extern RwLockList_t RwLockList;
extern UserspaceSemaphoreList_t UserspaceSemaphoreList;
extern BarrierList_t BarrierList;

#endif
