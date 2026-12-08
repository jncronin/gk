#ifndef EVENTWAITER_H
#define EVENTWAITER_H

#include "osmutex.h"
#include "kernel_time.h"
#include <map>
#include <vector>
#include <memory>

class File;
using PFile = std::shared_ptr<File>;
using WPFile = std::weak_ptr<File>;

class EventWaiterResult
{
    public:
        struct EWR_Desc
        {
            WPFile f;
            unsigned int ev_type;
            uint64_t opaque_user_data;
        };
    
        std::vector<EWR_Desc> res;

        std::map<uint64_t, std::vector<EWR_Desc>> GroupByUserdata() const;
};

using PEventWaiterResult = std::shared_ptr<EventWaiterResult>;

class EventWaiter : public std::enable_shared_from_this<EventWaiter>
{
    protected:
        Spinlock sl;
        struct timeout { kernel_time tout; PEventWaiterResult res; };
        std::unordered_map<id_t, timeout> waiting_threads;

    public:
        struct EWF_Desc
        {
            unsigned int ev_type;
            bool is_level;
            uint64_t opaque_user_data;
        };

        std::map<WPFile, std::vector<EWF_Desc>, std::owner_less<>> v;

        int Wait(kernel_time tout = kernel_time(), PEventWaiterResult res = nullptr);
        int Signal(PFile f, unsigned int ev_type, uint64_t opaque_user_data);
        int _Signal(PFile f, unsigned int ev_type, uint64_t opaque_user_data);

        int AddEvent(PFile f, unsigned int ev_type);
        int DelEvent(PFile f, unsigned int ev_type);

        int SetEvents(PFile f, const std::vector<EWF_Desc> &evs);
        int DelEvents(PFile f);
};

#endif
