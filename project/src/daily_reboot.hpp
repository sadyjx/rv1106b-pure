#ifndef __DAILY_REBOOT_HPP__
#define __DAILY_REBOOT_HPP__

#include <cstdint>
#include <ctime>

namespace Rv1106 {
    namespace DailyReboot {
        static constexpr int  REBOOT_HOUR   = 3;
        static constexpr int  REBOOT_WINDOW = 15;                  // seconds
        static constexpr auto MAX_SPAN      = 24LL * 3600 * 1000;  // ms

        inline bool ShouldReboot(int64_t now_ms)
        {
            static int64_t last_ts = 0;

            const time_t now_sec = static_cast<time_t>(now_ms / 1000);
            struct tm    local_now;
            if (localtime_r(&now_sec, &local_now) == nullptr)
                return false;

            // Detect system time jump: if span since last check > 24h, skip reboot
            if (last_ts != 0 && now_ms - last_ts > MAX_SPAN) {
                last_ts = now_ms;
                return false;
            }
            last_ts = now_ms;

            // Only reboot on Wednesday (tm_wday=3) between 03:00:00 ~ 03:00:15
            if (local_now.tm_wday != 3 || local_now.tm_hour != REBOOT_HOUR || local_now.tm_min != 0
                || local_now.tm_sec > REBOOT_WINDOW)
                return false;

            return true;
        }
    }  // namespace DailyReboot
}  // namespace Rv1106

#endif
