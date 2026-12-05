// 绊线框：旧 x/y/w/h 与斜框 pts。不连设备。
// g++ -std=c++17 -Iproject/src project/tests/tripwire_test.cpp -o /tmp/tripwire_test && /tmp/tripwire_test
#include "tripwire.hpp"

#include <cstdio>
#include <string>

namespace {

int g_fails = 0;

void Expect(bool ok, const char* what)
{
    if (ok)
        return;
    std::printf("FAIL: %s\n", what);
    ++g_fails;
}

using Rv1106::Config::Evaluate;
using Rv1106::Config::Rect;
using Rv1106::Config::TripRegion;

Rect Upright(int x, int y, int w, int h)
{
    Rect r;
    r.x = x;
    r.y = y;
    r.w = w;
    r.h = h;
    return r;
}

Rect WithPts(int x, int y, int w, int h, const int pts[8])
{
    Rect r = Upright(x, y, w, h);
    for (int i = 0; i < 8; ++i)
        r.pts[i] = pts[i];
    r.slanted = true;
    return r;
}

}  // namespace

int main()
{
    const Rect odd = Upright(10, 20, 5, 7);
    Expect(!Evaluate(odd, 12, 19, TripRegion::None).in_slab, "cy above band is out");
    Expect(!Evaluate(odd, 12, 28, TripRegion::None).in_slab, "cy below band is out");
    Expect(Evaluate(odd, 12, 20, TripRegion::None).in_slab, "top edge is inside");
    Expect(Evaluate(odd, 12, 27, TripRegion::None).in_slab, "bottom edge is inside");
    Expect(Evaluate(odd, 9, 23, TripRegion::None).side == TripRegion::Left, "left of left line");
    Expect(Evaluate(odd, 10, 23, TripRegion::None).side == TripRegion::Mid, "on left line is mid");
    Expect(Evaluate(odd, 15, 23, TripRegion::None).side == TripRegion::Mid, "on right line is mid");
    Expect(Evaluate(odd, 16, 23, TripRegion::None).side == TripRegion::Right, "right of right line");
    Expect(Evaluate(odd, 11, 23, TripRegion::None).closer_to_left, "left of midpoint");
    Expect(!Evaluate(odd, 12, 23, TripRegion::None).closer_to_left, "midpoint and right half");
    Expect(Evaluate(odd, 12, 23, TripRegion::Left).side == TripRegion::Mid, "upright ignores sticky");

    const Rect def = Upright(388, 16, 44, 446);
    Expect(Evaluate(def, 387, 100, TripRegion::None).side == TripRegion::Left, "default left");
    Expect(Evaluate(def, 388, 16, TripRegion::None).side == TripRegion::Mid, "default top-left corner is mid");
    Expect(Evaluate(def, 432, 462, TripRegion::None).side == TripRegion::Mid, "default bottom-right corner is mid");
    Expect(Evaluate(def, 433, 200, TripRegion::None).side == TripRegion::Right, "default right");
    Expect(!Evaluate(def, 400, 15, TripRegion::None).in_slab, "default above");
    Expect(!Evaluate(def, 400, 463, TripRegion::None).in_slab, "default below");

    auto old = nlohmann::json::parse(R"({"x":388,"y":16,"w":44,"h":446})").get<Rect>();
    Expect(!old.slanted && old.x == 388 && old.y == 16 && old.w == 44 && old.h == 446, "old json");
    int old_pts[8];
    Rv1106::Config::TripCanonicalPts(388, 16, 44, 446, old_pts);
    auto old_dump = nlohmann::json(old);
    Expect(old_dump.contains("pts") && !old_dump.contains("x"), "upright dump is pts only");
    Expect(old_dump["pts"].get<std::vector<int>>() == std::vector<int>(old_pts, old_pts + 8), "upright dump uses four corners");
    auto old_again = old_dump.get<Rect>();
    Expect(!old_again.slanted && old_again.x == 388 && old_again.w == 44 && old_again.h == 446, "stored pts reload as upright");
    auto extra = nlohmann::json::parse(R"({"x":1,"y":2,"w":3,"h":4,"foo":9})").get<Rect>();
    Expect(!extra.slanted && extra.w == 3, "unknown key ignored");

    int canon[8];
    Rv1106::Config::TripCanonicalPts(10, 20, 5, 7, canon);
    auto upright_pts = nlohmann::json{{"pts", std::vector<int>(canon, canon + 8)}};
    auto echoed_rect = upright_pts.get<Rect>();
    Expect(!echoed_rect.slanted && echoed_rect.x == 10 && echoed_rect.y == 20 && echoed_rect.w == 5 && echoed_rect.h == 7,
           "axis-aligned pts stay upright");
    auto echoed_dump = nlohmann::json(echoed_rect);
    Expect(echoed_dump.contains("pts") && !echoed_dump.contains("x"), "axis-aligned pts stay pts");
    Expect(echoed_dump["pts"].get<std::vector<int>>() == std::vector<int>(canon, canon + 8), "axis-aligned pts roundtrip");
    Expect(Evaluate(echoed_rect, 9, 23, TripRegion::None).side == TripRegion::Left, "canonical pts use integer side");
    Expect(Evaluate(echoed_rect, 10, 23, TripRegion::None).side == TripRegion::Mid, "canonical pts on the line");

    bool threw = false;
    try {
        nlohmann::json::parse(R"({"pts":[0,0,0,10]})").get<Rect>();
    }
    catch (const nlohmann::json::exception&) {
        threw = true;
    }
    Expect(threw, "short pts rejected");
    threw = false;
    try {
        nlohmann::json::parse(R"({"pts":[0,0,10,10,0,10,10,0]})").get<Rect>();
    }
    catch (const nlohmann::json::exception&) {
        threw = true;
    }
    Expect(threw, "bowtie rejected");
    threw = false;
    try {
        nlohmann::json::parse(R"({"x":0,"y":0,"w":10,"h":10,"pts":[0,0,0,10,10,10,10,0]})").get<Rect>();
    }
    catch (const nlohmann::json::exception&) {
        threw = true;
    }
    Expect(threw, "both xywh and pts rejected");
    threw = false;
    try {
        nlohmann::json::parse(R"({})").get<Rect>();
    }
    catch (const nlohmann::json::exception&) {
        threw = true;
    }
    Expect(threw, "neither xywh nor pts rejected");

    const int lean[8] = {100, 10, 80, 200, 110, 200, 130, 10};
    auto      slant   = nlohmann::json{{"pts", std::vector<int>(lean, lean + 8)}};
    auto      band    = slant.get<Rect>();
    Expect(band.slanted && band.x == 80 && band.y == 10 && band.w == 50 && band.h == 190, "leaning quad is slanted");
    auto dumped = nlohmann::json(band);
    Expect(dumped.contains("pts") && !dumped.contains("x"), "slanted dump is pts only");
    auto again = dumped.get<Rect>();
    Expect(again.slanted && again.pts[0] == 100 && again.pts[7] == 10, "slanted roundtrip");
    Expect(Evaluate(band, 70, 105, TripRegion::None).side == TripRegion::Left, "slant left");
    Expect(Evaluate(band, 105, 105, TripRegion::None).side == TripRegion::Mid, "slant mid");
    Expect(Evaluate(band, 150, 105, TripRegion::None).side == TripRegion::Right, "slant right");
    Expect(Evaluate(band, 100, 105, TripRegion::None).side == TripRegion::Mid, "slant left half is still mid");
    Expect(Evaluate(band, 100, 105, TripRegion::None).closer_to_left, "slant left half starts from the left");
    Expect(!Evaluate(band, 105, 105, TripRegion::None).closer_to_left, "slant centerline is not closer to the left");
    Expect(!Evaluate(band, 105, 0, TripRegion::None).in_slab, "slant above the cap");
    Expect(!Evaluate(band, 105, 210, TripRegion::None).in_slab, "slant below the cap");
    Expect(Evaluate(band, 105, 10, TripRegion::None).in_slab, "slant on the top cap");

    const int vert[8] = {100, 0, 100, 200, 140, 200, 140, 0};
    const Rect strip = WithPts(0, 0, 10, 10, vert);
    Expect(Evaluate(strip, 103, 100, TripRegion::Left).side == TripRegion::Left, "3px inside sticks to left");
    Expect(Evaluate(strip, 105, 100, TripRegion::Left).side == TripRegion::Mid, "5px inside enters mid");
    Expect(Evaluate(strip, 99, 100, TripRegion::Mid).side == TripRegion::Mid, "1px outside sticks to mid");
    Expect(Evaluate(strip, 95, 100, TripRegion::Mid).side == TripRegion::Left, "5px outside leaves mid");
    Expect(Evaluate(strip, 150, 100, TripRegion::Left).side == TripRegion::Right, "clear cross still switches");

    TripRegion side = TripRegion::None;
    const int  along_x[4] = {99, 101, 99, 102};
    for (int i = 0; i < 4; ++i) {
        const auto hit = Evaluate(strip, along_x[i], 40 + i * 20, side);
        side           = hit.side;
    }
    Expect(side == TripRegion::Left, "walking along the edge does not flip");

    if (g_fails) {
        std::printf("%d failed\n", g_fails);
        return 1;
    }
    std::printf("tripwire_test ok\n");
    return 0;
}
