#ifndef __MQTT_HPP__
#define __MQTT_HPP__

#include <cstdint>
#include <future>
#include <string>

#include "hv/mqtt_client.h"
#include "json.hpp"

#include "config.hpp"
#include "msg_errcode.hpp"
#include "msg_proto.hpp"
#include "utils.hpp"

#include "luckfox_mpi.h"

namespace Rv1106 {
    class Mqtt
    {
        uint32_t HEARTBEAT_TIMEOUT_S = 90;

    public:
        static constexpr const char* PUB_TOPIC_CLOUD  = "/hc/cl";
        static constexpr const char* PUB_TOPIC_MOBILE = "/hc/mo";
        static constexpr uint16_t    CLOUD_PORT       = 31193;
        // 与云端 Mqtt 构造里 setAuth 同一对账号。658 蜂窝会话复用，不另写一套。
        static constexpr const char* CLOUD_USER = "hc08797";
        static constexpr const char* CLOUD_PASS = "ETC@7453";

    private:
        using json = nlohmann::json;

        static constexpr const char* SUB_TOPIC_PRE = "/hc/dev/";

        static constexpr uint16_t PORT = 1883;

    public:
        Mqtt(const std::string& host,
             const std::string& pub_topic = PUB_TOPIC_MOBILE,
             uint16_t           port      = PORT,
             bool               ssl       = false);
        ~Mqtt();

        void OtaResultReport(ErrCode err_code, const std::string& err_msg);
        void ActivelyReport(const Proto::_0101_ReportOnChange& report);
        void WifiTimeoutReport();
        void ActivelyPublishCameraScanResult(const Proto::_0212_CameraScanReportReq& report);
        void ActivelyPublishTimeConsumptionReport(const Proto::_0215_TimeConsumptionReport& report);
        void ActivelyPublishByteTrackReport(const std::string& log);
        // 0x0701 透传、0x0710 遮挡解除。cl 是 WiFi 云端客户端（mqttClPtr），可以为空，见 CloudPublish。
        static void ActivelyPublishTransparentReport(const std::shared_ptr<Mqtt>& cl, const std::string& msg);
        static void ActivelyPublishOcclusionReport(const std::shared_ptr<Mqtt>& cl,
                                                   const Proto::_0710_OcclusionReport& report);

        void SetHost(const std::string& host)
        {
            client_.disconnect();
            client_.connect(host.c_str(), port_);
        }

        bool IsConnectErr() const { return conn_err_; }
        // libhv 每 setPingInterval 秒发一次 PINGREQ（ping_cnt 加 1），收到 PINGRESP 清零，连着 3 次没回才断开（约 30 s）。
        // >=2 表示上一次心跳整整一个间隔没回，链路多半已经断了。只读一个 int，不加锁。
        int PingMissed() const { return client_.client ? client_.client->ping_cnt : 0; }
        bool IsConnected()
        {
            using namespace std::chrono;
            return client_.isConnected() && (TEST_COMM_GetNowUs() / 1000 - last_tick_ms) / 1000 < HEARTBEAT_TIMEOUT_S;
        }
        void Disconnect()
        {
            std::cout << "Do disconnect" << std::endl;
            client_.disconnect();
        }

    public:
        static const std::string SubTopic() { return SUB_TOPIC_PRE + Utils::MacAddr(); }

    private:
        void OnConnect(hv::MqttClient* cli);
        void OnClose(hv::MqttClient* cli);
        void OnMessage(hv::MqttClient* cli, mqtt_message_t* msg);

        // to_4g：WiFi 云端没连着（WifiMqttConnected() 为假）时再交给 4G 发一份。
        void ActivelyPublish(const std::string& payload, bool to_4g = true);
        void ActivelyPublish(const json& js);
        // cl 不为空走 cl->ActivelyPublish（WiFi 不通时它自己转 4G）；为空就直接交给 4G。
        static void CloudPublish(const std::shared_ptr<Mqtt>& cl, const json& js);
        void Publish(const std::string& payload) { client_.publish(PubTopic(), payload); }
        void Publish(const json& js);

    public:
        // WiFi 与 658 共用。req_id 已处理过则业务只跑一次。
        // TEMP ac658_dual_reply=1 时，后到的一侧仍 Publish 已缓存的应答；=0 时后到的一侧不发。
        struct InboundReply
        {
            bool        send = false;
            bool        busy = false;  // 没拿到串行锁。片间用这个立刻返回，避免堵在抓拍 fut.get() 上。
            std::string payload;
        };
        // wait_lock 为假时拿不到锁就 busy=true，不执行命令。
        static InboundReply HandleInbound(const std::string& payload, const char* from, bool wait_lock = true);
        // 0x0100 整条报文。wifi_now 见 Method::_0100_ReportOnConnect：WiFi 云端刚连上时传 true。
        // 4G 工作线程在当前链路变成 4G 时用默认值组包、经 4G 发。
        static std::string ReportOnConnectPayload(bool wifi_now = false);
        // req_id 30 min 内已被某一侧处理过。4G 收到时据此丢掉 WiFi 已处理的那份。
        static bool IsClaimed(const std::string& req_id);
        // 任一通道（WiFi、4G）收到能解析的消息时调用。离线自动重启按它重新计时。
        static void    NoteValidRx();
        static int64_t LastValidRxMs();  // Utils::MTs() 时刻，0 表示还没收到过

        std::string PubTopic()
        {
            auto pc = Config::manager.GetProjectCode();
            return pub_topic_ + "/" + std::string(pc.empty() ? "default" : pc);
        }

    private:
        bool conn_err_;

        std::string pub_topic_;
        uint16_t    port_;

        hv::MqttClient client_;

        std::future<void> mqtt_loop_;

        std::string      will_payload_;
        mqtt_message_t   will_msg_{};

        uint64_t last_tick_ms;
    };
    void test();
};  // namespace Rv1106

#endif