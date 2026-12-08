#include "osfile.h"

size_t File::Flen(int *_errno)
{
    return 0;
}

int File::Isatty(int *_errno)
{
    *_errno = ENOTTY;
    return 0;
}

int File::Close(int *_errno)
{
    (void)_errno;
    return 0;
}

int File::Close2(int *_errno)
{
    (void)_errno;
    return 0;
}

int File::Bind(void *addr, unsigned int addrlen, int *_errno)
{
    *_errno = EBADF;
    return -1;
}

int File::Fstat(struct stat *buf, int *_errno)
{
    *_errno = EBADF;
    return -1;
}

off_t File::Lseek(off_t offset, int whence, int *_errno)
{
    *_errno = EBADF;
    return (off_t)-1;
}

int File::Listen(int backlog, int *_errno)
{
    *_errno = EBADF;
    return -1;
}

int File::Accept(void *addr, unsigned int *addrlen, int *_errno)
{
    *_errno = EBADF;
    return -1;
}

FileType File::GetType() const
{
    return type;
}

int File::ReadDir(dirent *de, int *_errno)
{
    *_errno = EBADF;
    return -1;
}

int File::Ftruncate(off_t length, int *_errno)
{
    *_errno = EROFS;
    return -1;
}

int File::Ioctl(unsigned int, void *, size_t len, int *_errno)
{
    *_errno = EINVAL;
    return -1;
}

ssize_t File::Write(const char *buf, size_t count, int *_errno)
{
    *_errno = EINVAL;
    return -1;
}

ssize_t File::Read(char *buf, size_t count, int *_errno)
{
    *_errno = EINVAL;
    return -1;
}

FileEvent *File::GetEvent(unsigned int)
{
    return nullptr;
}

bool File::GetDefaultEventResp(unsigned int evtype)
{
    switch(evtype)
    {
        case POLLIN:
        case POLLOUT:
            return true;
        default:
            return false;
    }
}
