#include "ac658_at.hpp"

#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>

#include <sys/stat.h>

#include <time.h>

namespace Rv1106 {
namespace Ac658 {
namespace V2 {

void LogGapLine(const char* fmt, ...)
{
    char    buf[1200];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    std::fprintf(stderr, "%s\n", buf);
    std::fflush(stderr);
    // /tmp 是 tmpfs，只追加会一直吃内存。每 64 行看一次大小，超过上限改名成 .1 重开。
    // AC658_GAP_LOG_MAX 改上限（字节），测试用。
    static const long kMax = [] {
        const char* e = std::getenv("AC658_GAP_LOG_MAX");
        const long  v = e ? std::atol(e) : 0;
        return v > 0 ? v : 256L * 1024;
    }();
    static std::atomic<unsigned> n{0};  // 入队线程也会调
    if ((++n & 63u) == 0) {
        struct stat sb;
        if (stat("/tmp/ac658_gap.log", &sb) == 0 && sb.st_size > kMax)
            std::rename("/tmp/ac658_gap.log", "/tmp/ac658_gap.log.1");
    }
    FILE* fp = std::fopen("/tmp/ac658_gap.log", "a");
    if (!fp)
        return;
    std::fputs(buf, fp);
    std::fputc('\n', fp);
    std::fclose(fp);
}

long long GapMonoMs()
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return static_cast<long long>(ts.tv_sec) * 1000LL + ts.tv_nsec / 1000000LL;
}

namespace {

bool StartsWith(const std::string& s, const char* prefix)
{
    const std::size_t n = std::char_traits<char>::length(prefix);
    return s.size() >= n && s.compare(0, n, prefix) == 0;
}

std::string Trim(const std::string& s)
{
    std::size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t'))
        ++b;
    std::size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t'))
        --e;
    return s.substr(b, e - b);
}

bool ReadInt(const std::string& s, std::size_t* i, int* out)
{
    while (*i < s.size() && (s[*i] == ' ' || s[*i] == '\t'))
        ++(*i);
    if (*i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[*i])))
        return false;
    int v = 0;
    while (*i < s.size() && std::isdigit(static_cast<unsigned char>(s[*i]))) {
        v = v * 10 + (s[*i] - '0');
        ++(*i);
    }
    *out = v;
    return true;
}

bool SkipComma(const std::string& s, std::size_t* i)
{
    while (*i < s.size() && (s[*i] == ' ' || s[*i] == '\t'))
        ++(*i);
    if (*i >= s.size() || s[*i] != ',')
        return false;
    ++(*i);
    return true;
}

enum class Scan { kOk, kMore, kBad };

Scan ExpectComma(const std::string& s, std::size_t* i)
{
    while (*i < s.size() && (s[*i] == ' ' || s[*i] == '\t'))
        ++(*i);
    if (*i >= s.size())
        return Scan::kMore;
    if (s[*i] != ',')
        return Scan::kBad;
    ++(*i);
    return Scan::kOk;
}

Scan ExpectInt(const std::string& s, std::size_t* i, int* out)
{
    while (*i < s.size() && (s[*i] == ' ' || s[*i] == '\t'))
        ++(*i);
    if (*i >= s.size())
        return Scan::kMore;
    if (!std::isdigit(static_cast<unsigned char>(s[*i])))
        return Scan::kBad;
    int v = 0;
    while (*i < s.size() && std::isdigit(static_cast<unsigned char>(s[*i]))) {
        v = v * 10 + (s[*i] - '0');
        ++(*i);
    }
    *out = v;
    return Scan::kOk;
}

Scan ExpectQuoted(const std::string& s, std::size_t* i)
{
    while (*i < s.size() && (s[*i] == ' ' || s[*i] == '\t'))
        ++(*i);
    if (*i >= s.size())
        return Scan::kMore;
    if (s[*i] != '"')
        return Scan::kBad;
    ++(*i);
    while (*i < s.size()) {
        if (s[*i] == '\\') {
            if (*i + 1 >= s.size())
                return Scan::kMore;
            *i += 2;
            continue;
        }
        if (s[*i] == '"') {
            ++(*i);
            return Scan::kOk;
        }
        if (s[*i] == '\r' || s[*i] == '\n')
            return Scan::kBad;
        ++(*i);
    }
    return Scan::kMore;
}

// plen 窗口内的 \r\n 若后面是下一条 AT/URC/`>`，不能按长度把应答吃进载荷。
// >=0 是 \r 的下标；-2 没有；-1 像分隔符但后续字节还不够。
int BoundaryAfterCrlf(const std::string& buf, std::size_t q)
{
    static const char* kMarks[] = {"+MQTTURC:", "+MQTTPUB:", "+CME ERROR:", "+CMS ERROR:", "ERROR", "OK", ">",
                                   nullptr};
    if (q >= buf.size())
        return 0;
    bool prefix = false;
    for (int m = 0; kMarks[m]; ++m) {
        const std::string mark(kMarks[m]);
        const std::size_t have = mark.size() < buf.size() - q ? mark.size() : buf.size() - q;
        if (buf.compare(q, have, mark, 0, have) != 0)
            continue;
        if (have == mark.size())
            return 1;
        prefix = true;
    }
    return prefix ? 0 : -1;
}

int FindPublishCut(const std::string& buf, std::size_t begin, std::size_t end)
{
    const std::size_t lim = end < buf.size() ? end : buf.size();
    for (std::size_t p = begin; p + 1 < lim; ++p) {
        if (buf[p] != '\r' || buf[p + 1] != '\n')
            continue;
        std::size_t q = p;
        while (q < buf.size() && (buf[q] == '\r' || buf[q] == '\n') && q - p < 8)
            ++q;
        const int kind = BoundaryAfterCrlf(buf, q);
        if (kind == 1)
            return static_cast<int>(p);
        if (kind == 0 && buf.size() < end + 16)
            return -1;
    }
    return -2;
}

bool LoosePayloadMark(const std::string& buf, std::size_t begin, std::size_t end, std::size_t* pay, int* total, int* plen)
{
    const std::size_t lim = end < buf.size() ? end : buf.size();
    for (std::size_t p = begin; p < lim; ++p) {
        if (buf[p] != ',')
            continue;
        std::size_t i = p;
        int         t = 0;
        int         n = 0;
        int         seq = 0;
        if (ExpectComma(buf, &i) != Scan::kOk || ExpectInt(buf, &i, &t) != Scan::kOk ||
            ExpectComma(buf, &i) != Scan::kOk || ExpectInt(buf, &i, &n) != Scan::kOk ||
            ExpectComma(buf, &i) != Scan::kOk)
            continue;
        if (i + 1 >= buf.size() || buf[i] != 'B' || buf[i + 1] != ',')
            continue;
        std::size_t j = i + 2;
        if (ExpectInt(buf, &j, &seq) != Scan::kOk || j >= buf.size() || buf[j] != ',')
            continue;
        if (t < 0 || n < 0 || t > 65536 || n > 65536)
            continue;
        *pay   = i;
        *total = t;
        *plen  = n;
        return true;
    }
    return false;
}

std::size_t FindPublish(const std::string& buf)
{
    std::size_t pos = 0;
    while (pos < buf.size()) {
        const std::size_t at = buf.find("+MQTTURC:", pos);
        if (at == std::string::npos)
            return std::string::npos;
        std::size_t i = at + 9;
        while (i < buf.size() && (buf[i] == ' ' || buf[i] == '\t'))
            ++i;
        if (i + 9 <= buf.size() && buf.compare(i, 9, "\"publish\"") == 0)
            return at;
        std::size_t pay = 0;
        int         total = 0;
        int         plen = 0;
        const std::size_t window = at + 220 < buf.size() ? at + 220 : buf.size();
        if (LoosePayloadMark(buf, at, window, &pay, &total, &plen))
            return at;
        if (i >= buf.size() || (buf.find_first_of("\r\n", at) == std::string::npos && buf.size() < at + 80))
            return std::string::npos;
        pos = at + 9;
    }
    return std::string::npos;
}

}  // namespace

