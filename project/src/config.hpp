#ifndef __CONFIG_HPP__
#define __CONFIG_HPP__

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

#include "helper.hpp"

#include "json.hpp"
#include "reboot.hpp"
#include "tripwire.hpp"

namespace Rv1106 {
    namespace Config {
        static constexpr const char* CONFIG_FILE     = "/userdata/config.json";
        static constexpr const char* CONFIG_FILE_BAK = "/userdata/config.json.bak";
        static constexpr const char* CONFIG_LOG_FILE = "/userdata/config.log";
        static constexpr const char* CALL_LOG_FILE   = "/userdata/setInOut.log";

        static constexpr const char* DEFAULT_STA_SSID             = "ZDWIFI001";
        static constexpr const char* DEFAULT_STA_PASSWORD         = "87654321";
        static constexpr const char* DEFAULT_STA_DISCOVERY_PREFIX = "ZDWIFI_";

        static constexpr const char*    APP_VERSION     = "1.0.92";
        static constexpr const uint32_t APP_VERSION_HEX = 0x01000105;

        using json = nlohmann::json;

        using BoxId = uint8_t;
        using IOCnt = uint16_t;

        //!< ResetCnt / SetInOut 接口的调用来源记录
        struct CallRecord
        {
            std::string api;     //!< 接口名: ResetCnt / SetInOut
            std::string source;  //!< 调用来源: mqtt/cl、mqtt/mo、hex/tcp、hex/uart、hex/rs485、remote、button
            std::string reqid;   //!< mqtt 请求的 reqid，非 mqtt 来源为空
            std::string detail;  //!< 补充信息，如 SetInOut 的人数 "in/out"，其余为空
            int64_t     ts;      //!< 调用时间戳(ms)
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(CallRecord, api, source, reqid, detail, ts);
        };

        struct Struct
        {
            IOCnt                    in_count, out_count;
            Rect                     rect = Rect{388, 16, 44, 446};
            BoxId                    box_id;
            bool                     enable_img;
            bool                     enable_led = true;
            std::string              mobile_ip;
            std::string              project_code;
            std::string              ssid;
            std::string              password;
            std::string              ap_ssid;
            std::string              ap_password;
            std::string              host;
            bool                     enable_box;
            bool                     enable_rtmp                = false;
            bool                     enable_camera_scan         = false;
            int                      camera_scan_period         = 60;
            int                      camera_scan_way            = 1;
            std::vector<std::string> camera_scan_keywords       = {};
            int64_t                  config_change_timestamp    = 0;
            uint32_t                 run_hours                  = 0;
            uint32_t                 hex_valid_hours            = 0;
            bool                     in_eg_out                  = true;
            std::string              room_name                  = "";
            int                      last_in_room               = 0;
            bool                     enable_offline_auto_reboot = false;
            bool                     enable_daily_reboot        = true;
            int                      enable_mqtt_inout_report   = 1;
            int                      enable_occlusion           = 2;  //!< 摄像头遮挡检测开关(1开/2关)
            int                      occlusion_interval_sec     = 3600;  //!< 遮挡检测间隔(秒)，默认 1 小时
            int                      occluded                   = 2;  //!< 是否遮挡(1遮挡/2未遮挡)，默认 1
            int                      reboot_cnt                 = 0;
            int64_t                  reboot_time                = 0;
            // mix：WiFi 为主、4G 备用。4G：只用 4G，并关掉 wlan0。WiFi：只用 WiFi，不占 SPI。
            // 灯板不进配置。旧文件里的 led_profile 是多余字段，反序列化会丢掉，保存时也不再写回。
            std::string              net_path                   = "mix";
            NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(Struct,
                                                        in_count,
                                                        out_count,
                                                        rect,
                                                        box_id,
                                                        enable_img,
                                                        enable_led,
                                                        mobile_ip,
                                                        project_code,
                                                        ssid,
                                                        password,
                                                        ap_ssid,
                                                        ap_password,
                                                        host,
                                                        enable_box,
                                                        enable_rtmp,
                                                        enable_camera_scan,
                                                        camera_scan_period,
                                                        camera_scan_way,
                                                        camera_scan_keywords,
                                                        config_change_timestamp,
                                                        run_hours,
                                                        hex_valid_hours,
                                                        in_eg_out,
                                                        room_name,
                                                        last_in_room,
                                                        enable_offline_auto_reboot,
                                                        enable_daily_reboot,
                                                        enable_mqtt_inout_report,
                                                        enable_occlusion,
                                                        occlusion_interval_sec,
                                                        occluded,
                                                        reboot_cnt,
                                                        reboot_time,
                                                        net_path);
        };

