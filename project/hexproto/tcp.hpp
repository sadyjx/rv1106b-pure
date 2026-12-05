#ifndef __HEX_PROTO_TCP_HPP__
#define __HEX_PROTO_TCP_HPP__

#include <stdexcept>

#include "hv/TcpServer.h"

#include "basic.hpp"

namespace Rv1106 {
    namespace HexProto {
        using namespace ::HexProto;
        class TcpServer : public HexProtoProcessor
        {
        public:
            TcpServer(uint16_t port, Id id)
                : HexProtoProcessor(id, "tcp")
            {
                if (server_.createsocket(port) < 0)
                    throw std::runtime_error("HexProto::TcpServer createsocket");
                server_.setMaxConnectionNum(1);
                server_.setThreadNum(1);
                server_.onConnection = [this](const hv::SocketChannelPtr& conn) {
                    conn_ = conn;
                    std::cout << "[HexProto::TcpServer] onConnection " << conn->peeraddr() << std::endl;
                };
                server_.onMessage = [this](const hv::SocketChannelPtr& conn, hv::Buffer* buf) {
                    Raw raw((uint8_t*)buf->data(), (uint8_t*)buf->data() + buf->size());
                    std::cout << "[HexProto::TcpServer] onMessage " << ::HexProto::Dump(raw) << std::endl;
                    HexProtoProcessor::Process(raw);
                };
            }

            void Start() { server_.start(); }

        public:
            virtual void Send(const ::HexProto::Raw& raw)
            {
                if (conn_ && conn_->isConnected()) {
                    conn_->write(raw.data(), raw.size());
                }
                else {
                    throw std::runtime_error("connection is null");
                }
            }

        private:
            hv::TcpServer        server_;
            hv::SocketChannelPtr conn_;
        };
    }  // namespace HexProto
}  // namespace Rv1106

#endif