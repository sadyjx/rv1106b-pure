// 厂商 SN 认板。不打开 /dev/vendor_storage。配置里的 led_profile 不参与。
// g++ -std=c++17 -Iproject/src project/tests/sn_board_test.cpp -o /tmp/sn_board_test && /tmp/sn_board_test
#include "sn.hpp"

#include <cstdio>
#include <string>

namespace {

int g_fails = 0;

void Expect(bool ok, const char* what)
{
    if (ok)
        return;
    std::printf("FAIL: %s\n", what);
    ++g_fails;
}

void ExpectReason(bool read_ok, const std::string& raw, bool final_decision, bool rgb, const char* reason, const char* what)
{
    const Rv1106::BoardDecision d = Rv1106::DecideBoard(read_ok, raw);
    Expect(d.final_decision == final_decision, what);
    Expect(d.rgb == rgb, what);
    Expect(std::string(d.reason) == reason, what);
}

}  // namespace

int main()
{
    ExpectReason(true, "RV1106B-A", true, true, "sn_suffix_A", "ends with A");
    ExpectReason(true, "A", true, true, "sn_suffix_A", "only A");
    ExpectReason(true, "RV1106B-A\n", true, true, "sn_suffix_A", "trailing newline");
    ExpectReason(true, "RV1106B-A\r\n", true, true, "sn_suffix_A", "crlf");
    ExpectReason(true, std::string("RV1106B-A\0", 10), true, true, "sn_suffix_A", "embedded nul");
    ExpectReason(true, "\nA\n", true, true, "sn_suffix_A", "newline around A");

    ExpectReason(true, "RV1106B-B", true, false, "sn_suffix_not_A", "ends with B");
    ExpectReason(true, "RV1106B-a", true, false, "sn_suffix_not_A", "lowercase a is not A");
    ExpectReason(true, "a", true, false, "sn_suffix_not_A", "only lowercase a");
    ExpectReason(true, "rgb", true, false, "sn_suffix_not_A", "config word rgb is not a new-board sn");
    ExpectReason(true, "RV1106B-A ", true, false, "sn_suffix_not_A", "trailing space is not a terminator");

    ExpectReason(true, "", true, false, "sn_empty", "empty");
    ExpectReason(true, "\n\r", true, false, "sn_empty", "only newlines");
    ExpectReason(true, std::string("\0\0", 2), true, false, "sn_empty", "only nuls");

    ExpectReason(false, "RV1106B-A", false, false, "sn_unread", "failed read is not final even if buffer looks like A");
    ExpectReason(false, "", false, false, "sn_unread", "failed empty read");

    // 先失败、后成功：失败不得变成最终 mono。
    {
        Rv1106::BoardDecision first = Rv1106::DecideBoard(false, "");
        Expect(!first.final_decision, "unread is not latched");
        Rv1106::BoardDecision second = Rv1106::DecideBoard(true, "SN-A\n");
        Expect(second.final_decision && second.rgb, "later A latches rgb");
    }
    // 旧配置写成 rgb 也不能覆盖非 A 的 SN。
    {
        const char* ignored_config = "rgb";
        (void)ignored_config;
        Rv1106::BoardDecision d = Rv1106::DecideBoard(true, "OLD-BOARD");
        Expect(d.final_decision && !d.rgb, "non-A sn stays mono despite config rgb");
    }

    if (g_fails) {
        std::printf("%d failed\n", g_fails);
        return 1;
    }
    std::printf("sn_board_test ok\n");
    return 0;
}
