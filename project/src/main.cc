#include "BYTETracker.h"
#include "File_io.h"
#include "ac658_at.hpp"
#include "ac658_dual.hpp"
#include "ac658_link.hpp"
#include "config.hpp"
#include "image_encoder.hpp"
#include "luckfox_mpi.h"
#include "mqtt_main.h"
#include "rk_type.h"
#include "rtsp_demo.h"
#include "udp_main.h"
#include "yolov5.h"
#include <assert.h>
#include <chrono>
#include <cstdint>
#include <errno.h>
#include <fcntl.h>
#include <fstream>
#include <getopt.h>
#include <iostream>
#include <map>
#include <memory>
#include <mosquitto.h>
#include <mutex>
#include <opencv2/core/core.hpp>
#include <opencv2/core/hal/interface.h>
#include <opencv2/highgui/highgui.hpp>
#include <opencv2/imgproc/imgproc.hpp>
#include <pthread.h>
#include <signal.h>
#include <sstream>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <sys/poll.h>
#include <sys/mman.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#define EIGEN_DONT_ALIGN
#define EIGEN_DONT_VECTORIZE
#define EIGEN_NO_DEBUG
#include "../Eigen/Dense"

#include "msg_method.hpp"
#include "msg_proto.hpp"
#include "network_scanner.h"
#include "daily_reboot.hpp"
#include "reboot.hpp"
#include "watchdog.hpp"
#include "rtmp.h"
#include "sn.hpp"

std::mutex                                             camera_scan_result_mtx;
std::vector<Rv1106::Proto::_0212_CameraScanResultItem> camera_scan_result_data;
int64_t                                                camera_scan_result_time = 0;

#define DISP_WIDTH 720
#define DISP_HEIGHT 480
extern DeviceInfo dev_info;  // 全局结构体变量
// disp size
int width  = DISP_WIDTH;
int height = DISP_HEIGHT;

// model size
int   model_width  = 480;
int   model_height = 480;
float scale;
int   leftPadding;
int   topPadding;

extern DeviceInfo dev_info;
extern char       mqtt_file[];
extern char       subscribe_topic[50];
extern char       mqtt_publish_topic[];
int               running = 1;
cv::Mat           letterbox(cv::Mat input)
{
    float scaleX = (float)model_width / (float)width;
    float scaleY = (float)model_height / (float)height;
    scale        = scaleX < scaleY ? scaleX : scaleY;

    int inputWidth  = (int)((float)width * scale);
    int inputHeight = (int)((float)height * scale);

    leftPadding = (model_width - inputWidth) / 2;
    topPadding  = (model_height - inputHeight) / 2;

    cv::Mat inputScale;
    cv::resize(input, inputScale, cv::Size(inputWidth, inputHeight), 0, 0, cv::INTER_LINEAR);
    cv::Mat  letterboxImage(model_width, model_height, CV_8UC3, cv::Scalar(0, 0, 0));
    cv::Rect roi(leftPadding, 0, inputWidth, inputHeight);
    inputScale.copyTo(letterboxImage(roi));
    // cv::imwrite("/tmp/letterboxImage.jpg", letterboxImage);
    // exit(0);

    return letterboxImage;
}

void mapCoordinates(int* x, int* y)
{
    int mx = *x - leftPadding;
    int my = *y - topPadding;

    *x = (int)((float)mx / scale);
    *y = (int)((float)my / scale);
}
bool flag = false;

enum Region
{
    NONE,
    LEFT,
    MID,
    RIGHT
};

struct ObjectState
{
    Region   current_region   = Region::NONE;
    Region   previous_region  = Region::NONE;
    Region   start_side       = Region::NONE;
    uint64_t last_match_frame = 0;
};

struct TrackInfo
{
    int                stable_id;
    int                last_raw_id;
    int                same_count;
    uint64             last_match_frame;
    std::vector<float> last_tlwh;
};

std::unordered_map<int, std::string> obj_log;
std::unordered_map<int, ObjectState> obj_states;
std::unordered_map<int, TrackInfo>   stable_tracking;

float calculateIOU(const std::vector<float>& tlwh1, const std::vector<float>& tlwh2)
{
    if (tlwh1.empty() || tlwh2.empty())
        return 0.0f;

    float x1 = std::max(tlwh1[0], tlwh2[0]);
    float y1 = std::max(tlwh1[1], tlwh2[1]);
    float x2 = std::min(tlwh1[0] + tlwh1[2], tlwh2[0] + tlwh2[2]);
    float y2 = std::min(tlwh1[1] + tlwh1[3], tlwh2[1] + tlwh2[3]);

    float inter_area = std::max(0.0f, x2 - x1) * std::max(0.0f, y2 - y1);
    float area1      = tlwh1[2] * tlwh1[3];
    float area2      = tlwh2[2] * tlwh2[3];

    return inter_area / (area1 + area2 - inter_area);
}

void ReportChange(std::string log)
{
    std::shared_ptr<Rv1106::Mqtt> mqtt;
    {
        std::lock_guard<std::mutex> lock(mqttCl_mtx);
        mqtt = mqttClPtr;
    }
    if (mqtt && mqtt->IsConnected())
        mqtt->ActivelyPublishByteTrackReport(log);
}
static uint64_t frame_cnt = 0;
int             getStableTrackId(int raw_id, const std::vector<float>& tlwh)
{
    const int STABILIZE_THRESHOLD = 1;
    // const int   STABILIZE_THRESHOLD = 3;
    // const float IOU_THRESHOLD = 0.3;
    const float IOU_THRESHOLD = 0.18;

    //! not found
    if (stable_tracking.find(raw_id) == stable_tracking.end()) {
        int   matched_id = -1;
        float max_iou    = 0.0f;

        for (auto& pair : stable_tracking) {
            auto& info = pair.second;
            if (info.last_raw_id == raw_id) {  //!< match same raw id
                info.last_raw_id = raw_id;
                info.same_count++;
                info.last_tlwh        = tlwh;
                info.last_match_frame = frame_cnt;
                std::cout << "stable id " << info.stable_id << ", raw id: " << raw_id << " == matched by same raw id"
                          << std::endl;
                return info.stable_id;
            }

            float iou = calculateIOU(tlwh, info.last_tlwh);
            if (iou > IOU_THRESHOLD && iou > max_iou) {
                max_iou    = iou;
                matched_id = pair.first;
            }
        }

        if (matched_id != -1) {  //!< match by iou
            auto& info            = stable_tracking[matched_id];
            info.last_raw_id      = raw_id;
            info.same_count       = 1;
            info.last_tlwh        = tlwh;
            info.last_match_frame = frame_cnt;

            std::cout << "stable id " << info.stable_id << ", raw id: " << raw_id << " == matched by iou " << max_iou
                      << std::endl;
            return matched_id;
        }

        static int next_stable_id = 1;
        stable_tracking[raw_id]   = {next_stable_id, raw_id, 1, frame_cnt, tlwh};
        std::cout << "mismatch ### create new stable id: " << next_stable_id << " raw id: " << raw_id << std::endl;
        ReportChange(std::to_string(next_stable_id) + " created");
        return next_stable_id++;
    }
    else {
        auto& info            = stable_tracking[raw_id];
        info.last_match_frame = frame_cnt;
        // std::cout << "stable id: " << info.stable_id << ", raw_id: " << raw_id << " == not change" << std::endl;
    }

    auto& info = stable_tracking[raw_id];

    if (info.last_raw_id == raw_id) {
        info.same_count++;
    }
    else {
        info.same_count  = 1;
        info.last_raw_id = raw_id;
    }

    info.last_tlwh = tlwh;

    return info.stable_id;
}

