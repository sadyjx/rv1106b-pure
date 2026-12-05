#include "ac658_dual.hpp"

#include "ac658_http.hpp"
#include "ac658_mqtt.hpp"
#include "ac658_v2_link.hpp"
#include "config.hpp"
#include "mqtt.hpp"
#include "utils.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <fstream>
#include <future>
#include <iostream>
#include <malloc.h>
#include <memory>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include <sys/statvfs.h>
#include <unistd.h>

// main.cc：WiFi 的云端 MQTT 是否连着（监控线程每 100 ms 刷新）。
bool WifiMqttConnected();

namespace Rv1106 {
namespace Ac658 {
namespace {

constexpr std::size_t kMqttQueueMax = 64;
constexpr std::size_t kHttpQueueMax = 4;  // 每张图的正文整张放在内存里，约 70 KB
constexpr std::size_t kDownQueueMax = 32;
// 积压策略：WiFi 的云端 MQTT 连着时，4G 那份下行先等 WiFi 处理，WiFi 处理过就丢；
// 等满 kDownHoldMs 还没被处理（WiFi 其实已经断了）才由 4G 执行。太旧的指令和图不再处理。
constexpr int kDownHoldMs   = 5000;
constexpr int kDownMaxAgeMs = 60000;
constexpr int kImgMaxAgeMs  = 300000;
// WiFi 在线时留着最近发出的上行和传失败的图；判出 WiFi 断开时，把最后一次确认在线之后的经 4G 补发。
constexpr int64_t     kReplayKeepMs = 120000;
constexpr std::size_t kReplayUpMax  = 128;
constexpr std::size_t kReplayImgMax = 4;
// OTA 下载时模组往串口吐数据的节奏（AT+MHTTPCFG="fragment"），环境变量 AC658_DL_FRAG=<字节>,<毫秒> 可改。
// 间隔 0 时模组满速吐（约 35 KB/s，改 921600 也不变），持续约 300 s 模组自己复位（10-26 实测 9 次里 8 次，
// http、https、TCP 透传都一样）。每包间隔 10 ms 降到约 22.6 KB/s，3 次都没复位，19.3 MB 下完 MD5 正确。
constexpr int kDlFragSize = 1024;
constexpr int kDlFragMs   = 10;
// 下载期间的 SPI DMA 时钟和单次 BLK_DN 拉取量，结束后恢复。环境变量 AC658_DL_DMA_HZ、AC658_DL_PULL 可改。
constexpr int kDlDmaHz = 4000000;
constexpr int kDlPull  = 4096;
constexpr const char* kBoundary     = "ac658dual";

struct HttpJob {
    std::string url;
    std::string body;
    std::string tag;    // 4G 执行的抓拍：req_id
    std::string reply;  // 传完再发的 0x0225 应答，地址待填
    int         enq_ms = 0;
};

// 上行队列。enq_ms 用来丢掉断线太久、补发已经没有意义的消息。
struct UpMsg {
    std::string payload;
    int         enq_ms = 0;
};

std::mutex              g_mu;
std::deque<UpMsg>       g_mqtt_q;
std::deque<HttpJob>     g_http_q;
// 4G 收到的下行。入队时解析一次 method、req_id，处理时不再反复 parse。
struct DownMsg {
    std::string payload;
    std::string req_id;
    int         method = -1;
    int         enq_ms = 0;
};
std::deque<DownMsg>     g_down_q;
struct SentUp {
    std::string payload;
    int64_t     mts = 0;  // Utils::MTs()
};
std::deque<SentUp>                      g_wifi_sent;        // WiFi 最近发出的上行
std::deque<std::pair<HttpJob, int64_t>> g_wifi_failed_img;  // WiFi 传失败的图、失败时刻（Utils::MTs()）
std::atomic<bool>       g_http_busy{false};
std::atomic<bool>       g_online{false};
// 模组 AT+CSQ 的 <rssi>（0–31，99 未知）。工作线程每轮写，4G 不在线时写 99。会话连着时每 10 s 查一次 CSQ。
std::atomic<int>        g_csq{99};
// 模组 PDP 地址缓存。只有工作线程写；应答线程经 ModuleIp() 读。空串表示没有可读地址。
std::string             g_module_ip;
// <0：下次在线立刻查。工作线程独占，不进 g_mu。
int                     g_module_ip_ms = -60000;
// SIM 的 IMSI（AT+CIMI）、ICCID（AT+MCCID）。只有工作线程写，读到为止；应答线程经 SimImsi() / SimIccid() 读。
std::string             g_sim_imsi;
std::string             g_sim_iccid;
// 0x0100/0x0200 的 modem_4g_state。只有工作线程写（StopDual 除外），应答线程经 Modem4gState 读。
std::mutex              g_modem_mu;
std::string             g_modem_state = "degraded";

void SetModem(const char* state)
{
    std::lock_guard<std::mutex> lock(g_modem_mu);
    g_modem_state = state && state[0] ? state : "degraded";
}

// BringUp 停在哪一步。cpin 是 AT 通道（658/SPI），cereg/mipcall 是驻网，conn/sub 是模组 MQTT。
const char* FaultFromStep(const char* step)
{
    if (!step || !step[0] || std::strcmp(step, "done") == 0)
        return nullptr;
    if (std::strcmp(step, "cpin") == 0)
        return "mcu_link_fault";
    if (std::strcmp(step, "cereg") == 0 || std::strcmp(step, "cgdcont") == 0 || std::strcmp(step, "mipcall") == 0)
        return "modem_register_fault";
    if (std::strcmp(step, "conn") == 0 || std::strcmp(step, "sub") == 0)
        return "modem_cloud_fault";
    return "degraded";
}

// 0 未知，1 已插入，2 未插入。只由 SPI 会话结果改，CPIN/驻网失败不改成未插入。
// 计数跨整个运行期：启动重试和会话丢失后的重新 Open/Start 共用，成功一次清零。
std::atomic<int>  g_presence{0};
std::atomic<int>  g_spi_fail{0};
std::atomic<bool> g_cell_data{false};

void NoteSpi(bool ok)
{
    if (ok) {
        g_spi_fail.store(0);
        g_presence.store(1);
        return;
    }
    // 这一次没建上会话，数据面不能再算通。未满 3 次仍保持上一次的插入结论。
    g_cell_data.store(false);
    const int n = g_spi_fail.fetch_add(1) + 1;
    if (n >= 3)
        g_presence.store(2);
}

// 4G 线程停掉或 SPI 会话被主动释放。不是「三次打开失败」，会话已经不在。
void NoteSessionEnded()
{
    g_spi_fail.store(0);
    g_presence.store(2);
    g_cell_data.store(false);
    g_online.store(false);
}

// bringup_ok：整段起链成功。step 为 conn/sub 表示拨号已过、卡在 MQTT，数据面仍算起来了。
void NoteCellStep(bool bringup_ok, const char* step)
{
    if (!step)
        step = "";
    const bool pdp = bringup_ok || std::strcmp(step, "done") == 0 || std::strcmp(step, "conn") == 0 ||
                     std::strcmp(step, "sub") == 0;
    if (pdp)
        g_cell_data.store(true);
    else if (std::strcmp(step, "cpin") == 0 || std::strcmp(step, "cereg") == 0 || std::strcmp(step, "cgdcont") == 0 ||
             std::strcmp(step, "mipcall") == 0)
        g_cell_data.store(false);
}

std::atomic<bool>       g_rebind{false};  // 0x0600 改了云端地址，见 RebindHost()
// 工作线程常驻。g_stop 为真时不占 SPI，等 StartDual 清掉后再打开。
std::atomic<bool>       g_stop{true};
std::mutex              g_life_mu;
std::condition_variable g_life_cv;
bool                    g_thread_started = false;

// OTA 下载和它的结果上报各一个槽，Worker 在 Tick 之后、处理队列之前取走。
struct DownloadJob {
    std::string                                url;
    std::string                                path;
    int                                        fragment_size = 0;
    int                                        fragment_ms   = 0;
    std::shared_ptr<std::promise<std::string>> done;  // 空串表示成功
};
struct UrgentPub {
    std::string                         payload;
    std::shared_ptr<std::promise<bool>> done;
};
// 短 HTTP POST（激活）。done 的值是 HTTP 200 的响应体，失败为空串。
struct JsonPostJob {
    std::string                                url;
    std::string                                body;
    std::string                                content_type;
    std::shared_ptr<std::promise<std::string>> done;
};
std::shared_ptr<DownloadJob> g_dl_job;
std::shared_ptr<UrgentPub>   g_urgent;
std::shared_ptr<JsonPostJob> g_json_post;

// 链路健康计数（自启动累计）。入队/丢弃在 g_mu 下改，其余只有 Worker 线程改。
// 每分钟一行 ac658_health（LogGapLine），现场看 4G 链路是否健康。
struct Health {
    unsigned up_enq = 0, up_drop = 0, dn_enq = 0, dn_drop = 0, img_enq = 0, img_drop = 0;
    unsigned pub_ok = 0, pub_fail = 0, gap_pub_ok = 0, gap_pub_fail = 0;
    unsigned dn_sent = 0, dn_nosend = 0, dn_busy = 0, dn_fail = 0;
    unsigned up_held = 0, up_stale = 0, link_recover = 0;
    unsigned dn_dup = 0, dn_stale = 0, img_stale = 0;
    unsigned replay_up = 0, replay_img = 0;
    unsigned http_ok = 0, http_fail = 0, link_up = 0, bringup_fail = 0;
    int      http_ms_max = 0;  // 本周期最长一次传图，打完清零
};
Health g_h;

// AC658_XFER_DIAG=1：传完一张图、或 XFER 连续丢帧时读 658 下行流水诊断环（固件 claude/xfer-diag）。
bool XdOn()
{
    static const bool on = [] {
        const char* e = std::getenv("AC658_XFER_DIAG");
        return e && std::atoi(e) != 0;
    }();
    return on;
}

void Log(const std::string& msg)
{
    std::cout << "[AC658 dual] " << msg << std::endl;
}

// 以前用 steady_clock 计时，读数会跳几亿毫秒，AT 的等待立刻被判超时，下一条 AT 撞上还没结束的
// MQTTCONN，表现为 CME 601 / URC conn state 3。当时以为是 steady_clock 跟着 settimeofday 走，
// 其实是板上 libstdc++ 的 chrono 时钟读数是乱码（见 chrono_fix.cpp，现在已经覆盖掉）。
// 这里直接读 CLOCK_MONOTONIC。从第一次调用起算，避免开机几十小时的毫秒数接近 int 上界。
int NowMs()
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    const long long ms = static_cast<long long>(ts.tv_sec) * 1000LL + ts.tv_nsec / 1000000LL;
    static const long long base = ms;
    long long rel = ms - base;
    if (rel < 0)
        rel = 0;
    if (rel > 0x7fffffffLL)
        rel = 0x7fffffffLL;
    return static_cast<int>(rel);
}

class DriverPort : public V2::AtPort {
public:
    explicit DriverPort(V2::Driver& driver)
        : driver_(driver)
    {
    }
    bool Write(const std::string& data, std::string* err) override { return driver_.Write(data, err); }
    bool Poll(int wait_ms, std::string* err) override { return driver_.Poll(wait_ms, err); }
    bool TxPending() const override { return driver_.TxPending(); }
    std::string Pull() override
    {
        const std::string out = driver_.Received();
        driver_.DropReceived(out.size());
        return out;
    }

private:
    V2::Driver& driver_;
};

bool DrainBody(V2::Driver& link, int nbytes, std::string* err)
{
    const int t0 = NowMs();
    link.set_blk_pipe(true);
    const bool drained = link.BlkUpDrainTxQueue(2044, err, false);
    link.set_blk_pipe(false);
    if (!drained)
        return false;
    int uart_ms = static_cast<int>((static_cast<long long>(nbytes) * 10) / 460) + 12;
    if (uart_ms < 12)
        uart_ms = 12;
    if (uart_ms > 400)
        uart_ms = 400;
    // 第一块进 658 后 UART 就在发，写块那段（4KB 约 130ms）要扣掉，否则每片白等约 100ms。
    // 没发完的由 WaitTxUsedZeroFast 按 tx_used 兜底。
    uart_ms -= NowMs() - t0;
    if (uart_ms > 0)
        link.YieldSpi(uart_ms);
    return link.WaitTxUsedZeroFast(2000, err);
}

std::string MultipartFile(const std::string& bytes)
{
    std::string body;
    body += "--";
    body += kBoundary;
    body += "\r\nContent-Disposition: form-data; name=\"count_img\"; filename=\"count.jpg\"\r\n";
    body += "Content-Type: image/jpeg\r\n\r\n";
    body += bytes;
    body += "\r\n--";
    body += kBoundary;
    body += "--\r\n";
    return body;
}

std::string AtSafeHttpUrl(std::string url)
{
    std::string out;
    out.reserve(url.size());
    for (unsigned char c : url) {
        if (c == '"')
            out += "%22";
        else if (c == '\\')
            out += "%5C";
        else
            out.push_back(static_cast<char>(c));
    }
    return out;
}

void EnqueueMqtt(std::string payload)
{
    if (!PathUses4G() || payload.empty())
        return;
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_mqtt_q.size() >= kMqttQueueMax) {
        Log("mqtt queue full, drop");
        V2::LogGapLine("ac658_qdrop kind=up q=%zu mono_ms=%lld", g_mqtt_q.size(), V2::GapMonoMs());
        ++g_h.up_drop;
        return;
    }
    ++g_h.up_enq;
    g_mqtt_q.push_back(UpMsg{std::move(payload), NowMs()});
}

// 断线太久的上行（含没发出去的应答）不再补发。
constexpr int kUpMaxAgeMs = 300000;

// 调用方持有 g_mu。取出最早一条还没过期的上行。
bool PopUpLocked(std::string* payload, int* enq_ms)
{
    while (!g_mqtt_q.empty()) {
        UpMsg m = std::move(g_mqtt_q.front());
        g_mqtt_q.pop_front();
        const int age = NowMs() - m.enq_ms;
        if (age > kUpMaxAgeMs) {
            ++g_h.up_stale;
            V2::LogGapLine("ac658_qdrop kind=up_stale age_ms=%d q=%zu mono_ms=%lld", age, g_mqtt_q.size(),
                           V2::GapMonoMs());
            continue;
        }
        *payload = std::move(m.payload);
        *enq_ms  = m.enq_ms;
        return true;
    }
    return false;
}

// 模组在重连、发不出去：放回队首，连上后先发。
void RequeueUp(std::string payload, int enq_ms)
{
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_mqtt_q.size() >= kMqttQueueMax) {
        ++g_h.up_drop;
        V2::LogGapLine("ac658_qdrop kind=up_held q=%zu mono_ms=%lld", g_mqtt_q.size(), V2::GapMonoMs());
        return;
    }
    ++g_h.up_held;
    g_mqtt_q.push_front(UpMsg{std::move(payload), enq_ms});
}

