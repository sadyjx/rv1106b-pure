#ifndef __HEX_PROTO_GENERATOR_HPP__
#define __HEX_PROTO_GENERATOR_HPP__

#include <vector>

#include "../src/config.hpp"
#include "../src/utils.hpp"
#include "hexproto.h"

using namespace std;
namespace {
    uint8_t decimal_to_bcd(uint8_t decimal)
    {
        if (decimal > 99) {
            throw invalid_argument("Decimal value must be between 0 and 99.");
        }
        uint8_t high_nibble = decimal / 10;
        uint8_t low_nibble  = decimal % 10;
        return (high_nibble << 4) | low_nibble;
    }

    // 将 epoch 时间戳转换为 yy mm dd hh mm ss 格式的 6 字节 BCD 码
    vector<uint8_t> epoch_to_bcd(uint64_t epoch_seconds)
    {
        // 1. 将 epoch 秒数转换为 tm 结构体（UTC 时间）
        chrono::system_clock::time_point tp = chrono::system_clock::from_time_t(epoch_seconds);
        time_t                           tt = chrono::system_clock::to_time_t(tp);
        tm* utc_time                        = gmtime(&tt);  // 使用 gmtime 获取 UTC 时间，避免时区问题

        if (utc_time == nullptr) {
            throw runtime_error("Failed to convert time.");
        }

        // 2. 提取时间字段
        uint8_t year   = (utc_time->tm_year + 1900) % 100;  // 年份后两位 (00-99)
        uint8_t month  = utc_time->tm_mon + 1;              // 月份 (1-12)
        uint8_t day    = utc_time->tm_mday;                 // 日期 (1-31)
        uint8_t hour   = utc_time->tm_hour;                 // 小时 (0-23)
        uint8_t minute = utc_time->tm_min;                  // 分钟 (0-59)
        uint8_t second = utc_time->tm_sec;                  // 秒 (0-59)

        // 3. 转换为 BCD 码并组合
        vector<uint8_t> bcd_data(6);
        bcd_data[0] = decimal_to_bcd(year);
        bcd_data[1] = decimal_to_bcd(month);
        bcd_data[2] = decimal_to_bcd(day);
        bcd_data[3] = decimal_to_bcd(hour);
        bcd_data[4] = decimal_to_bcd(minute);
        bcd_data[5] = decimal_to_bcd(second);

        return bcd_data;
    }
}  // namespace

namespace Rv1106 {
    namespace HexProto {
        using namespace ::HexProto;
        std::vector<uint8_t> GenerateReport()
        {
            Raw raw;
            raw.push_back((uint8_t)((Config::APP_VERSION_HEX >> 24) & 0xFF));
            raw.push_back((uint8_t)((Config::APP_VERSION_HEX >> 16) & 0xFF));
            raw.push_back((uint8_t)((Config::APP_VERSION_HEX >> 8) & 0xFF));
            raw.push_back((uint8_t)((Config::APP_VERSION_HEX) & 0xFF));
            auto ip = Utils::HexIpAddr();
            raw.insert(raw.end(), ip.begin(), ip.end());
            auto mac = Utils::HexMacAddr();
            raw.insert(raw.end(), mac.begin(), mac.end());
            auto bcd = epoch_to_bcd(time(nullptr));
            raw.insert(raw.end(), bcd.begin(), bcd.end());
            auto in  = Config::manager.GetInCount();
            auto out = Config::manager.GetOutCount();
            raw.push_back((uint8_t)(in >> 8));
            raw.push_back((uint8_t)in);
            raw.push_back((uint8_t)(out >> 8));
            raw.push_back((uint8_t)out);
            return raw;
        };
    }  // namespace HexProto
}  // namespace Rv1106

#endif