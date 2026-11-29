#ifdef _WIN32
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #pragma comment(lib, "ws2_32.lib")
#else
    #include <arpa/inet.h>
    #include <fcntl.h>
    #include <netinet/in.h>
    #include <netinet/tcp.h>
    #include <sys/select.h>
    #include <sys/socket.h>
    #include <unistd.h>
#endif

#include "net.hpp"

namespace {
#ifdef _WIN32
    using Sock = SOCKET;
    void closeSock(std::intptr_t s) { closesocket(static_cast<Sock>(s)); }
    void setBlocking(Sock s, bool blocking) {
        u_long mode = blocking ? 0 : 1;
        ioctlsocket(s, FIONBIO, &mode);
    }
    constexpr int SEND_FLAGS = 0;
#else
    using Sock = int;
    constexpr Sock INVALID_SOCKET = -1;
    void closeSock(std::intptr_t s) { ::close(static_cast<Sock>(s)); }
    void setBlocking(Sock s, bool blocking) {
        int flags = fcntl(s, F_GETFL, 0);
        fcntl(s, F_SETFL, blocking ? (flags & ~O_NONBLOCK) : (flags | O_NONBLOCK));
    }
    constexpr int SEND_FLAGS = MSG_NOSIGNAL;
#endif

    // true if the socket becomes readable (or writable) within the timeout
    bool waitFor(Sock s, bool write, int timeoutMs) {
        fd_set set;
        FD_ZERO(&set);
        FD_SET(s, &set);
        timeval tv{};
        tv.tv_sec = timeoutMs / 1000;
        tv.tv_usec = (timeoutMs % 1000) * 1000;
        return select(static_cast<int>(s) + 1, write ? nullptr : &set, write ? &set : nullptr, nullptr, &tv) > 0;
    }
}

namespace gdai {
    Server::~Server() {
        // Only close sockets; Winsock itself is torn down when the process exits.
        drop();
        if (m_listen != -1) closeSock(m_listen);
    }

    bool Server::listen(std::uint16_t port) {
        if (m_listen != -1) return true;
#ifdef _WIN32
        WSADATA data;
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return false;
#endif
        Sock s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) return false;
#ifndef _WIN32
        int yes = 1;
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
#endif
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(s, 4) != 0) {
            closeSock(static_cast<std::intptr_t>(s));
            return false;
        }
        setBlocking(s, false);
        m_listen = static_cast<std::intptr_t>(s);
        return true;
    }

    bool Server::poll() {
        if (m_listen == -1 || m_client != -1) return false;
        Sock s = accept(static_cast<Sock>(m_listen), nullptr, nullptr);
        if (s == INVALID_SOCKET) return false;
        setBlocking(s, true);
        int yes = 1;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<char const*>(&yes), sizeof(yes));
        m_client = static_cast<std::intptr_t>(s);
        return true;
    }

    bool Server::send(void const* data, std::size_t size) {
        auto bytes = static_cast<char const*>(data);
        while (m_client != -1 && size > 0) {
            Sock s = static_cast<Sock>(m_client);
            if (!waitFor(s, true, 1000)) return false;
            auto sent = ::send(s, bytes, static_cast<int>(size), SEND_FLAGS);
            if (sent <= 0) return false;
            bytes += sent;
            size -= static_cast<std::size_t>(sent);
        }
        return m_client != -1;
    }

    bool Server::receive(void* data, std::size_t size, int timeoutMs) {
        auto bytes = static_cast<char*>(data);
        while (m_client != -1 && size > 0) {
            Sock s = static_cast<Sock>(m_client);
            if (!waitFor(s, false, timeoutMs)) return false;
            auto got = recv(s, bytes, static_cast<int>(size), 0);
            if (got <= 0) return false;
            bytes += got;
            size -= static_cast<std::size_t>(got);
        }
        return m_client != -1;
    }

    void Server::drop() {
        if (m_client != -1) closeSock(m_client);
        m_client = -1;
    }
}
