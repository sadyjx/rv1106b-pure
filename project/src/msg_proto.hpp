#ifndef __MSG_PROTO_HPP__
#define __MSG_PROTO_HPP__

#include "json.hpp"
#include "tripwire.hpp"

#include <cstdint>
#include <string>

#include "utils.hpp"

namespace Rv1106 {
    namespace Proto {
        using json = nlohmann::json;

        enum class Status
        {
            Normal              = 0,
            OTADownload         = 1,
            OTADownloadComplete = 2,
        };

        using BoxId = uint8_t;
        using Rect  = Config::Rect;

        struct RectWithScore : Rect
        {
            int score;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(RectWithScore, x, y, w, h, score);
        };

        // HTTP /inout 查询串 boxes 的一个目标。x/y 左上，w/h 仍是右下，score 仍是置信度×100。
        // id 是本帧 updateState 用的 track id；type：1 进，2 出，0 本帧未过线。
        // 不进 RectWithScore，避免 MQTT 0x0101 的 rects 带上这两个字段。
        struct InOutBox
        {
            int x     = 0;
            int y     = 0;
            int w     = 0;
            int h     = 0;
            int score = 0;
            int id    = 0;
            int type  = 0;
        };

        using SimpleRsp = json;

        struct _0000_Broadcast  //!< from 8798
        {
            std::string ip;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0000_Broadcast, ip);
        };
        struct _0000_BroadcastRsp  //!< to 8799
        {
            struct Content
            {
                std::string ip, mac, project_code;
                NLOHMANN_DEFINE_TYPE_INTRUSIVE(Content, ip, mac, project_code);
            };
            Content content;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0000_BroadcastRsp, content);
        };

        struct _0100_ReportOnConnect
        {
            std::string              ip;
            std::string              mac;
            uint16_t                 in_count, out_count;
            std::string              ota_ver;
            std::string              app_ver;
            int                      status;
            Rect                     rect;
            BoxId                    box_id;
            int                      enable_img;
            int64_t                  count_time;
            std::string              count_img;
            int                      enable_led;
            std::string              project_code;
            std::string              ap_ssid;
            std::string              ap_password;
            std::string              wifi_ssid;
            std::string              host;
            int                      enable_box;
            int                      cloud_connect_state;  // 1：WiFi 云端 MQTT 或 4G（Ac658::Online）任一可达；2：都不可达
            std::string              model_ver;
            int                      enable_rtmp;
            std::string              wifi_password;
            int                      enable_camera_scan;
            int                      camera_scan_period;
            std::vector<std::string> camera_scan_keywords;
            float                    cpu_temp;
            int                      rssi;
            int                      in_eg_out;
            std::string              room_name;
            std::string              sn;
            int64_t                  config_change_timestamp;
            int                      enable_offline_auto_reboot;
            int                      enable_daily_reboot;
            int                      enable_mqtt_inout_report;
            uint32_t                 hex_valid_hours;
            int                      reboot_cnt;
            int64_t                  reboot_time;
            int                      occluded = 1;  //!< 1 遮挡 / 2 未遮挡，启动默认 1
            int                      enable_occlusion = 2;       //!< 遮挡检测开关 1开/2关
            int                      occlusion_interval_sec = 3600;  //!< 遮挡检测间隔(秒)
            std::string              net_path = "mix";  //!< 配置：mix 混合 / 4G 仅 4G / WiFi 仅 WiFi
            int                      wifi_path_ok = 0;   //!< 1：WifiMqttConnected()
            int                      ac658_path_ok = 0;  //!< 1：Ac658::Online()
            // 当前实际云端链路，不是配置。WiFi / 4G / none。两边都通时为 WiFi。
            std::string              net_path_state = "none";
            // SIM 卡号，见 Ac658::SimImsi() / SimIccid()。与当前走哪条链路无关；还没读到为空串。
            std::string              imsi;
            std::string              iccid;
            // 4G 模组健康，不是整机 cloud_connect_state，也不是 net_path / net_path_state。
            // ok / mcu_link_fault / modem_register_fault / modem_cloud_fault / degraded / not_applicable
            std::string              modem_4g_state = "not_applicable";
            // 另有 4g_rssi（int，dBm），见 Method::_0100_ReportOnConnect：名字以数字开头做不了成员，组好 JSON 再加。
            // clang-format off
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0100_ReportOnConnect,
                                            ip, mac, in_count, out_count, ota_ver, app_ver, status,
                                            rect, box_id, enable_img, count_time, count_img, enable_led,
                                            project_code, ap_ssid, ap_password, wifi_ssid, host, enable_box, 
                                            cloud_connect_state, model_ver, enable_rtmp, wifi_password, 
                                            enable_camera_scan, camera_scan_period, camera_scan_keywords, cpu_temp, rssi,
                                            in_eg_out, room_name, sn, config_change_timestamp, enable_offline_auto_reboot,
                                            enable_daily_reboot, enable_mqtt_inout_report, hex_valid_hours, reboot_cnt,
                                            reboot_time, occluded, enable_occlusion, occlusion_interval_sec,
                                            net_path, wifi_path_ok, ac658_path_ok, net_path_state,
                                            imsi, iccid, modem_4g_state);
            // clang-format on
        };

        struct _0101_ReportOnChange
        {
            _0101_ReportOnChange(uint16_t                          _in,
                                 uint16_t                          _out,
                                 int                               count_change,
                                 const std::vector<RectWithScore>& _rects,
                                 const std::string&                _img = "")
                : in_count(_in)
                , out_count(_out)
                , rects(_rects)
                , count_time(std::to_string(Utils::Ts()))
                , count_img(_img)
                , count_change(count_change)
            {
            }
            uint16_t                   in_count, out_count;
            std::vector<RectWithScore> rects;
            std::string                count_time;
            std::string                count_img;
            int                        count_change;
            // 只给 HTTP boxes。不在下面的序列化列表里，MQTT rects 仍是 RectWithScore。
            std::vector<InOutBox>      http_boxes;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0101_ReportOnChange,
                                           in_count,
                                           out_count,
                                           rects,
                                           count_time,
                                           count_img,
                                           count_change);
        };

        // clang-format off
        struct _0200_QueryReq : json {};
        struct _0200_QueryRsp : _0100_ReportOnConnect {};
        //! clang-format on

        // 下发 x/y/w/h 与 pts 二选一。配置、查询和主动上报只给 pts：左上、左下、右下、右上，各点 x、y 交错共 8 个数。
        struct _0201_SetRectReq : Rect
        {
        };
        inline void to_json(json& j, const _0201_SetRectReq& r) { to_json(j, static_cast<const Config::Rect&>(r)); }
        inline void from_json(const json& j, _0201_SetRectReq& r) { from_json(j, static_cast<Config::Rect&>(r)); }
        struct _0201_SetRectRsp : SimpleRsp {};
        
        struct _0202_ResetCntReq : json {};
        struct _0202_ResetCntRsp : SimpleRsp {};

        struct _0203_SetBoxReq
        {
            BoxId box_id;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0203_SetBoxReq, box_id);
        };

        struct _0203_SetBoxRsp : SimpleRsp {};

        struct _0204_IdentifyReq : json {};
        struct _0204_IdentifyRsp : SimpleRsp {};

        struct _0205_EnableImgReq
        {
            int enable_img;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0205_EnableImgReq, enable_img);
        };
        struct _0205_EnableImgRsp : SimpleRsp {};

        struct _0206_EnableLedReq
        {
            int enable_led;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0206_EnableLedReq, enable_led);
        };
        struct _0206_EnableLedRsp : SimpleRsp {};

        struct _0207_EnableBoxReq
        {
            int enable_box;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0207_EnableBoxReq, enable_box);
        };
        struct _0207_EnableBoxRsp : SimpleRsp {};
        
        struct _0208_EnableRtmpReq
        {
            int enable_rtmp;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0208_EnableRtmpReq, enable_rtmp);
        };
        struct _0208_EnableRtmpRsp : SimpleRsp {};

        struct _0209_SetInOutReq
        {
            int in_count, out_count;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0209_SetInOutReq, in_count, out_count);
        };
        struct _0209_SetInOutRsp : SimpleRsp {};

        struct _0210_AdbEnableReq{
            int state;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0210_AdbEnableReq, state);
        };
        struct _0210_AdbEnableRsp : SimpleRsp {};

        struct _0211_EnableCameraScanReq{
            int state;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0211_EnableCameraScanReq, state);
        };
        struct _0211_EnableCameraScanRsp : SimpleRsp {};

        struct _0212_CameraScanResultItem
        {
            std::string ip;
            std::string port;
            std::string mac;
            std::string brand;
            std::string keyword;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0212_CameraScanResultItem, ip, port, mac, brand, keyword);
        };

        struct _0212_CameraScanReportReq
        {
            int64_t time;
            std::vector<_0212_CameraScanResultItem> data;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0212_CameraScanReportReq, time, data);
        };
        struct _0212_CameraScanReportRsp : SimpleRsp {};

        struct _0213_QueryCameraScanResultReq : json {};
        struct _0213_QueryCameraScanResultRsp
        {
            int64_t time;
            std::vector<_0212_CameraScanResultItem> data;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0213_QueryCameraScanResultRsp, time, data);
        };

        struct _0214_CameraScanConfigReq
        {
            int camera_scan_period;
            std::vector<std::string> camera_scan_keywords;
            int camera_scan_way = 1;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(_0214_CameraScanConfigReq, camera_scan_period, camera_scan_keywords, camera_scan_way);
        };
        struct _0214_CameraScanConfigRsp : SimpleRsp {};

        struct _0215_TimeConsumptionReport
        {
            std::vector<int> id;
            uint64_t t1, t2, t3, t4, t5, t6, t7, t8, t9;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0215_TimeConsumptionReport, id, t1, t2, t3, t4, t5, t6, t7, t8, t9);
        };

        struct _0216_ByteTrackReport
        {
            std::string log;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0216_ByteTrackReport, log);
        };

        struct _0217_CpuTempReport
        {
            float cpu_temp;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0217_CpuTempReport, cpu_temp);
        };

        struct _0218_RebootReq : json {};
        struct _0218_RebootRsp : SimpleRsp {};

        struct _0219_FullConfigPushReq
        {
            Rect                     rect;
            BoxId                    box_id;
            bool                     enable_img;
            bool                     enable_led;
            std::string              mobile_ip;
            std::string              project_code;
            std::string              ssid;
            std::string              password;
            std::string              ap_ssid;
            std::string              ap_password;
            std::string              host;
            bool                     enable_box;
            bool                     enable_rtmp;
            bool                     enable_camera_scan;
            bool                     enable_daily_reboot = true;
            int                      camera_scan_period;
            int                      camera_scan_way;
            std::vector<std::string> camera_scan_keywords;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(_0219_FullConfigPushReq,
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
                                                        enable_daily_reboot,
                                                        camera_scan_period,
                                                        camera_scan_way,
                                                        camera_scan_keywords);
        };
        struct _0219_FullConfigPushRsp : SimpleRsp {};

        struct _0220_SetHexValidHoursReq
        {
            uint32_t hex_valid_hours;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0220_SetHexValidHoursReq, hex_valid_hours);
        };
        struct _0220_SetHexValidHoursRsp : SimpleRsp {};

        struct _0221_SetInEgOutReq
        {
            int in_eg_out;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0221_SetInEgOutReq, in_eg_out);
        };
        struct _0221_SetInEgOutRsp : SimpleRsp {};

        struct _0222_SetRoomNameReq
        {
            std::string room_name;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0222_SetRoomNameReq, room_name);
        };
        struct _0222_SetRoomNameRsp : SimpleRsp {};

        struct _0223_SetOfflineAutoRebootReq
        {
            int enable;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0223_SetOfflineAutoRebootReq, enable);
        };
        struct _0223_SetOfflineAutoRebootRsp : SimpleRsp {};

        struct _0224_QueryRebootTimeReq : json {};
        struct _0224_QueryRebootTimeRsp
        {
            int     reboot_cnt;
            int64_t reboot_time;
            int     enable_daily_reboot;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0224_QueryRebootTimeRsp,
                                           reboot_cnt,
                                           reboot_time,
                                           enable_daily_reboot);
        };

        struct _0225_CaptureReq : json {};
        struct _0225_CaptureRsp {
            std::string url;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0225_CaptureRsp, url);
        };

        struct _0226_SetDailyRebootReq
        {
            int enable;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0226_SetDailyRebootReq, enable);
        };
        struct _0226_SetDailyRebootRsp : SimpleRsp {};

        struct _0227_SetMqttInOutReportReq
        {
            int enable;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0227_SetMqttInOutReportReq, enable);
        };
        struct _0227_SetMqttInOutReportRsp : SimpleRsp {};

        struct _0228_QueryCallRecordsReq : json {};
        struct _0228_QueryCallRecordsRsp
        {
            std::vector<Config::CallRecord> records;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0228_QueryCallRecordsRsp, records);
        };

        //! 0x0229 遮挡检测启停控制：enable=1 开 / 2 关；interval_sec>0 时同步改检测间隔(秒)
        struct _0229_SetOcclusionReq
        {
            int enable = 1;
            int interval_sec = 0;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE_WITH_DEFAULT(_0229_SetOcclusionReq, enable, interval_sec);
        };
        struct _0229_SetOcclusionRsp : SimpleRsp {};

        //! 0x0230 查询遮挡检测当前状态（是否启用 / 当前是否有遮挡 / 最近指标）
        struct _0230_QueryOcclusionStatusReq : json {};
        struct _0230_QueryOcclusionStatusRsp
        {
            int         enable       = 1;      //!< 1 启用 / 2 关闭
            int         occluded     = 0;      //!< 0 无遮挡 / 1 有遮挡（最近确认状态）
            std::string reason       = "";     //!< normal / too_dark / overexposed / flat / blurred
            double      mean         = 0;
            double      stddev       = 0;
            double      laplacian_var = 0;
            double      entropy      = 0;
            double      edge_ratio   = 0;
            int64_t     last_check_ts = 0;     //!< 最近一次检测的墙钟时间(ms)，0=尚未检测
            int         interval_sec = 3600;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0230_QueryOcclusionStatusRsp,
                                           enable, occluded, reason, mean, stddev,
                                           laplacian_var, entropy, edge_ratio,
                                           last_check_ts, interval_sec);
        };

        //! 0x0231 设置上网通路。mix 混合 / 4G 仅 4G / WiFi 仅 WiFi。热切换，不重启进程。
        struct _0231_SetNetPathReq
        {
            std::string net_path;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0231_SetNetPathReq, net_path);
        };
        struct _0231_SetNetPathRsp
        {
            std::string net_path;
            int         wifi_path_ok  = 0;
            int         ac658_path_ok = 0;
            int         restart       = 0;  //!< 始终 0：通路在进程内热切换
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0231_SetNetPathRsp, net_path, wifi_path_ok, ac658_path_ok, restart);
        };

        // 0x0234 查询指示模式、0x0235 设置指示模式已撤销，不再定义报文。号保留，不要另作他用。

        struct _0300_OTAReq
        {
            std::string url;
            std::string app_ver;
            std::string md5_sum;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0300_OTAReq, url, app_ver, md5_sum);
        };
        struct _0300_OTARsp : SimpleRsp {};

        struct _0400_BindReq
        {
            std::string project_code;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0400_BindReq, project_code);
        };
        struct _0400_BindRsp : SimpleRsp {};

        struct _0401_UnBindReq : _0400_BindReq {};
        struct _0401_UnBindRsp : SimpleRsp {};

        struct _0500_WifiSetReq
        {
            std::string ssid;
            std::string password;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0500_WifiSetReq, ssid, password);
        };
        struct _0500_WifiSetRsp : SimpleRsp {};

        struct _0501_WifiErrReport : SimpleRsp {};

        struct _0502_ApSetReq {
            std::string ssid;
            std::string password;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0502_ApSetReq, ssid, password);
        };
        struct _0502_ApSetRsp : SimpleRsp {};

        struct _0600_SetClIpReq {
            std::string host;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0600_SetClIpReq, host);
        };
        struct _0600_SetClIpRsp : SimpleRsp {};

        struct _0700_TransparentReq
        {
            std::string msg;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0700_TransparentReq, msg);
        };

        struct _0701_TransparentReport
        {
            std::string msg;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0701_TransparentReport, msg);
        };

        //! 0x0710 摄像头遮挡检测主动上报（设备 → 云端，低频：默认 1 小时一次）
        struct _0710_OcclusionReport
        {
            int occluded = 1;  //!< 1 遮挡 / 2 未遮挡（与 0x0200 / config 一致）
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_0710_OcclusionReport, occluded);
        };

        // 遗嘱：WiFi 云端客户端异常断线时由 broker 发出，固定 2，不看 4G。
        struct _1100_CloudConnectState {
            int cloud_connect_state = 2;
            NLOHMANN_DEFINE_TYPE_INTRUSIVE(_1100_CloudConnectState, cloud_connect_state);
        };
    };
}  // namespace Rv1106

#endif