void cleanupOldTracks()
{
    // const int MAX_AGE = 10;
    for (auto it = stable_tracking.begin(); it != stable_tracking.end();) {
        // if (it->second.same_count > MAX_AGE) {
        if (frame_cnt - it->second.last_match_frame >= 5) {
            std::cout << "remove stable id: " << it->second.stable_id << " -- "
                      << frame_cnt - it->second.last_match_frame << " frames pass" << std::endl;
            ReportChange(std::to_string(it->second.stable_id) + " byte track removed");
            it = stable_tracking.erase(it);
        }
        else {
            ++it;
        }
    }

    for (auto it = obj_states.begin(); it != obj_states.end();) {
        if (frame_cnt - it->second.last_match_frame >= 5) {
            std::cout << "remove obj id: " << it->first << " -- " << frame_cnt - it->second.last_match_frame
                      << " frames pass" << std::endl;
            ReportChange(std::to_string(it->first) + " obj removed: " + obj_log[it->first]);
            // 置空不删的话，每个轨迹 id 留一个节点（连同日志原来的缓冲），只增不减。
            obj_log.erase(it->first);
            it = obj_states.erase(it);
        }
        else {
            ++it;
        }
    }
}

// 全局或类成员变量（建议封装进类）
int enter_count;
int exit_count;
int frame_in_cnt;   // 本帧进入人数，由 updateState 累计，test_bytetrack 每帧清零
int frame_out_cnt;  // 本帧离开人数，由 updateState 累计，test_bytetrack 每帧清零

char bufferx[256];
char buffery[256];
char bufferw[256];
char bufferh[256];
char bufferin[32];
char bufferout[32];
int  boxx, boxy, boxw, boxh;

#include "btn.hpp"
#include "capture.hpp"
#include "http.hpp"
#include "indicator.hpp"
#include "led.hpp"
#include "mqtt.hpp"
#include "occlusion.hpp"
#include "rc.hpp"
#include "udp.hpp"
#include "utils.hpp"
#include "wifi.hpp"

using namespace std::chrono_literals;

namespace Rv1106 {
    namespace Config {
        Manager manager;
    }
}  // namespace Rv1106

std::mutex                    mqttCl_mtx;
std::shared_ptr<Rv1106::Mqtt> mqttClPtr;
Rv1106::Mqtt*                 mqttMoPtr = nullptr;

// WiFi 的云端 MQTT 是否连着。监控线程每 100 ms 在 mqttCl_mtx 里刷新；
// 读的时候不加锁，发布、传图路径上调用也不会和持锁的地方互相等。
std::atomic<bool> g_wifi_mqtt_up{false};

bool WifiMqttConnected()
{
    return g_wifi_mqtt_up.load();
}

#include "../hexproto/tcp.hpp"
#include "../hexproto/uart.hpp"
namespace Rv1106 {
    namespace HexProto {
        TcpServer srv(6789, Config::manager.GetBoxId());
        Uart      uart(Config::manager.GetBoxId(), "/dev/ttyS0", 9600, false, "uart");
        Uart      rs485(Config::manager.GetBoxId(), "/dev/ttyS1", 9600, true, "rs485");
    }  // namespace HexProto
}  // namespace Rv1106

void ActivelyReportInOutToHexProto()
{
    Rv1106::HexProto::srv.ActivelyReport();
    if (Rv1106::Config::manager.GetHexValidHours() > Rv1106::Config::manager.GetRunHours())
        Rv1106::HexProto::uart.ActivelyReport();
}

//! hex 透传下行：MQTT 0700 收到后转发到 TCP + UART 两个通道
void HexProtoTransparentForward(const std::string& msg)
{
    ::HexProto::Raw raw(msg.begin(), msg.end());
    Rv1106::HexProto::srv.Transparent(raw);
    Rv1106::HexProto::uart.Transparent(raw);
    std::cout << "[HEX TRANSPARENT] forward " << msg.size() << " bytes to tcp & uart" << std::endl;
}

// 注册 box_id 变更回调，设置后无需重启即可生效
static auto _ = []() {
    Rv1106::Config::manager.on_box_id_change = [](Rv1106::Config::BoxId id) {
        Rv1106::HexProto::srv.SetId(id);
        Rv1106::HexProto::uart.SetId(id);
        Rv1106::HexProto::rs485.SetId(id);
        std::cout << "[BOX_ID] changed to " << (int)id << ", hexproto ids updated" << std::endl;
    };
    return 0;
}();

void setStateRestart(ObjectState& state, enum Region region)
{
    state.start_side      = region;
    state.current_region  = region;
    state.previous_region = region;
}
Region ToRegion(Rv1106::Config::TripRegion side)
{
    switch (side) {
        case Rv1106::Config::TripRegion::Left: return LEFT;
        case Rv1106::Config::TripRegion::Right: return RIGHT;
        case Rv1106::Config::TripRegion::Mid: return MID;
        default: return NONE;
    }
}
Rv1106::Config::TripRegion ToTrip(Region side)
{
    switch (side) {
        case LEFT: return Rv1106::Config::TripRegion::Left;
        case RIGHT: return Rv1106::Config::TripRegion::Right;
        case MID: return Rv1106::Config::TripRegion::Mid;
        default: return Rv1106::Config::TripRegion::None;
    }
}
std::string regionStr(Region region)
{
    switch (region) {
        case LEFT: return "LEFT";
        case RIGHT: return "RIGHT";
        case MID: return "MID";
        default: return "NONE";
    }
}
// 返回本帧该 track 的进出：1 进，2 出，0 未过线。左右侧怎么算由 Evaluate 决定，过线状态机不改。
int updateState(int track_id, Region current_region, bool mid_from_left)
{
    auto& state = obj_states[track_id];
    auto& log   = obj_log[track_id];
    if (log.empty())
        log += "[id:" + std::to_string(track_id) + "] ";

    if (current_region == state.current_region) {
        return 0;
    }

    state.previous_region = state.current_region;
    state.current_region  = current_region;

    log += " -> " + regionStr(current_region);
    std::cout << "id " << track_id << " region " << state.previous_region << " -> " << state.current_region
              << std::endl;

    if (state.start_side == NONE) {
        if (current_region == MID) {
            state.start_side      = mid_from_left ? LEFT : RIGHT;
            state.previous_region = state.start_side;
            state.current_region  = MID;
            std::cout << "ID " << track_id << " first seen in MID, set start_side to "
                      << (state.start_side == LEFT ? "LEFT" : "RIGHT") << std::endl;
        }
        else {
            state.start_side = current_region;
            std::cout << "ID " << track_id << " first seen in " << (current_region == LEFT ? "LEFT" : "RIGHT")
                      << ", set as start_side" << std::endl;
        }
        return 0;
    }

    int cross = 0;

    if (state.start_side == LEFT) {
        if (state.previous_region == LEFT && current_region == RIGHT) {
            log += " [in++] last match before " + std::to_string(frame_cnt - state.last_match_frame) + " frames pass";
            Rv1106::Config::manager.InCntOffset(1);
            ++frame_in_cnt;
            cross = 1;
        }
        else if (state.previous_region == MID && current_region == RIGHT) {
            log += " [in++] last match before " + std::to_string(frame_cnt - state.last_match_frame) + " frames pass";
            Rv1106::Config::manager.InCntOffset(1);
            ++frame_in_cnt;
            cross = 1;
        }
        else if (state.previous_region == MID && current_region == LEFT) {
            state.current_region  = LEFT;
            state.previous_region = LEFT;
            std::cout << "ID " << track_id << " returned from MID to LEFT, resetting" << std::endl;
        }
    }
    else if (state.start_side == RIGHT) {
        if (state.previous_region == RIGHT && current_region == LEFT) {
            log += " [out++] last match before " + std::to_string(frame_cnt - state.last_match_frame) + " frames pass";
            Rv1106::Config::manager.OutCntOffset(1);
            ++frame_out_cnt;
            cross = 2;
        }
        else if (state.previous_region == MID && current_region == LEFT) {
            log += " [out++] last match before " + std::to_string(frame_cnt - state.last_match_frame) + " frames pass";
            Rv1106::Config::manager.OutCntOffset(1);
            ++frame_out_cnt;
            cross = 2;
        }
        else if (state.previous_region == MID && current_region == RIGHT) {
            state.current_region  = RIGHT;
            state.previous_region = RIGHT;
            std::cout << "ID " << track_id << " returned from MID to RIGHT, resetting" << std::endl;
        }
    }

    if (cross != 0) {
        // std::cout << "ID " << track_id << " counted. Removing from tracking." << std::endl;
        std::cout << "ID " << track_id << " counted. reset state to " << regionStr(current_region) << std::endl;
        flag = true;
        ReportChange(log);
        Rv1106::Ac658::PublishText("in=" + std::to_string(Rv1106::Config::manager.GetInCount()) +
                                   " out=" + std::to_string(Rv1106::Config::manager.GetOutCount()));
        obj_log[track_id] = "";
        setStateRestart(state, current_region);
    }
    return cross;
}

