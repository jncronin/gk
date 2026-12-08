#include <osnet.h>
#include <unordered_map>
#include "thread.h"
#include "osqueue.h"

extern Spinlock s_rtt;

SRAM4_DATA static std::unordered_map<sockaddr_in, std::weak_ptr<UDPSocket>> bound_udp_sockets;
SRAM4_DATA static Spinlock s_udp;
static std::shared_ptr<UDPSocket> udp_is_bound(const sockaddr_in &addr, bool check_inaddr_any = true);
static std::shared_ptr<UDPSocket> _udp_is_bound(const sockaddr_in &addr, bool check_inaddr_any = true);

static bool can_rebind(const UDPSocket &cur_bound, const UDPSocket &new_bind);

std::shared_ptr<UDPSocket> udp_is_bound(const sockaddr_in &addr, bool check_inaddr_any)
{
    CriticalGuard cg(s_udp);
    return _udp_is_bound(addr, check_inaddr_any);
}

std::shared_ptr<UDPSocket> _udp_is_bound(const sockaddr_in &addr, bool check_inaddr_any)
{
    /* Check for actual address first */
    auto fval = bound_udp_sockets.find(addr);
    if(fval != bound_udp_sockets.end())
    {
        auto ret = fval->second.lock();
        if(!ret)
        {
            // clean-up stale sockets
            bound_udp_sockets.erase(fval);
        }
        else
        {
            return ret;
        }
    }

    if(!check_inaddr_any)
        return nullptr;
    
    auto addr_any = addr;
    addr_any.sin_addr.s_addr = 0UL;
    return _udp_is_bound(addr_any, false);
}

int net_handle_udp_packet(const IP4Packet &pkt)
{
    auto pc = pkt.contents->Ptr(0);

    // todo: checksum
    auto src_port = *reinterpret_cast<const uint16_t *>(&pc[0]);
    auto dest_port = *reinterpret_cast<const uint16_t *>(&pc[2]);
    [[maybe_unused]] auto len = ntohs(*reinterpret_cast<const uint16_t *>(&pc[4])) - NET_SIZE_UDP_HEADER;

    pkt.contents->AdjustStart(NET_SIZE_UDP_HEADER);

    // special case dhcpc connections
    if(dest_port == htons(68))
    {
        UDPPacket upkt { .src_port = src_port, .dest_port = dest_port,
            .contents = pkt.contents,
            .ippacket = pkt };
        return net_handle_dhcpc_packet(upkt);
    }

    // do we match a bound socket?
    sockaddr_in saddr;
    saddr.sin_family = AF_INET;
    saddr.sin_addr.s_addr = pkt.dest;
    saddr.sin_port = dest_port;

    auto sck = udp_is_bound(saddr);
    if(!sck)
    {
        return NET_NOTUS;
    }

    return sck->HandlePacket(pkt.contents, pkt.src, src_port);
}

int UDPSocket::BindAsync(const sockaddr *addr, socklen_t addrlen, int *_errno)
{
    if(addrlen != sizeof(sockaddr_in))
    {
        *_errno = EINVAL;
        return -1;
    }

    auto saddr = *reinterpret_cast<const sockaddr_in *>(addr);
    port = saddr.sin_port;

    if(saddr.sin_family != AF_INET)
    {
        *_errno = EINVAL;
        return -1;
    }

    auto already_bound_sck = udp_is_bound(saddr);
    if(already_bound_sck && !can_rebind(*already_bound_sck, *this))
    {
        *_errno = EADDRINUSE;
        port = 0;
        return -1;
    }

    bound_udp_sockets[saddr] = std::static_pointer_cast<UDPSocket>(shared_from_this());
    bound_addr = saddr.sin_addr.s_addr;

    return 0;
}

