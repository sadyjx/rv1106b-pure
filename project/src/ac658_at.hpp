#ifndef RV1106B_AC658_AT_HPP
#define RV1106B_AC658_AT_HPP

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

// AT 行解析和命令收发。字节口可以是 v2 Driver，也可以是单测里的假口。
// 不发 AT+IPR。默认波特率是 658 握手目标 460800。
// 切到 921600 用 AC658_UART_BAUD=921600 或 --uart-baud 921600（CTRL SET_BAUD）。

namespace Rv1106 {
namespace Ac658 {
namespace V2 {

class AtPort {
public:
    virtual ~AtPort() = default;
    virtual bool Write(const std::string& data, std::string* err) = 0;
    virtual bool Poll(int wait_ms, std::string* err) = 0;
    virtual std::string Pull() = 0;
    // 还有写进来、没送到模组的字节。等结果的循环这时不空等：180B 的 MHTTPREQUEST
    // 按 Poll(20) 一拍 47B 要送 0.4s。
    virtual bool TxPending() const { return false; }
};

struct PublishMsg {
    int         connect_id = 0;
    int         mid        = 0;
    int         total_len  = 0;
    std::string payload;
};

struct HttpMsg {
    std::string kind;
    int         id          = -1;
    int         code        = 0;
    int         content_len = 0;
    int         sum_len     = 0;
    int         cur_len     = 0;
    std::string data;
};

struct UrcMsg {
    std::string              kind;
    std::string              raw;
    int                      connect_id = -1;
    int                      conn_state = -1;
    std::vector<int>         codes;
};

class AtParser {
public:
    void Feed(const std::string& bytes);
    // 只有发布数据模式在等提示符时才认 '>'。平时行内容里的 '>' 不当提示符。
    void SetWantPrompt(bool on);

    bool NextLine(std::string* line);
    bool NextPrompt();
    bool NextPublish(PublishMsg* msg);
    bool NextHttp(HttpMsg* msg);
    bool NextUrc(UrcMsg* urc);

    // 缓冲区开头是一条还没收全的 +MHTTPURC，后面到的字节都在等它。
    bool HttpPending() const { return http_pending_; }
    // 丢掉这条收不全的 +MHTTPURC，后面的字节重新按行解析。模组在发这一包的半路复位时，剩下的字节永远不会来。
    void DropPendingHttp();
    // 清空缓冲和还没取走的结果。658 复位后流从头开始，旧的半包不能留着。
    void Reset();

private:
    struct Partial {
        int         total    = 0;
        int         declared = 0;
        std::string payload;
    };

    void Drain();
    bool TakePrompt();
    int  ResyncPublish(std::size_t pos);
    int  TakePublishPiece(std::size_t pos, int cid, int mid, int total, int plen, std::size_t pay);
    int  TryPublish(std::size_t pos);
    int  TryHttp(std::size_t pos);

    std::string              buf_;
    bool                     want_prompt_ = false;
    bool                     skip_pair_ = false;
    char                     last_end_  = 0;
    std::vector<std::string> lines_;
    int                      prompts_   = 0;
    std::vector<PublishMsg>  pubs_;
    std::vector<HttpMsg>     https_;
    std::vector<UrcMsg>      urcs_;
    std::map<int, Partial>   parts_;
    bool                     http_pending_ = false;
};

struct AtStatus {
    bool        ok      = false;
    bool        saw_cme = false;
    std::string detail;
};

class AtClient {
public:
    AtClient(AtPort& port, std::function<int()> now_ms);

    void OnUrc(std::function<void(const UrcMsg&)> cb) { on_urc_ = std::move(cb); }
    void OnPublish(std::function<void(const PublishMsg&)> cb) { on_pub_ = std::move(cb); }
    void OnHttp(std::function<void(const HttpMsg&)> cb) { on_http_ = std::move(cb); }
    // 一次 Pump 把当前字节都解析完之后调用。同一批里的多条 conn 由会话取最后一条。
    void OnBatch(std::function<void()> cb) { on_batch_ = std::move(cb); }

    // 成功谓词命中就返回，不再把更早的 OK 当成这一次的成功。
    // CME/CMS 只记下，仍然等到超时。次数由调用方循环。
    AtStatus Command(const std::string& cmd, int timeout_ms,
                     const std::function<bool(const std::string&)>& ok_line);

    AtStatus Retry(const std::string& cmd, int timeout_ms, int tries,
                   const std::function<bool(const std::string&)>& ok_line);

