#include "osnet.h"
#include "syscalls_int.h"
#include "process.h"

/* system wide list of sockets, specfied by a 5-ish-tuple:
    protocol (always)
    local:
        port/addr (AF_INET)
        sun_path (AF_UNIX)
    remote (if connected):
        port/addr (AF_INET)
        port/0 (AF_INET, INADDR_ANY)
        sun_path (AF_UNIX)

    allows multiple sockets per tuple _if_ SO_REUSEADDR/PORT
*/
static Spinlock s_bound_sockets, s_connected_sockets;
struct rr_socket_list
{
    std::list<WPSocket> scks;
    std::list<WPSocket>::iterator next = scks.end();

    rr_socket_list() = default;
    rr_socket_list(const rr_socket_list &other) : scks(other.scks), next(scks.end()) {}
    rr_socket_list(rr_socket_list &&other) : scks(std::move(other.scks)), next(scks.end()) {}
    rr_socket_list &operator=(const rr_socket_list &other)
    {
        if(this != &other)
        {
            scks = other.scks;
            next = scks.end();
        }
        return *this;
    }
    rr_socket_list &operator=(rr_socket_list &&other)
    {
        if(this != &other)
        {
            scks = std::move(other.scks);
            next = scks.end();
            other.next = other.scks.end();
        }
        return *this;
    }

    PSocket get_next()
    {
        while(!scks.empty())
        {
            if(next == scks.end())
                next = scks.begin();
            auto curv = next->lock();
            if(curv)
            {
                next++;
                return curv;
            }
            else
            {
                next = scks.erase(next);
            }
        }
        return nullptr;
    }

    void insert(PSocket sck)
    {
        scks.insert(next, sck);
    }

    int remove(PSocket sck)
    {
        bool removed = false;
        for(auto iter = scks.begin(); iter != scks.end();)
        {
            auto csck = iter->lock();
            if(!csck || csck == sck)
            {
                // either no entry or the one we wish to delete
                if(iter == next)
                {
                    if(next == scks.end())
                        next = scks.begin();
                    else
                        next++;
                }
                iter = scks.erase(iter);

                if(csck == sck)
                    removed = true;
            }
            else
            {
                iter++;
            }
        }

        if(removed)
        {
            if(scks.empty())
                return NET_OK;
            else
                return NET_ADDRINUSE;
        }
        else
        {
            return NET_NOTUS;
        }
    }
};

template <class T> using SocketList_t = std::unordered_map<T, rr_socket_list>;
using BoundSocketList_t = SocketList_t<sockaddr_proto>;
using ConnectedSocketList_t = SocketList_t<sockaddr_pair>;
static BoundSocketList_t bound_sockets;
static ConnectedSocketList_t connected_sockets;

template <class T> static PSocket _net_is_boundconnected(
    SocketList_t<T> &list,
    const T &addr, bool check_local_any)
{
    /* check actual address first */
    auto fval = list.find(addr);
    if(fval != list.end())
    {
        auto ret = fval->second.get_next();
        if(ret)
            return ret;
        else
        {
            // clean up stale bound_socket_list structures
            list.erase(fval);
        }
    }

    /* Then with local address set to IPADDR_ANY or AF's equivalent */
    if(!check_local_any)
        return nullptr;
    auto addr_any = addr.local_any();
    return _net_is_boundconnected(list, addr_any, false);
}

template <class T> static int _net_socket_addboundconnected(
    SocketList_t<T> &list,
    const T &addr, PSocket sck)
{
    auto iter = list.find(addr);
    if(iter != list.end())
    {
        iter->second.insert(sck);
    }
    else
    {
        rr_socket_list slist;
        slist.insert(sck);
        list[addr] = slist;
    }
    return NET_OK;
}

PSocket net_socket_is_bound(const sockaddr_proto &addr, bool check_local_any)
{
    CriticalGuard cg(s_bound_sockets);
    return _net_is_boundconnected(bound_sockets, addr, check_local_any);
}

PSocket net_socket_is_connected(const sockaddr_pair &addr)
{
    CriticalGuard cg(s_connected_sockets);
    // never accept IPADDR_ANY when processing packets for connected
    //  sockets
    return _net_is_boundconnected(connected_sockets, addr, false);
}

