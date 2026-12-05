#ifndef ON_COMMAND_HPP
#define ON_COMMAND_HPP

#include <atomic>
#include <stdexcept>

#include "../src/config.hpp"
#include "../src/led.hpp"
#include "../src/utils.hpp"
#include "../src/indicator.hpp"
#include "../src/wifi.hpp"
#include "hexproto.h"

extern std::mutex           led_mtx;
extern std::atomic<int64_t> wifi_doConn_tick;

namespace Rv1106 {
    namespace HexProto {
        using namespace ::HexProto;

        enum class Command : uint8_t
        {
            identify        = 0,
            reset_cnt       = 1,
            heart_beat      = 2,
            set_in_eg_out   = 3,
            set_in_out      = 4,
            led_ctrl        = 5,
            wifi_switch     = 6,
            set_wifi_config = 7,
            set_box_id      = 8,
            set_camera_scan = 9,
        };

        static inline Raw OnCommand(const Raw& raw, const std::string& channel = "")
        {
            if (raw.empty())
                throw std::runtime_error("empty command");

            Command                  cmd    = static_cast<Command>(raw.front());
            const std::string        source = "hex" + (channel.empty() ? std::string("") : "/" + channel);
            switch (cmd) {
                case Command::identify: {
                    std::lock_guard<std::mutex> lck(led_mtx);
                    for (int i = 0; i < 3; i++) {
                        Rv1106::Led::Work(Rv1106::Led::State::On);
                        Rv1106::Led::Wifi(Rv1106::Led::State::On);
                        std::this_thread::sleep_for(std::chrono::milliseconds(300));
                        Rv1106::Led::Work(Rv1106::Led::State::Off);
                        Rv1106::Led::Wifi(Rv1106::Led::State::Off);
                        std::this_thread::sleep_for(std::chrono::milliseconds(300));
                    }
                    return raw;
                }
                case Command::reset_cnt: Config::manager.ResetCnt(source); return raw;
                case Command::heart_beat: return raw;
                case Command::set_in_eg_out: {
                    if (raw.size() < 2)
                        throw std::runtime_error("set_in_eg_out needs data");
                    Config::manager.SetInEgOut(raw[1] == 1);
                    return raw;
                }
                case Command::set_in_out: {
                    // 数据格式: in_count(2B big-endian) out_count(2B big-endian)
                    if (raw.size() < 5)
                        throw std::runtime_error("set_in_out needs 4 bytes data");
                    uint32_t in  = (static_cast<uint32_t>(raw[1]) << 8) | raw[2];
                    uint32_t out = (static_cast<uint32_t>(raw[3]) << 8) | raw[4];
                    Config::manager.SetInOut(in, out, source);
                    return raw;
                }
                case Command::led_ctrl: {
                    // 数据格式: led_ctrl(1B: 1=开启指示灯功能, 2=关闭指示灯功能)
                    if (raw.size() < 2)
                        throw std::runtime_error("led_ctrl needs data");
                    Config::manager.SetEnableLed(raw[1] == 1);
                    return raw;
                }
                case Command::wifi_switch: {
                    // 数据格式: wifi_switch(1B: 0=STA模式, 非0=AP模式)
                    // SN 末位不是大写 A：直接切射频。是新板：0→指示模式 1，非 0→指示模式 2（不是红键那种 1/2/3/4 循环）。
                    if (raw.size() < 2)
                        throw std::runtime_error("wifi_switch needs data");
                    static std::mutex           wifi_switch_mtx;
                    std::lock_guard<std::mutex> lck(wifi_switch_mtx);
                    if (Rv1106::Indicator::Rgb()) {
                        if (!Rv1106::Indicator::SetMode(raw[1] == 0 ? 1 : 2))
                            throw std::runtime_error("led mode rejected");
                    }
                    else if (raw[1] != 0)
                        Rv1106::Wifi::AP(Config::manager.GetApSsid(), Config::manager.GetApPassword());
                    else
                        Rv1106::Wifi::STA(Config::manager.GetSsid(), Config::manager.GetPassword());
                    return raw;
                }
                case Command::set_wifi_config: {
                    // 数据格式: ssid_len(1B) + ssid(N字节) + password(剩余字节)
                    if (raw.size() < 3)
                        throw std::runtime_error("set_wifi_config needs at least 2 bytes data");
                    uint8_t ssid_len = raw[1];
                    if (raw.size() < static_cast<size_t>(2 + ssid_len))
                        throw std::runtime_error("set_wifi_config ssid length mismatch");
                    std::string ssid(raw.begin() + 2, raw.begin() + 2 + ssid_len);
                    std::string pass(raw.begin() + 2 + ssid_len, raw.end());
                    if (ssid.empty())
                        throw std::runtime_error("ssid is invalid");
                    wifi_doConn_tick = Utils::MTs();
                    Rv1106::Wifi::STA(ssid, pass);
                    return raw;
                }
                case Command::set_box_id: {
                    // 数据格式: box_id(1B)
                    if (raw.size() < 2)
                        throw std::runtime_error("set_box_id needs data");
                    Config::manager.SetBoxId(raw[1]);
                    return raw;
                }
                case Command::set_camera_scan: {
                    // 数据格式: camera_scan_enable(1B: 1=开启, 2=关闭)
                    if (raw.size() < 2)
                        throw std::runtime_error("set_camera_scan needs data");
                    Config::manager.SetEnableCameraScan(raw[1] == 1);
                    return raw;
                }
                default: throw std::runtime_error("unknown command");
            }
        }
    }  // namespace HexProto
}  // namespace Rv1106

#endif