void EnqueueDown(std::string payload)
{
    DownMsg m;
    m.enq_ms = NowMs();
    try {
        auto j = nlohmann::json::parse(payload);
        if (j.contains("head") && j["head"].is_object()) {
            m.method = j["head"].value("method", -1);
            m.req_id = j["head"].value("req_id", std::string());
        }
    }
    catch (...) {
    }
    if (m.method >= 0)
        Mqtt::NoteValidRx();  // 离线自动重启：4G 收到有效消息也算在线
    m.payload = std::move(payload);
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_down_q.size() >= kDownQueueMax) {
        // 满了丢最旧的一条：越旧越可能已经过时，保住新来的。
        Log("downlink queue full, drop oldest");
        V2::LogGapLine("ac658_qdrop kind=down q=%zu method=%d mono_ms=%lld", g_down_q.size(), g_down_q.front().method,
                       V2::GapMonoMs());
        g_down_q.pop_front();
        ++g_h.dn_drop;
    }
    ++g_h.dn_enq;
    g_down_q.push_back(std::move(m));
}

bool PayloadMethod(const std::string& payload, int* method)
{
    try {
        auto j = nlohmann::json::parse(payload);
        if (!j.contains("head") || !j["head"].contains("method"))
            return false;
        *method = j["head"]["method"].get<int>();
        return true;
    }
    catch (...) {
        return false;
    }
}

// 片间只处理短查询。抓拍会再排队 PostChunked 并堵住本线程，重启/OTA/点灯循环也不在间隙里做。
bool GapQuery(int method)
{
    switch (method) {
    case 0x0200:
    case 0x0213:
    case 0x0224:
    case 0x0228:
    case 0x0230:
        return true;
    default:
        return false;
    }
}

// 从下行队列取一条现在该由 4G 执行的，顺手丢掉 WiFi 已处理的（dup）和太旧的（stale）。
// WiFi 连着且还没等满 kDownHoldMs 的先留着；req_id 为空的没法去重，WiFi 连着时直接丢，免得两边各执行一次。
// gap_only 时只取短查询，*held 报告有没有长指令在排队。
bool TakeDown(bool wifi_up, bool gap_only, DownMsg* out, bool* held = nullptr, int* held_method = nullptr)
{
    const int                   now = NowMs();
    std::lock_guard<std::mutex> lock(g_mu);
    for (auto it = g_down_q.begin(); it != g_down_q.end();) {
        const char* why = nullptr;
        if (now - it->enq_ms > kDownMaxAgeMs)
            why = "stale";
        else if (it->req_id.empty() ? wifi_up : Mqtt::IsClaimed(it->req_id))
            why = "dup";
        if (why) {
            V2::LogGapLine("ac658_down where=queue method=%d result=%s age_ms=%d mono_ms=%lld", it->method, why,
                           now - it->enq_ms, V2::GapMonoMs());
            ++(why[0] == 's' ? g_h.dn_stale : g_h.dn_dup);
            it = g_down_q.erase(it);
            continue;
        }
        if (wifi_up && now - it->enq_ms < kDownHoldMs) {
            ++it;
            continue;
        }
        if (gap_only && !GapQuery(it->method)) {
            if (held && !*held) {
                *held = true;
                if (held_method)
                    *held_method = it->method;
            }
            ++it;
            continue;
        }
        *out = std::move(*it);
        g_down_q.erase(it);
        return true;
    }
    return false;
}

// 4G 执行的 0x0225 在 WiFi 没传上去时应答里地址为空。把应答挂到同一 req 的 4G 传图任务上，传完填上地址再发。
// 图已被丢（队列满）或没找到时返回 false，照原样立刻回应。
bool AttachCaptureReply(const std::string& request, const std::string& reply)
{
    std::string req_id;
    try {
        auto r = nlohmann::json::parse(reply);
        if (!r.contains("body") || !r["body"].is_object() || !r["body"].value("url", std::string()).empty())
            return false;
        auto q = nlohmann::json::parse(request);
        if (q.contains("head") && q["head"].is_object())
            req_id = q["head"].value("req_id", std::string());
    }
    catch (...) {
        return false;
    }
    if (req_id.empty())
        return false;
    std::lock_guard<std::mutex> lock(g_mu);
    for (auto& job : g_http_q) {
        if (job.tag == req_id && job.reply.empty()) {
            job.reply = reply;
            return true;
        }
    }
    return false;
}

// 1=658 发出了应答（或挂到 4G 传图任务上，传完再发），0=没发（重复或解析失败），2=串行锁被占用，-1=发布失败。
// 下行在哪处理。idle：主循环，等锁、等发布回执。gap：两片之间，拿不到锁就留着，发布不等回执。
// req：MHTTPREQUEST 之后等服务器回应，拿不到锁就留着，发布等回执（后面还要 MHTTPDEL，不能留着没结束的命令）。
enum class DownAt { kIdle, kGap, kReq };

const char* DownAtName(DownAt at)
{
    return at == DownAt::kIdle ? "idle" : (at == DownAt::kGap ? "gap" : "req");
}

