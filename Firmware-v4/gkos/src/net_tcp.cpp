#include "osnet.h"
#include <unordered_map>
#include <map>
#include "thread.h"
#include "clocks.h"
#include "syscalls_int.h"
#include "process.h"

#define FLAG_FIN    0x1
#define FLAG_SYN    0x2
#define FLAG_RST    0x4
#define FLAG_PSH    0x8
#define FLAG_ACK    0x10
#define FLAG_URG    0x20
#define FLAG_ECE    0x40
#define FLAG_CWR    0x80

SRAM4_DATA static std::unordered_map<sockaddr_in, std::weak_ptr<TCPSocket>> bound_tcp_sockets;
SRAM4_DATA static std::unordered_map<sockaddr_in, std::weak_ptr<TCPSocket>> listening_sockets;
SRAM4_DATA static std::unordered_map<sockaddr_pair, std::weak_ptr<TCPSocket>> connected_sockets;
SRAM4_DATA static Spinlock s_tcp;

NET_DATA static char tcp_opts[] = {
    0x02, 0x04, 0x05, 0xb4,     // MSS = 1460
    0x01 /* align */, 0x03, 0x03, 0x00,           // Window scale = 0
    0x01, 0x01, 0x01, 0x00      // 3x align, end of list
};

static void net_tcp_send_empty_msg(const IP4Addr &dest, uint16_t port,
    uint32_t seq_id, uint32_t ack_id,
    const IP4Addr &src, uint16_t src_port,
    unsigned int flags,
    size_t wnd_size);

int net_handle_tcp_packet(const IP4Packet &pkt)
{
#if GK_DEBUG_TCP
    net_dump_pbuf("tcp_packet:\n", pkt.contents);
#endif
    auto pc = pkt.contents->Ptr(0);

    auto src_port = *reinterpret_cast<const uint16_t *>(&pc[0]);
    auto dest_port = *reinterpret_cast<const uint16_t *>(&pc[2]);
    auto seq_id = ntohl(*reinterpret_cast<const uint32_t *>(&pc[4]));
    auto ack_id = ntohl(*reinterpret_cast<const uint32_t *>(&pc[8]));
    auto hlen = ((pc[12] >> 4) & 0xfU) * 4;
    auto flags = pc[13];

    sockaddr_pair sp;
    sp.src.sin_family = AF_INET;
    sp.src.sin_addr.s_addr = pkt.src;
    sp.src.sin_port = src_port;
    sp.dest.sin_family = AF_INET;
    sp.dest.sin_addr.s_addr = pkt.dest;
    sp.dest.sin_port = dest_port;

    auto opts = reinterpret_cast<const char *>(&pc[20]);
    auto optlen = hlen - 20;

    pkt.contents->AdjustStart(hlen);

    // find a listening or connected socket
    std::shared_ptr<TCPSocket> sck = nullptr;

    {
        CriticalGuard cg(s_tcp);
        // if not a syn, this must be aimed at a socket in the connected state
        if(!(flags & FLAG_SYN))
        {
            auto fval = connected_sockets.find(sp);
            if(fval == connected_sockets.end())
            {
                // try with ipaddr_any
                fval = connected_sockets.find(sp.dest_any());
            }
            if(fval != connected_sockets.end())
            {
                sck = fval->second.lock();
            }
        }
        if(!sck)
        {
            // either we are a syn packet or we haven't found a connected socket
            //  this can apply to either syn in listening state or ack in synreceived state
            auto fval = listening_sockets.find(sp.dest);
            if(fval == listening_sockets.end())
            {
                // try ipaddr_any
                fval = listening_sockets.find(sp.dest_any().dest);
            }
            if(fval != listening_sockets.end())
            {
                sck = fval->second.lock();
            }
            else if(flags & FLAG_SYN)
            {
                // actively refuse
                net_tcp_send_empty_msg(pkt.src, src_port, 0, seq_id + 1 + pkt.contents->GetSize(),
                    pkt.dest, dest_port, FLAG_RST | FLAG_ACK, 0);
                return NET_OK;
            }
        }
    }

    if(!sck)
    {
        return NET_NOTUS;
    }

    return sck->HandlePacket(pkt.contents, IP4Addr(pkt.src), src_port,
        IP4Addr(pkt.dest), dest_port, seq_id, ack_id, flags,
        opts, optlen);
}

