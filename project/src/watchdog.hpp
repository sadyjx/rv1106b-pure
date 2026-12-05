#ifndef __WATCHDOG_HPP__
#define __WATCHDOG_HPP__

#include <cstdint>
#include <fcntl.h>
#include <iostream>
#include <sys/mman.h>
#include <unistd.h>

namespace Rv1106 {

constexpr uint32_t WDT_CRU_BASE = 0x20000000;  // CRU 时钟/复位域
constexpr uint32_t WDT_BASE     = 0x208d0000;  // WDT 寄存器域
constexpr uint32_t WDT_PCLK_HZ  = 24000000;    // WDT PCLK，约 24MHz

// DW-WDT: timeout = 2^(16+TOP)/pclk，TOP 范围 0..15
// 返回指定 TOP 对应的实际超时秒数
inline double WdtTimeoutTop(uint32_t top)
{
    return static_cast<double>(1ULL << (16 + top)) / WDT_PCLK_HZ;
}

// 初始化并打开看门狗（开时钟门、释放复位、设超时、使能），不喂狗
// timeout_sec: 请求超时秒数，内部换算成 TOP(0..15)，实际约 0.0027s ~ 89.5s
// 返回实际生效的超时秒数；失败返回 -1
inline double EnableWatchdog(double timeout_sec)
{
    // 选择第一个实际超时 >= timeout_sec 的 TOP 档位
    uint32_t top = 15;
    for (uint32_t t = 0; t <= 15; ++t) {
        if (WdtTimeoutTop(t) >= timeout_sec) {
            top = t;
            break;
        }
    }
    double real = WdtTimeoutTop(top);
    if (real < timeout_sec) {
        std::cerr << "[WATCHDOG] requested " << timeout_sec << "s exceeds HW max "
                  << real << "s, clamped to TOP=15" << std::endl;
    }

    int fd = ::open("/dev/mem", O_RDWR | O_SYNC);
    if (fd == -1) {
        std::cerr << "[WATCHDOG] open /dev/mem failed" << std::endl;
        return -1;
    }

    // CRU 域：打开 WDT_NS 的 PCLK/TCLK 时钟门 + 释放 WDT_NS reset
    volatile unsigned int* cru = static_cast<volatile unsigned int*>(
        ::mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, WDT_CRU_BASE));
    if (cru == MAP_FAILED) {
        std::cerr << "[WATCHDOG] mmap CRU failed" << std::endl;
        ::close(fd);
        return -1;
    }
    *(cru + (0x0808 / 4)) = 0x00030000;  // 时钟门
    *(cru + (0x0A08 / 4)) = 0x00030000;  // 释放复位
    ::munmap(const_cast<unsigned int*>(cru), 4096);

    // WDT 域：设 TORR（TOP 高低 4 位一致）+ 使能 WDTCR（reset 模式，不喂狗）
    volatile unsigned int* wdt = static_cast<volatile unsigned int*>(
        ::mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, WDT_BASE));
    if (wdt == MAP_FAILED) {
        std::cerr << "[WATCHDOG] mmap WDT failed" << std::endl;
        ::close(fd);
        return -1;
    }
    uint32_t torr = (top & 0xF) | ((top & 0xF) << 4);
    *(wdt + (0x04 / 4)) = torr;
    // 使能前先喂一次狗，清除复位后未定义状态，避免使能后立刻超时触发
    *(wdt + (0x0C / 4)) = 0x76;
    *(wdt + (0x00 / 4)) = 0x00000001;

    std::cout << "[WATCHDOG] enabled, TOP=" << top << ", timeout=" << real
              << "s, no feed" << std::endl;

    ::munmap(const_cast<unsigned int*>(wdt), 4096);
    ::close(fd);
    return real;
}

// 喂狗：向 WDT RR 寄存器写 0x76
inline bool FeedWatchdog()
{
    int fd = ::open("/dev/mem", O_RDWR | O_SYNC);
    if (fd == -1) {
        std::cerr << "[WATCHDOG] feed: open /dev/mem failed" << std::endl;
        return false;
    }
    volatile unsigned int* wdt = static_cast<volatile unsigned int*>(
        ::mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, WDT_BASE));
    if (wdt == MAP_FAILED) {
        std::cerr << "[WATCHDOG] feed: mmap WDT failed" << std::endl;
        ::close(fd);
        return false;
    }
    *(wdt + (0x0C / 4)) = 0x76;
    ::munmap(const_cast<unsigned int*>(wdt), 4096);
    ::close(fd);
    return true;
}

}  // namespace Rv1106

#endif
