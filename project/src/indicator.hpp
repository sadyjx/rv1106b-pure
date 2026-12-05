#ifndef INDICATOR_HPP
#define INDICATOR_HPP

#include "ac658_dual.hpp"
#include "led.hpp"
#include "sn.hpp"
#include "utils.hpp"
#include "wifi.hpp"

#include <iostream>
#include <mutex>

extern "C" {
int is_wifi_sta_mode(void);
int is_wifi_connected(void);
int wifi_ap_sta_count(void);
}

namespace Rv1106 {
namespace Indicator {

// 1 STA 蓝，2 AP 红，3 4G 绿，4 蓝牙蓝+红。不写入 config，开机按插入情况重算。
// 与 net_path 正交：这里不调用 SetNetPath / StopDual / DownNic。

inline std::mutex& Mu()
{
    static std::mutex mu;
    return mu;
}
inline int&  ModeRef() { static int v = 0; return v; }
inline bool& UserSet() { static bool v = false; return v; }
inline bool& Inited() { static bool v = false; return v; }
inline bool& GuessedAbsent() { static bool v = false; return v; }
// 模式 3 因未插入被收回。用户没手动选过模式时，会话再建立后回到 3（STA 已连则仍回 1）。
inline bool& LeftBecauseAbsent() { static bool v = false; return v; }
inline int64_t& BootMs() { static int64_t v = 0; return v; }
inline bool& BtUp() { static bool v = false; return v; }

// 没有蓝牙配网事件时保持 false，模式 4 一直慢闪。上层以后可调这个 hook。
inline void SetBtLinkUp(bool up)
{
    std::lock_guard<std::mutex> lock(Mu());
    BtUp() = up;
}

// 认板只看厂商 SN（/dev/vendor_storage id=1，与 0x0100 同一条）。清掉换行和 NUL 后末位是大写 A 才是新板。
// 不看 config、设备树、ircuta，也不看 gpio46 能不能 export。读不到时先当 mono，但不把这次失败缓存死。
inline bool Rgb() { return Sn::BoardIsRgb(); }

// 只认 STA 已关联且拿到 IP。AP 自己的地址不算。
inline bool StaLinkUp() { return is_wifi_sta_mode() == 1 && is_wifi_connected() == 1; }

inline bool Allowed(int mode, bool inserted)
{
    if (mode == 1 || mode == 2 || mode == 4)
        return true;
    return mode == 3 && inserted;
}

inline int Next(int cur, bool inserted)
{
    const int with4[]    = {1, 2, 3, 4};
    const int without4[] = {1, 2, 4};
    const int* seq       = inserted ? with4 : without4;
    const int  n         = inserted ? 4 : 3;
    int        i         = 0;
    for (; i < n; ++i) {
        if (seq[i] == cur)
            break;
    }
    if (i >= n)
        return seq[0];
    return seq[(i + 1) % n];
}

// 模式 2 维持 AP；模式 1 维持 STA；从 AP 进 3/4 时退回 STA，不关 4G。
inline void EnsureRadio(int mode)
{
    static int64_t last = 0;
    const int64_t  now  = Utils::MTs();
    const int      wifi = is_wifi_sta_mode();
    const bool     ap   = wifi == 0;
    const bool     sta  = wifi == 1;
    bool           need = false;
    if (mode == 2)
        need = !ap;
    else if (mode == 1)
        need = !sta;
    else
        need = ap;
    if (!need)
        return;
    if (last != 0 && now - last < 5000)
        return;
    last = now;
    if (mode == 2)
        Wifi::IndicatorAp();
    else
        Wifi::IndicatorSta();
}

inline void Paint(int mode, bool bt_up)
{
    constexpr uint32_t kSlow = 800;
    Led::State         blue  = Led::State::Off;
    Led::State         red   = Led::State::Off;
    Led::State         green = Led::State::Off;
    if (mode == 1) {
        blue = StaLinkUp() ? Led::State::On : Led::State::Blink;
    }
    else if (mode == 2) {
        const int n = wifi_ap_sta_count();
        static bool warned = false;
        if (n < 0 && !warned) {
            warned = true;
            std::cout << "[LED] ATBM_GET_STALIST failed, AP stays slow blink" << std::endl;
        }
        red = n > 0 ? Led::State::On : Led::State::Blink;
    }
    else if (mode == 3) {
        green = Ac658::CellDataReady() ? Led::State::On : Led::State::Blink;
    }
    else if (mode == 4) {
        // 未连：同一软件相位 800/800。已连：两灯同时常亮。绿灯保持灭。
        Led::WifiRedTogether(bt_up || Led::SlowOn());
        Led::Green(Led::State::Off);
        return;
    }
    Led::Wifi(blue, kSlow, kSlow);
    Led::Red(red, kSlow, kSlow);
    Led::Green(green);
}

inline void InitLocked()
{
    if (Inited())
        return;
    const bool known = Ac658::ModulePresenceKnown();
    bool       inserted = Ac658::ModuleInserted();
    if (!known) {
        if (BootMs() == 0)
            BootMs() = Utils::MTs();
        if (Utils::MTs() - BootMs() < 20000)
            return;
        inserted       = false;
        GuessedAbsent() = true;
    }
    int mode = inserted ? 3 : 1;
    if (inserted && StaLinkUp())
        mode = 1;
    ModeRef() = mode;
    Inited()  = true;
    std::cout << "[LED] rgb mode=" << mode << " inserted=" << (inserted ? 1 : 0) << std::endl;
}

inline void RefreshLocked()
{
    if (!Inited())
        return;
    const bool known    = Ac658::ModulePresenceKnown();
    const bool inserted = known && Ac658::ModuleInserted();
    if (GuessedAbsent() && inserted && !UserSet()) {
        GuessedAbsent()      = false;
        LeftBecauseAbsent()  = false;
        ModeRef()            = StaLinkUp() ? 1 : 3;
        std::cout << "[LED] module seen, mode=" << ModeRef() << std::endl;
    }
    // 会话没了还停在模式 3：收回模式 1。不改 net_path，不 StopDual，不 DownNic。
    if (!inserted && ModeRef() == 3) {
        ModeRef()           = 1;
        LeftBecauseAbsent() = !UserSet();
        std::cout << "[LED] module absent, mode=1" << std::endl;
    } else if (inserted && LeftBecauseAbsent() && !UserSet()) {
        LeftBecauseAbsent() = false;
        ModeRef()           = StaLinkUp() ? 1 : 3;
        std::cout << "[LED] module back, mode=" << ModeRef() << std::endl;
    }
    // 已插入且 STA 真连上：只从模式 3 自动回模式 1。不离开模式 2/4，不改 net_path。
    if (inserted && StaLinkUp() && ModeRef() == 3)
        ModeRef() = 1;
}

inline void Tick()
{
    if (!Rgb())
        return;
    int  mode = 0;
    bool bt   = false;
    {
        std::lock_guard<std::mutex> lock(Mu());
        InitLocked();
        if (!Inited())
            return;
        RefreshLocked();
        mode = ModeRef();
        bt   = BtUp();
    }
    EnsureRadio(mode);
    {
        std::lock_guard<std::mutex> lock(Mu());
        mode = ModeRef();
        bt   = BtUp();
    }
    Paint(mode, bt);
}

inline bool SetMode(int mode)
{
    if (!Rgb())
        return false;
    {
        std::lock_guard<std::mutex> lock(Mu());
        if (!Allowed(mode, Ac658::ModuleInserted()))
            return false;
        ModeRef()            = mode;
        Inited()             = true;
        UserSet()            = true;
        LeftBecauseAbsent()  = false;
    }
    EnsureRadio(mode);
    return true;
}

inline void Cycle()
{
    if (!Rgb())
        return;
    int mode = 1;
    {
        std::lock_guard<std::mutex> lock(Mu());
        const bool inserted = Ac658::ModuleInserted();
        mode                = Next(ModeRef() == 0 ? 1 : ModeRef(), inserted);
        ModeRef()           = mode;
        Inited()            = true;
        UserSet()           = true;
        LeftBecauseAbsent() = false;
        std::cout << "[LED] cycle mode=" << mode << " inserted=" << (inserted ? 1 : 0) << std::endl;
    }
    EnsureRadio(mode);
}

}  // namespace Indicator
}  // namespace Rv1106

#endif