static void net_tcp_send_empty_msg(const IP4Addr &dest, uint16_t port,
    uint32_t seq_id, uint32_t ack_id,
    const IP4Addr &src, uint16_t src_port,
    unsigned int flags,
    size_t wnd_size)
{
    IP4Route route;
    auto route_ret = net_ip_get_route_for_address(dest, &route);
    if(route_ret != NET_OK)
        return;
    
    auto pbuf = net_allocate_pbuf(0, NET_PBUF_POOL_SENDDATA);
    if(!pbuf)
        return;

    net_tcp_decorate_packet(pbuf, dest, port, src, src_port,
        seq_id, ack_id, flags, nullptr, 0, wnd_size, &route);    
}

int TCPSocket::handle_rst()
{
    // rst means the peer wont send us data or receive data, therefore we can
    // delete all outgoing packets if necessary
    sent_packets.clear();
    return handle_closed(false);
}

int TCPSocket::handle_closed(bool orderly)
{
    // this is called on RST or successful FIN FIN close

    // we mark the socket as closed, and wakeup any pending read() with a socket close message
    read_waiting_thread rwt;
    while(read_waiting_threads.Read(&rwt))
    {
        if(orderly)
        {
            rwt.t->ss_p.ival1 = 0;
        }
        else
        {
            rwt.t->ss_p.ival1 = -1;
            rwt.t->ss_p.ival2 = ECONNRESET;
        }
        rwt.t->ss.Signal();
    }
    state = tcp_socket_state_t::Closed;

    // remove the socket from the connected queue, if necessary
    {
        CriticalGuard cg(s_tcp);
        auto iter = connected_sockets.begin();
        while(iter != connected_sockets.end())
        {
            if(iter->second.lock().get() == this)
            {
                iter = connected_sockets.erase(iter);
            }
            else
            {
                iter++;
            }
        }
    }

    klog("tcp: socket closed %s:%u orderly = %s\n",
        bound_addr.ToString().c_str(), ntohs(port), orderly ? "true" : "false");

    return NET_OK;
}

