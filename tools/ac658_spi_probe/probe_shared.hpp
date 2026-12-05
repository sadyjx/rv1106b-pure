#ifndef RV1106B_AC658_PROBE_SHARED_HPP
#define RV1106B_AC658_PROBE_SHARED_HPP

#include "ac658_mqtt.hpp"
#include "ac658_v2_link.hpp"

#include <string>

bool LoadMqttEnv(const std::string& path, Rv1106::Ac658::V2::MqttBringUp* cfg, std::string* err);

int RunHttp(Rv1106::Ac658::V2::Driver& link, const std::string& method, const std::string& url,
            const std::string& body, bool http_blk, const std::string& img_file, std::string* err);

int RunTcpHttpUpload(Rv1106::Ac658::V2::Driver& link, const std::string& img_file, bool blk_timeline,
                     std::string* err);

// 复用已有 AtClient（mqtt_http_mix 透传窗口内，避免二次 link.Start / 双 AT 泵）。
int RunTcpHttpUploadOnClient(Rv1106::Ac658::V2::Driver& link, Rv1106::Ac658::V2::AtClient& at,
                             const std::string& img_file, bool blk_timeline, std::string* err);

int RunMqttTcpCoexist(Rv1106::Ac658::V2::Driver& link, const std::string& mqtt_env, std::string* err);

int RunTcpHttpLatency(Rv1106::Ac658::V2::Driver& link, const std::string& variant, const std::string& img_file,
                      std::string* err);

// TCP 透传 HTTP GET 大文件下载（URL 环境变量 HTTP_GET_URL）。
int RunTcpHttpGet(Rv1106::Ac658::V2::Driver& link, std::string* err);

struct MqttDownBenchOpts {
    uint16_t dn_thr_override = 0;
    bool     force_blk_down  = false;
    bool     xfer_only       = false;
    bool     skip_cleanup    = false;
};

int RunMqttDownBench(Rv1106::Ac658::V2::Driver& link, const std::string& mqtt_env, int run_sec, int expect_payload,
                     int cached_mode, const MqttDownBenchOpts& opts, std::string* err);

int RunMqttDownDiscCycle(Rv1106::Ac658::V2::Driver& link, const std::string& mqtt_env, int total_sec, int segment_sec,
                         int expect_payload, int cached_mode, std::string* err);

int RunSpiPumpBench(Rv1106::Ac658::V2::Driver& link, int run_sec, std::string* err);

int RunMqttUpBench(Rv1106::Ac658::V2::Driver& link, const std::string& mqtt_env, int run_sec, int up_payload,
                   std::string* err);

int RunMqttTcpMix(Rv1106::Ac658::V2::Driver& link, const std::string& mqtt_env, const std::string& img_file,
                  int cached_mode, std::string* err);

// MQTT 常连 + 下行压测 + 透传 HTTP 传图 + 传图后再上行/下行。透传期间不发 MQTT AT。
int RunMqttTcpStress(Rv1106::Ac658::V2::Driver& link, const std::string& mqtt_env, const std::string& img_file,
                     int cached_mode, int pre_sec, int post_sec, int up_payload, int down_payload, std::string* err);

int RunMqttUpDownMix(Rv1106::Ac658::V2::Driver& link, const std::string& mqtt_env, int run_sec, std::string* err);

int RunMqttUpDownCombo(Rv1106::Ac658::V2::Driver& link, const std::string& mqtt_env, int run_sec, int up_payload,
                       int down_payload, bool blk_up, int pub_piece_ms, std::string* err);

// MQTT Combo 负荷 + 周期性 TCP 透传 HTTP 传图（单会话，cached=1 窗口内不发 MQTT）。
int RunMqttHttpMixHour(Rv1106::Ac658::V2::Driver& link, const std::string& mqtt_env, const std::string& img_file,
                       int run_sec, int http_interval_sec, int up_payload, int down_payload, std::string* err);

#endif