int HandleDown(V2::MqttSession& session, const std::string& up_topic, const std::string& payload, DownAt at)
{
    const char* where    = DownAtName(at);
    const bool  wait_ack = at != DownAt::kGap;
    int         method   = -1;
    PayloadMethod(payload, &method);
    Mqtt::InboundReply reply = Mqtt::HandleInbound(payload, "4g", at == DownAt::kIdle);
    if (reply.busy) {
        V2::LogGapLine("ac658_down where=%s method=%d result=busy mono_ms=%lld", where, method, V2::GapMonoMs());
        ++g_h.dn_busy;
        return 2;
    }
    if (!reply.send) {
        V2::LogGapLine("ac658_down where=%s method=%d result=nosend mono_ms=%lld", where, method, V2::GapMonoMs());
        ++g_h.dn_nosend;
        return 0;
    }
    if (method == 0x0225 && AttachCaptureReply(payload, reply.payload)) {
        V2::LogGapLine("ac658_down where=%s method=%d result=after_upload mono_ms=%lld", where, method,
                       V2::GapMonoMs());
        return 1;
    }
    V2::AtStatus st = session.Publish(up_topic, reply.payload, 0, wait_ack, where);
    if (!st.ok && !session.online()) {
        // 模组正在重连（或刚回 607）：应答留到连上再发。
        RequeueUp(std::move(reply.payload), NowMs());
        V2::LogGapLine("ac658_down where=%s method=%d result=held mono_ms=%lld", where, method, V2::GapMonoMs());
        return 3;
    }
    if (!st.ok) {
        Log("downlink response publish failed: " + st.detail);
        V2::LogGapLine("ac658_down where=%s method=%d result=publish_failed mono_ms=%lld", where, method,
                       V2::GapMonoMs());
        ++g_h.dn_fail;
        return -1;
    }
    V2::LogGapLine("ac658_down where=%s method=%d result=sent mono_ms=%lld", where, method, V2::GapMonoMs());
    ++g_h.dn_sent;
    return 1;
}

// 4G 那份抓拍图传完后补发 0x0225 应答：地址取这次 4G 上传的回应；传失败就照原样（地址为空）发。
void PublishCaptureReply(V2::MqttSession& session, const std::string& up_topic, std::string reply,
                         const std::string& http_body)
{
    std::string url;
    try {
        if (!http_body.empty()) {
            auto b = nlohmann::json::parse(http_body);
            if (b.contains("content") && b["content"].is_object() && b["content"].contains("url"))
                url = b["content"]["url"].get<std::string>();
        }
        if (!url.empty()) {
            auto r           = nlohmann::json::parse(reply);
            r["body"]["url"] = url;
            reply            = r.dump();
        }
    }
    catch (...) {
    }
    V2::AtStatus st = session.Publish(up_topic, reply, 0, true, "upload");
    if (!st.ok && !session.online()) {
        RequeueUp(std::move(reply), NowMs());
        V2::LogGapLine("ac658_down where=upload method=549 result=held mono_ms=%lld", V2::GapMonoMs());
        return;
    }
    ++(st.ok ? g_h.dn_sent : g_h.dn_fail);
    V2::LogGapLine("ac658_down where=upload method=549 result=%s url=%s mono_ms=%lld",
                   st.ok ? "sent" : "publish_failed", url.empty() ? "-" : url.c_str(), V2::GapMonoMs());
}

void PumpGap(V2::MqttSession& session, const std::string& up_topic, V2::HttpGapStats* stats, DownAt at)
{
    const char* where    = DownAtName(at);
    const bool  wait_ack = at == DownAt::kReq;
    std::string up;
    int         up_enq_ms = 0;
    if (session.online()) {
        std::lock_guard<std::mutex> lock(g_mu);
        (void)PopUpLocked(&up, &up_enq_ms);
    }
    if (!up.empty()) {
        V2::AtStatus st = session.Publish(up_topic, up, 0, wait_ack, where);
        if (!st.ok && !session.online()) {
            RequeueUp(std::move(up), up_enq_ms);
        } else if (st.ok) {
            ++stats->up;
            ++g_h.gap_pub_ok;
        } else {
            ++g_h.gap_pub_fail;
            Log(std::string(where) + " publish failed: " + st.detail);
            std::string reason = st.detail.empty() ? "failed" : st.detail;
            for (char& c : reason) {
                if (c == ' ' || c == '\n' || c == '\r')
                    c = '_';
            }
            // 等回执的那条失败时 Publish 自己记过了。
            if (!wait_ack)
                V2::LogGapLine("ac658_pub where=%s wait_ack=0 ok=0 bytes=%zu drain_ms=-1 ack_ms=0 reason=%s mono_ms=%lld",
                               where, up.size(), reason.c_str(), V2::GapMonoMs());
        }
    }
    // 抓拍停在队列里，避免片间再进 PostChunked。它后面的短查询仍然要抽走。
    DownMsg down;
    int     held_method = -1;
    bool    held        = false;
    if (!TakeDown(WifiMqttConnected(), true, &down, &held, &held_method)) {
        // 等回应时约 50ms 进来一次，同一个窗口只记第一次。
        if (held && (at != DownAt::kReq || stats->down_defer == 0)) {
            ++stats->down_defer;
            V2::LogGapLine("ac658_down where=%s method=%d result=defer mono_ms=%lld", where, held_method,
                           V2::GapMonoMs());
        }
        return;
    }
    if (held)
        V2::LogGapLine("ac658_down where=%s method=%d result=hold mono_ms=%lld", where, held_method, V2::GapMonoMs());
    const int rc = HandleDown(session, up_topic, down.payload, at);
    if (rc == 2) {
        std::lock_guard<std::mutex> lock(g_mu);
        g_down_q.push_front(std::move(down));
        return;
    }
    if (rc > 0)
        ++stats->down;
    else if (rc == 0)
        ++stats->down_nosend;
}

// 测试用故障注入，正式运行不设这些变量。
// AC658_TEST_HTTP_ORIGIN=http://host[:port]、AC658_TEST_HTTP_PATH=/path：只把 4G 这一路的传图改到别处。
std::string TestHttpUrl(const std::string& url)
{
    const char* origin = std::getenv("AC658_TEST_HTTP_ORIGIN");
    const char* path   = std::getenv("AC658_TEST_HTTP_PATH");
    const bool  o      = origin && *origin;
    const bool  p      = path && *path;
    if (!o && !p)
        return url;
    const std::size_t scheme = url.find("://");
    const std::size_t slash  = scheme == std::string::npos ? std::string::npos : url.find('/', scheme + 3);
    if (slash == std::string::npos)
        return url;
    const std::string head = o ? std::string(origin) : url.substr(0, slash);
    std::string       rest = url.substr(slash);
    if (p) {
        const std::size_t q = rest.find('?');
        rest                = std::string(path) + (q == std::string::npos ? std::string() : rest.substr(q));
    }
    Log("TEST http url " + head + rest.substr(0, rest.find('?')));
    return head + rest;
}

// AC658_TEST_NETDROP=<阶段>:<断网毫秒>[:<每几张>]。阶段 pieceN（第 N 片 OK 之后）或 req（MHTTPREQUEST 回 OK 后）。
// 到点发 AT+CFUN=4，阻塞等够时间再 AT+CFUN=1，看 HTTP 失败路径、MHTTPDEL 和 MQTT 恢复。
// ML307Y 只有一路 PDP 时不支持 AT+MIPCALL=0 断开，只能关射频。
struct NetDrop {
    int  piece   = -1;
    bool req     = false;
    int  down_ms = 0;
    int  every   = 1;
};

NetDrop ParseNetDrop()
{
    NetDrop     nd;
    const char* e = std::getenv("AC658_TEST_NETDROP");
    if (!e || !*e)
        return nd;
    const std::string s(e);
    const std::size_t c1 = s.find(':');
    if (c1 == std::string::npos)
        return nd;
    const std::string when = s.substr(0, c1);
    if (when == "req")
        nd.req = true;
    else if (when.compare(0, 5, "piece") == 0)
        nd.piece = std::atoi(when.c_str() + 5);
    else
        return nd;
    nd.down_ms           = std::atoi(s.c_str() + c1 + 1);
    const std::size_t c2 = s.find(':', c1 + 1);
    if (c2 != std::string::npos) {
        const int every = std::atoi(s.c_str() + c2 + 1);
        nd.every        = every > 0 ? every : 1;
    }
    return nd;
}

void DoNetDrop(V2::AtClient& at, const char* where, int down_ms)
{
    const auto done = [](const std::string& line) { return V2::LineIsOk(line) || V2::LineIsError(line); };
    V2::LogGapLine("ac658_test_netdrop where=%s state=down down_ms=%d mono_ms=%lld", where, down_ms, V2::GapMonoMs());
    (void)at.Command("AT+CFUN=4", 10000, done);
    const int until = NowMs() + down_ms;
    while (NowMs() < until)
        at.PumpWait(50);
    (void)at.Command("AT+CFUN=1", 15000, done);
    V2::LogGapLine("ac658_test_netdrop where=%s state=up mono_ms=%lld", where, V2::GapMonoMs());
}

// AC658_TEST_MCU_RESET=<秒>：4G 起来后第 N 秒拉一下 PHY_RST，让 658 意外复位。
// AC658_TEST_MODEM_REBOOT=<秒>：同样时刻发 AT+MREBOOT，模组重启后回到 115200，和 658 的 460800 对不上。
// AC658_TEST_MODEM_BAUD=<秒>：发 AT+IPR=115200，只让模组改到 115200（658 还在 460800），造波特率对不上。
// 各只打一次，主程序不做任何配合，看恢复逻辑自己能否接上。
void TestFaultTick(V2::Driver& link, V2::AtClient& at, bool up)
{
    static const int mcu_s    = [] { const char* e = std::getenv("AC658_TEST_MCU_RESET"); return e ? std::atoi(e) : 0; }();
    static const int modem_s  = [] { const char* e = std::getenv("AC658_TEST_MODEM_REBOOT"); return e ? std::atoi(e) : 0; }();
    static const int baud_s   = [] { const char* e = std::getenv("AC658_TEST_MODEM_BAUD"); return e ? std::atoi(e) : 0; }();
    static int       up_since = -1;
    static bool      mcu_done = false, modem_done = false, baud_done = false;
    if (mcu_s <= 0 && modem_s <= 0 && baud_s <= 0)
        return;
    if (up && up_since < 0)
        up_since = NowMs();
    if (up_since < 0)
        return;
    const int t = NowMs() - up_since;
    if (mcu_s > 0 && !mcu_done && t >= mcu_s * 1000) {
        mcu_done = true;
        const int rc = link.PulsePhyRstForTest();
        V2::LogGapLine("ac658_test_fault kind=mcu_reset rc=%d mono_ms=%lld", rc, V2::GapMonoMs());
    }
    if (modem_s > 0 && !modem_done && t >= modem_s * 1000) {
        modem_done = true;
        std::string err;
        (void)at.WriteRaw("AT+MREBOOT\r", &err);
        V2::LogGapLine("ac658_test_fault kind=modem_reboot mono_ms=%lld", V2::GapMonoMs());
    }
    if (baud_s > 0 && !baud_done && t >= baud_s * 1000) {
        baud_done = true;
        std::string err;
        (void)at.WriteRaw("AT+IPR=115200\r", &err);
        V2::LogGapLine("ac658_test_fault kind=modem_baud_115200 mono_ms=%lld", V2::GapMonoMs());
    }
}