int TCPSocket::HandlePacket(pbuf_t buf,
            IP4Addr src, uint16_t src_port,
            IP4Addr dest, uint16_t dest_port,
            uint32_t seq_id, uint32_t ack_id,
            unsigned int flags,
            const char *opts, size_t optlen)
{
    IP4Route route;
    auto route_ret = net_ip_get_route_for_address(dest, &route);
    if(route_ret != NET_OK)
        return route_ret;
    int ret = NET_NOTSUPP;

    CriticalGuard cg(sl);

#if DEBUG_NET
    {
        klog("net: tcpsocket: packet: state %d, flags %x, len %u\n", 
            (int)state, flags, buf->GetSize());
    }
#endif

    switch(state)
    {
        case Closed:
            // shouldn't get here because we shouldn't be in a queue
            break;

        case Listen:
            // is this a syn packet?
            if(flags & FLAG_SYN)
            {
                // we can establish a connection
                peer_seq_start = seq_id;
                my_seq_start = rand();
                last_ack = my_seq_start;

                auto pbuf = net_allocate_pbuf(0, NET_PBUF_POOL_SENDDATA);
                if(!pbuf)
                {
                    return NET_NOMEM;
                }

                n_data_received = 1;

                net_tcp_decorate_packet(pbuf, src, src_port,
                    dest, dest_port, my_seq_start, peer_seq_start + n_data_received,
                    FLAG_ACK | FLAG_SYN, tcp_opts, sizeof(tcp_opts), _FreeRecvBufSpace());
                
                n_data_sent = 1;

                last_data_timestamp = clock_cur_ms();
                state = SynReceived;
            }
            break;

        case SynReceived:
            // is this an ACK packet?
            if(flags & FLAG_ACK)
            {
                // we would expect seq_id to equal peer_seq + n_data_received
                if((seq_id == peer_seq_start + n_data_received) &&
                    (ack_id == my_seq_start + n_data_sent))
                {
                    // create a buffer
                    pending_accept_req par;
                    par.from.sin_family = AF_INET;
                    par.from.sin_addr.s_addr = src;
                    par.from.sin_port = src_port;
                    par.my_seq_start = my_seq_start;
                    par.peer_seq_start = peer_seq_start;
                    par.n_data_received = n_data_received;
                    par.n_data_sent = n_data_sent;

                    // Return us to listening state - accept() call will receive new TCPSocket fildes,
                    //  we can silently handle a second connection awaiting another accept() call
                    state = Listen;

                    // can we pair with a waiting thread?
                    if(accept_t)
                    {
                        auto caccept_t = accept_t;
                        auto caccept_from = accept_from;
                        auto caccept_fromlen = accept_fromlen;
                        accept_t = nullptr;
                        accept_from = nullptr;
                        accept_fromlen = nullptr;
                        ret = PairConnectAccept(std::move(par), caccept_t, (int *)&accept_t->ss_p.ival2, true,
                            caccept_from, caccept_fromlen);
                        if(pending_accept_queue.empty())
                            ev_in.Signal(false);
                        return ret;
                    }
                    else
                    {
                        // add to accept queue
                        if(!pending_accept_queue.Write(std::move(par)))
                        {
                            return NET_NOMEM;
                        }
                        ev_in.Signal();
                        return NET_OK;
                    }
                }
            }
            break;

        case Established:
            ret = NET_OK;
            if(buf->GetSize())
            {
                // packet with data

                // For now, silently drop out-of-order packets.  Eventually, store their packets somewhere
                //  and realign later
                // handle wraparound
                /*klog("net: tcp packet received %u - %u, expect %u\n",
                    seq_id - peer_seq_start,
                    seq_id + buf->GetSize() - peer_seq_start,
                    n_data_received); */
                auto seq_discrepancy = static_cast<int32_t>(seq_id - (peer_seq_start + n_data_received));
                //if(seq_discrepancy >= 0)
                {
                    if(seq_discrepancy == 0)
                    {
                        recv_packet rp;
                        rp.buf = buf;
                        rp.rptr = 0;
                        rp.from = peer_addr;
                        rp.from_port = peer_port;

                        auto cur_wnd = _FreeRecvBufSpace();

                        if(buf->GetSize() <= cur_wnd && recv_packets.Write(rp))
                        {
                            n_data_received += buf->GetSize();
                            //klog("net: tcp received packet of size %zu\n", buf->GetSize());

                            // Now add any out of order packets we might have
                            while(true)
                            {
                                //klog("net: tcp: check for ooo packet seq_id %u\n", n_data_received);
                                auto iter = out_of_order_packets.find(peer_seq_start + n_data_received);
                                if(iter == out_of_order_packets.end())
                                    break;
                                
                                recv_packet rp_ooo;
                                rp_ooo.buf = iter->second.buf;
                                rp_ooo.rptr = 0;
                                rp_ooo.from = peer_addr;
                                rp_ooo.from_port = peer_port;

                                if(recv_packets.Write(rp_ooo))
                                {
                                    //klog("net: tcp: reconstituting packet with seqid %u\n", n_data_received);
                                    n_data_received += iter->second.buf->GetSize();
                                    out_of_order_packets.erase(iter);
                                }
                                else
                                {
                                    break;
                                }
                            }

                            HandleWaitingReads();

                            if(!recv_packets.empty())
                            {
                                ev_in.Signal();
                            }
                        }
                        else
                        {
                            if(buf->GetSize() > cur_wnd)
                            {
                                klog("net: dropped packet of size %zu as larger than current window (%zu)\n",
                                    buf->GetSize(),
                                    cur_wnd);
                            }
                            else
                            {
                                klog("net: dropped packet of size %zu as recv_packets overflowed\n",
                                    buf->GetSize());
                            }
                        }
                    }
                    else if(seq_discrepancy > 0)
                    {
                        // see if we can store the data for reconstituting later
                        if((seq_discrepancy + buf->GetSize()) <= _FreeRecvBufSpace())
                        {
                            tcp_ooo_packet ooo;
                            ooo.buf = buf;
                            ooo.ms = clock_cur_ms();
                            out_of_order_packets[seq_id] = ooo;
                            //klog("net: saving ooo packet with seq_id %u\n", seq_id - peer_seq_start);
                        }
                        else
                        {
                            klog("net: dropped out of order packet of size %zu\n",
                                buf->GetSize());
                        }
                    }

                    // send ack
#if DEBUG_NET
                    klog("net: tcp packet acknowledge %u\n", n_data_received);
#endif
                    net_tcp_send_empty_msg(src, src_port, my_seq_start + n_data_sent,
                        peer_seq_start + n_data_received, dest, dest_port, FLAG_ACK,
                        _FreeRecvBufSpace());
                }
            }
            // ACK packets
            if(flags & FLAG_ACK)
            {
                auto ack_from = last_ack;
                auto ack_to = ack_id - 1;
                if(ack_to > ack_from)
                {
                    handle_ack(ack_from, ack_to);
                }
                else
                {
                    handle_ack(ack_from, 0xffffffffU);
                    handle_ack(0U, ack_to);
                }
                last_ack = ack_to;
            }
            if(flags & FLAG_RST)
            {
                // peer has given up, close socket
                ev_err.Signal();
                handle_rst();
            }
            if(flags & FLAG_FIN)
            {
                // peer requests close - send combined FIN/ACK
                n_data_received++;
                net_tcp_send_empty_msg(src, src_port, my_seq_start + n_data_sent,
                        peer_seq_start + n_data_received, dest, dest_port, FLAG_FIN | FLAG_ACK,
                        0UL);
                state = tcp_socket_state_t::LastAck;
                n_data_sent++;
                ms_fin_sent = clock_cur_ms();
                ev_hup.Signal();
            }
            break;

        case LastAck:
            // expect an ack
            if(flags & FLAG_ACK)
            {
                // graceful close
                handle_closed(true);
            }
            break;

        case FinWait1:
            // expect ACK or FIN + ACK
            if((flags & FLAG_ACK) && (flags & FLAG_FIN))
            {
                net_tcp_send_empty_msg(src, src_port,
                    my_seq_start + n_data_sent,
                    peer_seq_start + n_data_received,
                    dest, dest_port, FLAG_ACK, 0);
                ms_fin_sent = clock_cur_ms();
                
                // immediate close
                handle_closed(true);
                if(close_t)
                {
                    close_t->ss_p.ival1 = 0;
                    close_t->ss.Signal();
                    close_t = nullptr;
                }
            }
            else if(flags & FLAG_ACK)
            {
                // expect further FIN
                state = tcp_socket_state_t::FinWait2;
            }
            break;

        case FinWait2:
            // expect FIN
            if(flags & FLAG_FIN)
            {
                net_tcp_send_empty_msg(src, src_port,
                    my_seq_start + n_data_sent,
                    peer_seq_start + n_data_received,
                    dest, dest_port, FLAG_ACK, 0);
                ms_fin_sent = clock_cur_ms();
                
                // immediate close
                handle_closed(true);
                if(close_t)
                {
                    close_t->ss_p.ival1 = 0;
                    close_t->ss.Signal();
                    close_t = nullptr;
                }
            }
            break;

        default:
            break;
    }
    return ret;
}