template <class T> static int _net_removelist(SocketList_t<T> &list,
    const T &addr, PSocket sck)
{
    auto iter = list.find(addr);
    if(iter == list.end())
    {
        return NET_NOTFOUND;
    }
    auto &rr = iter->second;
    auto rr_remret = rr.remove(sck);
    if(rr_remret == NET_OK)
    {
        // removal of the last entry
        list.erase(iter);
        return NET_OK;
    }
    else if(rr_remret == NET_ADDRINUSE)
    {
        // removal of an entry but others remain
        return NET_OK;
    }
    else
        return rr_remret;
}

int net_socket_unbind(const sockaddr_proto &addr, PSocket sck)
{
    CriticalGuard cg(s_bound_sockets);
    klog("net: socket: unbind %s\n", sockaddr_ToString(addr.local).c_str());
    return _net_removelist(bound_sockets, addr, sck);
}

int net_socket_disconnect(const sockaddr_pair &addr, PSocket sck)
{
    CriticalGuard cg(s_connected_sockets);
    klog("net: socket: disconnect %s -> %s\n", sockaddr_ToString(addr.local).c_str(),
        sockaddr_ToString(addr.remote).c_str());
    return _net_removelist(connected_sockets, addr, sck);
}

int net_socket_bind(const sockaddr_proto &addr, PSocket psck)
{
    CriticalGuard cg(s_bound_sockets);
    auto exist_sck = _net_is_boundconnected(bound_sockets, addr, true);
    int ret = 0;
    if(exist_sck)
    {
        /* both old and new sockets need to be reuseaddr */
        if(exist_sck->reuseaddr && psck->reuseaddr)
        {
            ret = _net_socket_addboundconnected(bound_sockets, addr, psck);
        }
        else
        {
            ret = NET_ADDRINUSE;
        }
    }
    else
    {
        ret = _net_socket_addboundconnected(bound_sockets, addr, psck);
    }

    klog("net: socket: bind %s %s\n", sockaddr_ToString(addr.local).c_str(),
        (ret == NET_OK) ? "succeeded" : "failed");
    return ret;
}

int net_socket_connect(const sockaddr_pair &addr, PSocket psck)
{
    CriticalGuard cg(s_connected_sockets);
    auto exist_sck = _net_is_boundconnected(connected_sockets, addr, true);
    int ret = 0;
    if(exist_sck)
    {
        /* reuseaddr does not apply to connected sockets */
        ret = NET_ADDRINUSE;
    }
    else
    {
        ret = _net_socket_addboundconnected(connected_sockets, addr, psck);
    }

    klog("net: socket: connect %s -> %s %s\n",
        sockaddr_ToString(addr.local).c_str(),
        sockaddr_ToString(addr.remote).c_str(),
        (ret == NET_OK) ? "succeeded" : "failed");
    return ret;
}

int net_deferred_return(int retval, int *_errno)
{
    if(retval == -2)
    {
        auto t = GetCurrentThreadForCore();
        while(!t->ss.Wait(SimpleSignal::Set, 0U))
        {
            if(t->for_deletion)
                return -1;
        }
        if(t->ss_p.ival1 != 0)
        {
            if(_errno)
                *_errno = t->ss_p.ival2;
        }
        return t->ss_p.ival1;
    }
    else
    {
        return retval;
    }
}

int Socket::BindAsync(const sockaddr *addr, socklen_t addrlen, int *_errno)
{
    *_errno = ENOTSUP;
    return -1;
}

int Socket::RecvFromAsync(SocketData *, int *_errno)
{
    *_errno = ENOTSUP;
    return -1;
}

int Socket::SendToAsync(const void *buf, size_t len, int flags,
    const struct sockaddr *dest_addr, socklen_t addrlen, int *_errno)
{
    *_errno = ENOTSUP;
    return -1;
}

int Socket::SendPendingData()
{
    return NET_NOTSUPP;
}

int Socket::ListenAsync(int backlog, int *_errno)
{
    *_errno = EOPNOTSUPP;
    return -1;
}

int Socket::AcceptAsync(sockaddr *addr, socklen_t *addrlen, int *_errno)
{
    *_errno = EOPNOTSUPP;
    return -1;
}

int Socket::CloseAsync(int *_errno)
{
    net_msg m;
    m.msg_type = net_msg::net_msg_type::CloseSocket;
    m.d = shared_from_this();
    return net_queue_msg(m);
}

void Socket::HandleWaitingReads()
{
    
}

bool Socket::SendToInt(const net_msg &)
{
    return false;
}

int Socket::CloseInt()
{
    return 0;
}

