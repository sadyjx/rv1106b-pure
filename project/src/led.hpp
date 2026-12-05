#ifndef LED_HPP
#define LED_HPP

#include <chrono>
#include <fstream>
#include <string>

namespace Rv1106 {
    namespace Led {
        enum class State
        {
            On,
            Off,
            Blink,
        };

        static inline std::string __Brightness(const std::string& dir) { return dir + "/brightness"; }
        static inline std::string __Trigger(const std::string& dir) { return dir + "/trigger"; }
        static inline std::string __DelayOn(const std::string& dir) { return dir + "/delay_on"; }
        static inline std::string __DelayOff(const std::string& dir) { return dir + "/delay_off"; }

        static inline std::string __Read(const std::string& path)
        {
            std::string ret;
            std::ifstream(path) >> ret;
            return ret;
        }

        static inline void __Blink(const std::string& dir, bool on, uint32_t delay_on = 1000, uint32_t delay_off = 1000)
        {
            if (!on) {
                std::ofstream(__Trigger(dir)) << "none";
            }
            else {
                if (__Read(__Trigger(dir)) == "[none]")
                    std::ofstream(__Trigger(dir)) << "timer";
                if (__Read(__DelayOn(dir)) != std::to_string(delay_on))
                    std::ofstream(__DelayOn(dir)) << std::to_string(delay_on);
                if (__Read(__DelayOff(dir)) != std::to_string(delay_off))
                    std::ofstream(__DelayOff(dir)) << std::to_string(delay_off);
            }
        }
        static inline void __Switch(const std::string& dir, bool on)
        {
            std::ofstream(__Brightness(dir)) << on ? "1" : "0";
        }

        static inline void
        __Ctrl(const std::string& dir, State state, uint32_t delay_on = 1000, uint32_t delay_off = 1000)
        {
            switch (state) {
                case State::On:
                case State::Off:
                    __Blink(dir, false);
                    __Switch(dir, state == State::On);
                    break;
                case State::Blink: __Blink(dir, true, delay_on, delay_off); break;
            }
        }

        static inline void Wifi(State state, uint32_t delay_on = 1000, uint32_t delay_off = 1000)
        {
            __Ctrl("/sys/class/leds/wifi", state, delay_on, delay_off);
        }
        // 红灯走 ircuta（GPIO0_B4）。该脚同时是 acodec 的 pa-ctl-gpios，拉高可能带动音频功放。
        // 不碰 GPIO2_B2 / GPIO2_B3（真 IRCUT 电机）。
        static inline void Red(State state, uint32_t delay_on = 800, uint32_t delay_off = 800)
        {
            __Ctrl("/sys/class/leds/ircuta", state, delay_on, delay_off);
        }
        // 绿灯直接写 Linux GPIO 46（GPIO1_B6）。当前镜像没有 led_4g / btled 节点。
        static inline bool GreenReady()
        {
            static int ready = 0;
            if (ready == 1)
                return true;
            {
                std::ofstream exp("/sys/class/gpio/export");
                if (exp)
                    exp << "46";
            }
            std::ofstream dir("/sys/class/gpio/gpio46/direction");
            if (!dir)
                return false;
            dir << "out";
            ready = 1;
            return true;
        }
        static inline void GreenLevel(bool on)
        {
            if (!GreenReady())
                return;
            std::ofstream("/sys/class/gpio/gpio46/value") << (on ? "1" : "0");
        }
        static inline bool SlowOn()
        {
            using clock       = std::chrono::steady_clock;
            static const auto t0 = clock::now();
            const auto        ms = std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - t0).count();
            return (ms % 1600) < 800;
        }
        static inline void Green(State state)
        {
            if (state == State::Blink)
                GreenLevel(SlowOn());
            else
                GreenLevel(state == State::On);
        }
        // 模式 4 专用。内核 timer 每路灯各有一个相位，wifi 与 ircuta 会红蓝交替。
        // 这里先关掉两路 trigger，再按同一个 SlowOn() 写亮度：同半周期同亮，另半周期同灭。
        static inline void WifiRedTogether(bool on)
        {
            __Blink("/sys/class/leds/wifi", false);
            __Blink("/sys/class/leds/ircuta", false);
            const char* level = on ? "255" : "0";
            std::ofstream("/sys/class/leds/wifi/brightness") << level;
            std::ofstream("/sys/class/leds/ircuta/brightness") << level;
        }
        static inline void RgbOff()
        {
            Wifi(State::Off);
            Red(State::Off);
            Green(State::Off);
        }
        static inline void Work(State state, uint32_t delay_on = 1000, uint32_t delay_off = 1000)
        {
            __Ctrl("/sys/class/leds/work", state, delay_on, delay_off);
        }
        static inline void Detect(State state, uint32_t delay_on = 1000, uint32_t delay_off = 1000)
        {
            __Ctrl("/sys/class/leds/detect", state, delay_on, delay_off);
        }
    }  // namespace Led
}  // namespace Rv1106

#endif