int TCPSocket::CloseAsync(int *_errno)
{
    CriticalGuard cg(sl);
    int ret = 0;
    if(state == tcp_socket_state_t::Established)
    {
        // need to send fin, and await fin/ack
        net_tcp_send_empty_msg(peer_addr, peer_port,
            my_seq_start + n_data_sent,
            0,
            bound_addr, port, FLAG_FIN, 0);
        state = tcp_socket_state_t::FinWait1;
        ms_fin_sent = clock_cur_ms();
        close_t = GetCurrentThreadForCore();
        ret = -2;
    }

    if(state == tcp_socket_state_t::Listen)
    {
        // remove from listen pool
        CriticalGuard cg2(s_tcp);
        auto iter = listening_sockets.begin();
        while(iter != listening_sockets.end())
        {
            if(iter->second.lock().get() == this)
            {
                iter = listening_sockets.erase(iter);
            }
            else
            {
                iter++;
            }
        }
    }

    if(state != tcp_socket_state_t::Unbound)
    {
        // remove from bound pool
        CriticalGuard cg2(s_tcp);
        auto iter = bound_tcp_sockets.begin();
        while(iter != bound_tcp_sockets.end())
        {
            auto pbsck = iter->second.lock();
            if(!pbsck || pbsck.get() == this)
            {
                iter = bound_tcp_sockets.erase(iter);
            }
            else
            {
                iter++;
            }
        }
    }

    return ret;
}

