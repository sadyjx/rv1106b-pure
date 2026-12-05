#ifndef RV1106B_AC658_MQTT_HPP
#define RV1106B_AC658_MQTT_HPP

#include "ac658_at.hpp"
#include "ac658_v2.hpp"

#include <string>
#include <vector>

namespace Rv1106 {
namespace Ac658 {
namespace V2 {
class Driver;
}
}
}

// 开机到订阅，以及数据模式发布。账号由调用方传入，本文件不写死密码。
// 主程序短消息：BringUp / Connect + Subscribe + Publish。enable_ac658=1 时由 ac658_dual 调用。

namespace Rv1106 {
namespace Ac658 {
namespace V2 {

struct MqttAccount {
    std::string host;
    int         port           = 31193;
    std::string client_id;
    std::string user;
    std::string passwd;
    std::string apn;
    std::string down_topic     = "watch/ab5682c/down";
    std::string up_topic       = "watch/ab5682c/data";
    int         connect_id     = 0;
    // 小于 0 表示配置里没写，不发 AT+MQTTCFG。0 是合法的显式值。
    int         keepalive_s    = -1;
    // AT+MQTTCFG="pingreq"：模组发 PINGREQ 的间隔（60–86400 s，默认 120）。和 keepalive 一起改，
    // 只缩短 keepalive 会让 broker 在 1.5 倍 keepalive 内等不到心跳把连接踢掉。
    int         ping_s         = -1;
    int         clean_session  = -1;
    int         qos            = 0;
    // AT+MQTTCONN 等到 conn 0 的时间。重连和 PHY 复位后的开机用更长的值。
    int         connect_timeout_ms = 45000;
};

// MQTT 数据模式载荷走 BLK_UP 时由探针填入；下行大 URC 可配合 BLK_DN。
struct MqttTransport {
    Driver* link           = nullptr;
    bool    blk_up         = false;
    bool    blk_down       = false;
    int     piece_gap_ms   = 300;
    int     blk_chunk      = 2044;
};

struct MqttBringUp : MqttAccount {
    int cgdcont_timeout_ms = 2000;
    int cgdcont_tries      = 3;
    int cfg_timeout_ms     = 2000;
    int cfg_tries          = 1;
    int suback_timeout_ms  = 20000;
    // AT+MQTTDISC=0。手册没写超时，取 5 秒、只发一次。
    int disc_timeout_ms    = 5000;
    // 真：先 MQTTDISC 再 MQTTCONN。假：MQTTSTATE 已是 2 就沿用，只重订。
    bool fresh             = false;
};

class MqttSession {
public:
    explicit MqttSession(AtClient& at);

    void OnUrc(std::function<void(const UrcMsg&)> cb) { extra_urc_ = std::move(cb); }

    AtStatus BringUp(const MqttBringUp& cfg);
    AtStatus Connect(const MqttAccount& cfg, int timeout_ms = 45000);
    AtStatus Subscribe(const std::string& topic, int qos, int timeout_ms);
    // wait_ack 为假时，payload 排空后立刻返回，不等 +MQTTPUB。片间插发用这条，避免堵满 15s。
    // where 只用于 ac658_pub 日志，缺省按 wait_ack 记 idle/gap。
    AtStatus Publish(const std::string& topic, const std::string& payload, int qos, bool wait_ack = true,
                     const char* where = nullptr);
    // 一次 MQTTDISC + MQTTCONN + MQTTSUB。失败不再自动重试，由调用方决定是否放弃。
    AtStatus Recover();
    // 混跑窗间：不走 CPIN/Flush，优先 MQTTSTATE=2，否则 Reconnect + 校验。
    AtStatus HealInterWindow();

    void SetTransport(const MqttTransport& t) { transport_ = t; }
    const MqttTransport& transport() const { return transport_; }

    // 连上并且不在等发布回执时，距上次满 10s 发一次 AT+CSQ，等到 OK/ERROR 才返回。
    bool PollCsq(std::string* err);
    void Tick();

    bool        connected() const { return connected_; }
    // 能发布：连着，模组不在自己重连（conn 1/5/6/255），2s 内也没被 602/603/607 拒过。
    bool        online() const;
    // AT 连续不回（模组重启后波特率对不上等）。取一次清一次，交给上层恢复链路。
    bool        TakeAtDead()
    {
        const bool v = at_dead_;
        at_dead_     = false;
        return v;
    }
    // 最近一次 BringUp 停在哪一步（cpin/cereg/cgdcont/mipcall/conn/sub/done）。
    const char* bringup_step() const { return bringup_step_; }
    bool        rejected() const { return rejected_; }
    int         pub_wait_down_urc() const { return pub_wait_down_urc_; }
    void        ResetPubWaitStats() { pub_wait_down_urc_ = 0; }
    bool        subscribed() const { return subscribed_; }
    std::string LastError() const { return last_error_; }

private:
    void     HandleUrc(const UrcMsg& urc);
    void     ApplyConnBatch();
    void     ApplyConnState(int state, bool earlier_down);
    AtStatus Reconnect();
    // 混跑窗间：MQTTDISC/CONN/SUB，不碰 MIPCALL（透传后 PDP 仍有效）。
    // connect_timeout_ms>0 覆盖 MQTTCONN 预算（混跑窗间建议 25–35s）。
    AtStatus ReconnectSessionOnly(int connect_timeout_ms = 0);
    // 发布过程中把下行环抽到阈值下，避免只在发布前抽、单条上行里水位冲高。
    bool     DrainRxDuringPub();
    AtStatus SendCfg(const char* tag);
    void     DiscIgnore();
    AtStatus EnsureConn(const MqttAccount& cfg);
    // 解析到单个数字则返回该值，超时或不是单个数字返回 -1。
    int      QueryMqttState(int timeout_ms = 2000);

    AtClient&   at_;
    MqttAccount cfg_{};
    bool        connected_   = false;
    bool        rejected_    = false;
    bool        subscribed_  = false;
    bool        need_resub_  = false;
    bool        need_active_ = false;
    bool        reconnecting_ = false;
    bool        waiting_pub_ = false;
    int         pub_wait_down_urc_ = 0;
    int         conn_state_  = -1;
    int         down_since_  = -1;
    int         last_state_ms_ = -1;
    // 周期 AT+MQTTSTATE 连续返回 3 的次数。中间任何一次不是 3 就清零。
    int         state3_hits_ = 0;
    std::vector<int> conn_batch_;
    int         sub_code_    = -1;
    bool        suback_seen_ = false;
    int         last_csq_ms_ = 0;
    int         last_pub_ms_ = -1000000;
    std::string last_error_;
    std::function<void(const UrcMsg&)> extra_urc_;
    std::string sub_topic_;
    int         sub_qos_     = 0;
    int         sub_timeout_ = 20000;
    int         disc_ms_     = 5000;
    bool        fresh_       = false;
    // 进程里第一次 BringUp 查一次 AT+CFUN?，模组被留在飞行模式时拉回 1。
    bool        cfun_checked_ = false;
    int         offline_until_ms_ = 0;
    int         state_fail_       = 0;
    bool        at_dead_          = false;
    const char* bringup_step_     = "";
    void        NoteOfflineCme();
    MqttTransport transport_{};

    AtStatus WaitPubAck(int timeout_ms);
};

}  // namespace V2
}  // namespace Ac658
}  // namespace Rv1106

#endif