std::string EnsureCr(std::string cmd)
{
    if (cmd.empty() || cmd.back() != '\r')
        cmd.push_back('\r');
    return cmd;
}

bool LineIsOk(const std::string& line)
{
    return Trim(line) == "OK";
}

bool LineIsError(const std::string& line)
{
    const std::string t = Trim(line);
    return t == "ERROR" || StartsWith(t, "+CME ERROR") || StartsWith(t, "+CMS ERROR");
}

bool CpinReady(const std::string& line)
{
    return StartsWith(Trim(line), "+CPIN:") && line.find("READY") != std::string::npos;
}

bool CeregRegistered(const std::string& line)
{
    const std::string t = Trim(line);
    if (!StartsWith(t, "+CEREG:"))
        return false;
    const std::size_t comma = t.find(',');
    if (comma == std::string::npos)
        return false;
    std::size_t i = comma + 1;
    while (i < t.size() && (t[i] == ' ' || t[i] == '\t'))
        ++i;
    if (i >= t.size() || (t[i] != '1' && t[i] != '5'))
        return false;
    if (i + 1 < t.size() && std::isdigit(static_cast<unsigned char>(t[i + 1])))
        return false;
    return true;
}

bool MipcallHasIp(const std::string& line)
{
    const std::string t = Trim(line);
    if (!StartsWith(t, "+MIPCALL:"))
        return false;
    const std::size_t q = t.find('"');
    if (q == std::string::npos || q + 1 >= t.size())
        return false;
    return std::isdigit(static_cast<unsigned char>(t[q + 1])) != 0;
}

bool MqttStateUp(const std::string& line)
{
    const std::string t = Trim(line);
    if (!StartsWith(t, "+MQTT") || StartsWith(t, "+MQTTURC:"))
        return false;
    const std::size_t colon = t.find(':');
    if (colon == std::string::npos)
        return false;
    std::size_t i = colon + 1;
    while (i < t.size() && (t[i] == ' ' || t[i] == '\t'))
        ++i;
    if (i >= t.size() || t[i] != '2')
        return false;
    if (i + 1 < t.size() && std::isdigit(static_cast<unsigned char>(t[i + 1])))
        return false;
    return true;
}