int TCPSocket::BindAsync(const sockaddr *addr, socklen_t addrlen, int *_errno)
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
        CriticalGuard cg(s_tcp);

        // first check the IPADDR_ANY address is not bound for this port
        if(saddr.sin_addr.s_addr)
        {
            sockaddr_in any_addr = saddr;
            any_addr.sin_addr.s_addr = 0;
            auto iter_any = bound_tcp_sockets.find(any_addr);
            if(iter_any != bound_tcp_sockets.end() && iter_any->second.lock())
            {
                *_errno = EADDRINUSE;
                klog("tcp: cannot bind: IPADDR_ANY bound for %u\n", ntohs(saddr.sin_port));
                return -1;
            }
        }
        auto iter = bound_tcp_sockets.find(saddr);
        if(iter != bound_tcp_sockets.end() && iter->second.lock())
        {
            // already bound
            // TODO: handle REUSEADDR/REUSEPORT
            klog("tcp: cannot bind: already bound %s:%u\n", IP4Addr(saddr.sin_addr.s_addr).ToString().c_str(),
                ntohs(saddr.sin_port));
            *_errno = EADDRINUSE;
            return -1;
        }

        auto p = GetCurrentProcessForCore();
        klog("tcp: bound %s:%u, process %s\n", IP4Addr(saddr.sin_addr.s_addr).ToString().c_str(),
            ntohs(saddr.sin_port), p ? p->name.c_str() : "UNKNOWN PROCESS");

        state = Closed;
        bound_tcp_sockets[saddr] = std::static_pointer_cast<TCPSocket>(shared_from_this());
        bound_addr = saddr.sin_addr.s_addr;

        return 0;
    }
}

int TCPSocket::ListenAsync(int backlog, int *_errno)
{
    sockaddr_in saddr;

    {
        CriticalGuard cg(sl);

        if(state != Closed)
        {
            // TODO: try binding an ephemereal port first
            *_errno = EADDRINUSE;
            return -1;
        }

        state = Listen;
        saddr.sin_family = AF_INET;
        saddr.sin_addr.s_addr = bound_addr;
        saddr.sin_port = port;
    }
    
    {
        CriticalGuard cg(s_tcp);
        listening_sockets[saddr] = std::static_pointer_cast<TCPSocket>(shared_from_this());
    }

    return NET_OK;
}

