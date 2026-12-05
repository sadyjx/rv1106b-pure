
#include "mqtt.hpp"

#include "ac658_dual.hpp"

#include <atomic>
#include <deque>
#include <iostream>
#include <mutex>

#include "hv/mqtt_client.h"

#include "msg_errcode.hpp"
#include "msg_format.hpp"
#include "msg_proto.hpp"
#include "msg_traits.hpp"

#define LOG std::cout << "[Mqtt] "
#define LOG_URL(client) LOG << "<" << client->host << ":" << int(client->port) << "> "

using json = nlohmann::json;
bool WifiMqttConnected();  // main.cc

namespace Rv1106 {
    using namespace Proto;

    template <typename _Proto>
    auto MethodPair() -> std::pair<decltype(method_v<_Proto>), decltype(onMethod_v<_Proto>)>
    {
        return std::make_pair(method_v<_Proto>, onMethod_v<_Proto>);
    }
    std::map<uint, Rv1106::Proto::OnMethod> handlers_ = {
        {MethodPair<_0200_QueryReq>()},                  //!<
        {MethodPair<_0201_SetRectReq>()},                //!<
        {MethodPair<_0202_ResetCntReq>()},               //!<
        {MethodPair<_0203_SetBoxReq>()},                 //!<
        {MethodPair<_0204_IdentifyReq>()},               //!<
        {MethodPair<_0205_EnableImgReq>()},              //!<
        {MethodPair<_0206_EnableLedReq>()},              //!<
        {MethodPair<_0207_EnableBoxReq>()},              //!<
        {MethodPair<_0208_EnableRtmpReq>()},             //!<
        {MethodPair<_0209_SetInOutReq>()},               //!<
        {MethodPair<_0210_AdbEnableReq>()},              //!<
        {MethodPair<_0211_EnableCameraScanReq>()},       //!<
        {MethodPair<_0213_QueryCameraScanResultReq>()},  //!<
        {MethodPair<_0214_CameraScanConfigReq>()},       //!<
        {MethodPair<_0218_RebootReq>()},                 //!<
        {MethodPair<_0219_FullConfigPushReq>()},         //!<
        {MethodPair<_0220_SetHexValidHoursReq>()},       //!<
        {MethodPair<_0221_SetInEgOutReq>()},             //!<
        {MethodPair<_0222_SetRoomNameReq>()},            //!<
        {MethodPair<_0223_SetOfflineAutoRebootReq>()},  //!<
        {MethodPair<_0224_QueryRebootTimeReq>()},       //!<
        {MethodPair<_0225_CaptureReq>()},               //!<
        {MethodPair<_0226_SetDailyRebootReq>()},        //!<
        {MethodPair<_0227_SetMqttInOutReportReq>()},    //!<
        {MethodPair<_0228_QueryCallRecordsReq>()},      //!<
        {MethodPair<_0229_SetOcclusionReq>()},          //!<
        {MethodPair<_0230_QueryOcclusionStatusReq>()},  //!<
        {MethodPair<_0231_SetNetPathReq>()},            //!<
        // 0x0234 / 0x0235 已撤销，不进分发表。未知 method 走 “method not found”，不执行。
        {MethodPair<_0300_OTAReq>()},                    //!<
        {MethodPair<_0400_BindReq>()},                   //!<
        {MethodPair<_0401_UnBindReq>()},                 //!<
        {MethodPair<_0500_WifiSetReq>()},                //!<
        {MethodPair<_0502_ApSetReq>()},                  //!<
        {MethodPair<_0600_SetClIpReq>()},                //!<
        {MethodPair<_0700_TransparentReq>()},            //!<
    };
}  // namespace Rv1106