bool ParseCsq(const std::string& line, int* rssi, int* ber)
{
    const std::string t = Trim(line);
    if (!StartsWith(t, "+CSQ:") || !rssi || !ber)
        return false;
    std::size_t i = 5;
    int         a = 0;
    int         b = 0;
    if (!ReadInt(t, &i, &a) || !SkipComma(t, &i) || !ReadInt(t, &i, &b))
        return false;
    if (a > 255)
        a = 255;
    if (b > 255)
        b = 255;
    *rssi = a;
    *ber  = b;
    return true;
}

bool ParseConnUrc(const std::string& line, int* state)
{
    const std::string t = Trim(line);
    if (!StartsWith(t, "+MQTTURC:") || t.find("\"conn\"") == std::string::npos || !state)
        return false;
    const std::size_t comma = t.rfind(',');
    if (comma == std::string::npos)
        return false;
    std::size_t i = comma + 1;
    int         v = 0;
    if (!ReadInt(t, &i, &v))
        return false;
    *state = v;
    return true;
}

bool ParseSuback(const std::string& line, int* code)
{
    const std::string t = Trim(line);
    if (!StartsWith(t, "+MQTTURC:") || t.find("\"suback\"") == std::string::npos || !code)
        return false;
    std::size_t i = t.find("\"suback\"");
    i += 8;
    int id = 0;
    int mid = 0;
    int c = 0;
    if (!SkipComma(t, &i) || !ReadInt(t, &i, &id) || !SkipComma(t, &i) || !ReadInt(t, &i, &mid) ||
        !SkipComma(t, &i) || !ReadInt(t, &i, &c))
        return false;
    *code = c;
    return true;
}

bool IsMqttPubAck(const std::string& line)
{
    return Trim(line).find("+MQTTPUB:") != std::string::npos && !StartsWith(Trim(line), "+MQTTURC:");
}

void AtParser::SetWantPrompt(bool on)
{
    want_prompt_ = on;
    if (on)
        Drain();
}

bool AtParser::TakePrompt()
{
    if (!want_prompt_ || buf_.empty())
        return false;
    std::size_t i = 0;
    while (i < buf_.size() && (buf_[i] == ' ' || buf_[i] == '\t' || buf_[i] == '\r' || buf_[i] == '\n'))
        ++i;
    if (i >= buf_.size() || buf_[i] != '>')
        return false;
    const std::size_t nl = buf_.find_first_of("\r\n");
    if (nl != std::string::npos && nl < i)
        return false;
    ++i;
    while (i < buf_.size() && (buf_[i] == ' ' || buf_[i] == '\t'))
        ++i;
    buf_.erase(0, i);
    ++prompts_;
    return true;
}

void AtParser::Feed(const std::string& bytes)
{
    buf_ += bytes;
    Drain();
}

