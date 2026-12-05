#ifndef __METHOD_HPP__
#define __METHOD_HPP__

#include "ac658_dual.hpp"
#include "capture.hpp"
#include "config.hpp"
#include "json.hpp"
#include "led.hpp"
#include "mqtt.hpp"
#include "msg_errcode.hpp"
#include "msg_format.hpp"
#include "msg_proto.hpp"
#include "occlusion.hpp"
#include "reboot.hpp"
#include "rtmp.h"
#include "sn.hpp"
#include "utils.hpp"
#include "wifi.hpp"
#include <memory>
#include <mutex>

#include "hv/requests.h"
#include <thread>

#define CATCH(_exType, _errCode, _msg)                                                                                 \
    catch (const _exType& e) { throw e; }

#define CATCH_CONFIG_ERR() CATCH(Config::Exception, ErrCode::ConfigFileErr, e.what())
#define CATCH_JSON_ERR() CATCH(json::exception, ErrCode::InvalidParam, "Body parse failed")
#define CATCH_ALL() CATCH(std::exception, ErrCode::Unknown, e.what())

extern "C" {
extern int is_wifi_sta_mode(void);
extern int rssi(void);
}
extern std::atomic<int64_t> wifi_doConn_tick;
extern std::mutex           led_mtx;

extern std::mutex                    mqttCl_mtx;
extern std::shared_ptr<Rv1106::Mqtt> mqttClPtr;
bool WifiMqttConnected();

extern std::string ModelMD5();
extern void        ActivelyReportInOutToHexProto();
extern void        HexProtoTransparentForward(const std::string& msg);

extern std::mutex                                             camera_scan_result_mtx;
extern std::vector<Rv1106::Proto::_0212_CameraScanResultItem> camera_scan_result_data;
extern int64_t                                                camera_scan_result_time;

namespace Rv1106 {

    //!< 当前正在处理的 mqtt 请求 reqid，由 mqtt 分发线程在调用 method 前写入，供调用来源统计使用
    inline thread_local std::string g_mqtt_reqid;
    //!< 当前正在处理的 mqtt 连接类型: "cl"=云端 /hc/cl, "mo"=本地 /hc/mo
    inline thread_local std::string g_mqtt_from;

    struct Method
    {
        using json = nlohmann::json;

        static json _0000_Broadcast(const json& body)
        {
            using RspProto = Proto::_0000_BroadcastRsp;
            return RspProto{.content = RspProto::Content{.ip           = Utils::IpAddr(),
                                                         .mac          = Utils::MacAddr(),
                                                         .project_code = Config::manager.GetProjectCode()}};
        }

        static std::string __get_wifi_ssid()
        {
            if (!is_wifi_sta_mode())
                return "-1";
            return Config::manager.IsDefaultStaWifi() ? Wifi::GetLastWifi().ssid : Config::manager.GetSsid();
        }

        static std::string CurrentNetPath() { return Config::manager.GetNetPath(); }

        // 当前实际云端链路，与配置 net_path（mix/4G/WiFi）无关。
        // WiFi 云端 MQTT 活着就是 WiFi；否则 4G 在线就是 4G；都没有就是 none。两边都通优先 WiFi。
        static std::string CurrentNetPathState()
        {
            if (WifiMqttConnected())
                return "WiFi";
            if (Ac658::Online())
                return "4G";
            return "none";
        }

        // 热切换：4G 关 wlan0，离开 4G 再按已存的 SSID 连上。纯 WiFi 停 SPI，离开纯 WiFi 再启动。
        static void ApplyNetPath(const std::string& prev, const std::string& now)
        {
            if (prev == now)
                return;
#if RV1106_HAS_AC658
            if (prev == "WiFi")
                Ac658::StartDual();
#endif
            if (now == "4G") {
                Wifi::DownNic();
                std::shared_ptr<Rv1106::Mqtt> mqtt;
                {
                    std::lock_guard<std::mutex> lock(mqttCl_mtx);
                    mqtt = mqttClPtr;
                }
                if (mqtt)
                    mqtt->Disconnect();
            }
            else if (prev == "4G") {
                Wifi::UpNic();
                Wifi::BringUpSaved();
            }
#if RV1106_HAS_AC658
            if (now == "WiFi")
                Ac658::StopDual();
#endif
        }

