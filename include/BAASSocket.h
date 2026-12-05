#ifndef BAAS_CPP_BAASSOCKET_H_
#define BAAS_CPP_BAASSOCKET_H_

#include "core_defines.h"

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#elif UNIX_LIKE_PLATFORM
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/fcntl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef INVALID_SOCKET
#define INVALID_SOCKET (-1)
#endif

#ifndef SOCKET_ERROR
#define SOCKET_ERROR (-1)
#endif

#endif // _WIN32

BAAS_NAMESPACE_BEGIN

#ifdef _WIN32
using BAASSocket_t = SOCKET;
#elif UNIX_LIKE_PLATFORM
using BAASSocket_t = int;
#endif

inline int close_socket(BAASSocket_t connection) noexcept
{
    if (connection == INVALID_SOCKET) {
        return 0;
    }
#ifdef _WIN32
    return closesocket(connection);
#elif UNIX_LIKE_PLATFORM
    return close(connection);
#endif
}

inline bool set_nonblocking(
        BAASSocket_t sock,
        bool nonblocking
) noexcept
{
#ifdef _WIN32
    u_long mode = nonblocking ? 1 : 0;
    return ioctlsocket(sock, FIONBIO, &mode) == 0;
#elif UNIX_LIKE_PLATFORM
    int flags = fcntl(sock, F_GETFL, 0);
    if (flags == -1) {
        return false;
    }
    if (nonblocking) {
        return fcntl(sock, F_SETFL, flags | O_NONBLOCK) == 0;
    }
    return fcntl(sock, F_SETFL, flags & ~O_NONBLOCK) == 0;
#endif
}

BAAS_NAMESPACE_END

#endif // BAAS_CPP_BAASSOCKET_H_