    // 不再发命令，只等一行。数据模式发出载荷后等 +MQTTPUB: 用这个。
    // poll_ms：开头 300ms 内每次 Poll 前的空等，之后回到 20。'>'、OK 这类几毫秒就回的行传 2，
    // 省掉 Poll(20) 每拍先睡的 19ms；模组迟迟不回时也不会一直密集轮询（PHY_INT 是自旋等）。
    AtStatus WaitLine(int timeout_ms, const std::function<bool(const std::string&)>& ok_line, int poll_ms = 20);
    // 只看已经解析出来的行，不 Poll。没命中的行和 WaitLine 一样丢掉。
    AtStatus TakeLine(const std::function<bool(const std::string&)>& ok_line);

    // 把已经在缓冲区里的字节解析掉。连续运行时用。
    void Pump();
    // wait_ms 传给 Poll。下行压测用 0，避免 Poll(20) 把环积满。
    void PumpWait(int wait_ms);
    void DiscardPendingLines();
    // 取出一条 ERROR / +CME ERROR / +CMS ERROR。没有则返回假，其它行留着。
    bool TakeErrorLine(std::string* line);
    bool WriteRaw(const std::string& data, std::string* err);
    bool TakePrompt();
    int  Now() const { return now_ms_ ? now_ms_() : 0; }

    bool        WaitPrompt(int timeout_ms, int poll_ms = 20);
    void        SetWantPrompt(bool on);
    std::string LastDetail() const { return last_detail_; }
    bool        HaveCsq() const { return have_csq_; }
    // 收到过 +MATREADY（模组开机/重启完成）。取一次清一次。
    bool        TakeMatReady()
    {
        const bool v = matready_;
        matready_    = false;
        return v;
    }
    // 到现在一共收到过几次 +MATREADY。下载这类长操作开始时记下，变了就是模组中途复位了。
    unsigned    MatReadyCount() const { return matready_n_; }
    // 恢复链路时调：清空解析器和还没取走的行。
    void        ResetParser();
    int         Rssi() const { return rssi_; }
    int         Ber() const { return ber_; }
    int         CmeCode() const { return cme_code_; }
    void        ClearCme();
    void        ResetWireMarks();
    int         WirePromptMs() const { return wire_prompt_ms_; }
    int         WirePubMs() const { return wire_pub_ms_; }
    int         WireOkMs() const { return wire_ok_ms_; }
    int         LinePubMs() const { return line_pub_ms_; }
    int         LineOkMs() const { return line_ok_ms_; }

private:
    void Dispatch();

    AtPort&                              port_;
    std::function<int()>                 now_ms_;
    AtParser                             parser_;
    std::vector<std::string>             lines_;
    std::function<void(const UrcMsg&)>   on_urc_;
    std::function<void(const PublishMsg&)> on_pub_;
    std::function<void(const HttpMsg&)>  on_http_;
    std::function<void()>                on_batch_;
    std::string                          last_detail_;
    bool                                 saw_cme_  = false;
    int                                  cme_code_ = -1;
    bool                                 have_csq_ = false;
    bool                                 matready_ = false;
    unsigned                             matready_n_ = 0;
    int                                  http_quiet_since_ = -1;
    int                                  rssi_     = 255;
    int                                  ber_      = 255;
    int                                  wire_prompt_ms_ = -1;
    int                                  wire_pub_ms_    = -1;
    int                                  wire_ok_ms_     = -1;
    int                                  line_pub_ms_    = -1;
    int                                  line_ok_ms_     = -1;

    void NoteLine(const std::string& line);
};

bool LineIsOk(const std::string& line);
bool LineIsError(const std::string& line);
bool CpinReady(const std::string& line);
bool CeregRegistered(const std::string& line);
bool MipcallHasIp(const std::string& line);
bool MqttStateUp(const std::string& line);
bool ParseCsq(const std::string& line, int* rssi, int* ber);
bool ParseConnUrc(const std::string& line, int* state);
bool ParseSuback(const std::string& line, int* code);
bool IsMqttPubAck(const std::string& line);

std::string EnsureCr(std::string cmd);

// 结构化混跑日志：stderr，并追加到 /tmp/ac658_gap.log（tmpfs，不写 /userdata）。
void LogGapLine(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
long long GapMonoMs();

}  // namespace V2
}  // namespace Ac658
}  // namespace Rv1106

#endif