namespace Rv1106 {
    Mqtt::Mqtt(const std::string& host, const std::string& pub_topic, uint16_t port, bool ssl)
        : conn_err_(false)
        , pub_topic_(pub_topic)
        , port_(port)
        , last_tick_ms(TEST_COMM_GetNowUs() / 1000)
    {
        client_.client->clean_session = 1;
        client_.setPingInterval(10);
        client_.onConnect = std::bind(&Mqtt::OnConnect, this, std::placeholders::_1);
        client_.onClose   = std::bind(&Mqtt::OnClose, this, std::placeholders::_1);
        client_.onMessage = std::bind(&Mqtt::OnMessage, this, std::placeholders::_1, std::placeholders::_2);

        auto clientid = SubTopic().substr(1);
        std::replace(clientid.begin(), clientid.end(), '/', '_');
        LOG << "clientid: " << clientid << std::endl;
        client_.setID(clientid.c_str());

        // 仅连云端时启用 broker 账号认证
        if (pub_topic_ == PUB_TOPIC_CLOUD) {
            client_.setAuth(CLOUD_USER, CLOUD_PASS);
        }

        // reconn_setting_t reconn;
        // reconn_setting_init(&reconn);
        // reconn.min_delay    = 1000;
        // reconn.max_delay    = 10000;
        // reconn.delay_policy = 2;
        // client_.setReconnect(&reconn);

        // 遗嘱消息：设备异常断连时 broker 自动发布
        will_payload_        = nlohmann::json(Msg::Create(method_v<_1100_CloudConnectState>,
                                                      nlohmann::json(Proto::_1100_CloudConnectState{})))
                                  .dump();
        will_msg_.topic      = pub_topic_.c_str();
        will_msg_.topic_len  = pub_topic_.size();
        will_msg_.payload    = will_payload_.c_str();
        will_msg_.payload_len = will_payload_.size();
        will_msg_.qos        = 0;
        will_msg_.retain     = 0;
        client_.setWill(&will_msg_);

        conn_err_ = (client_.connect(host.c_str(), port, (int)ssl) != 0);
        if (conn_err_) {
            LOG_URL(client_.client) << " connect to " << host << ":" << port << " filed, retry construct later"
                                    << std::endl;
            return;
        }

        mqtt_loop_ = std::async(std::launch::async, [host, port, ssl, this]() {
            this->client_.run();
            LOG_URL(client_.client) << "loop exit" << std::endl;
        });
    }

    Mqtt::~Mqtt()
    {
        LOG_URL(client_.client) << "destruct" << std::endl;
        Disconnect();
        client_.stop();
        if (!conn_err_) {
            client_.stop();
            mqtt_loop_.wait();
        }
        LOG_URL(client_.client) << "destruct done" << std::endl;
        // 连接失败时事件循环线程没起来。libhv 自建的 loop 带 HLOOP_FLAG_AUTO_FREE，只在 hloop_run 结束时释放，
        // 连不上的 socket（hio_close_async 挂在 loop 上）、读缓冲、定时器都跟着漏。WiFi 连不上服务器时监控线程
        // 约 3 s 重建一次 Mqtt，每次约 14 KB，3 h 左右把内存吃光。这里直接释放（会关掉那个 socket）。
        // hloop.h 不许对 AUTO_FREE 的 loop 调 hloop_free，是防跑完自动释放后再释放一次；这个 loop 从没 run 过。
        if (conn_err_ && client_.client && client_.client->loop)
            hloop_free(&client_.client->loop);
    }

    void Mqtt::OtaResultReport(ErrCode err_code, const std::string& err_msg)
    {
        ActivelyPublish(Msg::Create(method_v<_0300_OTARsp>, err_code, err_msg));
    }

    void Mqtt::ActivelyReport(const Proto::_0101_ReportOnChange& report)
    {
        ActivelyPublish(Msg::Create(method_v<_0101_ReportOnChange>, report));
    }
    void Mqtt::WifiTimeoutReport() { ActivelyPublish(Msg::Create(0x501, ErrCode::Unknown, "wifi timeout")); }

    void Mqtt::ActivelyPublishCameraScanResult(const Proto::_0212_CameraScanReportReq& report)
    {
        ActivelyPublish(Msg::Create(method_v<_0212_CameraScanReportRsp>, report));
    }
    void Mqtt::ActivelyPublishTimeConsumptionReport(const Proto::_0215_TimeConsumptionReport& report)
    {
        // ActivelyPublish(Msg::Create(method_v<_0215_TimeConsumptionReport>, report));
    }
    void Mqtt::ActivelyPublishByteTrackReport(const std::string& log)
    {
        // ActivelyPublish(Msg::Create(method_v<_0216_ByteTrackReport>, Proto::_0216_ByteTrackReport{log}));
    }
    void Mqtt::ActivelyPublishTransparentReport(const std::shared_ptr<Mqtt>& cl, const std::string& msg)
    {
        CloudPublish(cl, Msg::Create(method_v<_0701_TransparentReport>, Proto::_0701_TransparentReport{msg}));
    }

    void Mqtt::ActivelyPublishOcclusionReport(const std::shared_ptr<Mqtt>& cl,
                                              const Proto::_0710_OcclusionReport& report)
    {
        CloudPublish(cl, Msg::Create(method_v<_0710_OcclusionReport>, report));
    }

    void Mqtt::CloudPublish(const std::shared_ptr<Mqtt>& cl, const json& js)
    {
        if (cl) {
            cl->ActivelyPublish(js);
            return;
        }
        // 没有 WiFi 云端客户端：net_path=4G 启动时监控线程从不创建；mix 下 WiFi 连接立刻失败（没有路由）时
        // 旧对象被删、新的又建不起来。这时 ActivelyPublish 里转 4G 的那段走不到，直接交给 4G。
        if (Ac658::PathUses4G())
            Ac658::PublishJson(js.dump());
        else
            LOG << "cloud report dropped: no wifi cloud client and 4G not in use" << std::endl;
    }

