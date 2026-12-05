// 0x0234 / 0x0235 已从协议撤掉。本测试只读源码，不打开设备、不链接业务库。
// g++ -std=c++17 project/tests/led_proto_retired_test.cpp -o /tmp/led_proto_retired_test && /tmp/led_proto_retired_test
#include <fstream>
#include <iostream>
#include <string>

namespace {

int g_fails = 0;

std::string ReadFile(const char* path)
{
    std::ifstream in(path);
    if (!in) {
        std::printf("FAIL: cannot read %s\n", path);
        ++g_fails;
        return {};
    }
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void ExpectHas(const std::string& text, const char* needle, const char* what)
{
    if (text.find(needle) != std::string::npos)
        return;
    std::printf("FAIL: missing %s\n", what);
    ++g_fails;
}

void ExpectNone(const std::string& text, const std::string& needle, const char* what)
{
    if (text.find(needle) == std::string::npos)
        return;
    std::printf("FAIL: still present %s\n", what);
    ++g_fails;
}

// 拼出已撤销的标识，避免本文件自己含有这些符号。
std::string Tok(const char* a, const char* b) { return std::string(a) + b; }

}  // namespace

int main()
{
    const char* files[] = {
        "project/src/msg_proto.hpp",
        "project/src/msg_traits.hpp",
        "project/src/msg_method.hpp",
        "project/src/mqtt.cpp",
        "project/src/indicator.hpp",
        "project/hexproto/on_command.hpp",
    };
    std::string all;
    for (const char* path : files)
        all += ReadFile(path);

    const std::string gone[] = {
        Tok("_02", "34_"),
        Tok("_02", "35_"),
        Tok("QueryLed", "Mode"),
        Tok("SetLed", "Mode"),
        Tok("LedMode", "Rsp"),
        Tok("TRAITS_DEF(02", "34"),
        Tok("TRAITS_DEF(02", "35"),
        Tok("MethodPair<_02", "34"),
        Tok("MethodPair<_02", "35"),
    };
    for (const auto& needle : gone)
        ExpectNone(all, needle, needle.c_str());

    ExpectHas(all, "0x0234", "retired 0x0234 noted");
    ExpectHas(all, "0x0235", "retired 0x0235 noted");
    ExpectHas(all, "TRAITS_DEF(0206, Method::_0206_EnableLed)", "enable_led protocol kept");
    ExpectHas(all, "SetEnableLed", "generic led switch kept");
    ExpectHas(all, "wifi_switch", "hex wifi_switch kept");
    ExpectHas(all, "inline bool SetMode", "mode state machine kept");
    ExpectHas(all, "inline void Cycle", "button cycle kept");
    ExpectHas(all, "inline bool Rgb()", "SN board gate kept");

    const std::string led = ReadFile("project/src/led.hpp");
    ExpectHas(led, "GreenReady", "gpio green path kept");
    ExpectHas(led, "\"46\"", "gpio46 kept");

    const std::string sn = ReadFile("project/src/sn.hpp");
    ExpectHas(sn, "s.back() == 'A'", "uppercase A rule kept");

    const std::string cfg = ReadFile("project/src/config.hpp");
    ExpectHas(cfg, "APP_VERSION     = \"1.0.92\"", "string version is 1.0.92");
    ExpectHas(cfg, "enable_led", "enable_led config kept");
    ExpectNone(cfg, "led_profile;", "led_profile not a config field");

    if (g_fails) {
        std::printf("%d failed\n", g_fails);
        return 1;
    }
    std::printf("led_proto_retired_test ok\n");
    return 0;
}
