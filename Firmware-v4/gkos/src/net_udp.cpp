#include <osnet.h>
#include <unordered_map>
#include "thread.h"
#include "osqueue.h"

extern Spinlock s_rtt;

SRAM4_DATA static std::unordered_map<sockaddr_in, UDPSocket *> bound_udp_sockets;
SRAM4_DATA static Spinlock s_udp;

static bool can_rebind(const UDPSocket &cur_bound, const UDPSocket &new_bind);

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

    UDPSocket *sck = nullptr;

    {
        CriticalGuard cg(s_udp);
        auto fval = bound_udp_sockets.find(saddr);
        if(fval == bound_udp_sockets.end())
        {
            // try with matching IPADDR_ANY
            saddr.sin_addr.s_addr = 0UL;
            fval = bound_udp_sockets.find(saddr);
            if(fval == bound_udp_sockets.end())
            {
                return NET_NOTUS;
            }
            else
            {
                sck = fval->second;
            }
        }
        else
        {
            sck = fval->second;
        }
        if(!sck)
        {
            return NET_NOTUS;
        }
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

    {
        CriticalGuard cg(s_udp);

        // first check the IPADDR_ANY address is not bound for this port
        if(saddr.sin_addr.s_addr)
        {
            sockaddr_in any_addr = saddr;
            any_addr.sin_addr.s_addr = 0;
            auto any_iter = bound_udp_sockets.find(any_addr);
            if(any_iter != bound_udp_sockets.end())
            {
                if(!can_rebind(*any_iter->second, *this))
                {
                    *_errno = EADDRINUSE;
                    return -1;
                }
            }
        }
        auto iter = bound_udp_sockets.find(saddr);
        if(iter != bound_udp_sockets.end())
        {
            // already bound
            if(!can_rebind(*iter->second, *this))
            {
                *_errno = EADDRINUSE;
                return -1;
            }
        }

        bound_udp_sockets[saddr] = this;
        bound_addr = saddr.sin_addr.s_addr;

        return 0;
    }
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
        msg.msg_data.ipsck = this;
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
    if(len >= PBUF_SIZE - NET_SIZE_UDP)
    {
        *_errno = EMSGSIZE;
        return -1;
    }

    net_msg msg;
    msg.msg_type = net_msg::net_msg_type::UDPSendDgram;
    msg.msg_data.udpsend.buf = (char *)buf;
    msg.msg_data.udpsend.n = len;
    msg.msg_data.udpsend.flags = flags;
    msg.msg_data.udpsend.dest_addr = (sockaddr_in *)dest_addr;
    msg.msg_data.udpsend.addrlen = addrlen;
    msg.msg_data.udpsend.t = GetCurrentThreadForCore();
    msg.msg_data.udpsend.sck = this;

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
    // store to a packet
    CriticalGuard cg(sl);

    // if we are not bound to a port/addr, we need to choose the appropriate source address, and a random port
    IP4Route *route_ptr = nullptr;
    IP4Route route;
    if(!bound_addr.get() || !port)
    {
        IP4Addr targ_addr(m.msg_data.udpsend.dest_addr->sin_addr.s_addr);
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
            CriticalGuard cg2(s_udp);
            sockaddr_in test_addr_any, test_addr;
            test_addr_any.sin_family = AF_INET;
            test_addr_any.sin_addr.s_addr = 0;
            test_addr_any.sin_port = htons(test_port);

            test_addr.sin_family = AF_INET;
            test_addr.sin_addr.s_addr = bound_addr;
            test_addr.sin_port = htons(test_port);

            if(bound_udp_sockets.find(test_addr_any) ==
                bound_udp_sockets.end() &&
                bound_udp_sockets.find(test_addr) ==
                bound_udp_sockets.end())
            {
                // found an appropriate port
                bound_udp_sockets[test_addr] = this;
                port = test_addr.sin_port;
                break;
            }
        }

        if(!port)
        {
            klog("net: udp: sendto: socket not bound and free port not found\n");
            return false;
        }
        klog("net: udp: sendto: socket not bound - binding to %s:%u\n",
            bound_addr.ToString().c_str(), ntohs(port));
    }

    const auto &msg = m.msg_data.udpsend;
    auto pbuf = net_allocate_pbuf(msg.n);
    if(!pbuf)
    {
        // deferred return
        msg.t->ss_p.ival1 = -1;
        msg.t->ss_p.ival2 = ENOMEM;
        msg.t->ss.Signal();
        return false;
    }

    auto data = pbuf->Ptr(0);
    {
        //SharedMemoryGuard(msg.buf, msg.n, true, false);
        memcpy(data, msg.buf, msg.n);
    }

    bool sret;
    {
        //SharedMemoryGuard(msg.dest_addr, sizeof(sockaddr_in), true, false);
        sret = net_udp_decorate_packet(pbuf,
            msg.dest_addr->sin_addr.s_addr, msg.dest_addr->sin_port,
            bound_addr, port, true, route_ptr);
    }
    if(sret)
    {
        msg.t->ss_p.uval1 = msg.n;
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
    m.msg_data.udpsend.sck->SendToInt(m);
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
