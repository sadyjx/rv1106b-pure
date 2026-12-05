#!/usr/bin/env python3
"""遮挡检测离线探针：对误判/可疑图像复现 Detect() 的指标与判定。

用法:
  python3 tools/occlusion_probe.py photo.jpg
  python3 tools/occlusion_probe.py wall.jpg --ref-lap 420 --ref-mean 140 --ref-std 45
  python3 tools/occlusion_probe.py rtsp_shot.jpg --mask-osd
  python3 tools/occlusion_probe.py good.jpg bad.jpg --chain
  python3 tools/occlusion_probe.py *.png --json

依赖: python3-opencv / opencv-python, numpy
逻辑需与 project/src/occlusion.{hpp,cpp} 保持同步。

说明:
  - 设备端 MaybeSubmit 用的是打 OSD 之前的原始 bgr；RTSP/预览截图带 fps/时间/InOut。
  - 每次检测会覆盖写入设备 /tmp/occ_last_frame.jpg（无 OSD），可用:
      adb pull /tmp/occ_last_frame.jpg
  - 对带字截图请加 --mask-osd，近似对齐设备口径。
"""

from __future__ import annotations

import argparse
import json
import math
import sys
from dataclasses import asdict, dataclass, field
from pathlib import Path
from typing import List, Optional, Tuple

import cv2
import numpy as np

K_SMALL_W = 160
K_SMALL_H = 120
K_GRID_COLS = 8
K_GRID_ROWS = 6
K_GRID_COUNT = K_GRID_COLS * K_GRID_ROWS
K_BLOCK_W = K_SMALL_W // K_GRID_COLS
K_BLOCK_H = K_SMALL_H // K_GRID_ROWS


@dataclass
class Thresholds:
    dark_mean: float = 25.0
    bright_mean: float = 230.0
    flat_stddev: float = 10.0
    flat_entropy: float = 2.0
    flat_edge_ratio: float = 0.004
    blur_lap_var: float = 5.0
    low_texture_std: float = 15.0
    blur_ratio: float = 0.45
    lap_min_for_blur: float = 80.0
    baseline_alpha: float = 0.20
    baseline_stable_n: int = 1
    scene_mean_diff: float = 35.0
    scene_std_diff: float = 12.0
    cover_block_std_med: float = 8.0
    cover_lap_max: float = 150.0
    cover_edge_max: float = 0.03
    cover_diff_mean: float = 18.0
    cover_diff_ratio_min: float = 0.15
    cover_entropy_tier: float = 5.10
    cover_diff_ratio_ent: float = 0.38
    cover_ref_drift_min: float = 0.08
    cover_diff_blocks_min: int = 10
    cover_mad_mean_min: float = 20.0
    cover_mad_cv_min: float = 0.40
    cover_entropy_max: float = 6.02
    cover_scene_diff_ratio: float = 0.55
    cover_scene_mad_cv: float = 0.38
    cover_light_mad_cv: float = 0.30
    block_mean_diff: float = 40.0
    block_std_ratio: float = 0.30
    block_edge_ratio: float = 0.30
    partial_ratio_min: float = 0.15
    static_partial_ratio_min: float = 0.25
    ref_diff_mean: float = 50.0
    ref_diff_ratio_min: float = 0.35
    ref_update_alpha: float = 0.15


@dataclass
class Metrics:
    mean: float = 0.0
    stddev: float = 0.0
    laplacian_var: float = 0.0
    entropy: float = 0.0
    edge_ratio: float = 0.0
    occluded_ratio: float = 0.0
    diff_ratio: float = 0.0
    changed_blocks: int = 0
    ref_valid: bool = False
    baseline_valid: bool = False
    ref_lap: float = 0.0
    lap_ratio: float = 0.0
    # 探针额外字段
    mean_med: float = 0.0
    std_med: float = 0.0
    edge_med: float = 0.0
    outlier_count: int = 0
    confirmed_blocks: int = 0
    confirmed_ratio: float = 0.0
    light_change: bool = False
    scene_change: bool = False


@dataclass
class ProbeResult:
    path: str
    occluded: bool
    reason: str
    metrics: Metrics
    thresholds_hit: List[str] = field(default_factory=list)


