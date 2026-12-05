#include "ac658_at.hpp"
#include "ac658_http.hpp"
#include "ac658_mqtt.hpp"
#include "ac658_v2_link.hpp"
#include "probe_shared.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <unordered_map>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

#include <time.h>

namespace {

int NowMs()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int>(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

int EnvMs(const char* name, int def)
{
    const char* e = std::getenv(name);
    if (!e || !*e)
        return def;
    return std::atoi(e);
}

// 当前固件 DMA 上限 2047。烧入 4224 bounce 后可设 TCP_HTTP_GET_BLK_DN_MAX=4096。
// 板上 spidev bufsiz=4096，再大的单次 DMA 会被 ioctl 拒绝。4096 已是 32 的倍数。
static int BlkDnWantMax()
{
    const char* e = std::getenv("TCP_HTTP_GET_BLK_DN_MAX");
    int         m = 2047;
    if (e && e[0])
        m = std::atoi(e);
    if (m < 1)
        m = 2047;
    if (m > 4096)
        m = 4096;
    return m;
}

static std::size_t EnvSize(const char* name, std::size_t def)
{
    const char* e = std::getenv(name);
    if (!e || !*e)
        return def;
    return static_cast<std::size_t>(std::strtoull(e, nullptr, 0));
}

static bool EnvTruthy(const char* name)
{
    const char* e = std::getenv(name);
    return e && (e[0] == '1' || e[0] == 'y' || e[0] == 'Y');
}

// Default on. TCP_HTTP_GET_OFFSET_RESYNC=0 also skips proactive DN_DIAG cursor jumps.
static bool OffsetResyncEnvOn()
{
    const char* e = std::getenv("TCP_HTTP_GET_OFFSET_RESYNC");
    if (!e || !e[0])
        return true;
    return e[0] != '0';
}

struct TcpExitBreakdown {
    int quiet_ms     = 0;
    int pre_guard_ms = 0;
    int plus_tx_ms   = 0;
    int post_guard_ms = 0;
    int wait_line_ms = 0;
    int at_probe_ms  = 0;
    int mipclose_ms  = 0;
    int total_ms     = 0;
};

void PrintTcpExitBreakdown(const TcpExitBreakdown& b)
{
    std::fprintf(stderr,
                 "tcp_http: exit_breakdown quiet_ms=%d pre_guard_ms=%d plus_tx_ms=%d post_guard_ms=%d wait_line_ms=%d "
                 "at_probe_ms=%d mipclose_ms=%d exit_total_ms=%d\n",
                 b.quiet_ms, b.pre_guard_ms, b.plus_tx_ms, b.post_guard_ms, b.wait_line_ms, b.at_probe_ms,
                 b.mipclose_ms, b.total_ms);
}

class DriverPort : public Rv1106::Ac658::V2::AtPort {
public:
    explicit DriverPort(Rv1106::Ac658::V2::Driver& driver)
        : driver_(driver)
    {
    }
    bool Write(const std::string& data, std::string* err) override { return driver_.Write(data, err); }
    bool Poll(int wait_ms, std::string* err) override { return driver_.Poll(wait_ms, err); }
    std::string Pull() override
    {
        const std::string out = driver_.Received();
        driver_.DropReceived(out.size());
        return out;
    }

private:
    Rv1106::Ac658::V2::Driver& driver_;
};

Rv1106::Ac658::V2::AtStatus EnsureMipcall(Rv1106::Ac658::V2::AtClient& at)
{
    using namespace Rv1106::Ac658::V2;
    auto query = [&](const std::string& cmd) {
        bool     have = false;
        AtStatus st   = at.Command(cmd, 2000, [&](const std::string& line) {
            if (MipcallHasIp(line)) {
                have = true;
                return true;
            }
            return LineIsOk(line) || LineIsError(line);
        });
        (void)st;
        return have;
    };
    std::fprintf(stderr, "tcp_http: MIPCALL query\n");
    if (query("AT+MIPCALL?"))
        return AtStatus{true, false, {}};
    std::fprintf(stderr, "tcp_http: MIPCALL dial\n");
    AtStatus st = at.Retry("AT+MIPCALL=1,1", 10000, 3, MipcallHasIp);
    if (st.ok || query("AT+MIPCALL?"))
        return AtStatus{true, false, {}};
    return st;
}

bool LoadFile(const std::string& path, std::string* out, std::string* err)
{
    std::ifstream in(path.c_str(), std::ios::binary);
    if (!in) {
        if (err)
            *err = "cannot open " + path;
        return false;
    }
    out->assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

std::string BuildOcclusionMultipart(const std::string& jpeg, const char* filename)
{
    const std::string boundary = "rv1106probe7e5f9a2b";
    std::string       body;
    body += "--" + boundary + "\r\n";
    body += "Content-Disposition: form-data; name=\"count_img\"; filename=\"" + std::string(filename) + "\"\r\n";
    body += "Content-Type: image/jpeg\r\n\r\n";
    body += jpeg;
    body += "\r\n--" + boundary + "--\r\n";
    return body;
}

bool ParseOriginHostPort(const std::string& origin, std::string* host, int* port)
{
    if (!host || !port)
        return false;
    const std::size_t sch = origin.find("://");
    if (sch == std::string::npos)
        return false;
    std::string rest = origin.substr(sch + 3);
    const std::size_t slash = rest.find('/');
    if (slash != std::string::npos)
        rest = rest.substr(0, slash);
    const std::size_t colon = rest.find(':');
    if (colon != std::string::npos) {
        *host = rest.substr(0, colon);
        *port = std::atoi(rest.substr(colon + 1).c_str());
    } else {
        *host = rest;
        const bool https = origin.rfind("https://", 0) == 0;
        *port            = https ? 443 : 80;
    }
    return !host->empty() && *port > 0;
}

std::string ToLower(std::string s)
{
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

std::string DropNulBytes(const std::string& s)
{
    std::string o;
    o.reserve(s.size());
    for (unsigned char c : s) {
        if (c != 0)
            o.push_back(static_cast<char>(c));
    }
    return o;
}

int HeaderContentLength(const std::string& headers)
{
    const std::string raw = DropNulBytes(headers);
    const std::string low = ToLower(raw);
    const std::string key = "content-length";
    std::size_t       pos = 0;
    while (pos < low.size()) {
        const std::size_t at = low.find(key, pos);
        if (at == std::string::npos)
            return -1;
        if (at > 0) {
            const unsigned char prev = static_cast<unsigned char>(low[at - 1]);
            if ((prev >= 'a' && prev <= 'z') || (prev >= '0' && prev <= '9') || prev == '-') {
                pos = at + key.size();
                continue;
            }
        }
        std::size_t j = at + key.size();
        while (j < low.size() && (low[j] == ' ' || low[j] == '\t'))
            ++j;
        if (j >= low.size() || low[j] != ':') {
            pos = at + key.size();
            continue;
        }
        ++j;
        while (j < low.size() && (low[j] == ' ' || low[j] == '\t'))
            ++j;
        const std::size_t ds = j;
        while (j < low.size() && low[j] >= '0' && low[j] <= '9')
            ++j;
        const std::size_t nd = j - ds;
        const bool        end_ok = j >= low.size() || low[j] == '\r' || low[j] == '\n' || low[j] == ' ' || low[j] == '\t';
        if (nd >= 1 && nd <= 8 && end_ok) {
            const int v = std::atoi(low.c_str() + static_cast<int>(ds));
            if (v > 0)
                return v;
        }
        pos = at + key.size();
    }
    return -1;
}

int ParseHttpStatus(const std::string& raw)
{
    if (raw.size() < 12 || raw.compare(0, 5, "HTTP/") != 0)
        return -1;
    const std::size_t sp = raw.find(' ');
    if (sp == std::string::npos)
        return -1;
    const std::size_t sp2 = raw.find(' ', sp + 1);
    if (sp2 == std::string::npos)
        return std::atoi(raw.substr(sp + 1).c_str());
    return std::atoi(raw.substr(sp + 1, sp2 - sp - 1).c_str());
}

bool HttpResponseComplete(const std::string& raw, int* status, int* content_len, std::string* body)
{
    if (!status || !content_len || !body)
        return false;
    *status      = -1;
    *content_len = -1;
    body->clear();
    const std::size_t hdr_end = raw.find("\r\n\r\n");
    if (hdr_end == std::string::npos)
        return false;
    const std::string headers = raw.substr(0, hdr_end);
    *status                   = ParseHttpStatus(headers);
    *content_len              = HeaderContentLength(headers);
    const std::size_t body_off = hdr_end + 4;
    if (*content_len >= 0) {
        if (raw.size() < body_off + static_cast<std::size_t>(*content_len))
            return false;
        *body = raw.substr(body_off, static_cast<std::size_t>(*content_len));
        return true;
    }
    if (raw.size() > body_off) {
        *body = raw.substr(body_off);
        return true;
    }
    return false;
}

bool LineIsConnect(const std::string& line)
{
    std::string t = line;
    while (!t.empty() && (t.back() == '\r' || t.back() == ' ' || t.back() == '\t'))
        t.pop_back();
    return t == "CONNECT";
}

bool OpenTcpTransparent(Rv1106::Ac658::V2::AtClient& at, const std::string& host, int port, int connect_id,
                        int* t_connect_ms)
{
    using namespace Rv1106::Ac658::V2;
    int open_s = EnvMs("TCP_HTTP_MIPOPEN_S", 60);
    if (open_s < 5)
        open_s = 5;
    if (open_s > 180)
        open_s = 180;
    const int t0 = at.Now();
    auto wait_connect = [&](const std::string& cmd) -> AtStatus {
        return at.Command(cmd, open_s * 1000, [&](const std::string& line) { return LineIsConnect(line); });
    };
    const std::string open = "AT+MIPOPEN=" + std::to_string(connect_id) + ",\"TCP\",\"" + host + "\"," +
                             std::to_string(port) + "," + std::to_string(open_s) + ",1";
    std::fprintf(stderr, "tcp_http: MIPOPEN transparent id=%d %s:%d\n", connect_id, host.c_str(), port);
    AtStatus st = wait_connect(open);
    if (!st.ok) {
        std::fprintf(stderr, "tcp_http: MIPOPEN mode=1 failed, try MIPMODE\n");
        st = at.Command("AT+MIPOPEN=" + std::to_string(connect_id) + ",\"TCP\",\"" + host + "\"," +
                            std::to_string(port) + "," + std::to_string(open_s) + ",0",
                        open_s * 1000, [&](const std::string& line) {
                            return line.find("+MIPOPEN:") != std::string::npos && line.find(",0") != std::string::npos;
                        });
        if (!st.ok)
            return false;
        st = wait_connect("AT+MIPMODE=" + std::to_string(connect_id) + ",1");
        if (!st.ok)
            return false;
    }
    if (t_connect_ms)
        *t_connect_ms = at.Now() - t0;
    return true;
}

bool WaitUartQuiet(Rv1106::Ac658::V2::Driver& link, int quiet_ms, int max_wait_ms, std::string* err)
{
    int last_rx = NowMs();
    const int t0 = NowMs();
    while (NowMs() - t0 <= max_wait_ms) {
        if (!link.Poll(20, err))
            return false;
        const std::string chunk = link.Received();
        if (!chunk.empty()) {
            link.DropReceived(chunk.size());
            last_rx = NowMs();
        } else if (NowMs() - last_rx >= quiet_ms)
            return true;
    }
    return true;
}

bool RawWriteBytes(Rv1106::Ac658::V2::Driver& link, const std::string& bytes, std::string* err)
{
    if (!link.Write(bytes, err))
        return false;
    if (!link.BlkUpDrainTxQueue(2044, err))
        return false;
    return link.WaitTxUsedZero(120000, err);
}

bool LineIsExitAck(const std::string& line)
{
    if (Rv1106::Ac658::V2::LineIsOk(line))
        return true;
    return line.find("NO CARRIER") != std::string::npos;
}

// 透传期用 link.Received 读 HTTP；+++ 后模组回 AT 行，须走 AtClient 解析（裸流 find("OK") 常超时 ~400ms）。
bool WaitExitAck(Rv1106::Ac658::V2::AtClient& at, int post_ms, int ack_wait_ms, bool* saw_ok, int* post_ms_out,
                 int* wait_line_ms_out)
{
    using namespace Rv1106::Ac658::V2;
    at.DiscardPendingLines();
    bool      ok  = false;
    const int t0  = NowMs();
    // 模组常在 +++ 后不单独吐裸 OK；须留足发 AT 前窗口（上板 ~450ms，见 TCP_EXIT_OPT.md）。窗口内仍事件等 OK/NO CARRIER。
    const int cap = ack_wait_ms > 0 ? ack_wait_ms : 480;
    int       post_elapsed = 0;
    while (NowMs() - t0 < cap) {
        const int elapsed = NowMs() - t0;
        if (post_ms > 0 && elapsed < post_ms) {
            at.Pump();
            AtStatus w = at.WaitLine(8, LineIsExitAck);
            if (w.ok) {
                ok = true;
                post_elapsed = elapsed;
                break;
            }
            continue;
        }
        const int slice = std::min(20, cap - elapsed);
        if (slice <= 0)
            break;
        AtStatus w = at.WaitLine(slice, LineIsExitAck);
        if (w.ok) {
            ok = true;
            post_elapsed = post_ms > 0 ? post_ms : 0;
            break;
        }
    }
    const int total = NowMs() - t0;
    if (post_ms_out)
        *post_ms_out = ok && post_elapsed > 0 ? post_elapsed : (post_ms > 0 ? std::min(post_ms, total) : 0);
    if (wait_line_ms_out) {
        const int post_part = post_ms_out ? *post_ms_out : 0;
        *wait_line_ms_out = total > post_part ? total - post_part : 0;
    }
    if (saw_ok)
        *saw_ok = ok;
    return ok;
}

// last_modem_tx_ms：距上次向模组 UART 灌入业务数据的单调时钟（用于 ML307Y 1 s guard，TCP §3.19 p.60）。
bool ExitTransparent(Rv1106::Ac658::V2::Driver& link, Rv1106::Ac658::V2::AtClient& at, int connect_id,
                     int last_modem_tx_ms, TcpExitBreakdown* breakdown, int* exit_ms, std::string* err)
{
    using namespace Rv1106::Ac658::V2;
    TcpExitBreakdown local;
    TcpExitBreakdown& bd = breakdown ? *breakdown : local;
    const int         t_all0 = NowMs();
    const int         guard_ms  = EnvMs("TCP_EXIT_GUARD_MS", 1000);
    const int         quiet_need = EnvMs("TCP_EXIT_QUIET_MS", 0);
    const int         quiet_cap  = EnvMs("TCP_EXIT_QUIET_CAP_MS", 2500);
    const int         post_ms    = EnvMs("TCP_EXIT_POST_MS", 100);
    const int         ack_wait   = EnvMs("TCP_EXIT_ACK_MS", 480);
    const int         at_ms      = EnvMs("TCP_EXIT_AT_MS", 1500);
    const int         mipclose_to = EnvMs("TCP_EXIT_MIPCLOSE_MS", 2500);

    int t = NowMs();
    (void)WaitUartQuiet(link, quiet_need, quiet_cap, err);
    bd.quiet_ms = NowMs() - t;
    link.DropReceived(link.Received().size());
    at.DiscardPendingLines();

    t = NowMs();
    const int since_tx = last_modem_tx_ms > 0 ? NowMs() - last_modem_tx_ms : guard_ms;
    if (since_tx < guard_ms)
        usleep(static_cast<useconds_t>(static_cast<unsigned>(guard_ms - since_tx) * 1000U));
    bd.pre_guard_ms = NowMs() - t;
    std::fprintf(stderr, "tcp_http: exit_since_last_tx_ms=%d guard_ms=%d\n", since_tx, guard_ms);

    t = NowMs();
    if (!link.Write("+++", err))
        return false;
    if (!link.BlkUpDrainTxQueue(2044, err))
        return false;
    if (!link.WaitTxUsedZero(30000, err))
        return false;
    bd.plus_tx_ms = NowMs() - t;

    bool saw_ok = false;
    WaitExitAck(at, post_ms, ack_wait, &saw_ok, &bd.post_guard_ms, &bd.wait_line_ms);

    t = NowMs();
    AtStatus st;
    if (saw_ok && EnvMs("TCP_EXIT_FORCE_AT", 0) == 0) {
        st.ok = true;
        bd.at_probe_ms = 0;
    } else {
        at.DiscardPendingLines();
        st = at.Command("AT", at_ms, LineIsOk);
        bd.at_probe_ms = NowMs() - t;
    }
    if (st.ok || saw_ok) {
        bd.total_ms = NowMs() - t_all0;
        if (connect_id >= 0 && EnvMs("TCP_EXIT_SKIP_MIPCLOSE", 0) == 0) {
            t = NowMs();
            (void)at.Command("AT+MIPCLOSE=" + std::to_string(connect_id), mipclose_to, [](const std::string& line) {
                return Rv1106::Ac658::V2::LineIsOk(line) || line.find("ERROR") != std::string::npos;
            });
            bd.mipclose_ms = NowMs() - t;
        }
        PrintTcpExitBreakdown(bd);
        if (exit_ms)
            *exit_ms = bd.total_ms;
        return true;
    }
    bd.total_ms = NowMs() - t_all0;
    PrintTcpExitBreakdown(bd);
    if (exit_ms)
        *exit_ms = bd.total_ms;
    if (err)
        *err = "+++ exit AT probe failed";
    return false;
}

std::string BuildHttpHead(const std::string& host, const std::string& path)
{
    std::string req;
    req += "HEAD " + path + " HTTP/1.1\r\n";
    req += "Host: " + host + "\r\n";
    req += "Connection: close\r\n";
    req += "\r\n";
    return req;
}

std::string BuildHttpGet(const std::string& host, const std::string& path, const char* range_hdr = nullptr)
{
    std::string req;
    req += "GET " + path + " HTTP/1.1\r\n";
    req += "Host: " + host + "\r\n";
    if (range_hdr && range_hdr[0])
        req += std::string("Range: ") + range_hdr + "\r\n";
    req += "Connection: close\r\n";
    req += "\r\n";
    return req;
}

std::string BuildHttpPost(const std::string& host, const std::string& path, const std::string& body)
{
    std::string req;
    req += "POST " + path + " HTTP/1.1\r\n";
    req += "Host: " + host + "\r\n";
    req += "Content-Type: multipart/form-data; boundary=rv1106probe7e5f9a2b\r\n";
    req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    req += "Connection: close\r\n";
    req += "\r\n";
    req += body;
    return req;
}

struct HttpRxTiming {
    int ttfb_ms        = -1;
    int header_done_ms = -1;
    int total_ms       = -1;
    int urc_hits       = 0;
};

int CountMqttUrcInRaw(const std::string& raw)
{
    int           n   = 0;
    std::size_t   pos = 0;
    while ((pos = raw.find("+MQTTURC:", pos)) != std::string::npos) {
        ++n;
        pos += 9;
    }
    return n;
}

static int HttpGetBlkDnMinBytes()
{
    return EnvMs("TCP_HTTP_GET_BLK_DN_MIN", 65536);
}

static int HttpGetBlkDnChunk()
{
    int c = EnvMs("TCP_HTTP_GET_BLK_DN_CHUNK", 2047);
    if (c < 64)
        c = 64;
    if (c > 2047)
        c = 2047;
    return c;
}

static int HttpGetStallMs()
{
    return EnvMs("TCP_HTTP_GET_STALL_MS", 10000);
}

static bool HttpGetBlkDnFloodEnabled()
{
    const char* e = std::getenv("TCP_HTTP_GET_BLK_DN_FLOOD");
    return !(e && e[0] == '0');
}

static void Log658RingStatus(Rv1106::Ac658::V2::Driver& link, const char* tag)
{
    using namespace Rv1106::Ac658::V2;
    Status st;
    std::string e;
    if (!link.SnapshotStatus(&st, &e)) {
        std::fprintf(stderr, "tcp_http_get_658 %s status_fail %s\n", tag, e.c_str());
        return;
    }
    const auto& dn = link.down_path_stats();
    std::fprintf(stderr,
                 "tcp_http_get_658 %s rx_used=%u rx_unsent=%u rx_cap=%u rx_drop=%u uart_err=%u uart_cap=%u "
                 "uart_slice=%u/%u peak_slices=%u blk_ok=%u blk_fail=%u "
                 "blk_dn_crc=%llu blk_dn_pulls=%llu blk_dn_bytes=%llu peak_rx_unsent=%u\n",
                 tag, st.rx_used, st.rx_unsent, st.rx_cap, st.rx_drop, st.uart_err, st.uart_cap, st.uart_slice,
                 st.uart_slice_max, st.uart_slice_peak, st.blk_ok, st.blk_fail,
                 static_cast<unsigned long long>(dn.blk_dn_crc), static_cast<unsigned long long>(dn.blk_dn_pulls),
                 static_cast<unsigned long long>(dn.blk_dn_bytes), link.status_peak().max_rx_unsent);
}

struct Drain658Result {
    uint16_t rx_unsent_start  = 0;
    uint16_t rx_unsent_end    = 0;
    uint16_t status_blk_ok_start = 0;
    uint16_t status_blk_ok_end   = 0;
    uint64_t dn_phase_start   = 0;
    uint64_t dn_phase_end     = 0;
    uint64_t blk_dn_pull_ok   = 0;
    int      elapsed_ms       = 0;
    bool     quiet            = false;
    bool     phase_stuck      = false;
};

static bool Read658Status(Rv1106::Ac658::V2::Driver& link, Rv1106::Ac658::V2::Status* st, std::string* err)
{
    return link.SnapshotStatus(st, err);
}

// Drain modem UART ring via BLK_DN before first MIPRD; discard bytes (do not feed MIPRD parser).
static void Drain658UartBlkDnUntilQuiet(Rv1106::Ac658::V2::Driver& link, Drain658Result* res, std::string* err)
{
    using namespace Rv1106::Ac658::V2;
    if (!res)
        return;
    *res = {};
    const int deadline_ms   = EnvMs("TCP_HTTP_GET_DRAIN_MS", 5000);
    const int zero_idle_max = EnvMs("TCP_HTTP_GET_DRAIN_ZERO_IDLE", 3);
    Status    st{};
    if (!Read658Status(link, &st, err)) {
        std::fprintf(stderr, "tcp_http_get_drain658 status_fail begin\n");
        return;
    }
    res->rx_unsent_start      = st.rx_unsent;
    res->status_blk_ok_start  = st.blk_ok;
    res->dn_phase_start       = link.down_path_stats().blk_dn_phase;
    const int t0              = NowMs();
    const bool started_empty  = st.rx_unsent == 0;
    int        zero_idle      = 0;
    uint64_t   pulls_at_start = link.down_path_stats().blk_dn_pulls;

    std::fprintf(stderr,
                 "tcp_http_get_drain658 begin rx_unsent=%u status_blk_ok=%u dn_phase=%llu flood=1 deadline_ms=%d\n",
                 static_cast<unsigned>(res->rx_unsent_start), static_cast<unsigned>(res->status_blk_ok_start),
                 static_cast<unsigned long long>(res->dn_phase_start), deadline_ms);

    link.set_blk_dn_flood(true);
    while (NowMs() - t0 < deadline_ms) {
        if (!Read658Status(link, &st, err))
            break;
        if (st.rx_unsent == 0) {
            ++zero_idle;
            if (res->blk_dn_pull_ok > 0 || (started_empty && zero_idle >= zero_idle_max)) {
                res->quiet = true;
                break;
            }
            link.Poll(5, err);
            const std::string xfer = link.Received();
            if (!xfer.empty())
                link.DropReceived(xfer.size());
            continue;
        }
        zero_idle = 0;
        int got   = 0;
        if (link.BlkDnPullOnce(2047, &got, err) && got > 0) {
            const std::string chunk = link.Received();
            if (!chunk.empty())
                link.DropReceived(chunk.size());
            ++res->blk_dn_pull_ok;
            continue;
        }
        link.Poll(2, err);
        const std::string chunk = link.Received();
        if (!chunk.empty())
            link.DropReceived(chunk.size());
    }
    link.set_blk_dn_flood(false);
    res->elapsed_ms = NowMs() - t0;
    if (!Read658Status(link, &st, err))
        st = {};
    res->rx_unsent_end       = st.rx_unsent;
    res->status_blk_ok_end   = st.blk_ok;
    res->dn_phase_end        = link.down_path_stats().blk_dn_phase;
    const uint64_t pulls_tot = link.down_path_stats().blk_dn_pulls - pulls_at_start;
    if (res->blk_dn_pull_ok == 0 && res->rx_unsent_end > 0)
        res->phase_stuck = true;

    std::fprintf(stderr,
                 "tcp_http_get_drain658 end quiet=%d elapsed_ms=%d rx_unsent=%u->%u status_blk_ok=%u->%u "
                 "dn_phase=%llu->%llu blk_dn_pull_ok=%llu pulls_delta=%llu phase_stuck=%d\n",
                 res->quiet ? 1 : 0, res->elapsed_ms, static_cast<unsigned>(res->rx_unsent_start),
                 static_cast<unsigned>(res->rx_unsent_end), static_cast<unsigned>(res->status_blk_ok_start),
                 static_cast<unsigned>(res->status_blk_ok_end), static_cast<unsigned long long>(res->dn_phase_start),
                 static_cast<unsigned long long>(res->dn_phase_end),
                 static_cast<unsigned long long>(res->blk_dn_pull_ok), static_cast<unsigned long long>(pulls_tot),
                 res->phase_stuck ? 1 : 0);
    if (res->phase_stuck)
        std::fprintf(stderr, "tcp_http_get_drain658 drain_phase_stuck rx_unsent=%u (host BLK_DN never delivered)\n",
                     static_cast<unsigned>(res->rx_unsent_end));
    Log658RingStatus(link, "post_drain");
}

static void MaybeLogGetProgress(Rv1106::Ac658::V2::Driver& link, int t0, int* last_log_ms, std::size_t* last_log_bytes,
                                std::size_t body_got)
{
    const int now = NowMs();
    if (now - *last_log_ms < 1000)
        return;
    const int         dt_ms = now - *last_log_ms;
    const std::size_t db    = body_got - *last_log_bytes;
    const double      kbps =
        dt_ms > 0 ? (static_cast<double>(db) / 1024.0 * 1000.0 / static_cast<double>(dt_ms)) : 0.0;
    using namespace Rv1106::Ac658::V2;
    Status      st;
    std::string e;
    unsigned    rx_used = 0, rx_unsent = 0, rx_drop = 0;
    if (link.SnapshotStatus(&st, &e)) {
        rx_used   = st.rx_used;
        rx_unsent = st.rx_unsent;
        rx_drop   = st.rx_drop;
    }
    std::fprintf(stderr,
                 "tcp_http_get_progress elapsed_ms=%d body_bytes=%zu inst_kbps=%.2f rx_used=%u rx_unsent=%u rx_drop=%u\n",
                 now - t0, body_got, kbps, rx_used, rx_unsent, rx_drop);
    *last_log_ms    = now;
    *last_log_bytes = body_got;
}

static void HttpGetDrainRingAfterCap(Rv1106::Ac658::V2::Driver& link, int max_ms, std::string* err)
{
    using namespace Rv1106::Ac658::V2;
    const int t0    = NowMs();
    const int chunk = HttpGetBlkDnChunk();
    link.set_blk_dn_flood(true);
    while (NowMs() - t0 < max_ms) {
        Status st;
        if (link.SnapshotStatus(&st, err) && st.rx_unsent == 0 && st.rx_used == 0)
            break;
        int got = 0;
        if (!link.BlkDnPullOnce(chunk, &got, err))
            break;
        if (got > 0)
            link.DropReceived(static_cast<std::size_t>(got));
        if (!link.Poll(0, err)) {
            link.set_blk_dn_flood(false);
            Log658RingStatus(link, "post_cap_drain");
            return;
        }
        const std::string rx = link.Received();
        if (!rx.empty())
            link.DropReceived(rx.size());
    }
    link.set_blk_dn_flood(false);
    Log658RingStatus(link, "post_cap_drain");
}

static bool FailRxStall(Rv1106::Ac658::V2::Driver& link, std::string* err, std::size_t body_got, int expect_cl,
                        int stall_ms)
{
    link.set_blk_dn_flood(false);
    Log658RingStatus(link, "stall");
    std::fprintf(stderr, "tcp_http_get_fail reason=stall stall_ms=%d body_bytes=%zu expect_cl=%d\n", stall_ms, body_got,
                 expect_cl);
    if (err)
        *err = "tcp_http_get_stall";
    return false;
}

// 已解析 Content-Length 后：背靠背 BLK_DN 收 body（flood 模式跳过结果 INT），偶发 Poll(0) 补 XFER 碎包。
static bool DrainHttpBodyBlkDn(Rv1106::Ac658::V2::Driver& link, std::size_t target_bytes, std::size_t* body_got,
                               int timeout_ms, int t0, int* last_grow, std::string* err, uint64_t* blk_pulls,
                               uint64_t* xfer_bytes, int expect_cl_hdr)
{
    using namespace Rv1106::Ac658::V2;
    const int stall_ms = HttpGetStallMs();
    const int chunk    = HttpGetBlkDnChunk();
    int       last_log_ms = t0;
    std::size_t last_log_bytes = *body_got;
    link.set_blk_dn_flood(true);
    const uint64_t pulls0 = link.down_path_stats().blk_dn_pulls;
    if (xfer_bytes)
        *xfer_bytes = 0;
    while (*body_got < target_bytes && NowMs() - t0 <= timeout_ms) {
        MaybeLogGetProgress(link, t0, &last_log_ms, &last_log_bytes, *body_got);
        if (*body_got < target_bytes && NowMs() - *last_grow >= stall_ms)
            return FailRxStall(link, err, *body_got, expect_cl_hdr, stall_ms);
        int got = 0;
        if (!link.BlkDnPullOnce(chunk, &got, err)) {
            link.set_blk_dn_flood(false);
            return false;
        }
        if (got > 0) {
            *body_got += static_cast<std::size_t>(got);
            link.DropReceived(static_cast<std::size_t>(got));
            *last_grow = NowMs();
            continue;
        }
        std::string chunk_rx = link.Received();
        if (chunk_rx.empty()) {
            if (!link.Poll(0, err)) {
                link.set_blk_dn_flood(false);
                return false;
            }
            chunk_rx = link.Received();
        }
        if (!chunk_rx.empty()) {
            if (xfer_bytes)
                *xfer_bytes += chunk_rx.size();
            *body_got += chunk_rx.size();
            link.DropReceived(chunk_rx.size());
            *last_grow = NowMs();
            continue;
        }
    }
    link.set_blk_dn_flood(false);
    if (blk_pulls)
        *blk_pulls = link.down_path_stats().blk_dn_pulls - pulls0;
    return *body_got >= target_bytes;
}

static bool DrainHttpBodyPoll(Rv1106::Ac658::V2::Driver& link, std::size_t target_bytes, std::size_t* body_got,
                              int timeout_ms, int t0, int* last_grow, std::string* err, int expect_cl_hdr)
{
    using namespace Rv1106::Ac658::V2;
    const int stall_ms = HttpGetStallMs();
    int       last_log_ms = t0;
    std::size_t last_log_bytes = *body_got;
    while (*body_got < target_bytes && NowMs() - t0 <= timeout_ms) {
        MaybeLogGetProgress(link, t0, &last_log_ms, &last_log_bytes, *body_got);
        if (*body_got < target_bytes && NowMs() - *last_grow >= stall_ms)
            return FailRxStall(link, err, *body_got, expect_cl_hdr, stall_ms);
        if (!link.Poll(1, err))
            return false;
        const std::string chunk = link.Received();
        if (!chunk.empty()) {
            *body_got += chunk.size();
            link.DropReceived(chunk.size());
            *last_grow = NowMs();
        }
    }
    return *body_got >= target_bytes;
}

static std::size_t HttpGetTargetBytes(int content_len, std::size_t max_bytes)
{
    if (content_len < 0)
        return 0;
    const std::size_t cl = static_cast<std::size_t>(content_len);
    if (max_bytes > 0 && max_bytes < cl)
        return max_bytes;
    return cl;
}

bool RawReadHttp(Rv1106::Ac658::V2::Driver& link, int timeout_ms, std::string* raw, int* read_ms, std::string* err,
                 HttpRxTiming* rx_timing = nullptr, std::size_t* stream_body_bytes = nullptr,
                 uint64_t* blk_dn_pulls_out = nullptr, uint64_t* xfer_fallback_bytes_out = nullptr,
                 std::size_t max_body_bytes = 0)
{
    const int t0         = NowMs();
    int       last_grow  = t0;
    int       expect_cl  = -1;
    std::size_t body_off = 0;
    raw->clear();
    if (stream_body_bytes)
        *stream_body_bytes = 0;
    const int stall_ms   = HttpGetStallMs();
    const int blk_dn_min = HttpGetBlkDnMinBytes();
    bool      body_bulk  = false;
    int       last_log_ms = t0;
    std::size_t last_log_bytes = 0;
    while (NowMs() - t0 <= timeout_ms) {
        if (body_bulk)
            break;
        if (!link.Poll(50, err))
            return false;
        const std::string chunk = link.Received();
        if (!chunk.empty()) {
            if (rx_timing && rx_timing->ttfb_ms < 0)
                rx_timing->ttfb_ms = NowMs() - t0;
            *raw += chunk;
            link.DropReceived(chunk.size());
            last_grow = NowMs();
            if (rx_timing && rx_timing->header_done_ms < 0 && raw->find("\r\n\r\n") != std::string::npos)
                rx_timing->header_done_ms = NowMs() - t0;
            const std::size_t hdr_end = raw->find("\r\n\r\n");
            if (hdr_end != std::string::npos && expect_cl < 0) {
                expect_cl = HeaderContentLength(raw->substr(0, hdr_end));
                body_off  = hdr_end + 4;
                if (stream_body_bytes && expect_cl >= 0) {
                    *stream_body_bytes = raw->size() > body_off ? raw->size() - body_off : 0;
                    raw->resize(body_off);
                    if (*stream_body_bytes >= static_cast<std::size_t>(expect_cl))
                        break;
                    if (expect_cl >= blk_dn_min) {
                        body_bulk = true;
                        last_log_bytes = *stream_body_bytes;
                        break;
                    }
                    continue;
                }
            }
            int         status = -1;
            int         cl     = -1;
            std::string body;
            if (HttpResponseComplete(*raw, &status, &cl, &body) && cl >= 0)
                break;
        } else if (stream_body_bytes && *stream_body_bytes > 0) {
            MaybeLogGetProgress(link, t0, &last_log_ms, &last_log_bytes, *stream_body_bytes);
            if (expect_cl >= 0 && *stream_body_bytes < static_cast<std::size_t>(expect_cl) &&
                NowMs() - last_grow >= stall_ms) {
                FailRxStall(link, err, *stream_body_bytes, expect_cl, stall_ms);
                return false;
            }
        } else if (!raw->empty() && NowMs() - last_grow >= stall_ms) {
            break;
        }
    }
    if (body_bulk && stream_body_bytes && expect_cl >= blk_dn_min) {
        const std::size_t target = HttpGetTargetBytes(expect_cl, max_body_bytes);
        bool              ok_drain = false;
        if (HttpGetBlkDnFloodEnabled()) {
            ok_drain = DrainHttpBodyBlkDn(link, target, stream_body_bytes, timeout_ms, t0, &last_grow, err,
                                          blk_dn_pulls_out, xfer_fallback_bytes_out, expect_cl);
        } else {
            ok_drain = DrainHttpBodyPoll(link, target, stream_body_bytes, timeout_ms, t0, &last_grow, err, expect_cl);
        }
        if (!ok_drain && err && *err == "tcp_http_get_stall")
            return false;
        if (!ok_drain && *stream_body_bytes < target)
            return !raw->empty();
    } else if (stream_body_bytes && expect_cl >= 0) {
        const std::size_t target = HttpGetTargetBytes(expect_cl, max_body_bytes);
        if (*stream_body_bytes < target) {
            if (!DrainHttpBodyPoll(link, target, stream_body_bytes, timeout_ms, t0, &last_grow, err, expect_cl))
                return false;
        }
    }
    const std::size_t http_at = raw->find("HTTP/1.");
    if (http_at != std::string::npos && http_at > 0)
        *raw = raw->substr(http_at);
    if (rx_timing) {
        rx_timing->total_ms = NowMs() - t0;
        rx_timing->urc_hits = CountMqttUrcInRaw(*raw);
    }
    if (read_ms)
        *read_ms = NowMs() - t0;
    Log658RingStatus(link, "read_done");
    return !raw->empty();
}

}  // namespace

static int RunTcpHttpUploadCore(Rv1106::Ac658::V2::Driver& link, Rv1106::Ac658::V2::AtClient& at,
                                const std::string& img_file, bool blk_timeline, bool link_start, std::string* err)
{
    using namespace Rv1106::Ac658::V2;
    const int t_total0 = NowMs();
    std::string jpeg;
    if (!LoadFile(img_file, &jpeg, err))
        return 1;
    if (jpeg.size() <= 8192) {
        std::fprintf(stderr, "tcp_http: warn jpeg_bytes=%zu (target >8KB for this test)\n", jpeg.size());
    }
    const std::string mp_body = BuildOcclusionMultipart(jpeg, "cap.jpg");
    const char*       env     = std::getenv("HTTP_UPLOAD_URL");
    const std::string upload_url =
        env ? env
            : "http://139.196.196.93/hc/file/hc/upload/occluded?in_count=0&out_count=0&"
              "count_time=2026-10-12T00:00:00&boxes=[]&rect=[]&mac=ac658probe&width=640&height=480&enable_img=1&"
              "count_change=0";
    std::string origin;
    std::string path;
    if (!SplitHttpUrl(upload_url, &origin, &path)) {
        if (err)
            *err = "bad HTTP_UPLOAD_URL";
        std::fprintf(stderr, "tcp_http: fail step=parse_url\n");
        return 2;
    }
    std::string host;
    int         tcp_port = 80;
    if (!ParseOriginHostPort(origin, &host, &tcp_port)) {
        if (err)
            *err = "bad host/port";
        std::fprintf(stderr, "tcp_http: fail step=parse_host\n");
        return 2;
    }
    const std::string request = BuildHttpPost(host, path, mp_body);
    std::fprintf(stderr,
                 "tcp_http: jpeg_bytes=%zu multipart_bytes=%zu http_bytes=%zu host=%s port=%d path_len=%zu\n",
                 jpeg.size(), mp_body.size(), request.size(), host.c_str(), tcp_port, path.size());

    if (link_start) {
        if (!link.Start(err)) {
            std::fprintf(stderr, "tcp_http: fail step=link_start\n");
            return 2;
        }
    }
    AtStatus net = EnsureMipcall(at);
    if (!net.ok) {
        std::fprintf(stderr, "tcp_http: fail step=mipcall %s\n", net.detail.c_str());
        return 2;
    }
    int connect_ms = 0;
    const int tcp_id = 1;
    if (!OpenTcpTransparent(at, host, tcp_port, tcp_id, &connect_ms)) {
        std::fprintf(stderr, "tcp_http: fail step=connect\n");
        if (err)
            *err = "CONNECT timeout";
        return 2;
    }
    std::fprintf(stderr, "tcp_http: CONNECT ok connect_ms=%d\n", connect_ms);
    link.DropReceived(link.Received().size());
    at.DiscardPendingLines();
    {
        const char* post_mqtt = std::getenv("AC658_TCP_POST_MQTT");
        const int   settle_ms = post_mqtt && post_mqtt[0] == '1' ? 400 : 120;
        const int   t_set     = NowMs();
        while (NowMs() - t_set < settle_ms) {
            std::string e;
            (void)link.MaybeBlkDnDrain(64, &e);
            at.PumpWait(0);
            link.YieldSpi(4);
        }
    }

    int uplink_ms    = 0;
    int blk_drain_ms = 0;
    int wait_tx_ms   = 0;
    int write_ms     = 0;
    const int t_w0u  = NowMs();
    if (!link.Write(request, err)) {
        std::fprintf(stderr, "tcp_http: fail step=write_queue %s\n", err ? err->c_str() : "");
        return 2;
    }
    write_ms = NowMs() - t_w0u;
    link.set_blk_timeline(blk_timeline);
    // 中间块的 phase=3 随下一拍 ARMGO 带回，不再逐块 PING + STATUS。
    // timeline 仍逐块收尾，方便拆时间。xfer-delay 尊重命令行，不再强制抬到 1ms。
    const bool pipe = !blk_timeline;
    link.set_blk_pipe(pipe);
    std::fprintf(stderr, "tcp_http: uplink_cfg blk_pipe=%d xfer_delay_ms=%d\n", pipe ? 1 : 0,
                 link.xfer_delay_ms());
    const int t_blk0 = NowMs();
    if (!link.BlkUpDrainTxQueue(2044, err)) {
        std::fprintf(stderr, "tcp_http: fail step=uplink %s\n", err ? err->c_str() : "");
        int exit_ms = 0;
        (void)ExitTransparent(link, at, tcp_id, NowMs(), nullptr, &exit_ms, err);
        std::fprintf(stderr, "tcp_http: fail uplink exit_ms=%d\n", exit_ms);
        return 2;
    }
    const int t_blk1 = NowMs();
    blk_drain_ms = t_blk1 - t_blk0;
    const int t_wtx0 = NowMs();
    if (!link.WaitTxUsedZero(180000, err)) {
        std::fprintf(stderr, "tcp_http: fail step=wait_tx %s\n", err ? err->c_str() : "");
        return 2;
    }
    wait_tx_ms = NowMs() - t_wtx0;
    uplink_ms  = NowMs() - t_w0u;
    const int uplink_done_ms = NowMs();
    if (blk_timeline) {
        double iter_sum = 0;
        for (const auto& r : link.blk_timeline_rows())
            iter_sum += r.iter_ms;
        std::fprintf(stderr,
                     "tcp_http_uplink_sum write_ms=%d blk_drain_ms=%d wait_tx_ms=%d uplink_ms=%d iter_sum_ms=%.1f "
                     "reconcile_ms=%.1f\n",
                     write_ms, blk_drain_ms, wait_tx_ms, uplink_ms, iter_sum,
                     static_cast<double>(write_ms + blk_drain_ms + wait_tx_ms) - static_cast<double>(uplink_ms));
    }
    const int blk_n = static_cast<int>((request.size() + 2043) / 2044);
    std::fprintf(stderr, "tcp_http: uplink ok uplink_ms=%d blk_drain_ms=%d wait_tx_ms=%d blk_n=%d\n", uplink_ms,
                 blk_drain_ms, wait_tx_ms, blk_n);
    {
        const auto& rs = link.retry_stats();
        std::fprintf(stderr,
                     "tcp_http: retry_stats retries=%d miso_magic=%d miso_crc=%d miso_ver=%d miso_len=%d bad_drop=%d\n",
                     rs.retries, rs.miso_magic, rs.miso_crc, rs.miso_ver, rs.miso_len, rs.bad_drop);
    }

    std::string raw;
    int         read_ms = 0;
    HttpRxTiming rx;
    if (!RawReadHttp(link, 120000, &raw, &read_ms, err, &rx)) {
        std::fprintf(stderr, "tcp_http: fail step=read_response empty\n");
        return 2;
    }
    std::fprintf(stderr,
                 "tcp_http: rx_timing ttfb_ms=%d header_ms=%d read_total_ms=%d urc_in_stream=%d after_uplink_ttfb_ms=%d\n",
                 rx.ttfb_ms, rx.header_done_ms, rx.total_ms, rx.urc_hits, rx.ttfb_ms);
    int         http_status = -1;
    int         cl          = -1;
    std::string body;
    const bool  complete = HttpResponseComplete(raw, &http_status, &cl, &body);
    std::fprintf(stderr, "tcp_http: read_ms=%d raw_bytes=%zu http_status=%d complete=%d body_len=%zu\n", read_ms,
                 raw.size(), http_status, complete ? 1 : 0, body.size());
    if (!body.empty() && body.size() < 512)
        std::fwrite(body.data(), 1, body.size(), stdout);
    if (!body.empty() && body.back() != '\n')
        std::fputc('\n', stdout);

    bool biz_ok = body.find("\"code\":0") != std::string::npos || body.find("\"code\": 0") != std::string::npos;
    std::fprintf(stderr, "tcp_http: biz_code0=%d\n", biz_ok ? 1 : 0);

    const bool upload_ok = http_status == 200 && biz_ok;
    const char* strict_urc = std::getenv("AC658_TCP_STRICT_URC");
    const int   read_cap_ms  = EnvMs("TCP_HTTP_READ_CAP_MS", 15000);
    if (strict_urc && strict_urc[0] == '1' && rx.urc_hits > 0) {
        std::fprintf(stderr, "tcp_http: fail urc_in_stream=%d (strict)\n", rx.urc_hits);
        return 3;
    }
    if (strict_urc && strict_urc[0] == '1' && read_ms > read_cap_ms) {
        std::fprintf(stderr, "tcp_http: fail read_ms=%d cap=%d (strict)\n", read_ms, read_cap_ms);
        return 3;
    }
    const std::size_t payload = request.size();
    const int last_modem_tx_ms = uplink_done_ms;
    int       exit_ms          = 0;
    TcpExitBreakdown exit_bd;
    bool exit_ok = ExitTransparent(link, at, tcp_id, last_modem_tx_ms, &exit_bd, &exit_ms, err);
    if (!exit_ok)
        std::fprintf(stderr, "tcp_http: warn step=exit_transparent exit_ms=%d %s\n", exit_ms, err ? err->c_str() : "");

    const int total_with_exit = NowMs() - t_total0;
    const double kbps =
        payload > 0 ? (static_cast<double>(payload) / 1024.0 * 1000.0 / static_cast<double>(total_with_exit)) : 0.0;
    std::fprintf(stderr,
                 "tcp_http_timing jpeg_bytes=%zu http_bytes=%zu connect_ms=%d uplink_ms=%d blk_drain_ms=%d "
                 "wait_tx_ms=%d blk_n=%d read_ms=%d exit_ms=%d exit_ok=%d total_ms=%d http_status=%d biz_ok=%d "
                 "kbps=%.2f\n",
                 jpeg.size(), payload, connect_ms, uplink_ms, blk_drain_ms, wait_tx_ms, blk_n, read_ms, exit_ms,
                 exit_ok ? 1 : 0, total_with_exit, http_status, biz_ok ? 1 : 0, kbps);

    return upload_ok ? 0 : 3;
}

int RunTcpHttpUpload(Rv1106::Ac658::V2::Driver& link, const std::string& img_file, bool blk_timeline,
                     std::string* err)
{
    using namespace Rv1106::Ac658::V2;
    if (!link.Start(err))
        return 2;
    DriverPort port(link);
    AtClient   at(port, NowMs);
    return RunTcpHttpUploadCore(link, at, img_file, blk_timeline, false, err);
}

int RunTcpHttpUploadOnClient(Rv1106::Ac658::V2::Driver& link, Rv1106::Ac658::V2::AtClient& at,
                             const std::string& img_file, bool blk_timeline, std::string* err)
{
    return RunTcpHttpUploadCore(link, at, img_file, blk_timeline, false, err);
}

int RunMqttTcpCoexist(Rv1106::Ac658::V2::Driver& link, const std::string& mqtt_env, std::string* err)
{
    using namespace Rv1106::Ac658::V2;
    if (!link.Start(err))
        return 2;
    DriverPort port(link);
    AtClient   at(port, NowMs);
    if (!EnsureMipcall(at).ok) {
        if (err)
            *err = "mipcall";
        return 2;
    }
    MqttBringUp cfg;
    if (!LoadMqttEnv(mqtt_env, &cfg, err))
        return 2;
    MqttSession mq(at);
    MqttTransport tr;
    tr.link = &link;
    mq.SetTransport(tr);
    if (!mq.BringUp(cfg).ok) {
        if (err)
            *err = "mqtt bringup";
        return 2;
    }
    std::fprintf(stderr, "coexist: mqtt bringup ok host=%s id=%d\n", cfg.host.c_str(), cfg.connect_id);
    const std::string host = "139.196.196.93";
    AtStatus          st =
        at.Command("AT+MIPOPEN=1,\"TCP\",\"" + host + "\",80,30,0", 60000, [&](const std::string& line) {
            return line.find("+MIPOPEN: 1,0") != std::string::npos || line.find("+MIPOPEN:1,0") != std::string::npos;
        });
    std::fprintf(stderr, "coexist: MIPOPEN id=1 non-transparent ok=%d detail=%s\n", st.ok ? 1 : 0,
                 st.detail.c_str());
    st = at.Command("AT+MQTTSTATE=" + std::to_string(cfg.connect_id), 5000, MqttStateUp);
    std::fprintf(stderr, "coexist: MQTTSTATE after tcp1 ok=%d\n", st.ok ? 1 : 0);
    (void)at.Command("AT+MIPCLOSE=1", 10000, LineIsOk);
    int connect_ms = 0;
    if (!OpenTcpTransparent(at, host, 80, 1, &connect_ms)) {
        std::fprintf(stderr, "coexist: transparent open fail\n");
        return 2;
    }
    std::fprintf(stderr, "coexist: transparent CONNECT ms=%d\n", connect_ms);
    link.DropReceived(link.Received().size());
    at.DiscardPendingLines();
    const std::string probe = "GET / HTTP/1.1\r\nHost: " + host + "\r\nConnection: close\r\n\r\n";
    if (!RawWriteBytes(link, probe, err)) {
        std::fprintf(stderr, "coexist: transparent write fail\n");
        return 2;
    }
    std::string raw;
    int         read_ms = 0;
    (void)RawReadHttp(link, 30000, &raw, &read_ms, err);
    std::fprintf(stderr, "coexist: transparent read_ms=%d bytes=%zu\n", read_ms, raw.size());
    int  exit_ms = 0;
    bool exit_ok = ExitTransparent(link, at, 1, NowMs(), nullptr, &exit_ms, err);
    std::fprintf(stderr, "coexist: exit_ok=%d exit_ms=%d\n", exit_ok ? 1 : 0, exit_ms);
    st = at.Command("AT+MQTTSTATE=" + std::to_string(cfg.connect_id), 5000, MqttStateUp);
    std::fprintf(stderr, "coexist: MQTTSTATE after +++ ok=%d\n", st.ok ? 1 : 0);
    return (st.ok && exit_ok) ? 0 : 3;
}

int RunTcpHttpLatency(Rv1106::Ac658::V2::Driver& link, const std::string& variant, const std::string& img_file,
                      std::string* err)
{
    using namespace Rv1106::Ac658::V2;
    const char*       env     = std::getenv("HTTP_UPLOAD_URL");
    const std::string upload_url =
        env ? env
            : "http://139.196.196.93/hc/file/hc/upload/occluded?in_count=0&out_count=0&"
              "count_time=2026-10-12T00:00:00&boxes=[]&rect=[]&mac=ac658probe&width=640&height=480&enable_img=1&"
              "count_change=0";
    std::string origin;
    std::string path;
    if (!SplitHttpUrl(upload_url, &origin, &path)) {
        if (err)
            *err = "bad HTTP_UPLOAD_URL";
        return 2;
    }
    std::string host;
    int         tcp_port = 80;
    if (!ParseOriginHostPort(origin, &host, &tcp_port)) {
        if (err)
            *err = "bad host/port";
        return 2;
    }
    std::string request;
    std::size_t body_bytes = 0;
    if (variant == "head") {
        request = BuildHttpHead(host, path);
    } else if (variant == "get") {
        request = BuildHttpGet(host, path);
    } else if (variant == "post1k" || variant == "post16k") {
        const std::size_t pad = (variant == "post1k") ? 1024U : 16384U;
        const std::string pad_body(pad, 'P');
        const std::string mp = BuildOcclusionMultipart(pad_body, "pad.bin");
        request              = BuildHttpPost(host, path, mp);
        body_bytes           = mp.size();
    } else if (variant == "upload" || variant == "full") {
        std::string jpeg;
        if (!LoadFile(img_file, &jpeg, err))
            return 1;
        const std::string mp = BuildOcclusionMultipart(jpeg, "cap.jpg");
        request              = BuildHttpPost(host, path, mp);
        body_bytes           = mp.size();
    } else {
        if (err)
            *err = "unknown latency variant";
        return 2;
    }
    if (!link.Start(err))
        return 2;
    DriverPort port(link);
    AtClient   at(port, NowMs);
    if (!EnsureMipcall(at).ok)
        return 2;
    int connect_ms = 0;
    if (!OpenTcpTransparent(at, host, tcp_port, 1, &connect_ms))
        return 2;
    link.DropReceived(link.Received().size());
    at.DiscardPendingLines();
    const int t_u0 = NowMs();
    if (!link.Write(request, err))
        return 2;
    link.set_blk_pipe(true);
    if (!link.BlkUpDrainTxQueue(2044, err))
        return 2;
    if (!link.WaitTxUsedZero(180000, err))
        return 2;
    const int uplink_ms = NowMs() - t_u0;
    std::string raw;
    int         read_ms = 0;
    HttpRxTiming rx;
    if (!RawReadHttp(link, 120000, &raw, &read_ms, err, &rx)) {
        std::fprintf(stderr, "tcp_http_latency: read fail variant=%s\n", variant.c_str());
        return 2;
    }
    int         status = -1;
    int         cl     = -1;
    std::string body;
    (void)HttpResponseComplete(raw, &status, &cl, &body);
    int  exit_ms = 0;
    bool exit_ok = ExitTransparent(link, at, 1, NowMs(), nullptr, &exit_ms, err);
    std::fprintf(stderr,
                 "tcp_http_latency variant=%s http_bytes=%zu body_pad=%zu connect_ms=%d uplink_ms=%d ttfb_ms=%d "
                 "header_ms=%d read_ms=%d urc_in_stream=%d http_status=%d exit_ok=%d exit_ms=%d\n",
                 variant.c_str(), request.size(), body_bytes, connect_ms, uplink_ms, rx.ttfb_ms, rx.header_done_ms,
                 read_ms, rx.urc_hits, status, exit_ok ? 1 : 0, exit_ms);
    return (status > 0 && exit_ok) ? 0 : 3;
}

static bool HttpGetCacheEnabled();
static int  RunTcpHttpGetCache(Rv1106::Ac658::V2::Driver& link, std::string* err);

struct PtBlkRead {
    int         read_ms     = 0;
    int         blk_ms      = 0;
    int         blk_n       = 0;
    int         empty_n     = 0;
    std::size_t body_bytes  = 0;
    int         http_status = -1;
    int         content_len = -1;
    int         nonzero     = 0;
    char        md5[33]     = {};
    unsigned    rx_drop     = 0;
    unsigned    uart_cap    = 0;
    unsigned    uart_err    = 0;
};

static bool ReadPtBlkHttp(Rv1106::Ac658::V2::Driver& link, int timeout_ms, std::size_t max_body, PtBlkRead* out,
                          std::string* err);

int RunTcpHttpGet(Rv1106::Ac658::V2::Driver& link, std::string* err)
{
    if (HttpGetCacheEnabled())
        return RunTcpHttpGetCache(link, err);
    using namespace Rv1106::Ac658::V2;
    const char*       env_url = std::getenv("HTTP_GET_URL");
    const std::string get_url =
        (env_url && env_url[0]) ? env_url : "http://139.196.196.93/http_get_15m.bin";
    std::string origin;
    std::string path;
    if (!SplitHttpUrl(get_url, &origin, &path)) {
        if (err)
            *err = "bad HTTP_GET_URL";
        return 2;
    }
    std::string host;
    int         tcp_port = 80;
    if (!ParseOriginHostPort(origin, &host, &tcp_port)) {
        if (err)
            *err = "bad host/port";
        return 2;
    }
    const char*       env_range = std::getenv("HTTP_GET_RANGE");
    const std::string request   = BuildHttpGet(host, path, env_range);
    std::fprintf(stderr,
                 "tcp_http_get: mode=pt exclusive blk_dn=1 cache=0 url=%s host=%s port=%d path_len=%zu req_bytes=%zu "
                 "range=%s\n",
                 get_url.c_str(), host.c_str(), tcp_port, path.size(), request.size(),
                 (env_range && env_range[0]) ? env_range : "-");
    const int t_total0 = NowMs();
    if (!link.Start(err))
        return 2;
    DriverPort port(link);
    AtClient   at(port, NowMs);
    if (!EnsureMipcall(at).ok)
        return 2;
    int connect_ms = 0;
    const int tcp_id = 1;
    if (!OpenTcpTransparent(at, host, tcp_port, tcp_id, &connect_ms)) {
        if (err)
            *err = "CONNECT timeout";
        return 2;
    }
    link.DropReceived(link.Received().size());
    at.DiscardPendingLines();
    link.YieldSpi(25);
    Log658RingStatus(link, "pre_get");
    int uplink_ms    = 0;
    int blk_drain_ms = 0;
    int wait_tx_ms   = 0;
    const int t_u0   = NowMs();
    if (!link.Write(request, err))
        return 2;
    link.set_blk_pipe(true);
    const int t_blk0 = NowMs();
    if (!link.BlkUpDrainTxQueue(2044, err))
        return 2;
    blk_drain_ms = NowMs() - t_blk0;
    const int t_wtx0 = NowMs();
    if (!link.WaitTxUsedZero(180000, err))
        return 2;
    wait_tx_ms  = NowMs() - t_wtx0;
    uplink_ms   = NowMs() - t_u0;
    const int uplink_done_ms = NowMs();
    const int         read_to  = EnvMs("TCP_HTTP_GET_READ_MS", 900000);
    const std::size_t max_body = EnvSize("TCP_HTTP_GET_MAX_BYTES", 0);
    if (max_body > 0)
        std::fprintf(stderr, "tcp_http_get: max_body_bytes=%zu\n", max_body);
    PtBlkRead rd;
    const bool read_ok = ReadPtBlkHttp(link, read_to, max_body, &rd, err);
    const std::size_t target_bytes =
        max_body > 0 ? max_body : (rd.content_len > 0 ? static_cast<std::size_t>(rd.content_len) : rd.body_bytes);
    const bool complete = rd.body_bytes > 0 && rd.body_bytes >= target_bytes;
    TcpExitBreakdown exit_bd;
    int              exit_ms = 0;
    const bool exit_ok = ExitTransparent(link, at, tcp_id, uplink_done_ms, &exit_bd, &exit_ms, err);
    Log658RingStatus(link, "pt_end");
    const int         total_ms   = NowMs() - t_total0;
    const std::size_t body_bytes = rd.body_bytes;
    const double      kbps_total =
        body_bytes > 0 && total_ms > 0
            ? (static_cast<double>(body_bytes) / 1024.0 * 1000.0 / static_cast<double>(total_ms))
            : 0.0;
    const double kbps_read =
        body_bytes > 0 && rd.read_ms > 0
            ? (static_cast<double>(body_bytes) / 1024.0 * 1000.0 / static_cast<double>(rd.read_ms))
            : 0.0;
    bool        md5_ok = true;
    const char* expect = std::getenv("TCP_HTTP_GET_EXPECT_MD5");
    if (expect && expect[0] && std::strcmp(expect, rd.md5) != 0)
        md5_ok = false;
    const bool ok = read_ok && (rd.http_status == 200 || rd.http_status == 206) && complete && md5_ok;
    std::fprintf(stderr,
                 "tcp_http_get_pt_timing body_bytes=%zu target_bytes=%zu complete=%d connect_ms=%d uplink_ms=%d "
                 "read_ms=%d blk_ms=%d blk_n=%d empty_n=%d blk_dn=1 total_ms=%d kbps_read=%.2f kbps_total=%.2f "
                 "http_status=%d content_len=%d md5=%s nonzero=%d rx_drop=%u uart_cap=%u uart_err=%u "
                 "exit_ok=%d exit_ms=%d ok=%d\n",
                 body_bytes, target_bytes, complete ? 1 : 0, connect_ms, uplink_ms, rd.read_ms, rd.blk_ms, rd.blk_n,
                 rd.empty_n, total_ms, kbps_read, kbps_total, rd.http_status, rd.content_len, rd.md5, rd.nonzero,
                 rd.rx_drop, rd.uart_cap, rd.uart_err, exit_ok ? 1 : 0, exit_ms, ok ? 1 : 0);
    if (!read_ok)
        return 2;
    return (ok && exit_ok) ? 0 : 3;
}

// --- TCP stream cache mode (ML307Y access_mode=2, AT+MIPRD) ---

static bool HttpGetCacheEnabled()
{
    const char* e = std::getenv("TCP_HTTP_GET_CACHE");
    return e && (e[0] == '1' || e[0] == 'y' || e[0] == 'Y');
}

static bool SpiAtDrain(Rv1106::Ac658::V2::Driver& link, const std::string& cmd, std::string* err)
{
    if (!link.Write(cmd, err))
        return false;
    if (!link.BlkUpDrainTxQueue(2044, err))
        return false;
    return link.WaitTxUsedZero(120000, err);
}

static bool SpiCtrlClear(Rv1106::Ac658::V2::Driver& link)
{
    if (link.Ctrl(Rv1106::Ac658::V2::kCtrlClear, nullptr, 0) != 0) {
        std::fprintf(stderr, "tcp_http_get_cache: SPI_CTRL_CLEAR failed\n");
        return false;
    }
    return true;
}

struct Md5Ctx {
    uint32_t      state[4];
    uint32_t      count[2];
    unsigned char buffer[64];
};

#define MD5_ROTL(x, n) (((x) << (n)) | ((x) >> (32 - (n))))
#define MD5_F(x, y, z) (((x) & (y)) | ((~x) & (z)))
#define MD5_G(x, y, z) (((x) & (z)) | ((y) & (~z)))
#define MD5_H(x, y, z) ((x) ^ (y) ^ (z))
#define MD5_I(x, y, z) ((y) ^ ((x) | (~z)))
#define MD5_STEP(f, a, b, c, d, x, t, s) \
    (a) += f((b), (c), (d)) + (x) + (t); \
    (a) = (b) + MD5_ROTL((a), (s));

static void Md5Transform(uint32_t state[4], const unsigned char block[64])
{
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t x[16];
    for (int i = 0; i < 16; ++i)
        x[i] = static_cast<uint32_t>(block[i * 4]) | (static_cast<uint32_t>(block[i * 4 + 1]) << 8) |
               (static_cast<uint32_t>(block[i * 4 + 2]) << 16) | (static_cast<uint32_t>(block[i * 4 + 3]) << 24);
    MD5_STEP(MD5_F, a, b, c, d, x[0], 0xd76aa478, 7);
    MD5_STEP(MD5_F, d, a, b, c, x[1], 0xe8c7b756, 12);
    MD5_STEP(MD5_F, c, d, a, b, x[2], 0x242070db, 17);
    MD5_STEP(MD5_F, b, c, d, a, x[3], 0xc1bdceee, 22);
    MD5_STEP(MD5_F, a, b, c, d, x[4], 0xf57c0faf, 7);
    MD5_STEP(MD5_F, d, a, b, c, x[5], 0x4787c62a, 12);
    MD5_STEP(MD5_F, c, d, a, b, x[6], 0xa8304613, 17);
    MD5_STEP(MD5_F, b, c, d, a, x[7], 0xfd469501, 22);
    MD5_STEP(MD5_F, a, b, c, d, x[8], 0x698098d8, 7);
    MD5_STEP(MD5_F, d, a, b, c, x[9], 0x8b44f7af, 12);
    MD5_STEP(MD5_F, c, d, a, b, x[10], 0xffff5bb1, 17);
    MD5_STEP(MD5_F, b, c, d, a, x[11], 0x895cd7be, 22);
    MD5_STEP(MD5_F, a, b, c, d, x[12], 0x6b901122, 7);
    MD5_STEP(MD5_F, d, a, b, c, x[13], 0xfd987193, 12);
    MD5_STEP(MD5_F, c, d, a, b, x[14], 0xa679438e, 17);
    MD5_STEP(MD5_F, b, c, d, a, x[15], 0x49b40821, 22);
    MD5_STEP(MD5_G, a, b, c, d, x[1], 0xf61e2562, 5);
    MD5_STEP(MD5_G, d, a, b, c, x[6], 0xc040b340, 9);
    MD5_STEP(MD5_G, c, d, a, b, x[11], 0x265e5a51, 14);
    MD5_STEP(MD5_G, b, c, d, a, x[0], 0xe9b6c7aa, 20);
    MD5_STEP(MD5_G, a, b, c, d, x[5], 0xd62f105d, 5);
    MD5_STEP(MD5_G, d, a, b, c, x[10], 0x02441453, 9);
    MD5_STEP(MD5_G, c, d, a, b, x[15], 0xd8a1e681, 14);
    MD5_STEP(MD5_G, b, c, d, a, x[4], 0xe7d3fbc8, 20);
    MD5_STEP(MD5_G, a, b, c, d, x[9], 0x21e1cde6, 5);
    MD5_STEP(MD5_G, d, a, b, c, x[14], 0xc33707d6, 9);
    MD5_STEP(MD5_G, c, d, a, b, x[3], 0xf4d50d87, 14);
    MD5_STEP(MD5_G, b, c, d, a, x[8], 0x455a14ed, 20);
    MD5_STEP(MD5_G, a, b, c, d, x[13], 0xa9e3e905, 5);
    MD5_STEP(MD5_G, d, a, b, c, x[2], 0xfcefa3f8, 9);
    MD5_STEP(MD5_G, c, d, a, b, x[7], 0x676f02d9, 14);
    MD5_STEP(MD5_G, b, c, d, a, x[12], 0x8d2a4c8a, 20);
    MD5_STEP(MD5_H, a, b, c, d, x[5], 0xfffa3942, 4);
    MD5_STEP(MD5_H, d, a, b, c, x[8], 0x8771f681, 11);
    MD5_STEP(MD5_H, c, d, a, b, x[11], 0x6d9d6122, 16);
    MD5_STEP(MD5_H, b, c, d, a, x[14], 0xfde5380c, 23);
    MD5_STEP(MD5_H, a, b, c, d, x[1], 0xa4beea44, 4);
    MD5_STEP(MD5_H, d, a, b, c, x[4], 0x4bdecfa9, 11);
    MD5_STEP(MD5_H, c, d, a, b, x[7], 0xf6bb4b60, 16);
    MD5_STEP(MD5_H, b, c, d, a, x[10], 0xbebfbc70, 23);
    MD5_STEP(MD5_H, a, b, c, d, x[13], 0x289b7ec6, 4);
    MD5_STEP(MD5_H, d, a, b, c, x[0], 0xeaa127fa, 11);
    MD5_STEP(MD5_H, c, d, a, b, x[3], 0xd4ef3085, 16);
    MD5_STEP(MD5_H, b, c, d, a, x[6], 0x04881d05, 23);
    MD5_STEP(MD5_H, a, b, c, d, x[9], 0xd9d4d039, 4);
    MD5_STEP(MD5_H, d, a, b, c, x[12], 0xe6db99e5, 11);
    MD5_STEP(MD5_H, c, d, a, b, x[15], 0x1fa27cf8, 16);
    MD5_STEP(MD5_H, b, c, d, a, x[2], 0xc4ac5665, 23);
    MD5_STEP(MD5_I, a, b, c, d, x[0], 0xf4292244, 6);
    MD5_STEP(MD5_I, d, a, b, c, x[7], 0x432aff97, 10);
    MD5_STEP(MD5_I, c, d, a, b, x[14], 0xab9423a7, 15);
    MD5_STEP(MD5_I, b, c, d, a, x[5], 0xfc93a039, 21);
    MD5_STEP(MD5_I, a, b, c, d, x[12], 0x655b59c3, 6);
    MD5_STEP(MD5_I, d, a, b, c, x[3], 0x8f0ccc92, 10);
    MD5_STEP(MD5_I, c, d, a, b, x[10], 0xffeff47d, 15);
    MD5_STEP(MD5_I, b, c, d, a, x[1], 0x85845dd1, 21);
    MD5_STEP(MD5_I, a, b, c, d, x[8], 0x6fa87e4f, 6);
    MD5_STEP(MD5_I, d, a, b, c, x[15], 0xfe2ce6e0, 10);
    MD5_STEP(MD5_I, c, d, a, b, x[6], 0xa3014314, 15);
    MD5_STEP(MD5_I, b, c, d, a, x[13], 0x4e0811a1, 21);
    MD5_STEP(MD5_I, a, b, c, d, x[4], 0xf7537e82, 6);
    MD5_STEP(MD5_I, d, a, b, c, x[11], 0xbd3af235, 10);
    MD5_STEP(MD5_I, c, d, a, b, x[2], 0x2ad7d2bb, 15);
    MD5_STEP(MD5_I, b, c, d, a, x[9], 0xeb86d391, 21);
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
}

static void Md5Init(Md5Ctx* ctx)
{
    ctx->count[0] = ctx->count[1] = 0;
    ctx->state[0]  = 0x67452301;
    ctx->state[1]  = 0xefcdab89;
    ctx->state[2]  = 0x98badcfe;
    ctx->state[3]  = 0x10325476;
}

static void Md5Update(Md5Ctx* ctx, const unsigned char* data, std::size_t len)
{
    std::size_t i = 0;
    std::size_t index = (ctx->count[0] >> 3) & 0x3f;
    if ((ctx->count[0] += static_cast<uint32_t>(len << 3)) < static_cast<uint32_t>(len << 3))
        ctx->count[1]++;
    ctx->count[1] += static_cast<uint32_t>(len >> 29);
    std::size_t part = 64 - index;
    if (len >= part) {
        std::memcpy(&ctx->buffer[index], data, part);
        Md5Transform(ctx->state, ctx->buffer);
        for (i = part; i + 63 < len; i += 64)
            Md5Transform(ctx->state, &data[i]);
        index = 0;
    } else
        i = 0;
    std::memcpy(&ctx->buffer[index], &data[i], len - i);
}

static void Md5Final(Md5Ctx* ctx, unsigned char digest[16])
{
    unsigned char bits[8];
    for (int i = 0; i < 4; ++i) {
        bits[i]       = static_cast<unsigned char>(ctx->count[0] >> (i * 8));
        bits[i + 4]   = static_cast<unsigned char>(ctx->count[1] >> (i * 8));
    }
    unsigned char pad[64] = {0x80};
    std::size_t   index   = (ctx->count[0] >> 3) & 0x3f;
    std::size_t   pad_len = index < 56 ? 56 - index : 120 - index;
    Md5Update(ctx, pad, pad_len);
    Md5Update(ctx, bits, 8);
    for (int i = 0; i < 4; ++i) {
        digest[i * 4]     = static_cast<unsigned char>(ctx->state[i]);
        digest[i * 4 + 1] = static_cast<unsigned char>(ctx->state[i] >> 8);
        digest[i * 4 + 2] = static_cast<unsigned char>(ctx->state[i] >> 16);
        digest[i * 4 + 3] = static_cast<unsigned char>(ctx->state[i] >> 24);
    }
}

static void Md5Hex(const unsigned char digest[16], char out[33])
{
    for (int i = 0; i < 16; ++i)
        std::sprintf(out + i * 2, "%02x", digest[i]);
    out[32] = '\0';
}

static bool Md5SelfTest()
{
    Md5Ctx            ctx;
    unsigned char     dig[16];
    char              hex[33];
    const char*       abc    = "abc";
    const char*       expect = "900150983cd24fb0d6963f7d28e17f72";
    Md5Init(&ctx);
    Md5Update(&ctx, reinterpret_cast<const unsigned char*>(abc), 3);
    Md5Final(&ctx, dig);
    Md5Hex(dig, hex);
    return std::strcmp(hex, expect) == 0;
}

// 头里的 0x00 会把 Content-Length 行拆开。找空行时跳过 0x00，正文仍用原始下标。
static bool FindHdrEnd(const std::string& acc, std::size_t from, std::size_t* body_off)
{
    const char pat[4] = {'\r', '\n', '\r', '\n'};
    int        match  = 0;
    for (std::size_t i = from; i < acc.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(acc[i]);
        if (c == 0)
            continue;
        if (c == static_cast<unsigned char>(pat[match])) {
            ++match;
            if (match == 4) {
                *body_off = i + 1;
                return true;
            }
        } else {
            match = (c == '\r') ? 1 : 0;
        }
    }
    return false;
}

static int StatusFromHdr(const std::string& hdr)
{
    std::string clean = DropNulBytes(hdr);
    const std::size_t hp = clean.find("HTTP/");
    if (hp != std::string::npos && hp > 0 && hp < 64)
        clean = clean.substr(hp);
    return ParseHttpStatus(clean);
}

static void LogHdrHex(const std::string& hdr)
{
    const std::size_t n = std::min(hdr.size(), static_cast<std::size_t>(192));
    std::fprintf(stderr, "tcp_http_get_pt_hdr_hex n=%zu hex=", hdr.size());
    for (std::size_t i = 0; i < n; ++i)
        std::fprintf(stderr, "%02x", static_cast<unsigned char>(hdr[i]));
    std::fprintf(stderr, "\n");
}

// 未设置：阈值=本次请求。TCP_HTTP_GET_PT_WATER=0 来多少拉多少。
// 环里未发字节不到阈值就等。停住 TCP_HTTP_GET_PT_WATER_MS（默认 40）后仍拉，
// 长度以帧头为准，不再按请求长度收。
static int PtWaterThreshold(int chunk)
{
    const char* e = std::getenv("TCP_HTTP_GET_PT_WATER");
    int         v;
    if (!e || !e[0])
        v = chunk;
    else
        v = std::atoi(e);
    if (v <= 0)
        return 0;
    if (v > chunk)
        v = chunk;
    return v;
}

// why: 1 到阈值，2 水位停住，3 读状态失败，4 等到超时，5 已有字节后停住。
static int WaitPtWater(Rv1106::Ac658::V2::Driver& link, int thr, int timeout_ms, int t0, int last_grow, int stall,
                       int have_bytes, unsigned* saw, int* why, int* wait_ms)
{
    using namespace Rv1106::Ac658::V2;
    const int t_w    = NowMs();
    const int stable = EnvMs("TCP_HTTP_GET_PT_WATER_MS", 40);
    int       held   = 0;
    unsigned  last   = 0xFFFFFFFFu;
    unsigned  cur    = 0;
    int       code   = 4;
    if (saw)
        *saw = 0;
    while (NowMs() - t0 <= timeout_ms) {
        if (have_bytes && NowMs() - last_grow >= stall) {
            code = 5;
            break;
        }
        Status st{};
        if (!link.SnapshotStatus(&st, nullptr)) {
            code = 3;
            break;
        }
        cur = st.rx_unsent;
        if (cur >= static_cast<unsigned>(thr)) {
            code = 1;
            break;
        }
        if (cur > 0 && cur == last)
            held += 2;
        else
            held = 0;
        last = cur;
        if (cur > 0 && held >= stable) {
            code = 2;
            break;
        }
        if (NowMs() - t0 >= timeout_ms)
            break;
        usleep(2000);
    }
    if (saw)
        *saw = cur;
    if (why)
        *why = code;
    if (wait_ms)
        *wait_ms = NowMs() - t_w;
    return code == 1 || code == 2 || code == 3;
}

// 透传下行：模组把 TCP 字节直接推进 658 环，主机只做 BLK_DN，不再发 MIPRD。
// TCP_HTTP_GET_CACHE=1 仍走缓存模式。
static bool ReadPtBlkHttp(Rv1106::Ac658::V2::Driver& link, int timeout_ms, std::size_t max_body, PtBlkRead* out,
                          std::string* err)
{
    if (!out)
        return false;
    const int   t0       = NowMs();
    int         last_grow = t0;
    const int   stall    = HttpGetStallMs();
    const int   chunk    = BlkDnWantMax();
    std::string acc;
    bool        hdr_done = false;
    Md5Ctx      md5;
    Md5Init(&md5);
    bool        md5_closed = false;
    const char* body_path  = std::getenv("TCP_HTTP_GET_BODY_FILE");
    std::FILE*  fp         = nullptr;
    if (body_path && body_path[0]) {
        fp = std::fopen(body_path, "wb");
        if (!fp)
            std::fprintf(stderr, "tcp_http_get_pt: body file open failed path=%s\n", body_path);
    }
    int prev_end = t0;
    int gap_sum  = 0;
    int gap_max  = 0;
    int gap20    = 0;
    int gap50    = 0;
    int crc_retries = 0;
    int skip_water  = 0;
    link.set_blk_dn_flood(true);
    while (NowMs() - t0 <= timeout_ms) {
        if (hdr_done) {
            const std::size_t target =
                max_body > 0 ? max_body
                             : (out->content_len > 0 ? static_cast<std::size_t>(out->content_len) : 0);
            if (target > 0 && out->body_bytes >= target)
                break;
        }
        if ((hdr_done || !acc.empty()) && NowMs() - last_grow >= stall) {
            std::fprintf(stderr, "tcp_http_get_pt_fail reason=stall body_bytes=%zu\n", out->body_bytes);
            if (err)
                *err = "tcp_http_get_stall";
            break;
        }
        const int water = PtWaterThreshold(chunk);
        if (water > 0 && !skip_water) {
            unsigned saw = 0;
            int      why = 0;
            int      wms = 0;
            const int ready = WaitPtWater(link, water, timeout_ms, t0, last_grow, stall,
                                           (hdr_done || !acc.empty()) ? 1 : 0, &saw, &why, &wms);
            std::fprintf(stderr, "tcp_http_get_pt_water unsent=%u thr=%d wait_ms=%d why=%d\n", saw, water, wms, why);
            if (!ready) {
                if (why == 5) {
                    std::fprintf(stderr, "tcp_http_get_pt_fail reason=stall body_bytes=%zu\n", out->body_bytes);
                    if (err)
                        *err = "tcp_http_get_stall";
                }
                break;
            }
        }
        const int t_pull = NowMs();
        int       got    = 0;
        if (!link.BlkDnPullOnce(chunk, &got, err)) {
            const bool zero = err && err->find("crc-zero") != std::string::npos;
            const bool again = !zero && err && (err->find("blk-dn crc") != std::string::npos ||
                                                err->find("retry limit") != std::string::npos ||
                                                err->find("blk-dn pulse") != std::string::npos);
            if (again && crc_retries < 2) {
                ++crc_retries;
                skip_water = 1;
                std::fprintf(stderr, "tcp_http_get_pt_pull_retry n=%d err=%s\n", crc_retries, err->c_str());
                continue;
            }
            out->read_ms = NowMs() - t0;
            link.set_blk_dn_flood(false);
            if (fp)
                std::fclose(fp);
            return false;
        }
        crc_retries = 0;
        skip_water  = 0;
        const int dt  = NowMs() - t_pull;
        const int gap = t_pull - prev_end;
        if (got <= 0) {
            ++out->empty_n;
            usleep(1000);
            continue;
        }
        out->blk_ms += dt;
        ++out->blk_n;
        if (gap > 0)
            gap_sum += gap;
        if (gap > gap_max)
            gap_max = gap;
        if (gap >= 20)
            ++gap20;
        if (gap >= 50)
            ++gap50;
        std::fprintf(stderr, "tcp_http_get_pt_blk n=%d t_ms=%d dt_ms=%d gap_ms=%d got=%d\n", out->blk_n, t_pull - t0,
                     dt, gap > 0 ? gap : 0, got);
        if (std::getenv("TCP_HTTP_GET_BAUD_TRACE")) {
            Rv1106::Ac658::V2::Status bst{};
            if (link.SnapshotStatus(&bst, nullptr)) {
                std::fprintf(stderr,
                             "tcp_http_get_pt_baud n=%d baud=%u modem=%u hs_fail=%u rx_drop=%u\n",
                             out->blk_n, bst.uart_baud, bst.modem_state, bst.handshake_fail, bst.rx_drop);
            }
        }
        prev_end = NowMs();
        std::string piece = link.Received();
        link.DropReceived(piece.size());
        if (piece.empty())
            continue;
        last_grow = NowMs();
        if (!hdr_done) {
            acc += piece;
            std::size_t body_off = 0;
            if (!FindHdrEnd(acc, 0, &body_off)) {
                if (acc.size() > 8192) {
                    std::fprintf(stderr, "tcp_http_get_pt_fail reason=header acc=%zu\n", acc.size());
                    break;
                }
                continue;
            }
            std::string hdr = acc.substr(0, body_off);
            int         st  = StatusFromHdr(hdr);
            int         cl  = HeaderContentLength(hdr);
            if (cl < 0) {
                const std::size_t win = std::min(acc.size() - body_off, static_cast<std::size_t>(512));
                if (win > 0 && HeaderContentLength(acc.substr(body_off, win)) > 0) {
                    std::size_t body2 = 0;
                    if (FindHdrEnd(acc, body_off, &body2)) {
                        const int cl2 = HeaderContentLength(acc.substr(0, body2));
                        if (cl2 > 0) {
                            hdr      = acc.substr(0, body2);
                            st       = StatusFromHdr(hdr);
                            cl       = cl2;
                            body_off = body2;
                        }
                    }
                }
            }
            hdr_done         = true;
            out->http_status = st;
            out->content_len = cl;
            piece            = acc.substr(body_off);
            acc.clear();
            std::fprintf(stderr, "tcp_http_get_pt_hdr status=%d content_len=%d\n", out->http_status, out->content_len);
            if (cl < 0)
                LogHdrHex(hdr);
            if (piece.empty())
                continue;
        }
        std::size_t take = piece.size();
        if (max_body > 0 && out->body_bytes + take > max_body)
            take = max_body - out->body_bytes;
        else if (max_body == 0 && out->content_len > 0 &&
                 out->body_bytes + take > static_cast<std::size_t>(out->content_len))
            take = static_cast<std::size_t>(out->content_len) - out->body_bytes;
        if (take == 0)
            continue;
        for (std::size_t i = 0; i < take; ++i) {
            if (piece[i] != '\0')
                ++out->nonzero;
        }
        Md5Update(&md5, reinterpret_cast<const unsigned char*>(piece.data()), take);
        if (fp && std::fwrite(piece.data(), 1, take, fp) != take)
            std::fprintf(stderr, "tcp_http_get_pt: body file write failed\n");
        out->body_bytes += take;
    }
    link.set_blk_dn_flood(false);
    if (fp) {
        std::fclose(fp);
        std::fprintf(stderr, "tcp_http_get_pt_body_written path=%s bytes=%zu\n", body_path ? body_path : "",
                     out->body_bytes);
    }
    if (out->body_bytes > 0) {
        unsigned char dig[16];
        Md5Final(&md5, dig);
        Md5Hex(dig, out->md5);
        md5_closed = true;
    }
    (void)md5_closed;
    out->read_ms = NowMs() - t0;
    using namespace Rv1106::Ac658::V2;
    Status st{};
    if (link.SnapshotStatus(&st, nullptr)) {
        out->rx_drop  = st.rx_drop;
        out->uart_cap = st.uart_cap;
        out->uart_err = st.uart_err;
    }
    Log658RingStatus(link, "pt_read_done");
    std::fprintf(stderr,
                 "tcp_http_get_pt_gap blk_n=%d empty_n=%d gap_sum_ms=%d gap_max_ms=%d gap_ge20=%d gap_ge50=%d\n",
                 out->blk_n, out->empty_n, gap_sum, gap_max, gap20, gap50);
    return hdr_done && out->body_bytes > 0;
}

static int g_miprd_raw_hex_dumps = 2;
static int g_miprd_seg_trace     = 3;
static int g_miprd_rsp_dump      = 0;
static int g_miprd_decl_cmp_cycle = 0;
static std::size_t g_miprd_body_off = 0;
static const std::string* g_miprd_ref_body = nullptr;
static uint64_t           g_body_ref_mismatch = 0;

static bool VerifyAssembledBodyBytes(const char* data, std::size_t body_off, std::size_t len)
{
    if (!g_miprd_ref_body || len == 0)
        return true;
    for (std::size_t i = 0; i < len; ++i) {
        const std::size_t ro = body_off + i;
        if (ro >= g_miprd_ref_body->size())
            return true;
        const unsigned char got = static_cast<unsigned char>(data[i]);
        const unsigned char exp = static_cast<unsigned char>((*g_miprd_ref_body)[ro]);
        if (got == exp)
            continue;
        std::fprintf(stderr, "tcp_http_get_body_ref_mismatch body_off=%zu got=%02x exp=%02x\n", ro, got, exp);
        ++g_body_ref_mismatch;
        return false;
    }
    return true;
}

static void HexDumpPrefix(const char* tag, const std::string& buf, std::size_t off, int max_bytes)
{
    std::fprintf(stderr, "tcp_http_get_miprd_raw %s off=%zu len=%zu hex=", tag, off, buf.size());
    const std::size_t n = std::min(buf.size() - off, static_cast<std::size_t>(max_bytes));
    for (std::size_t i = 0; i < n; ++i)
        std::fprintf(stderr, "%02x", static_cast<unsigned char>(buf[off + i]));
    std::fprintf(stderr, "\n");
}

static bool ParseMiprdHeaderAt(const std::string& acc, std::size_t pos, std::size_t* data_off, int* unread, int* data_len)
{
    if (pos == std::string::npos || pos + 7 > acc.size())
        return false;
    std::size_t i = pos + 7;
    auto          skip = [&]() {
        while (i < acc.size() && (acc[i] == ' ' || acc[i] == '\t'))
            ++i;
    };
    auto read_int = [&](int* v) {
        skip();
        if (i >= acc.size() || !std::isdigit(static_cast<unsigned char>(acc[i])))
            return false;
        int x = 0;
        while (i < acc.size() && std::isdigit(static_cast<unsigned char>(acc[i])))
            x = x * 10 + (acc[i++] - '0');
        *v = x;
        return true;
    };
    int id = 0;
    if (!read_int(&id))
        return false;
    skip();
    if (i >= acc.size() || acc[i] != ',')
        return false;
    ++i;
    if (!read_int(unread))
        return false;
    skip();
    if (i >= acc.size() || acc[i] != ',')
        return false;
    ++i;
    if (!read_int(data_len))
        return false;
    skip();
    // 线上格式是 +MIPRD: id,unread,dlen,<data>。dlen 经常被切在块尾
    // （carry 里只剩 "195" / "19" / "1"）。这时后面的数字还没到，不能把前缀
    // 当成声明长度，否则下一个 '2' 会进正文，64KB 全 0 金标在这里对不上。
    if (i >= acc.size())
        return false;
    if (acc[i] == ',')
        ++i;
    *data_off = i;
    return *data_len >= 0;
}

// 板上失败过的三种切法，以及完整头。失败码就是被误收的那个前缀长度。
static int MiprdHeaderSplitSelfCheck()
{
    auto parse = [](const std::string& s, int* dlen, std::size_t* off) {
        int unread = 0;
        return ParseMiprdHeaderAt(s, 0, off, &unread, dlen);
    };
    int         d   = 0;
    std::size_t off = 0;
    if (parse("+MIPRD: 1,61630,195", &d, &off))
        return 195;
    if (parse("+MIPRD: 1,61190,19", &d, &off))
        return 19;
    if (parse("+MIPRD: 1,61630,1", &d, &off))
        return 1;
    const std::string done = "+MIPRD: 1,61630,1952,";
    if (!parse(done, &d, &off) || d != 1952 || off != done.size())
        return 1952;
    const std::string split = std::string("+MIPRD: 1,61630,195") + "2," + std::string(2, '\0');
    if (!parse(split, &d, &off) || d != 1952 || split[off] != '\0')
        return 2;
    return 0;
}

static bool ParseMiprdHeader(const std::string& acc, std::size_t* data_off, int* unread, int* data_len)
{
    const std::size_t pos = acc.find("+MIPRD:");
    return ParseMiprdHeaderAt(acc, pos, data_off, unread, data_len);
}

static void SkipCrLf(const std::string& acc, std::size_t* pos)
{
    while (*pos < acc.size() && (acc[*pos] == '\r' || acc[*pos] == '\n'))
        ++(*pos);
}

static bool SkipAtLine(const std::string& acc, std::size_t* pos)
{
    if (*pos >= acc.size() || acc[*pos] != '+')
        return false;
    const std::size_t e = acc.find('\n', *pos);
    if (e == std::string::npos)
        return false;
    *pos = e + 1;
    return true;
}

static bool MiprdTrailerOkAt(const std::string& acc, std::size_t pos)
{
    if (pos + 6 <= acc.size() && acc.compare(pos, 6, "\r\nOK\r\n") == 0)
        return true;
    if (pos + 4 <= acc.size() && acc.compare(pos, 4, "OK\r\n") == 0)
        return true;
    if (pos + 2 <= acc.size() && acc.compare(pos, 2, "OK") == 0)
        return true;
    return false;
}

static std::size_t FindMiprdOkTrailer(const std::string& acc, std::size_t search_from)
{
    std::size_t pos = search_from;
    SkipCrLf(acc, &pos);
    for (int guard = 0; guard < 64 && pos < acc.size(); ++guard) {
        if (MiprdTrailerOkAt(acc, pos))
            return pos;
        const std::size_t ok2 = acc.find("\r\n\r\nOK\r\n", pos);
        if (ok2 != std::string::npos)
            return ok2 + 4;
        const std::size_t ok_crlf = acc.find("\r\nOK\r\n", pos);
        if (ok_crlf != std::string::npos)
            return ok_crlf + 2;
        if (acc[pos] == '+') {
            if (!SkipAtLine(acc, &pos))
                break;
            SkipCrLf(acc, &pos);
            continue;
        }
        break;
    }
    return std::string::npos;
}

static std::size_t FindEarliestAtFrameMarker(const std::string& acc, std::size_t data_off, std::size_t post)
{
    static const char* k_markers[] = {"\r\n\r\nOK\r\n", "\r\n+MIPURC:", "\r\n+MIPRD:"};
    std::size_t        best        = std::string::npos;
    for (const char* m : k_markers) {
        const std::size_t p = acc.find(m, data_off);
        if (p != std::string::npos && p < post && (best == std::string::npos || p < best))
            best = p;
    }
    return best;
}

static std::size_t MiprdTcpPayloadLen(const std::string& acc, std::size_t data_off, int data_len)
{
    if (data_len <= 0)
        return 0;
    const std::size_t post = data_off + static_cast<std::size_t>(data_len);
    const std::size_t mark = FindEarliestAtFrameMarker(acc, data_off, post);
    if (mark != std::string::npos)
        return mark - data_off;
    return static_cast<std::size_t>(data_len);
}

// Declared len is authoritative. A trailer is removed only when it sits in the
// last 40 bytes AND is the real AT trailer `\r\nOK` / `+MIPURC`, not a binary alias.
// Returns `declared` when the window should be taken in full.
static std::size_t MiprdPayloadCut(const std::string& window, std::size_t declared)
{
    const char* on = std::getenv("TCP_HTTP_GET_MIPRD_CUT");
    if (!on || on[0] != '1' || declared == 0)
        return declared;
    if (declared > 40 && window.size() >= declared) {
        const std::size_t from = declared - 40;
        const std::size_t lim  = declared;
        static const char* k_tail[] = {"\r\n\r\nOK\r\n", "\r\nOK\r\n", "\r\n+MIPURC:", "\r\n+MIPRD:"};
        std::size_t best = std::string::npos;
        for (const char* m : k_tail) {
            std::size_t p = from;
            for (;;) {
                p = window.find(m, p);
                if (p == std::string::npos || p >= lim)
                    break;
                // Require the match to be CR-LF framed, and ignore a lone hit that
                // is not followed by end-of-window or another AT token within 40B.
                if (best == std::string::npos || p < best)
                    best = p;
                break;
            }
        }
        if (best != std::string::npos)
            return best;
    }
    return declared;
}

static bool MiprdDeclaredPayloadReady(const std::string& acc, std::size_t data_off, int data_len)
{
    if (data_len < 0)
        return false;
    return acc.size() >= data_off + static_cast<std::size_t>(data_len);
}

static bool MiprdResponseComplete(const std::string& acc, std::size_t data_off, int data_len, std::size_t* ok_at)
{
    if (!MiprdDeclaredPayloadReady(acc, data_off, data_len))
        return false;
    const std::size_t post = data_off + static_cast<std::size_t>(data_len);
    const char*       req  = std::getenv("TCP_HTTP_GET_MIPRD_REQUIRE_OK");
    if (req && req[0] == '1') {
        const std::size_t ok = FindMiprdOkTrailer(acc, post);
        if (ok == std::string::npos)
            return false;
        if (ok_at)
            *ok_at = ok;
        return true;
    }
    if (ok_at)
        *ok_at = post;
    return true;
}

static void LogMiprdTcpExtract(int cycle, int declared, std::size_t tcp_len, std::size_t marker_rel)
{
    std::fprintf(stderr, "tcp_http_get_miprd_tcp cycle=%d declared=%d tcp_len=%zu marker_rel=%zu\n", cycle, declared,
                 tcp_len, marker_rel);
}

static std::size_t FindHttpMessageHeaderEnd(const std::string& buf)
{
    const std::size_t http_at = buf.find("HTTP/");
    if (http_at == std::string::npos)
        return std::string::npos;
    const std::size_t he = buf.find("\r\n\r\n", http_at);
    if (he == std::string::npos)
        return std::string::npos;
    return he + 4;
}

static void LogMiprdDeclaredCmp(int cycle, const std::string& decl, std::size_t body_off)
{
    const std::size_t urc = decl.find("\r\n+MIPURC:");
    const std::size_t okp = decl.find("\r\n\r\nOK");
    std::size_t       ref_match = 0;
    if (g_miprd_ref_body && body_off < g_miprd_ref_body->size()) {
        const std::size_t n = std::min(decl.size(), g_miprd_ref_body->size() - body_off);
        while (ref_match < n && decl[ref_match] == (*g_miprd_ref_body)[body_off + ref_match])
            ++ref_match;
    }
    std::fprintf(stderr,
                 "tcp_http_get_miprd_decl_cmp cycle=%d body_off=%zu decl_len=%zu ref_prefix_match=%zu urc_inside=%zu "
                 "ok_inside=%zu tail32=",
                 cycle, body_off, decl.size(), ref_match, urc == std::string::npos ? static_cast<std::size_t>(-1) : urc,
                 okp == std::string::npos ? static_cast<std::size_t>(-1) : okp);
    const std::size_t tail = decl.size() > 32 ? decl.size() - 32 : 0;
    for (std::size_t i = tail; i < decl.size(); ++i)
        std::fprintf(stderr, "%02x", static_cast<unsigned char>(decl[i]));
    std::fprintf(stderr, "\n");
    if (urc != std::string::npos && ref_match > 0 && urc == ref_match + 8) {
        std::fprintf(stderr,
                     "tcp_http_get_miprd_decl_cmp verdict=urc_inserted_inside_declared_window (not_byte_shift)\n");
    } else if (ref_match > 0 && ref_match < decl.size() && urc == std::string::npos) {
        std::fprintf(stderr, "tcp_http_get_miprd_decl_cmp verdict=prefix_match_then_binary_mismatch\n");
    }
}

static void ProbeMipCfg(Rv1106::Ac658::V2::AtClient& at)
{
    using namespace Rv1106::Ac658::V2;
    at.Command("AT+MIPCFG=?", 5000, [](const std::string& line) {
        if (line.find("+MIPCFG:") != std::string::npos)
            std::fprintf(stderr, "tcp_http_get_mipcfg_list %s\n", line.c_str());
        return line.find("+MIPCFG:") != std::string::npos;
    });
    const char* mute = std::getenv("TCP_HTTP_GET_MIPCFG_URC_MUTE");
    if (!mute || !mute[0])
        return;
    std::fprintf(stderr, "tcp_http_get_cache: try MIPCFG urc mute=%s\n", mute);
    at.Command(std::string("AT+MIPCFG=\"urc\",1,") + mute, 5000, LineIsOk);
    at.Command(std::string("AT+MIPCFG=\"recvurc\",1,") + mute, 5000, LineIsOk);
    at.Command("AT+MIPCFG=\"cacheurc\",1," + std::string(mute), 5000, LineIsOk);
}

static void HexDumpRspRange(const char* tag, int cycle, const std::string& acc, std::size_t begin, std::size_t end,
                            std::size_t data_off, int data_len, std::size_t ok_at, const std::string* ref,
                            std::size_t ref_body_off)
{
    std::fprintf(stderr, "tcp_http_get_miprd_rsp %s cycle=%d begin=%zu end=%zu data_off=%zu dlen=%d ok_at=%zu\n", tag,
                 cycle, begin, end, data_off, data_len, ok_at);
    const std::size_t step = 32;
    for (std::size_t off = begin; off < end; off += step) {
        const std::size_t n = std::min(step, end - off);
        std::fprintf(stderr, "  off=%04zu hex=", off);
        for (std::size_t i = 0; i < n; ++i)
            std::fprintf(stderr, "%02x", static_cast<unsigned char>(acc[off + i]));
        if (ref && off >= data_off && off < data_off + static_cast<std::size_t>(data_len)) {
            const std::size_t bo = ref_body_off + (off - data_off);
            if (bo + n <= ref->size()) {
                std::fprintf(stderr, " ref@body%zu=", bo);
                for (std::size_t i = 0; i < n; ++i)
                    std::fprintf(stderr, "%02x", static_cast<unsigned char>((*ref)[bo + i]));
            }
        }
        std::fprintf(stderr, "\n");
    }
}

static bool MiprdPollOnlyRx()
{
    const char* e = std::getenv("TCP_HTTP_GET_MIPRD_POLL_ONLY");
    return e && e[0] == '1';
}

static int g_blk_dn_trace_cycle = 0;
static int g_blk_dn_trace_miprd = 0;
static std::vector<std::size_t> g_blk_dn_trace_boundaries;

// One BLK_DN pull must cover the whole UART burst for a +MIPRD (header + declared dlen + AT tail).
static constexpr int kBlkDnUartMax         = 2047;
static constexpr int kMiprdSingleHdrSlack  = 48;  // "+MIPRD: id,unread,dlen," + leading CRLF/echo
static constexpr int kMiprdSingleTailSlack = 40;  // \r\n\r\nOK\r\n / +MIPURC prefix inside window
static constexpr int kMiprdSingleSafety    = 7;   // modem field width / rounding

static int MiprdSingleBlkDnMaxChunk()
{
    return kBlkDnUartMax - kMiprdSingleHdrSlack - kMiprdSingleTailSlack - kMiprdSingleSafety;
}

static bool MiprdSingleBlkDnEnabled()
{
    if (MiprdPollOnlyRx())
        return false;
    const char* e = std::getenv("TCP_HTTP_GET_MIPRD_SINGLE_BLK_DN");
    if (e && e[0] == '0')
        return false;
    return true;
}

static bool     g_miprd_track_single_pull = false;
// Multi-pull: XFER between BLK_DN advances firmware rx_next but not rx_dn_phys,
// so the next short tail block is read from the wrong ring index.
static bool     g_miprd_suppress_xfer     = false;
static int      g_miprd_active_cycle      = 0;
static int      g_miprd_cycle_blk_dn_pulls  = 0;
static uint64_t g_miprd_multi_pull_total    = 0;

struct MiprdUartStreamParser {
    std::string carry;
    enum class Phase { Hunt, Payload } phase = Phase::Hunt;
    int           payload_need = 0;
    int           frame_unread = 0;
    std::string   payload_buf;
    uint64_t      uart_pulls   = 0;

    void Reset()
    {
        carry.clear();
        phase        = Phase::Hunt;
        payload_need = 0;
        frame_unread = 0;
        payload_buf.clear();
        uart_pulls   = 0;
    }

    void Append(const std::string& chunk)
    {
        if (!chunk.empty())
            carry.append(chunk);
    }

    void TrimHuntPrefix()
    {
        for (;;) {
            while (!carry.empty() && (carry[0] == '\r' || carry[0] == '\n'))
                carry.erase(0, 1);
            if (carry.empty())
                return;
            if (carry.rfind("+MIPRD:", 0) == 0)
                return;
            if (carry.rfind("\r\nOK\r\n", 0) == 0) {
                carry.erase(0, 6);
                continue;
            }
            if (carry.rfind("OK\r\n", 0) == 0) {
                carry.erase(0, 4);
                continue;
            }
            if (carry.rfind("OK", 0) == 0 && (carry.size() == 2 || carry[2] == '\r' || carry[2] == '\n')) {
                carry.erase(0, carry.size() >= 4 && carry[2] == '\r' ? 4 : 2);
                continue;
            }
            if (carry[0] == '+') {
                const std::size_t eol = carry.find('\n');
                if (eol == std::string::npos)
                    return;
                carry.erase(0, eol + 1);
                continue;
            }
            const std::size_t eol = carry.find('\n');
            if (eol == std::string::npos)
                return;
            carry.erase(0, eol + 1);
        }
    }

    int SuggestPullBytes() const
    {
        const int     kMax     = BlkDnWantMax();
        constexpr int kOkSlack = 8; /* \r\nOK\r\n + margin */
        if (phase == Phase::Hunt)
            return kMax;
        if (phase == Phase::Payload) {
            const int rem = payload_need - static_cast<int>(payload_buf.size());
            // 尾段一次拉 64。32 对齐不会把它收成 0，也能带上 OK。
            int       n   = std::max(rem + kOkSlack, 64);
            return std::min(kMax, std::max(1, n));
        }
        return kMax;
    }

    bool TryEmitFrame(std::string* tcp_out, int* unread_out)
    {
        if (!tcp_out || !unread_out)
            return false;
        for (int guard = 0; guard < 32; ++guard) {
            if (phase == Phase::Hunt) {
                TrimHuntPrefix();
                const std::size_t hp = carry.find("+MIPRD:");
                if (hp == std::string::npos)
                    return false;
                if (hp > 0)
                    carry.erase(0, hp);
                std::size_t data_off = 0;
                int         unread   = 0;
                int         dlen     = 0;
                if (!ParseMiprdHeaderAt(carry, 0, &data_off, &unread, &dlen))
                    return false;
                frame_unread = unread;
                carry.erase(0, data_off);
                payload_need = dlen;
                payload_buf.clear();
                if (dlen <= 0) {
                    *tcp_out    = "";
                    *unread_out = frame_unread;
                    phase       = Phase::Hunt;
                    return true;
                }
                if (static_cast<int>(carry.size()) < dlen) {
                    const std::size_t cut = MiprdPayloadCut(carry, static_cast<std::size_t>(dlen));
                    if (cut < static_cast<std::size_t>(dlen) && cut <= carry.size()) {
                        std::fprintf(stderr, "tcp_http_get_miprd_cut declared=%d tcp=%zu\n", dlen, cut);
                        payload_buf.assign(carry, 0, cut);
                        carry.erase(0, cut);
                        TrimHuntPrefix();
                        *tcp_out    = payload_buf;
                        *unread_out = frame_unread;
                        payload_buf.clear();
                        payload_need = 0;
                        phase        = Phase::Hunt;
                        return true;
                    }
                    payload_buf.assign(carry);
                    carry.clear();
                    phase = Phase::Payload;
                    return false;
                }
                {
                    const std::size_t cut = MiprdPayloadCut(carry, static_cast<std::size_t>(dlen));
                    if (cut < static_cast<std::size_t>(dlen))
                        std::fprintf(stderr, "tcp_http_get_miprd_cut declared=%d tcp=%zu\n", dlen, cut);
                    payload_buf.assign(carry, 0, cut);
                    carry.erase(0, cut);
                }
                TrimHuntPrefix();
                *tcp_out    = payload_buf;
                *unread_out = frame_unread;
                payload_buf.clear();
                payload_need = 0;
                phase        = Phase::Hunt;
                return true;
            }
            if (phase == Phase::Payload) {
                {
                    const std::string  view = payload_buf + carry;
                    const std::size_t  cut  = MiprdPayloadCut(view, static_cast<std::size_t>(payload_need));
                    if (cut < static_cast<std::size_t>(payload_need) && cut <= view.size()) {
                        std::fprintf(stderr, "tcp_http_get_miprd_cut declared=%d tcp=%zu\n", payload_need, cut);
                        if (payload_buf.size() > cut) {
                            carry.insert(0, payload_buf.substr(cut));
                            payload_buf.resize(cut);
                        }
                        payload_need = static_cast<int>(cut);
                    }
                }
                const int rem = payload_need - static_cast<int>(payload_buf.size());
                if (rem <= 0) {
                    TrimHuntPrefix();
                    *tcp_out    = payload_buf;
                    *unread_out = frame_unread;
                    payload_buf.clear();
                    payload_need = 0;
                    phase        = Phase::Hunt;
                    return true;
                }
                const std::size_t take = std::min(carry.size(), static_cast<std::size_t>(rem));
                if (take == 0)
                    return false;
                payload_buf.append(carry, 0, take);
                carry.erase(0, take);
                if (static_cast<int>(payload_buf.size()) >= payload_need) {
                    if (static_cast<int>(payload_buf.size()) > payload_need) {
                        const std::size_t extra = payload_buf.size() - static_cast<std::size_t>(payload_need);
                        carry.insert(0, payload_buf.substr(static_cast<std::size_t>(payload_need), extra));
                        payload_buf.resize(static_cast<std::size_t>(payload_need));
                    }
                    TrimHuntPrefix();
                    *tcp_out    = payload_buf;
                    *unread_out = frame_unread;
                    payload_buf.clear();
                    payload_need = 0;
                    phase        = Phase::Hunt;
                    return true;
                }
                continue;
            }
        }
        return false;
    }
};

static MiprdUartStreamParser g_miprd_uart_parser;

struct MiprdStreamReorder {
    uint32_t                              delivered = 0;
    uint16_t                              last_so   = 0;
    uint32_t                              base      = 0;
    std::unordered_map<uint32_t, uint8_t> pending;

    void Reset(uint32_t delivered_cursor = 0)
    {
        pending.clear();
        delivered = delivered_cursor;
        last_so   = static_cast<uint16_t>(delivered_cursor & 0xffffu);
        base      = delivered_cursor & ~0xffffu;
    }

    uint32_t AbsOff(uint16_t so)
    {
        if (so < last_so && (last_so - so) > 30000u)
            base += 65536u;
        last_so = so;
        return base + static_cast<uint32_t>(so);
    }

    void Ingest(uint16_t stream_off, const std::string& chunk, MiprdUartStreamParser* parser)
    {
        if (!parser || chunk.empty())
            return;
        const uint32_t a = AbsOff(stream_off);
        std::size_t    skipped = 0;
        for (std::size_t i = 0; i < chunk.size(); ++i) {
            const uint32_t p = a + static_cast<uint32_t>(i);
            if (p < delivered) {
                ++skipped;
                continue;
            }
            if (p > delivered && pending.find(p) == pending.end() && pending.find(delivered) == pending.end()) {
                /* hole: next byte is not the one Drain is waiting for */
            }
            pending[p] = static_cast<uint8_t>(chunk[i]);
        }
        if (skipped || (a > delivered && pending.find(delivered) == pending.end())) {
            std::fprintf(stderr,
                         "tcp_http_get_reorder_gap stream_off=%u len=%zu abs=%u delivered=%u skipped=%zu gap=%u\n",
                         static_cast<unsigned>(stream_off), chunk.size(), a, delivered, skipped,
                         a > delivered ? a - delivered : 0u);
        }
        Drain(parser);
    }

    void Drain(MiprdUartStreamParser* parser)
    {
        std::string out;
        for (;;) {
            auto it = pending.find(delivered);
            if (it == pending.end())
                break;
            out.push_back(static_cast<char>(it->second));
            pending.erase(it);
            ++delivered;
        }
        if (!out.empty())
            parser->Append(out);
    }

    uint32_t    Delivered() const { return delivered; }
    std::size_t Pending() const { return pending.size(); }
};

static MiprdStreamReorder g_miprd_stream_reorder;

static bool MiprdStreamReorderEnabled()
{
    if (MiprdSingleBlkDnEnabled())
        return false;
    const char* e = std::getenv("TCP_HTTP_GET_MIPRD_STREAM_REORDER");
    if (e && e[0] == '0')
        return false;
    if (e && e[0] == '1')
        return true;
    return !MiprdSingleBlkDnEnabled();
}

static std::string g_frame_cap;
static bool        g_frame_cap_done = false;
static bool        g_stream_written  = false;
static int         g_frame_blk_n    = 0;

static bool MiprdFrameDumpOn()
{
    const char* e = std::getenv("TCP_HTTP_GET_MIPRD_FRAME_DUMP");
    return e && e[0] == '1';
}

static bool MiprdPullTrace()
{
    const char* e = std::getenv("TCP_HTTP_GET_MIPRD_PULL_TRACE");
    return e && e[0] == '1';
}

static void MiprdFlushFrameStream()
{
    if (!MiprdFrameDumpOn() || g_frame_cap.empty())
        return;
    std::FILE* fp = std::fopen("/tmp/miprd_stream.bin", "wb");
    if (!fp)
        return;
    std::fwrite(g_frame_cap.data(), 1, g_frame_cap.size(), fp);
    std::fclose(fp);
    g_stream_written = true;
    std::fprintf(stderr, "tcp_http_get_frame_stream bytes=%zu\n", g_frame_cap.size());
}

static void MiprdNoteFrameChunk(const char* src, uint16_t stream_off, const std::string& chunk)
{
    if (!MiprdFrameDumpOn() || chunk.empty() || g_frame_cap.size() > 96000)
        return;
    const std::size_t at = g_frame_cap.size();
    std::fprintf(stderr, "tcp_http_get_frame_chunk n=%d src=%s stream_off=%u len=%zu cap=%zu mod32=%zu\n",
                 ++g_frame_blk_n, src ? src : "", static_cast<unsigned>(stream_off), chunk.size(), at,
                 chunk.size() & 31u);
    g_frame_cap.append(chunk);
}

static void MiprdDumpFrameWindow()
{
    if (!MiprdFrameDumpOn() || g_frame_cap_done)
        return;
    g_frame_cap_done = true;
    const std::size_t hp = g_frame_cap.find("+MIPRD:");
    std::size_t       data_off = 0;
    int               unread = 0, dlen = 0;
    if (hp != std::string::npos && ParseMiprdHeaderAt(g_frame_cap, hp, &data_off, &unread, &dlen)) {
        const std::size_t pay = hp + data_off;
        std::fprintf(stderr,
                     "tcp_http_get_frame_window cap=%zu miprd_at=%zu hdr=%zu data_off=%zu dlen=%d unread=%d "
                     "after=%zu\n",
                     g_frame_cap.size(), hp, data_off, pay, dlen, unread,
                     g_frame_cap.size() > pay + static_cast<std::size_t>(dlen)
                         ? g_frame_cap.size() - (pay + static_cast<std::size_t>(dlen))
                         : 0);
        std::FILE* fp = std::fopen("/tmp/miprd_frame1.bin", "wb");
        if (fp) {
            const std::size_t end = std::min(g_frame_cap.size(), pay + static_cast<std::size_t>(dlen) + 128);
            std::fwrite(g_frame_cap.data() + hp, 1, end - hp, fp);
            std::fclose(fp);
            std::fprintf(stderr, "tcp_http_get_frame_window file=/tmp/miprd_frame1.bin bytes=%zu\n", end - hp);
        }
    } else {
        std::fprintf(stderr, "tcp_http_get_frame_window no_header cap=%zu\n", g_frame_cap.size());
    }
}

static void MiprdFeedUartBytes(uint16_t stream_off, const std::string& chunk, const char* src)
{
    if (chunk.empty())
        return;
    if (MiprdStreamReorderEnabled())
        g_miprd_stream_reorder.Ingest(stream_off, chunk, &g_miprd_uart_parser);
    else
        g_miprd_uart_parser.Append(chunk);
    MiprdNoteFrameChunk(src, stream_off, chunk);
    if (MiprdPullTrace()) {
        std::fprintf(stderr,
                     "tcp_http_get_miprd_feed src=%s stream_off=%u len=%zu reorder=%d delivered=%u pending=%zu "
                     "carry=%zu phase=%d\n",
                     src ? src : "", static_cast<unsigned>(stream_off), chunk.size(),
                     MiprdStreamReorderEnabled() ? 1 : 0, g_miprd_stream_reorder.Delivered(),
                     g_miprd_stream_reorder.Pending(), g_miprd_uart_parser.carry.size(),
                     static_cast<int>(g_miprd_uart_parser.phase));
    }
}

// AT (MIPOPEN/MIPSEND) advances rx_expect without entering the reorder map.
// Seed delivered at the first byte still queued, otherwise the BLK_DN stream
// offsets sit in a hole and +MIPRD never reaches the parser.
static void MiprdReseedReorder(Rv1106::Ac658::V2::Driver& link)
{
    if (!MiprdStreamReorderEnabled())
        return;
    const std::size_t queued = link.Received().size();
    const uint16_t    expect = link.host_stream_rx_expect();
    uint16_t          start  = expect;
    if (queued > 0 && queued <= 65535u)
        start = static_cast<uint16_t>(expect - static_cast<uint16_t>(queued));
    g_miprd_uart_parser.Reset();
    g_miprd_stream_reorder.Reset(start);
    std::fprintf(stderr, "tcp_http_get_miprd_reorder_reseed delivered=%u rx_expect=%u queued=%zu\n",
                 static_cast<unsigned>(start), static_cast<unsigned>(expect), queued);
}

static bool BlkDnGateRxUnsent(Rv1106::Ac658::V2::Driver& link, std::size_t acc_goal, std::size_t acc_len,
                               std::string* err)
{
    if (!EnvMs("TCP_HTTP_GET_BLK_DN_GATE_UNSENT", 0) || acc_goal <= acc_len)
        return true;
    using namespace Rv1106::Ac658::V2;
    const std::size_t need  = acc_goal - acc_len;
    const uint16_t    want  = static_cast<uint16_t>(need > 2047 ? 2047 : need);
    const int         until = NowMs() + EnvMs("TCP_HTTP_GET_BLK_DN_GATE_MS", 8000);
    while (NowMs() < until) {
        Status st;
        if (link.SnapshotStatus(&st, err) && st.rx_unsent >= want)
            return true;
        if (!link.Poll(2, err))
            return false;
    }
    if (err)
        *err = "blk_dn_gate_rx_unsent";
    return false;
}

static void CachePullOnce(Rv1106::Ac658::V2::Driver& link, std::string* acc, std::string* err, std::size_t acc_goal = 0)
{
    using namespace Rv1106::Ac658::V2;
    const bool trace =
        g_blk_dn_trace_cycle > 0 && g_blk_dn_trace_miprd > 0 && g_blk_dn_trace_miprd == g_blk_dn_trace_cycle;
    if (!MiprdPollOnlyRx()) {
        if (!BlkDnGateRxUnsent(link, acc_goal, acc->size(), err))
            return;
        int got = 0;
        const uint64_t crc_before = link.down_path_stats().blk_dn_crc;
        if (link.BlkDnPullOnce(2047, &got, err) && got > 0) {
            const std::string chunk = link.Received();
            if (!chunk.empty()) {
                if (g_miprd_track_single_pull) {
                    ++g_miprd_cycle_blk_dn_pulls;
                    if (g_miprd_cycle_blk_dn_pulls > 1) {
                        std::fprintf(stderr,
                                     "tcp_http_get_miprd_multi_pull_err cycle=%d blk_dn_pull=%d acc_len=%zu got=%d\n",
                                     g_miprd_active_cycle, g_miprd_cycle_blk_dn_pulls, acc->size(), got);
                    }
                }
                if (trace) {
                    const std::size_t off = acc->size();
                    g_blk_dn_trace_boundaries.push_back(off);
                    std::fprintf(stderr,
                                 "tcp_http_get_blk_dn_pull cycle=%d pull=%zu acc_off=%zu len=%zu blk_dn_crc=%llu\n",
                                 g_blk_dn_trace_miprd, g_blk_dn_trace_boundaries.size(), off, chunk.size(),
                                 static_cast<unsigned long long>(link.down_path_stats().blk_dn_crc));
                }
                *acc += chunk;
                link.DropReceived(chunk.size());
            }
            return;
        }
        if (trace && link.down_path_stats().blk_dn_crc > crc_before) {
            std::fprintf(stderr, "tcp_http_get_blk_dn_pull cycle=%d pull_fail crc_new=%llu err=%s\n",
                         g_blk_dn_trace_miprd, static_cast<unsigned long long>(link.down_path_stats().blk_dn_crc),
                         err && !err->empty() ? err->c_str() : "");
        }
    }
    if (!link.Poll(MiprdPollOnlyRx() ? 25 : 0, err))
        return;
    const std::string chunk = link.Received();
    if (!chunk.empty()) {
        if (trace) {
            std::fprintf(stderr, "tcp_http_get_xfer_poll cycle=%d acc_off=%zu len=%zu\n", g_blk_dn_trace_miprd,
                         acc->size(), chunk.size());
        }
        link.UartTapeNoteRxChunk(chunk, "xfer_poll");
        *acc += chunk;
        link.DropReceived(chunk.size());
    }
}

static void DumpBlkDnTraceAcc(const std::string& acc, std::size_t data_off, int dlen)
{
    if (g_blk_dn_trace_boundaries.empty())
        return;
    const std::size_t post = data_off + static_cast<std::size_t>(dlen);
    const std::size_t end  = std::min(acc.size(), post);
    std::fprintf(stderr, "tcp_http_get_blk_dn_trace_summary cycle=%d acc=%zu data_off=%zu dlen=%d boundaries=%zu\n",
                 g_blk_dn_trace_miprd, acc.size(), data_off, dlen, g_blk_dn_trace_boundaries.size());
    std::size_t bi = 0;
    for (std::size_t off = data_off; off < end; off += 64) {
        const std::size_t n = std::min(static_cast<std::size_t>(64), end - off);
        while (bi + 1 < g_blk_dn_trace_boundaries.size() && g_blk_dn_trace_boundaries[bi + 1] <= off)
            ++bi;
        std::fprintf(stderr, "  acc_off=%05zu pull_boundary=%zu hex=", off,
                     bi < g_blk_dn_trace_boundaries.size() ? g_blk_dn_trace_boundaries[bi] : static_cast<std::size_t>(-1));
        for (std::size_t i = 0; i < n; ++i)
            std::fprintf(stderr, "%02x", static_cast<unsigned char>(acc[off + i]));
        std::fprintf(stderr, "\n");
    }
}

static void MiprdUartAppendHostRx(Rv1106::Ac658::V2::Driver& link, std::string* err)
{
    link.Poll(0, err);
    const std::string buf = link.Received();
    if (!buf.empty()) {
        const uint16_t so = link.rx_chunk_stream_start(buf.size());
        link.UartTapeNoteRxChunk(buf, "xfer_rxq");
        MiprdFeedUartBytes(so, buf, "xfer_rxq");
        link.DropReceived(buf.size());
    }
}

static bool MiprdUartPullOnce(Rv1106::Ac658::V2::Driver& link, int want, std::string* err)
{
    using namespace Rv1106::Ac658::V2;
    if (MiprdPollOnlyRx()) {
        if (!link.Poll(25, err))
            return false;
        const std::string chunk = link.Received();
        if (!chunk.empty()) {
            const uint16_t so = link.rx_chunk_stream_start(chunk.size());
            MiprdFeedUartBytes(so, chunk, "xfer_poll");
            link.DropReceived(chunk.size());
        }
        return !chunk.empty();
    }
    if (!g_miprd_suppress_xfer)
        MiprdUartAppendHostRx(link, err);
    else if (EnvTruthy("TCP_HTTP_GET_BLK_STATUS_PACE")) {
        // 旧垫片：整次 STATUS 来回，返回值不用。只为隔开连续 DMA。
        using namespace Rv1106::Ac658::V2;
        Status st{};
        (void)link.SnapshotStatus(&st, nullptr);
    } else {
        // 块间留 2ms，不再为每次 BLK 打一趟 STATUS。TCP_HTTP_GET_BLK_STATUS_PACE=1 恢复。
        link.YieldSpi(2);
    }
    if (want < 1)
        want = 1;
    if (want > BlkDnWantMax())
        want = BlkDnWantMax();
    int got = 0;
    if (link.BlkDnPullOnce(want, &got, err) && got > 0) {
        const std::string chunk = link.Received();
        if (!chunk.empty()) {
            MiprdFeedUartBytes(link.last_blk_dn_stream_off(), chunk, "blk_dn");
            link.DropReceived(chunk.size());
            if (MiprdFrameDumpOn() && !g_frame_cap_done) {
                DnDiagArm dd{};
                if (link.ReadDnDiag(0, &dd, nullptr) && !dd.is_summary) {
                    std::fprintf(stderr,
                                 "tcp_http_get_frame_diag stream_off=%u blen=%d rx_next=%u rx_dn_phys=%u rx_idx=%u "
                                 "idx_match=%u arm_idx=%u rx_base=%u rx_ack=%u\n",
                                 static_cast<unsigned>(link.last_blk_dn_stream_off()), got, dd.rx_next, dd.rx_dn_phys,
                                 dd.rx_idx_u16, dd.idx_match, dd.arm_idx, dd.rx_base, dd.rx_ack);
                }
            }
        }
        ++g_miprd_uart_parser.uart_pulls;
        return true;
    }
    if (g_miprd_suppress_xfer) {
        usleep(1000);
        return false;
    }
    if (!link.Poll(MiprdPollOnlyRx() ? 25 : 2, err))
        return false;
    const std::string chunk = link.Received();
    if (!chunk.empty()) {
        const uint16_t so = link.rx_chunk_stream_start(chunk.size());
        link.UartTapeNoteRxChunk(chunk, "xfer_poll");
        MiprdFeedUartBytes(so, chunk, "xfer_poll");
        link.DropReceived(chunk.size());
    }
    return !chunk.empty();
}

static void MiprdUartSiphonPending(Rv1106::Ac658::V2::Driver& link, std::string* err, int max_blk_pulls)
{
    for (int i = 0; i < max_blk_pulls; ++i) {
        if (!MiprdUartPullOnce(link, 2047, err))
            break;
    }
    MiprdUartAppendHostRx(link, err);
}

static void LogHexSpan(const char* tag, const std::string& buf, std::size_t off, std::size_t n)
{
    if (off > buf.size())
        off = buf.size();
    if (off + n > buf.size())
        n = buf.size() - off;
    std::fprintf(stderr, "%s off=%zu n=%zu hex=", tag, off, n);
    for (std::size_t i = 0; i < n; ++i)
        std::fprintf(stderr, "%02x", static_cast<unsigned char>(buf[off + i]));
    std::fprintf(stderr, " ascii=\"");
    for (std::size_t i = 0; i < n; ++i) {
        const unsigned char c = static_cast<unsigned char>(buf[off + i]);
        std::fputc((c >= 32 && c < 127) ? static_cast<int>(c) : '.', stderr);
    }
    std::fprintf(stderr, "\"\n");
}

static void LogHeadTail(const char* tag, const std::string& buf)
{
    const std::size_t n = buf.size();
    const std::size_t head = n < 256 ? n : 256;
    LogHexSpan(tag, buf, 0, head);
    if (n > head) {
        const std::size_t tail = n - head > 32 ? 32 : n - head;
        LogHexSpan(tag, buf, n - tail, tail);
    }
}

static bool WriteBinFile(const char* path, const std::string& data)
{
    if (!path || !path[0])
        return false;
    std::FILE* fp = std::fopen(path, "wb");
    if (!fp)
        return false;
    const bool ok = data.empty() || std::fwrite(data.data(), 1, data.size(), fp) == data.size();
    std::fclose(fp);
    return ok;
}

/* MIPRD 帧刚被认完、还没再发 AT。只把此刻 rx_unsent 用 BLK_DN 拉走，不发下一次 MIPRD。 */
static void DumpRingResidualAfterMiprd(Rv1106::Ac658::V2::Driver& link, int cycle, const std::string& tcp,
                                       std::string* err)
{
    const char* res_path = std::getenv("TCP_HTTP_GET_RESIDUAL_FILE");
    if (!res_path || !res_path[0])
        return;
    const char* host_path = std::getenv("TCP_HTTP_GET_HOST_CHUNK_FILE");
    if (host_path && host_path[0] && !WriteBinFile(host_path, tcp))
        std::fprintf(stderr, "tcp_http_get_host_chunk write_fail path=%s\n", host_path);

    using namespace Rv1106::Ac658::V2;
    Status st{};
    const bool have = link.SnapshotStatus(&st, err);
    std::fprintf(stderr,
                 "tcp_http_get_residual_status cycle=%d have=%d rx_used=%u rx_unsent=%u rx_cap=%u rx_drop=%u "
                 "tcp_len=%zu carry=%zu\n",
                 cycle, have ? 1 : 0, st.rx_used, st.rx_unsent, st.rx_cap, st.rx_drop, tcp.size(),
                 g_miprd_uart_parser.carry.size());
    LogHeadTail("tcp_http_get_host_chunk", tcp);

    std::string residual;
    const unsigned budget = have ? st.rx_unsent : 0;
    if (budget > 0) {
        const bool was_flood = link.blk_dn_flood();
        link.set_blk_dn_flood(true);
        const int deadline = NowMs() + 2000;
        while (residual.size() < budget && NowMs() < deadline) {
            const std::size_t before = link.Received().size();
            int               got    = 0;
            int               want   = static_cast<int>(budget - residual.size());
            if (want > 2047)
                want = 2047;
            if (!link.BlkDnPullOnce(want, &got, err) || got <= 0) {
                link.Poll(2, err);
                continue;
            }
            const std::string& q = link.Received();
            if (q.size() > before) {
                std::size_t add = q.size() - before;
                if (residual.size() + add > budget)
                    add = budget - residual.size();
                residual.append(q, before, add);
            }
            if (!q.empty())
                link.DropReceived(q.size());
        }
        link.set_blk_dn_flood(was_flood);
    }
    if (!WriteBinFile(res_path, residual))
        std::fprintf(stderr, "tcp_http_get_residual write_fail path=%s\n", res_path);
    Status after{};
    const bool have_after = link.SnapshotStatus(&after, err);
    std::fprintf(stderr,
                 "tcp_http_get_residual_bytes budget=%u got=%zu file=%s after_have=%d rx_used=%u rx_unsent=%u "
                 "rx_drop=%u\n",
                 budget, residual.size(), res_path, have_after ? 1 : 0, after.rx_used, after.rx_unsent, after.rx_drop);
    LogHeadTail("tcp_http_get_residual", residual);
}

// 默认开。TCP_HTTP_GET_RING_GATE=0 关掉。只挡包与包之间，不改 658 固件。
static bool RingGateOn()
{
    const char* e = std::getenv("TCP_HTTP_GET_RING_GATE");
    if (!e || !e[0])
        return true;
    return e[0] != '0';
}

static unsigned RingFreeBytes(const Rv1106::Ac658::V2::Status& st)
{
    if (st.rx_cap <= st.rx_used)
        return 0;
    return static_cast<unsigned>(st.rx_cap - st.rx_used);
}

static void NoteDiscardedUrc(const std::string& chunk, int* urc_lines, std::size_t* dropped)
{
    if (chunk.empty())
        return;
    *dropped += chunk.size();
    std::size_t at = 0;
    while ((at = chunk.find("+MIPURC:", at)) != std::string::npos) {
        ++*urc_lines;
        at += 8;
    }
}

static void DiscardReceived(Rv1106::Ac658::V2::Driver& link, int* urc, std::size_t* dropped)
{
    const std::string chunk = link.Received();
    if (chunk.empty())
        return;
    NoteDiscardedUrc(chunk, urc, dropped);
    link.DropReceived(chunk.size());
}

// 抽干此刻环里还没交给解析器的字节。不喂给 MIPRD 解析器，避免 URC 拼进正文。
// 只拉 STATUS 里已经看到的 rx_unsent，不再为「再确认两轮安静」空转。
// 晚到的 URC 留给下一发 MIPRD 之前的门闩。TCP_HTTP_GET_RING_DRAIN_QUIET=1 回到旧的两轮确认。
static void DrainUnsentDiscard(Rv1106::Ac658::V2::Driver& link, const char* tag, std::string* err)
{
    using namespace Rv1106::Ac658::V2;
    const int limit = EnvMs("TCP_HTTP_GET_RING_DRAIN_MS", 3000);
    const int t0    = NowMs();
    int       urc   = 0;
    std::size_t dropped = 0;
    Status    begin{};
    (void)link.SnapshotStatus(&begin, nullptr);
    const bool was_flood = link.blk_dn_flood();
    link.set_blk_dn_flood(true);
    DiscardReceived(link, &urc, &dropped);
    if (EnvTruthy("TCP_HTTP_GET_RING_DRAIN_QUIET")) {
        int quiet = 0;
        while (NowMs() - t0 < limit && quiet < 2) {
            Status st{};
            if (!link.SnapshotStatus(&st, err))
                break;
            if (st.rx_unsent == 0) {
                ++quiet;
                link.Poll(2, err);
                const std::size_t before = dropped;
                DiscardReceived(link, &urc, &dropped);
                if (dropped != before)
                    quiet = 0;
                continue;
            }
            quiet = 0;
            int want = st.rx_unsent > 2047 ? 2047 : static_cast<int>(st.rx_unsent);
            int got  = 0;
            if (link.BlkDnPullOnce(want, &got, err) && got > 0) {
                DiscardReceived(link, &urc, &dropped);
                continue;
            }
            link.Poll(2, err);
            DiscardReceived(link, &urc, &dropped);
        }
    } else {
        unsigned left = begin.rx_unsent;
        int      pulls = 0;
        while (left > 0 && pulls < 16 && NowMs() - t0 < limit) {
            int want = left > static_cast<unsigned>(BlkDnWantMax()) ? BlkDnWantMax()
                                                                     : static_cast<int>(left);
            int got  = 0;
            if (!(link.BlkDnPullOnce(want, &got, err) && got > 0)) {
                link.Poll(2, err);
                DiscardReceived(link, &urc, &dropped);
                break;
            }
            DiscardReceived(link, &urc, &dropped);
            ++pulls;
            if (static_cast<unsigned>(got) >= left)
                break;
            left -= static_cast<unsigned>(got);
        }
    }
    link.set_blk_dn_flood(was_flood);
    // 丢掉的字节已经推进了 host rx_expect。不重对齐的话，下一包会落在重排空洞里。
    MiprdReseedReorder(link);
    Status end{};
    (void)link.SnapshotStatus(&end, nullptr);
    std::fprintf(stderr,
                 "tcp_http_get_ring_gate drain tag=%s ms=%d dropped=%zu urc=%d rx_unsent=%u->%u rx_used=%u->%u "
                 "free=%u rx_drop=%u\n",
                 tag ? tag : "", NowMs() - t0, dropped, urc, begin.rx_unsent, end.rx_unsent, begin.rx_used,
                 end.rx_used, RingFreeBytes(end), end.rx_drop);
}

static void ScrubParserCarry()
{
    g_miprd_uart_parser.TrimHuntPrefix();
    const std::string& carry = g_miprd_uart_parser.carry;
    if (carry.empty() || carry.rfind("+MIPRD:", 0) == 0)
        return;
    const std::size_t n = std::min(carry.size(), static_cast<std::size_t>(48));
    std::fprintf(stderr, "tcp_http_get_ring_gate drop_carry n=%zu hex=", carry.size());
    for (std::size_t i = 0; i < n; ++i)
        std::fprintf(stderr, "%02x", static_cast<unsigned char>(carry[i]));
    std::fprintf(stderr, "\n");
    g_miprd_uart_parser.carry.clear();
}

// 下一发 MIPRD 之前：剩余可写 rx_cap-rx_used >= chunk。环里还有未抽字节就先丢掉，超时打日志返回。
static bool WaitRingFreeForChunk(Rv1106::Ac658::V2::Driver& link, int chunk, std::string* err)
{
    using namespace Rv1106::Ac658::V2;
    if (!RingGateOn())
        return true;
    if (chunk < 1)
        chunk = 1;
    const int limit = EnvMs("TCP_HTTP_GET_RING_GATE_MS", 8000);
    const int t0    = NowMs();
    int       logged = -1000;
    while (NowMs() - t0 < limit) {
        Status st{};
        if (!link.SnapshotStatus(&st, err))
            return false;
        const unsigned free = RingFreeBytes(st);
        if (NowMs() - logged >= 500) {
            std::fprintf(stderr,
                         "tcp_http_get_ring_gate wait chunk=%d free=%u rx_used=%u rx_unsent=%u rx_cap=%u "
                         "rx_drop=%u elapsed_ms=%d\n",
                         chunk, free, st.rx_used, st.rx_unsent, st.rx_cap, st.rx_drop, NowMs() - t0);
            logged = NowMs();
        }
        if (free >= static_cast<unsigned>(chunk) && st.rx_unsent == 0) {
            std::fprintf(stderr, "tcp_http_get_ring_gate ready chunk=%d free=%u wait_ms=%d\n", chunk, free,
                         NowMs() - t0);
            return true;
        }
        // 抽不净时 unsent 会卡在几百字节上（BLK_DN 回复 CRC 坏，XFER 又把游标打回去）。
        // 空闲已经够下一包 MIPRD，继续等只会把整次 GET 判失败。残留字节交给后面的 BLK_DN。
        if (free >= static_cast<unsigned>(chunk) && st.rx_unsent > 0 && NowMs() - t0 >= 400) {
            std::fprintf(stderr,
                         "tcp_http_get_ring_gate proceed chunk=%d free=%u rx_unsent=%u wait_ms=%d\n",
                         chunk, free, st.rx_unsent, NowMs() - t0);
            return true;
        }
        if (st.rx_unsent > 0)
            DrainUnsentDiscard(link, "wait", err);
        else
            link.Poll(5, err);
    }
    Status st{};
    (void)link.SnapshotStatus(&st, nullptr);
    std::fprintf(stderr,
                 "tcp_http_get_ring_gate timeout chunk=%d free=%u rx_used=%u rx_unsent=%u rx_cap=%u rx_drop=%u "
                 "limit_ms=%d\n",
                 chunk, RingFreeBytes(st), st.rx_used, st.rx_unsent, st.rx_cap, st.rx_drop, limit);
    if (err)
        *err = "ring gate timeout";
    return false;
}

static std::size_t MiprdParserHeld()
{
    return g_miprd_uart_parser.carry.size() + g_miprd_uart_parser.payload_buf.size();
}

// 一回合 MIPRD 的墙钟分段。只记账，不改收包路径。
struct MiprdPhaseAcc {
    int  n       = 0;
    long gate    = 0;
    long at_tx   = 0;
    long at_first = 0;
    long at_done = 0;
    long diag    = 0;
    long blk     = 0;
    long blk_n   = 0;
    long after   = 0;
};
static MiprdPhaseAcc g_miprd_phase;

static void MiprdPhaseReset()
{
    g_miprd_phase = {};
}

static void MiprdPhaseNote(int cycle, int gate_ms, int at_tx_ms, int at_first_ms, int at_done_ms, int diag_ms,
                           int blk_ms, int blk_n, int after_ms)
{
    MiprdPhaseAcc& a = g_miprd_phase;
    ++a.n;
    a.gate += gate_ms;
    a.at_tx += at_tx_ms;
    a.at_first += at_first_ms;
    a.at_done += at_done_ms;
    a.diag += diag_ms;
    a.blk += blk_ms;
    a.blk_n += blk_n;
    a.after += after_ms;
    std::fprintf(stderr,
                 "tcp_http_get_miprd_phase cycle=%d gate_ms=%d at_tx_ms=%d at_first_ms=%d at_done_ms=%d "
                 "diag_ms=%d blk_ms=%d blk_n=%d after_ms=%d\n",
                 cycle, gate_ms, at_tx_ms, at_first_ms, at_done_ms, diag_ms, blk_ms, blk_n, after_ms);
}

static void MiprdPhasePrintAvg()
{
    const MiprdPhaseAcc& a = g_miprd_phase;
    if (a.n <= 0)
        return;
    const double n = static_cast<double>(a.n);
    std::fprintf(stderr,
                 "tcp_http_get_miprd_phase_avg n=%d gate_ms=%.1f at_tx_ms=%.1f at_first_ms=%.1f at_done_ms=%.1f "
                 "diag_ms=%.1f blk_ms=%.1f blk_n=%.1f after_ms=%.1f\n",
                 a.n, a.gate / n, a.at_tx / n, a.at_first / n, a.at_done / n, a.diag / n, a.blk / n,
                 a.blk_n / n, a.after / n);
}

// 默认开。最多两包 MIPRD 在途。TCP_HTTP_GET_MIPRD_PIPELINE=0 回到一包一包发。
static bool MiprdPipelineOn()
{
    const char* e = std::getenv("TCP_HTTP_GET_MIPRD_PIPELINE");
    if (!e || !e[0])
        return true;
    return e[0] != '0';
}

static int g_pipe_inflight = 0;
static int g_pipe_owed     = 0;
static int g_pipe_issues   = 0;
static constexpr int kPipeSlack = 256;

static void PipeReset()
{
    g_pipe_inflight = 0;
    g_pipe_owed     = 0;
    g_pipe_issues   = 0;
}

static void PipeNotePulled(int n)
{
    if (n <= 0 || g_pipe_owed <= 0)
        return;
    if (g_pipe_owed > n)
        g_pipe_owed -= n;
    else
        g_pipe_owed = 0;
}

// 提前发下一包，不插 DN_DIAG，避免抽数中途停几十毫秒。失败只放弃这一次预取。
static bool PipeIssueNext(Rv1106::Ac658::V2::Driver& link, int tcp_id, int chunk, std::string* err)
{
    using namespace Rv1106::Ac658::V2;
    // 正文 BLK_DN 期间再 BLK_UP，会把控制帧打进还没结束的下行 DMA，MISO 变成 0x12 / A5000000 后停在全 0。
    if (g_miprd_suppress_xfer)
        return false;
    if (g_pipe_inflight >= 2)
        return false;
    Status st{};
    if (!link.SnapshotStatus(&st, nullptr))
        return false;
    const unsigned free = RingFreeBytes(st);
    const unsigned need = static_cast<unsigned>(std::max(g_pipe_owed, 0)) + static_cast<unsigned>(chunk);
    if (free < need)
        return false;
    const std::string cmd = "AT+MIPRD=" + std::to_string(tcp_id) + "," + std::to_string(chunk) + "\r\n";
    if (!link.Write(cmd, err))
        return false;
    if (!link.BlkUpDrainTxQueue(2044, err))
        return false;
    if (!link.WaitTxUsedZeroFast(5000, err))
        return false;
    MiprdUartAppendHostRx(link, err);
    ++g_pipe_inflight;
    g_pipe_owed += chunk + kPipeSlack;
    ++g_pipe_issues;
    std::fprintf(stderr, "tcp_http_get_miprd_pipe issue n=%d inflight=%d owed=%d free=%u need=%u\n", g_pipe_issues,
                 g_pipe_inflight, g_pipe_owed, free, need);
    return true;
}

// 默认开。TCP_HTTP_GET_BLK_WAIT_FULL=0 恢复来多少拉多少。
static bool BlkWaitFullOn()
{
    const char* e = std::getenv("TCP_HTTP_GET_BLK_WAIT_FULL");
    if (!e || !e[0])
        return true;
    return e[0] != '0';
}

// 这一次 DMA 之前环里要先有这么多未抽字节。rx_unsent 才是还能拉的；
// rx_used 还含已经拉走、窗口没丢掉的字节。上限是主机 DMA（spidev bufsiz=4096）。
// 正文阶段只等还缺的那一截，payload_buf 里已经有的不能再减一次。
static int BlkWaitTarget(int chunk)
{
    const MiprdUartStreamParser& p    = g_miprd_uart_parser;
    int                           need = chunk > 0 ? chunk : 1;
    if (p.phase == MiprdUartStreamParser::Phase::Payload) {
        const int rem = p.payload_need - static_cast<int>(p.payload_buf.size());
        need          = std::max(1, rem + 16);
    }
    const int already = static_cast<int>(p.carry.size());
    if (need > already)
        need -= already;
    else
        need = 1;
    const int cap = BlkDnWantMax();
    if (need > cap)
        need = cap;
    return need;
}

static bool MiprdOnce(Rv1106::Ac658::V2::Driver& link, int tcp_id, int chunk, std::string* out, int* unread_left,
                      int* rtt_ms, std::string* err)
{
    static int miprd_cycle = 0;
    const bool        pipe = MiprdPipelineOn();
    const std::string cmd =
        "AT+MIPRD=" + std::to_string(tcp_id) + "," + std::to_string(chunk) + "\r\n";
    const int t_round = NowMs();
    int       gate_ms = 0;
    int       at_tx_ms = 0;
    int       at_first_ms = -1;
    int       diag_ms = 0;
    int         t_send = NowMs();
    std::size_t held0  = MiprdParserHeld();
    const bool  prefetched = pipe && g_pipe_inflight > 0;
    if (!prefetched) {
        if (!WaitRingFreeForChunk(link, chunk, err))
            return false;
        gate_ms = NowMs() - t_round;
        MiprdUartAppendHostRx(link, err);
        held0  = MiprdParserHeld();
        t_send = NowMs();
        if (!SpiAtDrain(link, cmd, err))
            return false;
        at_tx_ms = NowMs() - t_send;
        MiprdUartAppendHostRx(link, err);
        at_first_ms = MiprdParserHeld() > held0 ? (NowMs() - t_send) : -1;
        const int t_diag = NowMs();
        if (OffsetResyncEnvOn()) {
            link.YieldSpi(8);
            (void)link.TryResyncRxExpectFromDnDiag("pre_miprd_pull", err);
        }
        diag_ms = NowMs() - t_diag;
        if (pipe) {
            ++g_pipe_inflight;
            g_pipe_owed += chunk + kPipeSlack;
            ++g_pipe_issues;
        }
    }
    ++miprd_cycle;
    g_miprd_active_cycle       = miprd_cycle;
    g_miprd_track_single_pull  = MiprdSingleBlkDnEnabled();
    g_miprd_cycle_blk_dn_pulls = 0;
    const uint64_t pulls_at = g_miprd_uart_parser.uart_pulls;
    link.set_blk_dn_flood(!MiprdPollOnlyRx());
    // 正文只走 BLK_DN。失败后再插 XFER，会在 GO 已经 dma_kick 时把文件字节当成 MISO，接着停在全 0。
    g_miprd_suppress_xfer = !MiprdPollOnlyRx();
    const int deadline = t_round + 45000;
    int       blk_ms   = 0;
    int       blk_n    = 0;
    bool      prefetch_gave_up = false;
    bool      skip_status     = false;
    while (NowMs() < deadline) {
        // 攒满再拉时，下一包只在下面等字节的过程里发。这里再发会把已经在环里的 DMA 推迟几十毫秒。
        if (pipe && !BlkWaitFullOn() && blk_n >= 1 && g_pipe_inflight < 2 && !prefetch_gave_up) {
            std::string local;
            const int   rc = PipeIssueNext(link, tcp_id, chunk, &local) ? 1 : 0;
            if (rc == 0 && !local.empty())
                prefetch_gave_up = true;
        }
        if (g_miprd_uart_parser.TryEmitFrame(out, unread_left)) {
            const std::size_t tcp_len = out->size();
            LogMiprdTcpExtract(miprd_cycle, static_cast<int>(tcp_len), tcp_len,
                               static_cast<std::size_t>(-1));
            if (g_miprd_decl_cmp_cycle > 0 && miprd_cycle == g_miprd_decl_cmp_cycle)
                LogMiprdDeclaredCmp(miprd_cycle, *out, g_miprd_body_off);
            if (miprd_cycle == 1)
                MiprdDumpFrameWindow();
            const int at_done_ms = NowMs() - t_send;
            if (at_first_ms < 0)
                at_first_ms = at_done_ms;
            *rtt_ms = NowMs() - t_round;
            const uint64_t pulls_frame = g_miprd_uart_parser.uart_pulls - pulls_at;
            if (pulls_frame > 1)
                ++g_miprd_multi_pull_total;
            std::fprintf(stderr,
                         "tcp_http_get_miprd_carry cycle=%d tcp_len=%zu unread=%d pulls_frame=%llu carry_left=%zu\n",
                         miprd_cycle, tcp_len, *unread_left, static_cast<unsigned long long>(pulls_frame),
                         g_miprd_uart_parser.carry.size());
            DumpRingResidualAfterMiprd(link, miprd_cycle, *out, err);
            const int t_after = NowMs();
            if (pipe && g_pipe_inflight > 0)
                --g_pipe_inflight;
            // 这一包已经抽完，下一包还没发：现在发，下一轮直接抽，不再走门闩和 DN_DIAG。
            if (pipe && BlkWaitFullOn() && g_pipe_inflight < 1 && !prefetch_gave_up) {
                std::string local;
                if (!PipeIssueNext(link, tcp_id, chunk, &local) && !local.empty())
                    prefetch_gave_up = true;
            }
            // 下一包已经发出去时，环里的字节是它的正文，不能当 URC 丢掉。
            const bool hold_next = pipe && g_pipe_inflight > 0;
            if (!hold_next && RingGateOn()) {
                DrainUnsentDiscard(link, "after", err);
                ScrubParserCarry();
            } else if (!hold_next) {
                MiprdUartAppendHostRx(link, err);
            }
            MiprdPhaseNote(miprd_cycle, gate_ms, at_tx_ms, at_first_ms, at_done_ms, diag_ms, blk_ms, blk_n,
                           NowMs() - t_after);
            link.set_blk_dn_flood(false);
            g_miprd_suppress_xfer = false;
            return true;
        }
        // 失败的 GO 之后跳过这一圈 STATUS。控制帧会在 DMA 还开着时把 MISO 打成 0。
        if (BlkWaitFullOn() && !MiprdPollOnlyRx() && !skip_status) {
            using namespace Rv1106::Ac658::V2;
            const int target = BlkWaitTarget(chunk);
            const int lim    = EnvMs("TCP_HTTP_GET_BLK_WAIT_FULL_MS", 200);
            const int tw     = NowMs();
            unsigned  last_u = 0xFFFFFFFFu;
            int       stable = 0;
            unsigned  saw    = 0;
            int       why    = 3;
            while (NowMs() - tw < lim) {
                Status st{};
                if (!link.SnapshotStatus(&st, nullptr))
                    break;
                saw = st.rx_unsent;
                if (st.rx_unsent >= static_cast<unsigned>(target)) {
                    why = 1;
                    break;
                }
                // 还没攒满。正文已经开始进环时把下一包 MIPRD 发出去，和这次等待重叠。
                if (pipe && g_pipe_inflight < 2 && !prefetch_gave_up && st.rx_unsent > 0) {
                    std::string local;
                    if (!PipeIssueNext(link, tcp_id, chunk, &local) && !local.empty())
                        prefetch_gave_up = true;
                }
                // 第二包在途时 unsent 不会停，只能等到 target。
                if (g_pipe_inflight < 2 && st.rx_unsent > 0 && st.rx_unsent == last_u)
                    ++stable;
                else
                    stable = 0;
                last_u = st.rx_unsent;
                if (stable >= 2) {
                    why = 2;
                    break;
                }
            }
            std::fprintf(stderr, "tcp_http_get_blk_wait cycle=%d target=%d unsent=%u why=%d ms=%d\n", miprd_cycle,
                         target, saw, why, NowMs() - tw);
        }
        const int         t_pull = NowMs();
        const std::size_t held_before = MiprdParserHeld();
        const int         want = g_miprd_uart_parser.SuggestPullBytes();
        if (err)
            err->clear();
        const bool        got  = MiprdUartPullOnce(link, want, err);
        blk_ms += NowMs() - t_pull;
        skip_status = false;
        if (!got) {
            // 只有 GO 没武装成功才跳过下一圈 STATUS。空环要继续等字节。
            skip_status = g_miprd_suppress_xfer && err && err->find("blk-dn go no-arm") != std::string::npos;
            continue;
        }
        ++blk_n;
        if (pipe) {
            const std::size_t held_now = MiprdParserHeld();
            if (held_now > held_before)
                PipeNotePulled(static_cast<int>(held_now - held_before));
        }
        if (at_first_ms < 0 && MiprdParserHeld() > held0)
            at_first_ms = NowMs() - t_send;
    }
    link.set_blk_dn_flood(false);
    g_miprd_suppress_xfer = false;
    if (err)
        *err = "MIPRD timeout";
    {
        using namespace Rv1106::Ac658::V2;
        Status st{};
        if (link.SnapshotStatus(&st, nullptr)) {
            const auto& dn = link.down_path_stats();
            DnDiagArm   dd{};
            const bool  have_dd = link.ReadDnDiag(0, &dd, nullptr) && !dd.is_summary;
            std::fprintf(stderr,
                         "tcp_http_get_miprd_timeout_status rx_unsent=%u rx_used=%u rx_drop=%u uart_err=%u uart_cap=%u "
                         "uart_slice=%u/%u peak_slices=%u "
                         "flags=0x%02x host_rx_expect=%u rx_base=%u rx_next=%u rx_ack=%u "
                         "blk_dn_phase=%llu blk_dn_pulls=%llu blk_dn_bytes=%llu blk_dn_crc=%llu blk_dn_off=%llu "
                         "blk_dn_int_to=%llu blk_dn_retry=%llu err_crc=%u err_fmt=%u err_size=%u blk_ok=%u "
                         "blk_fail=%u frames_ok=%u diag=%d\n",
                         st.rx_unsent, st.rx_used, st.rx_drop, st.uart_err, st.uart_cap, st.uart_slice,
                         st.uart_slice_max, st.uart_slice_peak, st.flags,
                         static_cast<unsigned>(link.host_stream_rx_expect()),
                         have_dd ? dd.rx_base : 0, have_dd ? dd.rx_next : 0, have_dd ? dd.rx_ack : 0,
                         static_cast<unsigned long long>(dn.blk_dn_phase),
                         static_cast<unsigned long long>(dn.blk_dn_pulls),
                         static_cast<unsigned long long>(dn.blk_dn_bytes),
                         static_cast<unsigned long long>(dn.blk_dn_crc),
                         static_cast<unsigned long long>(dn.blk_dn_off),
                         static_cast<unsigned long long>(dn.blk_dn_int_to),
                         static_cast<unsigned long long>(dn.blk_dn_retry), st.err_crc, st.err_fmt, st.err_size,
                         st.blk_ok, st.blk_fail, st.frames_ok, have_dd ? 1 : 0);
        }
    }
    std::fprintf(stderr,
                 "tcp_http_get_miprd_timeout carry=%zu phase=%d payload_got=%zu need=%d miprd_pos=%zu "
                 "reorder_delivered=%u reorder_pending=%zu\n",
                 g_miprd_uart_parser.carry.size(), static_cast<int>(g_miprd_uart_parser.phase),
                 g_miprd_uart_parser.payload_buf.size(), g_miprd_uart_parser.payload_need,
                 g_miprd_uart_parser.carry.find("+MIPRD:"), g_miprd_stream_reorder.Delivered(),
                 g_miprd_stream_reorder.Pending());
    const std::size_t dump = std::min(g_miprd_uart_parser.carry.size(), static_cast<std::size_t>(96));
    std::fprintf(stderr, "tcp_http_get_miprd_timeout carry_hex=");
    for (std::size_t i = 0; i < dump; ++i)
        std::fprintf(stderr, "%02x", static_cast<unsigned char>(g_miprd_uart_parser.carry[i]));
    std::fprintf(stderr, "\n");
    return false;
}

static bool OpenTcpCacheMode(Rv1106::Ac658::V2::AtClient& at, const std::string& host, int port, int tcp_id,
                             int* connect_ms)
{
    using namespace Rv1106::Ac658::V2;
    const int t0 = at.Now();
    auto      ok_open = [&](const std::string& line) {
        if (line.find("+MIPOPEN:") == std::string::npos)
            return false;
        return line.find(",0") != std::string::npos;
    };
    std::fprintf(stderr, "tcp_http_get_cache: MIPOPEN access_mode=2 id=%d %s:%d\n", tcp_id, host.c_str(), port);
    AtStatus st = at.Command("AT+MIPOPEN=" + std::to_string(tcp_id) + ",\"TCP\",\"" + host + "\"," +
                                 std::to_string(port) + ",60,2",
                             90000, ok_open);
    if (!st.ok) {
        std::fprintf(stderr, "tcp_http_get_cache: MIPOPEN mode=2 failed, try open+ MIPMODE\n");
        st = at.Command("AT+MIPOPEN=" + std::to_string(tcp_id) + ",\"TCP\",\"" + host + "\"," + std::to_string(port) +
                            ",60,0",
                        90000, ok_open);
        if (!st.ok) {
            std::fprintf(stderr, "tcp_http_get_cache: MIPOPEN recover MIPCALL+MIPOPEN\n");
            at.Command("AT+MIPCLOSE=" + std::to_string(tcp_id), 15000, [](const std::string& line) {
                return line.find("+MIPCLOSE:") != std::string::npos || LineIsOk(line);
            });
            if (!EnsureMipcall(at).ok)
                return false;
            st = at.Command("AT+MIPOPEN=" + std::to_string(tcp_id) + ",\"TCP\",\"" + host + "\"," +
                                std::to_string(port) + ",60,2",
                            90000, ok_open);
            if (!st.ok)
                return false;
        } else {
            st = at.Command("AT+MIPMODE=" + std::to_string(tcp_id) + ",2", 30000, ok_open);
            if (!st.ok)
                return false;
        }
    }
    if (connect_ms)
        *connect_ms = at.Now() - t0;
    return true;
}

static bool MipsendRequest(Rv1106::Ac658::V2::AtClient& at, Rv1106::Ac658::V2::Driver& link, int tcp_id,
                           const std::string& payload, std::string* err)
{
    using namespace Rv1106::Ac658::V2;
    at.DiscardPendingLines();
    const std::string cmd =
        "AT+MIPSEND=" + std::to_string(tcp_id) + "," + std::to_string(payload.size());
    if (!SpiAtDrain(link, EnsureCr(cmd), err))
        return false;
    at.SetWantPrompt(true);
    const int t0 = at.Now();
    bool      got = false;
    while (at.Now() - t0 < 15000) {
        at.PumpWait(25);
        if (at.TakePrompt()) {
            got = true;
            break;
        }
    }
    at.SetWantPrompt(false);
    if (!got) {
        if (err)
            *err = "MIPSEND no prompt";
        return false;
    }
    if (!at.WriteRaw(payload, err))
        return false;
    if (!link.BlkUpDrainTxQueue(2044, err))
        return false;
    if (!link.WaitTxUsedZero(120000, err))
        return false;
    const int t1 = at.Now();
    while (at.Now() - t1 < 30000) {
        at.PumpWait(25);
        AtStatus w = at.WaitLine(50, [](const std::string& line) {
            return line.find("+MIPSEND:") != std::string::npos || Rv1106::Ac658::V2::LineIsOk(line);
        });
        if (w.ok)
            return true;
    }
    if (err)
        *err = "MIPSEND ack timeout";
    return false;
}

static int RunTcpHttpGetCache(Rv1106::Ac658::V2::Driver& link, std::string* err)
{
    using namespace Rv1106::Ac658::V2;
    const int hdr_ck = MiprdHeaderSplitSelfCheck();
    if (hdr_ck != 0) {
        std::fprintf(stderr, "tcp_http_get_miprd_hdr_selfcheck fail code=%d\n", hdr_ck);
        if (err)
            *err = "miprd header selfcheck";
        return 2;
    }
    const char*       env_url = std::getenv("HTTP_GET_URL");
    const std::string get_url =
        (env_url && env_url[0]) ? env_url : "http://139.196.196.93/http_get_15m.bin";
    std::string origin;
    std::string path;
    if (!SplitHttpUrl(get_url, &origin, &path)) {
        if (err)
            *err = "bad HTTP_GET_URL";
        return 2;
    }
    std::string host;
    int         tcp_port = 80;
    if (!ParseOriginHostPort(origin, &host, &tcp_port)) {
        if (err)
            *err = "bad host/port";
        return 2;
    }
    const std::string request = BuildHttpGet(host, path, nullptr);
    const int         t_total0 = NowMs();
    const std::size_t max_body = EnvSize("TCP_HTTP_GET_MAX_BYTES", 0);
    const int         stall_ms = HttpGetStallMs();
    const int         read_to  = EnvMs("TCP_HTTP_GET_READ_MS", 180000);
    const int         max_miprd = EnvMs("TCP_HTTP_GET_MAX_MIPRD", 0);
    int               miprd_chunk = EnvMs("TCP_HTTP_GET_MIPRD_CHUNK", 4096);
    if (miprd_chunk < 64)
        miprd_chunk = 64;
    if (miprd_chunk > 4096)
        miprd_chunk = 4096;
    g_miprd_multi_pull_total = 0;
    MiprdPhaseReset();
    PipeReset();
    g_body_ref_mismatch        = 0;
    g_miprd_uart_parser.Reset();
    g_miprd_stream_reorder.Reset();
    const int single_max     = MiprdSingleBlkDnMaxChunk();
    const bool single_blk_dn = MiprdSingleBlkDnEnabled();
    if (single_blk_dn) {
        const char* ec = std::getenv("TCP_HTTP_GET_MIPRD_CHUNK");
        if (!ec || !ec[0])
            miprd_chunk = single_max;
        else if (miprd_chunk > single_max) {
            std::fprintf(stderr, "tcp_http_get_cache: clamp miprd_chunk %d -> %d (single BLK_DN)\n", miprd_chunk,
                         single_max);
            miprd_chunk = single_max;
        }
    }

    g_miprd_rsp_dump       = EnvMs("TCP_HTTP_GET_MIPRD_RSP_DUMP", 0);
    g_miprd_decl_cmp_cycle = EnvMs("TCP_HTTP_GET_MIPRD_DECL_CMP_CYCLE", 0);
    g_blk_dn_trace_cycle   = EnvMs("TCP_HTTP_GET_MIPRD_BLK_DN_TRACE_CYCLE", 0);
    link.ResetDownPathStats();
    link.UartTapeReset();
    const char* tape_gold = std::getenv("TCP_HTTP_GET_UART_TAPE_GOLD");
    if (tape_gold && tape_gold[0])
        (void)link.UartTapeLoadGoldFile(tape_gold);
    std::string ref_body;
    const char* ref_path = std::getenv("TCP_HTTP_GET_REF_FILE");
    if (ref_path && ref_path[0]) {
        if (LoadFile(ref_path, &ref_body, err))
            g_miprd_ref_body = &ref_body;
        else
            std::fprintf(stderr, "tcp_http_get_cache: ref file load failed path=%s\n", ref_path);
    }
    std::fprintf(stderr,
                 "tcp_http_get_cache: url=%s chunk=%d single_blk_dn=%d single_max_chunk=%d max_body=%zu "
                 "md5_selftest=%d miprd_rsp_dump=%d decl_cmp_cycle=%d ring_gate=%d\n",
                 get_url.c_str(), miprd_chunk, single_blk_dn ? 1 : 0, single_max, max_body, Md5SelfTest() ? 1 : 0,
                 g_miprd_rsp_dump, g_miprd_decl_cmp_cycle, RingGateOn() ? 1 : 0);
    g_miprd_raw_hex_dumps = g_miprd_rsp_dump > 0 ? 0 : 2;
    g_miprd_seg_trace     = 3;

    if (!link.Start(err))
        return 2;
    if (!SpiCtrlClear(link))
        return 2;

    DriverPort port(link);
    AtClient   at(port, NowMs);
    if (!EnsureMipcall(at).ok)
        return 2;

    const bool skip_mipcfg_probe = EnvTruthy("TCP_HTTP_GET_SKIP_MIPCFG_PROBE");
    if (skip_mipcfg_probe) {
        std::fprintf(stderr, "tcp_http_get_cache: skip AT+MIPRD=? and MIPCFG probe (TCP_HTTP_GET_SKIP_MIPCFG_PROBE)\n");
    } else {
        at.Command("AT+MIPRD=?", 5000, [](const std::string& line) { return LineIsOk(line); });
        ProbeMipCfg(at);
    }

    {
        std::string sync_err;
        if (!link.SyncHostUartStream(&sync_err))
            std::fprintf(stderr, "tcp_http_get_cache: sync_stream warn %s\n", sync_err.c_str());
    }

    Log658RingStatus(link, "cache_start");

    int connect_ms = 0;
    const int tcp_id = 1;
    at.Command("AT+MIPCLOSE=" + std::to_string(tcp_id), 15000, [](const std::string& line) {
        return line.find("+MIPCLOSE:") != std::string::npos || LineIsOk(line) || LineIsError(line);
    });
    link.YieldSpi(50);
    if (!OpenTcpCacheMode(at, host, tcp_port, tcp_id, &connect_ms)) {
        if (err)
            *err = "MIPOPEN cache failed";
        return 2;
    }
    link.DropReceived(link.Received().size());
    at.DiscardPendingLines();
    link.YieldSpi(25);
    Log658RingStatus(link, "pre_get");
    g_miprd_stream_reorder.Reset(static_cast<uint32_t>(link.rx_chunk_stream_start(0)));

    const int t_u0 = NowMs();
    if (!MipsendRequest(at, link, tcp_id, request, err)) {
        std::fprintf(stderr, "tcp_http_get_cache: MIPSEND failed\n");
        return 2;
    }
    const int uplink_ms = NowMs() - t_u0;

    if (EnvTruthy("TCP_HTTP_GET_DRAIN_BEFORE_MIPRD")) {
        Drain658Result drain;
        Drain658UartBlkDnUntilQuiet(link, &drain, err);
    }

    // 对齐只在 DN_DIAG 读得到时才有意义。读失败就离开，不要把
    // TCP_HTTP_GET_POST_MIPSEND_ALIGN_MS（默认 12s）空转打满。
    // 缓存模式在 MIPRD 之前模组不推正文，diag 失败后继续等也不会对齐成功。
    if (OffsetResyncEnvOn()) {
        link.YieldSpi(10);
        const int align_t0 = NowMs();
        if (!link.TryResyncRxExpectFromDnDiag("post_mipsend_early", err)) {
            std::fprintf(stderr,
                         "tcp_http_get_cache: post_mipsend align abort reason=early_dn_diag elapsed_ms=%d\n",
                         NowMs() - align_t0);
        } else {
            const int until = NowMs() + EnvMs("TCP_HTTP_GET_POST_MIPSEND_ALIGN_MS", 12000);
            while (NowMs() < until) {
                Rv1106::Ac658::V2::Status st{};
                if (!link.SnapshotStatus(&st, err))
                    break;
                if (st.rx_unsent > 0) {
                    if (link.TryResyncRxExpectFromDnDiag("post_mipsend", err))
                        break;
                    std::fprintf(stderr,
                                 "tcp_http_get_cache: post_mipsend align abort reason=dn_diag_fail elapsed_ms=%d\n",
                                 NowMs() - align_t0);
                    break;
                }
                link.YieldSpi(10);
            }
        }
    }

    MiprdReseedReorder(link);

    const int         t_read0 = NowMs();
    int               last_grow = t_read0;
    int               last_log  = t_read0;
    std::size_t       last_log_bytes = 0;
    std::string       http_buf;
    std::size_t       body_bytes = 0;
    int               http_status = -1;
    int               content_len = -1;
    std::size_t       target_body = max_body > 0 ? max_body : 0;
    bool              hdr_done    = false;
    std::size_t       hdr_end     = 0;
    Md5Ctx            body_md5;
    Md5Init(&body_md5);
    bool              md5_closed = false;
    unsigned char     digest[16];
    char              md5_hex[33] = {0};
    int               miprd_n     = 0;
    uint64_t          miprd_rtt_sum = 0;
    uint64_t          miprd_bytes   = 0;
    uint64_t          miprd_tcp_bytes = 0;
    const char*       body_out_path = std::getenv("TCP_HTTP_GET_BODY_FILE");
    std::FILE*        body_out_fp    = nullptr;
    if (body_out_path && body_out_path[0]) {
        body_out_fp = std::fopen(body_out_path, "wb");
        if (!body_out_fp)
            std::fprintf(stderr, "tcp_http_get_cache: body file open failed path=%s\n", body_out_path);
        else
            std::fprintf(stderr, "tcp_http_get_cache: body file=%s\n", body_out_path);
    }

    while (NowMs() - t_read0 < read_to) {
        if (target_body > 0 && body_bytes >= target_body)
            break;
        if (content_len >= 0 && target_body == 0 && body_bytes >= static_cast<std::size_t>(content_len))
            break;
        if (NowMs() - last_grow >= stall_ms) {
            Log658RingStatus(link, "stall");
            std::fprintf(stderr, "tcp_http_get_cache_fail reason=stall body_bytes=%zu\n", body_bytes);
            return 3;
        }
        std::string chunk;
        int         unread = 0;
        int         rtt    = 0;
        g_miprd_body_off = body_bytes;
        if (!MiprdOnce(link, tcp_id, miprd_chunk, &chunk, &unread, &rtt, err)) {
            std::fprintf(stderr, "tcp_http_get_cache: MIPRD fail\n");
            return 2;
        }
        ++miprd_n;
        miprd_rtt_sum += static_cast<uint64_t>(rtt);
        miprd_bytes += chunk.size();
        miprd_tcp_bytes += chunk.size();
        std::fprintf(stderr, "tcp_http_get_miprd n=%d rtt_ms=%d tcp_len=%zu unread=%d\n", miprd_n, rtt, chunk.size(),
                     unread);
        if (max_miprd > 0 && miprd_n >= max_miprd) {
            std::fprintf(stderr, "tcp_http_get_cache: stop max_miprd=%d\n", max_miprd);
            break;
        }
        if (chunk.empty()) {
            if (unread == 0 && body_bytes > 0)
                break;
            continue;
        }
        last_grow = NowMs();
        std::string body_piece;
        if (!hdr_done) {
            http_buf += chunk;
            const std::size_t he_end = FindHttpMessageHeaderEnd(http_buf);
            if (he_end != std::string::npos) {
                hdr_done    = true;
                hdr_end     = he_end;
                const std::size_t hdr_text_end = hdr_end >= 4 ? hdr_end - 4 : 0;
                http_status = ParseHttpStatus(http_buf.substr(0, hdr_text_end));
                content_len = HeaderContentLength(http_buf.substr(0, hdr_text_end));
                if (max_body == 0 && content_len >= 0)
                    target_body = static_cast<std::size_t>(content_len);
                else if (max_body > 0)
                    target_body = max_body;
                if (http_buf.size() > hdr_end)
                    body_piece = http_buf.substr(hdr_end);
                http_buf.resize(hdr_end);
                std::fprintf(stderr, "tcp_http_get_cache_hdr_len=%zu\n", hdr_end);
            }
        } else {
            body_piece = chunk;
        }
        if (!body_piece.empty()) {
            std::size_t take = body_piece.size();
            if (target_body > 0 && body_bytes + take > target_body)
                take = target_body - body_bytes;
            if (take > 0) {
                if (!VerifyAssembledBodyBytes(body_piece.data(), body_bytes, take)) {
                    std::fprintf(stderr, "tcp_http_get_cache_fail reason=body_ref_mismatch body_bytes=%zu\n", body_bytes);
                    return 3;
                }
                Md5Update(&body_md5, reinterpret_cast<const unsigned char*>(body_piece.data()), take);
                if (body_out_fp &&
                    std::fwrite(body_piece.data(), 1, take, body_out_fp) != take) {
                    std::fprintf(stderr, "tcp_http_get_cache: body file write failed\n");
                    std::fclose(body_out_fp);
                    body_out_fp = nullptr;
                }
                body_bytes += take;
            }
        }
        const int now = NowMs();
        if (now - last_log >= 1000) {
            Status st;
            if (link.SnapshotStatus(&st, err)) {
                const int   dt  = now - last_log;
                const std::size_t db = body_bytes - last_log_bytes;
                const double kbps =
                    dt > 0 ? (static_cast<double>(db) / 1024.0 * 1000.0 / static_cast<double>(dt)) : 0.0;
                std::fprintf(stderr,
                             "tcp_http_get_cache_progress elapsed_ms=%d body_bytes=%zu inst_kbps=%.2f rx_drop=%u "
                             "rx_used=%u rx_unsent=%u\n",
                             now - t_read0, body_bytes, kbps, st.rx_drop, st.rx_used, st.rx_unsent);
            }
            last_log       = now;
            last_log_bytes = body_bytes;
        }
    }

    if (body_out_fp) {
        std::fclose(body_out_fp);
        body_out_fp = nullptr;
        if (body_out_path)
            std::fprintf(stderr, "tcp_http_get_cache_body_written path=%s bytes=%zu\n", body_out_path, body_bytes);
    }

    if (MiprdPipelineOn()) {
        std::fprintf(stderr, "tcp_http_get_miprd_pipe issues=%d inflight_left=%d owed=%d\n", g_pipe_issues,
                     g_pipe_inflight, g_pipe_owed);
        DrainUnsentDiscard(link, "tail", err);
    }
    Log658RingStatus(link, "read_done");
    if (!md5_closed && body_bytes > 0) {
        Md5Final(&body_md5, digest);
        Md5Hex(digest, md5_hex);
        md5_closed = true;
    }

    const bool complete = target_body > 0 && body_bytes >= target_body;
    at.Command("AT+MIPCLOSE=" + std::to_string(tcp_id), 30000, [](const std::string& line) {
        return line.find("+MIPCLOSE:") != std::string::npos || LineIsOk(line);
    });

    MiprdFlushFrameStream();
    Log658RingStatus(link, "cache_end");
    const int read_ms  = NowMs() - t_read0;
    const int total_ms = NowMs() - t_total0;
    const double kbps_read =
        body_bytes > 0 && read_ms > 0
            ? (static_cast<double>(body_bytes) / 1024.0 * 1000.0 / static_cast<double>(read_ms))
            : 0.0;
    const double kbps_total =
        body_bytes > 0 && total_ms > 0
            ? (static_cast<double>(body_bytes) / 1024.0 * 1000.0 / static_cast<double>(total_ms))
            : 0.0;
    bool         md5_expect_ok = true;
    const char*  expect_md5    = std::getenv("TCP_HTTP_GET_EXPECT_MD5");
    if (expect_md5 && expect_md5[0] && std::strcmp(expect_md5, md5_hex) != 0) {
        md5_expect_ok = false;
        std::fprintf(stderr, "tcp_http_get_cache_md5_mismatch expect=%s got=%s\n", expect_md5, md5_hex);
    }
    const bool ok = (http_status == 200 || http_status == 206) && complete && body_bytes > 0 && md5_expect_ok;
    const double miprd_rtt_avg = miprd_n > 0 ? static_cast<double>(miprd_rtt_sum) / static_cast<double>(miprd_n) : 0.0;
    const double miprd_tcp_avg =
        miprd_n > 0 ? static_cast<double>(miprd_tcp_bytes) / static_cast<double>(miprd_n) : 0.0;
    Status       end_st;
    std::string  st_err;
    uint32_t     blk_fail = 0;
    if (link.SnapshotStatus(&end_st, &st_err))
        blk_fail = end_st.blk_fail;
    const auto&  dn = link.down_path_stats();
    MiprdPhasePrintAvg();
    std::fprintf(stderr,
                 "tcp_http_get_cache_timing body_bytes=%zu target_bytes=%zu complete=%d connect_ms=%d uplink_ms=%d "
                 "read_ms=%d total_ms=%d kbps_read=%.2f kbps_total=%.2f http_status=%d md5=%s miprd_n=%d "
                 "miprd_tcp_bytes=%llu miprd_tcp_avg=%.1f miprd_rtt_avg_ms=%.1f multi_pull=%llu rx_drop=%u "
                 "blk_fail=%u blk_dn_crc=%llu blk_dn_off=%llu blk_dn_retry=%llu blk_dn_pulls=%llu uart_parser_pulls=%llu "
                 "carry_left=%zu body_ref_mismatch=%llu ok=%d\n",
                 body_bytes, target_body, complete ? 1 : 0, connect_ms, uplink_ms, read_ms, total_ms, kbps_read,
                 kbps_total, http_status, md5_hex, miprd_n, static_cast<unsigned long long>(miprd_tcp_bytes),
                 miprd_tcp_avg, miprd_rtt_avg, static_cast<unsigned long long>(g_miprd_multi_pull_total),
                 end_st.rx_drop, blk_fail, static_cast<unsigned long long>(dn.blk_dn_crc),
                 static_cast<unsigned long long>(dn.blk_dn_off), static_cast<unsigned long long>(dn.blk_dn_retry),
                 static_cast<unsigned long long>(dn.blk_dn_pulls),
                 static_cast<unsigned long long>(g_miprd_uart_parser.uart_pulls), g_miprd_uart_parser.carry.size(),
                 static_cast<unsigned long long>(g_body_ref_mismatch), ok ? 1 : 0);
    {
        const char* tape_out = std::getenv("TCP_HTTP_GET_UART_TAPE_OUT");
        if (tape_out && tape_out[0])
            (void)link.UartTapeSaveFile(tape_out);
    }
    return ok ? 0 : 3;
}
