// chrono_fix.cpp 的测试。板上的 libstdc++ 时钟是坏的，所以要在板上跑才有意义；主机上只检查写法。
// 板上：
//   $CXX -std=c++17 -Os -pthread project/tests/chrono_fix_test.cpp project/src/chrono_fix.cpp -o chrono_fix_test
// 不链 chrono_fix.cpp 再编一份做对照，在板上应当失败，或者被 alarm 杀掉。
// 主机：
//   g++ -std=c++17 -g -fsanitize=address,undefined -pthread project/tests/chrono_fix_test.cpp project/src/chrono_fix.cpp

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <future>
#include <mutex>
#include <thread>

#include <unistd.h>

namespace {

int g_fails = 0;

void Expect(bool ok, const char* what)
{
    if (ok)
        return;
    std::printf("FAIL: %s\n", what);
    ++g_fails;
}

long long ClockMs(clockid_t id)
{
    timespec t;
    clock_gettime(id, &t);
    return static_cast<long long>(t.tv_sec) * 1000LL + t.tv_nsec / 1000000;
}

template <typename Tp>
long long EpochMs(Tp tp)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(tp.time_since_epoch()).count();
}

// 100 ms 的等待：不能提前，板子忙时可以晚一些。
bool About100(long long ms)
{
    return ms >= 99 && ms <= 1000;
}

// 读数要落在前后两次 clock_gettime 之间；steady_clock 不能倒退。
void TestReadings()
{
    long long prev    = 0;
    bool      sys_ok  = true;
    bool      mono_ok = true;
    bool      order   = true;
    for (int i = 0; i < 2000; ++i) {
        const long long r0 = ClockMs(CLOCK_REALTIME);
        const long long s  = EpochMs(std::chrono::system_clock::now());
        const long long r1 = ClockMs(CLOCK_REALTIME);
        if (s < r0 || s > r1)
            sys_ok = false;
        const long long m0 = ClockMs(CLOCK_MONOTONIC);
        const long long st = EpochMs(std::chrono::steady_clock::now());
        const long long m1 = ClockMs(CLOCK_MONOTONIC);
        if (st < m0 || st > m1)
            mono_ok = false;
        if (st < prev)
            order = false;
        prev = st;
    }
    Expect(sys_ok, "system_clock::now() matches CLOCK_REALTIME");
    Expect(mono_ok, "steady_clock::now() matches CLOCK_MONOTONIC");
    Expect(order, "steady_clock::now() never goes back");
}

void TestCondWait()
{
    std::mutex              mu;
    std::condition_variable cv;
    bool                    timed = true;
    for (int i = 0; i < 5; ++i) {
        std::unique_lock<std::mutex> lk(mu);
        const long long              t0 = ClockMs(CLOCK_MONOTONIC);
        const bool r = cv.wait_for(lk, std::chrono::milliseconds(100), [] { return false; });
        if (r || !About100(ClockMs(CLOCK_MONOTONIC) - t0))
            timed = false;
    }
    Expect(timed, "condition_variable::wait_for(100 ms) times out on time");

    {
        std::unique_lock<std::mutex> lk(mu);
        const long long              t0 = ClockMs(CLOCK_MONOTONIC);
        const auto st = cv.wait_until(lk, std::chrono::steady_clock::now() + std::chrono::milliseconds(100));
        Expect(st == std::cv_status::timeout && About100(ClockMs(CLOCK_MONOTONIC) - t0),
               "condition_variable::wait_until(steady_clock + 100 ms) times out on time");
    }

    // 有人通知时要提前醒，不能等满。
    bool        flag = false;
    std::thread th([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        std::lock_guard<std::mutex> g(mu);
        flag = true;
        cv.notify_all();
    });
    {
        std::unique_lock<std::mutex> lk(mu);
        const long long              t0 = ClockMs(CLOCK_MONOTONIC);
        const bool r = cv.wait_for(lk, std::chrono::seconds(5), [&] { return flag; });
        Expect(r && ClockMs(CLOCK_MONOTONIC) - t0 < 1000, "condition_variable::wait_for wakes on notify");
    }
    th.join();
}

void TestFuture()
{
    std::promise<int> p;
    auto              f    = p.get_future();
    bool              fast = true;
    for (int i = 0; i < 5; ++i) {
        const long long t0 = ClockMs(CLOCK_MONOTONIC);
        const auto      st = f.wait_for(std::chrono::seconds(0));
        if (st != std::future_status::timeout || ClockMs(CLOCK_MONOTONIC) - t0 > 50)
            fast = false;
    }
    Expect(fast, "future::wait_for(0) returns timeout at once");
    p.set_value(1);
    Expect(f.wait_for(std::chrono::seconds(0)) == std::future_status::ready, "future::wait_for(0) sees ready");
}

void TestSleepUntil()
{
    const long long t0 = ClockMs(CLOCK_MONOTONIC);
    std::this_thread::sleep_until(std::chrono::steady_clock::now() + std::chrono::milliseconds(100));
    Expect(About100(ClockMs(CLOCK_MONOTONIC) - t0), "this_thread::sleep_until(steady_clock + 100 ms) on time");
}

}  // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    alarm(30);  // 坏的 wait_for 可能永远不醒，到时间直接被 SIGALRM 杀掉
    TestReadings();
    TestCondWait();
    TestFuture();
    TestSleepUntil();
    std::printf("chrono_fix_test: %s (%d failed)\n", g_fails ? "FAIL" : "PASS", g_fails);
    return g_fails ? 1 : 0;
}