        // wifi_now：WiFi 云端客户端刚连上（Mqtt::OnConnect）。监控线程下一拍（最多 100 ms，第一次算模型 MD5 时更久）
        // 才把 WifiMqttConnected() 置上，这里直接按 WiFi 算；不然 4G 在线时会报成 4G、ip 取成模组地址。
        static json _0100_ReportOnConnect(const json& body = json::object(), bool wifi_now = false)
        {
            // ip 和 net_path_state 用同一次判定：当前云端链路是 4G 才用模组地址；WiFi 或都没通仍用 wlan0。
            const bool        wifi_up    = wifi_now || WifiMqttConnected();
            const std::string path_state = wifi_up ? "WiFi" : CurrentNetPathState();
            std::string       modem_state;
            Ac658::Modem4gState(modem_state);
            json              j          = Proto::_0100_ReportOnConnect{
                .ip                         = path_state == "4G" ? Ac658::ModuleIp() : Utils::IpAddr(),
                .mac                        = Utils::MacAddr(),
                .in_count                   = Config::manager.GetInCount(),
                .out_count                  = Config::manager.GetOutCount(),
                .ota_ver                    = Utils::OtaVer(),
                .app_ver                    = Config::APP_VERSION,
                .status                     = static_cast<int>(Proto::Status::Normal),
                .rect                       = Config::manager.GetRect(),
                .box_id                     = Config::manager.GetBoxId(),
                .enable_img                 = Config::manager.GetEnableImg(),
                .count_time                 = Utils::Ts(),
                .enable_led                 = Config::manager.GetEnableLed(),
                .project_code               = Config::manager.GetProjectCode(),
                .ap_ssid                    = Config::manager.GetApSsid(),
                .ap_password                = Config::manager.GetApPassword(),
                .wifi_ssid                  = __get_wifi_ssid(),
                .host                       = Config::manager.GetClIp(),
                .enable_box                 = Config::manager.GetEnableBox() ? 1 : 2,
                .cloud_connect_state        = ({
                    bool wifi_cloud = false;
                    {
                        std::shared_ptr<Rv1106::Mqtt> mqtt;
                        std::lock_guard<std::mutex>   lock(mqttCl_mtx);
                        mqtt        = mqttClPtr;
                        wifi_cloud  = mqtt && mqtt->IsConnected();
                    }
                    // 任一通路能到同一云端 broker 即已连接。wifi_path_ok / ac658_path_ok 仍各报各的。
                    (wifi_cloud || Ac658::Online()) ? 1 : 2;
                }),
                .model_ver                  = ModelMD5(),
                .enable_rtmp                = Config::manager.GetEnableRtmp() ? 1 : 2,
                .wifi_password              = Config::manager.GetPassword(),
                .enable_camera_scan         = Config::manager.GetEnableCameraScan() ? 1 : 2,
                .camera_scan_period         = Config::manager.GetCameraScanPeriod(),
                .camera_scan_keywords       = Config::manager.GetCameraScanKeywords(),
                .cpu_temp                   = Rv1106::Utils::ReadCpuTemp(),
                .rssi                       = rssi(),
                .in_eg_out                  = Config::manager.GetInEgOut() ? 1 : 2,
                .room_name                  = Config::manager.GetRoomName(),
                .sn                         = Rv1106::Sn::Read(),
                .config_change_timestamp    = Config::manager.GetConfigChangeTimestamp(),
                .enable_offline_auto_reboot = Config::manager.GetEnableOfflineAutoReboot() ? 1 : 2,
                .enable_daily_reboot        = Config::manager.GetEnableDailyReboot() ? 1 : 2,
                .enable_mqtt_inout_report   = Config::manager.GetEnableMqttInOutReport(),
                .hex_valid_hours            = Config::manager.GetHexValidHours(),
                .reboot_cnt                 = Config::manager.GetRebootCnt(),
                .reboot_time                = Config::manager.GetRebootTime(),
                .occluded                   = Config::manager.GetOccluded(),
                .enable_occlusion           = Config::manager.GetEnableOcclusion(),
                .occlusion_interval_sec     = Config::manager.GetOcclusionIntervalSec(),
                .net_path                   = CurrentNetPath(),
                .wifi_path_ok               = wifi_up ? 1 : 0,
                .ac658_path_ok              = Ac658::Online() ? 1 : 0,
                .net_path_state             = path_state,
                .imsi                       = Ac658::SimImsi(),
                .iccid                      = Ac658::SimIccid(),
                .modem_4g_state             = modem_state,
            };
            // 4G 信号 RSSI（dBm，模组 CSQ 换算，读不到为 0）。字段名以数字开头，不能做结构体成员。
            j["4g_rssi"] = Ac658::Rssi();
            return j;
        }