        struct Exception : public std::runtime_error
        {
            Exception(const std::string& msg = "")
                : std::runtime_error(msg)
            {
            }
        };

#define DO_WITH_LOCK(__mtx, ...)                                                                                       \
    do {                                                                                                               \
        std::lock_guard<std::mutex> __lock(__mtx);                                                                     \
        __VA_ARGS__;                                                                                                   \
    } while (0)

#define GET_CONFIG(__field) DO_WITH_LOCK(mtx_, return config_.__field)
#define SET_CONFIG(__field, flush_tick)                                                                                \
    do {                                                                                                               \
        std::lock_guard<std::mutex> __lock(mtx_);                                                                      \
        config_.__field = __field;                                                                                     \
        if (flush_tick)                                                                                                \
            config_.config_change_timestamp = ::Rv1106::Ts();                                                          \
        Flush(__func__);                                                                                               \
    } while (0)

        struct Manager
        {
            using OnBoxIdChange = std::function<void(BoxId)>;
            OnBoxIdChange on_box_id_change;

            Manager() { Load(); }

            void Load()
            {
                LoadCallRecords();
                try {
                    if (DoLoad(CONFIG_FILE)) {
                        Log() << "Load config file success" << std::endl;
                        // 仅完全加载成功才刷新备份，避免把"部分成功(fallback)"的残缺配置覆盖到完好的备份上
                        std::lock_guard<std::mutex> lock(mtx_);
                        DoFlush(CONFIG_FILE_BAK);
                    }
                    else {
                        Log() << "Load config file partial (fallback), keep backup untouched" << std::endl;
                    }
                }
                catch (const std::exception& e) {
                    Log() << "Load config file failed, try load backup file" << std::endl;
                    try {
                        if (DoLoad(CONFIG_FILE_BAK)) {
                            Log() << "Load backup config file success" << std::endl;
                            std::lock_guard<std::mutex> lock(mtx_);
                            DoFlush(CONFIG_FILE);
                        }
                        else {
                            Log() << "Load backup config file partial, regen default config" << std::endl;
                            Reset("main_and_backup_both_invalid");
                        }
                    }
                    catch (const std::exception& e) {
                        Log() << "Load backup config file failed, regen default config" << std::endl;
                        Reset("main_and_backup_both_invalid");
                    }
                }
            }

            void Reset(const std::string& reason = "unknown")
            {
                std::lock_guard<std::mutex> lock(mtx_);
                {
                    std::lock_guard<std::mutex> lk(log_mtx_);
                    log_.reset_reason = reason;
                    log_.reset_ts     = ::Rv1106::Ts();
                    SaveConfigLog();
                }
                config_ = Struct{
                    .in_count                   = 0,
                    .out_count                  = 0,
                    .rect                       = Rect{388, 16, 44, 446},
                    .box_id                     = 0,
                    .enable_img                 = false,
                    .enable_led                 = true,
                    .mobile_ip                  = "",
                    .project_code               = "",
                    .ssid                       = DEFAULT_STA_SSID,
                    .password                   = DEFAULT_STA_PASSWORD,
                    .ap_ssid                    = "ZD101",
                    .ap_password                = "17176688",
                    .host                       = "139.196.196.93",
                    .enable_box                 = true,
                    .enable_rtmp                = false,
                    .enable_camera_scan         = false,
                    .camera_scan_period         = 60,
                    .camera_scan_way            = 1,
                    .camera_scan_keywords       = {"camera", "ipcam", "dvr"},
                    .config_change_timestamp    = 0,
                    .run_hours                  = 0,
                    .hex_valid_hours            = 240000,
                    .in_eg_out                  = true,
                    .room_name                  = "",
                    .last_in_room               = 0,
                    .enable_offline_auto_reboot = true,
                    .enable_daily_reboot        = true,
                    .enable_mqtt_inout_report   = 1,
                    .enable_occlusion           = 2,
                    .occlusion_interval_sec     = 3600,
                    .occluded                   = 2,
                    .reboot_cnt                 = 0,
                    .reboot_time                = 0,
                    .net_path                   = "mix",
                };
                Flush("Reset");
                ForceReboot();
            }