int TCPSocket::PairConnectAccept(const pending_accept_req &req,
            Thread *t, int *_errno, bool is_async, sockaddr *from, socklen_t *fromlen)
{
    // This can be called either from the tcpip thread or the application thread
    // We have the spinlock in either case
    int __errno;
    int ret;
    auto p = ProcessList.Get(t->p).v;
    sockaddr_pair sp;
    int fildes;

    // Create new socket
    auto nsck = TCPSocket::MakeSocket();
    if(!nsck)
    {
        __errno = ENOMEM;
        ret = -1;
        goto handle_fail;
    }

    nsck->my_seq_start = req.my_seq_start;
    nsck->peer_seq_start = req.peer_seq_start;
    nsck->n_data_received = req.n_data_received;
    nsck->n_data_sent = req.n_data_sent;
    nsck->bound_addr = bound_addr;
    nsck->port = port;
    nsck->state = Established;
    nsck->peer_addr = req.from.sin_addr.s_addr;
    nsck->peer_port = req.from.sin_port;
    nsck->ev_out.Signal();

    // Register with fildes
    {
        CriticalGuard cg(p->open_files.sl);

        fildes = p->open_files.get_free_fildes(3);     // don't get STDIN/OUT/ERR_FILENO
        if(fildes == -1)
        {
            __errno = EMFILE;
            ret = -1;
            goto handle_fail;
        }

        nsck->sockfd = fildes;
        auto sfile = std::make_shared<SocketFile>(nsck);
        if(!sfile)
        {
            __errno = ENOMEM;
            ret = -1;
            goto handle_fail;
        }
        p->open_files.f[fildes] = sfile;
    }

    // Register as a connected socket
    sp.dest.sin_family = AF_INET;
    sp.dest.sin_addr.s_addr = bound_addr;
    sp.dest.sin_port = port;
    sp.src = req.from;
    {
        CriticalGuard cg(s_tcp);
        connected_sockets[sp] = nsck;
    }

    // report who connected
    if(from && fromlen)
    {
        memcpy(from, &req.from, *fromlen);
        *fromlen = sizeof(req.from);
    }

    // return success
    if(is_async)
    {
        t->ss_p.ival1 = fildes;
        t->ss.Signal();
        return NET_OK;
    }
    else
    {
        return fildes;
    }

handle_fail:
    if(is_async)
    {
        t->ss_p.ival1 = ret;
        t->ss_p.ival2 = __errno;
        t->ss.Signal();
        return NET_OK;
    }
    else
    {
        *_errno = __errno;
        return ret;
    }
}

