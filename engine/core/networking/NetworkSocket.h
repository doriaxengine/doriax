// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef NETWORKSOCKET_H
#define NETWORKSOCKET_H

// The sockets of the system, only for the .cpp files of this folder
#ifdef _WIN32
    #ifndef NOMINMAX
    #define NOMINMAX
    #endif
    #include <winsock2.h>
    #include <ws2tcpip.h>
#else
    #include <sys/types.h>
    #include <sys/socket.h>
    #include <netinet/in.h>
    #include <fcntl.h>
    #include <unistd.h>
#endif

namespace doriax {

#ifdef _WIN32
    typedef SOCKET SocketHandle;
    const SocketHandle invalidSocket = INVALID_SOCKET;
#else
    typedef int SocketHandle;
    const SocketHandle invalidSocket = -1;
#endif

    inline bool startSockets(){
#ifdef _WIN32
        static bool started = false;
        if (!started){
            WSADATA data;
            started = (WSAStartup(MAKEWORD(2, 2), &data) == 0);
        }
        return started;
#else
        return true;
#endif
    }

    inline void closeSocket(SocketHandle socket){
        if (socket == invalidSocket){
            return;
        }
#ifdef _WIN32
        closesocket(socket);
#else
        ::close(socket);
#endif
    }

    inline void setNonBlocking(SocketHandle socket){
#ifdef _WIN32
        u_long nonBlocking = 1;
        ioctlsocket(socket, FIONBIO, &nonBlocking);
#else
        fcntl(socket, F_SETFL, fcntl(socket, F_GETFL, 0) | O_NONBLOCK);
#endif
    }

}

#endif //NETWORKSOCKET_H
