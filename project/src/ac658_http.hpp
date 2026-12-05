#ifndef RV1106B_AC658_HTTP_HPP
#define RV1106B_AC658_HTTP_HPP

#include "ac658_at.hpp"

#include <functional>
#include <string>

// ML307Y HTTP 手册 V6.1.5。数据模式写正文，URC 按长度拼接。
// 650–658 是命令的 CME 错误码，不是 +MHTTPURC: "err" 里的 1–10。
//
// 量产传图走 PostChunked：AT+MHTTPCONTENT 按 kHttpAtChunkMax（4096）分包，
// 末片 eof=0，前面的片 eof=1。片间由 between_chunks 插 MQTT；正文排空回调里不抽。
// 等 '>' / OK 时 AtClient 仍会收下行 URC。
// TCP 透传 POST 不在本类，探针 --tcp-http-upload-img 仅作可选独占提速。

namespace Rv1106 {
namespace Ac658 {
namespace V2 {

struct HttpResult {
    bool        ok          = false;
    int         id          = -1;
    int         status      = 0;
    int         cme         = -1;
    int         urc_err     = 0;
    std::string header;
    std::string body;
    std::string detail;
    int         content_len = 0;  // Download：服务器给的正文总长
    long long   received    = 0;  // Download：已交给 sink 的字节数
};

// 手册单次 MHTTPCONTENT 数据 0～4096。eof=1 表示后面还有片。
constexpr int kHttpAtChunkMax = 4096;

struct HttpGapStats {
    int up          = 0;
    int down        = 0;
    int down_nosend = 0;
    int down_defer  = 0;
};

struct HttpChunkOpts {
    int chunk = kHttpAtChunkMax;
    // 非空则在写 body 之前发 AT+MHTTPCFG="header"。不要含引号。
    std::string content_type;
    // 每片裸 body 已写入端口之后、等 OK 之前。SPI 在这里做 BLK_UP 排空。
    // 回调里不要优先抽 MQTT。
    std::function<bool(int nbytes, std::string* err)> after_body;
    // 一片已被模块接受、后面还有下一片时调用。AT 已回到命令态。
    // 这里可以插一条已排队的 MQTT，不要在回调里等 15s 发布应答。
    std::function<void(int piece_done, HttpGapStats* stats)> between_chunks;
    // MHTTPREQUEST 回 OK 后、等服务器回应期间反复调用（正常约 1–2s，网差时到超时）。AT 在命令态，
    // 模组在后台收发 HTTP。回调可以收发 MQTT，但返回前它发出的命令要有最终结果，后面还要 MHTTPDEL。
    std::function<void(HttpGapStats* stats)> while_waiting;
    // 返回 true 则中止这一次传图（关 4G 时用）。空表示不中止。
    std::function<bool()> stop;
};

// 大文件 GET（OTA）。正文不进 HttpResult::body，按到达顺序交给 sink。
// 串口没有流控，658 接收环约 32 KB：主机抽得比模组吐得慢就会丢数据，调用方必须核对 MD5。
struct HttpDownloadOpts {
    // 返回 false 中止下载。
    std::function<bool(const std::string& data)> sink;
    // 每圈调用一次，用 BLK_DN 把模组吐出的数据抽上来。
    std::function<void()> pump;
    // >0 时设 AT+MHTTPCFG="fragment"：模组把收到的数据切成不超过 fragment_size（≤1024）字节、
    // 间隔 fragment_ms 往串口吐。0 是模组默认（按网络包原样立刻吐）。
    int fragment_size = 0;
    int fragment_ms   = 0;
    int idle_timeout_ms  = 30000;   // 这么久没有新正文就放弃
    int total_timeout_ms = 1800000;  // 整体上限
    // 约每秒一次：已收字节、总长（还不知道时为 0）。
    std::function<void(long long got, int total)> progress;
};

class HttpSession {
public:
    explicit HttpSession(AtClient& at);
    // 构造时把 AtClient 的 OnHttp 指向自己，析构时清掉：之后迟到的 +MHTTPURC 不能再调到已经销毁的对象。
    ~HttpSession();
    HttpSession(const HttpSession&)            = delete;
    HttpSession& operator=(const HttpSession&) = delete;

    AtStatus Get(const std::string& url, HttpResult* out);
    // 整段一次 MHTTPCONTENT（eof=0）。短正文用这个；超过 kHttpAtChunkMax 的图用 PostChunked。
    // content_type 非空时作为 AT+MHTTPCFG="header" 的整行，例如 "Content-Type: application/json"。
    AtStatus Post(const std::string& url, const std::string& body, HttpResult* out,
                  const std::string& content_type = "");
    AtStatus PostChunked(const std::string& url, const std::string& body, HttpResult* out,
                         const HttpChunkOpts& opts = {});
    // 只在独占模组时用（OTA）：期间不能插 MQTT 命令。https 由模组做 TLS（SSL 上下文 0，不校验证书）。
    // 下载中模组复位（收到 +MATREADY）立刻返回，detail 为 "module rebooted"，不再发 MHTTPTERM / MHTTPDEL。
    AtStatus Download(const std::string& url, HttpResult* out, const HttpDownloadOpts& opts);

private:
    AtStatus Exchange(const std::string& url, int method, const std::string* body, HttpResult* out,
                      const std::string& content_type = "");
    // MHTTPCREATE，再设连接/回应超时。失败重试一次；651（无空闲实例）时先把 0–3 都删掉。
    AtStatus Create(const std::string& origin, HttpResult* out);
    AtStatus WaitBody(int timeout_ms, HttpResult* out, const std::function<void(HttpGapStats*)>& while_waiting = {},
                      HttpGapStats* stats = nullptr, const std::function<bool()>& stop = {});
    void     Delete(int id);

    AtClient& at_;
    HttpResult* cur_ = nullptr;
    std::function<bool(const std::string&)> sink_;
};

bool SplitHttpUrl(const std::string& url, std::string* origin, std::string* path);
bool JsonStringField(const std::string& json, const char* key, std::string* out);

}  // namespace V2
}  // namespace Ac658
}  // namespace Rv1106

#endif