            Rect                     GetRect() const { GET_CONFIG(rect); }
            BoxId                    GetBoxId() const { GET_CONFIG(box_id); }
            bool                     GetEnableImg() const { GET_CONFIG(enable_img); }
            bool                     GetEnableLed() const { GET_CONFIG(enable_led); }
            IOCnt                    GetInCount() const { GET_CONFIG(in_count); }
            IOCnt                    GetOutCount() const { GET_CONFIG(out_count); }
            std::string              GetMobileIp() const { GET_CONFIG(mobile_ip); }
            std::string              GetProjectCode() const { GET_CONFIG(project_code); }
            std::string              GetSsid() const { GET_CONFIG(ssid); }
            std::string              GetPassword() const { GET_CONFIG(password); }
            bool IsDefaultStaWifi() const
            {
                std::lock_guard<std::mutex> lock(mtx_);
                return config_.ssid == DEFAULT_STA_SSID && config_.password == DEFAULT_STA_PASSWORD;
            }
            std::string              GetApSsid() const { GET_CONFIG(ap_ssid); }
            std::string              GetApPassword() const { GET_CONFIG(ap_password); }
            std::string              GetClIp() const { GET_CONFIG(host); }
            bool                     GetEnableBox() const { GET_CONFIG(enable_box); }
            bool                     GetEnableRtmp() const { GET_CONFIG(enable_rtmp); }
            bool                     GetEnableCameraScan() const { GET_CONFIG(enable_camera_scan); }
            int                      GetCameraScanPeriod() const { GET_CONFIG(camera_scan_period); }
            int                      GetCameraScanWay() const { GET_CONFIG(camera_scan_way); }
            std::vector<std::string> GetCameraScanKeywords() const { GET_CONFIG(camera_scan_keywords); }
            uint32_t                 GetRunHours() const { GET_CONFIG(run_hours); }
            uint32_t                 GetHexValidHours() const { GET_CONFIG(hex_valid_hours); }
            bool                     GetInEgOut() const { GET_CONFIG(in_eg_out); }
            std::string              GetRoomName() const { GET_CONFIG(room_name); }
            int                      GetLastInRoom() const { GET_CONFIG(last_in_room); }
            bool                     GetEnableOfflineAutoReboot() const { GET_CONFIG(enable_offline_auto_reboot); }
            bool                     GetEnableDailyReboot() const { GET_CONFIG(enable_daily_reboot); }
            int                      GetEnableMqttInOutReport() const { GET_CONFIG(enable_mqtt_inout_report); }
            int                      GetEnableOcclusion() const { GET_CONFIG(enable_occlusion); }
            int                      GetOcclusionIntervalSec() const { GET_CONFIG(occlusion_interval_sec); }
            int                      GetOccluded() const { GET_CONFIG(occluded); }
            int64_t                  GetConfigChangeTimestamp() const { GET_CONFIG(config_change_timestamp); }
            int                      GetRebootCnt() const { GET_CONFIG(reboot_cnt); }
            int64_t                  GetRebootTime() const { GET_CONFIG(reboot_time); }
            std::string              GetNetPath() const { GET_CONFIG(net_path); }

            // 只接受 mix / 4G / WiFi。热切换由调用方做，这里只落盘。
            void SetNetPath(const std::string& net_path)
            {
                if (net_path != "mix" && net_path != "4G" && net_path != "WiFi")
                    throw Exception("invalid net_path");
                std::lock_guard<std::mutex> lock(mtx_);
                config_.net_path                = net_path;
                config_.config_change_timestamp = ::Rv1106::Ts();
                Flush("SetNetPath");
            }

