#ifndef HELPER_HPP
#define HELPER_HPP

#include <cstdint>
#include <ctime>

namespace Rv1106 {
    static inline int64_t Ts()
    {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
    }
}  // namespace Rv1106
#endif