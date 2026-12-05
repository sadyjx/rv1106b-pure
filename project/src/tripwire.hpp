#ifndef __TRIPWIRE_HPP__
#define __TRIPWIRE_HPP__

// 绊线框。下发时 x/y/w/h 与 pts 二选一。
// 只发 x/y/w/h：轴对齐竖条，和原来一样，存盘和上报时转成四个角的 pts。
// 只发 pts：左上、左下、右下、右上。四个点正好是外接矩形的四角时，仍按竖条处理；否则必须是凸四边形。
// 配置、查询、主动上报只写 pts，不写 x/y/w/h。
// 左边界是左上到左下，右边界是右上到右下。
// 从左边界外侧走到右边界外侧算进，反向算出。有效区段是上下两条边之间，相当于原来的 y 范围。

#include "json.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace Rv1106 {
    namespace Config {
        struct Rect
        {
            int  x = 0, y = 0, w = 0, h = 0;
            bool slanted = false;
            int  pts[8]  = {};
        };

        inline void TripCanonicalPts(int x, int y, int w, int h, int out[8])
        {
            out[0] = x;
            out[1] = y;
            out[2] = x;
            out[3] = y + h;
            out[4] = x + w;
            out[5] = y + h;
            out[6] = x + w;
            out[7] = y;
        }

        inline bool TripSamePts(const int a[8], const int b[8])
        {
            for (int i = 0; i < 8; ++i) {
                if (a[i] != b[i])
                    return false;
            }
            return true;
        }

        struct TripV
        {
            int x;
            int y;
        };

        inline TripV TripAt(const Rect& r, int i) { return {r.pts[i * 2], r.pts[i * 2 + 1]}; }

        inline int64_t TripCross(TripV a, TripV b, TripV p)
        {
            return (int64_t)(b.x - a.x) * (p.y - a.y) - (int64_t)(b.y - a.y) * (p.x - a.x);
        }

        inline TripV TripMid(TripV a, TripV b) { return {(a.x + b.x) / 2, (a.y + b.y) / 2}; }

        inline double TripLen(TripV a, TripV b)
        {
            const double dx = (double)b.x - a.x;
            const double dy = (double)b.y - a.y;
            return std::sqrt(dx * dx + dy * dy);
        }

        // 凸四边形，且对边中点确实落在边的一侧。退化或自交返回 false。
        inline bool TripConvexStrip(const int pts[8])
        {
            Rect r;
            for (int i = 0; i < 8; ++i)
                r.pts[i] = pts[i];
            int64_t sign = 0;
            for (int i = 0; i < 4; ++i) {
                const TripV   a  = TripAt(r, i);
                const TripV   b  = TripAt(r, (i + 1) % 4);
                const TripV   c  = TripAt(r, (i + 2) % 4);
                const int64_t cr = TripCross(a, b, c);
                if (cr == 0)
                    return false;
                const int64_t s = cr > 0 ? 1 : -1;
                if (sign == 0)
                    sign = s;
                else if (s != sign)
                    return false;
            }
            const TripV lt = TripAt(r, 0);
            const TripV lb = TripAt(r, 1);
            const TripV rb = TripAt(r, 2);
            const TripV rt = TripAt(r, 3);
            if (TripCross(lt, lb, TripMid(rt, rb)) == 0)
                return false;
            if (TripCross(rt, rb, TripMid(lt, lb)) == 0)
                return false;
            if (TripCross(lt, rt, TripMid(lb, rb)) == 0)
                return false;
            if (TripCross(lb, rb, TripMid(lt, rt)) == 0)
                return false;
            return true;
        }

        inline void TripBoxFromPts(const int pts[8], int* x, int* y, int* w, int* h)
        {
            int minx = pts[0], maxx = pts[0], miny = pts[1], maxy = pts[1];
            for (int i = 1; i < 4; ++i) {
                minx = std::min(minx, pts[i * 2]);
                maxx = std::max(maxx, pts[i * 2]);
                miny = std::min(miny, pts[i * 2 + 1]);
                maxy = std::max(maxy, pts[i * 2 + 1]);
            }
            *x = minx;
            *y = miny;
            *w = maxx - minx;
            *h = maxy - miny;
        }

        inline bool RectJsonHasBox(const nlohmann::json& j)
        {
            return j.contains("x") || j.contains("y") || j.contains("w") || j.contains("h");
        }

        inline bool RectJsonHasPts(const nlohmann::json& j)
        {
            return j.contains("pts") && !j["pts"].is_null();
        }

        // 配置和上报都只留 pts。竖条用 x/y/w/h 的四个角，斜框用原 pts。
        inline void to_json(nlohmann::json& j, const Rect& r)
        {
            int out[8];
            if (r.slanted) {
                for (int i = 0; i < 8; ++i)
                    out[i] = r.pts[i];
            }
            else {
                TripCanonicalPts(r.x, r.y, r.w, r.h, out);
            }
            j = nlohmann::json{{"pts", std::vector<int>(out, out + 8)}};
        }

        inline void from_json(const nlohmann::json& j, Rect& r)
        {
            r                = Rect{};
            const bool has_pts = RectJsonHasPts(j);
            const bool has_box = RectJsonHasBox(j);
            if (has_pts && has_box)
                throw nlohmann::json::type_error::create(302, "rect accepts x/y/w/h or pts, not both", &j);
            if (!has_pts && !has_box)
                throw nlohmann::json::type_error::create(302, "rect needs x/y/w/h or pts", &j);
            if (!has_pts) {
                r.x = j.at("x").get<int>();
                r.y = j.at("y").get<int>();
                r.w = j.at("w").get<int>();
                r.h = j.at("h").get<int>();
                TripCanonicalPts(r.x, r.y, r.w, r.h, r.pts);
                return;
            }
            if (!j["pts"].is_array() || j["pts"].size() != 8)
                throw nlohmann::json::type_error::create(302, "rect.pts needs 8 numbers", &j);
            for (int i = 0; i < 8; ++i)
                r.pts[i] = j["pts"][i].get<int>();
            TripBoxFromPts(r.pts, &r.x, &r.y, &r.w, &r.h);
            int canon[8];
            TripCanonicalPts(r.x, r.y, r.w, r.h, canon);
            if (TripSamePts(r.pts, canon))
                return;
            if (!TripConvexStrip(r.pts))
                throw nlohmann::json::type_error::create(302, "rect.pts is not a convex strip", &j);
            r.slanted = true;
        }

        enum class TripRegion
        {
            None,
            Left,
            Mid,
            Right,
        };

        struct TripHit
        {
            bool       in_slab        = false;
            TripRegion side           = TripRegion::None;
            bool       closer_to_left = false;
        };

        // 内侧为正的垂直距离。ref 是这条边对一个内侧点的叉积。
        inline double TripInsideDist(int64_t cross, int64_t ref, double len)
        {
            if (len <= 0.0 || ref == 0)
                return 0.0;
            const double d = (double)cross / len;
            return ref > 0 ? d : -d;
        }

        inline TripHit Evaluate(const Rect& r, int cx, int cy, TripRegion sticky)
        {
            TripHit hit;
            if (!r.slanted) {
                // 与改斜框之前的整数比较一致，包含落在线上算 MID、y 两端算在带内。
                hit.in_slab = (cy >= r.y && cy <= r.y + r.h);
                if (!hit.in_slab)
                    return hit;
                const int left  = r.x;
                const int right = r.x + r.w;
                if (cx < left)
                    hit.side = TripRegion::Left;
                else if (cx > right)
                    hit.side = TripRegion::Right;
                else
                    hit.side = TripRegion::Mid;
                hit.closer_to_left = cx < ((left + right) / 2);
                (void)sticky;
                return hit;
            }

            const TripV   lt       = TripAt(r, 0);
            const TripV   lb       = TripAt(r, 1);
            const TripV   rb       = TripAt(r, 2);
            const TripV   rt       = TripAt(r, 3);
            const TripV   p{cx, cy};
            const int64_t top_ref  = TripCross(lt, rt, TripMid(lb, rb));
            const int64_t bot_ref  = TripCross(lb, rb, TripMid(lt, rt));
            const int64_t top_c    = TripCross(lt, rt, p);
            const int64_t bot_c    = TripCross(lb, rb, p);
            const auto    inside   = [](int64_t c, int64_t ref) {
                if (c == 0)
                    return true;
                if (ref == 0)
                    return false;
                return (c > 0) == (ref > 0);
            };
            hit.in_slab = inside(top_c, top_ref) && inside(bot_c, bot_ref);
            if (!hit.in_slab)
                return hit;

            const int64_t left_ref  = TripCross(lt, lb, TripMid(rt, rb));
            const int64_t right_ref = TripCross(rt, rb, TripMid(lt, lb));
            const int64_t left_c    = TripCross(lt, lb, p);
            const int64_t right_c   = TripCross(rt, rb, p);
            const double  left_len  = TripLen(lt, lb);
            const double  right_len = TripLen(rt, rb);
            const double  d_left    = TripInsideDist(left_c, left_ref, left_len);
            const double  d_right   = TripInsideDist(right_c, right_ref, right_len);
            const double  width     = std::fabs(TripInsideDist(left_ref, left_ref, left_len));
            const double  margin    = width * 0.15 < 4.0 ? width * 0.15 : 4.0;

            TripRegion raw = TripRegion::Mid;
            if (d_left < 0.0)
                raw = TripRegion::Left;
            else if (d_right < 0.0)
                raw = TripRegion::Right;

            // 贴着斜边走时，检测框中心会在边两侧抖。未越过余量就保持上一次的侧，避免误计。
            TripRegion side = raw;
            if (margin >= 0.5 && sticky != TripRegion::None) {
                if (sticky == TripRegion::Left && d_left <= margin)
                    side = TripRegion::Left;
                else if (sticky == TripRegion::Right && d_right <= margin)
                    side = TripRegion::Right;
                else if (sticky == TripRegion::Mid && d_left >= -margin && d_right >= -margin)
                    side = TripRegion::Mid;
            }
            hit.side           = side;
            hit.closer_to_left = d_left < d_right;
            return hit;
        }
    }  // namespace Config
}  // namespace Rv1106

#endif
