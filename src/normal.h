// How strong the ground of a map is, for a time lapse.
//
// A map is a piece of a landscape whose rivers have run for thousands of years. Such a river has already washed away what
// its normal flow can move, and what's left holds. Rivers shape their beds so that only floods exceed the bed's strength,
// and not by much (Phillips and Jerolmack 2016, doi.org/10.1126/science.aad3348). So the map's own riverbed is at least
// `spareStrength` times as strong as the normal flow needs.
//
// A flood breaks it, but not for good. While water cuts down, the stones that it can't move stay behind, until they cover
// the bed (National Engineering Handbook 654, Technical Supplement 14B, equations 2 and 3). So the ground gains strength
// with each meter that water cuts, and a stronger current has to cut deeper before the bed holds. Where a player digs, the
// soil is fresh, and all of this starts over.
#pragma once
#include "rivers.h"
#ifdef RAK_EROSION_CUDA
#include "lapse.h"
#endif

namespace erosion {
// Our choice: in a wide river, twice the force takes about three times the water.
inline constexpr float spareStrength = 2;
// Pascals that move a boulder, a stone of 256 mm or more. Where the normal flow is as strong as this, only rock can have
// lasted, so the bed of a waterfall or a cascade stays until a player digs there.
inline constexpr float boulders = .045f * 1650 * 9.81f * .256f;
// The pascals that ground gains for each meter that water cuts. A current of 0.045 * 1650 * 9.81 pascals can just move a
// stone 1 m wide. For stones of any size, we take a tenth of the ground to be that large or larger. The rest is finer, and
// 30% of the volume is pores.
inline constexpr float stoneShare = .1f, pores = .3f;
inline constexpr float stones = .045f * 1650 * 9.81f / (1 / ((1 - pores) * stoneShare) - 1);
// Ground this many meters lower than the water has cut it was dug, or slid away.
inline constexpr float disturbed = .1f;

#ifdef RAK_EROSION_CUDA
struct NormalFlow {
    std::vector<float> depth, force;  // Row by row, in meters and pascals. Empty if `run` stopped it.
};
// Let the recipe's springs run over the original ground `z` until the water settles, for `calm` to `longest` seconds, and
// then take the strongest force over `watch` seconds. `exits` holds the slope at which water leaves each cell (exitSlope),
// and `depth` is the water at the start. `run` calls its first argument, which runs the water for as many seconds as the
// second one says, or returns false to stop.
template <class Run>
NormalFlow normalFlow(const Frame& f, const Recipe& recipe, const std::vector<float>& z, const std::vector<float>& exits,
                      const std::vector<float>& depth, int calm, int longest, int watch, Run run) {
    World w(f.rows, f.cols);
    const auto each = [&](auto visit) {
        for (int y = 0; y < f.rows; ++y)
            for (int x = 0; x < f.cols; ++x) visit(size_t(y) * f.cols + x, w.at(y, x));
    };
    each([&](size_t k, int i) { w.f[Z][i] = z[k], w.f[H][i] = depth[k]; });
    plumb(w, f, recipe, exits);
    w.prime();
    Params p = defaults();
    p.dx = f.dx;
    Lapse river(w, p, 1, true);
    const auto flow = [&](int seconds) {
        for (int k = int(seconds / river.beat()); k > 0; --k)
            if (!run([&] { river.update(false); }, river.beat())) return false;
        river.store();
        return true;
    };
    const auto volume = [&] {
        double sum = 0;
        each([&](size_t, int i) { sum += w.f[H][i]; });
        return sum;
    };
    const int part = std::min(300, calm);
    double was = volume();
    for (int s = part; s <= longest; s += part) {
        if (!flow(part)) return {};
        const double now = volume();
        if (s >= calm && std::abs(now - was) <= .002 * now) break;
        was = now;
    }
    NormalFlow out{std::vector<float>(z.size()), std::vector<float>(z.size())};
    for (int s = 0; s < watch; s += 20) {
        if (!flow(20)) return {};
        each([&](size_t k, int i) { out.force[k] = std::max(out.force[k], w.f[TE][i]); });
    }
    each([&](size_t k, int i) { out.depth[k] = w.f[H][i]; });
    return out;
}
#endif
}  // namespace erosion