            void SetRect(const Rect& rect) { SET_CONFIG(rect, true); }
            void SetBoxId(BoxId box_id)
            {
                SET_CONFIG(box_id, true);
                if (on_box_id_change)
                    on_box_id_change(box_id);
            }
            void SetEnableImg(bool enable_img) { SET_CONFIG(enable_img, true); }
            void SetEnableLed(bool enable_led) { SET_CONFIG(enable_led, true); }
            void SetMobileIp(const std::string& mobile_ip) { SET_CONFIG(mobile_ip, true); }
            void ResetCnt(const std::string& source = "remote", const std::string& reqid = "")
            {
                std::lock_guard<std::mutex> lock(mtx_);
                config_.in_count                = 0;
                config_.out_count               = 0;
                config_.last_in_room            = 0;
                config_.config_change_timestamp = ::Rv1106::Ts();
                Flush("ResetCnt");
                RecordCall("ResetCnt", source, reqid, "");
            }
            void SetInOut(uint32_t in, uint32_t out, const std::string& source = "mqtt", const std::string& reqid = "")
            {
                std::lock_guard<std::mutex> lock(mtx_);
                config_.in_count                = in;
                config_.out_count               = out;
                config_.last_in_room            = in - out;
                config_.config_change_timestamp = ::Rv1106::Ts();
                Flush("SetInOut");
                RecordCall("SetInOut", source, reqid, std::to_string(in) + "/" + std::to_string(out));
            }
            std::vector<CallRecord> QueryCallRecords() const
            {
                std::lock_guard<std::mutex> lock(mtx_);
                return call_records_;
            }
            void InCntOffset(int offset)
            {
                std::lock_guard<std::mutex> lock(mtx_);
                config_.in_count += offset;
                Flush("InCntOffset");
            }
            void OutCntOffset(int offset)
            {
                std::lock_guard<std::mutex> lock(mtx_);
                if (config_.in_eg_out)
                    config_.out_count = std::min(uint16_t(config_.out_count + offset), config_.in_count);
                else
                    config_.out_count += offset;
                Flush("OutCntOffset");
            }
            void SetProjectCode(const std::string& project_code) { SET_CONFIG(project_code, true); }
            void SetSsid(const std::string& ssid) { SET_CONFIG(ssid, true); }
            void SetPassword(const std::string& password) { SET_CONFIG(password, true); }
            void SetApSsid(const std::string& ap_ssid) { SET_CONFIG(ap_ssid, true); }
            void SetApPassword(const std::string& ap_password) { SET_CONFIG(ap_password, true); }
            void SetClIp(const std::string& host) { SET_CONFIG(host, true); }
            void SetEnableBox(bool enable_box) { SET_CONFIG(enable_box, true); }
            void SetEnableRtmp(bool enable_rtmp) { SET_CONFIG(enable_rtmp, true); }
            void SetEnableCameraScan(bool enable_camera_scan) { SET_CONFIG(enable_camera_scan, true); }
            void SetCameraScanPeriod(int camera_scan_period) { SET_CONFIG(camera_scan_period, true); }
            void SetCameraScanWay(int camera_scan_way) { SET_CONFIG(camera_scan_way, true); }
            void SetCameraScanKeywords(const std::vector<std::string>& camera_scan_keywords)
            {
                SET_CONFIG(camera_scan_keywords, true);
            }
            void SetRunHours(uint32_t run_hours) { SET_CONFIG(run_hours, false); }
            void RunHoursInc(void)
            {
                std::lock_guard<std::mutex> lock(mtx_);
                config_.run_hours += 1;
                Flush("RunHoursInc");
            }
            void SetHexValidHours(uint32_t hex_valid_hours) { SET_CONFIG(hex_valid_hours, false); }
            void SetInEgOut(bool in_eg_out) { SET_CONFIG(in_eg_out, true); }
            void SetRoomName(const std::string& room_name) { SET_CONFIG(room_name, true); }
            void SetLastInRoom(int last_in_room) { SET_CONFIG(last_in_room, false); }
            void SetEnableOfflineAutoReboot(bool enable_offline_auto_reboot)
            {
                SET_CONFIG(enable_offline_auto_reboot, false);
            }
            void SetEnableDailyReboot(bool enable_daily_reboot) { SET_CONFIG(enable_daily_reboot, false); }
            void SetEnableMqttInOutReport(int enable_mqtt_inout_report) { SET_CONFIG(enable_mqtt_inout_report, true); }
            void SetEnableOcclusion(int enable_occlusion) { SET_CONFIG(enable_occlusion, true); }
            void SetOcclusionIntervalSec(int occlusion_interval_sec) { SET_CONFIG(occlusion_interval_sec, true); }
            void SetOccluded(int occluded) { SET_CONFIG(occluded, false); }
            void SetRebootCnt(int reboot_cnt) { SET_CONFIG(reboot_cnt, false); }
            void SetRebootTime(int64_t reboot_time) { SET_CONFIG(reboot_time, false); }
            void RecordReboot(int64_t reboot_time)
            {
                std::lock_guard<std::mutex> lock(mtx_);
                config_.reboot_cnt++;
                config_.reboot_time = reboot_time;
                Flush("RecordReboot");
            }

