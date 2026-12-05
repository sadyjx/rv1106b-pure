#include "occlusion.hpp"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <thread>

#include <opencv2/imgproc/imgproc.hpp>

#include "config.hpp"
#include "utils.hpp"

#define OLOG std::cout << "[Occlusion] "

namespace Rv1106 {
namespace Occlusion {

namespace {
//! 复检间隔（首次疑似后多久再确认一次）
constexpr int64_t kRecheckMs = 5 * 1000LL;
//! 统计用的降采样尺寸（足够保留纹理特征，又足够小）
constexpr int kSmallW = 160;
constexpr int kSmallH = 120;
}  // namespace

Detector& Detector::Instance()
{
    static Detector d;
    return d;
}

/* ============================ 配置 ==================================== */

void Detector::SetInterval(int sec)
{
    std::lock_guard<std::mutex> lock(mtx_);
    if (sec > 0) {
        interval_ms_ = static_cast<int64_t>(sec) * 1000LL;
        next_check_ms_ = 0;   //!< 重排：下一帧按新间隔尽快安排
    }
    OLOG << "check interval = " << interval_ms_ / 1000 << "s" << std::endl;
}

void Detector::SetThresholds(const Thresholds& th)
{
    std::lock_guard<std::mutex> lock(mtx_);
    th_ = th;
}

void Detector::SetCallback(OnResult cb)
{
    std::lock_guard<std::mutex> lock(mtx_);
    cb_ = std::move(cb);
}

void Detector::SetEnabled(bool en)
{
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        if (enabled_ != en) {
            enabled_ = en;
            changed  = true;
        }
        if (en) next_check_ms_ = 0;   //!< 重新启用：尽快安排首检
    }
    OLOG << (en ? "enabled" : "disabled") << std::endl;
    if (changed && !en) {
        //!< 失能时 occluded 固定为 2；若此前已确认遮挡则 MQTT 上报一次解除
        OnResult cb;
        Result   r;
        {
            std::lock_guard<std::mutex> lock(mtx_);
            const bool was_occluded = occluded_;
            occluded_               = false;
            proto_occluded_         = 2;
            pending_confirm_        = false;
            if (was_occluded) {
                r.occluded     = false;
                r.just_cleared = true;
                r.reason       = "disabled";
                r.metrics      = last_metrics_;
                cb             = cb_;
            }
        }
        Config::manager.SetOccluded(2);
        if (cb) {
            try { cb(r, cv::Mat()); } catch (const std::exception& e) { OLOG << e.what() << std::endl; }
        }
    }
}

bool Detector::IsEnabled() const
{
    std::lock_guard<std::mutex> lock(mtx_);
    return enabled_;
}

bool Detector::IsOccluded() const
{
    std::lock_guard<std::mutex> lock(mtx_);
    return occluded_;
}

int Detector::ProtoOccluded() const
{
    std::lock_guard<std::mutex> lock(mtx_);
    return proto_occluded_;
}

Detector::Status Detector::GetStatus() const
{
    std::lock_guard<std::mutex> lock(mtx_);
    Status s;
    s.enabled       = enabled_;
    s.occluded      = occluded_;
    s.reason        = last_reason_;
    s.metrics       = last_metrics_;
    s.last_check_ts = last_check_ms_;
    s.interval_sec  = interval_ms_ / 1000;
    return s;
}

/* ============================ 检测入口 ================================ */

void Detector::MaybeSubmit(const cv::Mat& bgr_frame)
{
    if (bgr_frame.empty()) return;

    int64_t interval = 0;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        if (!enabled_) return;                      //!< 已禁用
        if (running_) return;                       //!< 上一次检测还没跑完，跳过
        const int64_t now = Utils::MTs();
        if (next_check_ms_ == 0) {                  //!< 首次/重排：min(间隔,60s) 内做第一次
            next_check_ms_ = now + std::min(interval_ms_, 60 * 1000LL);
            return;
        }
        if (now < next_check_ms_) return;
        interval = interval_ms_;
        running_ = true;
    }

    RunAsync(bgr_frame.clone());
    (void)interval;
}

void Detector::RunAsync(cv::Mat frame)
{
    std::thread([this, f = std::move(frame)]() mutable {
        Result r;
        try {
            r = Detect(f);
        }
        catch (const std::exception& e) {
            OLOG << "detect exception: " << e.what() << std::endl;
            std::lock_guard<std::mutex> lock(mtx_);
            running_ = false;
            next_check_ms_ = Utils::MTs() + interval_ms_;
            return;
        }
        HandleResult(r, f);
    }).detach();
}

Result Detector::DetectNow(const cv::Mat& bgr_frame)
{
    Result r;
    try {
        r = Detect(bgr_frame);
    }
    catch (const std::exception& e) {
        OLOG << "detect(now) exception: " << e.what() << std::endl;
        return r;
    }
    HandleResult(r, bgr_frame);
    return r;
}

/* ============================ 结果处理（含复检确认） ================== */