void LogHealth(V2::Driver& link, V2::AtClient& at, bool up)
{
    V2::Status  st;
    std::string err;
    const bool  have = link.SnapshotStatus(&st, &err);
    long        rss_kb = -1;
    {
        std::ifstream f("/proc/self/statm");
        long          total = 0, rss = 0;
        if (f >> total >> rss)
            rss_kb = rss * (sysconf(_SC_PAGESIZE) / 1024);
    }
    const struct mallinfo mi = mallinfo();  // 堆：已分配、arena 内空闲、mmap 块（RSS 看不出堆里空闲块被复用）
    unsigned long long tmp_kb = 0;
    struct statvfs     sv;
    if (statvfs("/tmp", &sv) == 0)
        tmp_kb = static_cast<unsigned long long>(sv.f_bavail) * sv.f_frsize / 1024;
    std::size_t qu = 0, qd = 0, qi = 0;
    int         age_up = 0, age_dn = 0, age_img = 0;  // 各队列最老一条已等多久
    Health      h;
    {
        std::lock_guard<std::mutex> lock(g_mu);
        const int now = NowMs();
        qu            = g_mqtt_q.size();
        qd            = g_down_q.size();
        qi            = g_http_q.size();
        for (const auto& m : g_mqtt_q)
            age_up = std::max(age_up, now - m.enq_ms);
        if (!g_down_q.empty())
            age_dn = now - g_down_q.front().enq_ms;
        if (!g_http_q.empty())
            age_img = now - g_http_q.front().enq_ms;
        h               = g_h;
        g_h.http_ms_max = 0;
    }
    V2::LogGapLine(
        "ac658_health up=%d csq=%d,%d link_up=%u bringup_fail=%u q=%zu/%zu/%zu age_ms=%d/%d/%d "
        "up_enq=%u up_drop=%u up_held=%u up_stale=%u pub_ok=%u pub_fail=%u gap_pub_ok=%u gap_pub_fail=%u "
        "dn_enq=%u dn_drop=%u dn_sent=%u dn_nosend=%u dn_busy=%u dn_fail=%u dn_dup=%u dn_stale=%u "
        "img_enq=%u img_drop=%u img_stale=%u replay=%u/%u http_ok=%u http_fail=%u http_ms_max=%d "
        "absorb=%u xfer_rej=%u recover=%u fw=%s%08X fw_crc=%u fw_fmt=%u fw_short=%u fw_drop=%u fw_uart=%u "
        "fw_rewind=%u fw_blk_fail=%u fw_up_s=%u rss_kb=%ld heap_used_kb=%d heap_free_kb=%d heap_mmap_kb=%d "
        "tmp_free_kb=%llu mono_ms=%lld",
        up ? 1 : 0, at.HaveCsq() ? at.Rssi() : -1, at.HaveCsq() ? at.Ber() : -1, h.link_up, h.bringup_fail, qu,
        qd, qi, age_up, age_dn, age_img, h.up_enq, h.up_drop, h.up_held, h.up_stale, h.pub_ok, h.pub_fail, h.gap_pub_ok,
        h.gap_pub_fail, h.dn_enq, h.dn_drop, h.dn_sent, h.dn_nosend, h.dn_busy, h.dn_fail, h.dn_dup, h.dn_stale,
        h.img_enq, h.img_drop, h.img_stale, h.replay_up, h.replay_img, h.http_ok, h.http_fail, h.http_ms_max,
        static_cast<unsigned>(link.xfer_absorbed()), static_cast<unsigned>(link.xfer_reject_total()), h.link_recover,
        have ? "0x" : "?", have ? st.fw_build : 0u, have ? st.err_crc : 0u, have ? st.err_fmt : 0u,
        have ? st.err_size : 0u, have ? st.rx_drop : 0u, have ? st.uart_err : 0u, have ? st.rx_rewind : 0u,
        have ? st.blk_fail : 0u, have ? st.uptime_s : 0u, rss_kb, mi.uordblks / 1024, mi.fordblks / 1024,
        mi.hblkhd / 1024, tmp_kb, V2::GapMonoMs());
}

// 独占模组下载（OTA）。期间不发上行、不传图、不处理下行：下行照常进队列，下载完再处理。
void RunDownload(V2::Driver& link, V2::AtClient& at, bool up, const DownloadJob& job)
{
    if (!up) {
        job.done->set_value("4g link down");
        return;
    }
    const std::string part = job.path + ".part";
    std::FILE*        fp   = std::fopen(part.c_str(), "wb");
    if (!fp) {
        job.done->set_value("cannot open " + part);
        return;
    }
    g_http_busy.store(true);
    const char*    env_hz   = std::getenv("AC658_DL_DMA_HZ");
    const char*    env_pull = std::getenv("AC658_DL_PULL");
    const uint32_t dma_hz   = env_hz && *env_hz ? static_cast<uint32_t>(std::atol(env_hz)) : kDlDmaHz;
    const int      pull     = env_pull && *env_pull ? std::atoi(env_pull) : kDlPull;
    const uint32_t old_hz   = link.dma_hz();
    link.set_dma_hz(dma_hz);
    link.set_blk_dn_max(pull);
    int                  pulls = 0, empty = 0, pull_err = 0;
    std::string          last_err;
    V2::HttpSession      http(at);
    V2::HttpResult       got;
    V2::HttpDownloadOpts opts;
    opts.sink = [&](const std::string& d) {
        if (g_stop.load())
            return false;
        return std::fwrite(d.data(), 1, d.size(), fp) == d.size();
    };
    // 默认按 STATUS 看未读量再拉（MaybeBlkDnDrain，每次最多 pull 字节、最多 8 次）。
    // AC658_DL_PUMP=burst 时不读 STATUS 背靠背拉（实测 blk-dn offset 失步，只留作对比）。
    const char* env_pump = std::getenv("AC658_DL_PUMP");
    const bool  burst    = env_pump && std::string(env_pump) == "burst";
    opts.pump = [&]() {
        if (g_stop.load()) {
            got.urc_err = -1;
            if (got.detail.empty())
                got.detail = "stopped";
            return;
        }
        if (!burst) {
            std::string derr;
            if (!link.MaybeBlkDnDrain(64, &derr)) {
                ++pull_err;
                last_err = derr;
            } else {
                ++pulls;
            }
            return;
        }
        for (int n = 0; n < 16; ++n) {
            int         n_got = 0;
            std::string derr;
            if (!link.BlkDnPullOnce(pull, &n_got, &derr)) {
                ++pull_err;
                last_err = derr;
                return;
            }
            if (n_got <= 0) {
                ++empty;
                return;
            }
            ++pulls;
        }
    };
    opts.fragment_size = job.fragment_size;
    opts.fragment_ms   = job.fragment_ms;
    const int t0       = NowMs();
    int       last_log = t0;
    opts.progress      = [&](long long n, int total) {
        if (NowMs() - last_log < 5000)
            return;
        last_log = NowMs();
        V2::LogGapLine("ac658_dl progress got=%lld total=%d ms=%d mono_ms=%lld", n, total, last_log - t0,
                       V2::GapMonoMs());
    };
    const V2::AtStatus st     = http.Download(job.url, &got, opts);
    const bool         closed = std::fclose(fp) == 0;
    link.set_dma_hz(old_hz);
    link.set_blk_dn_max(2047);
    g_http_busy.store(false);
    const int   ms = NowMs() - t0;
    std::string err;
    if (!st.ok)
        err = got.detail.empty() ? st.detail : got.detail;
    else if (!closed)
        err = "close failed";
    else if (got.content_len > 0 && got.received != got.content_len)
        err = "short body";
    if (err.empty() && std::rename(part.c_str(), job.path.c_str()) != 0)
        err = "rename failed";
    if (!err.empty())
        std::remove(part.c_str());
    std::string reason = err.empty() ? "-" : err;
    for (char& c : reason) {
        if (c == ' ')
            c = '_';
    }
    for (char& c : last_err) {
        if (c == ' ')
            c = '_';
    }
    V2::LogGapLine("ac658_dl ok=%d status=%d bytes=%lld total=%d ms=%d kBps=%.1f frag=%d/%d dma_hz=%u pull=%d "
                   "pulls=%d empty=%d pull_err=%d last_err=%s reason=%s mono_ms=%lld",
                   err.empty() ? 1 : 0, got.status, got.received, got.content_len, ms,
                   ms > 0 ? got.received / 1.024 / ms : 0.0, job.fragment_size, job.fragment_ms, dma_hz, pull, pulls,
                   empty, pull_err, last_err.empty() ? "-" : last_err.c_str(), reason.c_str(), V2::GapMonoMs());
    job.done->set_value(err);
}