    void Mqtt::ActivelyPublish(const std::string& payload, bool to_4g)
    {
        // 只用 4G（net_path=4G）时云端客户端不发上行。网卡由 net_path 关掉。
        const bool cloud = pub_topic_ == PUB_TOPIC_CLOUD;
        const bool skip  = cloud && Config::manager.GetNetPath() == "4G";
        try {
            if (!skip && client_.isConnected()) {
                client_.publish(PubTopic(), payload);
                if (cloud)
                    Ac658::NoteWifiUp(payload);  // WiFi 刚断还没判出来时发进去的，判出断开后经 4G 补发
            }
            else if (!skip)
                LOG << "wifi publish skipped: not connected" << std::endl;
        }
        catch (const std::exception& e) {
            LOG << "wifi publish failed: " << e.what() << std::endl;
        }
        // WiFi 的云端 MQTT 连着时 4G 不重复发；断着才交给 4G。
        if (to_4g && !WifiMqttConnected())
            Ac658::PublishJson(payload);
    }

    void Mqtt::ActivelyPublish(const json& js) { ActivelyPublish(js.dump()); }

    namespace {
        std::mutex              g_dedup_mu;
        std::mutex              g_inbound_mu;
        // 去重表按时间保留：4G 积压时那份可能很晚才处理，只记最近 32 条会被当成新指令再执行一次。
        constexpr int64_t                           kDedupKeepMs = 30 * 60 * 1000;
        constexpr std::size_t                       kDedupMax    = 1024;
        std::deque<std::pair<std::string, int64_t>> g_dedup;  // req_id、Utils::MTs()
        std::atomic<int64_t>                        g_last_valid_rx{0};
        struct CachedReply
        {
            std::string req_id;
            std::string payload;
        };
        std::deque<CachedReply> g_reply_cache;

        void PruneDedupLocked(int64_t now)
        {
            while (!g_dedup.empty() && (now - g_dedup.front().second > kDedupKeepMs || g_dedup.size() > kDedupMax))
                g_dedup.pop_front();
        }

        bool ClaimReq(const std::string& req_id)
        {
            if (req_id.empty())
                return true;
            const int64_t               now = Utils::MTs();
            std::lock_guard<std::mutex> lock(g_dedup_mu);
            PruneDedupLocked(now);
            for (const auto& row : g_dedup) {
                if (row.first == req_id)
                    return false;
            }
            g_dedup.emplace_back(req_id, now);
            return true;
        }

        // TEMP: 只在 ac658_dual_reply=1 时写入。后到的一侧拿这份原文再 Publish，不再跑 msg_method。
        void StoreReply(const std::string& req_id, const std::string& payload)
        {
            if (req_id.empty() || payload.empty() || Ac658::kDualReply == 0)
                return;
            std::lock_guard<std::mutex> lock(g_dedup_mu);
            for (auto& row : g_reply_cache) {
                if (row.req_id == req_id) {
                    row.payload = payload;
                    return;
                }
            }
            g_reply_cache.push_back(CachedReply{req_id, payload});
            while (g_reply_cache.size() > 32)
                g_reply_cache.pop_front();
        }

        bool LookupReply(const std::string& req_id, std::string* out)
        {
            std::lock_guard<std::mutex> lock(g_dedup_mu);
            for (const auto& row : g_reply_cache) {
                if (row.req_id == req_id) {
                    *out = row.payload;
                    return true;
                }
            }
            return false;
        }
    }  // namespace

    bool Mqtt::IsClaimed(const std::string& req_id)
    {
        if (req_id.empty())
            return false;
        const int64_t               now = Utils::MTs();
        std::lock_guard<std::mutex> lock(g_dedup_mu);
        PruneDedupLocked(now);
        for (const auto& row : g_dedup) {
            if (row.first == req_id)
                return true;
        }
        return false;
    }

    void Mqtt::NoteValidRx() { g_last_valid_rx.store(Utils::MTs()); }

    int64_t Mqtt::LastValidRxMs() { return g_last_valid_rx.load(); }