            void SetFullConfig(const json& js)
            {
                std::lock_guard<std::mutex> lock(mtx_);
                if (js.contains("rect"))
                    config_.rect = js["rect"].get<Rect>();
                if (js.contains("box_id")) {
                    auto new_id = js["box_id"].get<BoxId>();
                    if (new_id != config_.box_id) {
                        config_.box_id = new_id;
                        if (on_box_id_change)
                            on_box_id_change(new_id);
                    }
                }
                if (js.contains("enable_img"))
                    config_.enable_img = js["enable_img"].get<bool>();
                if (js.contains("enable_led"))
                    config_.enable_led = js["enable_led"].get<bool>();
                if (js.contains("mobile_ip"))
                    config_.mobile_ip = js["mobile_ip"].get<std::string>();
                if (js.contains("project_code"))
                    config_.project_code = js["project_code"].get<std::string>();
                if (js.contains("ssid"))
                    config_.ssid = js["ssid"].get<std::string>();
                if (js.contains("password"))
                    config_.password = js["password"].get<std::string>();
                if (js.contains("ap_ssid"))
                    config_.ap_ssid = js["ap_ssid"].get<std::string>();
                if (js.contains("ap_password"))
                    config_.ap_password = js["ap_password"].get<std::string>();
                if (js.contains("host"))
                    config_.host = js["host"].get<std::string>();
                if (js.contains("enable_box"))
                    config_.enable_box = js["enable_box"].get<bool>();
                if (js.contains("enable_rtmp"))
                    config_.enable_rtmp = js["enable_rtmp"].get<bool>();
                if (js.contains("enable_camera_scan"))
                    config_.enable_camera_scan = js["enable_camera_scan"].get<bool>();
                if (js.contains("camera_scan_period"))
                    config_.camera_scan_period = js["camera_scan_period"].get<int>();
                if (js.contains("camera_scan_way"))
                    config_.camera_scan_way = js["camera_scan_way"].get<int>();
                if (js.contains("camera_scan_keywords"))
                    config_.camera_scan_keywords = js["camera_scan_keywords"].get<std::vector<std::string>>();
                if (js.contains("in_eg_out"))
                    config_.in_eg_out = js["in_eg_out"].get<bool>();
                if (js.contains("room_name"))
                    config_.room_name = js["room_name"].get<std::string>();
                if (js.contains("last_in_room"))
                    config_.last_in_room = js["last_in_room"].get<int>();
                if (js.contains("enable_offline_auto_reboot"))
                    config_.enable_offline_auto_reboot = js["enable_offline_auto_reboot"].get<bool>();
                if (js.contains("enable_daily_reboot"))
                    config_.enable_daily_reboot = js["enable_daily_reboot"].get<bool>();
                if (js.contains("enable_mqtt_inout_report"))
                    config_.enable_mqtt_inout_report = js["enable_mqtt_inout_report"].get<int>();
                if (js.contains("enable_occlusion"))
                    config_.enable_occlusion = js["enable_occlusion"].get<int>();
                if (js.contains("occlusion_interval_sec"))
                    config_.occlusion_interval_sec = js["occlusion_interval_sec"].get<int>();
                if (js.contains("occluded"))
                    config_.occluded = js["occluded"].get<int>();
                if (js.contains("reboot_cnt"))
                    config_.reboot_cnt = js["reboot_cnt"].get<int>();
                if (js.contains("reboot_time"))
                    config_.reboot_time = js["reboot_time"].get<int64_t>();
                if (js.contains("net_path") && js["net_path"].is_string()) {
                    const auto path = js["net_path"].get<std::string>();
                    if (path == "mix" || path == "4G" || path == "WiFi")
                        config_.net_path = path;
                }
                // 全量配置里若还带 led_profile，故意不读。认板只看厂商 SN。
                config_.config_change_timestamp = ::Rv1106::Ts();
                Flush("SetFullConfig");
            }

            void Dump() const { Log() << "Dump config: " << json(config_) << std::endl; }

        private:
            static std::ostream& Log() { return std::cout << "[Config] "; }

            // 已有 net_path 就用它。老配置只有 enable_ac658 / ac658_net_mode 时折成同一条字符串。
            void NormalizeNetPath(const json& js)
            {
                if (js.contains("net_path") && js["net_path"].is_string()) {
                    const auto path = js["net_path"].get<std::string>();
                    if (path == "mix" || path == "4G" || path == "WiFi") {
                        config_.net_path = path;
                        return;
                    }
                }
                if (js.contains("enable_ac658") || js.contains("ac658_net_mode")) {
                    int en   = 1;
                    int mode = 0;
                    try {
                        if (js.contains("enable_ac658") && js["enable_ac658"].is_number())
                            en = js["enable_ac658"].get<int>();
                    }
                    catch (...) {
                    }
                    try {
                        if (js.contains("ac658_net_mode") && js["ac658_net_mode"].is_number())
                            mode = js["ac658_net_mode"].get<int>();
                    }
                    catch (...) {
                    }
                    config_.net_path = en == 0 ? "WiFi" : (mode == 1 ? "4G" : "mix");
                    return;
                }
                if (config_.net_path != "mix" && config_.net_path != "4G" && config_.net_path != "WiFi")
                    config_.net_path = "mix";
            }

