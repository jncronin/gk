#include "osnet.h"
#include "logger.h"
#include "thread.h"
#include "process.h"
#include "scheduler.h"
#include <memory>

extern PProcess p_net;

static void *iface_task(void *_iface);

struct iface_list
{
    Mutex m;
    std::unordered_map<std::string, NetInterface *> list;
};

static iface_list ifaces;

int net_register_interface(NetInterface *iface)
{
    auto [ ret, iface_name ] = net_register_interface_internal(iface);
    if(ret != 0)
    {
        klog("net: register_interface_internal failed: %d\n", ret);
        return -1;
    }

    sched.Schedule(Thread::Create(iface->DeviceName(), iface_task, (void *)iface, true,
        GK_PRIORITY_NORMAL, p_net));

    klog("net: registered %s\n", iface->Name().c_str());
    return 0;
}

void *iface_task(void *_iface)
{
    auto iface = reinterpret_cast<WifiNetInterface *>(_iface);
    if(!iface)
    {
        klog("net: wifi: iface invalid\n");
        return nullptr;
    }

    iface->RunTaskLoop();

    net_deregister_interface_internal(iface);

    return nullptr;
}

void NetInterface::RunTaskLoop()
{
    while(true)
    {
        netiface_msg msg;
        while(events.Pop(&msg, kernel_time_from_ms(200)))
        {
            switch(msg.msg_type)
            {
                case netiface_msg::netiface_msg_type::Deregister:
                    return;

                case netiface_msg::netiface_msg_type::HardwareEvent:
                    if(HardwareEvent(msg) != 0)
                    {
                        klog("net: HardwareEvent() failed\n");
                        return;
                    }
                    break;

                case netiface_msg::netiface_msg_type::Activate:
                    Activate();
                    break;

                case netiface_msg::netiface_msg_type::Deactivate:
                    Deactivate();
                    break;

                case netiface_msg::netiface_msg_type::LinkUp:
                    klog("net: %s link up\n", Name().c_str());
                    break;

                case netiface_msg::netiface_msg_type::IPAssigned:
                    klog("net: %s IP assigned: %s\n", Name().c_str(), msg.addr.ToString().c_str());
                    has_ip = true;

                    for(auto &cs : OnIPAssign)
                    {
                        cs->OnConnect(this, msg.addr);
                    }
                
                    if(StartTelnet)
                    {
                        if(telnet_manager_thread_id)
                        {
                            Thread::Kill(telnet_manager_thread_id, nullptr);
                        }
                        if(telnet_process_id)
                        {
                            Process::Kill(telnet_process_id);
                        }

                        
                    }

                    break;

            }
        }

        if(connected && !has_ip)
        {
            if(!DynamicIP)
            {
                // remove gw from local address - not required for local routing
                IP4Address addr = StaticIP;
                addr.gw = 0U;
                net_set_ip_address(addr);

                // add direct route to local net
                IP4Route route;
                route.addr = addr;
                route.metric = 50;
                net_ip_add_route(route);

                // add default route
                if(StaticIP.gw != 0U)
                {
                    IP4Address gw_addr;
                    gw_addr.iface = this;
                    gw_addr.addr = 0U;
                    gw_addr.nm = 0U;
                    gw_addr.gw = StaticIP.gw;

                    IP4Route def_route;
                    def_route.addr = gw_addr;
                    def_route.metric = 60;
                    net_ip_add_route(def_route);
                }
            }
            else
            {
                net_dhcpc_begin_for_iface(this);
            }
        }

        if(IdleTask() != 0)
        {
            klog("net: IdleTask() failed\n");
            return;
        }
    }
}

std::pair<int, std::string> net_register_interface_internal(NetInterface *iface)
{
    MutexGuard mg(ifaces.m);
    for(auto try_id = 0U; try_id < 32; try_id++)
    {
        std::string try_name = iface->DeviceType() + std::to_string(try_id);
        if(ifaces.list.find(try_name) == ifaces.list.end())
        {
            iface->name = try_name;
            ifaces.list[try_name] = iface;
            return std::make_pair(0, try_name);
        }
    }

    return std::make_pair(-1, "");
}

int net_deregister_interface_internal(NetInterface *iface)
{
    if(!iface)
        return -1;
    
    MutexGuard mg(ifaces.m);
    auto iter = ifaces.list.find(iface->Name());
    if(iter == ifaces.list.end())
        return -1;
    ifaces.list.erase(iter);
    return 0;
}

int NetInterface::IdleTask()
{
    return 0;
}

int NetInterface::HardwareEvent(const netiface_msg &)
{
    return 0;
}

int NetInterface::Activate()
{
    active = true;
    connected = true;
    events.Push({ .msg_type = netiface_msg::netiface_msg_type::LinkUp });
    return 0;
}

int NetInterface::Deactivate()
{
    active = false;
    return 0;
}

bool NetInterface::GetDeviceActive() const
{
    return active;
}

bool NetInterface::GetLinkActive() const
{
    return connected;
}

std::string NetInterface::DeviceName() const
{
    return "unknown device";
}

std::string NetInterface::DeviceType() const
{
    return "eth";
}

std::string NetInterface::Name() const
{
    return name;
}

int NetInterface::SetActive(bool _active)
{
    if(_active)
        events.Push({ .msg_type = netiface_msg::netiface_msg_type::Activate });
    else
        events.Push({ .msg_type = netiface_msg::netiface_msg_type::Deactivate });
    return 0;
}

const HwAddr &NetInterface::GetHwAddr() const
{
    return hwaddr;
}

bool NetInterface::SendMessage(const netiface_msg &msg)
{
    return events.Push(msg);
}

int OnConnectScript::OnDisconnect(NetInterface *)
{
    return 0;
}
