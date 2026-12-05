#ifndef __OCCLUSION_HPP__
#define __OCCLUSION_HPP__

#include <functional>
#include <mutex>
#include <string>

#include <opencv2/core/core.hpp>

namespace Rv1106 {
namespace Occlusion {

//! 单帧画面统计指标（全部由 CPU 计算，一小时内只跑一次，成本可忽略）
struct Metrics
{
    double mean          = 0;    //!< 灰度均值（0~255）
    double stddev        = 0;    //!< 灰度标准差（纹理丰富度）
    double laplacian_var = 0;    //!< 拉普拉斯方差（清晰度/模糊度）
    double entropy       = 0;    //!< 灰度直方图熵（0~8）
    double edge_ratio    = 0;    //!< Canny 边缘点占比
};

struct Result
{
    bool        occluded      = false;  //!< 是否判定为遮挡
    bool        just_occluded = false;  //!< 本次由未遮挡转为已确认遮挡（供 HTTP 推图）
    bool        just_cleared  = false;  //!< 本次由遮挡转为未遮挡（供 MQTT 上报）
    std::string reason        = "normal";  //!< normal / too_dark / overexposed / flat / blurred
    Metrics     metrics;
};

//! 判定阈值（可按现场光照微调；注释给出缺省含义）
struct Thresholds
{
    double dark_mean        = 25.0;    //!< 均值低于此且方差低 → 画面过暗（被盖住）
    double bright_mean      = 230.0;   //!< 均值高于此且方差低 → 过曝（强光直射）
    double flat_stddev      = 10.0;    //!< 标准差低于此 → 画面接近纯色
    double flat_entropy     = 2.0;     //!< 熵低于此 → 无纹理
    double flat_edge_ratio  = 0.004;   //!< 边缘占比低于此 → 无结构
    double blur_lap_var     = 20.0;    //!< 拉普拉斯方差低于此 → 模糊（半遮挡/涂抹）
    double low_texture_std  = 15.0;    //!< 配合过暗/过曝判定的方差上限
};

/**
 * 遮挡检测（纯 CPU，低频运行）
 *
 * 设计要点：
 *   - 主帧循环只做「到点则拷贝一帧丢给后台线程」，不做任何计算，不阻塞识别；
 *   - 默认每 3600s 检测一次（--occ-interval 可调，便于测试）；
 *   - 单次疑似时不立即上报，5 分钟后复检一次，连续两次才确认遮挡（防夜间/静止误报）；
 *   - 状态切换时上报：非遮挡→遮挡走 HTTP，遮挡→非遮挡走 MQTT 0x0710。
 */
class Detector
{
public:
    using OnResult = std::function<void(const Result&, const cv::Mat&)>;

    static Detector& Instance();

    //! 设置检测间隔（秒）；<=0 表示用默认值
    void SetInterval(int sec);
    //! 启用/禁用检测（禁用时不再取样，状态保留）
    void SetEnabled(bool en);
    //! 设置判定阈值
    void SetThresholds(const Thresholds& th);
    //! 注册结果回调（状态变化/持续遮挡时触发）
    void SetCallback(OnResult cb);
    //! 是否已启用
    bool IsEnabled() const;
    //! 当前是否处于遮挡状态（供其他模块查询）
    bool IsOccluded() const;
    //! 0x0100/0x0200 用：1 遮挡 / 2 未遮挡；启动及尚未确认前默认为 1
    int ProtoOccluded() const;

    //! 最近一次检测的完整状态（供 0x0230 查询）
    struct Status
    {
        bool        enabled       = false;
        bool        occluded      = false;
        std::string reason        = "normal";
        Metrics     metrics;
        int64_t     last_check_ts = 0;  //!< 最近一次检测的墙钟时间(ms)，0=尚未检测
        int64_t     interval_sec  = 0;
    };
    Status GetStatus() const;

    //! 主帧循环每帧调用：内部按间隔决定是否取样（拷贝 + 后台线程检测）
    void MaybeSubmit(const cv::Mat& bgr_frame);

    //! 立即做一次检测（测试/手动触发用，同步返回）
    Result DetectNow(const cv::Mat& bgr_frame);

    //! 纯算法：对单帧计算指标并判定（便于离线测试与调参）
    Result Detect(const cv::Mat& bgr_frame) const;

private:
    Detector() = default;

    void RunAsync(cv::Mat frame);
    void HandleResult(const Result& r, const cv::Mat& frame);

    mutable std::mutex mtx_;
    Thresholds         th_;
    OnResult           cb_;
    int64_t            interval_ms_ = 60 * 60 * 1000LL;  //!< 默认 1 小时
    int64_t            next_check_ms_ = 0;            //!< 下次检测时刻（monotonic ms）
    int64_t            last_check_ms_ = 0;            //!< 最近一次检测时刻（墙钟 ms）
    bool               pending_confirm_ = false;      //!< 首次疑似，等待复检
    bool               occluded_ = false;             //!< 已确认的遮挡状态
    int                proto_occluded_ = 1;           //!< 1 遮挡 / 2 未遮挡，启动默认 1
    bool               enabled_  = true;              //!< 是否启用（0x0229 控制）
    std::string        last_reason_ = "normal";
    Metrics            last_metrics_;
    bool               running_  = false;             //!< 后台检测进行中
};

}  // namespace Occlusion
}  // namespace Rv1106

#endif  // __OCCLUSION_HPP__