bool enable_box = true;

Rv1106::Http http;

std::vector<int> ids;
RK_U64           t1, t2, t3, t4, t5, t6, t7, t8, t9;
void test_bytetrack(cv::Mat& original, cv::Mat& frame, std::vector<detect_result>& results, BYTETracker& tracker)
{
    std::vector<detect_result> objects;

    int sX, sY, eX, eY;
    for (detect_result dr : results) {
        if (dr.classId == 0) {
            objects.push_back(dr);
        }
    }

    std::vector<STrack, Eigen::aligned_allocator<STrack>> output_stracks = tracker.update(objects);
    {
        // 每分钟记一行跟踪表大小：这几张表以前只增不减（见 AC658_4G_TODO.md §18）。
        static long long last_log_ms = 0;
        const long long  now_ms      = Rv1106::Utils::MTs();
        if (now_ms - last_log_ms >= 60000) {
            last_log_ms = now_ms;
            Rv1106::Ac658::V2::LogGapLine("vision_track removed=%zu obj_log=%zu obj_states=%zu stable=%zu mono_ms=%lld",
                                          tracker.removed_count(), obj_log.size(), obj_states.size(),
                                          stable_tracking.size(), Rv1106::Ac658::V2::GapMonoMs());
        }
    }

    auto rect = Rv1106::Config::manager.GetRect();

    if (Rv1106::Config::manager.GetEnableBox()) {
        if (!rect.slanted) {
            cv::rectangle(frame, cv::Rect(rect.x, rect.y, rect.w, rect.h), cv::Scalar(255, 0, 0), 2);
        }
        else {
            const cv::Point corner[4] = {{rect.pts[0], rect.pts[1]},
                                         {rect.pts[2], rect.pts[3]},
                                         {rect.pts[4], rect.pts[5]},
                                         {rect.pts[6], rect.pts[7]}};
            for (int k = 0; k < 4; ++k)
                cv::line(frame, corner[k], corner[(k + 1) % 4], cv::Scalar(255, 0, 0), 2);
        }
    }

    auto b_enter_count = Rv1106::Config::manager.GetInCount();
    auto b_exit_count  = Rv1106::Config::manager.GetOutCount();

    frame_in_cnt  = 0;  // 每帧清零，由 updateState 统计本帧进出
    frame_out_cnt = 0;

    std::vector<Rv1106::Proto::RectWithScore> rects;
    std::vector<Rv1106::Proto::InOutBox>      http_boxes;

    flag = false;

    cleanupOldTracks();
    frame_cnt++;

    ids.clear();
    for (unsigned long i = 0; i < output_stracks.size(); i++) {
        std::vector<float> tlwh = output_stracks[i].tlwh;

        sX = (int)(tlwh[0]);
        sY = (int)(tlwh[1]);
        eX = (int)(tlwh[0] + tlwh[2]);
        eY = (int)(tlwh[1] + tlwh[3]);
        mapCoordinates(&sX, &sY);
        mapCoordinates(&eX, &eY);

        int raw_track_id    = output_stracks[i].track_id;
        int stable_track_id = getStableTrackId(raw_track_id, tlwh);

        ids.push_back(stable_track_id);

        int track_id                          = stable_track_id;
        obj_states[track_id].last_match_frame = frame_cnt;

        int cx = (sX + eX) / 2;
        int cy = (sY + eY) / 2;

        const Rv1106::Config::TripHit hit =
            Rv1106::Config::Evaluate(rect, cx, cy, ToTrip(obj_states[track_id].current_region));
        if (hit.in_slab) {
            const int score = (int)(output_stracks[i].score * 100);
            rects.push_back(Rv1106::Proto::RectWithScore{{sX, sY, eX, eY}, score});
            const int cross = updateState(track_id, ToRegion(hit.side), hit.closer_to_left);
            http_boxes.push_back(Rv1106::Proto::InOutBox{sX, sY, eX, eY, score, track_id, cross});
        }

        if (Rv1106::Config::manager.GetEnableBox()) {
            cv::Scalar s = tracker.get_color(raw_track_id);
            cv::putText(frame, cv::format("%d", track_id), cv::Point(sX, sY), 0, 0.6, cv::Scalar(0, 0, 255), 2,
                        cv::LINE_AA);
            cv::rectangle(frame, cv::Rect(sX, sY, eX - sX, eY - sY), s, 2);
        }
    }
    auto enter_count = Rv1106::Config::manager.GetInCount();
    auto exit_count  = Rv1106::Config::manager.GetOutCount();
    auto t           = TEST_COMM_GetNowUs();
    if (frame_in_cnt > 0 || frame_out_cnt > 0) {
        // 变化直接来自 updateState 本帧统计的进出事件，不再读 config 做前后对比
        int  count_change = frame_in_cnt - frame_out_cnt;

        auto reportMsg    = Rv1106::Proto::_0101_ReportOnChange(enter_count, exit_count, count_change, rects);
        reportMsg.http_boxes = std::move(http_boxes);
        Rv1106::Config::manager.SetLastInRoom(enter_count - exit_count);
        if (mqttMoPtr)
            mqttMoPtr->ActivelyReport(reportMsg);
        ActivelyReportInOutToHexProto();
        http.UploadChange("http://" + Rv1106::Config::manager.GetClIp() + "/hc/file/hc/upload/inout", reportMsg,
                          original);
    }
    t5 = TEST_COMM_GetNowUs() - t;
    if (Rv1106::Config::manager.GetEnableBox()) {
        cv::putText(frame, "In: " + std::to_string(enter_count), cv::Point(10, 400), cv::FONT_HERSHEY_SIMPLEX, 1,
                    cv::Scalar(0, 255, 0), 2);
        cv::putText(frame, "Out: " + std::to_string(exit_count), cv::Point(10, 450), cv::FONT_HERSHEY_SIMPLEX, 1,
                    cv::Scalar(0, 0, 255), 2);
    }
}

#include <signal.h>

void LedOff()
{
    Rv1106::Led::Detect(Rv1106::Led::State::Off);
    Rv1106::Led::Work(Rv1106::Led::State::Off);
    Rv1106::Led::Wifi(Rv1106::Led::State::Off);
    if (Rv1106::Indicator::Rgb())
        Rv1106::Led::RgbOff();
}

void register_signal_handlers()
{
    struct sigaction sa;
    // 初始化信号处理结构体：绑定处理函数
    sa.sa_handler = [](int) { LedOff(); };
    // 清空信号集（不屏蔽其他信号）
    sigemptyset(&sa.sa_mask);
    // 标志位：SA_RESTART 可让被信号中断的系统调用自动重启（可选）
    sa.sa_flags = 0;

    // 注册需要捕获的信号
    sigaction(SIGINT, &sa, NULL);   // Ctrl+C
    sigaction(SIGSEGV, &sa, NULL);  // 段错误
    sigaction(SIGABRT, &sa, NULL);  // abort()
    sigaction(SIGTERM, &sa, NULL);  // kill 命令
    sigaction(SIGILL, &sa, NULL);   // 非法指令
    sigaction(SIGFPE, &sa, NULL);   // 浮点错误
}
extern "C" {
extern int is_wifi_sta_mode(void);
extern int is_wifi_connected(void);  //!< 0 ap 1 wifi
}

namespace Rv1106 {
    Wifi::Info          Wifi::lastWifi       = {Config::manager.GetSsid(), Config::manager.GetPassword(), "WPA2", true};
    bool                Wifi::isStaChangeSta = true;
    std::atomic<bool>   Wifi::nic_down{false};
}  // namespace Rv1106
std::atomic<int64_t> wifi_doConn_tick = 0;
std::mutex           led_mtx;
#if 1

