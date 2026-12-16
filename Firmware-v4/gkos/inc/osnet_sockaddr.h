#ifndef OSNET_SOCKADDR_H
#define OSNET_SOCKADDR_H

#include "_netinet_in.h"
#include "util.h"
#include <string>

/* C++ style comparison/hash functions for sockaddr variants
    which cannot be declared as a class hierarchy as they
    are exposed to userspace C code */

static inline sockaddr sockaddr_local_any(const sockaddr &v)
{
    sockaddr ret;
    ret.sa_family = v.sa_family;

    switch(v.sa_family)
    {
        case AF_INET:
            {
                auto sd = reinterpret_cast<const sockaddr_in *>(&v);
                auto dd = reinterpret_cast<sockaddr_in *>(&ret);
                dd->sin_port = sd->sin_port;
                dd->sin_addr.s_addr = 0UL;
            }
            break;

        case AF_UNIX:
            {
                auto sd = reinterpret_cast<const sockaddr_un *>(&v);
                auto dd = reinterpret_cast<sockaddr_un *>(&ret);
                // cannot have IPADDR_ANY equivalent for AF_UNIX
                memcpy(dd->sun_path, sd->sun_path, sizeof(dd->sun_path));
            }
            break;

        default:
            memset(ret.sa_data, 0, sizeof(ret.sa_data));
            break;
    }

    return ret;
}

struct sockaddr_proto
{
    unsigned int proto = 0;
    sockaddr local { 0 };

    struct sockaddr_proto local_any() const
    {
        sockaddr_proto ret;
        ret.proto = proto;
        ret.local = sockaddr_local_any(local);
        return ret;
    }
};

struct sockaddr_pair
{
    unsigned int proto = 0;
    sockaddr local { 0 }, remote { 0 };

    struct sockaddr_pair local_any() const
    {
        sockaddr_pair ret;
        ret.proto = proto;
        ret.local = sockaddr_local_any(local);
        ret.remote = remote;
        return ret;
    }

    operator sockaddr_proto() const
    {
        sockaddr_proto ret;
        ret.proto = proto;
        ret.local = local;
        return ret;
    }
};

static bool operator==(const sockaddr_in &lhs, const sockaddr_in &rhs)
{
    if(lhs.sin_addr.s_addr != rhs.sin_addr.s_addr)
        return false;
    if(lhs.sin_port != rhs.sin_port)
        return false;
    return true;
}

static bool operator==(const sockaddr_un &lhs, const sockaddr_un &rhs)
{
    return strncmp(lhs.sun_path, rhs.sun_path, sizeof(sockaddr_un::sun_path)) == 0;
}

static bool operator==(const sockaddr &lhs, const sockaddr &rhs)
{
    if(lhs.sa_family != rhs.sa_family)
        return false;
    switch(lhs.sa_family)
    {
        case AF_INET:
            {
                auto lhsd = reinterpret_cast<const sockaddr_in *>(&lhs);
                auto rhsd = reinterpret_cast<const sockaddr_in *>(&rhs);
                return *lhsd == *rhsd;
            }

        case AF_UNIX:
            {
                auto lhsd = reinterpret_cast<const sockaddr_un *>(&lhs);
                auto rhsd = reinterpret_cast<const sockaddr_un *>(&rhs);
                return *lhsd == *rhsd;
            }

        case AF_UNSPEC:
            return true;

        default:
            return memcmp(&lhs, &rhs, sizeof(sockaddr)) == 0;
    }
}

static bool operator==(const sockaddr_pair &lhs, const sockaddr_pair &rhs)
{
    if(lhs.proto != rhs.proto)
        return false;
    if(lhs.local != rhs.local)
        return false;
    if(lhs.remote != rhs.remote)
        return false;
    return true;
}

static bool operator==(const sockaddr_proto &lhs, const sockaddr_proto &rhs)
{
    if(lhs.proto != rhs.proto)
        return false;
    if(lhs.local != rhs.local)
        return false;
    return true;
}

namespace std
{
    template<> struct hash<sockaddr_in>
    {
        size_t operator()(const sockaddr_in &s) const noexcept
        {
            return hash_all(s.sin_addr.s_addr, s.sin_port);
        }
    };
    template<> struct equal_to<sockaddr_in>
    {
        bool operator()(const sockaddr_in &lhs, const sockaddr_in &rhs) const noexcept
        {
            return lhs == rhs;
        }
    };