        static json _0200_OnQuery(const json& body) { return _0100_ReportOnConnect(); }

        static json _0201_SetRect(const json& body)
        {
            try {
                Proto::_0201_SetRectReq req(body);
                Config::manager.SetRect(req);
                return SimpleResponse();
            }
            CATCH_CONFIG_ERR()
            CATCH_JSON_ERR()
            CATCH_ALL()
        }
        static json _0202_ResetCnt(const json& body)
        {
            try {
                Config::manager.ResetCnt("mqtt/" + g_mqtt_from, g_mqtt_reqid);
                if (Config::manager.GetEnableMqttInOutReport() == 1)
                    ActivelyReportInOutToHexProto();
                return SimpleResponse();
            }
            CATCH_CONFIG_ERR()
            CATCH_ALL()
        }
        static json _0203_SetBox(const json& body)
        {
            try {
                Proto::_0203_SetBoxReq req(body);
                Config::manager.SetBoxId(req.box_id);
                return SimpleResponse();
            }
            CATCH_CONFIG_ERR()
            CATCH_JSON_ERR()
            CATCH_ALL()
        }
        static json _0204_Identify(const json& body)
        {
            {
                std::lock_guard<std::mutex> lck(led_mtx);
                for (int i = 0; i < 3; i++) {
                    Rv1106::Led::Work(Rv1106::Led::State::On);
                    Rv1106::Led::Wifi(Rv1106::Led::State::On);
                    std::this_thread::sleep_for(std::chrono::milliseconds(300));
                    Rv1106::Led::Work(Rv1106::Led::State::Off);
                    Rv1106::Led::Wifi(Rv1106::Led::State::Off);
                    std::this_thread::sleep_for(std::chrono::milliseconds(300));
                }
            }
            return SimpleResponse();
        }
        static json _0205_EnableImg(const json& body)
        {
            try {
                Proto::_0205_EnableImgReq req(body);
                Config::manager.SetEnableImg(req.enable_img == 1);
                return SimpleResponse();
            }
            CATCH_CONFIG_ERR()
            CATCH_JSON_ERR()
            CATCH_ALL()
        }
        static json _0206_EnableLed(const json& body)
        {
            try {
                Proto::_0206_EnableLedReq req(body);
                Config::manager.SetEnableLed(req.enable_led == 1);
                return SimpleResponse();
            }
            CATCH_CONFIG_ERR()
            CATCH_JSON_ERR()
            CATCH_ALL()
        }

        static json _0207_EnableBox(const json& body)
        {
            try {
                Proto::_0207_EnableBoxReq req(body);
                Config::manager.SetEnableBox(req.enable_box == 1);
                return SimpleResponse();
            }
            CATCH_CONFIG_ERR()
            CATCH_JSON_ERR()
            CATCH_ALL()
        }

        static json _0208_EnableRtmp(const json& body)
        {
            try {
                Proto::_0208_EnableRtmpReq req(body);
                Config::manager.SetEnableRtmp(req.enable_rtmp == 1);
                if (Config::manager.GetEnableRtmp())
                    Rtmp::Instance().Start();
                else
                    Rtmp::Instance().Stop();
                return SimpleResponse();
            }
            CATCH_CONFIG_ERR()
            CATCH_JSON_ERR()
            CATCH_ALL()
        }

        static json _0209_SetInOut(const json& body)
        {
            try {
                Proto::_0209_SetInOutReq req(body);
                Config::manager.SetInOut(req.in_count, req.out_count, "mqtt/" + g_mqtt_from, g_mqtt_reqid);
                if (Config::manager.GetEnableMqttInOutReport() == 1)
                    ActivelyReportInOutToHexProto();
                return SimpleResponse();
            }
            CATCH_CONFIG_ERR()
            CATCH_JSON_ERR()
            CATCH_ALL()
        }

