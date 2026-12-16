#ifndef OSFILE_H
#define OSFILE_H

#include <unistd.h>
//#include <ext4.h>
#include <string>
#include <memory>
//#include "ff.h"
#include "_sys_dirent.h"
#include <vector>
#include <set>
#include "osspinlock.h"
#include "osmutex.h"
#include "_gk_poll.h"
#include "eventwaiter.h"

enum FileType
{
    FT_Unknown = 0,
    FT_SeggerRTT,
    FT_Lwext,
    FT_Socket,
    FT_Pipe,
    FT_Ram,
    FT_FAT,
    FT_DRI,
    FT_Fence,
    FT_DMABuf,
    FT_ImageFile,
    FT_ClosedImageFile,
    FT_EventWaiter
};

class File;

using PFileEventWaiter = std::shared_ptr<EventWaiter>;
using WPFileEventWaiter = std::weak_ptr<EventWaiter>;

class FileEvent
{
    public:
        int Wait(PFileEventWaiter w,
            PFile f,
            uint64_t opaque_user_data,
            bool level = false);
        int Signal(bool high = true);
        unsigned int Type() const;

        FileEvent(unsigned int type) : evtype(type) {};

    protected:
        struct WaiterResp
        {
            WPFileEventWaiter w;
            WPFile f;
            uint64_t opaque_user_data;

            bool operator<(const WaiterResp &) const;
        };

        Spinlock sl;
        std::set<WaiterResp> waiting_objects;
        unsigned int evtype;
        bool level = false;
};

class File
{
    protected:
        FileType type;

    public:
        Mutex m;

        virtual FileEvent *GetEvent(unsigned int evtype);           /* Return a FileEvent object we can wait on for a result */
        virtual bool GetDefaultEventResp(unsigned int evtype);      /* Return the default event level for an file which always returns the same */
        
        virtual ssize_t Write(const char *buf, size_t count, int *_errno);
        virtual ssize_t Read(char *buf, size_t count, int *_errno);
        virtual int ReadDir(dirent *de, int *_errno);

        virtual int Fstat(struct stat *buf, int *_errno);
        virtual off_t Lseek(off_t offset, int whence, int *_errno);
        virtual int Ftruncate(off_t length, int *_errno);

        virtual int Isatty(int *_errno);
        virtual int Close(int *_errno);
        virtual int Close2(int *_errno);

        virtual int Bind(void *addr, unsigned int addrlen, int *_errno);
        virtual int Listen(int backlog, int *_errno);
        virtual int Accept(void *addr, unsigned int *addrlen, int *_errno);

        virtual size_t Flen(int *_errno);

        virtual int Ioctl(unsigned int id, void *ptr, size_t len, int *_errno);

        FileType GetType() const;    // support type checking without rtti

        uint32_t opts = 0;

        std::string path;

        virtual ~File() noexcept = default;
};

using PFile = std::shared_ptr<File>;
using WPFile = std::weak_ptr<File>;

PFile OpenFile(const char *pathname, int flags, int mode, int *_errno);
std::string parse_fname(const std::string &pname);

class UARTFile : public File
{
    public:
        ssize_t Write(const char *buf, size_t count, int *_errno);
        ssize_t Read(char *buf, size_t count, int *_errno);

        int Fstat(struct stat *buf, int *_errno);
        off_t Lseek(off_t offset, int whence, int *_errno);

        int Isattty(int *_errno);
        
        UARTFile(bool for_read, bool for_write);
        
        virtual ~UARTFile() = default;

    protected:
        bool can_read;
        bool can_write;
        std::vector<char> line_buf;
        Mutex sl_line_buf;
};

#if 0
class USBTTYFile : public File
{
    public:
        ssize_t Write(const char *buf, size_t count, int *_errno);
        ssize_t Read(char *buf, size_t count, int *_errno);

        int Fstat(struct stat *buf, int *_errno);
        off_t Lseek(off_t offset, int whence, int *_errno);

        int Isattty(int *_errno);
};
#endif

/*
class FatfsFile : public File
{
    public:
        ssize_t Write(const char *buf, size_t count, int *_errno);
        ssize_t Read(char *buf, size_t count, int *_errno);

        int Fstat(struct stat *buf, int *_errno);
        off_t Lseek(off_t offset, int whence, int *_errno);

        int Close(int *_errno);

        FatfsFile(FIL *file, std::string fname);
        FIL *f;
        std::string fname;
};
*/

// TODO: pipe

// socket
class Socket;       // defined in osnet
class SocketFile : public File
{
    protected:

    public:
        ssize_t Write(const char *buf, size_t count, int *_errno);
        ssize_t Read(char *buf, size_t count, int *_errno);

        FileEvent *GetEvent(unsigned int evtype);

        //int Fstat(struct stat *buf, int *_errno);
        //off_t Lseek(off_t offset, int whence, int *_errno);

        int Bind(void *addr, unsigned int addrlen, int *_errno);
        virtual int Listen(int backlog, int *_errno);
        virtual int Accept(void *addr, unsigned int *addrlen, int *_errno);

        int Close(int *_errno);
        int Close2(int *_errno);

        SocketFile(std::shared_ptr<Socket> sck);
        ~SocketFile();

        std::shared_ptr<Socket> sck;
};

class Process;
using PProcess = std::shared_ptr<Process>;
using WPProcess = std::weak_ptr<Process>;

/* Represents generic handle to physical memory referenced by a file handle */
class DMABufFile : public File
{
    protected:
        PMemBlock pmb;
        WPProcess owning_process;

    public:
        DMABufFile(PMemBlock pmb, PProcess owning_process);
        ~DMABufFile();
        PMemBlock GetMem() const;
        size_t Flen(int *_errno);
};

/* Represents an object which waits on potentially multiple events */
class EventWaiterFile : public File
{
    public:
        EventWaiterFile();

        std::shared_ptr<EventWaiter> ew;
};

#endif