int TCPSocket::RecvFromAsync(SocketData *sd, int *_errno)
{
    CriticalGuard cg(sl);
    if(state != Established)
    {
        *_errno = ENOTCONN;
        return -1;
    }

    // blocking request
    read_waiting_thread rwt;
    rwt.t = GetCurrentThreadForCore();
    rwt.sd = sd;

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

int TCPSocket::SendToAsync(const void *buf, size_t len, int flags,
    const struct sockaddr *dest_addr, socklen_t addrlen, int *_errno)
{
    ThreadDeletionPreventionGuard tdpg;
    // copy the data to kernel space so it can be accessed by net thread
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

    // split the data into packets
    sd.Packetize(buf, len, NET_TCP_MAX_PACKET);

    if(sd.d.empty())
    {
        // out of space
        *_errno = EWOULDBLOCK;
        return -1;
    }

    // send data to net thread
    net_msg msg;
    msg.msg_type = net_msg::net_msg_type::TCPSendBuffer;
    msg.d = net_msg::senddata_t {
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

int TCPSocket::AcceptAsync(sockaddr *sockaddr, socklen_t *addrlen, int *_errno)
{
    if(addrlen && *addrlen < sizeof(sockaddr_in))
    {
        *_errno = EINVAL;
        return -1;
    }

    if(state != Listen)
    {
        *_errno = EINVAL;
        return -1;
    }

    {
        CriticalGuard cg(sl);

        // try and get a pending connection
        pending_accept_req par;
        if(pending_accept_queue.Read(&par))
        {
            auto ret = PairConnectAccept(std::move(par), GetCurrentThreadForCore(), _errno, false,
                sockaddr, addrlen);
            if(pending_accept_queue.empty())
                ev_in.Signal(false);
            return ret;
        }
        else
        {
            // no pending accepts, block
            accept_t = GetCurrentThreadForCore();
            accept_from = sockaddr;
            accept_fromlen = addrlen;
            return -2;
        }
    }
}

bool TCPSocket::SendToInt(const net_msg &m)
{
    // we handle this on the server thread to ensure we can
    //  access all the data structures we need
    
    CriticalGuard cg(sl);

    auto &msg = std::get<net_msg::senddata_t>(m.d);

    if(state != Established)
    {
        msg.t->ss_p.ival1 = -1;
        msg.t->ss_p.ival2 = ENOTCONN;
        msg.t->ss.Signal();
        return false;
    }

    // send each individual packet
    unsigned int n_sent = 0;
    for(auto &pkt : msg.sd.d)
    {
        auto seq_id = my_seq_start + n_data_sent;
        auto pkt_size = pkt->GetSize();
        /* because the send functions adjust offset/len in the PBuf, and we may need to
            resend this packet later, store a copy of the pbuf headers as they stand i.e.
            prior to editing by the send function */
        auto pkt_copy = std::make_shared<PBuf>(*pkt);
        auto sret = net_tcp_decorate_packet(pkt, peer_addr, peer_port,
            bound_addr, port, seq_id, peer_seq_start + n_data_received, FLAG_ACK,
            nullptr, 0,  _FreeRecvBufSpace(), nullptr);
        if(sret)
        {
            //klog("net: tcp: sent packet %u len %u\n", seq_id, pkt_size);

            // store reference to buffer in timeout list
            tcp_sent_packet sp;
            sp.ms = clock_cur_ms();
            sp.buf = pkt_copy;
            sp.sck = this;
            sp.seq_id = seq_id;
            sp.ntimeouts = 0;
            sent_packets[seq_id] = sp;

            n_data_sent += pkt_size;
            n_sent += pkt_size;
        }
        else
        {
            // deferred return
            if(n_sent)
            {
                msg.t->ss_p.uval1 = n_sent;
                msg.t->ss.Signal();
            }
            else
            {
                msg.t->ss_p.ival1 = -1;
                msg.t->ss_p.ival2 = EFAULT;
                msg.t->ss.Signal();
            }
            return false;
        }
    }

    msg.t->ss_p.uval1 = n_sent;
    msg.t->ss.Signal();

    return true;
}

void net_tcp_handle_sendto(const net_msg &m)
{
    std::get<net_msg::senddata_t>(m.d).sck->SendToInt(m);
}

bool net_tcp_decorate_packet(pbuf_t buf,
    const IP4Addr &dest, uint16_t dest_port,
    const IP4Addr &src, uint16_t src_port,
    uint32_t seq_id, uint32_t ack_id,
    unsigned int flags,
    const char *opts, size_t optlen,
    size_t wnd_size,
    const IP4Route *route)
{
    auto actoptlen = ((optlen + 3) / 4) * 4;
    buf->AdjustStart(-20 - actoptlen);
    auto hdr = buf->Ptr(0);
    *reinterpret_cast<uint16_t *>(&hdr[0]) = src_port;
    *reinterpret_cast<uint16_t *>(&hdr[2]) = dest_port;
    *reinterpret_cast<uint32_t *>(&hdr[4]) = htonl(seq_id);
    *reinterpret_cast<uint32_t *>(&hdr[8]) = htonl(ack_id);

    auto data_offset = (20 + actoptlen) / 4;
    hdr[12] = static_cast<uint8_t>((data_offset << 4) & 0xffU);
    hdr[13] = flags;

    if(wnd_size > 65535)
        wnd_size = 65535;   // TODO: handle window scaling
    *reinterpret_cast<uint16_t *>(&hdr[14]) = htons(wnd_size);

    *reinterpret_cast<uint16_t *>(&hdr[16]) = 0;    // checksum
    *reinterpret_cast<uint16_t *>(&hdr[18]) = 0;    // urgent pointer

    if(opts)
    {
        memcpy(&hdr[20], opts, optlen);
        if(optlen != actoptlen)
            memset(&hdr[20 + optlen], 0, actoptlen - optlen);
    }

    // calculate checksum based upon TCP header, data and IP pseudo-header

    // if src is ipaddr_any, we need to get route here and calculate
    IP4Route calcroute;
    auto _route = route;
    IP4Addr _src = src;
    if(src == 0U)
    {
        if(!_route)
        {
            // get route for dest
            if(net_ip_get_route_for_address(dest, &calcroute) != NET_OK)
            {
                return false;
            }
            _route = &calcroute;
        }
        _src = _route->addr.addr;
    }
    char ipph[12];
    *(reinterpret_cast<uint32_t *>(&ipph[0])) = _src;
    *(reinterpret_cast<uint32_t *>(&ipph[4])) = dest;
    ipph[8] = 0;
    ipph[9] = IPPROTO_TCP;
    *(reinterpret_cast<uint16_t *>(&ipph[10])) = htons(buf->GetSize());

    auto csum = net_ip_complete_checksum(
        net_ip_calc_partial_checksum(hdr, buf->GetSize(),
            net_ip_calc_partial_checksum(ipph, 12))
    );
    *(reinterpret_cast<uint16_t *>(&hdr[16])) = csum;

    return net_ip_decorate_packet(buf,
        dest, _src, IPPROTO_TCP, _route);
}

void TCPSocket::handle_ack(size_t start, size_t end)
{
    auto iter = sent_packets.find(start);
    if(iter == sent_packets.end())
    {
        iter = sent_packets.insert({ start, tcp_sent_packet() }).first;
    }

    while(iter != sent_packets.end())
    {
        if(iter->first <= end)
        {
            iter = sent_packets.erase(iter);
        }
        else
        {
            break;
        }
    }
}

static uint64_t calc_timeout(uint64_t start, int ntout)
{
    // exponential backoff starting at 200 ms
    return start + (200ULL << ntout);
}

void net_tcp_handle_timeouts()
{
    CriticalGuard cg(s_tcp);

    for(auto &cs : connected_sockets)
    {
        auto sck = cs.second.lock();
        if(!sck)
            continue;
        
        if(sck->state != TCPSocket::Established)
            continue;
        
        CriticalGuard cg2(sck->sl);
        
        auto iter = sck->sent_packets.begin();
        auto now = clock_cur_ms();
        while(iter != sck->sent_packets.end())
        {
            auto &sp = iter->second;
            
            auto tout_at = calc_timeout(sp.ms, sp.ntimeouts);
            if(now > tout_at)
            {
                if(sp.ntimeouts < 10)
                {
                    // resend packet
                    //klog("net: tcp: resent packet %u len %u\n", sp.seq_id, sp.buf->GetSize());

                    net_tcp_decorate_packet(sp.buf,
                        sp.sck->peer_addr, sp.sck->peer_port,
                        sp.sck->bound_addr, sp.sck->port,
                        sp.seq_id, sp.sck->peer_seq_start + sp.sck->n_data_received,
                        FLAG_ACK, nullptr, 0, sck->_FreeRecvBufSpace());
                    sp.ntimeouts++;
                }
                else
                {
                    // fail and close socket
                    sck->handle_closed(false);
                    iter = sck->sent_packets.erase(iter);
                    continue;
                }
            }

            iter++;
        }

        auto iter2 = sck->out_of_order_packets.begin();
        while(iter2 != sck->out_of_order_packets.end())
        {
            auto &ooo = iter2->second;
            if(now > (ooo.ms + 5000))
            {
                //klog("net: tcp: deleting stored ooo packet with seq_id %u due to timeout\n",
                //    iter2->first - sck->peer_seq_start);
                iter2 = sck->out_of_order_packets.erase(iter2);
            }
            else
            {
                iter2++;
            }
        }
    }
}

std::shared_ptr<TCPSocket> TCPSocket::MakeSocket()
{
    return std::shared_ptr<TCPSocket>(new TCPSocket());
}