        static json _0210_AdbEnable(const json& body)
        {
            try {
                Proto::_0210_AdbEnableReq req(body);
                if (req.state == 1) {
                    ::system("/etc/init.d/S50usbdevice start");
                }
                else if (req.state == 2) {
                    ::system("/etc/init.d/S50usbdevice stop");
                }
                return SimpleResponse();
            }
            CATCH_CONFIG_ERR()
            CATCH_JSON_ERR()
            CATCH_ALL()
        }

        static json _0211_EnableCameraScan(const json& body)
        {
            try {
                Proto::_0211_EnableCameraScanReq req(body);
                Config::manager.SetEnableCameraScan(req.state == 1);
                return SimpleResponse();
            }
            CATCH_CONFIG_ERR()
            CATCH_JSON_ERR()
            CATCH_ALL()
        }

        static json _0214_CameraScanConfig(const json& body)
        {
            try {
                Proto::_0214_CameraScanConfigReq req(body);
                Config::manager.SetCameraScanKeywords(req.camera_scan_keywords);
                Config::manager.SetCameraScanPeriod(std::max(0, req.camera_scan_period));
                Config::manager.SetCameraScanWay(req.camera_scan_way);
                return SimpleResponse();
            }
            CATCH_CONFIG_ERR()
            CATCH_JSON_ERR()
            CATCH_ALL()
        }

        static json _0213_QueryCameraScanResult(const json& body)
        {
            std::lock_guard<std::mutex> lock(camera_scan_result_mtx);
            return Proto::_0213_QueryCameraScanResultRsp{
                .time = camera_scan_result_time,
                .data = camera_scan_result_data,
            };
        }
        static json _0215_TimeConsumptionReport(const json& body = json::object()) { return json::object(); }
        static json _0216_ByteTrackReport(const json& body = json::object()) { return json::object(); }

        static json _0218_OnReboot(const json& body)
        {
            std::thread([]() {
                std::this_thread::sleep_for(std::chrono::seconds(1));
                Config::manager.SetRebootCnt(Config::manager.GetRebootCnt() + 1);
                Config::manager.SetRebootTime(::Rv1106::Utils::Ts());
                ForceReboot();
            }).detach();
            return SimpleResponse();
        }

        static json _0219_OnFullConfigPush(const json& body)
        {
            try {
                Proto::_0219_FullConfigPushReq req(body);
                Config::manager.SetFullConfig(body);
                std::thread([]() {
                    std::cout << "[FullConfigPush] SetFullConfig exit" << std::endl;
                    std::this_thread::sleep_for(std::chrono::seconds(1));
                    Config::manager.SetRebootCnt(Config::manager.GetRebootCnt() + 1);
                    Config::manager.SetRebootTime(::Rv1106::Utils::Ts());
                    ForceReboot();
                }).detach();
                return SimpleResponse();
            }
            CATCH_CONFIG_ERR()
            CATCH_JSON_ERR()
            CATCH_ALL()
        }

        static json _0220_SetHexValidHours(const json& body)
        {
            try {
                Proto::_0220_SetHexValidHoursReq req(body);
                Config::manager.SetHexValidHours(req.hex_valid_hours);
                Config::manager.SetRunHours(0);
                return SimpleResponse();
            }
            CATCH_CONFIG_ERR()
            CATCH_JSON_ERR()
            CATCH_ALL()
        }

        static json _0221_SetInEgOut(const json& body)
        {
            try {
                Proto::_0221_SetInEgOutReq req(body);
                Config::manager.SetInEgOut(req.in_eg_out == 1);
                return SimpleResponse();
            }
            CATCH_CONFIG_ERR()
            CATCH_JSON_ERR()
            CATCH_ALL()
        }

        static json _0222_SetRoomName(const json& body)
        {
            try {
                Proto::_0222_SetRoomNameReq req(body);
                Config::manager.SetRoomName(req.room_name);
                return SimpleResponse();
            }
            CATCH_CONFIG_ERR()
            CATCH_JSON_ERR()
            CATCH_ALL()
        }

