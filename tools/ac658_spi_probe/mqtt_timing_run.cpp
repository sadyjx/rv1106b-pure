#include "ac658_at.hpp"
#include "ac658_mqtt.hpp"
#include "ac658_v2_link.hpp"
#include "probe_shared.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <time.h>
#include <unistd.h>

namespace {

int NowMs()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int>(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

int64_t RealtimeMs()
{
    struct timespec rt;
    clock_gettime(CLOCK_REALTIME, &rt);
    return rt.tv_sec * 1000LL + rt.tv_nsec / 1000000LL;
}

int EnvMs(const char* name, int def)
{
    const char* e = std::getenv(name);
    if (!e || !*e)
        return def;
    return std::atoi(e);
}

bool        g_combo_drain_poll   = false;
uint16_t    g_combo_dn_thr       = 128;
bool        g_combo_abort           = false;
const char* g_combo_abort_reason    = nullptr;
bool        g_combo_mqtt_recovering = false;

class DriverPort : public Rv1106::Ac658::V2::AtPort {
public:
    explicit DriverPort(Rv1106::Ac658::V2::Driver& driver)
        : driver_(driver)
    {
    }
    bool Write(const std::string& data, std::string* err) override { return driver_.Write(data, err); }
    bool Poll(int wait_ms, std::string* err) override
    {
        if (g_combo_drain_poll) {
            for (int i = 0; i < 4; ++i)
                (void)driver_.MaybeBlkDnDrain(g_combo_dn_thr, err);
        }
        return driver_.Poll(wait_ms, err);
    }
    std::string Pull() override
    {
        const std::string out = driver_.Received();
        if (!out.empty()) {
            const char* path = std::getenv("AC658_DOWN_RAW_LOG");
            if (path && path[0]) {
                FILE* f = std::fopen(path, "ab");
                if (f) {
                    std::fwrite(out.data(), 1, out.size(), f);
                    std::fclose(f);
                }
            }
            raw_bytes_ += static_cast<uint64_t>(out.size());
        }
        driver_.DropReceived(out.size());
        return out;
    }
    uint64_t raw_bytes() const { return raw_bytes_; }

private:
    Rv1106::Ac658::V2::Driver& driver_;
    uint64_t                    raw_bytes_ = 0;
};

static void ComboPumpDown(Rv1106::Ac658::V2::Driver& link, Rv1106::Ac658::V2::AtClient& at, uint16_t dn_thr, int rounds)
{
    for (int i = 0; i < rounds; ++i) {
        std::string e;
        link.MaybeSampleStatusPeak(NowMs());
        (void)link.MaybeBlkDnDrain(dn_thr, &e);
        at.PumpWait(0);
    }
}

static void ComboWaitRxHeadroom(Rv1106::Ac658::V2::Driver& link, Rv1106::Ac658::V2::AtClient& at, uint16_t dn_thr,
                                uint16_t target)
{
    for (int spin = 0; spin < 100; ++spin) {
        Rv1106::Ac658::V2::Status st{};
        std::string               e;
        if (!link.SnapshotStatus(&st, &e))
            break;
        if (st.rx_unsent <= target)
            return;
        ComboPumpDown(link, at, dn_thr, 3);
    }
}

// 发布前把环上未读抽到这个水位（16–64）。超过 kComboRxPause 时先暂停上行。
static constexpr uint16_t kComboRxTarget = 32;
static constexpr uint16_t kComboRxPause  = 500;
// QoS0 真丢包只累计 down_loss_gaps，不中止。单跳 >=100 且修不回来，按解析/光标假洞中止。
static constexpr int kComboParseGapAbort = 100;
static constexpr int kComboRxDropStorm   = 8;
static int           g_combo_rx_drop_base = -1;

static void ComboRebaselineRxDrop(Rv1106::Ac658::V2::Driver& link)
{
    Rv1106::Ac658::V2::Status st{};
    if (link.SnapshotStatus(&st, nullptr))
        g_combo_rx_drop_base = static_cast<int>(st.rx_drop);
}

static uint16_t ComboDrainRx(Rv1106::Ac658::V2::Driver& link, Rv1106::Ac658::V2::AtClient& at, uint16_t target,
                             int rounds)
{
    const uint16_t thr = static_cast<uint16_t>(target + 1);
    uint16_t       rx  = link.LastRxUnsent();
    for (int i = 0; i < rounds; ++i) {
        if (g_combo_abort)
            break;
        Rv1106::Ac658::V2::Status st{};
        std::string               e;
        if (!link.SnapshotStatus(&st, &e))
            break;
        rx = st.rx_unsent;
        if (rx <= target)
            return rx;
        ComboPumpDown(link, at, thr, 2);
        rx = link.LastRxUnsent();
        if (rx <= target)
            return rx;
    }
    return rx;
}

// 返回 false：这一拍不要发上行（仍在暂停，或已因 CRC / 假洞等中止）。
static bool ComboPrepUplink(Rv1106::Ac658::V2::Driver& link, Rv1106::Ac658::V2::AtClient& at, int deadline_ms,
                            int* pauses)
{
    if (g_combo_rx_drop_base >= 0) {
        Rv1106::Ac658::V2::Status st{};
        std::string               e;
        if (link.SnapshotStatus(&st, &e)) {
            const int dr = static_cast<int>(st.rx_drop) - g_combo_rx_drop_base;
            if (dr >= 60000) {
                ComboRebaselineRxDrop(link);
            } else if (dr >= kComboRxDropStorm && !g_combo_abort && !g_combo_mqtt_recovering) {
                g_combo_abort        = true;
                g_combo_abort_reason = "rx_drop_storm";
                std::fprintf(stderr, "mqtt_updown_combo: rx_drop_storm delta=%d base=%d now=%u\n", dr,
                             g_combo_rx_drop_base, static_cast<unsigned>(st.rx_drop));
            }
        }
    }
    uint16_t rx = ComboDrainRx(link, at, kComboRxTarget, 40);
    if (g_combo_abort)
        return false;
    if (rx <= kComboRxPause)
        return true;
    if (pauses)
        ++*pauses;
    std::fprintf(stderr, "mqtt_updown_combo: pause uplink rx_unsent=%u\n", static_cast<unsigned>(rx));
    const int t0 = NowMs();
    while (rx > kComboRxTarget && NowMs() - t0 < 8000 && NowMs() < deadline_ms) {
        if (g_combo_abort)
            break;
        rx = ComboDrainRx(link, at, kComboRxTarget, 8);
    }
    std::fprintf(stderr, "mqtt_updown_combo: resume uplink rx_unsent=%u pause_ms=%d\n", static_cast<unsigned>(rx),
                 NowMs() - t0);
    if (g_combo_abort)
        return false;
    if (link.down_path_stats().blk_dn_crc > 0) {
        g_combo_abort        = true;
        g_combo_abort_reason = "blk_dn_crc";
        return false;
    }
    return rx <= kComboRxPause;
}

static bool ComboMqttDrop(const std::string& detail, const std::string& last_error)
{
    if (detail.find("605") != std::string::npos || detail.find("conn state 2") != std::string::npos)
        return true;
    return detail.find("not connected") != std::string::npos && last_error.find("conn state 2") != std::string::npos;
}

static bool MixMqttPublishRecoverable(const std::string& detail, const std::string& last_error)
{
    if (ComboMqttDrop(detail, last_error))
        return true;
    return detail.find("no > prompt") != std::string::npos || detail.find("down drain failed") != std::string::npos ||
           detail.find("prompt timeout") != std::string::npos;
}

static void PrintLossLocStatus(const char* tag, Rv1106::Ac658::V2::Driver& link)
{
    std::fprintf(stderr, "loss_loc status_%s\n", tag);
    link.ReadStatus();
}

struct DownBenchStats {
    int     received    = 0;
    int     last_seq    = -1;
    int     loss_gaps   = 0;
    int     ts_bad      = 0;
    int     seq_bad     = 0;
    int     reorder     = 0;
    int64_t last_pub_ms = 0;
    int64_t latency_sum = 0;
    int     latency_n   = 0;
    int     min_lat     = 999999;
    int     max_lat     = 0;
    int     bytes       = 0;
    int     span_first  = -1;
    int     span_last   = -1;
};

DownBenchStats* g_down = nullptr;

static void Percentiles(const std::vector<int>& v, int* p50, int* p95)
{
    if (!p50 || !p95)
        return;
    if (v.empty()) {
        *p50 = -1;
        *p95 = -1;
        return;
    }
    std::vector<int> a = v;
    std::sort(a.begin(), a.end());
    *p50 = a[static_cast<std::size_t>(a.size() * 50 / 100)];
    *p95 = a[static_cast<std::size_t>(a.size() * 95 / 100)];
}

// 长度域被撕开时 257,257,B,2140 会变成 25,B,22140。多或少一位、或改一位，都不是真丢包。
bool OneDigitEdit(int expected, int got)
{
    if (expected < 0 || got < 0 || expected == got)
        return false;
    const std::string a = std::to_string(expected);
    const std::string b = std::to_string(got);
    const int         na = static_cast<int>(a.size());
    const int         nb = static_cast<int>(b.size());
    if (std::abs(na - nb) > 1)
        return false;
    if (na == nb) {
        int diff = 0;
        for (int i = 0; i < na; ++i)
            diff += a[i] != b[i] ? 1 : 0;
        return diff == 1;
    }
    const std::string& s    = na < nb ? a : b;
    const std::string& more = na < nb ? b : a;
    int                i = 0, j = 0, skip = 0;
    while (i < static_cast<int>(s.size()) && j < static_cast<int>(more.size())) {
        if (s[static_cast<std::size_t>(i)] == more[static_cast<std::size_t>(j)]) {
            ++i;
            ++j;
        } else {
            ++skip;
            ++j;
            if (skip > 1)
                return false;
        }
    }
    return skip + (static_cast<int>(more.size()) - j) <= 1;
}

bool ParseSeqPayload(const char* tag, const std::string& payload, int* seq, int64_t* pub_ms, bool* ts_ok)
{
    if (ts_ok)
        *ts_ok = false;
    if (payload.size() < 4 || payload[0] != tag[0] || payload[1] != ',')
        return false;
    std::size_t i = 2;
    // 多出来的一个逗号：B,,952,1791944542899,
    if (i < payload.size() && payload[i] == ',')
        ++i;
    int         seq_digits = 0;
    int64_t     s64        = 0;
    while (i < payload.size() && payload[i] >= '0' && payload[i] <= '9') {
        s64 = s64 * 10 + (payload[i] - '0');
        ++seq_digits;
        ++i;
        if (seq_digits > 7)
            return false;
    }
    if (seq_digits < 1 || i >= payload.size() || payload[i] != ',')
        return false;
    ++i;
    // 序号末位被改成逗号：B,55,,1791946593388。时间戳还在，倒退修正会把它记成下一条。
    if (i < payload.size() && payload[i] == ',')
        ++i;
    int         ts_digits = 0;
    int64_t     t         = 0;
    while (i < payload.size() && payload[i] >= '0' && payload[i] <= '9') {
        t = t * 10 + (payload[i] - '0');
        ++ts_digits;
        ++i;
        if (ts_digits > 16)
            return false;
    }
    if (seq)
        *seq = static_cast<int>(s64);
    // 序号和毫秒时间戳之间的逗号被撕掉时，序号会吞进时间戳（超过 7 位）。那种串上面已经丢掉。
    // 序号本身有效、时间戳被截短时仍要记账，否则下一条正常序号会被当成 loss_gap。
    if (ts_digits < 12 || t < 1000000000000LL)
        return true;
    if (ts_ok)
        *ts_ok = true;
    if (pub_ms)
        *pub_ms = t;
    return true;
}

// 开头的 B, 被打坏时（,9,,1791947138646）序号解析失败，但 13 位毫秒时间戳还在。
bool FindBenchTimestamp(const std::string& payload, int64_t* pub_ms)
{
    for (std::size_t i = 0; i < payload.size(); ++i) {
        if (payload[i] < '0' || payload[i] > '9')
            continue;
        if (i > 0 && payload[i - 1] >= '0' && payload[i - 1] <= '9')
            continue;
        int64_t     t      = 0;
        int         digits = 0;
        std::size_t j      = i;
        while (j < payload.size() && payload[j] >= '0' && payload[j] <= '9' && digits < 17) {
            t = t * 10 + (payload[j] - '0');
            ++digits;
            ++j;
        }
        if (digits >= 12 && digits <= 16 && t >= 1000000000000LL) {
            if (pub_ms)
                *pub_ms = t;
            return true;
        }
        if (j > i)
            i = j - 1;
    }
    return false;
}

void OnDownBenchPub(const Rv1106::Ac658::V2::PublishMsg& msg)
{
    if (!g_down)
        return;
    const int now = NowMs();
    if (g_down->span_first < 0)
        g_down->span_first = now;
    g_down->span_last = now;
    int     seq = -1;
    int64_t pub_ms = 0;
    bool    ts_ok  = false;
    if (!ParseSeqPayload("B", msg.payload, &seq, &pub_ms, &ts_ok)) {
        int64_t ts = 0;
        if (g_down->last_seq >= 0 && g_down->last_pub_ms > 0 && FindBenchTimestamp(msg.payload, &ts) &&
            ts > g_down->last_pub_ms && ts - g_down->last_pub_ms <= 10000) {
            seq    = g_down->last_seq + 1;
            pub_ms = ts;
            ts_ok  = true;
            ++g_down->seq_bad;
            std::fprintf(stderr, "mqtt_down: seq_bad got=unparsed use=%d ts_dt=%lld\n", seq,
                         static_cast<long long>(ts - g_down->last_pub_ms));
        } else {
            ++g_down->received;
            g_down->bytes += static_cast<int>(msg.payload.size());
            return;
        }
    }
    ++g_down->received;
    g_down->bytes += static_cast<int>(msg.payload.size());
    if (!ts_ok) {
        ++g_down->ts_bad;
        std::fprintf(stderr, "mqtt_down: ts_bad seq=%d\n", seq);
    }
    // 序号倒退时不能把 last_seq 拉回去，否则下一条正常包会被记成几百个洞。
    // 2095 曾变成 B,209,<多了一位的时间戳>：和期望序号只差一位，时间戳却不能当新鲜依据。
    // 旧包重放的时间戳会明显更老，那种仍然只记 reorder。
    if (g_down->last_seq >= 0 && seq <= g_down->last_seq) {
        const int     expected = g_down->last_seq + 1;
        const bool    one_edit = OneDigitEdit(expected, seq);
        const bool    ts_fresh = ts_ok && g_down->last_pub_ms > 0 && pub_ms > g_down->last_pub_ms &&
                              pub_ms - g_down->last_pub_ms <= 10000;
        const bool ts_old = ts_ok && g_down->last_pub_ms > 0 && pub_ms + 2000 < g_down->last_pub_ms;
        if ((one_edit && !ts_old) || ts_fresh) {
            ++g_down->seq_bad;
            std::fprintf(stderr, "mqtt_down: seq_bad got=%d use=%d ts_dt=%lld\n", seq, expected,
                         ts_ok ? static_cast<long long>(pub_ms - g_down->last_pub_ms) : -1LL);
            seq = expected;
            if (!ts_fresh)
                ts_ok = false;
        }
    }
    if (g_down->last_seq >= 0 && seq <= g_down->last_seq) {
        ++g_down->reorder;
        const char* path = std::getenv("AC658_DOWN_SEQ_LOG");
        if (path && path[0]) {
            FILE* f = std::fopen(path, "a");
            if (f) {
                std::fprintf(f, "%d\n", seq);
                std::fclose(f);
            }
        }
        return;
    }
    if (g_down->last_seq >= 0 && seq > g_down->last_seq + 1) {
        const int64_t hole     = static_cast<int64_t>(seq) - g_down->last_seq - 1;
        const int     expected = g_down->last_seq + 1;
        const int64_t dt       = (ts_ok && g_down->last_pub_ms > 0) ? pub_ms - g_down->last_pub_ms : -1;
        // 2304 曾被收成 3044，时间戳仍只过了 130ms。真丢 N 条至少要大约 N*80ms，对不上就是序号坏了。
        const bool time_short = dt >= 0 && hole >= 1 && dt < hole * 40;
        if (time_short || (hole >= 100 && OneDigitEdit(expected, seq))) {
            ++g_down->seq_bad;
            std::fprintf(stderr, "mqtt_down: seq_bad got=%d use=%d ts_dt=%lld\n", seq, expected,
                         static_cast<long long>(dt));
            seq = expected;
        } else {
            const int add = hole > 100000 ? 100000 : static_cast<int>(hole);
            g_down->loss_gaps += add;
            std::fprintf(stderr, "mqtt_down: loss_gap hole=%d last=%d got=%d ts_dt=%lld\n", add, g_down->last_seq, seq,
                         static_cast<long long>(dt));
            if (hole >= kComboParseGapAbort && !g_combo_abort) {
                g_combo_abort        = true;
                g_combo_abort_reason = "parse_gap";
            }
        }
    }
    g_down->last_seq = seq;
    if (ts_ok && (g_down->last_pub_ms == 0 ||
                  (pub_ms > g_down->last_pub_ms && pub_ms - g_down->last_pub_ms <= 10000)))
        g_down->last_pub_ms = pub_ms;
    {
        const char* path = std::getenv("AC658_DOWN_SEQ_LOG");
        if (path && path[0]) {
            FILE* f = std::fopen(path, "a");
            if (f) {
                std::fprintf(f, "%d\n", seq);
                std::fclose(f);
            }
        }
    }
    if (!ts_ok)
        return;
    const int lat = static_cast<int>(RealtimeMs() - pub_ms);
    g_down->latency_sum += lat;
    ++g_down->latency_n;
    if (lat < g_down->min_lat)
        g_down->min_lat = lat;
    if (lat > g_down->max_lat)
        g_down->max_lat = lat;
}

bool SetMqttCachedMode(Rv1106::Ac658::V2::AtClient& at, int connect_id, int cached)
{
    const int                   to_ms = EnvMs("AC658_MQTT_CACHED_CFG_MS", 20000);
    const std::string           cmd =
        "AT+MQTTCFG=\"cached\"," + std::to_string(connect_id) + "," + std::to_string(cached);
    Rv1106::Ac658::V2::AtStatus st = at.Command(cmd, to_ms, Rv1106::Ac658::V2::LineIsOk);
    if (!st.ok)
        std::fprintf(stderr, "mqtt_cached_cfg fail cached=%d detail=%s\n", cached, st.detail.c_str());
    return st.ok;
}

// 透传结束后把 cached 模式积压在模组内的下行用 MQTTREAD 拉出（手册 §4.1.2）。
int DrainMqttCached(Rv1106::Ac658::V2::AtClient& at, int connect_id, int max_reads, int* drained_msgs)
{
    int drained      = 0;
    int empty_streak = 0;
    const int t0     = NowMs();
    const int budget = EnvMs("AC658_MQTTREAD_DRAIN_MS", 0);
    for (int i = 0; i < max_reads; ++i) {
        if (budget > 0 && NowMs() - t0 >= budget) {
            std::fprintf(stderr, "mqtt_cached_drain: stop budget_ms=%d drained=%d\n", budget, drained);
            break;
        }
        const std::string cmd = "AT+MQTTREAD=" + std::to_string(connect_id) + ",1500";
        bool              got_data = false;
        Rv1106::Ac658::V2::AtStatus st =
            at.Command(cmd, 12000, [&](const std::string& line) {
                if (line.find("+MQTTREAD:") != std::string::npos)
                    got_data = true;
                return Rv1106::Ac658::V2::LineIsOk(line);
            });
        if (!st.ok) {
            std::fprintf(stderr, "mqtt_cached_drain: stop i=%d reason=at_fail %s\n", i, st.detail.c_str());
            break;
        }
        if (!got_data) {
            ++empty_streak;
            if (empty_streak >= 8)
                break;
            continue;
        }
        empty_streak = 0;
        ++drained;
        for (int p = 0; p < 6; ++p)
            at.PumpWait(0);
    }
    if (drained_msgs)
        *drained_msgs = drained;
    return drained;
}

bool PrepModemLink(Rv1106::Ac658::V2::Driver& link, Rv1106::Ac658::V2::AtClient& at, std::string* err)
{
    link.DropReceived(link.Received().size());
    at.DiscardPendingLines();
    for (int i = 0; i < 5; ++i)
        at.Pump();
    Rv1106::Ac658::V2::AtStatus st = at.Retry("AT+CPIN?", 2000, 20, Rv1106::Ac658::V2::CpinReady);
    if (!st.ok) {
        if (err)
            *err = "CPIN not ready: " + st.detail;
        return false;
    }
    return true;
}

static bool TcpWindowEnsureMipcall(Rv1106::Ac658::V2::AtClient& at)
{
    using namespace Rv1106::Ac658::V2;
    auto query = [&](const std::string& cmd) {
        bool have = false;
        (void)at.Command(cmd, 4000, [&](const std::string& line) {
            if (MipcallHasIp(line)) {
                have = true;
                return true;
            }
            return LineIsOk(line) || LineIsError(line);
        });
        return have;
    };
    std::fprintf(stderr, "mqtt_http_mix: tcp_recover MIPCALL query\n");
    if (query("AT+MIPCALL?"))
        return true;
    std::fprintf(stderr, "mqtt_http_mix: tcp_recover MIPCALL dial\n");
    AtStatus st = at.Retry("AT+MIPCALL=1,1", 15000, 4, MipcallHasIp);
    if (st.ok || query("AT+MIPCALL?"))
        return true;
    std::fprintf(stderr, "mqtt_http_mix: tcp_recover MIPCALL fail %s\n", st.detail.c_str());
    return false;
}

static void TcpWindowBlkFinish(Rv1106::Ac658::V2::Driver& link)
{
    std::string prep_err;
    for (int fin = 0; fin < 12; ++fin) {
        (void)link.BlkUpFinishOutstanding(&prep_err);
        link.YieldSpi(120);
    }
    (void)link.WaitTxUsedZeroFast(12000, &prep_err);
    link.YieldSpi(400);
}

// 透传前后收 blk_pipe / 未完成 blk-up / 环上脏数据，避免 dma not armed（不用 PHY/SoftReset）。
static void TcpWindowDmaSanitize(Rv1106::Ac658::V2::Driver& link, Rv1106::Ac658::V2::AtClient& at, const char* tag)
{
    std::fprintf(stderr, "mqtt_http_mix: dma_sanitize tag=%s\n", tag ? tag : "?");
    link.set_blk_timeline(false);
    link.set_blk_pipe(false);
    for (int pass = 0; pass < 2; ++pass) {
        TcpWindowBlkFinish(link);
        std::string e;
        (void)link.MaybeBlkDnDrain(32, &e);
        link.YieldSpi(350);
    }
    link.DropReceived(link.Received().size());
    at.DiscardPendingLines();
    for (int i = 0; i < 24; ++i)
        at.PumpWait(0);
    const int settle_ms = EnvMs("AC658_MIX_DMA_SETTLE_MS", 800);
    const int t0        = NowMs();
    while (NowMs() - t0 < settle_ms) {
        for (int i = 0; i < 4; ++i)
            at.PumpWait(0);
        usleep(30000);
    }
    link.YieldSpi(500);
}

static void TcpWindowTeardown658(Rv1106::Ac658::V2::Driver& link)
{
    link.set_blk_timeline(false);
    link.set_blk_pipe(false);
    TcpWindowBlkFinish(link);
    link.YieldSpi(150);
}

static bool SetMqttCachedModeRetry(Rv1106::Ac658::V2::Driver& link, Rv1106::Ac658::V2::AtClient& at, int connect_id,
                                   int cached, int tries)
{
    if (tries < 1)
        tries = 1;
    for (int t = 0; t < tries; ++t) {
        if (SetMqttCachedMode(at, connect_id, cached))
            return true;
        std::fprintf(stderr, "mqtt_cached_cfg retry=%d/%d cached=%d\n", t + 1, tries, cached);
        at.DiscardPendingLines();
        for (int i = 0; i < 12; ++i)
            at.PumpWait(0);
        (void)PrepModemLink(link, at, nullptr);
        link.YieldSpi(300);
        if (t == 1 || t == 3)
            TcpWindowDmaSanitize(link, at, "cached_cfg_retry");
        const int cool_ms = EnvMs("AC658_MIX_CACHED_RETRY_COOL_MS", 1500);
        const int t0      = NowMs();
        while (NowMs() - t0 < cool_ms) {
            for (int i = 0; i < 4; ++i)
                at.PumpWait(0);
            usleep(50000);
        }
    }
    return false;
}

static bool MixInterWindowMqttHeal(Rv1106::Ac658::V2::Driver& link, Rv1106::Ac658::V2::AtClient& at, uint16_t dn_thr,
                                   Rv1106::Ac658::V2::MqttSession& mq, Rv1106::Ac658::V2::MqttBringUp& cfg);

static void MixAtPromptResync(Rv1106::Ac658::V2::AtClient& at)
{
    at.DiscardPendingLines();
    for (int i = 0; i < 24; ++i)
        at.PumpWait(0);
    (void)at.Command("AT", 5000, Rv1106::Ac658::V2::LineIsOk);
    for (int i = 0; i < 8; ++i)
        at.PumpWait(0);
}

static bool MixVerifyMqttUplink(Rv1106::Ac658::V2::AtClient& at, Rv1106::Ac658::V2::MqttSession& mq,
                                const Rv1106::Ac658::V2::MqttBringUp& cfg)
{
    MixAtPromptResync(at);
    const std::string mq_id = std::to_string(cfg.connect_id);
    Rv1106::Ac658::V2::AtStatus vst = at.Retry("AT+MQTTSTATE=" + mq_id, 6000, 5, Rv1106::Ac658::V2::MqttStateUp);
    if (vst.ok)
        return true;
    if (mq.connected()) {
        const Rv1106::Ac658::V2::AtStatus ps = mq.Publish(cfg.up_topic, "probe", cfg.qos);
        if (ps.ok)
            return true;
    }
    return false;
}

static bool MixBlockUntilMqttUplink(Rv1106::Ac658::V2::Driver& link, Rv1106::Ac658::V2::AtClient& at, uint16_t dn_thr,
                                    Rv1106::Ac658::V2::MqttSession& mq, Rv1106::Ac658::V2::MqttBringUp& cfg,
                                    int deadline_ms, const char* why)
{
    if (MixVerifyMqttUplink(at, mq, cfg))
        return true;
    g_combo_mqtt_recovering = true;
    g_combo_drain_poll      = true;
    ComboRebaselineRxDrop(link);
    std::fprintf(stderr, "mqtt_http_mix: uplink_gate blocked why=%s\n", why ? why : "?");
    const int gate0 = NowMs();
    while (NowMs() < deadline_ms - 25000 && !g_combo_abort) {
        if (MixVerifyMqttUplink(at, mq, cfg)) {
            std::fprintf(stderr, "mqtt_http_mix: uplink_gate open ms=%d\n", NowMs() - gate0);
            ComboRebaselineRxDrop(link);
            g_combo_mqtt_recovering = false;
            g_combo_drain_poll      = false;
            return true;
        }
        if (!MixInterWindowMqttHeal(link, at, dn_thr, mq, cfg)) {
            TcpWindowDmaSanitize(link, at, "uplink_gate");
            (void)PrepModemLink(link, at, nullptr);
            for (int i = 0; i < 16; ++i)
                at.PumpWait(0);
        }
        usleep(200000);
    }
    const bool ok = MixVerifyMqttUplink(at, mq, cfg);
    if (ok)
        ComboRebaselineRxDrop(link);
    g_combo_mqtt_recovering = false;
    g_combo_drain_poll      = false;
    return ok;
}

static bool MixPublishRecover(Rv1106::Ac658::V2::Driver& link, Rv1106::Ac658::V2::AtClient& at, uint16_t dn_thr,
                              Rv1106::Ac658::V2::MqttSession& mq, Rv1106::Ac658::V2::MqttBringUp& cfg)
{
    g_combo_mqtt_recovering = true;
    g_combo_drain_poll      = true;
    ComboRebaselineRxDrop(link);
    TcpWindowDmaSanitize(link, at, "pub_recover");
    (void)PrepModemLink(link, at, nullptr);
    const int drain0 = NowMs();
    while (NowMs() - drain0 < 22000) {
        ComboPumpDown(link, at, dn_thr, 4);
        ComboWaitRxHeadroom(link, at, dn_thr, 64);
        for (int i = 0; i < 6; ++i)
            at.PumpWait(0);
        Rv1106::Ac658::V2::Status st{};
        if (link.SnapshotStatus(&st, nullptr) && st.rx_unsent <= 64)
            break;
    }
    MixAtPromptResync(at);
    bool ok = MixInterWindowMqttHeal(link, at, dn_thr, mq, cfg);
    if (!ok) {
        MixAtPromptResync(at);
        ok = MixVerifyMqttUplink(at, mq, cfg);
        if (!ok) {
            const Rv1106::Ac658::V2::AtStatus ps = mq.Publish(cfg.up_topic, "rec", cfg.qos);
            ok = ps.ok;
        }
    }
    if (ok) {
        ComboRebaselineRxDrop(link);
        g_combo_mqtt_recovering = false;
        g_combo_drain_poll      = false;
        return true;
    }
    if (link.down_path_stats().blk_dn_crc > 0) {
        g_combo_mqtt_recovering = false;
        g_combo_drain_poll      = false;
        return false;
    }
    std::fprintf(stderr, "mqtt_http_mix: recover last_resort phy_rst (stuck)\n");
    std::string phy_err;
    if (link.RestartAfterPhyRst(&phy_err) != 0) {
        std::fprintf(stderr, "mqtt_http_mix: recover phy_rst fail %s\n", phy_err.c_str());
        g_combo_mqtt_recovering = false;
        g_combo_drain_poll      = false;
        return false;
    }
    ComboRebaselineRxDrop(link);
    cfg.fresh              = false;
    cfg.connect_timeout_ms = 90000;
    ok = mq.BringUp(cfg).ok && mq.connected() && MixVerifyMqttUplink(at, mq, cfg);
    g_combo_mqtt_recovering = false;
    g_combo_drain_poll      = false;
    return ok;
}

static bool MixEnvTruthy(const char* name)
{
    const char* e = std::getenv(name);
    return e && (e[0] == '1' || e[0] == 'y' || e[0] == 'Y');
}

static bool MixHttpGetWanted()
{
    return MixEnvTruthy("AC658_MIX_HTTP_GET");
}

// AC658_MIX_HTTP_GET_DEFER=1 or AC658_MIX_HTTP_GET_INLINE=0 → 不在 mix 进程内跑 GET（由独立 probe 进程验收）。
static bool MixHttpGetInline()
{
    if (!MixHttpGetWanted())
        return false;
    if (MixEnvTruthy("AC658_MIX_HTTP_GET_DEFER"))
        return false;
    const char* inl = std::getenv("AC658_MIX_HTTP_GET_INLINE");
    return !(inl && inl[0] == '0');
}

static void MixApplyHttpGetEnvDefaults()
{
    if (!MixHttpGetWanted() || MixEnvTruthy("AC658_MIX_HTTP_GET_KEEP_OFFSET_RESYNC"))
        return;
    const char* e = std::getenv("TCP_HTTP_GET_OFFSET_RESYNC");
    if (!e || !e[0])
        (void)setenv("TCP_HTTP_GET_OFFSET_RESYNC", "0", 1);
}

static void MixPrepBeforeCacheGet(Rv1106::Ac658::V2::Driver& link, Rv1106::Ac658::V2::AtClient& at, uint16_t dn_thr)
{
    link.set_blk_pipe(false);
    link.set_blk_timeline(false);
    g_combo_drain_poll = true;
    at.DiscardPendingLines();
    std::string ferr;
    (void)link.FlushStream(&ferr);
    for (int i = 0; i < 20; ++i)
        at.PumpWait(0);
    TcpWindowDmaSanitize(link, at, "pre_http_get");
    const int extra = EnvMs("AC658_MIX_PRE_GET_DRAIN_MS", 4000);
    const int     t0  = NowMs();
    while (NowMs() - t0 < extra) {
        ComboPumpDown(link, at, dn_thr, 4);
        ComboWaitRxHeadroom(link, at, dn_thr, 48);
        for (int i = 0; i < 4; ++i)
            at.PumpWait(0);
        usleep(20000);
    }
    link.YieldSpi(250);
    for (int i = 0; i < 16; ++i)
        at.PumpWait(0);
    std::fprintf(stderr, "mqtt_http_mix: PRE_HTTP_GET_DONE drain_ms=%d\n", extra);
}

static bool MixInterWindowCooldown(Rv1106::Ac658::V2::Driver& link, Rv1106::Ac658::V2::AtClient& at, uint16_t dn_thr,
                                   Rv1106::Ac658::V2::MqttSession& mq, Rv1106::Ac658::V2::MqttBringUp& cfg,
                                   int deadline_ms)
{
    const int yield_def = MixHttpGetWanted() ? 12000 : 5000;
    const int yield_ms  = EnvMs("AC658_MIX_INTER_YIELD_MS", yield_def);
    std::fprintf(stderr, "mqtt_http_mix: INTER_WINDOW_COOLDOWN yield_ms=%d\n", yield_ms);
    g_combo_drain_poll = true;
    const int t0 = NowMs();
    while (NowMs() - t0 < 35000) {
        ComboPumpDown(link, at, dn_thr, 4);
        ComboWaitRxHeadroom(link, at, dn_thr, 48);
        for (int i = 0; i < 4; ++i)
            at.PumpWait(0);
        Rv1106::Ac658::V2::Status st{};
        if (link.SnapshotStatus(&st, nullptr) && st.rx_unsent <= 48)
            break;
    }
    TcpWindowDmaSanitize(link, at, "inter_window");
    (void)PrepModemLink(link, at, nullptr);
    const int ty0 = NowMs();
    while (NowMs() - ty0 < yield_ms) {
        for (int i = 0; i < 6; ++i)
            at.PumpWait(0);
        usleep(40000);
    }
    while (!MixBlockUntilMqttUplink(link, at, dn_thr, mq, cfg, deadline_ms, "inter_window")) {
        if (g_combo_abort)
            return false;
        std::fprintf(stderr, "mqtt_http_mix: inter_window heal_blocked retry\n");
    }
    for (int i = 0; i < 16; ++i)
        at.PumpWait(0);
    ComboRebaselineRxDrop(link);
    std::fprintf(stderr, "mqtt_http_mix: INTER_WINDOW_DONE\n");
    return true;
}

// 透传窗口内（cached=1）：仅恢复数据面 + SPI，不发 MQTT PUB/SUB。
static bool TcpWindowRecoverModem(Rv1106::Ac658::V2::Driver& link, Rv1106::Ac658::V2::AtClient& at, bool phy_rst,
                                  std::string* err)
{
    std::fprintf(stderr, "mqtt_http_mix: tcp_recover begin phy_rst=%d\n", phy_rst ? 1 : 0);
    link.DropReceived(link.Received().size());
    at.DiscardPendingLines();
    (void)at.Command("AT+MIPCLOSE=1", 10000, [](const std::string& line) {
        return Rv1106::Ac658::V2::LineIsOk(line) || line.find("ERROR") != std::string::npos;
    });
    TcpWindowBlkFinish(link);
    for (int i = 0; i < 16; ++i)
        at.PumpWait(0);
    if (phy_rst) {
        std::string phy_err;
        if (link.RestartAfterPhyRst(&phy_err) != 0) {
            std::fprintf(stderr, "mqtt_http_mix: tcp_recover phy_rst fail %s\n", phy_err.c_str());
            if (err)
                *err = phy_err;
            return false;
        }
        link.YieldSpi(400);
        for (int i = 0; i < 12; ++i)
            at.PumpWait(0);
    }
    if (!PrepModemLink(link, at, err))
        std::fprintf(stderr, "mqtt_http_mix: tcp_recover prep_modem warn\n");
    if (!TcpWindowEnsureMipcall(at))
        return false;
    for (int i = 0; i < 12; ++i)
        at.PumpWait(0);
    ComboRebaselineRxDrop(link);
    return true;
}

static bool MixInterWindowMqttHeal(Rv1106::Ac658::V2::Driver& link, Rv1106::Ac658::V2::AtClient& at, uint16_t dn_thr,
                                   Rv1106::Ac658::V2::MqttSession& mq, Rv1106::Ac658::V2::MqttBringUp& cfg)
{
    const std::string mq_id = std::to_string(cfg.connect_id);
    int tries = EnvMs("AC658_MIX_INTER_HEAL_TRIES", 3);
    if (tries < 1)
        tries = 3;
    for (int t = 0; t < tries; ++t) {
        link.set_blk_pipe(false);
        link.set_blk_timeline(false);
        g_combo_drain_poll = true;
        const int drain0 = NowMs();
        while (NowMs() - drain0 < 28000) {
            ComboPumpDown(link, at, dn_thr, 4);
            ComboWaitRxHeadroom(link, at, dn_thr, 64);
            for (int i = 0; i < 6; ++i)
                at.PumpWait(0);
            Rv1106::Ac658::V2::Status st{};
            if (link.SnapshotStatus(&st, nullptr) && st.rx_unsent <= 64)
                break;
        }
        const Rv1106::Ac658::V2::AtStatus heal = mq.HealInterWindow();
        const bool                          conn = mq.connected();
        if (heal.ok) {
            std::fprintf(stderr, "mqtt_http_mix: inter_window mqtt_heal ok=1 heal_only try=%d\n", t + 1);
            return true;
        }
        Rv1106::Ac658::V2::AtStatus vst{};
        if (heal.ok || conn)
            vst = at.Retry("AT+MQTTSTATE=" + mq_id, 6000, 5, Rv1106::Ac658::V2::MqttStateUp);
        if (vst.ok) {
            std::fprintf(stderr, "mqtt_http_mix: inter_window mqtt_heal ok=1 connected=1 try=%d heal_ok=%d\n", t + 1,
                         heal.ok ? 1 : 0);
            return true;
        }
        if (!vst.ok && (conn || heal.detail.find("unreadable") != std::string::npos)) {
            std::fprintf(stderr, "mqtt_http_mix: inter_window heal pub_probe try=%d\n", t + 1);
            const Rv1106::Ac658::V2::AtStatus ps = mq.Publish(cfg.up_topic, "iw", cfg.qos);
            if (ps.ok) {
                std::fprintf(stderr,
                             "mqtt_http_mix: inter_window mqtt_heal ok=1 connected=1 try=%d via_pub=1\n", t + 1);
                return true;
            }
        }
        std::fprintf(stderr, "mqtt_http_mix: inter_window mqtt_heal ok=%d connected=%d try=%d detail=%s\n",
                     heal.ok ? 1 : 0, conn ? 1 : 0, t + 1,
                     heal.detail.empty() ? "state_verify_fail" : heal.detail.c_str());
        if (t + 1 >= tries)
            break;
        TcpWindowDmaSanitize(link, at, "inter_window_heal");
        (void)PrepModemLink(link, at, nullptr);
        for (int i = 0; i < 24; ++i)
            at.PumpWait(0);
    }
    std::fprintf(stderr, "mqtt_http_mix: inter_window modem_recover phy_rst=0\n");
    std::string err;
    if (TcpWindowRecoverModem(link, at, false, &err)) {
        link.set_blk_pipe(false);
        g_combo_drain_poll = true;
        const int drain0 = NowMs();
        while (NowMs() - drain0 < 20000) {
            ComboPumpDown(link, at, dn_thr, 4);
            for (int i = 0; i < 4; ++i)
                at.PumpWait(0);
        }
        const Rv1106::Ac658::V2::AtStatus heal = mq.HealInterWindow();
        Rv1106::Ac658::V2::AtStatus         vst =
            at.Retry("AT+MQTTSTATE=" + mq_id, 6000, 5, Rv1106::Ac658::V2::MqttStateUp);
        if (vst.ok) {
            std::fprintf(stderr, "mqtt_http_mix: inter_window mqtt_heal ok=1 after_modem_recover=1\n");
            return true;
        }
        if (heal.ok || mq.connected()) {
            const Rv1106::Ac658::V2::AtStatus ps = mq.Publish(cfg.up_topic, "iw", cfg.qos);
            if (ps.ok) {
                std::fprintf(stderr, "mqtt_http_mix: inter_window mqtt_heal ok=1 after_modem_recover via_pub=1\n");
                return true;
            }
        }
    }
    std::fprintf(stderr, "mqtt_http_mix: inter_window mqtt_heal last_resort phy_rst\n");
    if (!TcpWindowRecoverModem(link, at, true, &err)) {
        std::fprintf(stderr, "mqtt_http_mix: inter_window mqtt_heal phy_rst fail %s\n", err.c_str());
        return false;
    }
    cfg.fresh              = false;
    cfg.connect_timeout_ms = 90000;
    const Rv1106::Ac658::V2::AtStatus bu = mq.BringUp(cfg);
    const bool                          conn = mq.connected();
    Rv1106::Ac658::V2::AtStatus         vst =
        (bu.ok && conn) ? at.Retry("AT+MQTTSTATE=" + mq_id, 8000, 5, Rv1106::Ac658::V2::MqttStateUp)
                        : Rv1106::Ac658::V2::AtStatus{};
    const bool ok = bu.ok && conn && vst.ok;
    std::fprintf(stderr, "mqtt_http_mix: inter_window mqtt_heal ok=%d connected=%d after_phy=1\n", ok ? 1 : 0,
                 mq.connected() ? 1 : 0);
    return ok;
}

void MqttBenchCleanup(Rv1106::Ac658::V2::AtClient& at, int connect_id)
{
    (void)at.Command("AT+MQTTDISC=" + std::to_string(connect_id), 5000, [](const std::string& line) {
        return Rv1106::Ac658::V2::LineIsOk(line) || line.find("ERROR") != std::string::npos;
    });
    for (int i = 0; i < 8; ++i)
        at.Pump();
}

uint16_t BlkDnThreshold(int expect_payload)
{
    /* 64B 走 XFER。大包在环上积到 128 再 BLK_DN，不用阈值 1 硬刷。 */
    if (expect_payload >= 256)
        return 128;
    return 384;
}

}  // namespace

void PrintDownBenchSummary(int elapsed_ms, int expect_payload, int cached_mode, const DownBenchStats& stats,
                           const Rv1106::Ac658::V2::Driver& link, const char* tag)
{
    const Rv1106::Ac658::V2::Driver::DownPathStats& dn = link.down_path_stats();
    const Rv1106::Ac658::V2::StatusPeak&            pk = link.status_peak();
    const auto&                                     rs = link.retry_stats();
    const double bps =
        elapsed_ms > 0 ? static_cast<double>(stats.bytes) * 1000.0 / static_cast<double>(elapsed_ms) : 0.0;
    const double pps =
        elapsed_ms > 0 ? static_cast<double>(stats.received) * 1000.0 / static_cast<double>(elapsed_ms) : 0.0;
    const int span_ms = (stats.span_first >= 0 && stats.span_last > stats.span_first) ? stats.span_last - stats.span_first
                                                                                      : 0;
    const double pps_span =
        span_ms > 0 ? static_cast<double>(stats.received) * 1000.0 / static_cast<double>(span_ms) : pps;
    const int    lat_mean = stats.latency_n > 0 ? static_cast<int>(stats.latency_sum / stats.latency_n) : -1;
    std::fprintf(stderr,
                 "%s sec=%d payload=%d cached=%d rx=%d loss_gaps=%d reorder=%d bytes=%d bps=%.0f pps=%.2f "
                 "pps_span=%.2f span_ms=%d "
                 "lat_ms_mean=%d min=%d max=%d last_seq=%d xfer_polls=%llu blk_dn_pulls=%llu blk_dn_bytes=%llu "
                 "peak_rx_unsent=%u miso_magic=%d retries=%d "
                 "blk_dn_phase=%llu blk_dn_arm=%llu blk_dn_int_to=%llu blk_dn_crc=%llu\n",
                 tag, elapsed_ms / 1000, expect_payload, cached_mode, stats.received, stats.loss_gaps, stats.reorder,
                 stats.bytes,
                 bps, pps, pps_span, span_ms, lat_mean, stats.min_lat, stats.max_lat, stats.last_seq,
                 static_cast<unsigned long long>(dn.xfer_polls), static_cast<unsigned long long>(dn.blk_dn_pulls),
                 static_cast<unsigned long long>(dn.blk_dn_bytes), pk.max_rx_unsent, rs.miso_magic, rs.retries,
                 static_cast<unsigned long long>(dn.blk_dn_phase), static_cast<unsigned long long>(dn.blk_dn_arm),
                 static_cast<unsigned long long>(dn.blk_dn_int_to), static_cast<unsigned long long>(dn.blk_dn_crc));
}

int RunMqttDownBench(Rv1106::Ac658::V2::Driver& link, const std::string& mqtt_env, int run_sec, int expect_payload,
                     int cached_mode, const MqttDownBenchOpts& opts, std::string* err)
{
    using namespace Rv1106::Ac658::V2;
    if (run_sec < 1)
        run_sec = 15;
    link.ResetDownPathStats();
    link.ResetStatusPeak();
    if (!link.Start(err))
        return 2;
    DriverPort port(link);
    AtClient   at(port, NowMs);
    if (!PrepModemLink(link, at, err))
        return 2;
    DownBenchStats stats;
    g_down = &stats;
    at.OnPublish(OnDownBenchPub);
    MqttBringUp cfg;
    if (!LoadMqttEnv(mqtt_env, &cfg, err))
        return 2;
    cfg.fresh = true;
    MqttSession mq(at);
    MqttTransport tr;
    tr.link     = &link;
    // 512B 下行走 XFER。BLK_DN 的 GO 之后再钟控制帧会把 MISO 打成全 0，末包也会被旧 ack 卷掉。
    // 要块传输必须显式 --mqtt-down-force-blk。
    tr.blk_down = opts.force_blk_down && !opts.xfer_only;
    mq.SetTransport(tr);
    AtStatus boot = mq.BringUp(cfg);
    if (!boot.ok) {
        std::fprintf(stderr, "mqtt_down_bench: bringup fail %s (retry once)\n", boot.detail.c_str());
        MqttBenchCleanup(at, cfg.connect_id);
        usleep(5000000);
        if (!PrepModemLink(link, at, err)) {
            g_down = nullptr;
            return 2;
        }
        boot = mq.BringUp(cfg);
    }
    if (!boot.ok) {
        std::fprintf(stderr, "mqtt_down_bench: bringup fail %s\n", boot.detail.c_str());
        if (err)
            *err = boot.detail;
        g_down = nullptr;
        return 2;
    }
    if (!SetMqttCachedMode(at, cfg.connect_id, cached_mode))
        std::fprintf(stderr, "mqtt_down_bench: warn cached=%d cfg failed\n", cached_mode);
    const uint16_t dn_thr =
        opts.dn_thr_override > 0 ? opts.dn_thr_override : BlkDnThreshold(expect_payload);
    std::fprintf(stderr,
                 "mqtt_down_bench: ready sec=%d cached=%d expect_payload=%d blk_down=%d xfer_only=%d dn_thr=%u topic=%s\n",
                 run_sec, cached_mode, expect_payload, tr.blk_down ? 1 : 0, opts.xfer_only ? 1 : 0,
                 static_cast<unsigned>(dn_thr), cfg.down_topic.c_str());
    if (std::getenv("AC658_DOWN_RAW_LOG"))
        std::fprintf(stderr, "loss_loc raw_log=%s\n", std::getenv("AC658_DOWN_RAW_LOG"));
    PrintLossLocStatus("begin", link);
    const int t0 = NowMs();
    while (NowMs() - t0 < run_sec * 1000) {
        /* 不走 Tick：里面的 MQTTSTATE 和两次 Poll(20) 会在突发时把 rx 环打满，解析卡住后 pps 塌掉。 */
        if (tr.blk_down && !opts.xfer_only) {
            std::string e;
            link.MaybeSampleStatusPeak(NowMs());
            (void)link.MaybeBlkDnDrain(dn_thr, &e);
            at.PumpWait(0);
        } else {
            link.MaybeSampleStatusPeak(NowMs());
            for (int n = 0; n < 6; ++n)
                at.PumpWait(0);
        }
        usleep(1000);
    }
    /* 阈值 128 以下的末包还在环上。再按 1 字节水位排空，直到主机字节数连续几次不再涨。 */
    if (tr.blk_down && !opts.xfer_only) {
        int      stable = 0;
        uint64_t prev   = port.raw_bytes();
        for (int i = 0; i < 40 && stable < 4; ++i) {
            std::string e;
            (void)link.MaybeBlkDnDrain(1, &e);
            at.PumpWait(0);
            usleep(5000);
            const uint64_t nowb = port.raw_bytes();
            if (nowb == prev)
                ++stable;
            else {
                stable = 0;
                prev   = nowb;
            }
        }
    }
    const int elapsed_ms = NowMs() - t0;
    PrintLossLocStatus("end", link);
    std::fprintf(stderr, "loss_loc host_raw_bytes=%llu urc_publish_grep=%d\n",
                 static_cast<unsigned long long>(port.raw_bytes()),
                 static_cast<int>(stats.received));
    PrintDownBenchSummary(elapsed_ms, expect_payload, cached_mode, stats, link, "mqtt_down_bench_summary");
    if (!opts.skip_cleanup)
        MqttBenchCleanup(at, cfg.connect_id);
    g_down = nullptr;
    usleep(500000);
    sleep(2);
    return stats.received > 0 ? 0 : 3;
}

int RunMqttDownDiscCycle(Rv1106::Ac658::V2::Driver& link, const std::string& mqtt_env, int total_sec, int segment_sec,
                         int expect_payload, int cached_mode, std::string* err)
{
    using namespace Rv1106::Ac658::V2;
    if (segment_sec < 5)
        segment_sec = 30;
    if (total_sec < segment_sec)
        total_sec = segment_sec;
    const int cycles = total_sec / segment_sec;
    DownBenchStats agg;
    uint64_t       xfer = 0;
    uint64_t       blk  = 0;
    uint64_t       blk_b = 0;
    uint16_t       peak_max = 0;
    int            miso_max = 0;
    int            retries_max = 0;
    int            bringup_fail = 0;
    link.ResetDownPathStats();
    link.ResetStatusPeak();
    if (!link.Start(err))
        return 2;
    DriverPort port(link);
    AtClient   at(port, NowMs);
    if (!PrepModemLink(link, at, err))
        return 2;
    g_down = nullptr;
    at.OnPublish(OnDownBenchPub);
    MqttBringUp cfg;
    if (!LoadMqttEnv(mqtt_env, &cfg, err))
        return 2;
    MqttSession mq(at);
    MqttTransport tr;
    tr.link     = &link;
    tr.blk_down = expect_payload >= 128;
    mq.SetTransport(tr);
    std::fprintf(stderr,
                 "mqtt_down_disc_cycle: total=%d segment=%d cycles=%d payload=%d topic=%s\n", total_sec, segment_sec,
                 cycles, expect_payload, cfg.down_topic.c_str());
    for (int c = 0; c < cycles; ++c) {
        DownBenchStats seg;
        g_down = &seg;
        link.ResetDownPathStats();
        link.ResetStatusPeak();
        cfg.fresh = true;
        AtStatus boot = mq.BringUp(cfg);
        if (!boot.ok) {
            ++bringup_fail;
            std::fprintf(stderr, "mqtt_down_disc_cycle: cycle=%d bringup fail %s\n", c + 1, boot.detail.c_str());
            MqttBenchCleanup(at, cfg.connect_id);
            usleep(2000000);
            continue;
        }
        (void)SetMqttCachedMode(at, cfg.connect_id, cached_mode);
        std::fprintf(stderr, "mqtt_down_disc_cycle: cycle=%d/%d ready\n", c + 1, cycles);
        const int t0 = NowMs();
        const uint16_t dn_thr = BlkDnThreshold(expect_payload);
        while (NowMs() - t0 < segment_sec * 1000) {
            if (tr.blk_down) {
                std::string e;
                link.MaybeSampleStatusPeak(NowMs());
                (void)link.MaybeBlkDnDrain(dn_thr, &e);
            } else {
                link.MaybeSampleStatusPeak(NowMs());
            }
            mq.Tick();
            at.Pump();
            usleep(3000);
        }
        agg.received += seg.received;
        agg.loss_gaps += seg.loss_gaps;
        agg.reorder += seg.reorder;
        agg.bytes += seg.bytes;
        agg.last_seq = seg.last_seq;
        const Driver::DownPathStats& dn = link.down_path_stats();
        xfer += dn.xfer_polls;
        blk += dn.blk_dn_pulls;
        blk_b += dn.blk_dn_bytes;
        if (link.status_peak().max_rx_unsent > peak_max)
            peak_max = link.status_peak().max_rx_unsent;
        const auto& rs = link.retry_stats();
        if (rs.miso_magic > miso_max)
            miso_max = rs.miso_magic;
        if (rs.retries > retries_max)
            retries_max = rs.retries;
        std::fprintf(stderr, "mqtt_down_disc_cycle_seg sec=%d cycle=%d rx=%d loss=%d peak=%u miso=%d\n", segment_sec,
                     c + 1, seg.received, seg.loss_gaps, link.status_peak().max_rx_unsent, rs.miso_magic);
        MqttBenchCleanup(at, cfg.connect_id);
        g_down = nullptr;
        usleep(500000);
        sleep(2);
    }
    g_down = nullptr;
    const int elapsed_ms = total_sec * 1000;
    const double bps =
        elapsed_ms > 0 ? static_cast<double>(agg.bytes) * 1000.0 / static_cast<double>(elapsed_ms) : 0.0;
    const double pps =
        elapsed_ms > 0 ? static_cast<double>(agg.received) * 1000.0 / static_cast<double>(elapsed_ms) : 0.0;
    std::fprintf(stderr,
                 "mqtt_down_disc_cycle_summary total_sec=%d segment_sec=%d cycles=%d payload=%d bringup_fail=%d "
                 "rx=%d loss_gaps=%d bytes=%d bps=%.0f pps=%.2f xfer_polls=%llu blk_dn_pulls=%llu blk_dn_bytes=%llu "
                 "peak_rx_unsent=%u miso_magic=%d retries=%d\n",
                 total_sec, segment_sec, cycles, expect_payload, bringup_fail, agg.received, agg.loss_gaps, agg.bytes,
                 bps, pps, static_cast<unsigned long long>(xfer), static_cast<unsigned long long>(blk),
                 static_cast<unsigned long long>(blk_b), peak_max, miso_max, retries_max);
    return agg.received > 0 ? 0 : 3;
}

int RunSpiPumpBench(Rv1106::Ac658::V2::Driver& link, int run_sec, std::string* err)
{
    using namespace Rv1106::Ac658::V2;
    if (run_sec < 1)
        run_sec = 60;
    link.ResetDownPathStats();
    link.ResetStatusPeak();
    if (!link.Start(err))
        return 2;
    std::fprintf(stderr, "spi_pump_bench: ready sec=%d (no MQTT)\n", run_sec);
    int status_reads = 0;
    const int t0 = NowMs();
    int       last_status = 0;
    while (NowMs() - t0 < run_sec * 1000) {
        std::string e;
        (void)link.Poll(0, &e);
        link.MaybeSampleStatusPeak(NowMs());
        const int now = NowMs();
        if (now - last_status >= 50) {
            last_status = now;
            if (link.SampleStatusPeakNow(&e))
                ++status_reads;
        }
        usleep(1000);
    }
    const Driver::DownPathStats& dn = link.down_path_stats();
    const auto&                  rs = link.retry_stats();
    const int                    elapsed = NowMs() - t0;
    std::fprintf(stderr,
                 "spi_pump_bench_summary sec=%d xfer_polls=%llu status_reads=%d peak_rx_unsent=%u miso_magic=%d "
                 "retries=%d elapsed_ms=%d\n",
                 run_sec, static_cast<unsigned long long>(dn.xfer_polls), status_reads, link.status_peak().max_rx_unsent,
                 rs.miso_magic, rs.retries, elapsed);
    return rs.miso_magic > 50 ? 3 : 0;
}

int RunMqttUpBench(Rv1106::Ac658::V2::Driver& link, const std::string& mqtt_env, int run_sec, int up_payload,
                   std::string* err)
{
    using namespace Rv1106::Ac658::V2;
    if (run_sec < 1)
        run_sec = 60;
    if (up_payload < 16)
        up_payload = 512;
    link.ResetDownPathStats();
    link.ResetStatusPeak();
    if (!link.Start(err))
        return 2;
    DriverPort port(link);
    AtClient   at(port, NowMs);
    if (!PrepModemLink(link, at, err))
        return 2;
    MqttBringUp cfg;
    if (!LoadMqttEnv(mqtt_env, &cfg, err))
        return 2;
    cfg.fresh = true;
    MqttSession mq(at);
    MqttTransport tr;
    tr.link = &link;
    // 纯上行，与 --mqtt-run bench-up 一样不开 blk_down。等 '>' 只靠 Publish 里的 PumpWait。
    tr.blk_down = false;
    mq.SetTransport(tr);
    if (!mq.BringUp(cfg).ok) {
        if (err)
            *err = "bringup";
        return 2;
    }
    int up_ok = 0;
    int up_fail = 0;
    int pub_ms_sum = 0;
    int pub_ms_max = 0;
    int up_seq = 0;
    std::fprintf(stderr, "mqtt_up_bench: ready sec=%d up_payload=%d blk_down=%d topic=%s\n", run_sec, up_payload,
                 tr.blk_down ? 1 : 0, cfg.up_topic.c_str());
    const int t0 = NowMs();
    int       last_pub = 0;
    while (NowMs() - t0 < run_sec * 1000) {
        const int now = NowMs();
        if (now - last_pub >= 400) {
            last_pub = now;
            const int   seq = ++up_seq;
            std::string body(static_cast<std::size_t>(up_payload), 'U');
            body.replace(0, 16, "U," + std::to_string(seq) + "," + std::to_string(RealtimeMs()) + ",");
            const int  t_pub = NowMs();
            AtStatus   ps    = mq.Publish(cfg.up_topic, body, cfg.qos);
            const int  pub_ms = NowMs() - t_pub;
            pub_ms_sum += pub_ms;
            if (pub_ms > pub_ms_max)
                pub_ms_max = pub_ms;
            if (ps.ok)
                ++up_ok;
            else {
                ++up_fail;
                std::fprintf(stderr, "mqtt_up_bench: pub fail %s\n", ps.detail.c_str());
            }
        }
        // 纯上行不要再开 BLK_DN。2KB 正文走 BLK_UP，中间插一次下行 DMA 会把下一拍控制帧打进未结束的块。
        link.MaybeSampleStatusPeak(NowMs());
        mq.Tick();
        at.Pump();
        usleep(2000);
    }
    const Driver::DownPathStats& dn = link.down_path_stats();
    const auto&                  rs = link.retry_stats();
    std::fprintf(stderr,
                 "mqtt_up_bench_summary sec=%d up_payload=%d up_ok=%d up_fail=%d pub_ms_mean=%d pub_ms_max=%d "
                 "xfer_polls=%llu blk_dn_pulls=%llu peak_rx_unsent=%u miso_magic=%d retries=%d\n",
                 run_sec, up_payload, up_ok, up_fail, up_ok > 0 ? pub_ms_sum / up_ok : 0, pub_ms_max,
                 static_cast<unsigned long long>(dn.xfer_polls), static_cast<unsigned long long>(dn.blk_dn_pulls),
                 link.status_peak().max_rx_unsent, rs.miso_magic, rs.retries);
    MqttBenchCleanup(at, cfg.connect_id);
    return up_fail == 0 && up_ok > 0 ? 0 : 3;
}

struct UpDownMixStats {
    int down_rx     = 0;
    int up_ok       = 0;
    int up_fail     = 0;
    int up_seq      = 0;
    int pub_urc_sum = 0;
    int pub_ms_sum  = 0;
    int pub_ms_max  = 0;
};

int RunMqttUpDownMix(Rv1106::Ac658::V2::Driver& link, const std::string& mqtt_env, int run_sec, std::string* err)
{
    using namespace Rv1106::Ac658::V2;
    if (run_sec < 30)
        run_sec = 60;
    link.ResetDownPathStats();
    if (!link.Start(err))
        return 2;
    DriverPort port(link);
    AtClient   at(port, NowMs);
    if (!PrepModemLink(link, at, err))
        return 2;
    DownBenchStats down;
    g_down = &down;
    at.OnPublish(OnDownBenchPub);
    MqttBringUp cfg;
    if (!LoadMqttEnv(mqtt_env, &cfg, err))
        return 2;
    cfg.fresh = true;
    MqttSession mq(at);
    MqttTransport tr;
    tr.link   = &link;
    tr.blk_up = true;
    // 下行在正文/ACK 阶段抽。等 '>' 不走 BLK_DN（Publish 里只 PumpWait）。
    tr.blk_down = true;
    mq.SetTransport(tr);
    if (!mq.BringUp(cfg).ok) {
        g_down = nullptr;
        if (err)
            *err = "bringup";
        return 2;
    }
    (void)SetMqttCachedMode(at, cfg.connect_id, 0);
    UpDownMixStats st;
    std::fprintf(stderr, "mqtt_updown_mix: ready sec=%d (start external down pub + up sub now)\n", run_sec);
    const int t0 = NowMs();
    int       last_small = 0;
    int       last_large = 0;
    while (NowMs() - t0 < run_sec * 1000) {
        const int now = NowMs();
        if (now - last_small >= 500) {
            last_small = now;
            const int   seq = ++st.up_seq;
            std::string body(512, 'S');
            body.replace(0, 16, "U," + std::to_string(seq) + "," + std::to_string(RealtimeMs()) + ",");
            const int t_pub = NowMs();
            AtStatus  ps  = mq.Publish(cfg.up_topic, body, cfg.qos);
            const int pub_ms = NowMs() - t_pub;
            st.pub_ms_sum += pub_ms;
            if (pub_ms > st.pub_ms_max)
                st.pub_ms_max = pub_ms;
            st.pub_urc_sum += mq.pub_wait_down_urc();
            if (ps.ok)
                ++st.up_ok;
            else {
                ++st.up_fail;
                std::fprintf(stderr, "mqtt_updown_mix: pub512 fail %s\n", ps.detail.c_str());
            }
        }
        if (now - last_large >= 2000) {
            last_large = now;
            const int   seq = ++st.up_seq;
            std::string body(1994, 'L');
            body.replace(0, 16, "U," + std::to_string(seq) + "," + std::to_string(RealtimeMs()) + ",");
            const int t_pub = NowMs();
            AtStatus  ps  = mq.Publish(cfg.up_topic, body, cfg.qos);
            const int pub_ms = NowMs() - t_pub;
            st.pub_ms_sum += pub_ms;
            if (pub_ms > st.pub_ms_max)
                st.pub_ms_max = pub_ms;
            st.pub_urc_sum += mq.pub_wait_down_urc();
            if (ps.ok)
                ++st.up_ok;
            else
                ++st.up_fail;
        }
        {
            std::string e;
            link.MaybeSampleStatusPeak(NowMs());
            (void)link.MaybeBlkDnDrain(128, &e);
        }
        mq.Tick();
        at.Pump();
        usleep(2000);
    }
    st.down_rx = down.received;
    const Driver::DownPathStats& dn = link.down_path_stats();
    const auto&                  rs = link.retry_stats();
    std::fprintf(stderr,
                 "mqtt_updown_mix_summary sec=%d down_rx=%d down_loss_gaps=%d up_ok=%d up_fail=%d up_seq=%d "
                 "pub_wait_down_urc_sum=%d pub_ms_mean=%d pub_ms_max=%d xfer_polls=%llu blk_dn_pulls=%llu "
                 "blk_dn_bytes=%llu peak_rx_unsent=%u miso_magic=%d retries=%d\n",
                 run_sec, st.down_rx, down.loss_gaps, st.up_ok, st.up_fail, st.up_seq, st.pub_urc_sum,
                 st.up_ok > 0 ? st.pub_ms_sum / st.up_ok : 0, st.pub_ms_max,
                 static_cast<unsigned long long>(dn.xfer_polls), static_cast<unsigned long long>(dn.blk_dn_pulls),
                 static_cast<unsigned long long>(dn.blk_dn_bytes), link.status_peak().max_rx_unsent, rs.miso_magic,
                 rs.retries);
    MqttBenchCleanup(at, cfg.connect_id);
    g_down = nullptr;
    usleep(500000);
    return (st.up_fail == 0 && st.down_rx > 0) ? 0 : 3;
}

int RunMqttUpDownCombo(Rv1106::Ac658::V2::Driver& link, const std::string& mqtt_env, int run_sec, int up_payload,
                       int down_payload, bool blk_up, int pub_piece_ms, std::string* err)
{
    using namespace Rv1106::Ac658::V2;
    if (run_sec < 1)
        run_sec = 120;
    if (up_payload < 64)
        up_payload = 1024;
    if (down_payload < 64)
        down_payload = 256;
    if (pub_piece_ms < 1)
        pub_piece_ms = 1;
    g_combo_abort           = false;
    g_combo_abort_reason    = nullptr;
    g_combo_rx_drop_base    = -1;
    link.ResetDownPathStats();
    link.ResetStatusPeak();
    if (!link.Start(err))
        return 2;
    DriverPort port(link);
    AtClient   at(port, NowMs);
    if (!PrepModemLink(link, at, err))
        return 2;
    DownBenchStats stats;
    g_down = &stats;
    at.OnPublish(OnDownBenchPub);
    MqttBringUp cfg;
    if (!LoadMqttEnv(mqtt_env, &cfg, err))
        return 2;
    cfg.fresh = true;
    cfg.connect_timeout_ms = 90000;
    MqttSession mq(at);
    MqttTransport tr;
    tr.link         = &link;
    tr.blk_up       = blk_up;
    tr.piece_gap_ms = pub_piece_ms;
    // 等 '>' 期间 Publish 只 PumpWait；blk_down 只在灌正文和等 +MQTTPUB 时抽环。
    tr.blk_down = true;
    mq.SetTransport(tr);
    AtStatus boot = mq.BringUp(cfg);
    if (!boot.ok) {
        std::fprintf(stderr, "mqtt_updown_combo: boot_fail detail=%s\n",
                     boot.detail.empty() ? "unknown" : boot.detail.c_str());
        g_down = nullptr;
        if (err)
            *err = boot.detail;
        return 2;
    }
    const uint16_t dn_thr = BlkDnThreshold(down_payload);
    (void)SetMqttCachedMode(at, cfg.connect_id, 0);
    PrintLossLocStatus("begin", link);
    {
        Rv1106::Ac658::V2::Status st{};
        std::string               e;
        if (link.SnapshotStatus(&st, &e))
            g_combo_rx_drop_base = static_cast<int>(st.rx_drop);
    }
    int up_ok = 0;
    int up_fail = 0;
    int up_seq = 0;
    int recoveries = 0;
    int recover_gaps = 0;
    int rx_pause = 0;
    std::vector<int> up_lat_ms;
    std::fprintf(stderr,
                 "mqtt_updown_combo: ready sec=%d up_payload=%d down_payload=%d blk_up=%d piece_gap_ms=%d dn_thr=%u "
                 "rx_target=%u pause_at=%u\n",
                 run_sec, up_payload, down_payload, blk_up ? 1 : 0, pub_piece_ms, static_cast<unsigned>(dn_thr),
                 static_cast<unsigned>(kComboRxTarget), static_cast<unsigned>(kComboRxPause));
    if (std::getenv("AC658_DOWN_RAW_LOG"))
        std::fprintf(stderr, "loss_loc raw_log=%s\n", std::getenv("AC658_DOWN_RAW_LOG"));
    const int t0       = NowMs();
    const int deadline = t0 + run_sec * 1000;
    while (NowMs() - t0 < run_sec * 1000) {
        if (g_combo_abort)
            break;
        if (!ComboPrepUplink(link, at, deadline, &rx_pause)) {
            if (g_combo_abort)
                break;
            continue;
        }
        const int   seq = ++up_seq;
        std::string body(static_cast<std::size_t>(up_payload), 'U');
        body.replace(0, 16, "U," + std::to_string(seq) + "," + std::to_string(RealtimeMs()) + ",");
        const int t_pub = NowMs();
        g_combo_dn_thr     = dn_thr;
        g_combo_drain_poll = false;
        AtStatus ps        = mq.Publish(cfg.up_topic, body, cfg.qos);
        // 没看到 '>' 就再发一条 AT 会把命令写进仍开着的数据模式。停在这一条上。
        const int lat = NowMs() - t_pub;
        if (ps.ok) {
            ++up_ok;
            up_lat_ms.push_back(lat);
        } else if (ComboMqttDrop(ps.detail, mq.LastError())) {
            std::fprintf(stderr, "mqtt_updown_combo: recover seq=%d detail=%s\n", seq, ps.detail.c_str());
            (void)ComboDrainRx(link, at, kComboRxTarget, 40);
            if (link.down_path_stats().blk_dn_crc > 0) {
                g_combo_abort        = true;
                g_combo_abort_reason = "blk_dn_crc";
                ++up_fail;
                break;
            }
            // DISC 到重新 SUB 这几秒 broker 的 QoS0 会丢。这段空号记在 recover_gaps，不把重连判死。
            g_combo_dn_thr     = static_cast<uint16_t>(kComboRxTarget + 1);
            g_combo_drain_poll = true;
            const int gaps_before = stats.loss_gaps;
            AtStatus  rs          = mq.Recover();
            g_combo_drain_poll    = false;
            g_combo_dn_thr        = dn_thr;
            auto forgive_gaps = [&](int gap_during) {
                if (gap_during <= 0)
                    return;
                recover_gaps += gap_during;
                stats.loss_gaps -= gap_during;
                if (g_combo_abort_reason && std::strcmp(g_combo_abort_reason, "parse_gap") == 0) {
                    g_combo_abort        = false;
                    g_combo_abort_reason = nullptr;
                }
                std::fprintf(stderr, "mqtt_updown_combo: recover_gap lost=%d\n", gap_during);
            };
            if (rs.ok && mq.connected()) {
                forgive_gaps(stats.loss_gaps - gaps_before);
                ++recoveries;
                std::fprintf(stderr, "mqtt_updown_combo: recovered seq=%d recoveries=%d\n", seq, recoveries);
                continue;
            }
            if (link.down_path_stats().blk_dn_crc > 0) {
                ++up_fail;
                std::fprintf(stderr, "mqtt_updown_combo: recover_fail seq=%d detail=blk_dn_crc\n", seq);
                g_combo_abort        = true;
                g_combo_abort_reason = "blk_dn_crc";
                break;
            }
            // 重连没回来：PHY_RST 再完整开机一次。这之前不要打 recover_fail，外面的监视会把探针杀掉。
            std::fprintf(stderr, "mqtt_updown_combo: recover retry phy_rst seq=%d detail=%s\n", seq,
                         rs.detail.empty() ? "not connected" : rs.detail.c_str());
            std::string phy_err;
            const int   prc = link.RestartAfterPhyRst(&phy_err);
            if (prc != 0) {
                ++up_fail;
                std::fprintf(stderr, "mqtt_updown_combo: recover_fail seq=%d detail=phy_rst %s\n", seq,
                             phy_err.empty() ? "reset failed" : phy_err.c_str());
                g_combo_abort        = true;
                g_combo_abort_reason = "up_fail";
                break;
            }
            cfg.connect_timeout_ms = 90000;
            AtStatus boot2         = mq.BringUp(cfg);
            if (boot2.ok && mq.connected()) {
                forgive_gaps(stats.loss_gaps - gaps_before);
                ++recoveries;
                std::fprintf(stderr, "mqtt_updown_combo: recovered seq=%d recoveries=%d via=phy_rst\n", seq,
                             recoveries);
                continue;
            }
            ++up_fail;
            std::fprintf(stderr, "mqtt_updown_combo: recover_fail seq=%d detail=%s\n", seq,
                         boot2.detail.empty() ? "phy bringup failed" : boot2.detail.c_str());
            g_combo_abort        = true;
            g_combo_abort_reason = "up_fail";
            break;
        } else {
            ++up_fail;
            std::fprintf(stderr, "mqtt_updown_combo: up_fail seq=%d detail=%s\n", seq, ps.detail.c_str());
            g_combo_abort        = true;
            g_combo_abort_reason = "up_fail";
            break;
        }
        const auto& dn = link.down_path_stats();
        if (dn.blk_dn_crc > 0) {
            g_combo_abort        = true;
            g_combo_abort_reason = "blk_dn_crc";
            break;
        }
        if (g_combo_abort)
            break;
    }
    const int elapsed_ms = NowMs() - t0;
    PrintLossLocStatus("end", link);
    const Driver::DownPathStats& dn = link.down_path_stats();
    const auto&                  rs = link.retry_stats();
    const double                 up_pps =
        elapsed_ms > 0 ? static_cast<double>(up_ok) * 1000.0 / static_cast<double>(elapsed_ms) : 0.0;
    const double down_pps =
        elapsed_ms > 0 ? static_cast<double>(stats.received) * 1000.0 / static_cast<double>(elapsed_ms) : 0.0;
    int lat_p50 = -1;
    int lat_p95 = -1;
    Percentiles(up_lat_ms, &lat_p50, &lat_p95);
    int delta_rx_drop  = -1;
    int delta_blk_fail = -1;
    {
        Rv1106::Ac658::V2::Status st{};
        std::string               e;
        if (link.SnapshotStatus(&st, &e) && g_combo_rx_drop_base >= 0)
            delta_rx_drop = static_cast<int>(st.rx_drop) - g_combo_rx_drop_base;
    }
    std::fprintf(stderr,
                 "loss_loc host_raw_bytes=%llu urc_publish_grep=%d\n",
                 static_cast<unsigned long long>(port.raw_bytes()), stats.received);
    std::fprintf(stderr,
                 "mqtt_updown_combo_summary sec=%d up_payload=%d blk_up=%d down_payload=%d up_ok=%d up_fail=%d "
                 "recoveries=%d recover_gaps=%d rx_pause=%d "
                 "up_msgs_per_s=%.2f up_lat_ms_p50=%d up_lat_ms_p95=%d down_rx=%d down_loss_gaps=%d ts_bad=%d seq_bad=%d reorder=%d down_pps=%.2f "
                 "peak_rx_unsent=%u delta_rx_drop=%d delta_blk_fail=%d blk_dn_crc=%llu miso_magic=%d retries=%d "
                 "abort=%d abort_reason=%s\n",
                 run_sec, up_payload, blk_up ? 1 : 0, down_payload, up_ok, up_fail, recoveries, recover_gaps,
                 rx_pause, up_pps,
                 lat_p50, lat_p95, stats.received, stats.loss_gaps, stats.ts_bad, stats.seq_bad, stats.reorder, down_pps,
                 link.status_peak().max_rx_unsent,
                 delta_rx_drop, delta_blk_fail, static_cast<unsigned long long>(dn.blk_dn_crc), rs.miso_magic,
                 rs.retries, g_combo_abort ? 1 : 0, g_combo_abort_reason ? g_combo_abort_reason : "none");
    MqttBenchCleanup(at, cfg.connect_id);
    g_down = nullptr;
    usleep(500000);
    sleep(2);
    if (up_fail > 0 || g_combo_abort || dn.blk_dn_crc > 0)
        return 3;
    return up_ok > 0 && stats.received > 0 ? 0 : 3;
}

int RunMqttTcpStress(Rv1106::Ac658::V2::Driver& link, const std::string& mqtt_env, const std::string& img_file,
                     int cached_mode, int pre_sec, int post_sec, int up_payload, int down_payload, std::string* err)
{
    using namespace Rv1106::Ac658::V2;
    if (pre_sec < 1)
        pre_sec = 12;
    if (post_sec < 1)
        post_sec = 45;
    if (up_payload < 64)
        up_payload = 1024;
    if (down_payload < 64)
        down_payload = 256;
    g_combo_abort           = false;
    g_combo_abort_reason    = nullptr;
    g_combo_rx_drop_base    = -1;
    DownBenchStats stats;
    g_down = &stats;
    link.ResetDownPathStats();
    link.ResetStatusPeak();
    if (!link.Start(err))
        return 2;
    DriverPort port(link);
    AtClient   at(port, NowMs);
    if (!PrepModemLink(link, at, err))
        return 2;
    at.OnPublish(OnDownBenchPub);
    MqttBringUp cfg;
    if (!LoadMqttEnv(mqtt_env, &cfg, err))
        return 2;
    cfg.fresh = true;
    MqttSession mq(at);
    MqttTransport tr;
    tr.link          = &link;
    tr.blk_down      = true;
    tr.piece_gap_ms  = 1;
    mq.SetTransport(tr);
    if (!mq.BringUp(cfg).ok) {
        g_down = nullptr;
        if (err)
            *err = "mqtt bringup";
        return 2;
    }
    // 传图前用 live URC 量下行；进透传前再切 cached（手册：透传期不能解析 +MQTTURC）。
    (void)SetMqttCachedMode(at, cfg.connect_id, 0);
    const uint16_t dn_thr = BlkDnThreshold(down_payload);
    g_combo_dn_thr        = dn_thr;
    g_combo_drain_poll    = true;
    std::fprintf(stderr,
                 "mqtt_tcp_stress: ready cached=%d pre_sec=%d post_sec=%d up=%d down=%d img=%s dn_thr=%u\n",
                 cached_mode, pre_sec, post_sec, up_payload, down_payload, img_file.c_str(),
                 static_cast<unsigned>(dn_thr));
    PrintLossLocStatus("begin", link);
    {
        Rv1106::Ac658::V2::Status st{};
        std::string               e;
        if (link.SnapshotStatus(&st, &e))
            g_combo_rx_drop_base = static_cast<int>(st.rx_drop);
    }
    const int t_pre0 = NowMs();
    while (NowMs() - t_pre0 < pre_sec * 1000) {
        if (g_combo_abort)
            break;
        ComboPumpDown(link, at, dn_thr, 2);
        ComboWaitRxHeadroom(link, at, dn_thr, 64);
    }
    const int pre_elapsed = NowMs() - t_pre0;
    const int pre_rx      = stats.received;
    const int pre_gaps    = stats.loss_gaps;
    const double pre_pps =
        pre_elapsed > 0 ? static_cast<double>(pre_rx) * 1000.0 / static_cast<double>(pre_elapsed) : 0.0;
    std::fprintf(stderr, "mqtt_tcp_stress: pre_rx=%d pre_loss_gaps=%d pre_pps=%.2f peak_rx_unsent=%u\n", pre_rx,
                 pre_gaps, pre_pps, link.status_peak().max_rx_unsent);
    if (g_combo_abort) {
        std::fprintf(stderr, "mqtt_tcp_stress: abort before tcp reason=%s pre_rx=%d pre_loss_gaps=%d\n",
                     g_combo_abort_reason ? g_combo_abort_reason : "abort", pre_rx, pre_gaps);
        MqttBenchCleanup(at, cfg.connect_id);
        g_down = nullptr;
        return 3;
    }
    g_combo_drain_poll = true;
    std::string prep_err;
    const int t_flush0 = NowMs();
    while (NowMs() - t_flush0 < 2500) {
        ComboPumpDown(link, at, dn_thr, 2);
        ComboWaitRxHeadroom(link, at, dn_thr, 96);
    }
    g_combo_drain_poll = false;
    for (int i = 0; i < 12; ++i)
        at.PumpWait(0);
    for (int fin = 0; fin < 3; ++fin) {
        (void)link.BlkUpFinishOutstanding(&prep_err);
        link.YieldSpi(60);
    }
    if (cached_mode != 0) {
        if (!SetMqttCachedMode(at, cfg.connect_id, cached_mode)) {
            std::fprintf(stderr, "mqtt_tcp_stress: abort before tcp reason=cached_cfg\n");
            MqttBenchCleanup(at, cfg.connect_id);
            g_down = nullptr;
            return 3;
        }
        const int t_quiet = NowMs();
        while (NowMs() - t_quiet < 400) {
            for (int i = 0; i < 4; ++i)
                at.PumpWait(0);
            usleep(20000);
        }
    }
    for (int i = 0; i < 8; ++i)
        at.PumpWait(0);
    link.YieldSpi(200);
    const int rx_before_tcp = stats.received;
    std::fprintf(stderr, "mqtt_tcp_stress: TCP_WINDOW_BEGIN\n");
    const char* prev_post_mqtt = std::getenv("AC658_TCP_POST_MQTT");
    if (setenv("AC658_TCP_POST_MQTT", "1", 1) != 0)
        std::fprintf(stderr, "mqtt_tcp_stress: warn setenv AC658_TCP_POST_MQTT\n");
    int tcp_code = RunTcpHttpUploadOnClient(link, at, img_file, false, err);
    if (tcp_code == 2) {
        std::fprintf(stderr, "mqtt_tcp_stress: tcp_retry after blk/dma glitch\n");
        link.DropReceived(link.Received().size());
        at.DiscardPendingLines();
        (void)at.Command("AT+MIPCLOSE=1", 10000, [](const std::string& line) {
            return Rv1106::Ac658::V2::LineIsOk(line) || line.find("ERROR") != std::string::npos;
        });
        for (int fin = 0; fin < 10; ++fin) {
            (void)link.BlkUpFinishOutstanding(&prep_err);
            link.YieldSpi(120);
        }
        (void)link.WaitTxUsedZeroFast(10000, &prep_err);
        link.YieldSpi(500);
        for (int i = 0; i < 12; ++i)
            at.PumpWait(0);
        tcp_code = RunTcpHttpUploadOnClient(link, at, img_file, false, err);
    }
    if (prev_post_mqtt)
        (void)setenv("AC658_TCP_POST_MQTT", prev_post_mqtt, 1);
    else
        (void)unsetenv("AC658_TCP_POST_MQTT");
    std::fprintf(stderr, "mqtt_tcp_stress: TCP_WINDOW_END\n");
    std::fprintf(stderr, "mqtt_tcp_stress: tcp_http_exit_code=%d\n", tcp_code);
    link.DropReceived(link.Received().size());
    at.DiscardPendingLines();
    for (int i = 0; i < 16; ++i)
        at.PumpWait(0);
    int mqttread_drained = 0;
    if (cached_mode != 0)
        mqttread_drained = DrainMqttCached(at, cfg.connect_id, 1200, nullptr);
    std::fprintf(stderr, "mqtt_tcp_stress: mqttread_drained=%d\n", mqttread_drained);
    (void)SetMqttCachedMode(at, cfg.connect_id, 0);
    g_combo_drain_poll = true;
    const int t_drain0 = NowMs();
    while (NowMs() - t_drain0 < 6000) {
        ComboPumpDown(link, at, dn_thr, 2);
        if (g_combo_abort)
            break;
    }
    const int rx_after_tcp = stats.received;
    const int mqtt_during_tcp_burst = rx_after_tcp - rx_before_tcp;
    if (tcp_code != 0) {
        MqttBenchCleanup(at, cfg.connect_id);
        g_down = nullptr;
        return tcp_code;
    }
    int up_ok = 0;
    int up_fail = 0;
    std::vector<int> up_lat;
    const int t_post0 = NowMs();
    while (NowMs() - t_post0 < post_sec * 1000) {
        if (g_combo_abort)
            break;
        ComboPumpDown(link, at, dn_thr, 1);
        ComboWaitRxHeadroom(link, at, dn_thr, 64);
        const int t_pub = NowMs();
        std::string body(static_cast<std::size_t>(up_payload), 'U');
        body.replace(0, 16, "U," + std::to_string(up_ok + up_fail + 1) + "," + std::to_string(RealtimeMs()) + ",");
        g_combo_drain_poll = false;
        AtStatus  ps        = mq.Publish(cfg.up_topic, body, cfg.qos);
        const int lat       = NowMs() - t_pub;
        if (ps.ok) {
            ++up_ok;
            up_lat.push_back(lat);
        } else {
            ++up_fail;
            std::fprintf(stderr, "mqtt_tcp_stress: up_fail detail=%s\n", ps.detail.c_str());
            g_combo_abort        = true;
            g_combo_abort_reason = "up_fail";
            break;
        }
        const auto& dn = link.down_path_stats();
        if (dn.blk_dn_crc > 0) {
            g_combo_abort        = true;
            g_combo_abort_reason = "blk_dn_crc";
            break;
        }
        usleep(3000);
    }
    const int post_elapsed = NowMs() - t_post0;
    PrintLossLocStatus("end", link);
    const Driver::DownPathStats& dn = link.down_path_stats();
    const auto&                  rs = link.retry_stats();
    const double post_pps =
        post_elapsed > 0 ? static_cast<double>(stats.received - rx_after_tcp) * 1000.0 / static_cast<double>(post_elapsed)
                         : 0.0;
    int lat_p50 = -1;
    int lat_p95 = -1;
    Percentiles(up_lat, &lat_p50, &lat_p95);
    std::fprintf(stderr,
                 "mqtt_tcp_stress_summary cached=%d pre_sec=%d post_sec=%d pre_rx=%d pre_pps=%.2f pre_loss_gaps=%d "
                 "tcp_code=%d mqttread_drained=%d mqtt_rx_during_tcp_window=%d post_rx_total=%d post_loss_gaps=%d "
                 "post_pps=%.2f "
                 "up_ok=%d up_fail=%d up_lat_p50=%d up_lat_p95=%d peak_rx_unsent=%u blk_dn_crc=%llu retries=%d "
                 "miso_magic=%d abort=%d abort_reason=%s\n",
                 cached_mode, pre_sec, post_sec, pre_rx, pre_pps, pre_gaps, tcp_code, mqttread_drained,
                 mqtt_during_tcp_burst,
                 stats.received - rx_after_tcp, stats.loss_gaps - pre_gaps, post_pps, up_ok, up_fail, lat_p50, lat_p95,
                 link.status_peak().max_rx_unsent, static_cast<unsigned long long>(dn.blk_dn_crc), rs.retries,
                 rs.miso_magic, g_combo_abort ? 1 : 0, g_combo_abort_reason ? g_combo_abort_reason : "none");
    MqttBenchCleanup(at, cfg.connect_id);
    g_down = nullptr;
    if (tcp_code != 0 || up_fail > 0 || g_combo_abort || dn.blk_dn_crc > 0)
        return 3;
    return up_ok > 0 ? 0 : 3;
}

// 透传窗口：停 MQTT AT，cached=1，+++ 后 MQTTREAD，再恢复 live URC。
static int DoMqttTcpPassthroughWindow(Rv1106::Ac658::V2::Driver& link, Rv1106::Ac658::V2::AtClient& at, int connect_id,
                                      const std::string& img_file, uint16_t dn_thr, int* mqttread_drained,
                                      std::string* err)
{
    link.set_blk_pipe(false);
    link.set_blk_timeline(false);
    g_combo_drain_poll = true;
    const int t_flush0 = NowMs();
    while (NowMs() - t_flush0 < 12000) {
        ComboPumpDown(link, at, dn_thr, 3);
        ComboWaitRxHeadroom(link, at, dn_thr, 48);
        Rv1106::Ac658::V2::Status st{};
        if (link.SnapshotStatus(&st, nullptr) && st.rx_unsent <= 96)
            break;
    }
    {
        std::string ferr;
        (void)link.FlushStream(&ferr);
    }
    TcpWindowDmaSanitize(link, at, "pre_tcp_enter");
    TcpWindowBlkFinish(link);
    {
        Rv1106::Ac658::V2::Status st{};
        if (link.SnapshotStatus(&st, nullptr))
            std::fprintf(stderr, "mqtt_http_mix: pre_tcp_rx_unsent=%u peak=%u\n", st.rx_unsent,
                         link.status_peak().max_rx_unsent);
    }
    g_combo_drain_poll = false;
    for (int i = 0; i < 16; ++i)
        at.PumpWait(0);
    if (!SetMqttCachedModeRetry(link, at, connect_id, 1, 5)) {
        std::fprintf(stderr, "mqtt_http_mix: cached_cfg fail enter\n");
        return 3;
    }
    std::fprintf(stderr, "mqtt_tcp_stress: TCP_WINDOW_BEGIN\n");
    const int t_pub_pause = NowMs();
    while (NowMs() - t_pub_pause < 2000) {
        for (int i = 0; i < 4; ++i)
            at.PumpWait(0);
        usleep(25000);
    }
    TcpWindowDmaSanitize(link, at, "pre_tcp");
    const char* prev_post_mqtt = std::getenv("AC658_TCP_POST_MQTT");
    if (setenv("AC658_TCP_POST_MQTT", "1", 1) != 0)
        std::fprintf(stderr, "mqtt_http_mix: warn setenv AC658_TCP_POST_MQTT\n");
    (void)TcpWindowRecoverModem(link, at, false, err);
    link.set_blk_pipe(true);
    TcpWindowBlkFinish(link);
    int tcp_code = RunTcpHttpUploadOnClient(link, at, img_file, false, err);
    if (tcp_code == 2) {
        std::fprintf(stderr, "mqtt_http_mix: tcp_retry after dma_sanitize\n");
        TcpWindowDmaSanitize(link, at, "tcp_retry1");
        if (TcpWindowRecoverModem(link, at, false, err)) {
            link.set_blk_pipe(true);
            TcpWindowBlkFinish(link);
            tcp_code = RunTcpHttpUploadOnClient(link, at, img_file, false, err);
        }
    }
    if (tcp_code == 2) {
        std::fprintf(stderr, "mqtt_http_mix: tcp_retry after dma_sanitize2\n");
        TcpWindowDmaSanitize(link, at, "tcp_retry2");
        link.set_blk_pipe(true);
        TcpWindowBlkFinish(link);
        tcp_code = RunTcpHttpUploadOnClient(link, at, img_file, false, err);
    }
    if (tcp_code == 2) {
        std::fprintf(stderr, "mqtt_http_mix: tcp_retry last_resort phy_rst (dma stuck)\n");
        if (TcpWindowRecoverModem(link, at, true, err)) {
            link.set_blk_pipe(true);
            TcpWindowBlkFinish(link);
            tcp_code = RunTcpHttpUploadOnClient(link, at, img_file, false, err);
        }
    }
    if (prev_post_mqtt)
        (void)setenv("AC658_TCP_POST_MQTT", prev_post_mqtt, 1);
    else
        (void)unsetenv("AC658_TCP_POST_MQTT");
    std::fprintf(stderr, "mqtt_tcp_stress: TCP_WINDOW_END\n");
    std::fprintf(stderr, "mqtt_tcp_stress: tcp_http_exit_code=%d\n", tcp_code);
    link.DropReceived(link.Received().size());
    at.DiscardPendingLines();
    for (int i = 0; i < 16; ++i)
        at.PumpWait(0);
    int drained = 0;
    drained     = DrainMqttCached(at, connect_id, 256, nullptr);
    if (mqttread_drained)
        *mqttread_drained = drained;
    std::fprintf(stderr, "mqtt_tcp_stress: mqttread_drained=%d\n", drained);
    if (!SetMqttCachedModeRetry(link, at, connect_id, 0, 5)) {
        std::fprintf(stderr, "mqtt_http_mix: cached_cfg fail exit tcp_code=%d\n", tcp_code);
        if (tcp_code == 0)
            tcp_code = 3;
    }
    g_combo_drain_poll = true;
    const int t_drain0 = NowMs();
    while (NowMs() - t_drain0 < 25000) {
        ComboPumpDown(link, at, dn_thr, 4);
        ComboWaitRxHeadroom(link, at, dn_thr, 64);
        Rv1106::Ac658::V2::Status st{};
        if (link.SnapshotStatus(&st, nullptr) && st.rx_unsent <= 128)
            break;
    }
    TcpWindowDmaSanitize(link, at, "post_tcp");
    (void)PrepModemLink(link, at, nullptr);
    ComboRebaselineRxDrop(link);
    return tcp_code;
}

int RunMqttHttpMixHour(Rv1106::Ac658::V2::Driver& link, const std::string& mqtt_env, const std::string& img_file,
                       int run_sec, int http_interval_sec, int up_payload, int down_payload, std::string* err)
{
    using namespace Rv1106::Ac658::V2;
    if (run_sec < 60)
        run_sec = 3600;
    if (http_interval_sec < 30)
        http_interval_sec = 180;
    if (up_payload < 64)
        up_payload = 1024;
    if (down_payload < 64)
        down_payload = 256;
    g_combo_abort           = false;
    g_combo_abort_reason    = nullptr;
    g_combo_rx_drop_base    = -1;
    link.ResetDownPathStats();
    link.ResetStatusPeak();
    DownBenchStats stats;
    g_down = &stats;
    if (!link.Start(err))
        return 2;
    DriverPort port(link);
    AtClient   at(port, NowMs);
    if (!PrepModemLink(link, at, err))
        return 2;
    at.OnPublish(OnDownBenchPub);
    MqttBringUp cfg;
    if (!LoadMqttEnv(mqtt_env, &cfg, err))
        return 2;
    cfg.fresh              = true;
    cfg.connect_timeout_ms = 90000;
    MqttSession mq(at);
    MqttTransport tr;
    tr.link         = &link;
    tr.blk_down     = true;
    tr.piece_gap_ms = 1;
    mq.SetTransport(tr);
    AtStatus boot = mq.BringUp(cfg);
    if (!boot.ok) {
        std::fprintf(stderr, "mqtt_http_mix: boot_fail detail=%s\n", boot.detail.empty() ? "unknown" : boot.detail.c_str());
        g_down = nullptr;
        if (err)
            *err = boot.detail;
        return 2;
    }
    for (int i = 0; i < 32; ++i)
        at.PumpWait(0);
    link.YieldSpi(400);
    (void)at.Command("AT", 5000, Rv1106::Ac658::V2::LineIsOk);
    (void)SetMqttCachedMode(at, cfg.connect_id, 0);
    link.set_blk_pipe(false);
    link.set_blk_timeline(false);
    const uint16_t dn_thr = BlkDnThreshold(down_payload);
    g_combo_dn_thr        = dn_thr;
    g_combo_drain_poll    = true;
    PrintLossLocStatus("begin", link);
    {
        Status    st{};
        std::string e;
        if (link.SnapshotStatus(&st, &e))
            g_combo_rx_drop_base = static_cast<int>(st.rx_drop);
    }
    {
        const int warm_ms = EnvMs("AC658_MIX_WARMUP_MS", 12000);
        std::fprintf(stderr, "mqtt_http_mix: warmup_drain_ms=%d\n", warm_ms);
        const int tw = NowMs();
        while (NowMs() - tw < warm_ms) {
            ComboPumpDown(link, at, dn_thr, 4);
            ComboWaitRxHeadroom(link, at, dn_thr, 48);
            for (int i = 0; i < 4; ++i)
                at.PumpWait(0);
            usleep(20000);
        }
        std::fprintf(stderr, "mqtt_http_mix: warmup_done\n");
    }
    std::fprintf(stderr,
                 "mqtt_http_mix: ready sec=%d http_interval_sec=%d up=%d down=%d img=%s dn_thr=%u\n", run_sec,
                 http_interval_sec, up_payload, down_payload, img_file.c_str(), static_cast<unsigned>(dn_thr));
    if (std::getenv("AC658_DOWN_RAW_LOG"))
        std::fprintf(stderr, "loss_loc raw_log=%s\n", std::getenv("AC658_DOWN_RAW_LOG"));
    const int t0       = NowMs();
    const int deadline = t0 + run_sec * 1000;
    int       up_ok = 0, up_fail = 0, recoveries = 0, recover_gaps = 0, rx_pause = 0;
    int       http_ok = 0, http_fail = 0, plus_exit_fail = 0;
    int       http_get_ok = 0, http_get_fail = 0;
    int       http_get_deferred = 0;
    int       last_http_ms = t0;
    std::vector<int> up_lat_ms;
    std::vector<int> http_wall_ms;
    std::vector<double> http_kbps;
    int up_seq = 0;
    while (NowMs() < deadline) {
        if (g_combo_abort)
            break;
        const int now = NowMs();
        if (now - last_http_ms >= http_interval_sec * 1000 && deadline - now > 25000) {
            if (!MixBlockUntilMqttUplink(link, at, dn_thr, mq, cfg, deadline, "pre_http")) {
                g_combo_abort        = true;
                g_combo_abort_reason = "up_fail";
                std::fprintf(stderr, "mqtt_http_mix: http_gate fail no mqtt uplink\n");
                break;
            }
            last_http_ms = now;
            const int tw0     = now;
            int       drained = 0;
            const int code    = DoMqttTcpPassthroughWindow(link, at, cfg.connect_id, img_file, dn_thr, &drained, err);
            const int wall    = NowMs() - tw0;
            http_wall_ms.push_back(wall);
            http_kbps.push_back(wall > 0 ? 50.0 * 1000.0 / static_cast<double>(wall) : 0.0);
            if (code != 0) {
                ++http_fail;
                g_combo_abort        = true;
                g_combo_abort_reason = "tcp_http_fail";
                std::fprintf(stderr, "mqtt_http_mix: http_fail wall_ms=%d code=%d\n", wall, code);
            } else {
                ++http_ok;
                std::fprintf(stderr, "mqtt_http_mix: http_ok n=%d wall_ms=%d mqttread=%d\n", http_ok, wall, drained);
                if (!MixInterWindowCooldown(link, at, dn_thr, mq, cfg, deadline)) {
                    if (!g_combo_abort) {
                        g_combo_abort        = true;
                        g_combo_abort_reason = "up_fail";
                    }
                    break;
                }
                if (MixHttpGetWanted()) {
                    if (MixHttpGetInline()) {
                        MixApplyHttpGetEnvDefaults();
                        MixPrepBeforeCacheGet(link, at, dn_thr);
                        std::string gerr;
                        const int   tg0 = NowMs();
                        const int   grc = RunTcpHttpGet(link, &gerr);
                        const int   gms = NowMs() - tg0;
                        if (grc == 0) {
                            ++http_get_ok;
                            std::fprintf(stderr, "mqtt_http_mix: http_get_ok n=%d get_ms=%d\n", http_get_ok, gms);
                        } else {
                            ++http_get_fail;
                            std::fprintf(stderr, "mqtt_http_mix: http_get_fail n=%d get_ms=%d rc=%d %s\n",
                                         http_get_fail, gms, grc, gerr.c_str());
                            g_combo_abort        = true;
                            g_combo_abort_reason = "http_get_fail";
                        }
                    } else {
                        http_get_deferred = 1;
                        std::fprintf(stderr,
                                     "mqtt_http_mix: http_get_deferred=1 (run separate probe --tcp-http-get)\n");
                    }
                }
            }
            if (link.down_path_stats().blk_dn_crc > 0) {
                g_combo_abort        = true;
                g_combo_abort_reason = "blk_dn_crc";
                break;
            }
            continue;
        }
        if (!ComboPrepUplink(link, at, deadline, &rx_pause)) {
            if (g_combo_abort)
                break;
            continue;
        }
        const int   seq = ++up_seq;
        std::string body(static_cast<std::size_t>(up_payload), 'U');
        body.replace(0, 16, "U," + std::to_string(seq) + "," + std::to_string(RealtimeMs()) + ",");
        const int t_pub = NowMs();
        g_combo_drain_poll = false;
        AtStatus  ps       = mq.Publish(cfg.up_topic, body, cfg.qos);
        const int lat      = NowMs() - t_pub;
        if (ps.ok) {
            ++up_ok;
            up_lat_ms.push_back(lat);
        } else if (MixMqttPublishRecoverable(ps.detail, mq.LastError())) {
            std::fprintf(stderr, "mqtt_http_mix: recover seq=%d detail=%s\n", seq, ps.detail.c_str());
            (void)ComboDrainRx(link, at, kComboRxTarget, 40);
            const int gaps_before = stats.loss_gaps;
            g_combo_dn_thr        = static_cast<uint16_t>(kComboRxTarget + 1);
            auto forgive = [&](int gap_during) {
                if (gap_during <= 0)
                    return;
                recover_gaps += gap_during;
                stats.loss_gaps -= gap_during;
                if (g_combo_abort_reason && std::strcmp(g_combo_abort_reason, "parse_gap") == 0) {
                    g_combo_abort        = false;
                    g_combo_abort_reason = nullptr;
                }
            };
            if (link.down_path_stats().blk_dn_crc > 0) {
                g_combo_abort        = true;
                g_combo_abort_reason = "blk_dn_crc";
                break;
            }
            if (MixPublishRecover(link, at, dn_thr, mq, cfg)) {
                g_combo_dn_thr = dn_thr;
                forgive(stats.loss_gaps - gaps_before);
                ++recoveries;
                continue;
            }
            g_combo_dn_thr = dn_thr;
            ++up_fail;
            g_combo_abort        = true;
            g_combo_abort_reason = "up_fail";
            break;
        } else {
            ++up_fail;
            std::fprintf(stderr, "mqtt_http_mix: up_fail seq=%d detail=%s\n", seq, ps.detail.c_str());
            g_combo_abort        = true;
            g_combo_abort_reason = "up_fail";
            break;
        }
        if (link.down_path_stats().blk_dn_crc > 0) {
            g_combo_abort        = true;
            g_combo_abort_reason = "blk_dn_crc";
            break;
        }
    }
    if (up_ok <= 0 && !g_combo_abort) {
        g_combo_abort        = true;
        g_combo_abort_reason = "up_fail";
        std::fprintf(stderr, "mqtt_http_mix: fatal no uplink up_ok=0\n");
    }
    const int elapsed_ms = NowMs() - t0;
    PrintLossLocStatus("end", link);
    const Driver::DownPathStats& dn = link.down_path_stats();
    const auto&                  rs = link.retry_stats();
    int                          lat_p50 = -1, lat_p95 = -1;
    Percentiles(up_lat_ms, &lat_p50, &lat_p95);
    int http_wall_p50 = -1, http_wall_p95 = -1;
    Percentiles(http_wall_ms, &http_wall_p50, &http_wall_p95);
    double kbps_p50 = -1, kbps_p95 = -1;
    if (!http_kbps.empty()) {
        std::vector<int> kb_i;
        for (double k : http_kbps)
            kb_i.push_back(static_cast<int>(k * 10.0));
        int p50 = -1, p95 = -1;
        Percentiles(kb_i, &p50, &p95);
        if (p50 >= 0)
            kbps_p50 = p50 / 10.0;
        if (p95 >= 0)
            kbps_p95 = p95 / 10.0;
    }
    int delta_rx_drop = -1;
    {
        Status    st{};
        std::string e;
        if (link.SnapshotStatus(&st, &e) && g_combo_rx_drop_base >= 0)
            delta_rx_drop = static_cast<int>(st.rx_drop) - g_combo_rx_drop_base;
    }
    const double up_pps =
        elapsed_ms > 0 ? static_cast<double>(up_ok) * 1000.0 / static_cast<double>(elapsed_ms) : 0.0;
    const double down_pps =
        elapsed_ms > 0 ? static_cast<double>(stats.received) * 1000.0 / static_cast<double>(elapsed_ms) : 0.0;
    std::fprintf(stderr,
                 "loss_loc host_raw_bytes=%llu urc_publish_grep=%d\n", static_cast<unsigned long long>(port.raw_bytes()),
                 stats.received);
    std::fprintf(stderr,
                 "mqtt_http_mix_summary sec=%d http_interval_sec=%d http_ok=%d http_fail=%d http_get_ok=%d "
                 "http_get_fail=%d http_get_deferred=%d plus_exit_fail=%d "
                 "http_wall_ms_p50=%d http_wall_ms_p95=%d http_kbps_p50=%.1f http_kbps_p95=%.1f "
                 "up_ok=%d up_fail=%d recoveries=%d recover_gaps=%d rx_pause=%d "
                 "up_msgs_per_s=%.2f up_lat_ms_p50=%d up_lat_ms_p95=%d down_rx=%d down_loss_gaps=%d ts_bad=%d "
                 "seq_bad=%d reorder=%d down_pps=%.2f peak_rx_unsent=%u delta_rx_drop=%d blk_dn_crc=%llu "
                 "miso_magic=%d retries=%d abort=%d abort_reason=%s\n",
                 run_sec, http_interval_sec, http_ok, http_fail, http_get_ok, http_get_fail, http_get_deferred,
                 plus_exit_fail,
                 http_wall_p50, http_wall_p95, kbps_p50,
                 kbps_p95, up_ok, up_fail, recoveries, recover_gaps, rx_pause, up_pps, lat_p50, lat_p95,
                 stats.received, stats.loss_gaps, stats.ts_bad, stats.seq_bad, stats.reorder, down_pps,
                 link.status_peak().max_rx_unsent, delta_rx_drop, static_cast<unsigned long long>(dn.blk_dn_crc),
                 rs.miso_magic, rs.retries, g_combo_abort ? 1 : 0, g_combo_abort_reason ? g_combo_abort_reason : "none");
    MqttBenchCleanup(at, cfg.connect_id);
    g_down = nullptr;
    usleep(500000);
    sleep(2);
    if (up_fail > 0 || g_combo_abort || dn.blk_dn_crc > 0 || http_fail > 0 || http_get_fail > 0)
        return 3;
    if (MixHttpGetWanted()) {
        if (MixHttpGetInline())
            return up_ok > 0 && http_ok > 0 && http_get_ok > 0 ? 0 : 3;
        return up_ok > 0 && http_ok > 0 && http_get_deferred > 0 ? 0 : 3;
    }
    return up_ok > 0 && http_ok > 0 ? 0 : 3;
}

int RunMqttTcpMix(Rv1106::Ac658::V2::Driver& link, const std::string& mqtt_env, const std::string& img_file,
                  int cached_mode, std::string* err)
{
    using namespace Rv1106::Ac658::V2;
    DownBenchStats stats;
    g_down         = &stats;
    if (!link.Start(err))
        return 2;
    DriverPort port(link);
    AtClient   at(port, NowMs);
    if (!PrepModemLink(link, at, err))
        return 2;
    at.OnPublish(OnDownBenchPub);
    MqttBringUp cfg;
    if (!LoadMqttEnv(mqtt_env, &cfg, err))
        return 2;
    cfg.fresh = true;
    MqttSession mq(at);
    MqttTransport tr;
    tr.link = &link;
    mq.SetTransport(tr);
    if (!mq.BringUp(cfg).ok) {
        g_down = nullptr;
        if (err)
            *err = "mqtt bringup";
        return 2;
    }
    if (!SetMqttCachedMode(at, cfg.connect_id, cached_mode))
        std::fprintf(stderr, "mqtt_tcp_mix: warn set cached=%d failed\n", cached_mode);
    const int mqtt_rx_before = stats.received;
    std::fprintf(stderr, "mqtt_tcp_mix: cached=%d mqtt_before=%d\n", cached_mode, mqtt_rx_before);
    usleep(300000);
    const int code = RunTcpHttpUpload(link, img_file, false, err);
    std::fprintf(stderr, "mqtt_tcp_mix: tcp_http_exit_code=%d\n", code);
    const int mqtt_rx_after = stats.received;
    std::fprintf(stderr,
                 "mqtt_tcp_mix_summary cached=%d mqtt_rx=%d loss_gaps=%d reorder=%d tcp_http_code=%d\n", cached_mode,
                 mqtt_rx_after - mqtt_rx_before, stats.loss_gaps, stats.reorder, code);
    MqttBenchCleanup(at, cfg.connect_id);
    g_down = nullptr;
    return code == 0 ? 0 : code;
}
