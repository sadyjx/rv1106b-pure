#ifndef RV1106B_AC658_SPI_HPP
#define RV1106B_AC658_SPI_HPP

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>

// spidev 全双工收发。一次 Transfer 对应一次 CS 拉低，帧长由调用方决定。

namespace Rv1106 {
namespace Ac658 {

class SpiDev {
public:
    SpiDev() = default;
    ~SpiDev();

    SpiDev(const SpiDev&)            = delete;
    SpiDev& operator=(const SpiDev&) = delete;

    bool Open(const std::string& path, uint32_t speed_hz, std::string* err);
    void Close();
    bool IsOpen() const { return fd_ >= 0; }

    bool Transfer(const uint8_t* tx, uint8_t* rx, std::size_t len, std::string* err);
    void set_speed_hz(uint32_t hz) { speed_hz_ = hz; }
    // 上一拍之后再传之前睡这么多微秒。0 表示不睡。默认 1000，v1 路径不变。
    void set_pace_us(int us) { pace_us_ = us < 0 ? 0 : us; }
    int  pace_us() const { return pace_us_; }
    // 为真时给这一次 SPI_IOC_MESSAGE 记墙钟，不含前面的 1 ms 间隔。
    void set_time_ioctl(bool on) { time_ioctl_ = on; }
    bool ioctl_timed() const { return ioctl_timed_; }
    int64_t last_ioctl_us() const { return last_ioctl_us_; }
    // 每次传输前固定睡的 1 ms。没睡（第一拍）则为 false。
    bool pace_timed() const { return pace_timed_; }
    int64_t last_pace_us() const { return last_pace_us_; }

    const std::string& path() const { return path_; }
    uint32_t           speed_hz() const { return speed_hz_; }

private:
    void Pace();

    int         fd_       = -1;
    uint32_t    speed_hz_ = 0;
    bool        time_ioctl_  = false;
    bool        ioctl_timed_ = false;
    bool        pace_timed_  = false;
    int         pace_us_     = 1000;
    int64_t     last_ioctl_us_ = 0;
    int64_t     last_pace_us_  = 0;
    std::string path_;
    bool        have_xfer_ = false;
    std::chrono::steady_clock::time_point last_xfer_{};
};

}  // namespace Ac658
}  // namespace Rv1106

#endif