    Mqtt::InboundReply Mqtt::HandleInbound(const std::string& payload, const char* from, bool wait_lock)
    {
        // WiFi 回调和 658 线程都会进这里。同一时刻只跑一个 msg_method。
        // 抓拍在这把锁里 fut.get()，会盖住整段 WiFi 传图。片间不能跟着等。
        std::unique_lock<std::mutex> serial(g_inbound_mu, std::defer_lock);
        if (wait_lock)
            serial.lock();
        else if (!serial.try_lock()) {
            InboundReply busy;
            busy.busy = true;
            return busy;
        }
        InboundReply reply;
        try {
            Msg msg(json::parse(payload));
            NoteValidRx();
            if (!ClaimReq(msg.head.req_id)) {
                // TEMP: 业务已经跑过。开关打开时把缓存的应答交给这一侧再发一次。
                std::string cached;
                if (Ac658::kDualReply != 0 && LookupReply(msg.head.req_id, &cached)) {
                    LOG << "TEMP dual reply replay req_id=" << msg.head.req_id << " from=" << (from ? from : "")
                        << std::endl;
                    reply.send    = true;
                    reply.payload = std::move(cached);
                    return reply;
                }
                LOG << "skip duplicate req_id=" << msg.head.req_id << " from=" << (from ? from : "") << std::endl;
                return reply;
            }
            auto pc = Config::manager.GetProjectCode();
            if (!pc.empty() && pc != msg.head.project_code && msg.head.method != 0x0400) {
                reply.send    = true;
                reply.payload = json(Msg::Create(msg.head, ErrCode::AuthFailed, "Authentication failed")).dump();
                StoreReply(msg.head.req_id, reply.payload);
                return reply;
            }
            g_mqtt_reqid   = msg.head.req_id;
            g_mqtt_from    = from ? from : "";
            auto processer = handlers_.at(msg.head.method);
            json response;
            try {
                response = processer(msg.body);
            }
            catch (const MethodFail& e) {
                LOG << "method fail code=" << static_cast<int>(e.code) << " " << e.what() << std::endl;
                g_mqtt_reqid.clear();
                g_mqtt_from.clear();
                reply.send    = true;
                reply.payload = json(Msg::Create(msg.head, e.code, e.what())).dump();
                StoreReply(msg.head.req_id, reply.payload);
                return reply;
            }
            g_mqtt_reqid.clear();
            g_mqtt_from.clear();
            auto ts = std::stoll(msg.head.ts);
            if (std::abs(ts - Utils::Ts()) > 1000 * 5)
                Utils::SyncTs(ts);
            reply.send    = true;
            reply.payload = json(Msg::Create(msg.head, std::move(response))).dump();
            StoreReply(msg.head.req_id, reply.payload);
        }
        catch (const json::exception&) {
            LOG << "json parse error from=" << (from ? from : "") << std::endl;
        }
        catch (const std::out_of_range&) {
            LOG << "method not found from=" << (from ? from : "") << std::endl;
        }
        catch (const std::exception& e) {
            LOG << "method process error from=" << (from ? from : "") << ": " << e.what() << std::endl;
            g_mqtt_reqid.clear();
            g_mqtt_from.clear();
        }
        return reply;
    }

    void Mqtt::OnConnect(hv::MqttClient* cli)
    {
        last_tick_ms = TEST_COMM_GetNowUs() / 1000;
        LOG_URL(cli->client) << "connect success" << std::endl;
        client_.subscribe(SubTopic().c_str());

        // 云端客户端刚连上，当前链路就是 WiFi，也不用再经 4G 发一份（监控线程下一拍才置上 WifiMqttConnected()）。
        const bool cloud = pub_topic_ == PUB_TOPIC_CLOUD;
        ActivelyPublish(ReportOnConnectPayload(cloud), !cloud);
    }

    std::string Mqtt::ReportOnConnectPayload(bool wifi_now)
    {
        return json(Msg::Create(method_v<_0100_ReportOnConnect>, Method::_0100_ReportOnConnect(json::object(), wifi_now)))
            .dump();
    }

    void Mqtt::OnClose(hv::MqttClient* cli) { LOG_URL(cli->client) << "disconnected" << std::endl; }

    void Mqtt::OnMessage(hv::MqttClient* cli, mqtt_message_t* msg)
    {
        last_tick_ms = TEST_COMM_GetNowUs() / 1000;

        auto topic   = std::string(msg->topic, msg->topic_len);
        (void)topic;
        auto payload = std::string(msg->payload, msg->payload_len);
        const char* from = (pub_topic_ == PUB_TOPIC_CLOUD) ? "cl" : "mo";
        LOG_URL(cli->client) << "inbound from=" << from << " bytes=" << payload.size() << std::endl;
        // 只用 4G（net_path=4G）：云端指令全由 4G 那份执行、回应，这里不处理。
        if (pub_topic_ == PUB_TOPIC_CLOUD && Config::manager.GetNetPath() == "4G")
            return;
        InboundReply reply = HandleInbound(payload, from);
        if (!reply.send)
            return;
        try {
            Publish(reply.payload);
            if (pub_topic_ == PUB_TOPIC_CLOUD)
                Ac658::NoteWifiUp(reply.payload);
        }
        catch (const std::exception& e) {
            LOG_URL(cli->client) << "wifi response publish failed: " << e.what() << std::endl;
        }
    }

    void Mqtt::Publish(const json& js)
    {
        auto raw = js.dump();
        // LOG_URL(client_.client) << "publish: " << raw << std::endl;
        Publish(raw);
    }
};  // namespace Rv1106
