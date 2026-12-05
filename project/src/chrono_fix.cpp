// 修工具链 libstdc++ 的 std::chrono 时钟。
//
// 板上的 /lib/libstdc++.so.6.0.25（GCC 8.3，和工具链 sysroot 里是同一份代码）里，
// system_clock::now() 和 steady_clock::now() 用 syscall(263) 直接调 32 位的 clock_gettime，
// 而 uClibc-ng 开了 64 位 time_t（__UCLIBC_USE_TIME64__），结果却按 64 位的 timespec 读：
// 秒数里混进了纳秒，纳秒读到的是没初始化的栈。所以读数是乱码，有正有负，每次都不一样。
//
// 受影响的有：
// - condition_variable::wait_for / wait_until：GCC 8 用 system_clock 算截止时刻，结果等待随机地
//   立即返回或永远不醒。ac658_dual 的 WaitStop 就是这样卡死的，4G 握手失败后不再重试。
// - future::wait_for、this_thread::sleep_until。
// - HexProto 收包时判断两段数据是否隔了 200 ms（steady_clock）。
// - OpenCV 日志的时间戳。
//
// 在主程序里自己定义这两个函数，链接时主程序里的调用（包括头文件里展开的模板）都用这一份。
// 这份改用 C 库的 clock_gettime：C 库按 64 位 time_t 走 clock_gettime64，结果正确。
// libstdc++ 内部不调这两个函数，主程序加载的其他动态库也不用，所以只覆盖主程序就够了。
// 严格说，C++ 标准不允许程序往 std 里定义东西。这两个就是 libstdc++ 导出的符号，
// 以后换成修好的 libstdc++，这一份也仍然正确。
// 测试：project/tests/chrono_fix_test.cpp。

#include <chrono>
#include <ctime>

namespace std {
namespace chrono {
inline namespace _V2 {

system_clock::time_point system_clock::now() noexcept
{
    timespec tp;
    clock_gettime(CLOCK_REALTIME, &tp);
    return time_point(duration(chrono::seconds(tp.tv_sec) + chrono::nanoseconds(tp.tv_nsec)));
}

steady_clock::time_point steady_clock::now() noexcept
{
    timespec tp;
    clock_gettime(CLOCK_MONOTONIC, &tp);
    return time_point(duration(chrono::seconds(tp.tv_sec) + chrono::nanoseconds(tp.tv_nsec)));
}

}  // namespace _V2
}  // namespace chrono
}  // namespace std
