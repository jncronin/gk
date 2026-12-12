#include "osfile.h"
#include <errno.h>
#include "osnet.h"

SocketFile::SocketFile(std::shared_ptr<Socket> _sck)
{
    sck = _sck;
    type = FileType::FT_Socket;
}

ssize_t SocketFile::Write(const char *buf, size_t count, int *_errno)
{
    return sck->SendToAsync(buf, count, 0, nullptr, 0, _errno);
}

ssize_t SocketFile::Read(char *buf, size_t count, int *_errno)
{
    SocketData sd;
    sd.dlen = count;
    GetCurrentThreadForCore()->ss.Signal(SimpleSignal::Set, 0U);
    auto ret = net_deferred_return(sck->RecvFromAsync(&sd, _errno), _errno);
    if(ret >= 0)
    {
        sd.Unpacketize(buf, count);
        sd.Free();
    }
    return ret;
}

int SocketFile::Bind(void *addr, unsigned int addrlen, int *_errno)
{
    *_errno = ENOTSUP;
    return -1;
}

int SocketFile::Close(int *_errno)
{
    // call Close on socket, actual deletion of socket happens later after fin-finack-ack sequence
    return sck->CloseAsync(_errno);
}

int SocketFile::Close2(int *_errno)
{
    // delete underlying socket structure
    if(sck)
    {
        sck = nullptr;
    }
    return 0;
}

int SocketFile::Listen(int backlog, int *_errno)
{
    *_errno = ENOTSUP;
    return -1;
}

int SocketFile::Accept(void *addr, unsigned int *addrlen, int *_errno)
{
    *_errno = ENOTSUP;
    return -1;
}

FileEvent *SocketFile::GetEvent(unsigned int evtype)
{
    switch(evtype)
    {
        case POLLIN:
            return &sck->ev_in;
        case POLLOUT:
            return &sck->ev_out;
        case POLLERR:
            return &sck->ev_err;
        case POLLHUP:
            return &sck->ev_hup;
        default:
            return nullptr;
    }
}
