# 部分遮挡判定条件与代码位置

> 适用范围：`feat/occlusion-partial-detection`
> 对应实现：`project/src/occlusion.hpp` / `project/src/occlusion.cpp`
> 行号以当前工作区代码为准；后续改动可能导致行号偏移。

## 1. 总体流程

```text
全图检测
  ├─ 命中 too_dark / overexposed / flat / blurred
  │    → 直接 occluded = true，不走局部遮挡逻辑
  │
  └─ 未命中
       → 8×6 = 48 块分块统计
       → 离群块检测（主）
       → 参考帧差异块检测（辅）
       → 任一命中则 partial = true
       → 整体光照变化则压制 partial
       → 连续两次 partial 才对外 occluded = true
```

代码位置：

- `project/src/occlusion.cpp:423-431`：全图级判定
- `project/src/occlusion.cpp:442-455`：分块统计、块中位数
- `project/src/occlusion.cpp:457-470`：离群块统计
- `project/src/occlusion.cpp:472-490`：参考帧差异统计
- `project/src/occlusion.cpp:492-506`：合并判定 `partial`
- `project/src/occlusion.cpp:288-337`：二级复检状态机

## 2. 分块方式

- 降采样画面：`160 × 120`
- 分块：`8 × 6 = 48` 块，每块 `20 × 20`
- 每块统计：
  - `mean`：块平均灰度
  - `stddev`：块内灰度标准差
  - `edge`：块内 Canny 边缘点占比

代码位置：

- `project/src/occlusion.cpp:22-29`：`kSmallW / kSmallH / kGridCols / kGridRows / kBlockW / kBlockH`
- `project/src/occlusion.cpp:47-65`：`ComputeBlockStats()`

## 3. 部分遮挡单帧判定条件

只有满足以下任一条件，才会把单帧结果置为 `reason = "partial"`、`occluded = true`。

### 3.1 条件 A：离群块占比达标（主判据）

```text
occluded_ratio >= partial_ratio_min
```

默认：

```cpp
partial_ratio_min = 0.15
```

也就是 48 块中至少约 7 块是离群块。

一个块成为离群块需要同时满足：

```text
|块 mean - 全图块 mean 中位数| > block_mean_diff
块 stddev < 全图块 stddev 中位数 × block_std_ratio
块 edge  < 全图块 edge 中位数  × block_edge_ratio
```

默认：

```cpp
block_mean_diff  = 40.0
block_std_ratio  = 0.30
block_edge_ratio = 0.30
```

含义：该块“颜色明显异于画面主体，并且纹理/边缘比周围更平”。

代码位置：

- 阈值定义：`project/src/occlusion.hpp:45-48`
- 中位数计算：`project/src/occlusion.cpp:453-455`
- 离群块逐块判断：`project/src/occlusion.cpp:458-467`
- 占比计算：`project/src/occlusion.cpp:468`

### 3.2 条件 B：参考帧差异块占比达标（辅助判据）

> 当前实现：有参考帧时优先使用“离群块 ∩ 差异块”作为局部遮挡证据；没有参考帧时使用 `static_partial_ratio_min` 控制固有离群块误报。

需要同时满足：

```text
参考帧有效：ref_valid == true
diff_ratio >= ref_diff_ratio_min
```

默认：

```cpp
ref_diff_ratio_min = 0.35
```

也就是 48 块中至少约 17 块与参考帧有明显差异。

每个差异块需要满足：

```text
当前块与参考帧对应块的平均绝对差 > ref_diff_mean
```

默认：

```cpp
ref_diff_mean = 50.0
```

代码位置：

- 阈值定义：`project/src/occlusion.hpp:49-50`
- 参考帧差分实现：`project/src/occlusion.cpp:75-111` `ComputeRefDiff()`
- 合并判定：`project/src/occlusion.cpp:492-497`

## 4. 整体光照变化抑制

即使条件 A 或条件 B 命中，如果满足整体光照变化，也会被压回 `normal`，不判为 `partial`：

```text
变亮块数 > 48 × 0.85
或
变暗块数 > 48 × 0.85
```

即超过 85% 的块同向变化时，认为是光照/亮度整体变化，不是局部遮挡。

代码位置：

- 实现：`project/src/occlusion.cpp:83-109`
- 抑制逻辑：`project/src/occlusion.cpp:499-501`

## 5. 二级复检：什么时候对外 `occluded = true`

单帧 `partial` 并不会立刻让设备对外状态变为 `occluded = true`。

当前状态机逻辑：

```text
第一次 partial
    → 置 pending_confirm = true
    → 等待 kRecheckMs 后复检
    → 不对外置 occluded = true

第二次仍 partial
    → 清除 pending_confirm
    → occluded = true
    → reason = "partial"
    → 上报/查询可见 occluded = 1

第二次 normal
    → 清除 pending_confirm
    → occluded 保持 false
```

代码位置：

- 首次疑似：`project/src/occlusion.cpp:304-311`
- 复检确认：`project/src/occlusion.cpp:312-324`
- 复检正常丢弃：`project/src/occlusion.cpp:326-336`

当前代码中复检等待时间常量：

```cpp
// project/src/occlusion.cpp:20
constexpr int64_t kRecheckMs = 5 * 1000LL;   // 当前实际为 5 秒
```

> 注意：该行上方注释仍写“5 分钟后复检”，与当前常量不一致；如需产品语义为 5 分钟，应把常量改回 `5 * 60 * 1000LL`。

## 6. 对外 `occluded = true` 的完整条件总结

```text
连续两次检测均判定为 partial，并且不是整体光照变化。
```

只有满足上述条件后，`Result.occluded = true`、`reason = "partial"`，状态查询中的 `occluded` 才会为 `1`。