int syscall_socket(int domain, int type, int protocol, int *_errno)
{
    // sanity check arguments
    if(domain != AF_UNIX && domain != AF_INET)
    {
        *_errno = EAFNOSUPPORT;
        return -1;
    }

    if(protocol == 0)
    {
        if(domain == AF_UNIX)
            protocol = IPPROTO_RAW;
        else if(domain == AF_INET)
        {
            if(type == SOCK_RAW)
            {
                protocol = IPPROTO_RAW;
            }
            else if(type == SOCK_DGRAM)
            {
                protocol = IPPROTO_UDP;
            }
            else if(type == SOCK_STREAM)
            {
                protocol = IPPROTO_TCP;
            }
        }
    }

    std::shared_ptr<Socket> sck = nullptr;

    switch(domain)
    {
        case AF_INET:
            switch(protocol)
            {
                case IPPROTO_TCP:
                    switch(type)
                    {
                        case SOCK_STREAM:
                            {
                                auto tcpsck = TCPSocket::MakeSocket();
                                if(!tcpsck)
                                {
                                    klog("socket: couldn't create new TCPSocket\n");
                                    *_errno = ENOMEM;
                                    return -1;
                                }
                                tcpsck->is_dgram = false;
                                sck = tcpsck;
                            }

                            break;

                        default:
                            *_errno = EPROTOTYPE;
                            return -1;
                    }
                    break;

                case IPPROTO_UDP:
                    switch(type)
                    {
                        case SOCK_DGRAM:
                            {
                                auto udpsck = UDPSocket::MakeSocket();
                                if(!udpsck)
                                {
                                    klog("socket: couldn't create UDPSocket\n");
                                    *_errno = ENOMEM;
                                    return -1;
                                }
                                udpsck->is_dgram = true;
                                sck = udpsck;
                            }
                            break;

                        default:
                            *_errno = EPROTOTYPE;
                            return -1;
                    }
                    break;

                case IPPROTO_RAW:
                    switch(type)
                    {
                        case SOCK_RAW:
                            // TODO: sck = new RawSocket();
                            break;

                        default:
                            *_errno = EPROTOTYPE;
                            return -1;
                    }
                    break;

                default:
                    *_errno = EPROTONOSUPPORT;
                    return -1;
            }
            break;

        case AF_UNIX:
            *_errno = EPROTONOSUPPORT;
            return -1;

        default:
            *_errno = EAFNOSUPPORT;
            return -1;
    }

    if(!sck)
    {
        *_errno = EPROTOTYPE;
        return -1;
    }

    // get available sockfd
    auto p = GetCurrentProcessForCore();
    {
        CriticalGuard cg(p->open_files.sl);

        auto fildes = p->open_files.get_free_fildes();

        if(fildes == -1)
        {
            *_errno = EMFILE;
            return -1;
        }

        sck->sockfd = fildes;
        auto sfile = std::make_shared<SocketFile>(sck);
        p->open_files.f[fildes] = sfile;

        return fildes;
    }
}

int socket(int domain, int type, int protocol)
{
    int _errno = EOK;
    auto ret = syscall_socket(domain, type, protocol, &_errno);
    if(_errno)
        errno = _errno;
    return ret;
}

// TODO: have this return a shared_ptr and use ThreadDeletionPreventionGuards in the syscall
std::shared_ptr<Socket> fildes_to_sck(int fildes)
{
    auto p = GetCurrentProcessForCore();
    {
        CriticalGuard cg(p->open_files.sl);
        if(fildes < 0 || fildes >= GK_MAX_OPEN_FILES)
        {
            return nullptr;
        }
        if(p->open_files.f[fildes] == nullptr)
        {
            return nullptr;
        }
        if(p->open_files.f[fildes]->GetType() != FileType::FT_Socket)
        {
            return nullptr;
        }
        return reinterpret_cast<SocketFile *>(p->open_files.f[fildes].get())->sck;
    }
}

int syscall_bind(int sockfd, const sockaddr *addr, socklen_t addrlen, int *_errno)
{
    auto sck = fildes_to_sck(sockfd);
    if(!sck)
    {
        *_errno = EBADF;
        return -1;
    }
    if(!addr)
    {
        *_errno = EINVAL;
        return -1;
    }

    return net_deferred_return(sck->BindAsync(addr, addrlen, _errno), _errno);
}

int bind(int sockfd, const sockaddr *addr, socklen_t addrlen)
{
    return deferred_call(syscall_bind, sockfd, addr, addrlen).first;
}

