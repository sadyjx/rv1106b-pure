#ifndef ON_QUERY_HPP
#define ON_QUERY_HPP

#include <stdexcept>

#include "../src/config.hpp"
#include "../src/utils.hpp"
#include "hexproto.h"

namespace Rv1106 {
    namespace HexProto {
        using namespace ::HexProto;

        enum class Query : uint8_t
        {
            get_watchdog_enable = 0,
            get_cpu_temp        = 1,
        };

        static inline Raw HandleQuery(const Raw& raw)
        {
            if (raw.empty())
                throw std::runtime_error("empty query");

            Query q = static_cast<Query>(raw.front());
            switch (q) {
                case Query::get_watchdog_enable:
                    return {static_cast<uint8_t>(Config::manager.GetEnableOfflineAutoReboot() ? 1 : 0)};
                case Query::get_cpu_temp: {
                    float    temp = Rv1106::Utils::ReadCpuTemp();
                    uint16_t val  = static_cast<uint16_t>(temp * 100);
                    return {static_cast<uint8_t>(val >> 8), static_cast<uint8_t>(val & 0xFF)};
                }
                default: throw std::runtime_error("unknown query");
            }
        }
    }  // namespace HexProto
}  // namespace Rv1106

#endif
