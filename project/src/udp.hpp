#ifndef UDP_HPP
#define UDP_HPP

#include <cstdint>
#include <functional>

#include "hv/UdpServer.h"

namespace Rv1106 {
    class Udp
    {
        static constexpr uint16_t MONITOR_PORT = 8798;
        static constexpr uint16_t SEND_PORT    = 8799;

    public:
        using OnBroadcast = std::function<void(const std::string& ip)>;

    public:
        Udp(OnBroadcast onBroadcast);
        ~Udp() = default;

    private:
        void SimpleSend(const std::string& ip, uint16_t port, const std::string& msg);

    private:
        hv::UdpServer server_;
    };
}  // namespace Rv1106

#endif