        static json _0223_SetOfflineAutoReboot(const json& body)
        {
            try {
                Proto::_0223_SetOfflineAutoRebootReq req(body);
                Config::manager.SetEnableOfflineAutoReboot(req.enable == 1);
                return SimpleResponse();
            }
            CATCH_CONFIG_ERR()
            CATCH_JSON_ERR()
            CATCH_ALL()
        }

        static json _0224_QueryRebootTime(const json& body)
        {
            return Proto::_0224_QueryRebootTimeRsp{
                .reboot_cnt          = Config::manager.GetRebootCnt(),
                .reboot_time         = Config::manager.GetRebootTime(),
                .enable_daily_reboot = Config::manager.GetEnableDailyReboot() ? 1 : 2,
            };
        }

        static json _0225_Capture(const json& body)
        {
            try {
                std::string host = Config::manager.GetClIp();
                // 4G 那一路执行时带上 req_id：WiFi 没传上去，4G 传完这张图再用 4G 的地址回应。
                std::string tag = g_mqtt_from == "4g" ? g_mqtt_reqid : std::string();
                auto        fut = CaptureManager::Instance().Request(host, tag);
                if (!fut.valid())
                    return Proto::_0225_CaptureRsp{.url = ""};

                // 等待主循环完成抓帧 + 同步 HTTP 上传，resolve url
                return Proto::_0225_CaptureRsp{.url = fut.get()};
            }
            CATCH_JSON_ERR()
            CATCH_ALL()
        }

        static json _0226_SetDailyReboot(const json& body)
        {
            try {
                Proto::_0226_SetDailyRebootReq req(body);
                Config::manager.SetEnableDailyReboot(req.enable == 1);
                return SimpleResponse();
            }
            CATCH_CONFIG_ERR()
            CATCH_JSON_ERR()
            CATCH_ALL()
        }

        static json _0227_SetMqttInOutReport(const json& body)
        {
            try {
                Proto::_0227_SetMqttInOutReportReq req(body);
                Config::manager.SetEnableMqttInOutReport(req.enable);
                return SimpleResponse();
            }
            CATCH_CONFIG_ERR()
            CATCH_JSON_ERR()
            CATCH_ALL()
        }

        static json _0228_QueryCallRecords(const json& body)
        {
            return Proto::_0228_QueryCallRecordsRsp{.records = Config::manager.QueryCallRecords()};
        }

        //! 0x0229 遮挡检测启停控制（enable=1开/2关；interval_sec>0 同时改检测间隔）
        static json _0229_SetOcclusion(const json& body)
        {
            try {
                Proto::_0229_SetOcclusionReq req(body);
                const bool en = (req.enable == 1);
                Config::manager.SetEnableOcclusion(req.enable);
                Rv1106::Occlusion::Detector::Instance().SetEnabled(en);
                if (req.interval_sec > 0) {
                    Config::manager.SetOcclusionIntervalSec(req.interval_sec);   //!< 持久化，重启后保持
                    Rv1106::Occlusion::Detector::Instance().SetInterval(req.interval_sec);
                }
                std::cout << "[Occlusion] set via mqtt: enable=" << req.enable
                          << " interval=" << req.interval_sec << "s" << std::endl;
                return SimpleResponse();
            }
            CATCH_CONFIG_ERR()
            CATCH_JSON_ERR()
            CATCH_ALL()
        }

        //! 0x0230 查询遮挡检测状态（启用与否 + 当前是否遮挡 + 最近指标）
        static json _0230_QueryOcclusionStatus(const json& body)
        {
            try {
                const auto& det  = Rv1106::Occlusion::Detector::Instance();
                const auto  st   = det.GetStatus();
                Proto::_0230_QueryOcclusionStatusRsp rsp;
                rsp.enable        = Config::manager.GetEnableOcclusion();
                rsp.occluded      = det.IsOccluded() ? 1 : 0;
                rsp.reason        = st.reason;
                rsp.mean          = st.metrics.mean;
                rsp.stddev        = st.metrics.stddev;
                rsp.laplacian_var = st.metrics.laplacian_var;
                rsp.entropy       = st.metrics.entropy;
                rsp.edge_ratio    = st.metrics.edge_ratio;
                rsp.last_check_ts = st.last_check_ts;
                rsp.interval_sec  = st.interval_sec;
                return rsp;
            }
            CATCH_ALL()
        }

