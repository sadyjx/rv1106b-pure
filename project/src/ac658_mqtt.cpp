#include "ac658_mqtt.hpp"

#include "ac658_v2_link.hpp"

#include <cstdio>
#include <cstdlib>
#include <functional>

#include <unistd.h>

namespace Rv1106 {
namespace Ac658 {
namespace V2 {

namespace {

std::string Quote(const std::string& s)
{
    return "\"" + s + "\"";
}

bool UnsafeAt(const std::string& s)
{
    return s.find('"') != std::string::npos || s.find('\\') != std::string::npos || s.find('\r') != std::string::npos;
}

int InterWindowMqttConnMs()
{
    const char* e = std::getenv("AC658_MIX_IW_CONN_MS");
    int         ms = (e && *e) ? std::atoi(e) : 30000;
    if (ms < 25000)
        ms = 25000;
    if (ms > 35000)
        ms = 35000;
    return ms;
}

bool ConnIsDown(int state)
{
    return state == 1 || state == 2 || state == 3 || state == 4 || state == 5 || state == 6 || state == 255;
}

AtStatus Fail(const std::string& detail)
{
    AtStatus st;
    st.detail = detail;
    return st;
}

bool QueryHasIp(AtClient& at, const std::string& cmd)
{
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
}

// 先查 AT+MIPCALL?。已有引号 IP 就不再拨。没有才 AT+MIPCALL=1,1。
// 查询应答可能排在下行 URC 后面：每次查询前先把环抽空，再连查三次。已激活时拨号回 CME 50。
AtStatus EnsureMipcall(AtClient& at, const char* tag, const std::function<void()>& prep)
{
    auto query_once = [&]() {
        if (prep)
            prep();
        at.DiscardPendingLines();
        std::fprintf(stderr, "%s: MIPCALL query\n", tag);
        return QueryHasIp(at, "AT+MIPCALL?");
    };
    for (int i = 0; i < 3; ++i) {
        if (query_once()) {
            std::fprintf(stderr, "%s: MIPCALL already up\n", tag);
            AtStatus ok;
            ok.ok = true;
            return ok;
        }
    }
    std::fprintf(stderr, "%s: MIPCALL\n", tag);
    AtStatus st = at.Retry("AT+MIPCALL=1,1", 10000, 3, MipcallHasIp);
    if (st.ok)
        return st;
    if (query_once()) {
        AtStatus ok;
        ok.ok = true;
        return ok;
    }
    return st;
}

bool ConnBusy(const AtStatus& st)
{
    return st.detail.find("cme 607") != std::string::npos || st.detail.find("cme 604") != std::string::npos;
}

}  // namespace

MqttSession::MqttSession(AtClient& at)
    : at_(at)
{
    at_.OnUrc([this](const UrcMsg& urc) { HandleUrc(urc); });
    at_.OnBatch([this] { ApplyConnBatch(); });
}

void MqttSession::HandleUrc(const UrcMsg& urc)
{
    if (urc.kind == "conn") {
        conn_batch_.push_back(urc.conn_state);
        if (extra_urc_)
            extra_urc_(urc);
        return;
    }
    if (urc.kind == "suback" && !urc.codes.empty()) {
        sub_code_    = urc.codes[0];
        suback_seen_ = true;
    }
    if (extra_urc_)
        extra_urc_(urc);
}

void MqttSession::ApplyConnBatch()
{
    if (conn_batch_.empty())
        return;
    const int last = conn_batch_.back();
    bool      earlier_down = false;
    if (last == 0) {
        for (std::size_t i = 0; i + 1 < conn_batch_.size(); ++i) {
            if (ConnIsDown(conn_batch_[i]))
                earlier_down = true;
        }
    }
    conn_batch_.clear();
    ApplyConnState(last, earlier_down);
}

void MqttSession::ApplyConnState(int state, bool earlier_down)
{
    conn_state_ = state;
    if (state == 0) {
        // 上一批已经因状态 3 拒绝时，单独一条 0 不解开拒绝。
        // 同一批里 3 后面又来了 0，以 0 为准。
        if (rejected_ && !earlier_down)
            return;
        connected_    = true;
        down_since_   = -1;
        need_active_  = false;
        state3_hits_  = 0;
        rejected_     = false;
        if (need_resub_ || earlier_down) {
            need_resub_ = false;
            if (!sub_topic_.empty())
                subscribed_ = false;
        }
        return;
    }
    if (state == 3) {
        connected_   = false;
        rejected_    = true;
        need_resub_  = false;
        need_active_ = false;
        down_since_  = -1;
        state3_hits_ = 0;
        last_error_  = "server rejected (conn state 3)";
        return;
    }
    if (state == 2 || state == 4) {
        if (reconnecting_)
            return;
        connected_   = false;
        need_active_ = true;
        need_resub_  = false;
        down_since_  = -1;
        last_error_  = state == 2 ? "conn state 2" : "conn state 4";
        return;
    }
    if (state == 1 || state == 5 || state == 6 || state == 255) {
        if (down_since_ < 0)
            down_since_ = at_.Now();
        need_resub_  = true;
        need_active_ = false;
        if (state == 5)
            last_error_ = "ping timeout (conn state 5)";
        else if (state == 255)
            last_error_ = "conn state 255";
    }
}

AtStatus MqttSession::BringUp(const MqttBringUp& cfg)
{
    cfg_         = cfg;
    rejected_    = false;
    connected_   = false;
    subscribed_  = false;
    sub_topic_.clear();
    disc_ms_     = cfg.disc_timeout_ms;
    need_resub_  = false;
    need_active_ = false;
    down_since_  = -1;
    state3_hits_ = 0;
    conn_batch_.clear();
    fresh_       = cfg.fresh;
    if (UnsafeAt(cfg.apn) || UnsafeAt(cfg.host) || UnsafeAt(cfg.client_id) || UnsafeAt(cfg.user) ||
        UnsafeAt(cfg.passwd))
        return Fail("account field contains quote or backslash");
    std::fprintf(stderr, "boot: CPIN\n");
    state_fail_   = 0;
    bringup_step_ = "cpin";

    AtStatus st = at_.Retry("AT+CPIN?", 1000, 3, CpinReady);
    if (!st.ok)
        return st;
    if (!cfun_checked_) {
        // 模组停在飞行模式（例如断网测试途中进程被杀）时 CEREG 永远注册不上，起链会一直失败。
        cfun_checked_ = true;
        int cfun      = -1;
        (void)at_.Command("AT+CFUN?", 2000, [&cfun](const std::string& line) {
            const std::size_t p = line.find("+CFUN:");
            if (p != std::string::npos)
                cfun = std::atoi(line.c_str() + p + 6);
            return LineIsOk(line) || LineIsError(line);
        });
        if (cfun == 0 || cfun == 4) {
            std::fprintf(stderr, "boot: CFUN=%d, set 1\n", cfun);
            LogGapLine("ac658_link state=cfun_fix cfun=%d mono_ms=%lld", cfun, GapMonoMs());
            (void)at_.Command("AT+CFUN=1", 15000,
                              [](const std::string& line) { return LineIsOk(line) || LineIsError(line); });
        }
    }
    std::fprintf(stderr, "boot: CEREG\n");
    bringup_step_ = "cereg";
    st = at_.Retry("AT+CEREG?", 2000, 30, CeregRegistered);
    if (!st.ok)
        return st;
    if (!cfg.apn.empty()) {
        std::fprintf(stderr, "boot: CGDCONT\n");
        const std::string cgd = "AT+CGDCONT=1,\"IP\",\"" + cfg.apn + "\"";
        st = at_.Retry(cgd, cfg.cgdcont_timeout_ms, cfg.cgdcont_tries, LineIsOk);
        if (!st.ok)
            return st;
    }
    bringup_step_ = "mipcall";
    st = EnsureMipcall(at_, "boot", [this] { (void)DrainRxDuringPub(); });
    if (!st.ok)
        return st;
    bringup_step_ = "conn";
    st = EnsureConn(cfg);
    if (!st.ok)
        return st;
    std::fprintf(stderr, "boot: MQTTSUB\n");
    bringup_step_ = "sub";
    sub_timeout_ = cfg.suback_timeout_ms;
    st           = Subscribe(cfg.down_topic, cfg.qos, cfg.suback_timeout_ms);
    if (!st.ok)
        return st;
    last_csq_ms_ = at_.Now();
    if (st.ok) {
        bringup_step_ = "done";
        (void)at_.TakeMatReady();  // 起链过程中模组开机报的 +MATREADY 已经处理过了
    }
    return st;
}

AtStatus MqttSession::Connect(const MqttAccount& cfg, int timeout_ms)
{
    if (rejected_)
        return Fail(last_error_.empty() ? "server rejected (conn state 3)" : last_error_);
    if (timeout_ms < 1000)
        timeout_ms = 45000;
    cfg_        = cfg;
    conn_state_ = -1;
    at_.ClearCme();
    const std::string cmd = "AT+MQTTCONN=" + std::to_string(cfg.connect_id) + "," + Quote(cfg.host) + "," +
                            std::to_string(cfg.port) + "," + Quote(cfg.client_id) + "," + Quote(cfg.user) + "," +
                            Quote(cfg.passwd);
    std::string err;
    if (!at_.WriteRaw(EnsureCr(cmd), &err))
        return Fail(err.empty() ? "write failed" : err);
    std::fprintf(stderr, "mqttconn wait_ms=%d\n", timeout_ms);
    const int start      = at_.Now();
    int       last_beat  = start;
    int       last_drain = start;
    bool      cmd_settled = false;
    while (at_.Now() - start <= timeout_ms) {
        // 命令还在主机队列里时只做 XFER。队列刚排空的那一拍也不要 STATUS，先让 UART 把 AT 写完。
        if (transport_.link && transport_.link->TxPending()) {
            at_.PumpWait(0);
        } else if (!cmd_settled) {
            cmd_settled = true;
            at_.Pump();
        } else {
            if (transport_.link && transport_.blk_down && at_.Now() - last_drain >= 200) {
                last_drain = at_.Now();
                std::string drain_err;
                (void)transport_.link->MaybeBlkDnDrain(32, &drain_err);
            }
            at_.Pump();
        }
        if (at_.Now() - last_beat >= 5000) {
            last_beat = at_.Now();
            const unsigned unsent = transport_.link ? transport_.link->LastRxUnsent() : 0;
            std::fprintf(stderr, "mqttconn waiting elapsed_ms=%d state=%d cme=%d rx_unsent=%u\n", at_.Now() - start,
                         conn_state_, at_.CmeCode(), unsent);
        }
        if (conn_state_ == 0) {
            connected_ = true;
            AtStatus ok;
            ok.ok = true;
            return ok;
        }
        if (rejected_ || conn_state_ == 3)
            return Fail("server rejected (conn state 3)");
        const int cme = at_.CmeCode();
        if (cme == 607 || cme == 604)
            return Fail(cme == 607 ? "mqtt connect cme 607" : "mqtt connect cme 604");
    }
    if (conn_state_ == 5) {
        std::fprintf(stderr, "mqttconn fail detail=ping elapsed_ms=%d state=%d\n", at_.Now() - start, conn_state_);
        return Fail("ping timeout (conn state 5)");
    }
    // 冷启动时 conn URC 会晚于会话真正连上。超时前问一次 MQTTSTATE，2 就是连上了。
    for (int i = 0; i < 3; ++i) {
        const int code = QueryMqttState();
        std::fprintf(stderr, "mqttconn state-query code=%d\n", code);
        if (code == 2) {
            std::fprintf(stderr, "mqttconn state 2 without urc elapsed_ms=%d\n", at_.Now() - start);
            conn_state_ = 0;
            connected_  = true;
            AtStatus ok;
            ok.ok = true;
            return ok;
        }
    }
    std::fprintf(stderr, "mqttconn fail detail=timeout elapsed_ms=%d state=%d cme=%d\n", at_.Now() - start,
                 conn_state_, at_.CmeCode());
    std::string detail = "mqtt connect timeout";
    if (at_.CmeCode() >= 0)
        detail += " cme " + std::to_string(at_.CmeCode());
    return Fail(detail);
}

AtStatus MqttSession::Subscribe(const std::string& topic, int qos, int timeout_ms)
{
    if (UnsafeAt(topic))
        return Fail("topic contains quote or backslash");
    sub_topic_   = topic;
    sub_qos_     = qos;
    sub_timeout_ = timeout_ms;
    suback_seen_ = false;
    sub_code_    = -1;
    const std::string cmd =
        "AT+MQTTSUB=" + std::to_string(cfg_.connect_id) + "," + Quote(topic) + "," + std::to_string(qos);
    AtStatus st = at_.Command(cmd, timeout_ms, [](const std::string& line) {
        int code = 128;
        return ParseSuback(line, &code) && code < 128;
    });
    if (!st.ok && suback_seen_ && sub_code_ >= 128)
        st.detail = "suback rejected";
    if (st.ok) {
        subscribed_    = true;
        need_resub_    = false;
        last_csq_ms_   = at_.Now();
        last_state_ms_ = last_csq_ms_;
    }
    return st;
}

AtStatus MqttSession::SendCfg(const char* tag)
{
    const std::string id = std::to_string(cfg_.connect_id);
    // keepalive、pingreq 只能在连接建立前设（调用方已 MQTTDISC）。设不上不挡起链，按模组默认 120 s 跑。
    if (cfg_.keepalive_s >= 0) {
        std::fprintf(stderr, "%s: MQTTCFG keepalive\n", tag);
        AtStatus st = at_.Retry("AT+MQTTCFG=\"keepalive\"," + id + "," + std::to_string(cfg_.keepalive_s), 2000, 1,
                                LineIsOk);
        if (!st.ok)
            LogGapLine("ac658_mqtt_cfg keepalive=%d ok=0 cme=%d mono_ms=%lld", cfg_.keepalive_s, at_.CmeCode(),
                       GapMonoMs());
    }
    if (cfg_.ping_s >= 0) {
        std::fprintf(stderr, "%s: MQTTCFG pingreq\n", tag);
        AtStatus st =
            at_.Retry("AT+MQTTCFG=\"pingreq\"," + id + "," + std::to_string(cfg_.ping_s), 2000, 1, LineIsOk);
        if (!st.ok)
            LogGapLine("ac658_mqtt_cfg pingreq=%d ok=0 cme=%d mono_ms=%lld", cfg_.ping_s, at_.CmeCode(), GapMonoMs());
    }
    if (cfg_.clean_session >= 0) {
        std::fprintf(stderr, "%s: MQTTCFG clean\n", tag);
        AtStatus st =
            at_.Retry("AT+MQTTCFG=\"clean\"," + id + "," + std::to_string(cfg_.clean_session), 2000, 1, LineIsOk);
        if (!st.ok)
            return st;
    }
    AtStatus ok;
    ok.ok = true;
    return ok;
}

void MqttSession::DiscIgnore()
{
    const std::string cmd = "AT+MQTTDISC=" + std::to_string(cfg_.connect_id);
    at_.Command(cmd, disc_ms_, [](const std::string& line) { return LineIsOk(line) || LineIsError(line); });
}

AtStatus MqttSession::EnsureConn(const MqttAccount& cfg)
{
    const std::string id = std::to_string(cfg.connect_id);
    auto              connect_checked = [&]() -> AtStatus {
        std::fprintf(stderr, "boot: MQTTCONN\n");
        AtStatus st = Connect(cfg, cfg.connect_timeout_ms);
        if (!st.ok)
            return st;
        std::fprintf(stderr, "boot: MQTTSTATE\n");
        return at_.Retry("AT+MQTTSTATE=" + id, 2000, 5, MqttStateUp);
    };
    if (fresh_) {
        std::fprintf(stderr, "boot: MQTTDISC\n");
        DiscIgnore();
        AtStatus st = SendCfg("boot");
        if (!st.ok)
            return st;
        st = connect_checked();
        if (st.ok || !ConnBusy(st))
            return st;
        std::fprintf(stderr, "boot: MQTTDISC\n");
        DiscIgnore();
        st = SendCfg("boot");
        if (!st.ok)
            return st;
        return connect_checked();
    }
    std::fprintf(stderr, "boot: MQTTSTATE\n");
    const int state = QueryMqttState();
    if (state == 2) {
        std::fprintf(stderr, "boot: MQTTSTATE 2, skip CONN\n");
        connected_ = true;
        AtStatus ok;
        ok.ok = true;
        return ok;
    }
    std::fprintf(stderr, "boot: MQTTDISC\n");
    DiscIgnore();
    AtStatus st = SendCfg("boot");
    if (!st.ok)
        return st;
    st = connect_checked();
    if (st.ok || !ConnBusy(st))
        return st;
    std::fprintf(stderr, "boot: MQTTDISC\n");
    DiscIgnore();
    st = SendCfg("boot");
    if (!st.ok)
        return st;
    return connect_checked();
}

bool MqttSession::DrainRxDuringPub()
{
    if (!transport_.link || !transport_.blk_down)
        return true;
    std::string err;
    if (!transport_.link->MaybeBlkDnDrain(32, &err))
        return false;
    at_.PumpWait(0);
    return true;
}

AtStatus MqttSession::Recover()
{
    if (transport_.link) {
        std::string err;
        (void)DrainRxDuringPub();
        std::fprintf(stderr, "recover: FLUSH\n");
        if (!transport_.link->FlushStream(&err))
            std::fprintf(stderr, "recover: flush fail %s\n", err.empty() ? "no reply" : err.c_str());
    }
    return Reconnect();
}

AtStatus MqttSession::HealInterWindow()
{
    if (rejected_)
        return Fail(last_error_.empty() ? "server rejected (conn state 3)" : last_error_);
    if (transport_.link) {
        std::string err;
        (void)DrainRxDuringPub();
        std::fprintf(stderr, "inter_window_heal: FLUSH\n");
        if (!transport_.link->FlushStream(&err))
            std::fprintf(stderr, "inter_window_heal: flush fail %s\n", err.empty() ? "no reply" : err.c_str());
    }
    const std::string id = std::to_string(cfg_.connect_id);
    auto              finish_if_state2 = [&]() -> AtStatus {
        const int code = QueryMqttState(3500);
        if (code != 2)
            return Fail("mqttstate not 2");
        connected_ = true;
        AtStatus st = at_.Retry("AT+MQTTSTATE=" + id, 5000, 4, MqttStateUp);
        if (!st.ok)
            return st;
        if (!subscribed_ && !sub_topic_.empty()) {
            st = Subscribe(sub_topic_, sub_qos_, sub_timeout_);
            if (!st.ok)
                return st;
        }
        AtStatus ok;
        ok.ok = true;
        return ok;
    };
    int last_code = -1;
    for (int round = 0; round < 6; ++round) {
        (void)DrainRxDuringPub();
        at_.DiscardPendingLines();
        for (int i = 0; i < 8; ++i)
            at_.PumpWait(0);
        last_code = QueryMqttState(3500);
        std::fprintf(stderr, "inter_window_heal: probe code=%d round=%d\n", last_code, round);
        if (last_code == 2) {
            AtStatus st = finish_if_state2();
            if (st.ok)
                return st;
            if (QueryMqttState(3500) == 2) {
                connected_ = true;
                std::fprintf(stderr, "inter_window_heal: trust mqttstate=2 (finish retry miss)\n");
                AtStatus ok;
                ok.ok = true;
                return ok;
            }
        }
        if (last_code == 0 || last_code == 1 || last_code == 3 || last_code == 5)
            break;
        usleep(50000);
    }
    if (last_code != 0 && last_code != 1 && last_code != 3 && last_code != 5) {
        for (int pass = 0; pass < 4; ++pass) {
            (void)DrainRxDuringPub();
            at_.DiscardPendingLines();
            for (int i = 0; i < 10; ++i)
                at_.PumpWait(0);
            std::fprintf(stderr, "inter_window_heal: state_retry pass=%d\n", pass);
            AtStatus st = at_.Retry("AT+MQTTSTATE=" + id, 5000, 4, MqttStateUp);
            if (st.ok) {
                connected_ = true;
                if (!subscribed_ && !sub_topic_.empty()) {
                    st = Subscribe(sub_topic_, sub_qos_, sub_timeout_);
                    if (!st.ok)
                        return st;
                }
                AtStatus ok;
                ok.ok = true;
                return ok;
            }
        }
        std::fprintf(stderr, "inter_window_heal: unreadable -> session reconnect\n");
        reconnecting_ = true;
        AtStatus st = ReconnectSessionOnly(InterWindowMqttConnMs());
        reconnecting_ = false;
        if (st.ok)
            return finish_if_state2();
        return Fail("mqttstate unreadable");
    }
    reconnecting_ = true;
    std::fprintf(stderr, "inter_window_heal: MQTTCONN path (no mipcall) conn_ms=%d\n", InterWindowMqttConnMs());
    AtStatus st = ReconnectSessionOnly(InterWindowMqttConnMs());
    reconnecting_ = false;
    if (!st.ok)
        return st;
    return finish_if_state2();
}

AtStatus MqttSession::ReconnectSessionOnly(int connect_timeout_ms)
{
    if (rejected_)
        return Fail(last_error_.empty() ? "server rejected (conn state 3)" : last_error_);
    need_active_ = false;
    down_since_  = -1;
    state3_hits_ = 0;
    connected_   = false;
    subscribed_  = false;
    std::fprintf(stderr, "reconnect_iw: MQTTDISC\n");
    at_.Retry("AT+MQTTDISC=" + std::to_string(cfg_.connect_id), disc_ms_, 1, LineIsOk);
    AtStatus st = SendCfg("reconnect_iw");
    if (!st.ok)
        return st;
    int conn_ms = connect_timeout_ms;
    if (conn_ms <= 0)
        conn_ms = cfg_.connect_timeout_ms > 0 ? cfg_.connect_timeout_ms : 90000;
    std::fprintf(stderr, "reconnect_iw: MQTTCONN timeout_ms=%d\n", conn_ms);
    st = Connect(cfg_, conn_ms);
    if (!st.ok)
        return st;
    const std::string id = std::to_string(cfg_.connect_id);
    std::fprintf(stderr, "reconnect_iw: MQTTSTATE\n");
    st = at_.Retry("AT+MQTTSTATE=" + id, 12000, 8, MqttStateUp);
    if (!st.ok)
        return st;
    std::fprintf(stderr, "reconnect_iw: MQTTSUB\n");
    return Subscribe(sub_topic_, sub_qos_, sub_timeout_);
}

AtStatus MqttSession::Reconnect()
{
    if (rejected_)
        return Fail(last_error_.empty() ? "server rejected (conn state 3)" : last_error_);
    reconnecting_ = true;
    need_active_  = false;
    down_since_   = -1;
    state3_hits_  = 0;
    connected_    = false;
    subscribed_   = false;
    std::fprintf(stderr, "reconnect: MQTTDISC\n");
    at_.Retry("AT+MQTTDISC=" + std::to_string(cfg_.connect_id), disc_ms_, 1, LineIsOk);
    AtStatus st = EnsureMipcall(at_, "reconnect", [this] { (void)DrainRxDuringPub(); });
    if (!st.ok) {
        reconnecting_ = false;
        return st;
    }
    const std::string id = std::to_string(cfg_.connect_id);
    st                   = SendCfg("reconnect");
    if (!st.ok) {
        reconnecting_ = false;
        return st;
    }
    std::fprintf(stderr, "reconnect: MQTTCONN\n");
    st = Connect(cfg_, 90000);
    if (!st.ok) {
        reconnecting_ = false;
        return st;
    }
    std::fprintf(stderr, "reconnect: MQTTSTATE\n");
    st = at_.Retry("AT+MQTTSTATE=" + id, 2000, 5, MqttStateUp);
    if (!st.ok) {
        reconnecting_ = false;
        return st;
    }
    std::fprintf(stderr, "reconnect: MQTTSUB\n");
    st            = Subscribe(sub_topic_, sub_qos_, sub_timeout_);
    reconnecting_ = false;
    return st;
}

AtStatus MqttSession::WaitPubAck(int timeout_ms)
{
    const int start = at_.Now();
    std::string fail_line;
    auto        match = [this, &fail_line](const std::string& line) {
        if (line.find("+MQTTURC:") != std::string::npos && line.find("\"publish\"") != std::string::npos)
            ++pub_wait_down_urc_;
        // CME/ERROR 是这条发布的结束，不是「回执还没到」。接着空等会把 8KB 下行环灌满。
        if (LineIsError(line)) {
            fail_line = line;
            return true;
        }
        return IsMqttPubAck(line);
    };
    auto finish_fail = [this](std::string detail) {
        if ((!connected_ || need_active_) && !last_error_.empty() && detail.find(last_error_) == std::string::npos)
            detail += ", " + last_error_;
        return Fail(detail);
    };
    while (at_.Now() - start <= timeout_ms) {
        // 回执常在写正文、抽下行时就已经解析出来了。先看一眼，再去读 STATUS（4 帧约 25ms）。
        AtStatus got = at_.TakeLine(match);
        if (!fail_line.empty())
            return finish_fail(fail_line);
        if (got.ok)
            return got;
        // 开了 BLK_DN 时 DrainRxDuringPub 每圈都读 STATUS 并更新峰值，不再单独采样。
        if (transport_.link && !transport_.blk_down)
            transport_.link->MaybeSampleStatusPeak(at_.Now());
        // 等 +MQTTPUB 时也按 STATUS 抽下行。LastRxUnsent 在整段 BLK_UP 期间不会更新，不能拿它当门槛。
        if (!DrainRxDuringPub())
            return Fail("down drain failed");
        if (!transport_.link || !transport_.blk_down)
            at_.PumpWait(0);
        AtStatus st = at_.WaitLine(0, match, 2);
        if (!fail_line.empty())
            return finish_fail(fail_line);
        if (st.ok)
            return st;
        if (!connected_ || need_active_)
            return finish_fail(last_error_.empty() ? "conn down during publish" : last_error_);
        st = at_.WaitLine(8, match, 2);
        if (!fail_line.empty())
            return finish_fail(fail_line);
        if (st.ok)
            return st;
        if (!connected_ || need_active_)
            return finish_fail(last_error_.empty() ? "conn down during publish" : last_error_);
    }
    return Fail("no +MQTTPUB");
}

bool MqttSession::online() const
{
    return connected_ && conn_state_ <= 0 && at_.Now() >= offline_until_ms_;
}

void MqttSession::NoteOfflineCme()
{
    // 602 未连接、603 正在连接、607 状态错误：模组的 MQTT 还没连上。2s 内不再发，免得每条都撞一次。
    const int cme = at_.CmeCode();
    if (cme == 602 || cme == 603 || cme == 607)
        offline_until_ms_ = at_.Now() + 2000;
}

AtStatus MqttSession::Publish(const std::string& topic, const std::string& payload, int qos, bool wait_ack,
                              const char* where)
{
    const char* const where_tag = where ? where : (wait_ack ? "idle" : "gap");
    if (!connected_)
        return Fail("not connected");
    // 模组在自己重连时 MQTTPUB 一定回 607，不发。调用方看 online() 决定留着还是丢。
    if (!online())
        return Fail("mqtt offline, conn state " + std::to_string(conn_state_));
    if (payload.size() > 4000)
        return Fail("payload longer than 4000");
    if (UnsafeAt(topic))
        return Fail("topic contains quote or backslash");
    const int gap = transport_.piece_gap_ms > 0 ? transport_.piece_gap_ms : 300;
    while (at_.Now() - last_pub_ms_ < gap) {
        if (!DrainRxDuringPub())
            return Fail("down drain failed");
        if (at_.Now() - last_pub_ms_ < gap)
            at_.Pump();
    }
    if (transport_.link && transport_.blk_down) {
        if (!DrainRxDuringPub())
            return Fail("down drain failed");
        if (transport_.link->LastRxUnsent() > 160) {
            std::fprintf(stderr, "pub_gap_slow rx_unsent=%u extra_ms=50\n",
                         static_cast<unsigned>(transport_.link->LastRxUnsent()));
            const int until = at_.Now() + 50;
            while (at_.Now() < until) {
                if (!DrainRxDuringPub())
                    return Fail("down drain failed");
                if (at_.Now() < until)
                    at_.Pump();
            }
        }
    }
    const int t0 = at_.Now();
    at_.ResetWireMarks();
    const std::string cmd = "AT+MQTTPUB=" + std::to_string(cfg_.connect_id) + "," + Quote(topic) + "," +
                            std::to_string(qos) + ",0,0," + std::to_string(payload.size());
    std::string err;
    waiting_pub_        = true;
    pub_wait_down_urc_  = 0;
    at_.DiscardPendingLines();
    if (!at_.WriteRaw(EnsureCr(cmd), &err)) {
        waiting_pub_ = false;
        return Fail(err.empty() ? "write failed" : err);
    }
    last_pub_ms_ = at_.Now();
    const int prompt_ms = transport_.blk_up ? 10000 : 3000;
    at_.SetWantPrompt(true);
    at_.ClearCme();
    const int prompt_limit = at_.Now() + prompt_ms;
    bool      got_prompt   = false;
    int       t_cmd_spi    = -1;
    int       prompt_spin  = 0;
    std::string at_err;
    while (at_.Now() <= prompt_limit) {
        if (at_.TakePrompt()) {
            got_prompt = true;
            break;
        }
        // 模组用 CME 拒绝进数据模式时不会给 '>'。继续等会把拒绝看成「没提示符」。
        if (at_.TakeErrorLine(&at_err) || !connected_ || need_active_) {
            at_.SetWantPrompt(false);
            waiting_pub_ = false;
            NoteOfflineCme();
            if (!at_err.empty())
                return Fail((!connected_ || need_active_) && !last_error_.empty() ? at_err + ", " + last_error_
                                                                                  : at_err);
            return Fail(last_error_.empty() ? "conn down during publish" : last_error_);
        }
        if (transport_.link && transport_.link->TxPending()) {
            // 命令还在主机队列里：只做 XFER，不要先读 STATUS。
            at_.PumpWait(0);
        } else {
            if (t_cmd_spi < 0)
                t_cmd_spi = at_.Now();
            ++prompt_spin;
            // 等 '>' 与 blk_down=false 一样只 PumpWait。这里走 MaybeBlkDnDrain/STATUS
            // 会把提示符窗口搅死（3s 无回显）。正文灌入后再按 blk_down 抽下行。
            at_.PumpWait(transport_.link ? 0 : 20);
        }
        if (at_.TakePrompt()) {
            got_prompt = true;
            break;
        }
    }
    at_.SetWantPrompt(false);
    if (!got_prompt) {
        waiting_pub_ = false;
        return Fail("no > prompt");
    }
    const int t_prompt = at_.Now();
    if (!at_.WriteRaw(payload, &err)) {
        waiting_pub_ = false;
        return Fail(err.empty() ? "write failed" : err);
    }
    int t_blk_done   = t_prompt;
    int t_tx_zero    = t_prompt;
    int body_via_blk = 0;
    // 50B XFER @ 100kHz 一帧约 5.1ms。1KB 要 21 帧，光时钟就超过 100ms，再夹 STATUS 会到 1s 以上。
    // 数据模式不变（'>' 之后仍是裸 payload）；>=96B 改走一块 BLK_UP。
    // 结果帧偶尔对不上时由 BlkUpFinishOutstanding 按已提交继续，不在这里把 2KB 切成 64。
    const bool bulk_body = transport_.link && (transport_.blk_up || payload.size() >= 96);
    if (bulk_body) {
        // 一块写完。以前有下行时切 256B、块间抽 rx，是怕 8KB 下行环在 BLK_UP 期间灌满；
        // 环已是 32KB（固件 919e7e5），每多一块却要多花 ARM/结果/STATUS 约 100ms（1.1KB 应答写 0.55s）。
        const int chunk = transport_.blk_up ? transport_.blk_chunk : 2044;
        if (!transport_.link->BlkUpDrainTxQueue(chunk, &err, transport_.blk_down)) {
            waiting_pub_ = false;
            return Fail(err.empty() ? "blk-up failed" : err);
        }
        t_blk_done   = at_.Now();
        body_via_blk = 1;
        // 921600 下按 10bit/字节留出 UART 时间。有下行时切成短暂停，停的间隙把环抽走。
        int uart_ms = static_cast<int>((payload.size() * 10) / 922) + 4;
        if (uart_ms > 40)
            uart_ms = 40;
        if (uart_ms < 1)
            uart_ms = 1;
        if (wait_ack) {
            // 后面 WaitPubAck 本来就边抽下行边等回执，只补 UART（460800，10bit/字节）还没走完的部分。
            // 正文落进 658 后 UART 就在发，写块这段已经算在里面；1.1KB 一块写完时通常不用再等。
            uart_ms = static_cast<int>((payload.size() * 10) / 461) + 4 - (t_blk_done - t_prompt);
            if (uart_ms > 0)
                transport_.link->YieldSpi(uart_ms);
        } else if (transport_.blk_down) {
            int left = uart_ms;
            while (left > 0) {
                const int slice = left > 8 ? 8 : left;
                transport_.link->YieldSpi(slice);
                left -= slice;
                if (!DrainRxDuringPub()) {
                    waiting_pub_ = false;
                    return Fail("down drain failed");
                }
            }
        } else {
            transport_.link->YieldSpi(uart_ms);
        }
        t_tx_zero = at_.Now();
    } else if (transport_.link) {
        const int limit = at_.Now() + 5000;
        while (transport_.link->TxPending() && at_.Now() <= limit)
            at_.PumpWait(0);
        if (transport_.link->TxPending()) {
            waiting_pub_ = false;
            return Fail("payload flush timeout");
        }
        if (!transport_.link->WaitTxUsedZeroFast(2000, &err)) {
            waiting_pub_ = false;
            return Fail(err.empty() ? "tx_used timeout" : err);
        }
        t_tx_zero = at_.Now();
    }
    if (!wait_ack) {
        waiting_pub_ = false;
        const int t_done = at_.Now();
        last_pub_ms_     = t_done;
        LogGapLine("ac658_pub where=%s wait_ack=0 ok=1 bytes=%zu drain_ms=%d ack_ms=0 reason=- mono_ms=%lld",
                   where_tag, payload.size(), t_done - t0, GapMonoMs());
        return AtStatus{true, false, {}};
    }
    const int ack_ms = transport_.blk_up ? 15000 : 3000 + static_cast<int>((payload.size() + 49) / 50) * 200;
    AtStatus  st     = WaitPubAck(ack_ms);
    waiting_pub_ = false;
    if (!st.ok) {
        NoteOfflineCme();
        LogGapLine("ac658_pub where=%s wait_ack=1 ok=0 bytes=%zu drain_ms=%d ack_ms=-1 reason=%s mono_ms=%lld",
                   where_tag, payload.size(), t_tx_zero - t0, st.detail.c_str(), GapMonoMs());
        return st;
    }
    const int t_ack = at_.Now();
    // 手册同步点是 +MQTTPUB 然后 OK。OK 还没到就发下一条 AT，会写进仍未结束的结果码。
    if (at_.LineOkMs() < 0) {
        const int ok_limit = t_ack + 200;
        for (int n = 0; n < 40 && at_.LineOkMs() < 0 && at_.Now() <= ok_limit; ++n) {
            if (!DrainRxDuringPub())
                break;
            if (!transport_.link || !transport_.blk_down)
                at_.PumpWait(transport_.link ? 0 : 8);
        }
    }
    last_pub_ms_    = t_ack;
    const int raw_pub  = at_.WirePubMs();
    const int line_pub = at_.LinePubMs();
    const int raw_ok   = at_.WireOkMs();
    const int line_ok  = at_.LineOkMs();
    const int raw_pr   = at_.WirePromptMs();
    LogGapLine("ac658_pub where=%s wait_ack=1 ok=1 bytes=%zu drain_ms=%d ack_ms=%d reason=- mono_ms=%lld",
               where_tag, payload.size(), t_tx_zero - t0, t_ack - t_tx_zero, GapMonoMs());
    std::fprintf(stderr,
                 "pub_timing bytes=%zu at_to_prompt_ms=%d blk_ms=%d wait_tx_ms=%d ack_ms=%d total_ms=%d blk=%d "
                 "pub_wait_down_urc=%d\n",
                 payload.size(), t_prompt - t0, t_blk_done - t_prompt, t_tx_zero - t_blk_done, t_ack - t_tx_zero,
                 t_ack - t0, transport_.blk_up ? 1 : 0, pub_wait_down_urc_);
    std::fprintf(stderr,
                 "pub_stage cmd_spi_ms=%d prompt_ms=%d prompt_raw_ms=%d payload_spi_ms=%d raw_mqttpub_ms=%d "
                 "line_mqttpub_ms=%d raw_ok_ms=%d line_ok_ms=%d body_blk=%d prompt_spins=%d\n",
                 t_cmd_spi < 0 ? -1 : t_cmd_spi - t0, t_prompt - t0, raw_pr < 0 ? -1 : raw_pr - t0, t_tx_zero - t0,
                 raw_pub < 0 ? -1 : raw_pub - t0, line_pub < 0 ? -1 : line_pub - t0, raw_ok < 0 ? -1 : raw_ok - t0,
                 line_ok < 0 ? -1 : line_ok - t0, body_via_blk, prompt_spin);
    if (transport_.link) {
        const StatusPeak& pk = transport_.link->status_peak();
        std::fprintf(stderr, "status_peak tx_used=%u rx_used=%u rx_unsent=%u\n", pk.max_tx_used, pk.max_rx_used,
                     pk.max_rx_unsent);
    }
    return st;
}

bool MqttSession::PollCsq(std::string* err)
{
    if (!connected_ || !subscribed_ || waiting_pub_)
        return true;
    const int now = at_.Now();
    if (last_csq_ms_ != 0 && now - last_csq_ms_ < 10000)
        return true;
    last_csq_ms_ = now;
    // 也用来察觉 AT 失联：和 MQTTSTATE 共用计数，拿到 OK/ERROR 清零，超时累加，连着 3 次交给上层恢复。
    // 等到 OK/ERROR 再走。以前只写不等，紧跟的命令会和它挤进同一帧：模组把
    // "AT+CSQ\rAT+MHTTPCREATE=..." 整个拒成 +CME ERROR: 4，那张图就没传（base_20261020_161040）。
    AtStatus st = at_.Command("AT+CSQ", 1000, [](const std::string& line) { return LineIsOk(line) || LineIsError(line); });
    if (!st.ok && err)
        *err = st.detail;
    if (st.ok) {
        state_fail_ = 0;
    } else if (++state_fail_ >= 3) {
        state_fail_ = 0;
        at_dead_    = true;
        std::fprintf(stderr, "csq/mqttstate no answer x3, at dead\n");
    }
    return true;
}

int MqttSession::QueryMqttState(int timeout_ms)
{
    if (timeout_ms < 500)
        timeout_ms = 2000;
    int      code = -1;
    AtStatus st   = at_.Command("AT+MQTTSTATE=" + std::to_string(cfg_.connect_id), timeout_ms,
                              [&](const std::string& line) {
                                  const std::string t = line;
                                  if (LineIsError(line))
                                      return true;
                                  if (t.find("+MQTTSTATE:") == std::string::npos || t.find("+MQTTURC:") != std::string::npos)
                                      return false;
                                  const std::size_t colon = t.find(':');
                                  if (colon == std::string::npos)
                                      return false;
                                  std::size_t i = colon + 1;
                                  while (i < t.size() && (t[i] == ' ' || t[i] == '\t'))
                                      ++i;
                                  if (i >= t.size() || t[i] < '0' || t[i] > '9')
                                      return false;
                                  if (i + 1 < t.size() && t[i + 1] >= '0' && t[i + 1] <= '9')
                                      return false;
                                  code = t[i] - '0';
                                  return true;
                              });
    return st.ok ? code : -1;
}

void MqttSession::Tick()
{
    at_.Pump();
    if (at_.TakeMatReady() && connected_) {
        // 模组自己重启了（看门狗、掉电、MREBOOT），MQTT 连接没了。不等 MQTTSTATE 连着两次 3（约 20s），
        // 直接交给上层完整起链（BringUp 会等注册、拨号、连 MQTT、订阅）。
        std::fprintf(stderr, "module rebooted (+MATREADY), bring up again\n");
        LogGapLine("ac658_link state=module_reboot mono_ms=%lld", GapMonoMs());
        connected_   = false;
        subscribed_  = false;
        need_active_ = false;
        return;
    }
    if (rejected_)
        return;
    if (need_active_ || (down_since_ >= 0 && at_.Now() - down_since_ >= 90000)) {
        AtStatus st = Reconnect();
        if (!st.ok)
            last_error_ = st.detail;
        return;
    }
    if (connected_ && !subscribed_ && !sub_topic_.empty()) {
        AtStatus st = Subscribe(sub_topic_, sub_qos_, sub_timeout_);
        if (!st.ok)
            last_error_ = st.detail;
    }
    if (connected_ && subscribed_ && !waiting_pub_ && last_state_ms_ >= 0 && at_.Now() - last_state_ms_ >= 10000) {
        last_state_ms_ = at_.Now();
        const int code = QueryMqttState();
        // AT 连续不回（模组重启后回到 115200、658 还在 460800 等）时会话自己察觉不到，交给上层恢复链路。
        state_fail_ = code < 0 ? state_fail_ + 1 : 0;
        if (state_fail_ >= 3) {
            state_fail_ = 0;
            at_dead_    = true;
            std::fprintf(stderr, "mqttstate no answer x3, at dead\n");
        }
        // 模组自己重连成功却没报 conn 0 时，靠这里解开 online()；ApplyConnState 也会补订阅。
        if (code == 2 && conn_state_ > 0) {
            std::fprintf(stderr, "mqttstate 2 while conn state %d, treat as up\n", conn_state_);
            ApplyConnState(0, false);
        }
        if (code == 3) {
            ++state3_hits_;
            std::fprintf(stderr, "mqttstate 3 count=%d\n", state3_hits_);
            if (state3_hits_ >= 2) {
                state3_hits_ = 0;
                std::fprintf(stderr, "reconnect: MQTTSTATE 3 x2\n");
                AtStatus st = Reconnect();
                if (!st.ok)
                    last_error_ = st.detail;
                return;
            }
        } else if (code >= 0) {
            state3_hits_ = 0;
        }
    }
    if (transport_.link) {
        // MaybeBlkDnDrain 自己读 STATUS 并更新峰值；只有不走它时才单独采样（每秒 4 帧约 25ms）。
        if (!transport_.blk_down || waiting_pub_)
            transport_.link->MaybeSampleStatusPeak(at_.Now());
        if (transport_.blk_down && !waiting_pub_) {
            // 空闲时 XFER 一拍只带 47B，一条 0x0200 下行要好几拍（验收里 mcu 滞留中位 0.3s）。
            // 超过一拍的量直接 BLK_DN 拉走。
            std::string err;
            (void)transport_.link->MaybeBlkDnDrain(64, &err);
        }
    }
    std::string err;
    PollCsq(&err);
}

}  // namespace V2
}  // namespace Ac658
}  // namespace Rv1106
