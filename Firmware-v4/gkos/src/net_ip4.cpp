#include <osnet.h>
#include <osmutex.h>
#include <map>
#include <vector>
#include <limits>
#include "thread.h"

//#define DEBUG_IP4 1

extern Spinlock s_rtt;

SRAM4_DATA static Spinlock s_ips;
SRAM4_DATA static std::vector<IP4Address> ourips;
SRAM4_DATA static std::map<IP4Addr, IP4Address> ipcache;

SRAM4_DATA static Spinlock s_routes;
SRAM4_DATA static std::vector<IP4Route> routes;

int net_handle_ip4_packet(const EthernetPacket &epkt)
{
    auto buf = epkt.contents->Ptr(0);

    auto protocol = buf[9];
    auto version = buf[0] >> 4;
    if(version != 4)
    {
        return NET_NOTSUPP;
    }
    auto src = IP4Addr(&buf[12]);
    auto dest = IP4Addr(&buf[16]);

    if(src != 0xffffffffU && epkt.src != HwAddr::multicast)
    {
        // save to ARP
        net_arp_add_host(src, epkt.src);
    }

    [[maybe_unused]] auto total_len = ntohs(*reinterpret_cast<const uint16_t *>(&buf[2]));
    auto ihl = buf[0] & 0xf;
    auto header_len = static_cast<uint16_t>(ihl * 4);
    [[maybe_unused]] auto frag_offset = (ntohs(*reinterpret_cast<const uint16_t *>(&buf[6])) & 0x1fffu) * 8;


    // checksum
    auto csum_calc = net_ip_complete_checksum(net_ip_calc_checksum(buf, header_len));
    if(csum_calc != 0xffff)
    {
        // silently drop
#if DEBUG_IP4
        __asm__ volatile ("bkpt \n" ::: "memory");
#endif
        return NET_OK;
    }

#if DEBUG_IP4
    {
        CriticalGuard cg(s_rtt);
        SEGGER_RTT_printf(0, "net: ip: version: %u, protocol: %u, src: %s, dest: %s\n",
            version, protocol, src.ToString().c_str(), dest.ToString().c_str());
    }
#endif

    bool is_us = false;
    if(dest.get() == 0xffffffff)
    {
        is_us = true;
        dest = net_ip_get_address(epkt.iface);
        if(dest.get() == 0UL)
            dest = 0xffffffffUL;
    }
    else if(auto iter = ipcache.find(dest); iter != ipcache.end())
    {
        is_us = true;
        dest = iter->second.addr;
    }
    else
    {
        for(const auto &t : ourips)
        {
            if(IP4Addr::Compare(t.addr, dest, t.nm))
            {
                ipcache[dest] = t;
                is_us = true;
                dest = t.addr;
                break;
            }
            else if(t.Broadcast() == dest)
            {
                // is broadcast to us
                ipcache[dest] = t;
                is_us = true;
                dest = t.addr;
                break;
            }
        }
    }
    if(!is_us &&
        protocol == IPPROTO_UDP &&
        epkt.dest != HwAddr::multicast &&
        net_ip_get_address(epkt.iface) == 0U)
    {
        // special case unicast udp until we get an ip address (RFC 2131 p10)
        is_us = true;
    }
    
    if(!is_us)
        return NET_NOTUS;

    if(total_len > epkt.contents->GetSize())
    {
        klog("net: ip: total_len: %u > packet size: %zu\n", total_len, epkt.contents->GetSize());
    }
    if(frag_offset)
    {
        klog("net: ip: frag_offset not zero: %u\n", frag_offset);
    }
    if(total_len < epkt.contents->GetSize())
    {
        // handle packets with padding
        epkt.contents->SetSize(total_len);
    }

    epkt.contents->AdjustStart(header_len);
    
    IP4Packet ipkt { .src = src, .dest = dest, .protocol = protocol,
        .contents = epkt.contents, .epacket = epkt };
    
    switch(protocol)
    {
        case IPPROTO_ICMP:
            return net_handle_icmp_packet(ipkt);

        case IPPROTO_TCP:
            return net_handle_tcp_packet(ipkt);

        case IPPROTO_UDP:
            return net_handle_udp_packet(ipkt);
    }
    return NET_NOTSUPP;
}

IP4Addr::IP4Addr(uint32_t val) : v(val) {}

