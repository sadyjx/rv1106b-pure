## 产品概述

在现有摄像头遮挡检测功能基础上，修复"不完全遮挡检测不到"的问题：当前算法对整幅画面做全局统计，局部遮挡（如画面中出现一条竖直蓝色半透明条带、贴纸、局部被物体挡住）时，未遮挡区域把全局指标稀释，任何固定全局阈值都无法触发。

## 核心需求

1. 让局部遮挡（遮挡面积占画面一部分）也能被检测到，且比现在更容易触发。
2. 采用已确认思路：分块统计 + 离群检测（主），参考帧逐块差分（辅），遮挡面积占比判定。
3. 保持既有行为不变：纯 CPU 实现、默认 1 小时检测一次、二级复检状态机（首次疑似不上报、复检确认才上报）、0x0229/0x0230/0x0710 接口语义不变。
4. 防误报要求：夜间/低照度静止场景、人员经过、整体光照变化不得误判为遮挡。
5. 新上报字段需向后兼容（云端未适配时可忽略未知字段）。

## 技术栈

- 设备端 C++17 + OpenCV（core/imgproc），沿用现有 `project/src/occlusion.{hpp,cpp}`
- 不使用 NPU/NPU 模型（NPU 已被 yolov5 占用 75%）；不新增线程，检测仍在现有后台线程执行
- 构建：CMake（已含 occlusion.cpp），交叉编译后 POST_BUILD 自动推送设备

## 实现方案

### 1. 根因

`Detect()`（occlusion.cpp 约 240-290 行）当前流程：灰度 → resize 160×120 → 全图 meanStdDev / 全图 Laplacian / 全图直方图熵 / 全图 Canny 边缘 → 与固定阈值比较（too_dark / overexposed / flat / blurred）。
局部遮挡时全图指标仍落在正常区间（实测基线 mean≈128-141、std≈46-51、ent≈7.3、edge≈0.043），故判定恒为 normal。

### 2. 改造后的判定流程

```mermaid
flowchart TD
    A[当前帧 BGR] --> B[灰度 + resize 160x120]
    B --> C[全图统计: mean/std/lap/entropy/edge]
    C --> D{全图级遮挡判定\n过暗/过曝/纯色/模糊}
    D -->|命中| Z1[reason=too_dark/overexposed/flat/blurred]
    D -->|未命中| E[切分 8x6=48 块, 每块 20x20]
    E --> F[逐块统计 mean/std/edge\n并求全图块中位数]
    F --> G[离群块: 块mean与中位数差>阈值\n且 块std<中位数std×系数\n且 块edge显著低]
    G --> H[参考帧逐块平均绝对差\n差异块统计]
    H --> I{离群/差异块占比 >= partial_ratio_min}
    I -->|是| Z2[reason=partial]
    I -->|否| Z3[normal]
    Z3 --> J[判定正常: 参考帧按 alpha 缓慢融合更新]
```

### 3. 关键设计点

- **分块**：160×120 切 8×6=48 块（每块 20×20），逐块算 mean / std / edge（Canny 可复用整图边缘图按块统计非零比例，避免 48 次 Canny）。
- **离群判定（主）**：以全图块指标**中位数**为基准（抗离群干扰），被遮挡块特征为"又平又异色"：
- `|块mean − 全图mean中位数| > block_mean_diff`（默认 40）
- `块std < 全图std中位数 × block_std_ratio`（默认 0.30）
- `块edge < 全图edge中位数 × block_edge_ratio`（默认 0.30，可选条件）
- **参考帧差分（辅）**：维护 160×120 灰度参考帧（约 19KB，内存可承受）：
- 逐块平均绝对差 > `ref_diff_mean`（默认 45）计为差异块
- 差异块占比 ≥ `ref_diff_ratio_min`（默认 0.15）判疑似
- 参考帧仅在"判定正常"时更新：`ref = α×cur + (1−α)×ref`，α 默认 0.10（昼夜过渡可自适应跟上）
- **整体光照变化识别**：若所有块差异同向且占比极高（>0.85），视为光照变化 → 直接刷新参考帧，不判遮挡
- **面积占比阈值**：`partial_ratio_min`（默认 0.12，即约 6/48 块）→ 触发疑似；保留现有 5 分钟复检确认后才上报。
- **判定顺序**：全图级判定（现有四条）保持优先且不变；未命中才走局部判定，避免改动已验证行为。
- **人员经过误报缓解**：移动目标块内 std/edge 较高，不满足"平坦离群"；即使进入疑似，5 分钟复检时目标通常已离开（沿用现有 `pending_confirm_` 机制自动丢弃）。

### 4. 数据结构变更（向后兼容）