            bool DoLoad(const std::string& filename)
            {
                std::lock_guard<std::mutex> lck(mtx_);
                std::ifstream               ifs(filename);
                json                        js;
                ifs >> js;
                try {
                    config_ = js.get<Struct>();
                    NormalizeNetPath(js);
                    return true;
                }
                catch (const std::exception& e) {
                    // 部分字段类型不兼容（例如跨版本升级），逐字段加载以保留尽可能多的配置
                    Log() << "Direct deserialize failed (" << e.what() << "), fallback to per-field loading"
                          << std::endl;
                    try { if (js.contains("rect")) config_.rect = js["rect"].get<Rect>(); } catch (...) {}
                    try { if (js.contains("box_id")) config_.box_id = js["box_id"].get<BoxId>(); } catch (...) {}
                    try { if (js.contains("enable_img")) config_.enable_img = js["enable_img"].get<bool>(); } catch (...) {}
                    try { if (js.contains("enable_led")) config_.enable_led = js["enable_led"].get<bool>(); } catch (...) {}
                    try { if (js.contains("mobile_ip")) config_.mobile_ip = js["mobile_ip"].get<std::string>(); } catch (...) {}
                    try { if (js.contains("project_code")) config_.project_code = js["project_code"].get<std::string>(); } catch (...) {}
                    try { if (js.contains("ssid")) config_.ssid = js["ssid"].get<std::string>(); } catch (...) {}
                    try { if (js.contains("password")) config_.password = js["password"].get<std::string>(); } catch (...) {}
                    try { if (js.contains("ap_ssid")) config_.ap_ssid = js["ap_ssid"].get<std::string>(); } catch (...) {}
                    try { if (js.contains("ap_password")) config_.ap_password = js["ap_password"].get<std::string>(); } catch (...) {}
                    try { if (js.contains("host")) config_.host = js["host"].get<std::string>(); } catch (...) {}
                    try { if (js.contains("enable_box")) config_.enable_box = js["enable_box"].get<bool>(); } catch (...) {}
                    try { if (js.contains("enable_rtmp")) config_.enable_rtmp = js["enable_rtmp"].get<bool>(); } catch (...) {}
                    try { if (js.contains("enable_camera_scan")) config_.enable_camera_scan = js["enable_camera_scan"].get<bool>(); } catch (...) {}
                    try { if (js.contains("camera_scan_period")) config_.camera_scan_period = js["camera_scan_period"].get<int>(); } catch (...) {}
                    try { if (js.contains("camera_scan_way")) config_.camera_scan_way = js["camera_scan_way"].get<int>(); } catch (...) {}
                    try { if (js.contains("camera_scan_keywords")) config_.camera_scan_keywords = js["camera_scan_keywords"].get<std::vector<std::string>>(); } catch (...) {}
                    try { if (js.contains("in_eg_out")) config_.in_eg_out = js["in_eg_out"].get<bool>(); } catch (...) {}
                    try { if (js.contains("room_name")) config_.room_name = js["room_name"].get<std::string>(); } catch (...) {}
                    try { if (js.contains("last_in_room")) config_.last_in_room = js["last_in_room"].get<int>(); } catch (...) {}
                    try {
                        if (js.contains("enable_offline_auto_reboot")) {
                            auto& v = js["enable_offline_auto_reboot"];
                            if (v.is_number_integer())
                                config_.enable_offline_auto_reboot = (v.get<int>() == 1);
                            else if (v.is_boolean())
                                config_.enable_offline_auto_reboot = v.get<bool>();
                        }
                    }
                    catch (...) {
                    }
                    try {
                        if (js.contains("enable_daily_reboot")) {
                            auto& v = js["enable_daily_reboot"];
                            if (v.is_number_integer())
                                config_.enable_daily_reboot = (v.get<int>() == 1);
                            else if (v.is_boolean())
                                config_.enable_daily_reboot = v.get<bool>();
                        }
                    }
                    catch (...) {
                    }
                    try {
                        if (js.contains("enable_mqtt_inout_report"))
                            config_.enable_mqtt_inout_report = js["enable_mqtt_inout_report"].get<int>();
                    }
                    catch (...) {
                    }
                    try {
                        if (js.contains("enable_occlusion"))
                            config_.enable_occlusion = js["enable_occlusion"].get<int>();
                    }
                    catch (...) {
                    }
                    try {
                        if (js.contains("occlusion_interval_sec"))
                            config_.occlusion_interval_sec = js["occlusion_interval_sec"].get<int>();
                    }
                    catch (...) {
                    }
                    try {
                        if (js.contains("occluded"))
                            config_.occluded = js["occluded"].get<int>();
                    }
                    catch (...) {
                    }
                    try { if (js.contains("reboot_cnt")) config_.reboot_cnt = js["reboot_cnt"].get<int>(); } catch (...) {}
                    try { if (js.contains("reboot_time")) config_.reboot_time = js["reboot_time"].get<int64_t>(); } catch (...) {}
                    try { if (js.contains("in_count")) config_.in_count = js["in_count"].get<IOCnt>(); } catch (...) {}
                    try { if (js.contains("out_count")) config_.out_count = js["out_count"].get<IOCnt>(); } catch (...) {}
                    try { if (js.contains("run_hours")) config_.run_hours = js["run_hours"].get<uint32_t>(); } catch (...) {}
                    try { if (js.contains("hex_valid_hours")) config_.hex_valid_hours = js["hex_valid_hours"].get<uint32_t>(); } catch (...) {}
                    try { if (js.contains("config_change_timestamp")) config_.config_change_timestamp = js["config_change_timestamp"].get<int64_t>(); } catch (...){}
                    NormalizeNetPath(js);
                    return false;  // 部分加载成功
                }
            }