std::string DownloadFileWith(const std::string& url, const std::string& path, int timeout_s, int frag_size,
                             int frag_ms)
{
    if (!PathUses4G())
        return "4g disabled";
    auto job           = std::make_shared<DownloadJob>();
    job->url           = url;
    job->path          = path;
    job->fragment_size = frag_size;
    job->fragment_ms   = frag_ms;
    job->done          = std::make_shared<std::promise<std::string>>();
    auto fut           = job->done->get_future();
    {
        std::lock_guard<std::mutex> lock(g_mu);
        if (g_dl_job)
            return "download busy";
        g_dl_job = job;
    }
    // 超时按 NowMs 轮询。wait_for(0) 只看结果出来没有（chrono 时钟的问题见 chrono_fix.cpp）。
    const int t0 = NowMs();
    while (fut.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
        if (NowMs() - t0 > timeout_s * 1000) {
            std::lock_guard<std::mutex> lock(g_mu);
            if (g_dl_job == job)
                g_dl_job.reset();
            return "download wait timeout";
        }
        usleep(50 * 1000);
    }
    return fut.get();
}

// 测试用：AC658_TEST_DOWNLOAD=<url>|<md5>[|<frag_size>|<frag_ms>]。4G 起链后下载一次到 /tmp，核对 MD5 后删掉。
void StartDownloadTest(const std::string& spec)
{
    std::thread([spec]() {
        std::string f[4];
        std::size_t pos = 0;
        for (int i = 0; i < 4; ++i) {
            const std::size_t bar = spec.find('|', pos);
            f[i]                  = spec.substr(pos, bar == std::string::npos ? std::string::npos : bar - pos);
            if (bar == std::string::npos)
                break;
            pos = bar + 1;
        }
        const int         size = f[2].empty() ? kDlFragSize : std::atoi(f[2].c_str());
        const int         ms   = f[3].empty() ? kDlFragMs : std::atoi(f[3].c_str());
        const std::string path = "/tmp/ac658_dl_test.bin";
        const std::string err  = DownloadFileWith(f[0], path, 1800, size, ms);
        const std::string md5  = err.empty() ? Utils::MD5(path) : std::string();
        V2::LogGapLine("ac658_dl_test md5=%s expect=%s match=%d err=%s mono_ms=%lld", md5.empty() ? "-" : md5.c_str(),
                       f[1].c_str(), !f[1].empty() && md5 == f[1] ? 1 : 0, err.empty() ? "-" : err.c_str(),
                       V2::GapMonoMs());
        std::remove(path.c_str());
    }).detach();
}

// 等到停止请求，或超时。返回 true 表示该退出本轮会话。
bool WaitStop(int ms)
{
    std::unique_lock<std::mutex> lk(g_life_mu);
    return g_life_cv.wait_for(lk, std::chrono::milliseconds(ms), [] { return g_stop.load(); });
}

void FailQueued()
{
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_dl_job && g_dl_job->done) {
        try {
            g_dl_job->done->set_value("4g stopped");
        }
        catch (...) {
        }
        g_dl_job.reset();
    }
    if (g_urgent && g_urgent->done) {
        try {
            g_urgent->done->set_value(false);
        }
        catch (...) {
        }
        g_urgent.reset();
    }
    if (g_json_post && g_json_post->done) {
        try {
            g_json_post->done->set_value("");
        }
        catch (...) {
        }
        g_json_post.reset();
    }
}

std::string TrimCopy(const std::string& s)
{
    std::size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a])))
        ++a;
    std::size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1])))
        --b;
    return s.substr(a, b - a);
}

bool LooksLikeIp(const std::string& s)
{
    if (s.size() < 3)
        return false;
    bool digit = false;
    bool sep   = false;
    for (unsigned char c : s) {
        if (std::isdigit(c))
            digit = true;
        else if (c == '.' || c == ':')
            sep = true;
        else if (!std::isxdigit(c))
            return false;
    }
    return digit && sep;
}

// 一行里的引号内容和逗号字段都看。优先 IPv4，否则 IPv6。
std::string PickAddr(const std::string& line)
{
    std::string v4;
    std::string v6;
    auto        add = [&](const std::string& tok) {
        if (!LooksLikeIp(tok))
            return;
        if (tok.find(':') != std::string::npos) {
            if (v6.empty())
                v6 = tok;
        } else if (v4.empty()) {
            v4 = tok;
        }
    };
    for (std::size_t i = 0; i < line.size(); ++i) {
        if (line[i] != '"')
            continue;
        const std::size_t e = line.find('"', i + 1);
        if (e == std::string::npos)
            break;
        add(line.substr(i + 1, e - i - 1));
        i = e;
    }
    const std::size_t colon = line.find(':');
    std::string       rest  = colon == std::string::npos ? line : line.substr(colon + 1);
    std::size_t       pos   = 0;
    while (pos <= rest.size()) {
        const std::size_t comma = rest.find(',', pos);
        std::string       tok   = rest.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        tok                     = TrimCopy(tok);
        if (tok.size() >= 2 && tok.front() == '"' && tok.back() == '"')
            tok = TrimCopy(tok.substr(1, tok.size() - 2));
        add(tok);
        if (comma == std::string::npos)
            break;
        pos = comma + 1;
    }
    return !v4.empty() ? v4 : v6;
}

bool CgattAttached(const std::string& line)
{
    const std::string t = TrimCopy(line);
    const std::string p = "+CGATT:";
    if (t.size() < p.size() || t.compare(0, p.size(), p) != 0)
        return false;
    std::size_t i = p.size();
    while (i < t.size() && (t[i] == ' ' || t[i] == '\t'))
        ++i;
    if (i >= t.size() || t[i] != '1')
        return false;
    if (i + 1 < t.size() && std::isdigit(static_cast<unsigned char>(t[i + 1])))
        return false;
    return true;
}

void StoreModuleIp(const std::string& ip)
{
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(g_mu);
        if (g_module_ip == ip)
            return;
        g_module_ip = ip;
        changed     = true;
    }
    if (changed)
        V2::LogGapLine("ac658_module_ip ip=%s mono_ms=%lld", ip.empty() ? "-" : ip.c_str(), V2::GapMonoMs());
}

// 与 tools/ac658_iccid 同一套只读查询。未注册或不附着不读地址。不发 AT+MIPCALL=1。
// 命令超时或写失败返回空串；某一条回 ERROR 视为这条没有地址，继续下一条。
std::string QueryModuleIp(V2::AtClient& at)
{
    bool        registered = false;
    bool        cmd_err    = false;
    V2::AtStatus st        = at.Command("AT+CEREG?", 2000, [&](const std::string& line) {
        if (V2::CeregRegistered(line))
            registered = true;
        if (V2::LineIsError(line))
            cmd_err = true;
        return V2::LineIsOk(line) || V2::LineIsError(line);
    });
    if (!st.ok || cmd_err || !registered)
        return "";

    bool attached = false;
    cmd_err       = false;
    st            = at.Command("AT+CGATT?", 2000, [&](const std::string& line) {
        if (CgattAttached(line))
            attached = true;
        if (V2::LineIsError(line))
            cmd_err = true;
        return V2::LineIsOk(line) || V2::LineIsError(line);
    });
    if (!st.ok || cmd_err || !attached)
        return "";

    const char* cmds[] = {"AT+CGPADDR", "AT+CGPADDR=1", "AT+MIPCALL?"};
    std::string found;
    for (const char* cmd : cmds) {
        if (!found.empty())
            break;
        cmd_err = false;
        std::string ip;
        st = at.Command(cmd, 2000, [&](const std::string& line) {
            if (ip.empty()) {
                const std::string got = PickAddr(line);
                if (!got.empty())
                    ip = got;
            }
            if (V2::LineIsError(line))
                cmd_err = true;
            return V2::LineIsOk(line) || V2::LineIsError(line);
        });
        if (!st.ok)
            return "";
        if (!cmd_err && !ip.empty())
            found = ip;
    }
    return found;
}

// AT+CIMI 只回一行数字（10-26 板上：460113934260892）。
bool ImsiLine(const std::string& line, std::string* out)
{
    const std::string t = TrimCopy(line);
    if (t.size() < 6 || t.size() > 15)
        return false;
    for (unsigned char c : t) {
        if (!std::isdigit(c))
            return false;
    }
    *out = t;
    return true;
}

// AT+MCCID 回 +MCCID: <ICCID>（10-26 板上：89861126203097071722）。有的卡末位是 F 等字母。
bool IccidLine(const std::string& line, std::string* out)
{
    const std::string t = TrimCopy(line);
    const std::string p = "+MCCID:";
    if (t.compare(0, p.size(), p) != 0)
        return false;
    const std::string v = TrimCopy(t.substr(p.size()));
    if (v.size() < 10 || v.size() > 24)
        return false;
    for (unsigned char c : v) {
        if (!std::isalnum(c))
            return false;
    }
    *out = v;
    return true;
}

// 读 SIM 的 IMSI / ICCID，读到哪个存哪个，两个都有了就不再发。超时或回 ERROR 留到下次起链再读。
void ReadSimIds(V2::AtClient& at)
{
    std::string imsi;
    std::string iccid;
    {
        std::lock_guard<std::mutex> lock(g_mu);
        imsi  = g_sim_imsi;
        iccid = g_sim_iccid;
    }
    if (!imsi.empty() && !iccid.empty())
        return;
    auto query = [&](const char* cmd, bool (*pick)(const std::string&, std::string*), std::string* out) {
        std::string got;
        const V2::AtStatus st = at.Command(cmd, 1000, [&](const std::string& line) {
            if (got.empty())
                (void)pick(line, &got);
            return V2::LineIsOk(line) || V2::LineIsError(line);
        });
        if (st.ok && !got.empty())
            *out = got;
    };
    if (imsi.empty())
        query("AT+CIMI", ImsiLine, &imsi);
    if (iccid.empty())
        query("AT+MCCID", IccidLine, &iccid);
    {
        std::lock_guard<std::mutex> lock(g_mu);
        if (g_sim_imsi == imsi && g_sim_iccid == iccid)
            return;
        g_sim_imsi  = imsi;
        g_sim_iccid = iccid;
    }
    V2::LogGapLine("ac658_sim imsi=%s iccid=%s mono_ms=%lld", imsi.empty() ? "-" : imsi.c_str(),
                   iccid.empty() ? "-" : iccid.c_str(), V2::GapMonoMs());
}