IP4Addr::IP4Addr(uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
#if BYTE_ORDER == BIG_ENDIAN
/** Set an IP address given by the four byte-parts */
    v = (((a) & 0xff) << 24) |
                        (((b) & 0xff) << 16) |
                        (((c) & 0xff) << 8)  |
                        ((d) & 0xff);
#else
/** Set an IP address given by the four byte-parts.
    Little-endian version that prevents the use of htonl. */
    v = (((d) & 0xff) << 24) |
                        (((c) & 0xff) << 16) |
                        (((b) & 0xff) << 8)  |
                        ((a) & 0xff);
#endif
}

bool IP4Addr::operator==(const uint32_t &other) const
{
    return v == other;
}

bool IP4Addr::operator<(const IP4Addr &other) const
{
    return v < other.v;
}

bool IP4Addr::operator==(const IP4Addr &other) const
{
    return v == other.v;
}

bool IP4Addr::Compare(IP4Addr a, IP4Addr b, IP4Addr mask)
{
    return (a.v & mask.v) == (b.v & mask.v);
}

IP4Addr::IP4Addr(const char *_v)
{
    v = *reinterpret_cast<const uint32_t *>(_v);
}

void IP4Addr::ToString(char *buf) const
{
    sprintf(buf, "%" PRIu32 ".%" PRIu32 ".%" PRIu32 ".%" PRIu32, 
        v & 0xff, (v >> 8) & 0xff, (v >> 16) & 0xff, (v >> 24) & 0xff);
}

std::string IP4Addr::ToString() const
{
    char buf[16];
    ToString(buf);
    return std::string(buf);
}

IP4Addr::operator uint32_t() const
{
    return v;
}

uint32_t IP4Addr::get() const
{
    return v;
}

IP4Addr IP4Address::Broadcast() const
{
    return addr | (~nm);
}

int net_set_ip_address(const IP4Address &addr)
{
    net_msg m;
    m.msg_type = net_msg::net_msg_type::SetIPAddress;
    m.d = addr;
    return net_queue_msg(m);
}

void net_ip_handle_set_ip_address(const net_msg &m)
{
    CriticalGuard cg(s_ips);
    auto ipr = std::get<IP4Address>(m.d);
    ourips.push_back(ipr);
    cg.unlock();

    ipr.iface->SendMessage({ .msg_type = netiface_msg::netiface_msg_type::IPAssigned,
        .addr = ipr.addr });
}

int net_delete_ip_address_for_iface(const NetInterface *iface)
{
    net_msg m;
    m.msg_type = net_msg::net_msg_type::DeleteIPAddressForIface;
    IP4Address ip4addr;
    ip4addr.iface = (NetInterface *)iface;
    m.d = ip4addr;
    return net_queue_msg(m);
}

void net_ip_handle_delete_ip_address_for_iface(const net_msg &m)
{
    CriticalGuard cg(s_ips);
    auto iface = std::get<IP4Address>(m.d).iface;
    for(auto iter = ourips.begin(); iter != ourips.end();)
    {
        if(iter->iface == iface)
            iter = ourips.erase(iter);
        else
            iter++;
    }
}

size_t net_ip_get_addresses(IP4Address *out, size_t nout, const NetInterface *iface)
{
    CriticalGuard cg(s_ips);
    size_t ret = 0;
    for(const auto &ip : ourips)
    {
        if(ret >= nout)
            return ret;

        if(!iface || iface == ip.iface)
            out[ret++] = ip;
    }
    return ret;
}

IP4Addr net_ip_get_address(const NetInterface *iface)
{
    CriticalGuard cg(s_ips);
    for(const auto &ip : ourips)
    {
        if(ip.iface == iface)
        {
            return ip.addr;
        }
    }
    return IP4Addr(0U);
}

bool net_ip_decorate_packet(pbuf_t buf,
    const IP4Addr &dest, const IP4Addr &src,
    uint8_t protocol,
    const IP4Route *route)
{
    IP4Route calcroute;
    auto _route = route;
    // get route for dest
    if(!route)
    {
        if(net_ip_get_route_for_address(dest, &calcroute) != NET_OK)
        {
            return false;
        }
        _route = &calcroute;
    }

    // if src is ipaddr any then rewrite with the one from route
    auto src_val = src;
    if(src == 0U)
    {
        src_val = _route->addr.addr;
    }

    auto datalen = buf->GetSize();
    buf->AdjustStart(-20);
    auto hdr = buf->Ptr(0);

    hdr[0] = (4UL << 4) | 5UL;
    hdr[1] = 0;
    *reinterpret_cast<uint16_t *>(&hdr[2]) = htons(datalen + 20);
    *reinterpret_cast<uint16_t *>(&hdr[4]) = 0;     // ID
    *reinterpret_cast<uint16_t *>(&hdr[6]) = 0;     // fragments
    hdr[8] = 64UL;
    hdr[9] = protocol;
    *reinterpret_cast<uint16_t *>(&hdr[10]) = 0;    // checksum
    *reinterpret_cast<uint32_t *>(&hdr[12]) = src_val;
    *reinterpret_cast<uint32_t *>(&hdr[16]) = dest;

    *reinterpret_cast<uint16_t *>(&hdr[10]) = net_ip_calc_checksum(hdr, 20);

    net_ip_get_hardware_address_and_send(buf, dest, _route);

    return true;
}