void AtParser::Drain()
{
    http_pending_ = false;
    while (!buf_.empty()) {
        if (TakePrompt())
            continue;
        const std::size_t pub  = FindPublish(buf_);
        const std::size_t http = buf_.find("+MHTTPURC:");
        if (http != std::string::npos && (pub == std::string::npos || http < pub)) {
            if (http > 0) {
                const std::string head = buf_.substr(0, http);
                buf_.erase(0, http);
                const std::string rest = buf_;
                buf_                   = head;
                const bool saved_skip  = skip_pair_;
                const char saved_end   = last_end_;
                Drain();
                buf_       = rest;
                skip_pair_ = saved_skip;
                last_end_  = saved_end;
                continue;
            }
            const int used = TryHttp(0);
            if (used < 0) {
                http_pending_ = true;
                return;
            }
            if (used == 0) {
                buf_.erase(0, 10);
                continue;
            }
            buf_.erase(0, static_cast<std::size_t>(used));
            continue;
        }
        const std::size_t pub_only = pub;
        if (pub_only != std::string::npos) {
            if (pub > 0) {
                const std::string head = buf_.substr(0, pub);
                buf_.erase(0, pub);
                const std::string rest = buf_;
                buf_                   = head;
                const bool saved_skip  = skip_pair_;
                const char saved_end   = last_end_;
                Drain();
                buf_       = rest;
                skip_pair_ = saved_skip;
                last_end_  = saved_end;
                continue;
            }
            const int used = TryPublish(0);
            if (used < 0) {
                if (buf_.size() > 65536) {
                    const std::size_t n = buf_.find("+MQTTURC:", 9);
                    if (n != std::string::npos && n > 0)
                        buf_.erase(0, n);
                    else
                        buf_.erase(0, buf_.size() - 4096);
                    continue;
                }
                return;
            }
            if (used == 0) {
                buf_.erase(0, 1);
                continue;
            }
            buf_.erase(0, static_cast<std::size_t>(used));
            continue;
        }
        if (buf_.find("+MQTTURC:") != std::string::npos && buf_.find_first_of("\r\n") == std::string::npos &&
            buf_.size() < 64)
            return;
        std::size_t end = buf_.find_first_of("\r\n");
        if (end == std::string::npos)
            return;
        const char        mark = buf_[end];
        const std::string line = buf_.substr(0, end);
        buf_.erase(0, end + 1);
        if (skip_pair_ && line.empty() && mark != last_end_) {
            skip_pair_ = false;
            continue;
        }
        last_end_  = mark;
        skip_pair_ = true;
        if (line.empty())
            continue;
        if (want_prompt_ && Trim(line) == ">") {
            ++prompts_;
            continue;
        }
        // 关键字被打坏（+MQQTTURC / +MQTTURpubllish）时整行不会进 TryPublish，但 B,<seq>,<ms>, 还在。
        if (line.find("\"publish\"") != std::string::npos || line.find("+MQTTUR") != std::string::npos ||
            line.find("/down") != std::string::npos) {
            for (std::size_t p = 0; p + 4 < line.size(); ++p) {
                if (line[p] != 'B' || line[p + 1] != ',' ||
                    !std::isdigit(static_cast<unsigned char>(line[p + 2])))
                    continue;
                std::size_t j = p + 2;
                while (j < line.size() && std::isdigit(static_cast<unsigned char>(line[j])))
                    ++j;
                if (j >= line.size() || line[j] != ',')
                    continue;
                ++j;
                int digits = 0;
                while (j < line.size() && std::isdigit(static_cast<unsigned char>(line[j]))) {
                    ++digits;
                    ++j;
                }
                if (digits < 10 || j >= line.size() || line[j] != ',')
                    continue;
                PublishMsg recovered;
                recovered.payload = line.substr(p);
                pubs_.push_back(recovered);
                break;
            }
        }
        lines_.push_back(line);
        int state = -1;
        if (ParseConnUrc(line, &state)) {
            UrcMsg u;
            u.kind       = "conn";
            u.raw        = line;
            u.conn_state = state;
            urcs_.push_back(u);
        }
        int code = 0;
        if (ParseSuback(line, &code)) {
            UrcMsg u;
            u.kind = "suback";
            u.raw  = line;
            u.codes.push_back(code);
            urcs_.push_back(u);
        } else if (StartsWith(Trim(line), "+MQTTURC:") && line.find("\"publish\"") == std::string::npos &&
                   line.find("\"conn\"") == std::string::npos && line.find("\"suback\"") == std::string::npos) {
            UrcMsg u;
            u.raw = line;
            const std::size_t q1 = line.find('"');
            const std::size_t q2 = q1 == std::string::npos ? std::string::npos : line.find('"', q1 + 1);
            if (q1 != std::string::npos && q2 != std::string::npos)
                u.kind = line.substr(q1 + 1, q2 - q1 - 1);
            urcs_.push_back(u);
        }
    }
}

int AtParser::ResyncPublish(std::size_t pos)
{
    std::size_t pay = 0;
    int         total = 0;
    int         plen = 0;
    // 只在本行里找载荷。越过换行会把下一条 URC 的 ,plen,B, 当成这条，并把中间的 '>' 吃掉。
    const std::size_t nl = buf_.find("\r\n", pos);
    const std::size_t line_end = nl == std::string::npos ? buf_.size() : nl;
    const std::size_t window = pos + 240 < line_end ? pos + 240 : line_end;
    if (LoosePayloadMark(buf_, pos, window, &pay, &total, &plen))
        return TakePublishPiece(pos, 0, 0, total, plen, pay);
    // 头被打坏时不能跳到下一条 +MQTTURC：中间的 '>' / +MQTTPUB / OK 还要留给上行。
    const int cut = FindPublishCut(buf_, pos, buf_.size());
    if (cut == -1)
        return -1;
    std::size_t end = buf_.size();
    if (cut >= 0)
        end = static_cast<std::size_t>(cut);
    else {
        const std::size_t nl = buf_.find("\r\n", pos);
        if (nl == std::string::npos) {
            if (buf_.size() > pos + 4096)
                return static_cast<int>(buf_.size() - pos - 64);
            return -1;
        }
        if (buf_.size() < nl + 8)
            return -1;
        end = nl;
    }
    // 长度字段坏了但载荷里的 B,<seq>,<ms>, 还在，就按这条下行记下，避免假丢包。
    for (std::size_t p = pos; p + 4 < end; ++p) {
        if (buf_[p] != 'B' || buf_[p + 1] != ',' ||
            !std::isdigit(static_cast<unsigned char>(buf_[p + 2])))
            continue;
        std::size_t j = p + 2;
        while (j < end && std::isdigit(static_cast<unsigned char>(buf_[j])))
            ++j;
        if (j >= end || buf_[j] != ',')
            continue;
        ++j;
        int digits = 0;
        while (j < end && std::isdigit(static_cast<unsigned char>(buf_[j]))) {
            ++digits;
            ++j;
        }
        if (digits < 10 || j >= end || buf_[j] != ',')
            continue;
        PublishMsg msg;
        msg.payload.assign(buf_.data() + p, end - p);
        const std::size_t nl = msg.payload.find_first_of("\r\n");
        if (nl != std::string::npos)
            msg.payload.resize(nl);
        pubs_.push_back(msg);
        break;
    }
    if (end <= pos)
        return 0;
    return static_cast<int>(end - pos);
}