        // 0x0231：mix / 4G / WiFi 写入 config.net_path，进程内热切换，不重启。
        static json _0231_SetNetPath(const json& body)
        {
            try {
                Proto::_0231_SetNetPathReq req(body);
                if (req.net_path != "mix" && req.net_path != "4G" && req.net_path != "WiFi")
                    throw MethodFail(ErrCode::InvalidParam, "invalid net_path");
                const std::string prev = Config::manager.GetNetPath();
                Config::manager.SetNetPath(req.net_path);
                ApplyNetPath(prev, req.net_path);
                return Proto::_0231_SetNetPathRsp{
                    .net_path      = req.net_path,
                    .wifi_path_ok  = WifiMqttConnected() ? 1 : 0,
                    .ac658_path_ok = Ac658::Online() ? 1 : 0,
                    .restart       = 0,
                };
            }
            catch (const MethodFail&) {
                throw;
            }
            catch (const json::exception&) {
                throw MethodFail(ErrCode::InvalidParam, "invalid net_path");
            }
            CATCH_CONFIG_ERR()
            CATCH_ALL()
        }

        // OTA 结果：WiFi 的 MQTT 连着就照旧经 WiFi 发；只有 4G 时直接经 4G 发并等模组确认，免得 exit(0) 时还在队列里。
        static void OtaReport(const std::shared_ptr<Rv1106::Mqtt>& mqtt, ErrCode code, const std::string& msg)
        {
            if (mqtt && WifiMqttConnected()) {
                mqtt->OtaResultReport(code, msg);
                return;
            }
            if (!Ac658::PublishJsonWait(json(Msg::Create(0x0300, code, msg)).dump(), 10000))
                std::cout << "[OTA] result not reported: no link" << std::endl;
        }

        static json _0300_OnOta(const json& body)
        {
            static constexpr const char* OTA_FILEPATH = "/tmp/ota.tar";
            try {
                Proto::_0300_OTAReq req(body);
                if (req.app_ver == Config::APP_VERSION) {
                    std::shared_ptr<Rv1106::Mqtt> mqtt;
                    {
                        std::lock_guard<std::mutex> lock(mqttCl_mtx);
                        mqtt = mqttClPtr;
                    }
                    if (mqtt)
                        std::thread([mqtt]() {
                            std::this_thread::sleep_for(std::chrono::seconds(2));
                            mqtt->OtaResultReport(ErrCode::Success, "app version is the same");
                        }).detach();
                    return SimpleResponse();
                }

                // WiFi、4G 各收到一份且 req_id 为空时两边都会进来；同一时刻只跑一份。
                static std::atomic<bool> ota_running{false};
                if (ota_running.exchange(true))
                    return SimpleResponse(ErrCode::Busy, "ota running");

                std::shared_ptr<Rv1106::Mqtt> ota_mqtt;
                {
                    std::lock_guard<std::mutex> lock(mqttCl_mtx);
                    ota_mqtt = mqttClPtr;
                }
                std::thread([req, ota_mqtt]() {
                    // WiFi 的 MQTT 连着就照旧走 WiFi。断着而 4G 在线，或 WiFi 没下到、MD5 不对，就独占模组经 4G 下。
                    std::size_t size = 0;
                    std::string md5;
                    if (WifiMqttConnected() || !Ac658::Online()) {
                        std::cout << "[OTA] Downloading: " << req.url << std::endl;
                        size = requests::downloadFile(req.url.c_str(), OTA_FILEPATH, [&](size_t received, size_t total) {
                            std::cout << "\r[OTA] Downloading: " << received << "/" << total;
                            std::flush(std::cout);
                        });
                        std::cout << "[OTA] Download completed, size: " << size << std::endl;
                        std::remove((std::string(OTA_FILEPATH) + ".download").c_str());  // libhv 下载失败时留下的
                        md5 = Utils::MD5(OTA_FILEPATH);
                    }
                    if ((size == 0 || md5 != req.md5_sum) && Ac658::Online()) {
                        std::remove(OTA_FILEPATH);
                        std::cout << "[OTA] Downloading over 4G: " << req.url << std::endl;
                        const std::string err = Ac658::DownloadFile(req.url, OTA_FILEPATH, 1800);
                        std::cout << "[OTA] 4G download " << (err.empty() ? std::string("done") : err) << std::endl;
                        md5 = err.empty() ? Utils::MD5(OTA_FILEPATH) : std::string();
                    }
                    if (md5 != req.md5_sum) {
                        std::cout << "[OTA] md5_sum check failed, expected: " << req.md5_sum << ", got: " << md5
                                  << std::endl;
                        std::cout << "[OTA] Remove it" << std::endl;
                        std::remove(OTA_FILEPATH);
                        OtaReport(ota_mqtt, ErrCode::MD5Error, "md5sum mis match");
                        ota_running = false;
                        return;
                    }
                    const int untar =
                        ::system((std::string("tar -xf ") + OTA_FILEPATH + std::string(" -C /tmp/")).c_str());
                    ::system((std::string("rm ") + OTA_FILEPATH).c_str());
                    if (untar != 0) {
                        // 解了一半的文件不能留给守护脚本装进 /userdata。
                        std::cout << "[OTA] untar failed: " << untar << std::endl;
                        ::system("rm -f /tmp/rv1106b_rtsp_yolov5 /tmp/yolov5081.rknn");
                        OtaReport(ota_mqtt, ErrCode::Unknown, "untar failed");
                        ota_running = false;
                        return;
                    }
                    OtaReport(ota_mqtt, ErrCode::Success, "ota success");
                    exit(0);
                }).detach();
                return SimpleResponse();
            }
            CATCH_CONFIG_ERR()
            CATCH_JSON_ERR()
            CATCH_ALL()
        }

