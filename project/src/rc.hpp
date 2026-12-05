#ifndef __RC_HPP__
#define __RC_HPP__

#include <chrono>
#include <fstream>
#include <functional>
#include <iostream>
#include <thread>

#include <linux/input.h>

namespace Rv1106 {
    class RC
    {
        static constexpr const char* INPUT_PATH = "/dev/input/event0";

        using Event = struct input_event;

    public:
        enum class Key : uint16_t
        {
            unknown = 0,
            power   = 103,
            up      = 108,
            down    = 102
        };

        enum class State : int32_t
        {
            released = 0,
            pressed  = 1,
        };

        using OnChange = std::function<void(Key, State)>;

        RC(OnChange onChange)
        {
            // 等待 IR 驱动就绪，重试打开 /dev/input/event0
            while (true) {
                input_stream.open(INPUT_PATH, std::ios::binary);
                if (input_stream.is_open() && input_stream.good())
                    break;
                input_stream.close();
                std::cout << "[RC] waiting for " << INPUT_PATH << " ..." << std::endl;
                std::this_thread::sleep_for(std::chrono::milliseconds(1000));
            }
            std::thread(&RC::Loop, this, onChange).detach();
        }

    private:
        void Loop(OnChange onChange)
        {
            while (true) {
                auto [key, state] = Read();
                onChange(key, state);
            }
        }

        std::pair<Key, State> Read()
        {
            try {
                Event event;
                input_stream.read(reinterpret_cast<char*>(&event), sizeof(Event));
                return Parse(event);
            }
            catch (const std::exception& e) {
                throw e;
            }
        }

        static bool ValidKey(Key key) { return key == Key::power || key == Key::up || key == Key::down; }

        std::pair<Key, State> Parse(const Event& event)
        {
            if (event.type == 1) {
                if (ValidKey(static_cast<Key>(event.code))) {
                    return std::make_pair(static_cast<Key>(event.code), event.value ? State::pressed : State::released);
                }
            }
            return std::make_pair(Key::unknown, State::released);
        }

    private:
        std::ifstream input_stream;
    };
}  // namespace Rv1106

#endif