int AtParser::TryPublish(std::size_t pos)
{
    std::size_t i = pos + 9;
    while (i < buf_.size() && (buf_[i] == ' ' || buf_[i] == '\t'))
        ++i;
    if (i + 9 > buf_.size())
        return -1;
    if (buf_.compare(i, 9, "\"publish\"") != 0) {
        std::size_t pay = 0;
        int         loose_total = 0;
        int         loose_plen  = 0;
        const std::size_t window = pos + 220 < buf_.size() ? pos + 220 : buf_.size();
        if (!LoosePayloadMark(buf_, pos, window, &pay, &loose_total, &loose_plen))
            return ResyncPublish(pos);
        return TakePublishPiece(pos, 0, 0, loose_total, loose_plen, pay);
    }
    i += 9;
    int  cid   = 0;
    int  mid   = 0;
    int  total = 0;
    int  plen  = 0;
    Scan s     = ExpectComma(buf_, &i);
    if (s != Scan::kOk)
        return s == Scan::kMore ? -1 : ResyncPublish(pos);
    s = ExpectInt(buf_, &i, &cid);
    if (s != Scan::kOk)
        return s == Scan::kMore ? -1 : ResyncPublish(pos);
    s = ExpectComma(buf_, &i);
    if (s != Scan::kOk)
        return s == Scan::kMore ? -1 : ResyncPublish(pos);
    s = ExpectInt(buf_, &i, &mid);
    if (s != Scan::kOk)
        return s == Scan::kMore ? -1 : ResyncPublish(pos);
    s = ExpectComma(buf_, &i);
    if (s != Scan::kOk)
        return s == Scan::kMore ? -1 : ResyncPublish(pos);
    s = ExpectQuoted(buf_, &i);
    if (s != Scan::kOk)
        return s == Scan::kMore ? -1 : ResyncPublish(pos);
    s = ExpectComma(buf_, &i);
    if (s != Scan::kOk)
        return s == Scan::kMore ? -1 : ResyncPublish(pos);
    s = ExpectInt(buf_, &i, &total);
    if (s != Scan::kOk)
        return s == Scan::kMore ? -1 : ResyncPublish(pos);
    s = ExpectComma(buf_, &i);
    if (s != Scan::kOk)
        return s == Scan::kMore ? -1 : ResyncPublish(pos);
    s = ExpectInt(buf_, &i, &plen);
    if (s != Scan::kOk)
        return s == Scan::kMore ? -1 : ResyncPublish(pos);
    s = ExpectComma(buf_, &i);
    if (s != Scan::kOk)
        return s == Scan::kMore ? -1 : ResyncPublish(pos);
    if (plen < 0 || total < 0 || plen > 65536)
        return ResyncPublish(pos);
    return TakePublishPiece(pos, cid, mid, total, plen, i);
}

int AtParser::TakePublishPiece(std::size_t pos, int cid, int mid, int total, int plen, std::size_t pay)
{
    if (plen < 0 || total < 0 || plen > 65536 || pay > buf_.size())
        return ResyncPublish(pos);
    auto emit = [&](const Partial& part) {
        if (part.payload.empty())
            return;
        PublishMsg msg;
        msg.connect_id = cid;
        msg.mid        = mid;
        msg.total_len  = part.total;
        if (part.total >= 0 && part.payload.size() > static_cast<std::size_t>(part.total))
            msg.payload = part.payload.substr(0, static_cast<std::size_t>(part.total));
        else
            msg.payload = part.payload;
        pubs_.push_back(msg);
    };
    // QoS0 的 mid 都是 0。上一条声明 256 却只来了 148 时，下一条 B,seq 不能再拼进去，
    // 否则序号被截在上一条载荷里，主机把中间那条记成 loss_gap。
    auto bench_seq_at = [](const char* s, std::size_t n) -> int {
        if (!s || n < 4 || s[0] != 'B' || s[1] != ',')
            return -1;
        if (!std::isdigit(static_cast<unsigned char>(s[2])))
            return -1;
        int         v      = 0;
        std::size_t i      = 2;
        int         digits = 0;
        while (i < n && std::isdigit(static_cast<unsigned char>(s[i])) && digits < 8) {
            v = v * 10 + (s[i] - '0');
            ++i;
            ++digits;
        }
        if (digits < 1 || i >= n || s[i] != ',')
            return -1;
        return v;
    };
    const auto old = parts_.find(mid);
    if (old != parts_.end()) {
        const bool total_mismatch =
            old->second.total != total && (old->second.declared > 0 || !old->second.payload.empty());
        const int held = bench_seq_at(old->second.payload.data(), old->second.payload.size());
        const int incoming =
            pay < buf_.size() ? bench_seq_at(buf_.data() + pay, buf_.size() - pay) : -1;
        // 上一条可能是 B,,952 这种插了一个逗号的碎片，held 解析不出来，但下一条已经是新的 B,seq。
        const bool seq_split = incoming >= 0 && !old->second.payload.empty() && held != incoming;
        if (total_mismatch || seq_split) {
            emit(old->second);
            parts_.erase(old);
        }
    }
    const std::size_t plen_end = pay + static_cast<std::size_t>(plen);
    const int         cut      = FindPublishCut(buf_, pay, plen_end);
    if (cut == -1)
        return -1;
    std::size_t take  = 0;
    bool        early = false;
    if (cut >= 0) {
        take  = static_cast<std::size_t>(cut) - pay;
        early = true;
    } else if (buf_.size() < plen_end) {
        return -1;
    } else {
        take = static_cast<std::size_t>(plen);
    }
    Partial& part = parts_[mid];
    if (part.payload.empty() && part.declared == 0)
        part.total = total;
    part.declared += plen;
    part.payload.append(buf_.data() + pay, take);
    const bool done =
        part.total >= 0 && (static_cast<int>(part.payload.size()) >= part.total || part.declared >= part.total);
    if (done) {
        emit(part);
        parts_.erase(mid);
    }
    if (early)
        return static_cast<int>(static_cast<std::size_t>(cut) - pos);
    return static_cast<int>(pay + take - pos);
}