// mix 下当前链路要连着是 4G 这么久才经 4G 发 0x0100：开机时 4G 常比 WiFi 先连上几秒，WiFi 连上后自己会发。
// WiFi 断开要 10–20 s 才判出来，这里再等一段，WiFi 断开后约 40–50 s 发出。net_path=4G 不等。
constexpr int kReport4gMixMs = 30000;

// 关掉当前 SPI，再 Open+Start。失败一次算一次，连续 3 次由 NoteSpi 判未插入。
// 成功不改插入位，调用方再 NoteSpi(true)。g_stop 时返回 false。
bool ReopenSpi(V2::Driver& link, const std::string& dev)
{
    link.ReleaseSpi();
    while (!g_stop.load()) {
        std::string err;
        if (link.Open(dev.c_str(), &err) && link.Start(&err))
            return true;
        Log("spi start failed (" + dev + "): " + err + " ; retry in 5s, probe must not share this node");
        NoteSpi(false);
        SetModem("mcu_link_fault");
        link.ReleaseSpi();
        if (WaitStop(5000))
            return false;
    }
    return false;
}

void RunSession()
{
    using namespace V2;
    Driver      link;
    link.set_ctrl_hz(static_cast<uint32_t>(kSpiSpeedHz));
    link.set_dma_hz(1000000);
    // blk-up 只认 PHY_INT 脉冲（GPIO1_B1 / Linux gpio41）。IOMUX 0x20180028
    // 在第一次等待时写成 GPIO。ac658_int_gpio 不是脚号，缺省 -1 是 v1「不采样」；
    // 双发若因此不开 wait_int，MHTTPCONTENT 收到 > 后排空队列会直接 no_wait_int。
    // 睡眠不能冒充武装。INT 寄存器读不到时驱动自己退回 gap，那时 blk-up 仍会失败。
    link.set_wait_int(true);
    const std::string dev = kSpiDevice;
    if (!ReopenSpi(link, dev)) {
        NoteSessionEnded();
        return;
    }
    Log("spi owned " + dev);
    NoteSpi(true);
    SetModem("degraded");

    DriverPort port(link);
    AtClient   at(port, NowMs);
    MqttSession session(at);
    MqttTransport transport;
    transport.link         = &link;
    transport.blk_up       = true;
    transport.blk_down     = true;
    transport.piece_gap_ms = 300;
    session.SetTransport(transport);

    std::string up_topic;
    auto        refresh_topics = [&](MqttBringUp* cfg) {
        const std::string host = Config::manager.GetClIp();
        std::string       pc   = Config::manager.GetProjectCode();
        if (pc.empty())
            pc = "default";
        up_topic = std::string(Mqtt::PUB_TOPIC_CLOUD) + "/" + pc;
        std::string client_id = Mqtt::SubTopic();
        if (!client_id.empty() && client_id[0] == '/')
            client_id.erase(0, 1);
        for (char& c : client_id) {
            if (c == '/')
                c = '_';
        }
        client_id += "_4g";
        cfg->host       = host;
        cfg->port       = Mqtt::CLOUD_PORT;
        cfg->user       = Mqtt::CLOUD_USER;
        cfg->passwd     = Mqtt::CLOUD_PASS;
        cfg->client_id  = client_id;
        cfg->up_topic   = up_topic;
        cfg->down_topic = Mqtt::SubTopic();
        // 4G 心跳 60 s（模组允许的最小值，默认 120 s）：4G 平时只待命，链路悄悄断了要早点发现。
        cfg->keepalive_s = 60;
        cfg->ping_s      = 60;
    };

    MqttBringUp cfg;
    bool        rebind_fresh = false;  // 换了地址：起链先 MQTTDISC 再按新地址 MQTTCONN，起链成功前一直这样
    int         last_bring = NowMs() - 60000;
    bool        up         = false;
    int         cpin_fail  = 0;
    int         via_4g_since = -1;     // 当前云端链路从什么时候起是 4G，-1 表示不是
    bool        reported_4g  = false;  // 这一段已经经 4G 发过 0x0100
    bool        session_lost = false;
    int         spi_miss     = 0;
    int         last_spi_probe  = NowMs();
    // 在线后周期查模组地址（QueryModuleIp：CEREG / CGATT / 地址）。MQTT 掉线时回拨同样间隔，下一轮立刻再查。
    constexpr int kModuleIpProbeMs = 30000;
    int         last_cell_probe = NowMs();
    // 658 自己重启过、或 AT 连续不回：CTRL MCU_RESET 让 658 重启并重新握手模组（115200/460800/921600 都探），
    // 主机重做 FLUSH，然后立刻完整起链。软复位成功仍算已插入，数据面先清掉，等起链或查到地址再亮。
    // 软复位失败说明 SPI 会话已经不在，交给 ReopenSpi 按连续打开失败去抖。
    auto recover_link = [&](const char* why) {
        g_cell_data.store(false);
        const int t0 = NowMs();
        const int rc = link.SoftReset();
        SetModem("mcu_link_fault");
        // 658 复位后流从头开始。解析器里卡着的半包（模组中途复位时收不全的那条 +MHTTPURC）一并清掉。
        at.ResetParser();
        ++g_h.link_recover;
        V2::LogGapLine("ac658_link state=recover reason=%s ok=%d ms=%d mono_ms=%lld", why, rc == 0 ? 1 : 0,
                       NowMs() - t0, V2::GapMonoMs());
        up            = false;
        last_bring    = NowMs() - 60000;
        spi_miss      = 0;
        last_spi_probe  = NowMs();
        last_cell_probe = NowMs();
        if (rc != 0)
            session_lost = true;
    };
    // 会话丢了就关掉再 Open/Start。打开成功才回到已插入；连续失败由 NoteSpi 累加。
    auto revive_spi = [&]() -> bool {
        if (!session_lost)
            return true;
        g_cell_data.store(false);
        g_online.store(false);
        up = false;
        at.ResetParser();
        V2::LogGapLine("ac658_link state=spi_reopen mono_ms=%lld", V2::GapMonoMs());
        if (!ReopenSpi(link, dev))
            return false;
        NoteSpi(true);
        SetModem("degraded");
        session_lost    = false;
        spi_miss        = 0;
        last_spi_probe  = NowMs();
        last_cell_probe = NowMs();
        last_bring      = NowMs() - 60000;
        up              = false;
        return true;
    };
    // 只入队。在 AT 回调里 Publish 会重入解析器。
    at.OnPublish([&](const PublishMsg& msg) { EnqueueDown(msg.payload); });

    // 每分钟一行 ac658_health。放在循环开头：链路起不来时也要有。
    int last_health = NowMs();
    while (!g_stop.load()) {
        if (!g_http_busy.load() && NowMs() - last_spi_probe >= 5000) {
            last_spi_probe = NowMs();
            Status      st;
            std::string perr;
            if (link.SnapshotStatus(&st, &perr))
                spi_miss = 0;
            else if (++spi_miss >= 3) {
                V2::LogGapLine("ac658_link state=spi_lost reason=status mono_ms=%lld", V2::GapMonoMs());
                session_lost = true;
            }
        }
        if (NowMs() - last_health >= 60000) {
            last_health = NowMs();
            LogHealth(link, at, up);
        }
        if (link.TakeMcuRestart())
            recover_link("mcu_restart");
        else if (session.TakeAtDead())
            recover_link("at_dead");
        if (!revive_spi()) {
            NoteSessionEnded();
            return;
        }
        if (g_rebind.exchange(false)) {
            // 云端地址改了（0x0600）。模组还连着旧地址时，BringUp 默认沿用现有连接（MQTTSTATE 2 就不重连），
            // 所以要 fresh：先 MQTTDISC，再用 refresh_topics 读到的新地址 MQTTCONN。
            V2::LogGapLine("ac658_link state=rebind reason=host_change up=%d mono_ms=%lld", up ? 1 : 0,
                           V2::GapMonoMs());
            up           = false;
            rebind_fresh = true;
            last_bring   = NowMs() - 60000;
        }
        if (!up) {
            refresh_topics(&cfg);
            if (cfg.host.empty()) {
                Log("skip bring-up: config host (cl ip) empty");
                SetModem("degraded");
                if (WaitStop(5000))
                    break;
                continue;
            }
            if (NowMs() - last_bring < 15000) {
                at.PumpWait(200);
                continue;
            }
            last_bring = NowMs();
            cfg.fresh  = rebind_fresh;
            // 起链前先读 SIM 号：开机时 SIM 早已就绪，WiFi 连上发 0x0100 时多半已经带上。
            // 模组刚复位时 SIM 还没好会回 ERROR，起链过了 CPIN 再补读一次。读到后都直接返回。
            ReadSimIds(at);
            AtStatus st = session.BringUp(cfg);
            if (st.ok || std::string(session.bringup_step()) != "cpin")
                ReadSimIds(at);
            NoteCellStep(st.ok, session.bringup_step());
            if (!st.ok) {
                Log("mqtt bring-up failed: " + st.detail);
                ++g_h.bringup_fail;
                const char* fault = FaultFromStep(session.bringup_step());
                SetModem(fault ? fault : "degraded");
                std::string reason = st.detail.empty() ? "failed" : st.detail;
                for (char& c : reason) {
                    if (c == ' ' || c == '\n' || c == '\r')
                        c = '_';
                }
                V2::LogGapLine("ac658_link state=fail reason=%s step=%s mono_ms=%lld", reason.c_str(),
                               session.bringup_step(), V2::GapMonoMs());
                // 连 AT+CPIN? 都不回：AT 通道断了（模组重启后波特率对不上等）。连续两次就恢复链路。
                if (std::string(session.bringup_step()) == "cpin") {
                    if (++cpin_fail >= 2) {
                        cpin_fail = 0;
                        recover_link("bringup_no_at");
                        if (!revive_spi()) {
                            NoteSessionEnded();
                            return;
                        }
                    }
                } else {
                    cpin_fail = 0;
                }
                continue;
            }
            cpin_fail    = 0;
            rebind_fresh = false;
            up = session.connected() && session.subscribed();
            if (!up)
                SetModem("modem_cloud_fault");
            if (up)
                ++g_h.link_up;
            if (up)
                g_cell_data.store(true);
            Log(up ? "mqtt up topic=" + up_topic + " sub=" + cfg.down_topic : "mqtt bring-up returned without subscribe");
            V2::LogGapLine("ac658_link state=%s up_topic=%s sub=%s host=%s mono_ms=%lld", up ? "up" : "no_sub",
                           up_topic.c_str(), cfg.down_topic.c_str(), cfg.host.c_str(), V2::GapMonoMs());
            V2::LogGapLine("ac658_dual_reply TEMP enabled=%d mono_ms=%lld", kDualReply,
                           V2::GapMonoMs());
        }

        session.Tick();
        const bool was_up = up;
        if (!session.connected())
            up = false;
        if (was_up && !up)
            last_cell_probe = NowMs() - kModuleIpProbeMs;
        const bool online = up && session.online();
        g_online.store(online);
        if (online)
            SetModem("ok");
        else if (up)
            SetModem("degraded");
        else if (!session.connected()) {
            const char* fault = FaultFromStep(session.bringup_step());
            SetModem(fault ? fault : "modem_cloud_fault");
        }
        g_csq.store(online && at.HaveCsq() ? at.Rssi() : 99);
        // 应答线程不能在这里同步发 AT（0x0200 就跑在本线程上，会把自己堵死）。
        // 掉线清掉缓存，避免 4G 重新在线前还报着旧地址。下载/紧急上报/短 POST 已经排队时这次先跳过。
        if (!online) {
            StoreModuleIp("");
            g_module_ip_ms = -60000;
        } else if (g_module_ip_ms < 0) {
            bool busy = false;
            {
                std::lock_guard<std::mutex> lock(g_mu);
                busy = static_cast<bool>(g_dl_job) || static_cast<bool>(g_urgent) || static_cast<bool>(g_json_post);
            }
            if (!busy) {
                // 刚上线：会话起链后约 10 s 才查第一次 CSQ，0x0100 紧接着就要发，先查一次填上 4g_rssi。
                (void)at.Command("AT+CSQ", 1000,
                                 [](const std::string& line) { return V2::LineIsOk(line) || V2::LineIsError(line); });
                g_csq.store(at.HaveCsq() ? at.Rssi() : 99);
                g_module_ip_ms  = NowMs();
                last_cell_probe = NowMs();
                const std::string ip = QueryModuleIp(at);
                g_cell_data.store(!ip.empty());
                StoreModuleIp(ip);
            }
        }
        // 数据面以 attach+IP 为准，每 30 s 查一次；MQTT 掉线后也查。忙着下载/紧急上报时跳过，下一轮再来。
        if (!g_http_busy.load() && NowMs() - last_cell_probe >= kModuleIpProbeMs) {
            bool busy = false;
            {
                std::lock_guard<std::mutex> lock(g_mu);
                busy = static_cast<bool>(g_dl_job) || static_cast<bool>(g_urgent) || static_cast<bool>(g_json_post);
            }
            if (!busy) {
                last_cell_probe = NowMs();
                const std::string ip = QueryModuleIp(at);
                g_cell_data.store(!ip.empty());
                if (!ip.empty())
                    StoreModuleIp(ip);
                else if (!up)
                    StoreModuleIp("");
            }
        }
        // 当前云端链路变成 4G（4G 连上时 WiFi 不通，或 4G 在线时 WiFi 断开）：经 4G 主动发一次 0x0100，
        // 对应 WiFi 连上时 Mqtt::OnConnect 发的那条。等模组地址查过一次再发，ip 才有值。
        if (!online || WifiMqttConnected()) {
            via_4g_since = -1;
            reported_4g  = false;
        } else {
            if (via_4g_since < 0)
                via_4g_since = NowMs();
            const int hold = Config::manager.GetNetPath() == "4G" ? 0 : kReport4gMixMs;
            if (!reported_4g && g_module_ip_ms >= 0 && NowMs() - via_4g_since >= hold) {
                reported_4g = true;
                EnqueueMqtt(Mqtt::ReportOnConnectPayload());
                const std::string ip = ModuleIp();
                V2::LogGapLine("ac658_report_0100 via=4g ip=%s held_ms=%d mono_ms=%lld", ip.empty() ? "-" : ip.c_str(),
                               NowMs() - via_4g_since, V2::GapMonoMs());
            }
        }
        {
            static bool dl_test = false;
            const char* t       = std::getenv("AC658_TEST_DOWNLOAD");
            if (!dl_test && t && *t && up && session.online()) {
                dl_test = true;
                StartDownloadTest(t);
            }
        }
        std::shared_ptr<DownloadJob> dl;
        std::shared_ptr<UrgentPub>   urgent;
        std::shared_ptr<JsonPostJob> jpost;
        {
            std::lock_guard<std::mutex> lock(g_mu);
            dl.swap(g_dl_job);
            urgent.swap(g_urgent);
            jpost.swap(g_json_post);
        }
        if (jpost) {
            std::string body;
            int         status = 0;
            std::string detail = "offline";
            if (up && session.online() && !g_stop.load()) {
                HttpResult  got;
                HttpSession http(at);
                AtStatus    st = http.Post(jpost->url, jpost->body, &got, jpost->content_type);
                status         = got.status;
                detail         = got.detail;
                if (st.ok && got.status == 200)
                    body = got.body;
                else if (detail.empty())
                    detail = st.detail.empty() ? "post failed" : st.detail;
            }
            for (char& c : detail) {
                if (c == ' ' || c == '\n' || c == '\r')
                    c = '_';
            }
            V2::LogGapLine("ac658_lic_http ok=%d status=%d bytes=%zu detail=%s mono_ms=%lld", body.empty() ? 0 : 1,
                           status, body.size(), detail.empty() ? "-" : detail.c_str(), V2::GapMonoMs());
            try {
                jpost->done->set_value(std::move(body));
            }
            catch (...) {
            }
        }
        if (urgent) {
            bool ok = false;
            if (up && session.online())
                ok = session.Publish(up_topic, urgent->payload, 0).ok;
            urgent->done->set_value(ok);
        }
        if (dl) {
            RunDownload(link, at, up, *dl);
            continue;
        }

        std::string mqtt_payload;
        int         mqtt_enq_ms = 0;
        HttpJob     http_job;
        bool        have_http = false;
        std::vector<HttpJob> stale_jobs;
        {
            std::lock_guard<std::mutex> lock(g_mu);
            // 模组在自己重连时不取，留到连上再发。
            if (up && session.online())
                (void)PopUpLocked(&mqtt_payload, &mqtt_enq_ms);
            // 积压太久的图不再传；带着 0x0225 应答的照原样把应答发出去。
            while (up && !g_http_q.empty() && NowMs() - g_http_q.front().enq_ms > kImgMaxAgeMs) {
                stale_jobs.push_back(std::move(g_http_q.front()));
                g_http_q.pop_front();
                ++g_h.img_stale;
            }
            if (up && !g_http_q.empty()) {
                http_job  = std::move(g_http_q.front());
                g_http_q.pop_front();
                have_http = true;
            }
        }
        for (auto& j : stale_jobs) {
            V2::LogGapLine("ac658_qdrop kind=img_stale age_ms=%d mono_ms=%lld", NowMs() - j.enq_ms, V2::GapMonoMs());
            if (!j.reply.empty())
                PublishCaptureReply(session, up_topic, j.reply, std::string());
        }
        if (!mqtt_payload.empty()) {
            AtStatus st = session.Publish(up_topic, mqtt_payload, 0);
            if (!st.ok && !session.online()) {
                RequeueUp(std::move(mqtt_payload), mqtt_enq_ms);
            } else {
                if (!st.ok)
                    Log("publish failed: " + st.detail);
                ++(st.ok ? g_h.pub_ok : g_h.pub_fail);
            }
        }
        if (have_http) {
            static const NetDrop netdrop = ParseNetDrop();
            static int           uploads = 0;
            const bool           drop_this = netdrop.down_ms > 0 && ++uploads % netdrop.every == 0;
            bool                 dropped   = false;
            g_http_busy.store(true);
            HttpSession   http(at);
            HttpResult    got;
            HttpChunkOpts opts;
            opts.content_type = std::string("Content-Type: multipart/form-data; boundary=") + kBoundary;
            opts.stop         = [] { return g_stop.load(); };
            opts.after_body   = [&](int n, std::string* why) { return DrainBody(link, n, why); };
            opts.between_chunks = [&](int piece, HttpGapStats* stats) {
                if (drop_this && !dropped && piece == netdrop.piece) {
                    dropped = true;
                    DoNetDrop(at, "piece", netdrop.down_ms);
                }
                PumpGap(session, up_topic, stats, DownAt::kGap);
            };
            // 等服务器回应时（正常约 1–2s，网差时到超时）照片间规则收发 MQTT，下行（含 HTTP 回应）按 BLK_DN 抽。
            opts.while_waiting = [&](HttpGapStats* stats) {
                if (drop_this && !dropped && netdrop.req) {
                    dropped = true;
                    DoNetDrop(at, "req", netdrop.down_ms);
                }
                std::string derr;
                (void)link.MaybeBlkDnDrain(64, &derr);
                PumpGap(session, up_topic, stats, DownAt::kReq);
            };
            const int t_http  = NowMs();
            AtStatus st       = http.PostChunked(TestHttpUrl(http_job.url), http_job.body, &got, opts);
            {
                const int ms = NowMs() - t_http;
                ++((st.ok && got.status == 200) ? g_h.http_ok : g_h.http_fail);
                if (ms > g_h.http_ms_max)
                    g_h.http_ms_max = ms;
            }
            g_http_busy.store(false);
            if (!http_job.reply.empty())
                PublishCaptureReply(session, up_topic, http_job.reply,
                                    st.ok && got.status == 200 ? got.body : std::string());
            if (XdOn())
                link.PrintXferDiag("after_http", 40);
            if (!st.ok)
                Log("http post failed: " + (got.detail.empty() ? st.detail : got.detail));
            else
                Log("http post status=" + std::to_string(got.status) + " bytes=" + std::to_string(http_job.body.size()));
        }
        // 指令优先：传完一张图后先把现在该执行的下行都处理完，再回到循环开头传下一张。
        if (up && !g_http_busy.load()) {
            const bool wifi_up = WifiMqttConnected();
            DownMsg    down;
            for (int n = 0; n < 64 && TakeDown(wifi_up, false, &down); ++n)
                HandleDown(session, up_topic, down.payload, DownAt::kIdle);
        }
        if (!have_http && mqtt_payload.empty()) {
            at.PumpWait(20);
            TestFaultTick(link, at, up);
            if (XdOn() && link.xfer_reject_streak() >= 4) {
                static int last_xd = -100000;
                if (NowMs() - last_xd >= 3000) {
                    last_xd = NowMs();
                    link.PrintXferDiag("stall", 40);
                }
            }
        }
        if (!revive_spi()) {
            NoteSessionEnded();
            return;
        }
    }
    g_online.store(false);
    NoteSessionEnded();
}

