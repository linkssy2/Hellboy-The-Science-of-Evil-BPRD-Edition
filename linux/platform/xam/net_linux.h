#pragma once
// The guest uses Winsock error/option numbers; Linux errno values must never leak into guest memory.
#include <cerrno>
#include <cstdint>
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

using SOCKET = int;
using SocketLength = socklen_t;
inline constexpr SOCKET INVALID_SOCKET = -1;
inline constexpr int WSAEINTR=10004, WSAEACCES=10013, WSAEFAULT=10014, WSAEINVAL=10022,
    WSAEMFILE=10024, WSAEWOULDBLOCK=10035, WSAEINPROGRESS=10036, WSAEALREADY=10037,
    WSAENOTSOCK=10038, WSAEDESTADDRREQ=10039, WSAEMSGSIZE=10040, WSAEPROTOTYPE=10041,
    WSAENOPROTOOPT=10042, WSAEPROTONOSUPPORT=10043, WSAESOCKTNOSUPPORT=10044,
    WSAEOPNOTSUPP=10045, WSAEAFNOSUPPORT=10047, WSAEADDRINUSE=10048, WSAEADDRNOTAVAIL=10049,
    WSAENETDOWN=10050, WSAENETUNREACH=10051, WSAENETRESET=10052, WSAECONNABORTED=10053,
    WSAECONNRESET=10054, WSAENOBUFS=10055, WSAEISCONN=10056, WSAENOTCONN=10057,
    WSAESHUTDOWN=10058, WSAETIMEDOUT=10060, WSAECONNREFUSED=10061, WSAEHOSTUNREACH=10065,
    WSAHOST_NOT_FOUND=11001, WSA_IO_PENDING=997, WSA_IO_INCOMPLETE=996, WSA_OPERATION_ABORTED=995;

inline int SocketErrorCode(int error) {
    switch (error) {
        case 0: return 0;
        case EINTR: return WSAEINTR;
        case EACCES: case EPERM: return WSAEACCES;
        case EFAULT: return WSAEFAULT;
        case EINVAL: return WSAEINVAL;
        case EMFILE: case ENFILE: return WSAEMFILE;
        case EAGAIN: return WSAEWOULDBLOCK;
        case EINPROGRESS: return WSAEINPROGRESS;
        case EALREADY: return WSAEALREADY;
        case EBADF: case ENOTSOCK: return WSAENOTSOCK;
        case EDESTADDRREQ: return WSAEDESTADDRREQ;
        case EMSGSIZE: return WSAEMSGSIZE;
        case EPROTOTYPE: return WSAEPROTOTYPE;
        case ENOPROTOOPT: return WSAENOPROTOOPT;
        case EPROTONOSUPPORT: return WSAEPROTONOSUPPORT;
        case ESOCKTNOSUPPORT: return WSAESOCKTNOSUPPORT;
        case EOPNOTSUPP: return WSAEOPNOTSUPP;
        case EAFNOSUPPORT: return WSAEAFNOSUPPORT;
        case EADDRINUSE: return WSAEADDRINUSE;
        case EADDRNOTAVAIL: return WSAEADDRNOTAVAIL;
        case ENETDOWN: return WSAENETDOWN;
        case ENETUNREACH: return WSAENETUNREACH;
        case ENETRESET: return WSAENETRESET;
        case ECONNABORTED: return WSAECONNABORTED;
        case ECONNRESET: return WSAECONNRESET;
        case ENOMEM: case ENOBUFS: return WSAENOBUFS;
        case EISCONN: return WSAEISCONN;
        case ENOTCONN: return WSAENOTCONN;
        case EPIPE: case ESHUTDOWN: return WSAESHUTDOWN;
        case ETIMEDOUT: return WSAETIMEDOUT;
        case ECONNREFUSED: return WSAECONNREFUSED;
        case EHOSTUNREACH: return WSAEHOSTUNREACH;
        default: return WSAEINVAL;
    }
}

inline int SocketLastError() { return SocketErrorCode(errno); }
inline int CloseSocket(SOCKET socket) { return close(socket); }
inline constexpr int kHostSendFlags = MSG_NOSIGNAL;

inline int GuestMessageFlags(uint32_t flags) {
    if (flags & ~uint32_t(1 | 2 | 4 | 8)) return -1;
    return ((flags & 1) ? MSG_OOB : 0) | ((flags & 2) ? MSG_PEEK : 0) |
           ((flags & 4) ? MSG_DONTROUTE : 0) | ((flags & 8) ? MSG_WAITALL : 0);
}