int UDPSocket::HandlePacket(pbuf_t buf, uint32_t src_addr, uint16_t src_port)
{
    CriticalGuard cg(sl);

    recv_packet rp;
    rp.buf = buf;
    rp.rptr = 0;
    rp.from = src_addr;
    rp.from_port = src_port;

    if(recv_packets.Write(rp))
    {
        HandleWaitingReads();
        return NET_KEEPPACKET;
    }
    else
    {
        return NET_NOMEM;
    }
}

int UDPSocket::RecvFromAsync(void *buf, size_t len, int flags,
    struct sockaddr *src_addr, socklen_t *addrlen, int *_errno)
{
    CriticalGuard cg(sl);

    read_waiting_thread rwt;
    rwt.t = GetCurrentThreadForCore();
    rwt.buf = buf;
    rwt.n = len;
    rwt.srcaddr = src_addr;
    rwt.addrlen = addrlen;

    if(!read_waiting_threads.Write(rwt))
    {
        *_errno = ENOMEM;
        return -1;
    }
    else
    {
        net_msg msg;
        msg.msg_type = net_msg::net_msg_type::HandleWaitingReads;
        msg.d = this;
        net_queue_msg(msg);
        return -2;
    }
}

int UDPSocket::SendToAsync(const void *buf, size_t len, int flags,
    const struct sockaddr *dest_addr, socklen_t addrlen, int *_errno)
{
    if(!dest_addr)
    {
        *_errno = EINVAL;
        return -1;
    }
    if(addrlen < sizeof(sockaddr_in))
    {
        *_errno = EINVAL;
        return -1;
    }
    if(len >= NET_UDP_MAX_PACKET)
    {
        *_errno = EMSGSIZE;
        return -1;
    }

    ThreadDeletionPreventionGuard tdpg;
    // bring the data into kernel space so it can be accessed by the kernel thread
    SocketData sd;
    if(dest_addr && addrlen)
    {
        addrlen = std::min(addrlen, (socklen_t)sizeof(sd.other));
        memcpy(&sd.other, dest_addr, addrlen);
        sd.other_len = addrlen;
    }
    else
    {
        sd.other_len = 0;
    }

    sd.Packetize(buf, len, NET_UDP_MAX_PACKET);

    if(sd.d.empty())
    {
        // out of space
        *_errno = EWOULDBLOCK;
        return -1;
    }

    // send to net thread
    net_msg msg;
    msg.msg_type = net_msg::net_msg_type::UDPSendDgram;
    msg.d = net_msg::senddata_t
    {
        .flags = flags,
        .t = GetCurrentThreadForCore(),
        .sck = this,
        .sd = sd
    };

    auto qret = net_queue_msg(msg);
    if(qret != NET_OK)
    {
        *_errno = net_ret_to_errno(qret);
        return -1;
    }

    return -2;
}