    template<> struct hash<sockaddr_un>
    {
        size_t operator()(const sockaddr_un &s) const noexcept
        {
            return hash_all(s.sun_path);
        }
    };
    template<> struct equal_to<sockaddr_un>
    {
        bool operator()(const sockaddr_un &lhs, const sockaddr_un &rhs) const noexcept
        {
            return lhs == rhs;
        }
    };

    template<> struct hash<sockaddr>
    {
        size_t operator()(const sockaddr &s) const noexcept
        {
            switch(s.sa_family)
            {
                case AF_INET:
                    {
                        auto sd = reinterpret_cast<const sockaddr_in *>(&s);
                        return hash_all(*sd);
                    }
                    
                case AF_UNIX:
                    {
                        auto sd = reinterpret_cast<const sockaddr_un *>(&s);
                        return hash_all(*sd);
                    }

                case AF_UNSPEC:
                    return hash_all(AF_UNSPEC);

                default:
                    {
                        return hash_all(s.sa_family, s.sa_data);
                    }
            }
        }
    };

    template<> struct equal_to<sockaddr>
    {
        bool operator()(const sockaddr &lhs, const sockaddr &rhs) const noexcept
        {
            return lhs == rhs;
        }
    };

    template<> struct hash<sockaddr_pair>
    {
        size_t operator()(const sockaddr_pair &s) const noexcept
        {
            return hash_all(s.proto, s.local, s.remote);
        }
    };

    template<> struct hash<sockaddr_proto>
    {
        size_t operator()(const sockaddr_proto &s) const noexcept
        {
            return hash_all(s.proto, s.local);
        }
    };

    template<> struct equal_to<sockaddr_pair>
    {
        bool operator()(const sockaddr_pair &lhs, const sockaddr_pair &rhs) const noexcept
        {
            return lhs == rhs;
        }
    };

    template<> struct equal_to<sockaddr_proto>
    {
        bool operator()(const sockaddr_proto &lhs, const sockaddr_proto &rhs) const noexcept
        {
            return lhs == rhs;
        }
    };

    template<int nchars> struct hash<char[nchars]>
    {
        size_t operator()(const char (&s)[nchars]) const noexcept
        {
            std::size_t cur_hash = 0;
            size_t ptr = 0;
            while(ptr <= (nchars - 8))
            {
                auto ival = *reinterpret_cast<const uint64_t *>(&s[ptr]);
                hash_combine(cur_hash, ival);
                ptr += 8;
            }
            while(ptr <= (nchars - 4))
            {
                auto ival = *reinterpret_cast<const uint32_t *>(&s[ptr]);
                hash_combine(cur_hash, ival);
                ptr += 4;
            }
            while(ptr <= (nchars - 2))
            {
                auto ival = *reinterpret_cast<const uint16_t *>(&s[ptr]);
                hash_combine(cur_hash, ival);
                ptr += 2;
            }
            while(ptr < nchars)
            {
                auto ival = *reinterpret_cast<const uint8_t *>(&s[ptr]);
                hash_combine(cur_hash, ival);
                ptr += 1;
            }
            return cur_hash;
        }
    };
}

template <typename T> T& sockaddr_as(sockaddr &s)
{
    return reinterpret_cast<T &>(s);
}
template <typename T> const T& sockaddr_as(const sockaddr &s)
{
    return reinterpret_cast<const T &>(s);
}

static inline sockaddr_in make_sockaddr_in(uint32_t addr, uint16_t port)
{
    sockaddr_in ret;
    ret.sin_family = AF_INET;
    ret.sin_addr.s_addr = addr;
    ret.sin_port = port;
    return ret;
}

static inline size_t sockaddr_len(const sockaddr &s)
{
    switch(s.sa_family)
    {
        case AF_INET:
            return sizeof(sockaddr_in);
        case AF_UNIX:
            return sizeof(sockaddr_un);
        default:
            return sizeof(sockaddr);
    }
}

std::string sockaddr_ToString(const sockaddr_in &s);

static inline std::string sockaddr_ToString(const sockaddr_un &s)
{
    return std::string(s.sun_path);
}

static inline std::string sockaddr_ToString(const sockaddr &s)
{
    switch(s.sa_family)
    {
        case AF_INET:
            return sockaddr_ToString(sockaddr_as<sockaddr_in>(s));
        case AF_UNIX:
            return sockaddr_ToString(sockaddr_as<sockaddr_un>(s));
        default:
            return "unknown AF: " + std::to_string(s.sa_family);
    }
}

#endif
