#include "osnet.h"
#include "cy_network_buffer.h"
#include "logger.h"
#include <cstdlib>
#include <map>
#include "whd_wifi_api.h"

const size_t cy_header = NET_SIZE_ETHERNET_HEADER + NET_SIZE_WIFI_HEADER;
const size_t cy_footer = NET_SIZE_ETHERNET_FOOTER;

/* Need to map C-style whd_buffer_t to C++-style shared_ptr<PBuf>s. */
static Spinlock sl;
static std::map<whd_buffer_t, pbuf_t> whd_map;
static uintptr_t next_whd = 1;

whd_buffer_t pbuf_to_whd(pbuf_t pbuf)
{
    CriticalGuard cg(sl);
    auto buf = (whd_buffer_t)next_whd++;
    whd_map[buf] = pbuf;
    return buf;
}

pbuf_t whd_to_pbuf(whd_buffer_t buf, bool untrack)
{
    CriticalGuard cg(sl);
    auto iter = whd_map.find(buf);
    if(iter == whd_map.end())
        return nullptr;
    auto ret = iter->second;
    if(untrack)
        whd_map.erase(iter);
    return ret;
}

whd_result_t cy_host_buffer_get(whd_buffer_t* buffer, whd_buffer_dir_t direction,
                                uint16_t size, uint32_t timeout_ms)
{
    auto pbuf = net_allocate_pbuf(size,
        (direction == whd_buffer_dir_t::WHD_NETWORK_RX) ? NET_PBUF_POOL_READDATA :
            NET_PBUF_POOL_SENDDATA,
        cy_header);
    if(!pbuf)
    {
        return WHD_MALLOC_FAILURE;
    }

    CriticalGuard cg(sl);
    auto buf = (whd_buffer_t)next_whd++;
    whd_map[buf] = pbuf;

    *buffer = buf;
    return WHD_SUCCESS;
}

void cy_buffer_release(whd_buffer_t buffer, whd_buffer_dir_t direction)
{
    CriticalGuard cg(sl);
    auto iter = whd_map.find(buffer);
    if(iter != whd_map.end())
    {
        whd_map.erase(iter);
    }
}

uint8_t* cy_buffer_get_current_piece_data_pointer(whd_buffer_t buffer)
{
    CriticalGuard cg(sl);
    auto iter = whd_map.find(buffer);
    if(iter == whd_map.end())
        return nullptr;
    return (uint8_t *)iter->second->Ptr();
}

whd_result_t cy_buffer_set_size(whd_buffer_t buffer, uint16_t size)
{
    CriticalGuard cg(sl);
    auto iter = whd_map.find(buffer);
    if(iter == whd_map.end())
        return WHD_RTOS_ERROR;
    
    return (iter->second->SetSize(size) == 0) ? WHD_SUCCESS : WHD_RTOS_ERROR;
}

whd_result_t cy_buffer_add_remove_at_front(whd_buffer_t* buffer, int32_t add_remove_amount)
{
    CriticalGuard cg(sl);
    auto iter = whd_map.find(buffer);
    if(iter == whd_map.end())
        return WHD_RTOS_ERROR;
    
    return (iter->second->AdjustStart(add_remove_amount) == 0) ? WHD_SUCCESS : WHD_RTOS_ERROR;
}

uint16_t cy_buffer_get_current_piece_size(whd_buffer_t buffer)
{
    CriticalGuard cg(sl);
    auto iter = whd_map.find(buffer);
    if(iter == whd_map.end())
        return 0;
    
    return (uint16_t)iter->second->GetSize();
}