void Detector::HandleResult(const Result& r, const cv::Mat& frame)
{
    OnResult    cb;
    bool        need_report = false;
    Result      report      = r;
    int         persist_occluded = 0;
    bool        need_persist     = false;

    {
        std::lock_guard<std::mutex> lock(mtx_);
        running_ = false;
        cb       = cb_;
        last_check_ms_ = Utils::Ts();   //!< 墙钟 ms，供 0x0230 查询展示
        last_reason_   = r.reason;
        last_metrics_  = r.metrics;

        const int64_t now = Utils::MTs();

        if (r.occluded) {
            if (!pending_confirm_) {
                //!< 首次疑似：5 分钟后复检，暂不上报，避免夜间/静止误判
                pending_confirm_ = true;
                next_check_ms_   = now + kRecheckMs;
                OLOG << "suspicious (" << r.reason << "), recheck in "
                     << kRecheckMs / 1000 << "s" << std::endl;
            }
            else {
                //!< 复检仍遮挡 → 确认
                pending_confirm_ = false;
                if (!occluded_) {
                    occluded_            = true;
                    need_report          = true;
                    report.just_occluded = true;   //!< 新发生遮挡：HTTP 推图
                }
                next_check_ms_ = now + interval_ms_;
                OLOG << "occluded confirmed: " << r.reason << std::endl;
            }
        }
        else {
            if (pending_confirm_) {
                pending_confirm_ = false;
                OLOG << "recheck normal, drop suspicious" << std::endl;
            }
            if (occluded_) {
                occluded_          = false;
                need_report        = true;
                report.just_cleared = true;   //!< 恢复正常：MQTT 上报解除
                OLOG << "occlusion cleared" << std::endl;
            }
            next_check_ms_ = now + interval_ms_;
        }

        report.occluded = occluded_;
        if (!pending_confirm_) {
            proto_occluded_  = occluded_ ? 1 : 2;
            persist_occluded = proto_occluded_;
            need_persist     = true;
        }
    }

    if (need_persist && Config::manager.GetOccluded() != persist_occluded)
        Config::manager.SetOccluded(persist_occluded);

    if (need_report && cb) {
        try {
            cb(report, frame);
        }
        catch (const std::exception& e) {
            OLOG << "callback exception: " << e.what() << std::endl;
        }
    }
}

/* ============================ 核心算法（纯 CPU） ======================= */

Result Detector::Detect(const cv::Mat& bgr_frame) const
{
    Result out;
    if (bgr_frame.empty()) {
        out.occluded = true;
        out.reason   = "too_dark";   //!< 取不到帧也按异常处理
        return out;
    }

    //! 灰度化 + 降采样：后面的统计都在 160x120 上进行，代价极低
    cv::Mat gray, small;
    if (bgr_frame.channels() == 3)
        cv::cvtColor(bgr_frame, gray, cv::COLOR_BGR2GRAY);
    else
        gray = bgr_frame;
    cv::resize(gray, small, cv::Size(kSmallW, kSmallH), 0, 0, cv::INTER_AREA);

    Metrics m;

    //! ① 亮度均值 / 标准差
    cv::Scalar mean_v, std_v;
    cv::meanStdDev(small, mean_v, std_v);
    m.mean   = mean_v[0];
    m.stddev = std_v[0];

    //! ② 拉普拉斯方差（清晰度）
    cv::Mat lap;
    cv::Scalar lap_mean, lap_std;
    cv::Laplacian(small, lap, CV_64F);
    cv::meanStdDev(lap, lap_mean, lap_std);
    m.laplacian_var = lap_std[0] * lap_std[0];

    //! ③ 灰度直方图熵
    {
        int          hist_size = 256;
        float        range[]   = {0, 256};
        const float* ranges[]  = {range};
        cv::Mat      hist;
        cv::calcHist(&small, 1, nullptr, cv::Mat(), hist, 1, &hist_size, ranges);
        const double total = static_cast<double>(small.rows * small.cols);
        double       ent   = 0.0;
        for (int i = 0; i < hist_size; ++i) {
            const double p = hist.at<float>(i) / total;
            if (p > 1e-9) ent -= p * std::log2(p);
        }
        m.entropy = ent;
    }

    //! ④ 边缘密度（Canny 非零占比）
    {
        cv::Mat edges;
        cv::Canny(small, edges, 50, 150);
        m.edge_ratio = static_cast<double>(cv::countNonZero(edges)) /
                       static_cast<double>(small.rows * small.cols);
    }

    out.metrics = m;

    //! 判定：任一条件成立即判遮挡（指标之间互为补充）
    Thresholds th;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        th = th_;
    }

    auto set = [&](const char* reason) {
        out.occluded = true;
        out.reason   = reason;
    };

    if (m.mean < th.dark_mean && m.stddev < th.low_texture_std)
        set("too_dark");                                   //!< 全黑：被完全盖住
    else if (m.mean > th.bright_mean && m.stddev < th.low_texture_std)
        set("overexposed");                                //!< 全白：强光直射
    else if (m.stddev < th.flat_stddev || m.entropy < th.flat_entropy ||
             m.edge_ratio < th.flat_edge_ratio)
        set("flat");                                       //!< 纯色/无纹理：被贴纸、布、手遮挡
    else if (m.laplacian_var < th.blur_lap_var)
        set("blurred");                                    //!< 模糊：半遮挡、被涂抹、失焦

    if (out.occluded) {
        OLOG << "occlusion detected: " << out.reason
             << " (mean=" << static_cast<int>(m.mean)
             << " std=" << static_cast<int>(m.stddev)
             << " lap=" << static_cast<int>(m.laplacian_var)
             << " ent=" << m.entropy << " edge=" << m.edge_ratio << ")" << std::endl;
    }
    else {
        OLOG << "normal (mean=" << static_cast<int>(m.mean)
             << " std=" << static_cast<int>(m.stddev)
             << " lap=" << static_cast<int>(m.laplacian_var)
             << " ent=" << m.entropy << " edge=" << m.edge_ratio << ")" << std::endl;
    }
    return out;
}

}  // namespace Occlusion
}  // namespace Rv1106