- `Metrics` 增加：`occluded_ratio`（离群块占比）、`diff_ratio`（参考帧差异块占比）、`changed_blocks`、`ref_valid`
- `Thresholds` 增加：`block_mean_diff`、`block_std_ratio`、`block_edge_ratio`、`partial_ratio_min`、`ref_diff_mean`、`ref_diff_ratio_min`、`ref_update_alpha`
- `Result.reason` 增加枚举值 `partial`
- `Detector` 增加私有成员：参考帧 `cv::Mat ref_gray_`、参考帧有效标志、参考帧更新接口（在 `HandleResult()` 判定正常分支调用）
- 上报结构：`_0710_OcclusionReport` 与 `_0230_QueryOcclusionStatusRsp` 增加 `occluded_ratio` / `diff_ratio` 字段（带默认值，旧云端解析时忽略未知字段，不影响兼容）

### 5. 性能与资源

- 48 块统计在 160×120 上进行，单次增量成本 < 1ms；检测频率 1 小时一次，对识别帧率无影响
- 参考帧内存约 19KB；设备空闲内存约 19MB，可承受
- 不新增线程、不新增 VI 通道、不占用 NPU

### 6. 实施注意事项

- 检测耗时与误报都需要现场可调：所有新阈值集中在 `Thresholds` 结构，日志打印 `ratio/blocks/mean_med/std_med`，便于按现场画面微调
- 保持 `MaybeSubmit` 零开销特性（每帧仅做时间判断），分块计算只在到点的后台线程内执行
- 参考帧需在 `SetEnabled(false)` / 重置时失效清理，避免禁用期间画面变化后首检误判

## 目录结构

```
project/src/
├── occlusion.hpp   # [MODIFY] Metrics/Thresholds/Result 扩展字段；Detector 增参考帧成员与更新接口
├── occlusion.cpp   # [MODIFY] Detect() 改为分块统计+离群+参考帧差分；HandleResult 正常时更新参考帧
├── msg_proto.hpp   # [MODIFY] _0710_OcclusionReport / _0230_QueryOcclusionStatusRsp 增 occluded_ratio、diff_ratio
└── (msg_traits/msg_method/mqtt/main 无需改动，接口语义保持不变)
msg_test/
└── OCCLUSION_TEST_MANUAL.md   # [MODIFY] 补充局部遮挡测试方法、新增阈值说明与调参步骤
```

## 关键代码结构（接口级）

```cpp
// occlusion.hpp
struct Metrics {
    double mean = 0, stddev = 0, laplacian_var = 0, entropy = 0, edge_ratio = 0;
    double occluded_ratio = 0;   // 离群块占比（局部遮挡）
    double diff_ratio     = 0;   // 参考帧差异块占比
    int    changed_blocks = 0;
    bool   ref_valid      = false;
};

struct Thresholds {
    // 既有全图级阈值保持不变
    double dark_mean = 25.0, bright_mean = 230.0, flat_stddev = 10.0;
    double flat_entropy = 2.0, flat_edge_ratio = 0.004, blur_lap_var = 20.0, low_texture_std = 15.0;
    // 新增局部遮挡阈值
    double block_mean_diff     = 40.0;   // 块均值与全图中位数之差
    double block_std_ratio     = 0.30;   // 块std / 全图std中位数 上限
    double block_edge_ratio    = 0.30;   // 块edge / 全图edge中位数 上限
    double partial_ratio_min   = 0.12;   // 离群块占比阈值
    double ref_diff_mean       = 45.0;   // 参考帧逐块平均绝对差阈值
    double ref_diff_ratio_min  = 0.15;   // 差异块占比阈值
    double ref_update_alpha    = 0.10;   // 参考帧融合系数
};

// Detect 内部职责划分（均为 Detector 私有/内部实现）
//   ComputeBlockStats(small_gray) -> std::vector<BlockStat>   // 48 块 mean/std/edge
//   DetectOutlierBlocks(stats, th) -> occluded_ratio          // 离群块占比
//   DetectRefDiffBlocks(small_gray, th) -> diff_ratio         // 参考帧差异块占比
//   void UpdateReference(small_gray, alpha)                   // 仅判定正常时调用
```

## 验证方式

1. 交叉编译后部署（POST_BUILD 自动推送），用 `--occ-interval=15` 或 0x0229 设 15s 间隔加速观察。
2. 三场景实测：正常画面（应 normal）、完全遮挡（应 too_dark/flat）、**部分遮挡**（贴纸/物体挡住约 1/4 画面，应 partial）。
3. 部分遮挡需走完整链路：`suspicious` → 复检确认 → `occluded confirmed: partial` → 0x0710 上报 `occluded:1, reason:"partial"`，0x0230 查询可见 `occluded_ratio`。
4. 误报检查：夜间/低照度、人员短暂经过、开关灯导致的整体亮度变化，均不应产生 confirmed 上报。
5. 依据日志中的 ratio/中位数指标现场微调阈值，并更新手册阈值表。