int AtParser::TryHttp(std::size_t pos)
{
    auto skip_ws = [&](std::size_t* i) {
        while (*i < buf_.size() && (buf_[*i] == ' ' || buf_[*i] == '\t'))
            ++(*i);
    };
    auto read_int = [&](std::size_t* i, int* out) {
        skip_ws(i);
        if (*i >= buf_.size() || !std::isdigit(static_cast<unsigned char>(buf_[*i])))
            return false;
        int v = 0;
        while (*i < buf_.size() && std::isdigit(static_cast<unsigned char>(buf_[*i]))) {
            v = v * 10 + (buf_[*i] - '0');
            ++(*i);
        }
        *out = v;
        return true;
    };
    auto skip_comma = [&](std::size_t* i) {
        skip_ws(i);
        if (*i >= buf_.size())
            return false;
        if (buf_[*i] != ',')
            return false;
        ++(*i);
        return true;
    };

    std::size_t i = pos + 10;
    skip_ws(&i);
    if (i >= buf_.size())
        return -1;
    if (buf_[i] != '"')
        return 0;
    ++i;
    const std::size_t kind_b = i;
    while (i < buf_.size() && buf_[i] != '"')
        ++i;
    if (i >= buf_.size())
        return -1;
    const std::string kind = buf_.substr(kind_b, i - kind_b);
    ++i;
    HttpMsg msg;
    msg.kind = kind;
    if (!skip_comma(&i) || !read_int(&i, &msg.id))
        return i < buf_.size() ? 0 : -1;
    if (kind == "err") {
        if (!skip_comma(&i) || !read_int(&i, &msg.code))
            return i < buf_.size() ? 0 : -1;
        https_.push_back(msg);
        return static_cast<int>(i - pos);
    }
    if (kind != "header" && kind != "content")
        return 0;
    int data_len = 0;
    if (kind == "header") {
        if (!skip_comma(&i) || !read_int(&i, &msg.code) || !skip_comma(&i) || !read_int(&i, &data_len))
            return i < buf_.size() ? 0 : -1;
        msg.cur_len = data_len;
    } else if (!skip_comma(&i) || !read_int(&i, &msg.content_len) || !skip_comma(&i) || !read_int(&i, &msg.sum_len) ||
               !skip_comma(&i) || !read_int(&i, &data_len)) {
        return i < buf_.size() ? 0 : -1;
    } else {
        msg.cur_len = data_len;
    }
    if (data_len < 0 || data_len > 16384)
        return 0;
    if (data_len > 0) {
        if (!skip_comma(&i))
            return i < buf_.size() ? 0 : -1;
        if (buf_.size() < i + static_cast<std::size_t>(data_len))
            return -1;
        msg.data = buf_.substr(i, static_cast<std::size_t>(data_len));
        i += static_cast<std::size_t>(data_len);
    }
    https_.push_back(msg);
    return static_cast<int>(i - pos);
}

bool AtParser::NextLine(std::string* line)
{
    if (lines_.empty() || !line)
        return false;
    *line = lines_.front();
    lines_.erase(lines_.begin());
    return true;
}

bool AtParser::NextPrompt()
{
    if (prompts_ <= 0)
        return false;
    --prompts_;
    return true;
}

bool AtParser::NextPublish(PublishMsg* msg)
{
    if (pubs_.empty() || !msg)
        return false;
    *msg = pubs_.front();
    pubs_.erase(pubs_.begin());
    return true;
}

bool AtParser::NextHttp(HttpMsg* msg)
{
    if (https_.empty() || !msg)
        return false;
    *msg = https_.front();
    https_.erase(https_.begin());
    return true;
}