int net_ip_get_hardware_address_and_send(pbuf_t buf,
    const IP4Addr &dest,
    const IP4Route *route)
{
    // do we need to use a gateway?
    IP4Addr actdest = (route->addr.addr == route->addr.gw) ? dest : route->addr.gw;

    if(actdest != dest)
    {
        klog("net: message through gateway (%s via %s):\n", dest.ToString().c_str(), actdest.ToString().c_str());
    }

    HwAddr hwaddr;
    if(net_ip_get_hardware_address(actdest, &hwaddr) == NET_OK)
    {
        // decorate and send direct

#if DEBUG_NET
        klog("net: send direct size %u to %s as hwaddr is known (%s)\n", buf->GetSize(),
            actdest.ToString().c_str(), hwaddr.ToString().c_str());
#endif

        route->addr.iface->SendEthernetPacket(buf, hwaddr, IPPROTO_IP);
        return NET_OK;
    }
    else
    {
        // send arp request with promise to send
        net_msg msg;
        msg.msg_type = net_msg::net_msg_type::ArpRequestAndSend;
        msg.d = net_msg::arp_request_t {
            .buf = buf,
            .iface = route->addr.iface,
            .addr = actdest,
        };

#if DEBUG_NET
        klog("net: arp request sent for %s, queueing message of length %u\n",
            actdest.ToString().c_str(), buf->GetSize());
#endif

        net_queue_msg(msg);

        return NET_DEFER;
    }
}

int net_ip_add_route(const IP4Route &route)
{
    CriticalGuard cg(s_routes);
    routes.push_back(route);
    return NET_OK;
}

int net_ip_delete_routes_for_iface(const NetInterface *iface)
{
    CriticalGuard cg(s_routes);
    for(auto iter = routes.begin(); iter != routes.end();)
    {
        if(iter->addr.iface == iface)
        {
            iter = routes.erase(iter);
        }
        else
        {
            iter++;
        }
    }
    return 0;
}

static int net_ip_get_route_for_address_int(const IP4Addr &addr, IP4Route *route, int niter = 0)
{
    const IP4Route *best_route = nullptr;
    int cur_metric = std::numeric_limits<int>::max();

    if(niter > 32)
    {
        klog("net: ip_get_route_for_address_int: potential infinite recursion for %s\n",
            addr.ToString().c_str());
        return NET_NOROUTE;
    }

    for(const auto &r : routes)
    {
        if(r.addr.iface->GetLinkActive())
        {
            if(IP4Addr::Compare(addr, r.addr.addr, r.addr.nm) && r.metric < cur_metric)
            {
                cur_metric = r.metric;
                best_route = &r;
            }
        }
    }

    if(!best_route)
    {
        return NET_NOROUTE;
    }

    if(best_route->addr.gw == 0U)
    {
        // found a direct route.  Set the target as the gateway in ret
        route->metric = cur_metric;
        route->addr.iface = best_route->addr.iface;
        route->addr.addr = net_ip_get_address(route->addr.iface);
        route->addr.gw = addr;
        route->addr.nm = best_route->addr.nm;
        return NET_OK;
    }
    else
    {
        // find the route to the gateway
        return net_ip_get_route_for_address_int(best_route->addr.gw, route, niter + 1);
    }
}

int net_ip_get_route_for_address(const IP4Addr &addr, IP4Route *route)
{
    // parse routing table, resolving gateways as we go
    CriticalGuard cg(s_routes);
    return net_ip_get_route_for_address_int(addr, route);
}

uint32_t net_ip_calc_partial_checksum(const char *data, size_t n, uint32_t csum)
{
    auto d = reinterpret_cast<const uint16_t *>(data);

    while(n > 1)
    {
        csum += *d++;
        n -= 2;
    }
    if(n)
    {
        csum += (*d) & htons(0xff00);
    }
    return csum;
}