void WifiModeChange()
{
    if (Rv1106::Wifi::NicDown() || Rv1106::Config::manager.GetNetPath() == "4G")
        return;
    if (is_wifi_sta_mode()) {
        auto ap_ssid = Rv1106::Config::manager.GetApSsid();
        auto ap_pass = Rv1106::Config::manager.GetApPassword();
        if (!ap_ssid.empty())
            Rv1106::Wifi::AP(ap_ssid, ap_pass);
        {
            std::lock_guard<std::mutex> lock(mqttCl_mtx);
            if (mqttClPtr)
                mqttClPtr->Disconnect();
        }
    }
    else {
        auto ssid = Rv1106::Config::manager.GetSsid();
        auto pass = Rv1106::Config::manager.GetPassword();
        if (!ssid.empty()) {
            if (Rv1106::Config::manager.IsDefaultStaWifi()) {
                Rv1106::Wifi::STAWithPrefixDiscovery(Rv1106::Config::DEFAULT_STA_DISCOVERY_PREFIX,
                                                     Rv1106::Config::DEFAULT_STA_PASSWORD);
            }
            else
                Rv1106::Wifi::STA(ssid, pass);
        }
    }
}
#    include "license/LicenseFile.h"
#    include "license/license.h"
#    include "utils/deviceUtils.h"

std::atomic_bool is_license_activated = false;

std::string model_path = "/userdata/yolov5081.rknn";
std::string ModelMD5()
{
    static std::string result = "";
    if (result.empty())
        result = Rv1106::Utils::MD5(model_path);
    return result;
}

unsigned char g_sps_data[1024];
int           g_sps_size = 0;
unsigned char g_pps_data[1024];
int           g_pps_size     = 0;
int           g_sps_pps_sent = 0;

extern "C" {
extern int  start_check_alive_cmd(uint32_t period, uint32_t tmo_cnt);
extern int print_wifi_version(void);
}

// 打印系统运行时间（/proc/uptime 第一列，单位秒）
void PrintUptime(const char* tag)
{
    std::ifstream f("/proc/uptime");
    double sec = 0.0;
    if (f) f >> sec;
    int h = static_cast<int>(sec) / 3600;
    int m = (static_cast<int>(sec) % 3600) / 60;
    int s = static_cast<int>(sec) % 60;
    std::cout << "[UPTIME] " << tag << ": " << h << "h " << m << "m " << s << "s" << std::endl;
}

void setLocalTimeZone(const char* timeZone)
{
    // 1. 设置环境变量 TZ
    setenv("TZ", timeZone, 1);  // 1=覆盖原有值

    // 2. 强制刷新时区缓存（关键！）
    tzset();
}

// 覆盖写一行版本号。打不开或写失败只记日志。
void WriteAppVersionFile()
{
    const char*   path = "/userdata/app-version";
    std::ofstream out(path, std::ios::out | std::ios::trunc);
    if (out)
        out << Rv1106::Config::APP_VERSION << '\n';
    out.flush();
    if (!out)
        std::cout << "[APP] write " << path << " failed errno=" << errno << std::endl;
}

