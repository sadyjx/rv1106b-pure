#ifndef __BTN_HPP__
#define __BTN_HPP__

#include <atomic>
#include <cstdint>
#include <fstream>
#include <functional>
#include <linux/input.h>
#include <queue>
#include <thread>

#include "utils.hpp"

namespace Rv1106 {
    class BTN
    {
        static constexpr const char* INPUT_PATH = "/dev/input/event1";

        using Event = struct input_event;

    public:
        enum class Key : uint16_t
        {
            unknown = 0,
            power   = 116,
        };

        enum class State : uint8_t
        {
            released   = 0,
            pressed    = 1,
            long_press = 2,

            double_click = 3,
            click        = 4,
        };

        using OnChange = std::function<void(Key, State)>;

        BTN(OnChange onChange)
            : input_stream(INPUT_PATH, std::ios::binary)
            , _event({State::released, Utils::MTs()})
        {
            std::thread(&BTN::Monitor, this).detach();
            std::thread(&BTN::Loop, this, onChange).detach();
        }

        struct ET
        {
            State   first;
            int64_t second;
        };

    private:
        void Loop(OnChange onChange)
        {
            State   lastState   = State::released;
            int64_t lastStateTs = 0;
            bool    lastEmit    = false;

            ET last_event = {State::released, 0};

            while (true) {
                auto evt = _event.load();
                if (evt.first != last_event.first) {
                    // std::cout << "last state " << (int)lastState << " last event " << (int)last_event.first << " event "
                    //           << (int)evt.first << std::endl;
                    if (evt.first == State::released && last_event.first == State::pressed && lastState == State::click
                        && evt.second - lastStateTs <= 750) {
                        onChange(Key::power, State::double_click);
                        lastState = State::double_click;
                        lastEmit  = true;
                    }
                    else if (evt.first == State::released && last_event.first == State::pressed) {
                        lastState = State::click;
                        lastEmit  = false;
                    }
                    else if (evt.first == State::long_press) {
                        lastState = State::long_press;
                        lastEmit  = false;
                    }
                    else if (evt.first == State::pressed) {
                        last_event = {evt.first, INT64_MAX};
                        lastEmit   = true;
                        continue;
                    }
                    else {
                        lastState = State::released;
                        lastEmit  = true;
                    }
                    lastStateTs = evt.second;
                    last_event  = {evt.first, INT64_MAX};
                }
                else if (!lastEmit) {
                    if (lastState == State::click && Utils::MTs() - lastStateTs > 800) {
                        lastEmit  = true;
                        lastState = State::released;
                        onChange(Key::power, State::click);
                    }
                    else if (lastState == State::long_press && Utils::MTs() - lastStateTs > 3000) {
                        lastEmit  = true;
                        lastState = State::released;
                        onChange(Key::power, State::long_press);
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }

        void Monitor()
        {
            while (true) {
                auto [key, state] = Read();
                if (key == Key::unknown) {
                    std::this_thread::yield();
                    continue;
                }
                // std::cout << "key " << (int)key << " state " << (int)state << std::endl;
                _event.store({state, Utils::MTs()});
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

        static bool ValidKey(Key key) { return key == Key::power; }

        std::pair<Key, State> Parse(const Event& event)
        {
            if (event.type == 1) {
                if (ValidKey(static_cast<Key>(event.code))) {
                    return std::make_pair(static_cast<Key>(event.code), static_cast<State>(event.value));
                }
            }
            return std::make_pair(Key::unknown, State::released);
        }

    private:
        std::ifstream   input_stream;
        std::atomic<ET> _event;
    };
}  // namespace Rv1106

#endif