bool UDPSocket::SendToInt(const net_msg &m)
{
    CriticalGuard cg(sl);

    auto &msg = std::get<net_msg::senddata_t>(m.d);

    if(msg.sd.other.sa_family != AF_INET)
    {
        klog("net: udp: sendto(): unsupported address family: %d\n",
            msg.sd.other.sa_family);
    }
    auto ip4addr = (sockaddr_in *)&msg.sd.other;
    if(msg.sd.other_len < sizeof(sockaddr_in))
    {
        msg.t->ss_p.ival1 = -1;
        msg.t->ss_p.ival2 = EINVAL;
        msg.t->ss.Signal();
    }

    // if we are not bound to a port/addr, we need to choose the appropriate source address, and a random port
    IP4Route *route_ptr = nullptr;
    IP4Route route;
    if(!bound_addr.get() || !port)
    {
        IP4Addr targ_addr(ip4addr->sin_addr.s_addr);
        // we need to identify the appropriate route, and use the ip address of that route
        if(net_ip_get_route_for_address(targ_addr, &route) != NET_OK)
        {
            klog("net: udp: sendto: socket not bound and no route found for %s\n", targ_addr.ToString().c_str());
            return false;
        }
        route_ptr = &route; // may as well cache the route so no need to calculate later
        bound_addr = route.addr.addr;

        // now find a free port
        for(auto test_port = 1024u; test_port < 65000u; test_port++)
        {
            sockaddr_in test_addr;

            test_addr.sin_family = AF_INET;
            test_addr.sin_addr.s_addr = bound_addr;
            test_addr.sin_port = htons(test_port);

            auto csck = udp_is_bound(test_addr);
            if(!csck || can_rebind(*csck, *this))
            {
                // found an appropriate port
                bound_udp_sockets[test_addr] = std::static_pointer_cast<UDPSocket>(shared_from_this());
                port = test_addr.sin_port;
                break;
            }
        }

        if(!port)
        {
            klog("net: udp: sendto: socket not bound and free port not found\n");
            bound_addr = 0U;
            return false;
        }
        klog("net: udp: sendto: socket not bound - binding to %s:%u\n",
            bound_addr.ToString().c_str(), ntohs(port));
    }

    if(msg.sd.d.empty())
    {
        // no data
        msg.t->ss_p.ival1 = -1;
        msg.t->ss_p.ival2 = ENODATA;
        msg.t->ss.Signal();
        return false;
    }
    if(msg.sd.d.size() > 1)
    {
        klog("net: udp: warning: trying to send multi-packet dgram.  All packets after first will be dropped\n");
    }

    bool sret = false;
    size_t n_sent = 0;
    auto pkt_size = msg.sd.d[0]->GetSize();
    switch(msg.sd.other.sa_family)
    {
        case AF_INET:
            {
                auto ipaddr = (sockaddr_in *)&msg.sd.other;
                sret = net_udp_decorate_packet(msg.sd.d[0],
                    ipaddr->sin_addr.s_addr, ipaddr->sin_port,
                    bound_addr, port, true, route_ptr);
            }
            break;

        default:
            klog("net: udp: sendto(), unsupported address family: %d\n",
                msg.sd.other.sa_family);
            break;
    }

    if(sret)
    {
        n_sent += pkt_size;
        msg.t->ss_p.uval1 = n_sent;
        msg.t->ss.Signal();
    }
    else
    {
        msg.t->ss_p.ival1 = -1;
        msg.t->ss_p.ival2 = EFAULT;
        msg.t->ss.Signal();
    }
    return sret;        
}

int UDPSocket::CloseAsync(int *_errno)
{
    // Signals that a REUSEADDR socket can be rebound
    is_closing = true;
    return 0;
}

void net_udp_handle_sendto(const net_msg &m)
{
    std::get<net_msg::senddata_t>(m.d).sck->SendToInt(m);
}

bool net_udp_decorate_packet(pbuf_t buf, 
    const IP4Addr &dest, uint16_t dest_port,
    const IP4Addr &src, uint16_t src_port,
    bool release_buffer,
    const IP4Route *route)
{
    buf->AdjustStart(-8);
    auto hdr = buf->Ptr(0);
    *reinterpret_cast<uint16_t *>(&hdr[0]) = src_port;
    *reinterpret_cast<uint16_t *>(&hdr[2]) = dest_port;
    *reinterpret_cast<uint16_t *>(&hdr[4]) = htons(buf->GetSize());
    *reinterpret_cast<uint16_t *>(&hdr[6]) = 0;     // checksum optional for udp in ip4

    return net_ip_decorate_packet(buf, dest, src, IPPROTO_UDP, release_buffer, route);
}

bool can_rebind(const UDPSocket &cur_bound, const UDPSocket &new_bind)
{
    /* Allow rebind if both sockets are SO_REUSEADDR and the cur_bound socket is in the
        closing state */
    if(cur_bound.reuseaddr && new_bind.reuseaddr && cur_bound.is_closing)
    {
        return true;
    }
    else
    {
        return false;
    }
}

std::shared_ptr<UDPSocket> UDPSocket::MakeSocket()
{
    return std::shared_ptr<UDPSocket>(new UDPSocket());
}