            // 原子写：先写临时文件并 fsync，再 rename 覆盖目标。断电/复位只可能保留旧版或新版，
            // 绝不会出现半截/空/损坏文件，保证主备始终是完整合法 JSON。
            bool DoFlush(const std::string& filename)
            {
                const std::string tmp = filename + ".tmp";
                int               fd  = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_SYNC, 0644);
                if (fd == -1) {
                    Log() << "DoFlush open failed: " << tmp << " " << strerror(errno) << std::endl;
                    return false;
                }
                const auto raw = json(config_).dump();
                ssize_t    wr  = write(fd, raw.c_str(), raw.length());
                if (wr != static_cast<ssize_t>(raw.length())) {
                    Log() << "DoFlush short write: " << tmp << " (" << wr << "/" << raw.length() << ") "
                          << strerror(errno) << std::endl;
                    close(fd);
                    unlink(tmp.c_str());
                    return false;
                }
                if (fsync(fd) != 0) {
                    Log() << "DoFlush fsync failed: " << tmp << " " << strerror(errno) << std::endl;
                    close(fd);
                    unlink(tmp.c_str());
                    return false;
                }
                close(fd);
                if (rename(tmp.c_str(), filename.c_str()) != 0) {
                    Log() << "DoFlush rename failed: " << tmp << " -> " << filename << " " << strerror(errno)
                          << std::endl;
                    unlink(tmp.c_str());
                    return false;
                }
                // fsync 父目录，确保 rename 元数据落盘
                std::string dir = filename;
                auto        pos = dir.find_last_of('/');
                dir             = (pos != std::string::npos) ? dir.substr(0, pos + 1) : ".";
                int dfd = open(dir.c_str(), O_RDONLY | O_DIRECTORY);
                if (dfd != -1) {
                    fsync(dfd);
                    close(dfd);
                }
                return true;
            }

            void Flush(const std::string& source)
            {
                try {
                    Log() << "Start flush config file (source=" << source << ")" << std::endl;
                    if (!DoFlush(CONFIG_FILE)) {
                        Log() << "Write config file failed" << std::endl;
                        throw Exception("Write config file failed");
                    }
                    Log() << "Write config file half success" << std::endl;
                    if (!DoFlush(CONFIG_FILE_BAK)) {
                        Log() << "Write backup config file failed" << std::endl;
                        throw Exception("Write backup config file failed");
                    }
                    Log() << "Write config file success: " << json(config_).dump() << std::endl;
                    RecordWrite(source);
                }
                catch (const std::exception& e) {
                    Log() << "Write config file failed, " << e.what() << std::endl;
                    throw Exception("Write config file failed, " + std::string(e.what()));
                }
            }

            // 记录"配置最后被谁写入"，并落盘 config.log（只保留最新一条写入 + 一条重置）
            void RecordWrite(const std::string& source)
            {
                std::lock_guard<std::mutex> lk(log_mtx_);
                log_.last_write_source = source;
                log_.last_write_ts     = ::Rv1106::Ts();
                SaveConfigLog();
            }

            // 记录 ResetCnt / SetInOut 的调用来源（调用方需已持有 mtx_ 锁），最多保留最近 MAX_CALL_RECORDS 条
            void RecordCall(const std::string& api,
                            const std::string& source,
                            const std::string& reqid,
                            const std::string& detail)
            {
                if (call_records_.size() >= MAX_CALL_RECORDS)
                    call_records_.erase(call_records_.begin());
                call_records_.push_back(CallRecord{api, source, reqid, detail, ::Rv1106::Ts()});
                SaveCallRecords();
            }