@dataclass
class BaselineState:
    valid: bool = False
    lap: float = 0.0
    mean: float = 0.0
    std: float = 0.0
    edge: float = 0.0
    stable_count: int = 0
    ref_gray: Optional[np.ndarray] = None
    cover_peek_armed: bool = False


def median(vals: List[float]) -> float:
    if not vals:
        return 0.0
    s = sorted(vals)
    n = len(s)
    if n % 2 == 0:
        return (s[n // 2 - 1] + s[n // 2]) / 2.0
    return s[n // 2]


def compute_block_stats(small: np.ndarray, edges: np.ndarray) -> List[Tuple[float, float, float]]:
    stats = []
    block_pixels = float(K_BLOCK_W * K_BLOCK_H)
    for r in range(K_GRID_ROWS):
        for c in range(K_GRID_COLS):
            y0, x0 = r * K_BLOCK_H, c * K_BLOCK_W
            roi = small[y0 : y0 + K_BLOCK_H, x0 : x0 + K_BLOCK_W]
            eroi = edges[y0 : y0 + K_BLOCK_H, x0 : x0 + K_BLOCK_W]
            mean, std = cv2.meanStdDev(roi)
            edge = float(cv2.countNonZero(eroi)) / block_pixels
            stats.append((float(mean[0][0]), float(std[0][0]), edge))
    return stats


def compute_ref_diff(
    small: np.ndarray, ref: np.ndarray, diff_mean_threshold: float
) -> Tuple[float, int, bool, List[int], float, float]:
    changed_mask = [0] * K_GRID_COUNT
    changed = brighter = darker = 0
    mads: List[float] = []
    for r in range(K_GRID_ROWS):
        for c in range(K_GRID_COLS):
            idx = r * K_GRID_COLS + c
            y0, x0 = r * K_BLOCK_H, c * K_BLOCK_W
            cur = small[y0 : y0 + K_BLOCK_H, x0 : x0 + K_BLOCK_W]
            ref_roi = ref[y0 : y0 + K_BLOCK_H, x0 : x0 + K_BLOCK_W]
            mad = float(cv2.mean(cv2.absdiff(cur, ref_roi))[0])
            mads.append(mad)
            if mad > diff_mean_threshold:
                changed += 1
                changed_mask[idx] = 1
            cur_mean = float(cv2.mean(cur)[0])
            ref_mean = float(cv2.mean(ref_roi)[0])
            if cur_mean - ref_mean > 0.5:
                brighter += 1
            elif cur_mean - ref_mean < -0.5:
                darker += 1
    diff_ratio = changed / float(K_GRID_COUNT)
    majority = max(brighter, darker)
    minority = min(brighter, darker)
    light_change = majority > K_GRID_COUNT * 0.85 and minority <= K_GRID_COUNT * 0.05
    mad_mean = float(np.mean(mads)) if mads else 0.0
    mad_std = float(np.std(mads)) if mads else 0.0
    return diff_ratio, changed, light_change, changed_mask, mad_mean, mad_std


def mask_osd(bgr: np.ndarray) -> np.ndarray:
    """屏蔽 RTSP/预览叠加的 fps、时间、In/Out 文字区域（与 main.cc putText 位置对齐）。

    设备端遮挡检测用的是打字前的 bgr，截图若来自预览则会带 OSD，需用本函数对齐设备口径。
    坐标按 720x480 设计，其它分辨率按比例缩放。
    """
    out = bgr.copy()
    h, w = out.shape[:2]
    sx = w / 720.0
    sy = h / 480.0
    mask = np.zeros((h, w), dtype=np.uint8)

    def mark(x0: float, y0: float, x1: float, y1: float) -> None:
        xa, ya = int(x0 * sx), int(y0 * sy)
        xb, yb = int(x1 * sx), int(y1 * sy)
        xa, ya = max(0, xa), max(0, ya)
        xb, yb = min(w, xb), min(h, yb)
        if xb > xa and yb > ya:
            mask[ya:yb, xa:xb] = 255

    # fps @ (40,40), time @ (40,80)
    mark(20, 5, 420, 110)
    # In @ (10,400), Out @ (10,450)
    mark(0, 370, 200, 480)

    if cv2.countNonZero(mask) == 0:
        return out
    return cv2.inpaint(out, mask, 3, cv2.INPAINT_TELEA)


def analyze_frame(
    bgr: np.ndarray,
    th: Thresholds,
    baseline: BaselineState,
    update_state: bool = False,
) -> ProbeResult:
    if bgr is None or bgr.size == 0:
        m = Metrics()
        return ProbeResult(path="", occluded=True, reason="too_dark", metrics=m, thresholds_hit=["empty"])

    if bgr.ndim == 2:
        gray = bgr
    elif bgr.shape[2] == 4:
        gray = cv2.cvtColor(bgr, cv2.COLOR_BGRA2GRAY)
    else:
        gray = cv2.cvtColor(bgr, cv2.COLOR_BGR2GRAY)

    small = cv2.resize(gray, (K_SMALL_W, K_SMALL_H), interpolation=cv2.INTER_AREA)

    mean, std = cv2.meanStdDev(small)
    m = Metrics()
    m.mean = float(mean[0][0])
    m.stddev = float(std[0][0])

    lap = cv2.Laplacian(small, cv2.CV_64F)
    _, lap_std = cv2.meanStdDev(lap)
    m.laplacian_var = float(lap_std[0][0] ** 2)

    hist = cv2.calcHist([small], [0], None, [256], [0, 256]).flatten()
    total = float(small.shape[0] * small.shape[1])
    ent = 0.0
    for p in hist / total:
        if p > 1e-9:
            ent -= p * math.log2(p)
    m.entropy = ent

    edges = cv2.Canny(small, 50, 150)
    m.edge_ratio = float(cv2.countNonZero(edges)) / total

    m.baseline_valid = baseline.valid
    m.ref_lap = baseline.lap
    m.ref_valid = baseline.ref_gray is not None
    if baseline.valid and baseline.lap > 1e-6:
        m.lap_ratio = m.laplacian_var / baseline.lap

    hits: List[str] = []
    occluded = False
    reason = "normal"
    scene_change = False

    def set_reason(r: str, hit: str) -> None:
        nonlocal occluded, reason
        occluded = True
        reason = r
        hits.append(hit)

    if m.mean < th.dark_mean and m.stddev < th.low_texture_std:
        set_reason("too_dark", f"mean<{th.dark_mean} & std<{th.low_texture_std}")
    elif m.mean > th.bright_mean and m.stddev < th.low_texture_std:
        set_reason("overexposed", f"mean>{th.bright_mean} & std<{th.low_texture_std}")
    elif m.stddev < th.flat_stddev or m.entropy < th.flat_entropy:
        parts = []
        if m.stddev < th.flat_stddev:
            parts.append(f"std<{th.flat_stddev}")
        if m.entropy < th.flat_entropy:
            parts.append(f"ent<{th.flat_entropy}")
        set_reason("flat", " | ".join(parts))
    elif (not baseline.valid) and m.laplacian_var < th.blur_lap_var:
        set_reason("blurred", f"no_baseline & lap<{th.blur_lap_var}")

    stats = compute_block_stats(small, edges)
    block_means = [s[0] for s in stats]
    block_stds = [s[1] for s in stats]
    block_edges = [s[2] for s in stats]
    mean_med = median(block_means)
    std_med = median(block_stds)
    edge_med = median(block_edges)
    m.mean_med = mean_med
    m.std_med = std_med
    m.edge_med = edge_med

    # 相对模糊（在 std_med 之后）：当前空画面只重置基线，不判 blurred
    if (not occluded) and baseline.valid and baseline.lap >= th.lap_min_for_blur:
        ratio = m.laplacian_var / baseline.lap if baseline.lap > 1e-6 else 1.0
        m.lap_ratio = ratio
        if ratio < th.blur_ratio:
            mean_shift = abs(m.mean - baseline.mean) > th.scene_mean_diff
            std_shift = abs(m.stddev - baseline.std) > th.scene_std_diff
            cur_blank = (
                std_med < th.cover_block_std_med
                and m.edge_ratio < th.cover_edge_max
                and m.laplacian_var < th.cover_lap_max
            )
            if cur_blank:
                hits.append(
                    f"lap_ratio<{th.blur_ratio} but blank_skip_blur "
                    f"(std_med={std_med:.1f}, keep baseline)"
                )
            elif mean_shift or std_shift:
                scene_change = True
                hits.append(
                    f"lap_ratio<{th.blur_ratio} but scene_change "
                    f"(mean_d={abs(m.mean - baseline.mean):.1f} std_d={abs(m.stddev - baseline.std):.1f})"
                )
            else:
                set_reason(
                    "blurred",
                    f"lap_ratio={ratio:.3f}<{th.blur_ratio} (ref_lap={baseline.lap:.1f}>={th.lap_min_for_blur})",
                )

    outlier_mask = [0] * K_GRID_COUNT
    outlier_count = 0
    for i, (bm, bs, be) in enumerate(stats):
        color_outlier = abs(bm - mean_med) > th.block_mean_diff
        flat_block = std_med <= 1e-6 or bs < std_med * th.block_std_ratio
        low_edge = edge_med <= 1e-6 or be < edge_med * th.block_edge_ratio
        if color_outlier and flat_block and low_edge:
            outlier_count += 1
            outlier_mask[i] = 1
    m.outlier_count = outlier_count
    m.occluded_ratio = outlier_count / float(K_GRID_COUNT)

    light_change = False
    confirmed_blocks = 0
    confirmed_ratio = 0.0
    if baseline.ref_gray is not None:
        diff_ratio, changed, light_change, changed_mask, _, _ = compute_ref_diff(
            small, baseline.ref_gray, th.ref_diff_mean
        )
        m.diff_ratio = diff_ratio
        m.changed_blocks = changed
        m.light_change = light_change
        for i in range(K_GRID_COUNT):
            if outlier_mask[i] and changed_mask[i]:
                confirmed_blocks += 1
        confirmed_ratio = confirmed_blocks / float(K_GRID_COUNT)
        m.confirmed_blocks = confirmed_blocks
        m.confirmed_ratio = confirmed_ratio

    partial = False
    if baseline.ref_gray is None:
        partial = m.occluded_ratio >= th.static_partial_ratio_min
    else:
        partial = (
            confirmed_ratio >= th.partial_ratio_min
            or m.occluded_ratio >= th.static_partial_ratio_min
            or (m.diff_ratio >= th.ref_diff_ratio_min and m.occluded_ratio >= 0.10)
        )
    if light_change:
        partial = False

    if partial and reason not in ("too_dark", "overexposed"):
        occluded = True
        reason = "partial"
        hits.append(
            f"partial occ_ratio={m.occluded_ratio:.3f} confirmed={confirmed_ratio:.3f} "
            f"diff_ratio={m.diff_ratio:.3f}"
        )

    cover_hit = False
    skip_ref_update = False
    ref_drift = False

    # 近距全幅遮挡：局部极平 + 相对参考帧变化
    if (not occluded) and baseline.ref_gray is not None:
        texture_poor = (
            std_med < th.cover_block_std_med
            and m.laplacian_var < th.cover_lap_max
        )
        if texture_poor:
            c_diff, c_changed, c_light, _, mad_mean, mad_std = compute_ref_diff(
                small, baseline.ref_gray, th.cover_diff_mean
            )
            mad_cv = (mad_std / mad_mean) if mad_mean > 1e-6 else 0.0
            uniform_light = c_light and mad_cv < th.cover_light_mad_cv
            if uniform_light:
                light_change = True
                m.light_change = True
            if c_diff >= th.cover_ref_drift_min and c_diff < th.cover_diff_ratio_min:
                ref_drift = True
            diff_min = (
                th.cover_diff_ratio_ent
                if m.entropy >= th.cover_entropy_tier
                else th.cover_diff_ratio_min
            )
            cover_diff_strong = (
                c_diff >= diff_min
                and c_changed >= th.cover_diff_blocks_min
                and mad_mean >= th.cover_mad_mean_min
            )
            if cover_diff_strong and c_diff >= th.cover_scene_diff_ratio and mad_cv < th.cover_scene_mad_cv:
                scene_change = True
                baseline.cover_peek_armed = False
                hits.append(
                    f"cover_scene_change diff={c_diff:.3f} mad_cv={mad_cv:.2f}<{th.cover_scene_mad_cv}"
                )
            elif (
                (not uniform_light)
                and cover_diff_strong
                and m.entropy < th.cover_entropy_max
                and mad_cv >= th.cover_mad_cv_min
            ):
                m.diff_ratio = c_diff
                m.changed_blocks = c_changed
                cover_hit = True
                if not baseline.cover_peek_armed:
                    baseline.cover_peek_armed = True
                    skip_ref_update = True
                    hits.append(f"cover_peek armed diff={c_diff:.3f}")
                else:
                    baseline.cover_peek_armed = False
                    occluded = True
                    reason = "flat"
                    hits.append(
                        f"cover_flat diff={c_diff:.3f} blocks={c_changed} ent={m.entropy:.3f} "
                        f"mad_cv={mad_cv:.2f}>={th.cover_mad_cv_min}"
                    )
            else:
                baseline.cover_peek_armed = False
        else:
            baseline.cover_peek_armed = False
    elif not occluded:
        baseline.cover_peek_armed = False

    m.scene_change = scene_change

    if update_state and not occluded:
        if not cover_hit:
            baseline.cover_peek_armed = False
        force_reset = light_change or scene_change or ref_drift or (not baseline.valid)
        if not skip_ref_update:
            if force_reset or baseline.ref_gray is None:
                baseline.ref_gray = small.copy()
            else:
                a = th.ref_update_alpha
                baseline.ref_gray = cv2.addWeighted(small, a, baseline.ref_gray, 1.0 - a, 0.0)

            if force_reset or not baseline.valid:
                baseline.valid = True
                baseline.lap = m.laplacian_var
                baseline.mean = m.mean
                baseline.std = m.stddev
                baseline.edge = m.edge_ratio
                baseline.stable_count = 1
            else:
                baseline.stable_count += 1
                if baseline.stable_count >= th.baseline_stable_n:
                    a = th.baseline_alpha
                    baseline.lap = a * m.laplacian_var + (1.0 - a) * baseline.lap
                    baseline.mean = a * m.mean + (1.0 - a) * baseline.mean
                    baseline.std = a * m.stddev + (1.0 - a) * baseline.std
                    baseline.edge = a * m.edge_ratio + (1.0 - a) * baseline.edge

        m.baseline_valid = baseline.valid
        m.ref_lap = baseline.lap
        m.ref_valid = baseline.ref_gray is not None
        if baseline.valid and baseline.lap > 1e-6:
            m.lap_ratio = m.laplacian_var / baseline.lap

    return ProbeResult(path="", occluded=occluded, reason=reason, metrics=m, thresholds_hit=hits)


def format_text(res: ProbeResult) -> str:
    m = res.metrics
    lines = [
        f"=== [Occlusion Probe] {res.path} ===",
        f"result     : {'OCCLUDED' if res.occluded else 'normal'}  reason={res.reason}",
        f"mean       : {m.mean:.2f}",
        f"stddev     : {m.stddev:.2f}",
        f"laplacian  : {m.laplacian_var:.2f}",
        f"entropy    : {m.entropy:.4f}",
        f"edge_ratio : {m.edge_ratio:.6f}",
        f"baseline   : valid={int(m.baseline_valid)}  ref_lap={m.ref_lap:.2f}  lap_ratio={m.lap_ratio:.4f}",
        f"ref_gray   : valid={int(m.ref_valid)}  diff_ratio={m.diff_ratio:.4f}  changed={m.changed_blocks}",
        f"partial    : occ_ratio={m.occluded_ratio:.4f} ({m.outlier_count}/{K_GRID_COUNT})"
        f"  confirmed={m.confirmed_blocks}/{m.confirmed_ratio:.4f}",
        f"medians    : mean_med={m.mean_med:.1f}  std_med={m.std_med:.1f}  edge_med={m.edge_med:.6f}",
        f"flags      : light_change={int(m.light_change)}  scene_change={int(m.scene_change)}",
    ]
    if res.thresholds_hit:
        lines.append("hits       : " + "; ".join(res.thresholds_hit))
    else:
        lines.append("hits       : (none)")
    return "\n".join(lines)


def parse_args() -> argparse.Namespace:
    p = argparse.ArgumentParser(description="离线复现遮挡检测指标与判定")
    p.add_argument("images", nargs="+", help="输入图像路径（误判样本）")
    p.add_argument("--json", action="store_true", help="以 JSON 输出")
    p.add_argument(
        "--chain",
        action="store_true",
        help="按顺序处理多图并更新基线/参考帧（模拟设备连续检测）",
    )
    p.add_argument("--ref-lap", type=float, default=None, help="预设 lap 基线")
    p.add_argument("--ref-mean", type=float, default=None, help="预设 mean 基线")
    p.add_argument("--ref-std", type=float, default=None, help="预设 std 基线")
    p.add_argument("--ref-edge", type=float, default=None, help="预设 edge 基线")
    p.add_argument("--ref-image", type=str, default=None, help="用该图初始化基线与灰度参考帧")
    p.add_argument("--blur-ratio", type=float, default=None)
    p.add_argument("--lap-min-for-blur", type=float, default=None)
    p.add_argument(
        "--mask-osd",
        action="store_true",
        help="屏蔽预览叠加的 fps/时间/In/Out（截图来自 RTSP 时建议开启；设备端检测本身无 OSD）",
    )
    p.add_argument(
        "--save-masked",
        type=str,
        default=None,
        help="将 --mask-osd 后的图另存（便于目视确认屏蔽区域）",
    )
    return p.parse_args()


def main() -> int:
    args = parse_args()
    th = Thresholds()
    if args.blur_ratio is not None:
        th.blur_ratio = args.blur_ratio
    if args.lap_min_for_blur is not None:
        th.lap_min_for_blur = args.lap_min_for_blur

    baseline = BaselineState()
    if args.ref_image:
        ref_bgr = cv2.imread(args.ref_image, cv2.IMREAD_COLOR)
        if ref_bgr is None:
            print(f"failed to read --ref-image: {args.ref_image}", file=sys.stderr)
            return 1
        analyze_frame(ref_bgr, th, baseline, update_state=True)
        print(f"[init] baseline from {args.ref_image}: "
              f"lap={baseline.lap:.1f} mean={baseline.mean:.1f} std={baseline.std:.1f}",
              file=sys.stderr)

    if args.ref_lap is not None:
        baseline.valid = True
        baseline.lap = args.ref_lap
        baseline.mean = args.ref_mean if args.ref_mean is not None else baseline.mean
        baseline.std = args.ref_std if args.ref_std is not None else baseline.std
        baseline.edge = args.ref_edge if args.ref_edge is not None else baseline.edge
        baseline.stable_count = max(1, baseline.stable_count)

    results = []
    # 多图默认按设备连续检测更新基线；单图默认只判定不改基线（方便对照 --ref-lap）
    update = bool(args.chain) or len(args.images) > 1

    for path in args.images:
        img = cv2.imread(path, cv2.IMREAD_UNCHANGED)
        if img is None:
            print(f"failed to read: {path}", file=sys.stderr)
            continue
        if args.mask_osd:
            img = mask_osd(img)
            if args.save_masked:
                cv2.imwrite(args.save_masked, img)
        res = analyze_frame(img, th, baseline, update_state=update)
        res.path = str(path)
        results.append(res)

    if not results:
        return 1

    if args.json:
        payload = []
        for r in results:
            payload.append(
                {
                    "path": r.path,
                    "occluded": r.occluded,
                    "reason": r.reason,
                    "metrics": asdict(r.metrics),
                    "thresholds_hit": r.thresholds_hit,
                }
            )
        print(json.dumps(payload if len(payload) > 1 else payload[0], indent=2, ensure_ascii=False))
    else:
        for r in results:
            print(format_text(r))
            print()
    return 0


if __name__ == "__main__":
    sys.exit(main())
