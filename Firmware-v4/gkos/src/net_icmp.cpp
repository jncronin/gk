#include "osnet.h"

static int net_handle_icmp_echo_request(const IP4Packet &pkt, const IP4Route *route)
{
    // build reply packet, including any data sent in the request
    auto pkt_size = pkt.contents->GetSize();

    if(pkt_size > PBUF_SIZE)
    {
        return NET_MSGSIZE;
    }
    else
    {
        // allocate a pbuf
        auto pbuf = net_allocate_pbuf(pkt_size, NET_PBUF_POOL_SENDDATA);
        if(!pbuf)
        {
            return NET_NOMEM;
        }
        else
        {
            // copy data to pbuf
            auto psend = pbuf->Ptr(0);
            psend[0] = 0;   // reply
            psend[1] = 0;   // code
            *reinterpret_cast<uint16_t *>(&psend[2]) = 0;   // checksum
            *reinterpret_cast<uint16_t *>(&psend[4]) = pkt.contents->Data<uint16_t>(4);
            *reinterpret_cast<uint16_t *>(&psend[6]) = pkt.contents->Data<uint16_t>(6);

            memcpy(&psend[8], pkt.contents->Ptr(8), pkt.contents->GetSize() - 8);

            // 1s complement checksum
            *reinterpret_cast<uint16_t *>(&psend[2]) = net_ip_calc_checksum(psend, pkt.contents->GetSize());

            return net_ip_decorate_packet(pbuf, pkt.src, pkt.dest, IPPROTO_ICMP, true, route);
        }
    }
}

int net_handle_icmp_packet(const IP4Packet &pkt)
{
    if(pkt.contents->GetSize() < 8)
    {
        return NET_NOTSUPP;
    }

    IP4Route route;
    auto route_ret = net_ip_get_route_for_address(pkt.src, &route);

    auto type = pkt.contents->Data<uint8_t>(0U);

    if(route_ret != NET_OK)
    {
        return route_ret;
    }
    else if(type == 8)
    {
        // send echo reply
        return net_handle_icmp_echo_request(pkt, &route);
    }

    return NET_NOTSUPP;
}