int syscall_recvfrom(int sockfd, void *buf, size_t len, int flags,
    struct sockaddr *src_addr, socklen_t *addrlen, int *_errno)
{
    auto sck = fildes_to_sck(sockfd);
    if(!sck)
    {
        *_errno = EBADF;
        return -1;
    }
    if(!buf)
    {
        *_errno = EINVAL;
        return -1;
    }

    SocketData sd;
    sd.dlen = len;
    GetCurrentThreadForCore()->ss.Signal(SimpleSignal::Set, 0U);
    auto ret = net_deferred_return(sck->RecvFromAsync(&sd, _errno), _errno);
    if(ret >= 0)
    {
        sd.Unpacketize(buf, (size_t)ret);
        sd.Free();

        if(src_addr && addrlen)
        {
            memcpy(src_addr, &sd.other, std::min(*addrlen, sd.other_len));
        }
    }

    return ret;
}

ssize_t recvfrom(int sockfd, void *buf, size_t len, int flags,
    struct sockaddr *src_addr, socklen_t *addrlen)
{
    return deferred_call(syscall_recvfrom, sockfd, buf, len, flags, src_addr, addrlen).first;
}

ssize_t recvfrom(int sockfd, void *buf, size_t len, int flags,
    struct sockaddr *src_addr, socklen_t *addrlen, kernel_time until)
{
    return deferred_call(syscall_recvfrom, until, sockfd, buf, len, flags, src_addr, addrlen).first;
}

ssize_t recv(int sockfd, void *buf, size_t len, int flags)
{
    return recvfrom(sockfd, buf, len, flags, nullptr, nullptr);
}

int syscall_sendto(int sockfd, const void *buf, size_t len, int flags,
    const sockaddr *dest_addr, socklen_t addrlen, int *_errno)
{
    auto sck = fildes_to_sck(sockfd);
    if(!sck)
    {
        *_errno = EBADF;
        return -1;
    }
    if(!buf)
    {
        *_errno = EINVAL;
        return -1;
    }

    GetCurrentThreadForCore()->ss.Signal(SimpleSignal::Set, 0U);
    auto ret = net_deferred_return(sck->SendToAsync(buf, len, flags, dest_addr, addrlen, _errno), _errno);

    return ret;
}

ssize_t sendto(int sockfd, const void *buf, size_t len, int flags,
    const sockaddr *dest_addr, socklen_t addrlen)
{
    return deferred_call(syscall_sendto, sockfd, buf, len, flags, dest_addr, addrlen).first;
}

ssize_t send(int sockfd, const void *buf, size_t len, int flags)
{
    return sendto(sockfd, buf, len, flags, nullptr, 0);
}

int syscall_listen(int sockfd, int backlog, int *_errno)
{
    auto sck = fildes_to_sck(sockfd);
    if(!sck)
    {
        *_errno = EBADF;
        return -1;
    }
    
    return net_deferred_return(sck->ListenAsync(backlog, _errno), _errno);
}

int listen(int sockfd, int backlog)
{
    return deferred_call(syscall_listen, sockfd, backlog).first;
}

int syscall_accept(int sockfd, struct sockaddr *addr, socklen_t *addrlen, int *_errno)
{
    auto sck = fildes_to_sck(sockfd);
    if(!sck)
    {
        *_errno = EBADF;
        return -1;
    }

    // bring addr and addrlen into kernel
    sockaddr *kaddr = nullptr;
    socklen_t *kaddrlen = nullptr;
    if(addr && addrlen)
    {
        kaddr = (sockaddr *)malloc(std::min(*addrlen, (socklen_t)sizeof(sockaddr)));
        if(!kaddr)
        {
            *_errno = ENOMEM;
            return -1;
        }
        kaddrlen = (socklen_t *)malloc(sizeof(socklen_t));
        if(!kaddrlen)
        {
            free(kaddr);
            *_errno = ENOMEM;
            return -1;
        }

        *kaddrlen = *addrlen;
    }
    
    auto ret = net_deferred_return(sck->AcceptAsync(kaddr, kaddrlen, _errno), _errno);

    if(kaddr && kaddrlen)
    {
        if(ret == 0)
        {
            memcpy(addr, kaddr, std::min((size_t)*addrlen, (size_t)*kaddrlen));
            *addrlen = *kaddrlen;
        }
        free(kaddr);
        free(kaddrlen);
    }

    return ret;
}

int accept(int sockfd, struct sockaddr *addr, socklen_t *addrlen)
{
    return deferred_call(syscall_accept, sockfd, addr, addrlen).first;
}