int main(int argc, char* argv[])
{
    PrintUptime("enter main");
    WriteAppVersionFile();
    setLocalTimeZone("UTC-8");
    Rv1106::Utils::SyncTs(Rv1106::Config::manager.GetRebootTime());

    //! 按配置同步启停与检测间隔（0x0229 会持久化到 config，重启后保持）
    Rv1106::Occlusion::Detector::Instance().SetInterval(
        Rv1106::Config::manager.GetOcclusionIntervalSec());
    Rv1106::Occlusion::Detector::Instance().SetEnabled(
        Rv1106::Config::manager.GetEnableOcclusion() == 1);
    Rv1106::Occlusion::Detector::Instance().SetCallback(
        [](const Rv1106::Occlusion::Result& r, const cv::Mat& frame) {
            if (r.just_cleared) {
                Rv1106::Proto::_0710_OcclusionReport report;
                report.occluded = 2;
                std::shared_ptr<Rv1106::Mqtt> cl;
                {
                    std::lock_guard<std::mutex> lock(mqttCl_mtx);
                    cl = mqttClPtr;
                }
                // cl 可以为空：没有 WiFi 云端客户端时直接经 4G 发（Mqtt::CloudPublish）。
                Rv1106::Mqtt::ActivelyPublishOcclusionReport(cl, report);
                std::cout << "[Occlusion] mqtt report occluded=" << report.occluded << std::endl;
                Rv1106::Ac658::PublishText("occluded=2");
            }

            if (r.just_occluded)
                Rv1106::Ac658::PublishText("occluded=1");

            if (r.just_occluded && !frame.empty()) {
                cv::Mat img = frame.clone();
                std::thread([img = std::move(img)]() mutable {
                    http.UploadOcclusion(img);
                    std::cout << "[Occlusion] http image uploaded" << std::endl;
                }).detach();
            }
        });

    Rv1106::Ac658::StartIfEnabled();

    std::thread([]() {
        std::this_thread::sleep_for(std::chrono::seconds(20));
        while (true) {
            const auto now = Rv1106::Utils::Ts();
            if (Rv1106::Config::manager.GetEnableDailyReboot() &&
                Rv1106::DailyReboot::ShouldReboot(now)) {
                std::cout << "[WEEKLY REBOOT] Wed 03:00, reboot at " << now << std::endl;
                Rv1106::Config::manager.RecordReboot(now);

                Rv1106::ForceReboot();
            }
            std::this_thread::sleep_for(std::chrono::seconds(10));
        }
    }).detach();
    system("insmod /oem/usr/ko/mtd_vendor_storage.ko");
    auto sn = Rv1106::Sn::Read();
    std::cout << "SN: " << sn << std::endl;
    std::cout << "SDIO check alive start: " << start_check_alive_cmd(3, 3) << std::endl;
    system("echo userspace >  /sys/devices/system/cpu/cpufreq/policy0/scaling_governor");
    system("echo 1608000 >  /sys/devices/system/cpu/cpufreq/policy0/scaling_setspeed");
    std::thread([]() {
        while (true) {
            // std::this_thread::sleep_for(std::chrono::seconds(5));
            std::this_thread::sleep_for(std::chrono::hours(1));
            std::cout << "run hours inc" << std::endl;
            Rv1106::Config::manager.RunHoursInc();
        }
    }).detach();

    //! wifi firmware & sdk version poll thread, every 3s, 3 consecutive failures -> reboot
    std::thread([]() {
        int fail_cnt = 0;
        while (true) {
            std::this_thread::sleep_for(std::chrono::seconds(3));
            if (print_wifi_version() == 0)
                fail_cnt = 0;
            else if (++fail_cnt >= 3) {
                std::cout << "[WIFI VERSION] 3 consecutive failures, reboot via watchdog" << std::endl;
                Rv1106::ForceReboot();  // 看门狗复位
            }
        }
    }).detach();

    //! license thread
    // 混合：wlan0 有地址且有默认路由才发 httplib；连不上、超时、非 200、空 body 再走 4G。
    // 服务器已经返回正文（含业务错误）不再改走 4G。仅 4G 不试 WiFi。仅 WiFi 不走 4G。
    auto wifi_http_likely = []() {
        if (Rv1106::Utils::IpAddr("wlan0").empty())
            return false;
        std::ifstream in("/proc/net/route");
        std::string   line;
        std::getline(in, line);
        while (std::getline(in, line)) {
            std::istringstream iss(line);
            std::string        iface, dest;
            if (iss >> iface >> dest && dest == "00000000")
                return true;
        }
        return false;
    };
    LicenseFile::setPath("/userdata/license.txt");
    std::thread([&]() {
        const std::string url = "http://lanq.fun/license/v1.0.0/hc";
        while (true) {
            if (!License::Verify()) {
                cout << "license is invalid, ready to request" << endl;
                License::ClearLicense();
                const std::string path = Rv1106::Config::manager.GetNetPath();
                const std::string body = License::BuildActivateBody();
                bool              ok   = false;
                bool              wifi_reached = false;
                if (path != "4G") {
                    if (body.empty())
                        cout << "license body empty" << endl;
                    else if (!wifi_http_likely())
                        cout << "license wifi skip: no wlan address or default route" << endl;
                    else {
                        const std::string resp = License::PostHttp(url, body);
                        if (resp.empty())
                            cout << "license wifi transport failed" << endl;
                        else {
                            wifi_reached = true;
                            ok           = License::ConsumeResponse(resp);
                        }
                    }
                }
                if (!ok && !wifi_reached && path != "WiFi") {
                    if (!Rv1106::Ac658::Online())
                        cout << "license 4g skip: offline" << endl;
                    else if (body.empty())
                        cout << "license body empty" << endl;
                    else {
                        cout << "license try 4g" << endl;
                        const std::string resp = Rv1106::Ac658::HttpPost(
                            url, body, "Content-Type: application/json;charset=UTF-8", 60000);
                        if (resp.empty())
                            cout << "license 4g transport failed" << endl;
                        else
                            ok = License::ConsumeResponse(resp);
                    }
                }
                if (ok) {
                    cout << "activate success" << endl;
                    is_license_activated.store(true);
                }
                else {
                    cout << "activate failed" << endl;
                    is_license_activated.store(false);
                }
            }
            else {
                is_license_activated.store(true);
                break;
            }
            std::this_thread::sleep_for(std::chrono::seconds(5));
        }
    }).detach();

    //! camera scan thread
    std::thread([]() {
        std::this_thread::sleep_for(std::chrono::seconds(5));
        while (true) {
            if (!Rv1106::Config::manager.GetEnableCameraScan()) {
                std::this_thread::sleep_for(std::chrono::seconds(1));
                continue;
            }

            cout << "[Network Scanner] Starting network scan..." << endl;
            vector<Device> devices = scan_network_ports("80,554,8000,37777,34567,8899,9000",
                                                        Rv1106::Config::manager.GetCameraScanKeywords());
            cout << "[Network Scanner] Scan completed. Found " << devices.size() << " devices:" << endl;

            int64_t                                                scan_time = Rv1106::Utils::Ts();
            std::vector<Rv1106::Proto::_0212_CameraScanResultItem> scan_results;
            for (const auto& device : devices) {
                decltype(scan_results)::value_type r = {
                    .ip = device.ip, .mac = device.mac, .brand = device.vendor, .keyword = device.keyword};
                for (auto port : device.open_ports)
                    r.port += "," + std::to_string(port);
                r.port = r.port.empty() ? "" : r.port.substr(1);

                cout << "[Network Scanner]   IP: " << r.ip << ", MAC: " << r.mac << ", Vendor: " << r.brand
                     << ", Keyword: " << r.keyword << ", Ports: " << r.port << endl;
                scan_results.push_back(r);
            }

            {
                std::lock_guard<std::mutex> lock(camera_scan_result_mtx);
                camera_scan_result_time = scan_time;
                camera_scan_result_data = scan_results;
            }

            {
                std::shared_ptr<Rv1106::Mqtt> mqtt;
                {
                    std::lock_guard<std::mutex> lock(mqttCl_mtx);
                    mqtt = mqttClPtr;
                }
                if (mqtt && mqtt->IsConnected() && !scan_results.empty()) {
                    Rv1106::Proto::_0212_CameraScanReportReq report;
                    report.time = scan_time;
                    report.data = scan_results;
                    mqtt->ActivelyPublishCameraScanResult(report);
                }
            }

            int scan_period = Rv1106::Config::manager.GetCameraScanPeriod();
            cout << "[Network Scanner] Waiting " << scan_period << " seconds before next scan..." << endl;
            std::this_thread::sleep_for(std::chrono::seconds(scan_period));
        }
    }).detach();

    //! hex 透传上行：TCP/UART 收到透传帧后上报 MQTT 0701
    auto on_transparent = [](const ::HexProto::Raw& data) -> ::HexProto::Raw {
        std::string msg(data.begin(), data.end());
        std::cout << "[HEX TRANSPARENT] recv from hex: " << msg << std::endl;
        std::shared_ptr<Rv1106::Mqtt> mqtt;
        {
            std::lock_guard<std::mutex> lock(mqttCl_mtx);
            mqtt = mqttClPtr;
        }
        // mqtt 可以为空：没有 WiFi 云端客户端时直接经 4G 发（Mqtt::CloudPublish）。
        Rv1106::Mqtt::ActivelyPublishTransparentReport(mqtt, msg);
        return {};
    };
    Rv1106::HexProto::srv.SetOnTransparent(on_transparent);
    Rv1106::HexProto::uart.SetOnTransparent(on_transparent);
    Rv1106::HexProto::rs485.SetOnTransparent(on_transparent);

    Rv1106::HexProto::srv.Start();
    Rv1106::HexProto::uart.Start();
    Rv1106::HexProto::rs485.Start();

    // register_signal_handlers();
    std::set_terminate([]() { LedOff(); });

    if (Rv1106::Config::manager.GetNetPath() == "4G")
        Rv1106::Wifi::DownNic();
    else {
        Rv1106::Wifi::ClearSavedConfig();
        auto ssid = Rv1106::Config::manager.GetSsid();
        auto pass = Rv1106::Config::manager.GetPassword();
        std::cout << "ssid: " << ssid << ", pass: " << pass << std::endl;
        Rv1106::Wifi::BringUpSaved();
    }

    //! button event
    Rv1106::BTN btn([](Rv1106::BTN::Key key, Rv1106::BTN::State state) {
        if (key == Rv1106::BTN::Key::power) {
            switch (state) {
                case Rv1106::BTN::State::long_press:
                    std::cout << "[Reset Button] long press, reset config" << std::endl;
                    Rv1106::Config::manager.Reset("button_long_press");
                    break;
                case Rv1106::BTN::State::double_click:
                    std::cout << "[Reset Button] double click, enable led" << std::endl;
                    // Rv1106::Config::manager.SetEnableLed(!Rv1106::Config::manager.GetEnableLed());
                    ::system("/etc/init.d/S50usbdevice start");
                    break;
                case Rv1106::BTN::State::click:
                    std::cout << "[Reset Button] click wifi mode change" << std::endl;
                    if (Rv1106::Indicator::Rgb())
                        Rv1106::Indicator::Cycle();
                    else
                        WifiModeChange();
                    break;
                default: break;
            }
        }
    });

    //! remote control event
    Rv1106::RC rc([](Rv1106::RC::Key key, Rv1106::RC::State state) {
        if (key == Rv1106::RC::Key::power && state == Rv1106::RC::State::released) {
            if (Rv1106::Indicator::Rgb())
                Rv1106::Indicator::Cycle();
            else
                WifiModeChange();
        }
        else if (key == Rv1106::RC::Key::up && state == Rv1106::RC::State::released) {
            Rv1106::Config::manager.ResetCnt("remote");
        }
        else if (key == Rv1106::RC::Key::down && state == Rv1106::RC::State::released) {
            Rv1106::Config::manager.SetEnableLed(!Rv1106::Config::manager.GetEnableLed());
        }
    });

    auto mobile_ip = Rv1106::Config::manager.GetMobileIp();
    std::cout << "mobile_ip: " << mobile_ip << std::endl;
    if (!mobile_ip.empty()) {
        mqttMoPtr = new Rv1106::Mqtt(mobile_ip);
    }
    Rv1106::Udp udp([](std::string ip) {
        std::cout << "udp get mobile ip: " << ip << std::endl;
        Rv1106::Config::manager.SetMobileIp(ip);
        if (mqttMoPtr != nullptr)
            delete mqttMoPtr;
        mqttMoPtr = new Rv1106::Mqtt(ip);
    });

    //! led control && mqtt monitor thread
    std::thread([]() {
        auto      last_cl_comm_ts   = Rv1106::Utils::MTs();
        auto      last_cl_ts        = Rv1106::Utils::MTs();
        int       set_host_fail_cnt = 0;
        const int SET_HOST_MAX      = 10;  // SetHost 连续失败 10 次(~30s)后重建 Mqtt 对象
        while (true) {
            std::this_thread::sleep_for(100ms);
            std::shared_ptr<Rv1106::Mqtt> old_mqtt;  // 在锁外析构，避免死锁
            bool                          need_create = false;
            {
                std::lock_guard<std::mutex> lock(mqttCl_mtx);
                {
                    // WiFi 算断开（4G 接手）：配置成只用 4G；MQTT 连接断了；或漏回一次心跳（10 s 一次，正常 0.1 s 内就回）；
                    // 或 STA 模式下驱动报告没连上路由器。比等 libhv 连着 3 次没回才断开（约 30 s）早 10–20 s。
                    // alive_mts：WiFi 最后一次确认在线。心跳有回应（ping_cnt 为 0）说明最近一次心跳（最多 10 s 前发的，
                    // 间隔见 Mqtt 构造里的 setPingInterval）已经回来，按发出时刻保守算。
                    static int64_t alive_mts = 0;
                    const char*    why       = nullptr;
                    if (Rv1106::Config::manager.GetNetPath() == "4G")
                        why = "config";
                    else if (!mqttClPtr || !mqttClPtr->IsConnected())
                        why = "mqtt";
                    else if (mqttClPtr->PingMissed() >= 2)
                        why = "ping";
                    else if (is_wifi_sta_mode() == 1 && is_wifi_connected() == 0)
                        why = "link";
                    else if (mqttClPtr->PingMissed() == 0)
                        alive_mts = Rv1106::Utils::MTs() - 10 * 1000;
                    const bool up = why == nullptr;
                    if (up != g_wifi_mqtt_up.load()) {
                        std::cout << "[MQTT MONITOR THREAD] wifi " << (up ? "up" : "down reason=") << (why ? why : "")
                                  << " mono_ms=" << Rv1106::Utils::MTs() << std::endl;
                        // WiFi 刚断还没判出来时发进去的上行、传失败的图，经 4G 补发。
                        if (!up)
                            Rv1106::Ac658::OnWifiDown(alive_mts);
                    }
                    g_wifi_mqtt_up.store(up);
                }
                if ((!mqttClPtr || !mqttClPtr->IsConnected())  // && is_wifi_sta_mode() && is_wifi_connected()
                    && Rv1106::Utils::MTs() - last_cl_ts > 3000) {
                    if (Rv1106::Config::manager.GetNetPath() != "4G")
                        std::cout << "[MQTT MONITOR THREAD] mqtt not valid " << Rv1106::Utils::MTs() - last_cl_comm_ts
                                  << std::endl;
                    // 离线自动重启：WiFi 连着，或任一通道（WiFi、4G）收到过有效消息，都重新计时。
                    // AC658_TEST_OFFLINE_REBOOT_S=<秒>：测试用，门限改成这么多秒，到点只记一行、不真重启。
                    static const char*    test_s  = std::getenv("AC658_TEST_OFFLINE_REBOOT_S");
                    static const int64_t  limit   = test_s && *test_s ? std::atoll(test_s) * 1000LL : 1000LL * 60 * 60 * 12;
                    const int64_t         rx_ms   = Rv1106::Mqtt::LastValidRxMs();
                    const int64_t         last_ok = rx_ms > last_cl_comm_ts ? rx_ms : last_cl_comm_ts;
                    if (test_s && *test_s) {
                        if (Rv1106::Utils::MTs() - last_ok > limit)
                            std::cout << "[MQTT MONITOR THREAD] offline reboot due (test, not rebooting) idle_ms="
                                      << Rv1106::Utils::MTs() - last_ok << std::endl;
                    }
                    else if (Rv1106::Utils::MTs() - last_ok > limit) {  // 12 hour
                        if (Rv1106::Config::manager.GetEnableOfflineAutoReboot()) {
                            std::cout << "[MQTT MONITOR THREAD] mqtt cl break > 12h, reboot" << std::endl;
                            Rv1106::Config::manager.SetRebootCnt(Rv1106::Config::manager.GetRebootCnt() + 1);
                            Rv1106::Config::manager.SetRebootTime(Rv1106::Utils::Ts());
                            Rv1106::ForceReboot();
                        }
                        else {
                            std::cout << "[MQTT MONITOR THREAD] mqtt cl break > 12h, auto reboot disabled" << std::endl;
                        }
                    }

                    // 纯 4G 已关掉 wlan0，不要在这里把 WiFi MQTT 再拉起来。
                    if (Rv1106::Config::manager.GetNetPath() == "4G") {
                        last_cl_ts = Rv1106::Utils::MTs();
                        goto led_ctrl;
                    }

                    // 检查 WiFi 是否就绪：STA 模式下必须已连接且已获取到 IP
                    bool wifi_ready =
                        !is_wifi_sta_mode() || (is_wifi_connected() && !Rv1106::Utils::IpAddr("wlan0").empty());
                    if (!wifi_ready) {
                        std::cout << "[MQTT MONITOR THREAD] wifi not ready, skip mqtt reconnect" << std::endl;
                        last_cl_ts = Rv1106::Utils::MTs();
                        goto led_ctrl;
                    }

                    if (mqttClPtr) {
                        // SetHost 连续失败超过阈值，delete 旧对象触发完整重建
                        if (!mqttClPtr->IsConnected()) {
                            set_host_fail_cnt++;
                            if (set_host_fail_cnt >= SET_HOST_MAX) {
                                std::cout << "[MQTT MONITOR THREAD] set host fail " << set_host_fail_cnt
                                          << " times, delete and recreate mqtt" << std::endl;
                                old_mqtt          = std::move(mqttClPtr);
                                set_host_fail_cnt = 0;
                            }
                        }
                        if (mqttClPtr) {
                            std::cout << "[MQTT MONITOR THREAD] mqtt set host" << std::endl;
                            mqttClPtr->SetHost(Rv1106::Config::manager.GetClIp());
                        }
                    }
                    if (!mqttClPtr) {
                        need_create = true;
                    }
                    last_cl_ts = Rv1106::Utils::MTs();
                }

                if (Rv1106::Config::manager.GetClIp().empty() || (mqttClPtr && mqttClPtr->IsConnected())) {
                    last_cl_comm_ts = Rv1106::Utils::MTs();
                }
            }
            // old_mqtt 在此析构（若无锁），避免 ~Mqtt() → mqtt_loop_.wait() 持锁等待事件循环线程造成死锁

            if (need_create) {
                std::cout << "[MQTT MONITOR THREAD] mqtt create new" << std::endl;
                auto mqtt = std::make_shared<Rv1106::Mqtt>(Rv1106::Config::manager.GetClIp(), Rv1106::Mqtt::PUB_TOPIC_CLOUD,
                                                           Rv1106::Mqtt::CLOUD_PORT);
                if (!mqtt->IsConnectErr()) {
                    std::cout << "[MQTT MONITOR THREAD] mqtt connect success" << std::endl;
                    std::lock_guard<std::mutex> lock(mqttCl_mtx);
                    if (!mqttClPtr)
                        mqttClPtr = mqtt;
                }
            }

        led_ctrl:
            std::lock_guard<std::mutex> lck(led_mtx);
            bool                        enable = Rv1106::Config::manager.GetEnableLed();
            if (!enable) {
                LedOff();
            }
            else {
                Rv1106::Led::Work(Rv1106::Config::manager.GetProjectCode().empty() ? Rv1106::Led::State::Off :
                                                                                     Rv1106::Led::State::On);

                if (!is_license_activated.load())
                    Rv1106::Led::Detect(Rv1106::Led::State::Blink, 200, 200);
                else {
                    Rv1106::Led::State detect_on =
                        Rv1106::Config::manager.GetInCount() > Rv1106::Config::manager.GetOutCount() ?
                            Rv1106::Led::State::On :
                            Rv1106::Led::State::Off;
                    Rv1106::Led::Detect(detect_on);
                }

                if (!Rv1106::Indicator::Rgb()) {
                    if (!is_wifi_sta_mode()) {
                        Rv1106::Led::Wifi(Rv1106::Led::State::Blink, 200, 200);
                    }
                    else {
                        if (is_wifi_connected()) {
                            Rv1106::Led::Wifi(Rv1106::Led::State::On);
                        }
                        else {
                            Rv1106::Led::Wifi(Rv1106::Led::State::Blink, 800, 800);
                        }
                    }
                }
                else {
                    Rv1106::Indicator::Tick();
                }
            }

            if (is_wifi_connected()) {
                auto last_wifi = Rv1106::Wifi::GetLastWifi();
                if (last_wifi.persist_to_config && (Rv1106::Config::manager.GetSsid() != last_wifi.ssid ||
                                                    Rv1106::Config::manager.GetPassword() != last_wifi.password)) {
                    Rv1106::Config::manager.SetSsid(last_wifi.ssid);
                    Rv1106::Config::manager.SetPassword(last_wifi.password);
                }
                Rv1106::Wifi::isStaChangeSta = false;
            }
            else if (is_wifi_sta_mode() == 1) {
                auto tick = wifi_doConn_tick.load();

                static int64_t last_discover_ts = Rv1106::Utils::MTs();
                if (Rv1106::Config::manager.IsDefaultStaWifi() && tick == 0 &&
                    Rv1106::Utils::MTs() - last_discover_ts > 20000) {
                    last_discover_ts = Rv1106::Utils::MTs();
                    Rv1106::Wifi::STAWithPrefixDiscovery(Rv1106::Config::DEFAULT_STA_DISCOVERY_PREFIX,
                                                         Rv1106::Config::DEFAULT_STA_PASSWORD);
                }
                else if (tick && Rv1106::Utils::MTs() - tick > 20000) {
                    wifi_doConn_tick.store(0);
                    if (mqttMoPtr)
                        mqttMoPtr->WifiTimeoutReport();
                    if (Rv1106::Wifi::isStaChangeSta)
                        Rv1106::Wifi::STA(Rv1106::Config::manager.GetSsid(), Rv1106::Config::manager.GetPassword());
                    // else
                    //     Rv1106::Wifi::AP(Rv1106::Config::manager.GetApSsid(),
                    //                      Rv1106::Config::manager.GetApPassword());
                }
            }
        }
    }).detach();

    /*huan xiaohui*/
    system("RkLunch-stop.sh");
    RK_S32      s32Ret    = 0;
    int         track_fps = 4;
    BYTETracker bytetracker(5, 60);
    // Rknn model

    // rkmpi init
    if (RK_MPI_SYS_Init() != RK_SUCCESS) {
        RK_LOGE("rk mpi sys init fail!");
        return -1;
    }

    char fps_text[16];
    memset(fps_text, 0, 16);
    char time_text[32];
    memset(time_text, 0, 32);
    float              fps = 0;
    rknn_app_context_t rknn_app_ctx;
    int                ret;
    memset(&rknn_app_ctx, 0, sizeof(rknn_app_context_t));
    bool is_old_model = (init_yolov5_model(model_path.c_str(), &rknn_app_ctx, &model_width, &model_height) == -1);
    // is_old_model: means model invalid or old model
    printf("init rknn model success!\n");
    init_post_process();
    printf("init post process success!\n");

    // h264_frame
    VENC_STREAM_S stFrame;
    stFrame.pstPack                 = (VENC_PACK_S*)malloc(sizeof(VENC_PACK_S));
    RK_U64             H264_PTS     = 0;
    RK_U32             H264_TimeRef = 0;
    VIDEO_FRAME_INFO_S stViFrame;

    // Create Pool
    MB_POOL_CONFIG_S PoolCfg;
    memset(&PoolCfg, 0, sizeof(MB_POOL_CONFIG_S));
    PoolCfg.u64MBSize   = width * height * 3;
    PoolCfg.u32MBCnt    = 1;
    PoolCfg.enAllocType = MB_ALLOC_TYPE_DMA;
    // PoolCfg.bPreAlloc = RK_FALSE;
    printf("before create Pool  !\n");
    MB_POOL src_Pool = RK_MPI_MB_CreatePool(&PoolCfg);
    printf("Create Pool success !\n");

    enter_count = Rv1106::Config::manager.GetInCount();
    exit_count  = Rv1106::Config::manager.GetOutCount();

    // Get MB from Pool
    MB_BLK src_Blk = RK_MPI_MB_GetMB(src_Pool, width * height * 3, RK_TRUE);

    // Build h264_frame
    VIDEO_FRAME_INFO_S h264_frame;
    h264_frame.stVFrame.u32Width      = width;
    h264_frame.stVFrame.u32Height     = height;
    h264_frame.stVFrame.u32VirWidth   = width;
    h264_frame.stVFrame.u32VirHeight  = height;
    h264_frame.stVFrame.enPixelFormat = RK_FMT_RGB888;
    h264_frame.stVFrame.u32FrameFlag  = 0;
    h264_frame.stVFrame.pMbBlk        = src_Blk;
    unsigned char* data               = (unsigned char*)RK_MPI_MB_Handle2VirAddr(src_Blk);
    cv::Mat        frame(cv::Size(width, height), CV_8UC3, data);

    // rkaiq init
    RK_BOOL               multi_sensor = RK_FALSE;
    const char*           iq_dir       = "/etc/iqfiles";
    rk_aiq_working_mode_t hdr_mode     = RK_AIQ_WORKING_MODE_NORMAL;
    // hdr_mode = RK_AIQ_WORKING_MODE_ISP_HDR2;
    SAMPLE_COMM_ISP_Init(0, hdr_mode, multi_sensor, iq_dir);
    SAMPLE_COMM_ISP_Run(0);

    // rtsp init
    rtsp_demo_handle    g_rtsplive = NULL;
    rtsp_session_handle g_rtsp_session;
    g_rtsplive     = create_rtsp_demo(554);
    g_rtsp_session = rtsp_new_session(g_rtsplive, "/live/0");
    rtsp_set_video(g_rtsp_session, RTSP_CODEC_ID_VIDEO_H264, NULL, 0);
    rtsp_sync_video_ts(g_rtsp_session, rtsp_get_reltime(), rtsp_get_ntptime());

    //! rtmp
    Rtmp::Instance().SetUrl("rtmp://" + Rv1106::Config::manager.GetClIp() + ":11935/live/" + Rv1106::Utils::MacAddr());
    // Rtmp::Instance().SetUrl("rtmp://lanq.fun:11935/live/" + Rv1106::Utils::MacAddr());
    // Rtmp::Instance().SetUrl("rtmp://sadyjx.top/live/test");
    if (Rv1106::Config::manager.GetEnableRtmp())
        Rtmp::Instance().Start();

    // std::cout << "utils ts: " << Rv1106::Utils::Ts() << std::endl;
    // std::cout << "rtsp reltime: " << rtsp_get_reltime() << " rtsp nptime: " << rtsp_get_ntptime() << std::endl;

    // vi init
    vi_dev_init();
    vi_chn_init(0, width, height);

    vpss_init(0, width, height);

    // venc init
    RK_CODEC_ID_E enCodecType = RK_VIDEO_ID_AVC;
    venc_init(0, width, height, enCodecType);
    printf("venc init success\n");

    Rv1106::ImageEncoder::Instance().Init(width, height, Rv1106::ImageFormat::JPEG, 70);

    MPP_CHN_S stSrcChn, stDestChn;
    stSrcChn.enModId  = RK_ID_VI;
    stSrcChn.s32DevId = 0;
    stSrcChn.s32ChnId = 0;

    stDestChn.enModId  = RK_ID_VPSS;
    stDestChn.s32DevId = 0;
    stDestChn.s32ChnId = 0;
    s32Ret             = RK_MPI_SYS_Bind(&stSrcChn, &stDestChn);

    // 开始循环
    printf("Start!\n");
    uint   count = 0;
    RK_U64 t;
    while (running) {
        t = TEST_COMM_GetNowUs();
        // get vi frame
        h264_frame.stVFrame.u32TimeRef = H264_TimeRef++;
        h264_frame.stVFrame.u64PTS     = TEST_COMM_GetNowUs();
        s32Ret                         = RK_MPI_VPSS_GetChnFrame(0, 0, &stViFrame, -1);

        // std::cout << "get frame: " << s32Ret << std::endl;
        if (s32Ret == RK_SUCCESS) {
            // std::cout << "frame width: " << stViFrame.stVFrame.u32Width << " height: " <<
            // stViFrame.stVFrame.u32Height
            //           << std::endl;
            void*   vi_data      = RK_MPI_MB_Handle2VirAddr(stViFrame.stVFrame.pMbBlk);
            auto    resize_start = TEST_COMM_GetNowUs();
            cv::Mat bgr(height, width, CV_8UC3, vi_data);
            // std::cout << "resize original frame to " << width << " " << height << std::endl;
            cv::resize(bgr, frame, cv::Size(width, height), 0, 0, cv::INTER_LINEAR);
            // std::cout << "resize time: " << TEST_COMM_GetNowUs() - resize_start << " us" << std::endl;
            t1 = TEST_COMM_GetNowUs() - t;
            t  = TEST_COMM_GetNowUs();
            object_detect_result_list od_results;
            if (is_license_activated.load() && !is_old_model) {
                auto    letterBox_start = TEST_COMM_GetNowUs();
                cv::Mat letterboxImage  = letterbox(frame);
                // std::cout << "letterbox time: " << TEST_COMM_GetNowUs() - letterBox_start << " us" << std::endl;

                memcpy(rknn_app_ctx.input_mems[0]->virt_addr, letterboxImage.data, model_width * model_height * 3);

                auto inference_start = TEST_COMM_GetNowUs();
                inference_yolov5_model(&rknn_app_ctx, &od_results);
                // std::cout << "inference time: " << TEST_COMM_GetNowUs() - inference_start << " us" << std::endl;
            }
            t2 = TEST_COMM_GetNowUs() - t;

            std::vector<detect_result> track_result;
            for (int i = 0; i < od_results.count; i++) {
                detect_result cur;
                cur.classId    = od_results.results[i].cls_id;
                cur.confidence = od_results.results[i].prop;
                cur.box.x      = od_results.results[i].box.left;
                cur.box.y      = od_results.results[i].box.top + topPadding;
                cur.box.width  = od_results.results[i].box.right - od_results.results[i].box.left;
                cur.box.height = od_results.results[i].box.bottom - od_results.results[i].box.top;
                //
                track_result.push_back(cur);
            }
            auto bytetrack_start = TEST_COMM_GetNowUs();
            test_bytetrack(bgr, frame, track_result, bytetracker);
            t3 = TEST_COMM_GetNowUs() - bytetrack_start;
            Rv1106::Occlusion::Detector::Instance().MaybeSubmit(bgr);   //!< 遮挡检测：内部按 1h 间隔取样，零开销
            Rv1106::CaptureTask cap;
            if (Rv1106::CaptureManager::Instance().Take(cap)) {
                cv::Mat      frame_copy = bgr.clone();
                std::string  host       = cap.host;
                std::string  tag        = cap.tag;
                auto         promise    = std::move(cap.promise);
                std::thread([frame = std::move(frame_copy), host = std::move(host), tag = std::move(tag),
                             promise = std::move(promise)]() mutable {
                    std::string url = http.UploadCapture(
                        "http://" + host + "/hc/file/hc/upload/captor", frame, "/tmp/capture_sync", tag);
                    promise->set_value(url);
                    Rv1106::CaptureManager::Instance().Complete();
                }).detach();
            }
            // std::cout << "bytetrack time: " << TEST_COMM_GetNowUs() - bytetrack_start << " us" << std::endl;
            // ========== 添加固定检测框 ==========
            // std::cout << "draw frame" << std::endl;
            sprintf(fps_text, "fps:%.2f", fps);
            if (Rv1106::Config::manager.GetEnableBox())
                cv::putText(frame, fps_text, cv::Point(40, 40), cv::FONT_HERSHEY_SIMPLEX, 1, cv::Scalar(0, 255, 0), 2);
            {
                time_t     now = time(nullptr);
                struct tm* t   = localtime(&now);
                strftime(time_text, sizeof(time_text), "%Y-%m-%d %H:%M:%S", t);
                cv::putText(frame, time_text, cv::Point(40, 80), cv::FONT_HERSHEY_SIMPLEX, 1, cv::Scalar(0, 255, 0), 2);
            }
            // std::cout << "copy to venc" << std::endl;
            memcpy(data, frame.data, width * height * 3);
        }

        t      = TEST_COMM_GetNowUs();
        s32Ret = RK_MPI_VENC_SendFrame(0, &h264_frame, -1);
        // std::cout << "venc send frame: " << s32Ret << std::endl;

        // rtsp
        stFrame.u32PackCount = 1;
        s32Ret               = RK_MPI_VENC_GetStream(0, &stFrame, -1);
        // std::cout << "venc get stream: " << s32Ret << std::endl;
        // printf("venc %llu\n", TEST_COMM_GetNowUs() - t1);
        // printf("venc get stream after\n");
        t7 = TEST_COMM_GetNowUs() - t;
        if (s32Ret == RK_SUCCESS) {
            t = TEST_COMM_GetNowUs();
            if (Rv1106::Config::manager.GetEnableRtmp()) {
                void* pData = RK_MPI_MB_Handle2VirAddr(stFrame.pstPack->pMbBlk);
                Rtmp::Instance().H264Push((uint8_t*)pData, stFrame.pstPack->u32Len, stFrame.pstPack->u64PTS / 1000);
            }
            t8 = TEST_COMM_GetNowUs() - t;
            t  = TEST_COMM_GetNowUs();
            if (g_rtsplive && g_rtsp_session) {
                // std::cout << "rtsp send frame" << std::endl;
                // void *pData = RK_MPI_MB_Handle2VirAddr(h264_frame.stVFrame.pMbBlk);
                // rtsp_tx_video(g_rtsp_session, (uint8_t *)pData, width * height * 3,
                // 			  h264_frame.stVFrame.u64PTS);
                // printf("len = %d PTS = %d \n", stFrame.pstPack->u32Len, stFrame.pstPack->u64PTS);
                void* pData = RK_MPI_MB_Handle2VirAddr(stFrame.pstPack->pMbBlk);
                rtsp_tx_video(g_rtsp_session, (uint8_t*)pData, stFrame.pstPack->u32Len, stFrame.pstPack->u64PTS);
                rtsp_do_event(g_rtsplive);
                // std::cout << "rtsp send frame success" << std::endl;
            }
            t9           = TEST_COMM_GetNowUs() - t;
            RK_U64 nowUs = TEST_COMM_GetNowUs();
            fps          = (float)1000000 / (float)(nowUs - h264_frame.stVFrame.u64PTS);
        }
        t4 = TEST_COMM_GetNowUs() - t;
        t  = TEST_COMM_GetNowUs();

        // printf("rtsp %llu\n", TEST_COMM_GetNowUs() - t1);

        // std::cout << "release frame" << std::endl;
        // release frame
        s32Ret = RK_MPI_VPSS_ReleaseChnFrame(0, 0, &stViFrame);
        // s32Ret = RK_MPI_VI_ReleaseChnFrame(0, 0, &stViFrame);
        if (s32Ret != RK_SUCCESS) {
            RK_LOGE("RK_MPI_VI_ReleaseChnFrame fail %x", s32Ret);
        }
        s32Ret = RK_MPI_VENC_ReleaseStream(0, &stFrame);
        if (s32Ret != RK_SUCCESS) {
            RK_LOGE("RK_MPI_VENC_ReleaseStream fail %x", s32Ret);
        }
        // std::cout << "release frame success" << std::endl;

        memset(fps_text, 0, 16);
        t6                   = TEST_COMM_GetNowUs() - t;
        const uint64_t _tout = 200 * 1000;
        {
            std::shared_ptr<Rv1106::Mqtt> mqtt;
            {
                std::lock_guard<std::mutex> lock(mqttCl_mtx);
                mqtt = mqttClPtr;
            }
            if (mqtt && (t1 > _tout || t2 > _tout || t3 > _tout || t4 > _tout || t5 > _tout || t6 > _tout ||
                         t7 > _tout || t8 > _tout || t9 > _tout))
                mqtt->ActivelyPublishTimeConsumptionReport(
                    Rv1106::Proto::_0215_TimeConsumptionReport{ids, t1, t2, t3, t4, t5, t6, t7, t8, t9});
        }
    }

    // 结束后的清理工作
    printf("End!\n");

    // Destory MB
    RK_MPI_MB_ReleaseMB(src_Blk);
    // Destory Pool
    RK_MPI_MB_DestroyPool(src_Pool);

    RK_MPI_VI_DisableChn(0, 0);
    RK_MPI_VI_DisableDev(0);

    SAMPLE_COMM_ISP_Stop(0);

    RK_MPI_VENC_StopRecvFrame(0);
    RK_MPI_VENC_DestroyChn(0);

    free(stFrame.pstPack);

    if (g_rtsplive)
        rtsp_del_demo(g_rtsplive);

    RK_MPI_SYS_Exit();

    // Release rknn model
    release_yolov5_model(&rknn_app_ctx);
    deinit_post_process();

    return 0;
}
#endif
