#include "udp.hpp"

#include "hv/UdpClient.h"

#include <iostream>
#include <stdexcept>

#include "msg_format.hpp"
#include "msg_traits.hpp"

using json = nlohmann::json;

#define LOG std::cout << "[Udp]: "

namespace Rv1106 {
    Udp::Udp(OnBroadcast onBroadcast)
    {
        auto fd = server_.createsocket(MONITOR_PORT);
        if (fd < 0) {
            throw std::runtime_error("Udp::Udp() createsocket failed");
        }

        server_.onMessage = [this, onBroadcast](const hv::SocketChannelPtr& channel, hv::Buffer* buf) {
            auto raw = std::string((char*)buf->data(), buf->size());
            LOG << "onMessage(): " << raw << std::endl;
            try {
                Msg msg(json::parse(raw));
                if (msg.head.method == Proto::method_v<Proto::_0000_Broadcast>) {
                    auto        ip = Proto::_0000_Broadcast(msg.body).ip;
                    ErrCode     err(ErrCode::AuthFailed);
                    std::string headMsg  = "Auth Failed";
                    json        respBody = Proto::onMethod_v<Proto::_0000_Broadcast>(msg.body);
                    auto        pc       = Config::manager.GetProjectCode();
                    // if (pc.empty() || pc == msg.head.project_code) {
                    err     = ErrCode::Success;
                    headMsg = "";
                    // }
                    auto resp = Msg::Create(Proto::method_v<Proto::_0000_Broadcast>, err, headMsg, std::move(respBody));
                    SimpleSend(ip, SEND_PORT, json(resp).dump());
                    if (err == ErrCode::Success)
                        onBroadcast(ip);
                }
            }
            catch (const json::parse_error& e) {
                LOG << "msg parse failed" << std::endl;
            }
            catch (const std::exception& e) {
                LOG << "unknown error: " << e.what() << std::endl;
            }
        };
        server_.start();
    }

    void Udp::SimpleSend(const std::string& ip, uint16_t port, const std::string& msg)
    {
        hv::UdpClient client;
        if (client.createsocket(port, ip.c_str()) < 0)
            throw std::runtime_error("Udp::SimpleSend() createsocket failed");

        client.start();
        client.sendto(msg);
        while (hio_events(client.channel->io()) == 0)
            std::this_thread::yield();
        LOG << "sendto: " << ip << ":" << port << " " << msg << std::endl;
        //! auto close && stop
    }
}  // namespace Rv1106
