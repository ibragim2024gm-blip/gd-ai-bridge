#pragma once
#include <cstddef>
#include <cstdint>

namespace gdai {
    // Tiny localhost-only TCP server for a single client.
    class Server {
    public:
        ~Server();
        bool listen(std::uint16_t port);
        bool listening() const { return m_listen != -1; }
        bool connected() const { return m_client != -1; }
        bool poll();  // accepts a waiting client without blocking; true if one just connected
        bool send(void const* data, std::size_t size);
        bool receive(void* data, std::size_t size, int timeoutMs);
        void drop();  // closes the client only

    private:
        std::intptr_t m_listen = -1;
        std::intptr_t m_client = -1;
    };
}