uint16_t net_ip_complete_checksum(uint32_t csum)
{
    // add carry bits
    while(csum >> 16)
    {
        csum = (csum & 0xffff) + (csum >> 16);
    }
    // 1s complement
    csum = ~csum;
    return static_cast<uint16_t>(csum & 0xffff);
}

uint16_t net_ip_calc_checksum(const char *data, size_t n)
{
    return net_ip_complete_checksum(
        net_ip_calc_partial_checksum(data, n)
    );
}

IP4Socket::IP4Socket(bool _is_dgram) : is_dgram(_is_dgram)
{ 
    bound_addr.local.sa_family = AF_INET; 
    bound_addr.remote.sa_family = AF_INET;
}

void IP4Socket::HandleWaitingReads()
{
    // we should have the spinlock at this point

    // we need to match a packet with an incoming request
    //  request size can be bigger than a packet, the same or less
    //  for dgrams, we only receive at most one packet

    read_waiting_thread rwt;
    while(read_waiting_threads.Peek(&rwt) && !recv_packets.empty())
    {
        rwt.sd->doffset = 0;
        size_t nread = 0L;
        bool has_data = false;

        recv_packet * rp;
        while(recv_packets.Peek(&rp))
        {
            has_data = true;

            /* Need to handle recvfrom() with length 0.  For dgrams this causes
                the received message to be deleted from the socket queue */

            // Work out an offset for the first packet, if neccessary
            if(rp->rptr)
            {
                if(rwt.sd->d.empty())
                {
                    rwt.sd->doffset = rp->rptr;
                }
                else
                {
                    // this is an error - the packets after the first in the buffer
                    //  should not have rptr set
                    klog("net: socket: non-initial packet with rptr set\n");
                    rwt.sd->d.clear();
                    rwt.sd->dlen = 0;
                    rwt.t->ss_p.ival1 = -1;
                    rwt.t->ss_p.ival2 = EPERM;
                    rwt.t->ss.Signal();
                    return;
                }
            }

            // store the packet to the output buffer
            rwt.sd->d.push_back(rp->buf);

            auto pkt_size = rp->buf->GetSize() - rp->rptr;
            auto buf_size = rwt.sd->dlen - nread;

            auto to_read = std::min(pkt_size, buf_size);
            rp->rptr += to_read;
            nread += to_read;

            // store the from location, if any
            sockaddr_as<sockaddr_in>(rwt.sd->other) = sockaddr_as<sockaddr_in>(rp->from);

            /* This packet can be removed from the queue if:
                It is a dgram
                or
                It has been completely consumed by the read */
            if(is_dgram || rp->rptr >= rp->buf->GetSize())
            {
                recv_packets.Pop();
            }

            if(nread >= rwt.sd->dlen)
            {
                break;
            }

            if(is_dgram)
                break;  // only one packet, else we may conflate packets from different peers
        }

        if(has_data)
        {
            // can return something to the waiting thread, maybe even 0 if that was requested
#if DEBUG_NET
            klog("net: transfer read packet of size %zu to process\n", nread);
#endif

            rwt.sd->dlen = nread;
            rwt.t->ss_p.uval1 = nread;
            rwt.t->ss.Signal();

            // remove this request
            read_waiting_threads.Pop();
        }
    }

    if(recv_packets.empty())
        ev_in.Signal(false);
}

in_addr_t &IP4Socket::local_addr()
{
    return sockaddr_as<sockaddr_in>(bound_addr.local).sin_addr.s_addr;
}

in_addr_t &IP4Socket::remote_addr()
{
    return sockaddr_as<sockaddr_in>(bound_addr.remote).sin_addr.s_addr;
}

uint16_t &IP4Socket::local_port()
{
    return sockaddr_as<sockaddr_in>(bound_addr.local).sin_port;
}

uint16_t &IP4Socket::remote_port()
{
    return sockaddr_as<sockaddr_in>(bound_addr.remote).sin_port;
}

sockaddr_in &IP4Socket::local()
{
    return sockaddr_as<sockaddr_in>(bound_addr.local);
}

sockaddr_in &IP4Socket::remote()
{
    return sockaddr_as<sockaddr_in>(bound_addr.remote);
}

std::string sockaddr_ToString(const sockaddr_in &v)
{
    IP4Addr addr(v.sin_addr.s_addr);
    return addr.ToString() + ":" + std::to_string(ntohs(v.sin_port));
}