bool AtParser::NextUrc(UrcMsg* urc)
{
    if (urcs_.empty() || !urc)
        return false;
    *urc = urcs_.front();
    urcs_.erase(urcs_.begin());
    return true;
}

void AtParser::DropPendingHttp()
{
    if (!http_pending_)
        return;
    // 只去掉开头的 "+MHTTPURC:"：剩下的半个头和半包正文成了一两行没人认的行，后面的行照常出来。
    if (buf_.compare(0, 10, "+MHTTPURC:") == 0)
        buf_.erase(0, 10);
    Drain();
}

void AtParser::Reset()
{
    *this = AtParser();
}

AtClient::AtClient(AtPort& port, std::function<int()> now_ms)
    : port_(port)
    , now_ms_(std::move(now_ms))
{
}

void AtClient::ResetWireMarks()
{
    wire_prompt_ms_ = -1;
    wire_pub_ms_    = -1;
    wire_ok_ms_     = -1;
    line_pub_ms_    = -1;
    line_ok_ms_     = -1;
}

void AtClient::Dispatch()
{
    const std::string pulled = port_.Pull();
    if (!pulled.empty() && now_ms_) {
        const int now = now_ms_();
        if (wire_prompt_ms_ < 0 &&
            (pulled.find("\n>") != std::string::npos || pulled.find("\r>") != std::string::npos))
            wire_prompt_ms_ = now;
        if (wire_pub_ms_ < 0 && pulled.find("+MQTTPUB:") != std::string::npos)
            wire_pub_ms_ = now;
        if (wire_ok_ms_ < 0 && (pulled.find("\r\nOK") != std::string::npos || pulled.find("\nOK") != std::string::npos))
            wire_ok_ms_ = now;
    }
    parser_.Feed(pulled);
    // 模组在发一条 +MHTTPURC 正文的半路复位时，这一包剩下的字节永远不会来，解析器会一直等，
    // 把后面的 +MATREADY、OK 全当成正文吞掉。正常一包几十毫秒就收全，所以卡着半包又连续 2 s
    // 没有新字节，就丢掉这半包。
    if (now_ms_) {
        constexpr int kHttpQuietDropMs = 2000;
        const int     now              = now_ms_();
        if (!parser_.HttpPending()) {
            http_quiet_since_ = -1;
        } else if (!pulled.empty() || http_quiet_since_ < 0) {
            http_quiet_since_ = now;
        } else if (now - http_quiet_since_ >= kHttpQuietDropMs) {
            LogGapLine("ac658_at http_urc_dropped quiet_ms=%d mono_ms=%lld", now - http_quiet_since_, GapMonoMs());
            parser_.DropPendingHttp();
            http_quiet_since_ = -1;
        }
    }
    PublishMsg pub;
    while (parser_.NextPublish(&pub)) {
        if (on_pub_)
            on_pub_(pub);
    }
    HttpMsg http;
    while (parser_.NextHttp(&http)) {
        if (on_http_)
            on_http_(http);
    }
    UrcMsg urc;
    while (parser_.NextUrc(&urc)) {
        if (on_urc_)
            on_urc_(urc);
    }
    std::string line;
    while (parser_.NextLine(&line)) {
        NoteLine(line);
        lines_.push_back(line);
    }
    if (on_batch_)
        on_batch_();
}

void AtClient::Pump()
{
    PumpWait(20);
}

void AtClient::PumpWait(int wait_ms)
{
    std::string err;
    if (wait_ms < 0)
        wait_ms = 0;
    port_.Poll(wait_ms, &err);
    Dispatch();
}

void AtClient::DiscardPendingLines()
{
    lines_.clear();
}

void AtClient::ResetParser()
{
    parser_.Reset();
    lines_.clear();
    http_quiet_since_ = -1;
}

bool AtClient::TakeErrorLine(std::string* line)
{
    for (auto it = lines_.begin(); it != lines_.end(); ++it) {
        if (!LineIsError(*it))
            continue;
        if (line)
            *line = Trim(*it);
        lines_.erase(it);
        return true;
    }
    return false;
}

bool AtClient::WriteRaw(const std::string& data, std::string* err)
{
    return port_.Write(data, err);
}

bool AtClient::TakePrompt()
{
    return parser_.NextPrompt();
}

void AtClient::SetWantPrompt(bool on)
{
    parser_.SetWantPrompt(on);
}

bool AtClient::WaitPrompt(int timeout_ms, int poll_ms)
{
    parser_.SetWantPrompt(true);
    const int   start = now_ms_ ? now_ms_() : 0;
    bool        found = false;
    std::string err;
    while (!now_ms_ || now_ms_() - start <= timeout_ms) {
        if (parser_.NextPrompt()) {
            found = true;
            break;
        }
        const int wait = port_.TxPending() ? 0 : (now_ms_ && now_ms_() - start < 300 ? poll_ms : 20);
        if (!port_.Poll(wait, &err))
            break;
        Dispatch();
        if (parser_.NextPrompt()) {
            found = true;
            break;
        }
        if (!now_ms_)
            break;
    }
    parser_.SetWantPrompt(false);
    return found;
}