#include "syscalls_int.h"
int close(int fd)
{
    // call twice, to allow graceful shutdown of socket if possible
    auto retpt1 = deferred_call(syscall_close1, fd).first;
    if(retpt1 != 0)
        return retpt1;
    return deferred_call(syscall_close2, fd).first;
}

int syscall_setsockopt(int sockfd, int level, int option_name, const void *opt_val, socklen_t opt_len,
    int *_errno)
{
    ThreadDeletionPreventionGuard tdpg;
    auto sck = fildes_to_sck(sockfd);
    if(!sck)
    {
        *_errno = EBADF;
        return -1;
    }

    switch(option_name)
    {
        case SO_REUSEADDR:
            if(sck->is_bound)
            {
                *_errno = EISCONN;
                return -1;
            }
            if(opt_len < sizeof(int))
            {
                *_errno = EINVAL;
                return -1;
            }
            if(!opt_val)
            {
                *_errno = EINVAL;
                return -1;
            }
            sck->reuseaddr = *(const int *)opt_val != 0;
            return 0;
    }

    *_errno = EINVAL;
    return -1;
}

int setsockopt(int sockfd, int level, int option_name, const void *opt_val, socklen_t opt_len)
{
    int _errno = 0;
    auto ret = syscall_setsockopt(sockfd, level, option_name, opt_val, opt_len, &_errno);
    if(_errno)
        errno = _errno;
    return ret;
}

ssize_t SocketData::Packetize(const void *buf, size_t len, size_t maxpacket)
{
    size_t n_sent = 0;
    doffset = 0;
    while(n_sent < len)
    {
        auto n_left = len - n_sent;
        auto n_packet = std::min(n_left, maxpacket);

        auto pbuf = net_allocate_pbuf(n_packet, NET_PBUF_POOL_SENDDATA);
        if(pbuf)
        {
            auto pdata = pbuf->Ptr(0);
            memcpy(pdata, &((char *)buf)[n_sent], n_packet);
            d.push_back(pbuf);
            n_sent += n_packet;
        }
        else
            break;
    }
    dlen = n_sent;

    if(!n_sent)
        return -1;
    else
        return (ssize_t)n_sent;
}

ssize_t SocketData::Unpacketize(void *buf, size_t n) const
{
    if(n > dlen)
    {
        klog("net: socketdata: unpacketize: n > dlen (%zu vs %zu)\n", n, dlen);
        return -1;
    }

    size_t n_recv = 0;
    auto cdoffset = doffset;
    auto dst = (char *)buf;
    for(const auto &pkt : d)
    {
        /* Skip any packets at the start that are not relevant */
        if(cdoffset >= pkt->GetSize())
        {
            cdoffset -= pkt->GetSize();
            continue;
        }

        auto pkt_size = pkt->GetSize() - cdoffset;
        if(pkt_size > (n - n_recv))
        {
            pkt_size = n - n_recv;
        }

        memcpy(&dst[n_recv], pkt->Ptr(cdoffset), pkt_size);
        n_recv += pkt_size;

        /* After the first incomplete packet, all the rest start at 0 */
        cdoffset = 0;
    }

    return n_recv;
}

int SocketData::Free()
{
    d.clear();
    return 0;
}

size_t Socket::_FreeSendBufSpace()
{
    size_t pbuf_lim = (net_pbuf_nfree(NET_PBUF_POOL_SENDDATA) * 75 / 100) * NET_MAX_PACKET_SIZE;
    size_t sck_lim = sendbufsize;
    return std::min(pbuf_lim, sck_lim);
}

size_t Socket::_FreeRecvBufSpace()
{
    size_t pbuf_lim = (net_pbuf_nfree(NET_PBUF_POOL_READDATA) * 75 / 100) * NET_MAX_PACKET_SIZE;

    /* Add up all packet sizes in the recv buffer */
    recv_packet *pkts[recv_packets.maxsize()];
    auto npkts = recv_packets.Peek(pkts, recv_packets.maxsize());
    size_t sck_size = 0;
    for(auto i = 0; i < npkts; i++)
    {
        sck_size += pkts[i]->buf->GetSize();
    }
    if(sck_size > sendbufsize)
        sck_size = sendbufsize;

    size_t sck_lim = sendbufsize - sck_size;

#if DEBUG_NET
    klog("net: socket: freerecvbufspace: pbuf_lim: %zu, sck_lim: %zu\n", pbuf_lim, sck_lim);
#endif

    return std::min(pbuf_lim, sck_lim);
}
