#ifndef __HEXPROTO_UART_HPP__
#define __HEXPROTO_UART_HPP__

#include "serial/serial.h"

#include "basic.hpp"
#include "config.hpp"
#include "hexproto.h"

namespace Rv1106 {
    namespace Config {
        extern Manager manager;
    }
}  // namespace Rv1106

namespace Rv1106 {
    namespace HexProto {
        using namespace ::HexProto;

        class Uart : public HexProtoProcessor
        {
        public:
            Uart(Id id,
                 const std::string& port,
                 uint32_t           baudrate  = 115200,
                 bool               force_valid = true,
                 const std::string& title      = "uart")
                : HexProtoProcessor(id, title)
                , uart_(port, baudrate, serial::Timeout::simpleTimeout(1000))
                , force_valid_(force_valid)
            {
            }

            void Start()
            {
                std::thread([this]() { Loop(); }).detach();
            }

            virtual void Send(const ::HexProto::Raw& raw) { uart_.write(raw.data(), raw.size()); }

        private:
            void Loop()
            {
                while (true) {
                    if (uart_.waitReadable()) {
                        auto raw = uart_.read(uart_.available());
                        if (force_valid_ || Config::manager.GetHexValidHours() > Config::manager.GetRunHours())
                            HexProtoProcessor::Process({raw.begin(), raw.end()});
                    }
                }
            }

        private:
            serial::Serial uart_;
            bool           force_valid_;
        };
    }  // namespace HexProto
}  // namespace Rv1106
#endif