void Worker()
{
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(g_life_mu);
            g_life_cv.wait(lk, [] { return !g_stop.load(); });
        }
        RunSession();
        g_online.store(false);
        if (g_stop.load() || !PathUses4G())
            SetModem("not_applicable");
        FailQueued();
        V2::LogGapLine("ac658_link state=stopped mono_ms=%lld", V2::GapMonoMs());
    }
}

}  // namespace

bool PathUses4G()
{
#if !RV1106_HAS_AC658
    return false;
#else
    const std::string path = Config::manager.GetNetPath();
    return path == "mix" || path == "4G";
#endif
}

void StartDual()
{
#if !RV1106_HAS_AC658
    return;
#else
    std::lock_guard<std::mutex> lk(g_life_mu);
    g_stop.store(false);
    SetModem("degraded");
    if (!g_thread_started) {
        std::thread(Worker).detach();
        g_thread_started = true;
    }
    g_life_cv.notify_all();
#endif
}

void StopDual()
{
    std::lock_guard<std::mutex> lk(g_life_mu);
    g_stop.store(true);
    NoteSessionEnded();
    SetModem("not_applicable");
    g_life_cv.notify_all();
}

void PublishJson(const std::string& payload)
{
    EnqueueMqtt(payload);
}

void PublishText(const std::string&)
{
}

