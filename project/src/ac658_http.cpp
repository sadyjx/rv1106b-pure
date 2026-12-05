#include "ac658_http.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>

namespace Rv1106 {
namespace Ac658 {
namespace V2 {

namespace {

// 模组侧超时（AT+MHTTPCFG="timeout"）。默认连接 60s、回应 0（不超时）：服务器不回时实例一直忙。
constexpr int kConnTimeoutS = 20;
constexpr int kRspTimeoutS  = 30;
// 主机侧兜底，比模组两个超时之和多 10s，让模组先报 "err"。以前是 90s。
constexpr int kWaitBodyMs = (kConnTimeoutS + kRspTimeoutS + 10) * 1000;

bool LineDone(const std::string& line)
{
    return LineIsOk(line) || LineIsError(line);
}

AtStatus Fail(const std::string& detail)
{
    AtStatus st;
    st.detail = detail;
    return st;
}

bool ParseCreate(const std::string& line, int* id)
{
    const std::string key = "+MHTTPCREATE:";
    const std::size_t at  = line.find(key);
    if (at == std::string::npos || !id)
        return false;
    std::size_t i = at + key.size();
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t'))
        ++i;
    if (i >= line.size() || !std::isdigit(static_cast<unsigned char>(line[i])))
        return false;
    int v = 0;
    while (i < line.size() && std::isdigit(static_cast<unsigned char>(line[i]))) {
        v = v * 10 + (line[i] - '0');
        ++i;
    }
    *id = v;
    return true;
}

}  // namespace

bool SplitHttpUrl(const std::string& url, std::string* origin, std::string* path)
{
    const std::size_t sch = url.find("://");
    if (sch == std::string::npos || !origin || !path)
        return false;
    const std::size_t slash = url.find('/', sch + 3);
    if (slash == std::string::npos) {
        *origin = url;
        *path   = "/";
        return true;
    }
    *origin = url.substr(0, slash);
    *path   = url.substr(slash);
    if (path->empty())
        *path = "/";
    return true;
}

bool JsonStringField(const std::string& json, const char* key, std::string* out)
{
    if (!key || !out)
        return false;
    const std::string pat = std::string("\"") + key + "\":";
    std::size_t       at  = json.find(pat);
    if (at == std::string::npos)
        return false;
    at += pat.size();
    while (at < json.size() && (json[at] == ' ' || json[at] == '\t'))
        ++at;
    if (at >= json.size() || json[at] != '"')
        return false;
    ++at;
    out->clear();
    while (at < json.size()) {
        const char c = json[at++];
        if (c == '"')
            return true;
        if (c != '\\' || at >= json.size()) {
            out->push_back(c);
            continue;
        }
        const char e = json[at++];
        if (e == 'u' && at + 4 <= json.size()) {
            int cp = 0;
            for (int k = 0; k < 4; ++k) {
                const char h = json[at++];
                cp <<= 4;
                if (h >= '0' && h <= '9')
                    cp += h - '0';
                else if (h >= 'a' && h <= 'f')
                    cp += h - 'a' + 10;
                else if (h >= 'A' && h <= 'F')
                    cp += h - 'A' + 10;
                else
                    return false;
            }
            if (cp < 0x80)
                out->push_back(static_cast<char>(cp));
            else if (cp < 0x800) {
                out->push_back(static_cast<char>(0xC0 | (cp >> 6)));
                out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            } else {
                out->push_back(static_cast<char>(0xE0 | (cp >> 12)));
                out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
            continue;
        }
        if (e == 'n')
            out->push_back('\n');
        else if (e == 'r')
            out->push_back('\r');
        else if (e == 't')
            out->push_back('\t');
        else
            out->push_back(e);
    }
    return false;
}

HttpSession::HttpSession(AtClient& at)
    : at_(at)
{
    at_.OnHttp([this](const HttpMsg& msg) {
        if (!cur_)
            return;
        if (msg.kind == "header") {
            cur_->status = msg.code;
            cur_->header = msg.data;
        } else if (msg.kind == "content") {
            cur_->content_len = msg.content_len;
            if (sink_) {
                cur_->received += static_cast<long long>(msg.data.size());
                if (!sink_(msg.data) && !cur_->urc_err) {
                    cur_->urc_err = -1;
                    cur_->detail  = "download sink failed";
                }
            } else {
                cur_->body += msg.data;
            }
            if (msg.content_len > 0 && msg.sum_len >= msg.content_len)
                cur_->ok = true;
            if (msg.content_len == 0 && msg.cur_len == 0)
                cur_->ok = true;
        } else if (msg.kind == "err") {
            cur_->urc_err = msg.code;
            cur_->detail  = "http urc err " + std::to_string(msg.code);
        }
    });
}

HttpSession::~HttpSession()
{
    at_.OnHttp(nullptr);
}

void HttpSession::Delete(int id)
{
    if (id < 0)
        return;
    // 删不掉就占着实例（0–3 共 4 个），之后 MHTTPCREATE 报 651。实例忙（653）时等一下再删。
    for (int attempt = 1; attempt <= 3; ++attempt) {
        const AtStatus st = at_.Command("AT+MHTTPDEL=" + std::to_string(id), 5000, LineDone);
        if (st.ok && LineIsOk(at_.LastDetail()))
            return;
        LogGapLine("ac658_http_del id=%d try=%d ok=0 cme=%d detail=%s mono_ms=%lld", id, attempt, at_.CmeCode(),
                   st.ok ? "error" : "timeout", GapMonoMs());
        const int until = at_.Now() + 500;
        while (at_.Now() < until)
            at_.PumpWait(20);
    }
}

AtStatus HttpSession::Create(const std::string& origin, HttpResult* out)
{
    for (int attempt = 1; attempt <= 2; ++attempt) {
        int id = -1;
        // 等到 OK 或报错再返回：不在 +MHTTPCREATE 行就走，免得这条的 OK 落到下一条命令头上；
        // 报错也不再空等满 10s。
        AtStatus st = at_.Command("AT+MHTTPCREATE=\"" + origin + "\"", 10000, [&](const std::string& line) {
            (void)ParseCreate(line, &id);
            return LineDone(line);
        });
        if (st.ok && id >= 0 && LineIsOk(at_.LastDetail())) {
            out->id = id;
            const AtStatus ts = at_.Command("AT+MHTTPCFG=\"timeout\"," + std::to_string(id) + "," +
                                                std::to_string(kConnTimeoutS) + "," + std::to_string(kRspTimeoutS),
                                            5000, LineDone);
            if (!ts.ok || !LineIsOk(at_.LastDetail()))
                LogGapLine("ac658_http_cfg id=%d timeout_ok=0 cme=%d mono_ms=%lld", id, at_.CmeCode(), GapMonoMs());
            return st;
        }
        out->cme = at_.CmeCode();
        LogGapLine("ac658_http_create try=%d ok=0 id=%d cme=%d mono_ms=%lld", attempt, id, out->cme, GapMonoMs());
        if (id >= 0)
            Delete(id);
        if (out->cme == 651) {
            // 无空闲实例：前面有实例没删掉。只有这条线程在传图时用 HTTP，全删了再建。
            for (int i = 0; i < 4; ++i)
                (void)at_.Command("AT+MHTTPDEL=" + std::to_string(i), 2000, LineDone);
        } else {
            const int until = at_.Now() + 300;
            while (at_.Now() < until)
                at_.PumpWait(20);
        }
    }
    out->detail = out->cme >= 0 ? "create cme " + std::to_string(out->cme) : "create failed";
    return Fail(out->detail);
}

AtStatus HttpSession::WaitBody(int timeout_ms, HttpResult* out, const std::function<void(HttpGapStats*)>& while_waiting,
                               HttpGapStats* stats, const std::function<bool()>& stop)
{
    HttpGapStats local;
    if (!stats)
        stats = &local;
    const int start = at_.Now();
    while (at_.Now() - start <= timeout_ms) {
        if (stop && stop())
            return Fail("stopped");
        // 有回调时由它按 BLK_DN 抽下行（回应约 0.5KB，按 XFER 一拍 47B 要收 0.4s），这里只短等。
        // 等过 3s 多半是网差或服务器慢，放慢到 40ms 一圈，MQTT 仍在约 0.1s 内处理，少占 SPI 和 CPU。
        at_.PumpWait(!while_waiting ? 20 : (at_.Now() - start < 3000 ? 5 : 40));
        if (out->urc_err)
            return Fail(out->detail.empty() ? "http urc err" : out->detail);
        if (out->ok && out->status > 0)
            return AtStatus{true, false, {}};
        if (out->ok && at_.Now() - start > 500 && out->status == 0)
            return AtStatus{true, false, {}};
        if (while_waiting)
            while_waiting(stats);
    }
    if (out->status > 0 && !out->body.empty()) {
        out->ok = true;
        return AtStatus{true, false, {}};
    }
    return Fail("http response timeout");
}

AtStatus HttpSession::Exchange(const std::string& url, int method, const std::string* body, HttpResult* out,
                               const std::string& content_type)
{
    if (!out)
        return Fail("no result");
    *out = HttpResult();
    cur_ = out;
    std::string origin;
    std::string path;
    if (!SplitHttpUrl(url, &origin, &path) || path.find('"') != std::string::npos) {
        cur_ = nullptr;
        return Fail("bad url");
    }
    AtStatus st = Create(origin, out);
    if (!st.ok) {
        cur_ = nullptr;
        return Fail(out->detail);
    }
    const int id = out->id;
    if (!content_type.empty()) {
        if (content_type.find('"') != std::string::npos || content_type.find('\\') != std::string::npos) {
            out->detail = "bad content type";
            Delete(id);
            cur_        = nullptr;
            return Fail(out->detail);
        }
        st = at_.Command("AT+MHTTPCFG=\"header\"," + std::to_string(id) + ",\"" + content_type + "\"", 5000, LineIsOk);
        if (!st.ok) {
            out->detail = "header cfg failed";
            Delete(id);
            cur_        = nullptr;
            return Fail(out->detail);
        }
    }
    if (body) {
        std::string err;
        at_.DiscardPendingLines();
        const std::string cmd =
            "AT+MHTTPCONTENT=" + std::to_string(id) + ",0," + std::to_string(body->size());
        if (!at_.WriteRaw(EnsureCr(cmd), &err) || !at_.WaitPrompt(5000)) {
            out->detail = "no > prompt";
            Delete(id);
            cur_ = nullptr;
            return Fail(out->detail);
        }
        if (!at_.WriteRaw(*body, &err)) {
            out->detail = err.empty() ? "write failed" : err;
            Delete(id);
            cur_ = nullptr;
            return Fail(out->detail);
        }
        st = at_.WaitLine(10000, LineIsOk);
        if (!st.ok) {
            out->detail = "content not accepted";
            Delete(id);
            cur_ = nullptr;
            return Fail(out->detail);
        }
    }
    st = at_.Command("AT+MHTTPREQUEST=" + std::to_string(id) + "," + std::to_string(method) + ",0,\"" + path + "\"",
                     15000, LineIsOk);
    if (!st.ok) {
        out->cme    = at_.CmeCode();
        out->detail = out->cme >= 0 ? "request cme " + std::to_string(out->cme) : "request failed";
        Delete(id);
        cur_ = nullptr;
        return Fail(out->detail);
    }
    st = WaitBody(body && body->size() > 1500 ? kWaitBodyMs : 45000, out);
    Delete(id);
    cur_ = nullptr;
    if (!st.ok)
        out->detail = st.detail;
    return st;
}

AtStatus HttpSession::PostChunked(const std::string& url, const std::string& body, HttpResult* out,
                                  const HttpChunkOpts& opts)
{
    if (!out)
        return Fail("no result");
    *out = HttpResult();
    cur_ = out;
    std::string origin;
    std::string path;
    if (!SplitHttpUrl(url, &origin, &path) || path.find('"') != std::string::npos) {
        cur_ = nullptr;
        return Fail("bad url");
    }
    int chunk = opts.chunk;
    if (chunk < 1 || chunk > kHttpAtChunkMax)
        chunk = kHttpAtChunkMax;

    AtStatus st = Create(origin, out);
    if (!st.ok) {
        cur_ = nullptr;
        return Fail(out->detail);
    }
    const int id = out->id;
    if (!opts.content_type.empty()) {
        if (opts.content_type.find('"') != std::string::npos || opts.content_type.find('\\') != std::string::npos) {
            out->detail = "bad content type";
            Delete(id);
            cur_ = nullptr;
            return Fail(out->detail);
        }
        st = at_.Command("AT+MHTTPCFG=\"header\"," + std::to_string(id) + ",\"" + opts.content_type + "\"", 5000,
                         LineIsOk);
        if (!st.ok) {
            out->detail = "header cfg failed";
            Delete(id);
            cur_ = nullptr;
            return Fail(out->detail);
        }
    }

    std::size_t off    = 0;
    int         chunks = 0;
    int         up_gap = 0;
    int         down_gap = 0;
    int         down_nosend = 0;
    int         down_defer = 0;
    int         up_req = 0;
    int         down_req = 0;
    const int   chunks_plan =
        static_cast<int>((body.size() + static_cast<std::size_t>(chunk) - 1) / static_cast<std::size_t>(chunk));
    const long long t_begin = GapMonoMs();
    LogGapLine("ac658_http_begin bytes=%zu chunks_plan=%d chunk=%d mono_ms=%lld", body.size(), chunks_plan, chunk,
               t_begin);
    auto finish = [&](AtStatus s) {
        if (!s.ok && out->detail.empty())
            out->detail = s.detail.empty() ? "failed" : s.detail;
        std::string reason = out->detail.empty() ? "-" : out->detail;
        for (char& c : reason) {
            if (c == ' ' || c == '\n' || c == '\r')
                c = '_';
        }
        std::string url_field;
        JsonStringField(out->body, "url", &url_field);
        LogGapLine(
            "ac658_http_end ok=%d status=%d cme=%d urc_err=%d chunks=%d up_gap=%d down_gap=%d down_nosend=%d "
            "down_defer=%d up_req=%d down_req=%d ms=%lld reason=%s url=%s mono_ms=%lld",
            s.ok && out->status == 200 ? 1 : 0, out->status, out->cme, out->urc_err, chunks, up_gap, down_gap,
            down_nosend, down_defer, up_req, down_req, GapMonoMs() - t_begin, reason.c_str(),
            url_field.empty() ? "-" : url_field.c_str(), GapMonoMs());
        cur_ = nullptr;
        return s;
    };
    const int   content_t0 = at_.Now();
    auto        log_content = [&](int ok) {
        const int        content_ms = at_.Now() - content_t0;
        const long long  bps = content_ms > 0 ? (static_cast<long long>(body.size()) * 1000) / content_ms : 0;
        // MHTTPREQUEST 第三个参数固定为 0：Content-Length，不是 Transfer-Encoding: chunked。
        std::fprintf(stderr,
                     "http_at_content bytes=%zu chunks=%d chunk_max=%d chunked=0 content_ok=%d content_ms=%d "
                     "content_Bps=%lld\n",
                     body.size(), chunks, chunk, ok, content_ms, bps);
    };
    while (off < body.size()) {
        if (opts.stop && opts.stop()) {
            out->detail = "stopped";
            log_content(0);
            Delete(id);
            return finish(Fail(out->detail));
        }
        const std::size_t n   = std::min(body.size() - off, static_cast<std::size_t>(chunk));
        const int         eof = (off + n >= body.size()) ? 0 : 1;
        std::string       err;
        at_.DiscardPendingLines();
        const std::string cmd = "AT+MHTTPCONTENT=" + std::to_string(id) + "," + std::to_string(eof) + "," +
                                std::to_string(n);
        // 每片都等 '>' 和 OK，模组几毫秒就回。按 Poll(20) 的节拍一片要白等约 100ms。
        if (!at_.WriteRaw(EnsureCr(cmd), &err) || !at_.WaitPrompt(5000, 2)) {
            out->detail = "no > prompt";
            log_content(0);
            Delete(id);
            return finish(Fail(out->detail));
        }
        if (!at_.WriteRaw(body.substr(off, n), &err)) {
            out->detail = err.empty() ? "write failed" : err;
            log_content(0);
            Delete(id);
            return finish(Fail(out->detail));
        }
        if (opts.after_body && !opts.after_body(static_cast<int>(n), &err)) {
            out->detail = err.empty() ? "after body failed" : err;
            log_content(0);
            Delete(id);
            return finish(Fail(out->detail));
        }
        st = at_.WaitLine(10000, LineIsOk, 2);
        if (!st.ok) {
            out->detail = "content not accepted";
            log_content(0);
            Delete(id);
            return finish(Fail(out->detail));
        }
        off += n;
        ++chunks;
        LogGapLine("ac658_http_piece piece=%d eof=%d bytes=%zu mono_ms=%lld", chunks, eof, n, GapMonoMs());
        if (off < body.size() && opts.between_chunks) {
            HttpGapStats gap;
            opts.between_chunks(chunks, &gap);
            up_gap += gap.up;
            down_gap += gap.down;
            down_nosend += gap.down_nosend;
            down_defer += gap.down_defer;
            LogGapLine("ac658_http_gap after_piece=%d up=%d down=%d down_nosend=%d down_defer=%d mono_ms=%lld", chunks,
                       gap.up, gap.down, gap.down_nosend, gap.down_defer, GapMonoMs());
        }
    }
    log_content(1);

    if (opts.stop && opts.stop()) {
        out->detail = "stopped";
        Delete(id);
        return finish(Fail(out->detail));
    }
    std::fprintf(stderr, "http_at_request method=2 chunked=0\n");
    st = at_.Command("AT+MHTTPREQUEST=" + std::to_string(id) + ",2,0,\"" + path + "\"", 15000, LineIsOk);
    if (!st.ok) {
        out->cme    = at_.CmeCode();
        out->detail = out->cme >= 0 ? "request cme " + std::to_string(out->cme) : "request failed";
        Delete(id);
        return finish(Fail(out->detail));
    }
    HttpGapStats wait;
    const int    wait_t0 = at_.Now();
    st = WaitBody(body.size() > 1500 ? kWaitBodyMs : 45000, out, opts.while_waiting, &wait, opts.stop);
    up_req   = wait.up;
    down_req = wait.down;
    LogGapLine("ac658_http_wait ok=%d up=%d down=%d down_nosend=%d down_defer=%d ms=%d mono_ms=%lld", st.ok ? 1 : 0,
               wait.up, wait.down, wait.down_nosend, wait.down_defer, at_.Now() - wait_t0, GapMonoMs());
    Delete(id);
    if (!st.ok && out->detail.empty())
        out->detail = st.detail.empty() ? "body failed" : st.detail;
    return finish(st);
}

AtStatus HttpSession::Download(const std::string& url, HttpResult* out, const HttpDownloadOpts& opts)
{
    if (!out || !opts.sink)
        return Fail("no result or sink");
    *out = HttpResult();
    const unsigned boots        = at_.MatReadyCount();
    bool           module_reset = false;
    std::string origin;
    std::string path;
    if (!SplitHttpUrl(url, &origin, &path) || path.find('"') != std::string::npos)
        return Fail("bad url");
    cur_        = out;
    AtStatus st = Create(origin, out);
    if (!st.ok) {
        cur_ = nullptr;
        return Fail(out->detail);
    }
    const int         id  = out->id;
    const std::string ids = std::to_string(id);
    const auto        cfg = [&](const std::string& args) {
        const AtStatus cs = at_.Command("AT+MHTTPCFG=" + args, 5000, LineDone);
        return cs.ok && LineIsOk(at_.LastDetail());
    };
    if (origin.compare(0, 8, "https://") == 0 && !cfg("\"ssl\"," + ids + ",1,0")) {
        out->cme    = at_.CmeCode();
        out->detail = "ssl cfg cme " + std::to_string(out->cme);
        Delete(id);
        cur_ = nullptr;
        return Fail(out->detail);
    }
    if (opts.fragment_size > 0 &&
        !cfg("\"fragment\"," + ids + "," + std::to_string(opts.fragment_size) + "," + std::to_string(opts.fragment_ms)))
        LogGapLine("ac658_http_cfg id=%d fragment_ok=0 cme=%d mono_ms=%lld", id, at_.CmeCode(), GapMonoMs());
    sink_ = opts.sink;
    st    = at_.Command("AT+MHTTPREQUEST=" + ids + ",1,0,\"" + path + "\"", 15000, LineIsOk);
    if (!st.ok) {
        out->cme    = at_.CmeCode();
        out->detail = out->cme >= 0 ? "request cme " + std::to_string(out->cme) : "request failed";
    } else {
        const int start   = at_.Now();
        int       last_t  = start;
        int       last_pr = start;
        long long last_n  = 0;
        while (true) {
            if (opts.pump)
                opts.pump();
            at_.PumpWait(2);
            // 模组中途复位：实例已经没了，剩下的正文不会来，也不用再 MHTTPTERM / MHTTPDEL。
            if (at_.MatReadyCount() != boots) {
                module_reset = true;
                out->detail  = "module rebooted";
                st           = Fail(out->detail);
                break;
            }
            if (out->urc_err) {
                st = Fail(out->detail.empty() ? "http urc err" : out->detail);
                break;
            }
            if (out->ok) {
                st = AtStatus{true, false, {}};
                break;
            }
            const int now = at_.Now();
            if (out->received != last_n) {
                last_n = out->received;
                last_t = now;
            }
            if (now - last_t > opts.idle_timeout_ms) {
                st = Fail("download stalled");
                break;
            }
            if (now - start > opts.total_timeout_ms) {
                st = Fail("download timeout");
                break;
            }
            if (opts.progress && now - last_pr >= 1000) {
                last_pr = now;
                opts.progress(out->received, out->content_len);
            }
        }
        if (!st.ok && !module_reset)
            (void)at_.Command("AT+MHTTPTERM=" + ids, 5000, LineDone);
    }
    sink_ = nullptr;
    if (!module_reset)
        Delete(id);
    cur_ = nullptr;
    if (st.ok && out->status != 200)
        st = Fail("http status " + std::to_string(out->status));
    if (!st.ok && out->detail.empty())
        out->detail = st.detail;
    return st;
}

AtStatus HttpSession::Get(const std::string& url, HttpResult* out)
{
    return Exchange(url, 1, nullptr, out);
}

AtStatus HttpSession::Post(const std::string& url, const std::string& body, HttpResult* out,
                           const std::string& content_type)
{
    return Exchange(url, 2, &body, out, content_type);
}

}  // namespace V2
}  // namespace Ac658
}  // namespace Rv1106