void AtClient::NoteLine(const std::string& line)
{
    const std::string t = Trim(line);
    if (now_ms_) {
        const int now = now_ms_();
        if (line_pub_ms_ < 0 && t.find("+MQTTPUB:") != std::string::npos && !StartsWith(t, "+MQTTURC:"))
            line_pub_ms_ = now;
        if (line_ok_ms_ < 0 && t == "OK")
            line_ok_ms_ = now;
    }
    if (StartsWith(t, "+CME ERROR") || StartsWith(t, "+CMS ERROR")) {
        saw_cme_  = true;
        cme_code_ = -1;
        const std::size_t colon = t.find(':');
        std::size_t       i     = colon == std::string::npos ? t.size() : colon + 1;
        while (i < t.size() && (t[i] == ' ' || t[i] == '\t'))
            ++i;
        if (i < t.size() && std::isdigit(static_cast<unsigned char>(t[i]))) {
            int v = 0;
            while (i < t.size() && std::isdigit(static_cast<unsigned char>(t[i]))) {
                v = v * 10 + (t[i] - '0');
                ++i;
            }
            cme_code_ = v;
        }
    }
    if (t == "+MATREADY") {
        matready_ = true;
        ++matready_n_;
    }
    int rssi = 0;
    int ber  = 0;
    if (ParseCsq(line, &rssi, &ber)) {
        rssi_     = rssi;
        ber_      = ber;
        have_csq_ = true;
    }
}

void AtClient::ClearCme()
{
    saw_cme_  = false;
    cme_code_ = -1;
}

AtStatus AtClient::Command(const std::string& cmd, int timeout_ms,
                           const std::function<bool(const std::string&)>& ok_line)
{
    AtStatus st;
    ClearCme();
    last_detail_.clear();
    lines_.clear();
    while (parser_.NextPrompt()) {
    }
    std::string err;
    if (!port_.Write(EnsureCr(cmd), &err)) {
        st.detail = err.empty() ? "write failed" : err;
        last_detail_ = st.detail;
        return st;
    }
    const int start = now_ms_ ? now_ms_() : 0;
    while (!now_ms_ || now_ms_() - start <= timeout_ms) {
        if (!port_.Poll(port_.TxPending() ? 0 : 20, &err)) {
            st.detail    = err.empty() ? "poll failed" : err;
            last_detail_ = st.detail;
            return st;
        }
        Dispatch();
        while (!lines_.empty()) {
            const std::string line = lines_.front();
            lines_.erase(lines_.begin());
            if (ok_line && ok_line(line)) {
                st.ok        = true;
                st.saw_cme   = saw_cme_;
                last_detail_ = line;
                return st;
            }
        }
        if (!now_ms_)
            break;
    }
    st.ok      = false;
    st.saw_cme = saw_cme_;
    st.detail  = saw_cme_ ? "timeout, saw CME/CMS ERROR" : "timeout";
    last_detail_ = st.detail;
    return st;
}

AtStatus AtClient::WaitLine(int timeout_ms, const std::function<bool(const std::string&)>& ok_line, int poll_ms)
{
    AtStatus    st;
    const int   start = now_ms_ ? now_ms_() : 0;
    std::string err;
    while (!now_ms_ || now_ms_() - start <= timeout_ms) {
        while (!lines_.empty()) {
            const std::string line = lines_.front();
            lines_.erase(lines_.begin());
            if (ok_line && ok_line(line)) {
                st.ok        = true;
                last_detail_ = line;
                return st;
            }
        }
        const int wait = port_.TxPending() ? 0 : (now_ms_ && now_ms_() - start < 300 ? poll_ms : 20);
        if (!port_.Poll(wait, &err)) {
            st.detail    = err.empty() ? "poll failed" : err;
            last_detail_ = st.detail;
            return st;
        }
        Dispatch();
        if (!now_ms_)
            break;
    }
    st.detail    = "timeout";
    last_detail_ = st.detail;
    return st;
}

AtStatus AtClient::TakeLine(const std::function<bool(const std::string&)>& ok_line)
{
    AtStatus st;
    while (!lines_.empty()) {
        const std::string line = lines_.front();
        lines_.erase(lines_.begin());
        if (ok_line && ok_line(line)) {
            st.ok        = true;
            last_detail_ = line;
            return st;
        }
    }
    st.detail = "no line";
    return st;
}

AtStatus AtClient::Retry(const std::string& cmd, int timeout_ms, int tries,
                         const std::function<bool(const std::string&)>& ok_line)
{
    AtStatus last;
    if (tries < 1)
        tries = 1;
    for (int i = 0; i < tries; ++i) {
        last = Command(cmd, timeout_ms, ok_line);
        if (last.ok)
            return last;
    }
    if (last.saw_cme && last.detail.find("CME") == std::string::npos)
        last.detail += ", saw CME/CMS ERROR";
    last_detail_ = last.detail;
    return last;
}

}  // namespace V2
}  // namespace Ac658
}  // namespace Rv1106