        static json _0400_OnBindReq(const json& body)
        {
            try {
                Config::manager.SetProjectCode(Proto::_0400_BindReq(body).project_code);
                return SimpleResponse();
            }
            CATCH_CONFIG_ERR()
            CATCH_JSON_ERR()
            CATCH_ALL()
        }

        static json _0401_OnUnBindReq(const json& body)
        {
            Config::manager.SetProjectCode("");
            return SimpleResponse();
        }

        static json _0500_OnWifiSetReq(const json& body)
        {
            try {
                Proto::_0500_WifiSetReq req(body);
                if (req.ssid.empty())
                    throw std::runtime_error("ssid is invalid");
                wifi_doConn_tick = Utils::MTs();
                Wifi::STA(req.ssid, req.password);
                return SimpleResponse();
            }
            CATCH_CONFIG_ERR()
            CATCH_JSON_ERR()
            CATCH_ALL()
        }

        static json _0502_OnApSetReq(const json& body)
        {
            try {
                Proto::_0502_ApSetReq req(body);
                Config::manager.SetApSsid(req.ssid);
                Config::manager.SetApPassword(req.password);
                return SimpleResponse();
            }
            CATCH_CONFIG_ERR()
            CATCH_JSON_ERR()
            CATCH_ALL()
        }

        static json _0600_OnSetClIpReq(const json& body)
        {
            try {
                Proto::_0600_SetClIpReq req(body);
                const std::string prev_host = Config::manager.GetClIp();
                Config::manager.SetClIp(req.host);
                // 4G 只在起链时读云端地址（ac658_dual refresh_topics），改了地址要让它断开旧连接、按新地址重新起链。
                if (req.host != prev_host)
                    Ac658::RebindHost();
                {
                    std::shared_ptr<Rv1106::Mqtt> mqtt;
                    {
                        std::lock_guard<std::mutex> lock(mqttCl_mtx);
                        mqtt = mqttClPtr;
                    }
                    if (mqtt)
                        mqtt->SetHost(req.host);
                }
                return SimpleResponse();
            }
            CATCH_CONFIG_ERR()
            CATCH_JSON_ERR()
            CATCH_ALL()
        }

        static json _0700_OnTransparent(const json& body)
        {
            try {
                Proto::_0700_TransparentReq req(body);
                HexProtoTransparentForward(req.msg);
                return SimpleResponse();
            }
            CATCH_JSON_ERR()
            CATCH_ALL()
        }

    private:
        static Proto::SimpleRsp SimpleResponse(ErrCode code = ErrCode::Success, const std::string& msg = "Success")
        {
            return json::object();
        }
    };
}  // namespace Rv1106

#endif
