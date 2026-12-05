#ifndef __REBOOT_HPP__
#define __REBOOT_HPP__

#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <iostream>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>

#include "watchdog.hpp"

namespace Rv1106 {
    // 所有重启动作统一走看门狗复位：以最小超时(~2.7ms)打开 WDT，不喂狗，硬件自动复位
    inline void ForceReboot()
    {
        std::cout << "[FORCE RESET] reboot via watchdog..." << std::endl;
        if (EnableWatchdog(1) >= 0) {
            // 看门狗已打开且不喂狗，等待硬件复位
            std::this_thread::sleep_for(std::chrono::seconds(5));
            // 5s 后仍未复位，说明看门狗异常，兜底 reboot
            std::cerr << "[FORCE RESET] watchdog not fired, fallback to reboot" << std::endl;
            ::system("reboot");
            return;
        }

        // 看门狗打开失败，fallback：写 TOPCRU 立即复位
        std::cerr << "[FORCE RESET] watchdog init failed, fallback to TOPCRU reset" << std::endl;
        int fd = ::open("/dev/mem", O_RDWR | O_SYNC);
        if (fd == -1) {
            std::cerr << "[FORCE RESET] open /dev/mem failed, fallback to reboot" << std::endl;
            ::system("reboot");
            return;
        }

        volatile unsigned int* cru_reg = static_cast<volatile unsigned int*>(
            ::mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0x20060000));
        if (cru_reg == MAP_FAILED) {
            std::cerr << "[FORCE RESET] mmap failed, fallback to reboot" << std::endl;
            ::close(fd);
            ::system("reboot");
            return;
        }

        *(cru_reg + (0x0C08 / 4)) = 0xFDB9;

        // 如果执行到这里，说明寄存器复位没有生效。
        std::cerr << "[FORCE RESET] reset failed, fallback to reboot" << std::endl;
        ::munmap(const_cast<unsigned int*>(cru_reg), 4096);
        ::close(fd);
        ::system("reboot");
    }
}  // namespace Rv1106

#endif