bool PostImageFile(const std::string& url, const std::string& path, const std::string& tag)
{
    if (!PathUses4G())
        return false;
    if (url.empty() || Config::manager.GetClIp().empty()) {
        Log("http skipped: empty url or config host");
        return false;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        Log("http skipped: cannot read " + path);
        return false;
    }
    std::string file((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    HttpJob job;
    job.url  = AtSafeHttpUrl(url);
    job.body = MultipartFile(file);
    job.tag    = tag;
    job.enq_ms = NowMs();
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_http_q.size() >= kHttpQueueMax) {
        // 满了丢最旧的一张（等着回 0x0225 的抓拍不丢）；都丢不得就丢这张新的。
        auto old = std::find_if(g_http_q.begin(), g_http_q.end(), [](const HttpJob& j) { return j.tag.empty(); });
        ++g_h.img_drop;
        if (old == g_http_q.end()) {
            Log("http queue full, drop new");
            return false;
        }
        Log("http queue full, drop oldest");
        g_http_q.erase(old);
    }
    ++g_h.img_enq;
    g_http_q.push_back(std::move(job));
    return true;
}

void RebindHost() { g_rebind.store(true); }

bool Online()
{
    return g_online.load();
}

bool ModulePresenceKnown()
{
#if !RV1106_HAS_AC658
    return true;
#else
    return g_presence.load() != 0;
#endif
}

bool ModuleInserted()
{
#if !RV1106_HAS_AC658
    return false;
#else
    return g_presence.load() == 1;
#endif
}

bool CellDataReady()
{
#if !RV1106_HAS_AC658
    return false;
#else
    return g_cell_data.load();
#endif
}

std::string ModuleIp()
{
    if (!g_online.load())
        return "";
    std::lock_guard<std::mutex> lock(g_mu);
    return g_module_ip;
}

int Rssi()
{
    // AT+CSQ：0 为 -113 dBm 及以下，1–30 为 -111…-53 dBm，31 为 -51 dBm 及以上，99 未知。
    const int csq = g_csq.load();
    if (!g_online.load() || csq < 0 || csq > 31)
        return 0;
    return -113 + 2 * csq;
}

std::string SimImsi()
{
    std::lock_guard<std::mutex> lock(g_mu);
    return g_sim_imsi;
}

std::string SimIccid()
{
    std::lock_guard<std::mutex> lock(g_mu);
    return g_sim_iccid;
}

void Modem4gState(std::string& state)
{
#if !RV1106_HAS_AC658
    state = "not_applicable";
    return;
#else
    if (!PathUses4G()) {
        state = "not_applicable";
        return;
    }
    std::lock_guard<std::mutex> lock(g_modem_mu);
    state = g_modem_state;
#endif
}

std::string HttpPost(const std::string& url, const std::string& body, const std::string& content_type, int timeout_ms)
{
    if (!PathUses4G() || !g_online.load() || url.empty() || body.empty())
        return "";
    auto job          = std::make_shared<JsonPostJob>();
    job->url          = url;
    job->body         = body;
    job->content_type = content_type;
    job->done         = std::make_shared<std::promise<std::string>>();
    auto fut          = job->done->get_future();
    {
        std::lock_guard<std::mutex> lock(g_mu);
        if (g_json_post)
            return "";
        g_json_post = job;
    }
    const int t0 = NowMs();
    while (fut.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
        if (NowMs() - t0 > timeout_ms) {
            std::lock_guard<std::mutex> lock(g_mu);
            if (g_json_post == job)
                g_json_post.reset();
            return "";
        }
        usleep(50 * 1000);
    }
    return fut.get();
}

std::string DownloadFile(const std::string& url, const std::string& path, int timeout_s)
{
    int size = kDlFragSize;
    int ms   = kDlFragMs;
    if (const char* e = std::getenv("AC658_DL_FRAG"))
        (void)std::sscanf(e, "%d,%d", &size, &ms);
    return DownloadFileWith(url, path, timeout_s, size, ms);
}

void NoteWifiUp(const std::string& payload)
{
    if (!PathUses4G() || payload.empty())
        return;
    const int64_t               now = Utils::MTs();
    std::lock_guard<std::mutex> lock(g_mu);
    while (!g_wifi_sent.empty() &&
           (now - g_wifi_sent.front().mts > kReplayKeepMs || g_wifi_sent.size() >= kReplayUpMax))
        g_wifi_sent.pop_front();
    g_wifi_sent.push_back(SentUp{payload, now});
}

void HoldFailedImage(const std::string& url, const std::string& path, const std::string& tag)
{
    if (!PathUses4G() || url.empty())
        return;
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return;
    std::string file((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    HttpJob     job;
    job.url                     = AtSafeHttpUrl(url);
    job.body                    = MultipartFile(file);
    job.tag                     = tag;
    const int64_t               now = Utils::MTs();
    std::lock_guard<std::mutex> lock(g_mu);
    while (!g_wifi_failed_img.empty() &&
           (now - g_wifi_failed_img.front().second > kReplayKeepMs || g_wifi_failed_img.size() >= kReplayImgMax))
        g_wifi_failed_img.pop_front();
    g_wifi_failed_img.emplace_back(std::move(job), now);
}

void OnWifiDown(int64_t alive_mts)
{
    if (!PathUses4G())
        return;
    const int64_t now_mts = Utils::MTs();
    const int     now_ms  = NowMs();
    int           n_up = 0, n_img = 0, n_drop = 0;
    {
        std::lock_guard<std::mutex> lock(g_mu);
        // 上行：最后一次确认在线之后 WiFi 发的，按原顺序排到 4G 上行队列最前面。
        // WiFi 的 MQTT 是 QoS 0，不知道哪条真到了，可能重复最多约一个心跳间隔的消息。
        std::vector<UpMsg> ups;
        for (const auto& s : g_wifi_sent) {
            if (s.mts > alive_mts && now_mts - s.mts <= kReplayKeepMs)
                ups.push_back(UpMsg{s.payload, now_ms - static_cast<int>(now_mts - s.mts)});
        }
        for (auto it = ups.rbegin(); it != ups.rend(); ++it) {
            if (g_mqtt_q.size() >= kMqttQueueMax) {
                ++n_drop;
                continue;
            }
            g_mqtt_q.push_front(std::move(*it));
            ++n_up;
        }
        // 图：WiFi 传失败的都补（失败是确定的，不会重复）。
        for (auto& f : g_wifi_failed_img) {
            if (now_mts - f.second > kReplayKeepMs)
                continue;
            if (g_http_q.size() >= kHttpQueueMax) {
                ++n_drop;
                continue;
            }
            f.first.enq_ms = now_ms - static_cast<int>(now_mts - f.second);
            g_http_q.push_back(std::move(f.first));
            ++n_img;
        }
        g_wifi_sent.clear();
        g_wifi_failed_img.clear();
        g_h.replay_up += n_up;
        g_h.replay_img += n_img;
    }
    V2::LogGapLine("ac658_replay up=%d img=%d drop=%d alive_age_ms=%lld mono_ms=%lld", n_up, n_img, n_drop,
                   static_cast<long long>(now_mts - alive_mts), V2::GapMonoMs());
}

bool PublishJsonWait(const std::string& payload, int timeout_ms)
{
    if (!PathUses4G() || !g_online.load())
        return false;
    auto job     = std::make_shared<UrgentPub>();
    job->payload = payload;
    job->done    = std::make_shared<std::promise<bool>>();
    auto fut     = job->done->get_future();
    {
        std::lock_guard<std::mutex> lock(g_mu);
        if (g_urgent)
            return false;
        g_urgent = job;
    }
    const int t0 = NowMs();
    while (fut.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
        if (NowMs() - t0 > timeout_ms) {
            std::lock_guard<std::mutex> lock(g_mu);
            if (g_urgent == job)
                g_urgent.reset();
            return false;
        }
        usleep(20 * 1000);
    }
    return fut.get();
}

}  // namespace Ac658
}  // namespace Rv1106