            // 从 /userdata/setInOut.log 恢复调用记录，文件缺失/损坏时重置为空
            void LoadCallRecords()
            {
                std::lock_guard<std::mutex> lock(mtx_);
                try {
                    std::ifstream ifs(CALL_LOG_FILE);
                    if (!ifs) {
                        Log() << "Load setInOut log file not exists" << std::endl;
                        return;
                    }
                    json j;
                    ifs >> j;
                    call_records_ = j.get<std::vector<CallRecord>>();
                    if (call_records_.size() > MAX_CALL_RECORDS)
                        call_records_.erase(call_records_.begin(),
                                            call_records_.begin() + (call_records_.size() - MAX_CALL_RECORDS));
                    Log() << "Load setInOut log: " << call_records_.size() << " records" << std::endl;
                }
                catch (const std::exception& e) {
                    Log() << "Load setInOut log failed (" << e.what() << "), reset to empty" << std::endl;
                    call_records_.clear();
                }
            }

            // 原子写：先写临时文件并 fsync，再 rename 覆盖目标，掉电只会保留旧版或新版，不会损坏
            bool SaveCallRecords()
            {
                const std::string tmp = std::string(CALL_LOG_FILE) + ".tmp";
                int               fd  = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_SYNC, 0644);
                if (fd == -1) {
                    Log() << "SaveCallRecords open failed: " << tmp << " " << strerror(errno) << std::endl;
                    return false;
                }
                const auto raw = json(call_records_).dump();
                ssize_t    wr  = write(fd, raw.c_str(), raw.length());
                if (wr != static_cast<ssize_t>(raw.length())) {
                    Log() << "SaveCallRecords short write: " << tmp << " " << strerror(errno) << std::endl;
                    close(fd);
                    unlink(tmp.c_str());
                    return false;
                }
                if (fsync(fd) != 0) {
                    Log() << "SaveCallRecords fsync failed: " << tmp << " " << strerror(errno) << std::endl;
                    close(fd);
                    unlink(tmp.c_str());
                    return false;
                }
                close(fd);
                if (rename(tmp.c_str(), CALL_LOG_FILE) != 0) {
                    Log() << "SaveCallRecords rename failed: " << tmp << " -> " << CALL_LOG_FILE << " "
                          << strerror(errno) << std::endl;
                    unlink(tmp.c_str());
                    return false;
                }
                // fsync 父目录，确保 rename 元数据落盘
                std::string dir = CALL_LOG_FILE;
                auto        pos = dir.find_last_of('/');
                dir             = (pos != std::string::npos) ? dir.substr(0, pos + 1) : ".";
                int dfd = open(dir.c_str(), O_RDONLY | O_DIRECTORY);
                if (dfd != -1) {
                    fsync(dfd);
                    close(dfd);
                }
                return true;
            }

            // 将"最后一次写入来源/时间 + 最近一次重置原因/时间"原子写到 /userdata/config.log
            void SaveConfigLog()
            {
                json j;
                j["last_write_source"] = log_.last_write_source;
                j["last_write_ts"]     = log_.last_write_ts;
                j["reset_reason"]      = log_.reset_reason;
                j["reset_ts"]          = log_.reset_ts;

                const std::string tmp = std::string(CONFIG_LOG_FILE) + ".tmp";
                int               fd  = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_SYNC, 0644);
                if (fd == -1)
                    return;
                const auto raw = j.dump();
                if (write(fd, raw.c_str(), raw.length()) == static_cast<ssize_t>(raw.length())) {
                    fsync(fd);
                    close(fd);
                    rename(tmp.c_str(), CONFIG_LOG_FILE);
                }
                else {
                    close(fd);
                    unlink(tmp.c_str());
                }
            }

        private:
            struct ConfigLog
            {
                std::string last_write_source;
                int64_t     last_write_ts = 0;
                std::string reset_reason;
                int64_t     reset_ts      = 0;
            };

            static constexpr size_t MAX_CALL_RECORDS = 50;  //!< ResetCnt/SetInOut 调用记录最大条数

            Struct config_;
            ConfigLog log_;
            std::mutex log_mtx_;

            std::vector<CallRecord> call_records_;  //!< 最近 MAX_CALL_RECORDS 条调用来源记录(需持 mtx_)

            mutable std::mutex mtx_;
        };

        extern Manager manager;
    }  // namespace Config
}  // namespace Rv1106

#endif
