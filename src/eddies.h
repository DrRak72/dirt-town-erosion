// What the current does to the bed: its force, the direction it pushes sand, and the roughness that sand adds.
// The flow solver knows only the mean current over the depth. This file adds the parts that the mean hides:
// waterfalls, eddies behind drops and ridges, hydraulic jumps, seams between fast and slow water, spiral flow in
// bends, water that dives in front of obstacles, gusts, and the ripples and dunes in sand.
#pragma once
#include "world.h"
#include <array>
#include <system_error>
#include <thread>

// From windows.h, whose macros clash with names here.
extern "C" {
__declspec(dllimport) void* __stdcall GetCurrentThread();
__declspec(dllimport) int __stdcall GetThreadPriority(void*);
__declspec(dllimport) int __stdcall SetThreadPriority(void*, int);
}

#pragma float_control(precise, off, push)
#pragma fp_contract(on)

namespace erosion {
// Share the block rows of the active area among up to four threads. `visit` gets one block row, and may write only to
// cells in that row. The threads end before this returns, so an update of the mod never finds one still running. A thread
// pays off from about 1,024 blocks on.
// `first` and `step` pick every row, or every other row for work that reads what its neighbors wrote.
inline int workers = std::clamp(int(std::thread::hardware_concurrency()) / 4, 1, 4);
template <class Visit> inline void eachRow(const World& w, Visit visit, int first = 0, int step = 1) {
    const int blocks = int(w.use.size()), team = std::min({workers, w.threads, blocks / 1024 + 1});
    const auto part = [&](int k) {
        for (int by = first; by < w.br; by += step)
            if (w.rowStart[by] < w.rowStart[by + 1] && std::min(team - 1, int((long long)w.rowStart[by] * team / blocks)) == k) visit(by);
    };
    std::array<std::jthread, 3> crew;
    // Helpers round and flush small numbers the way this thread does, and give way to the game as it does.
    const unsigned modes = _mm_getcsr();
    const int priority = GetThreadPriority(GetCurrentThread());
    int k = 1;
    try {
        for (; k < team; ++k) crew[k - 1] = std::jthread([&, k] { SetThreadPriority(GetCurrentThread(), priority), _mm_setcsr(modes), part(k); });
    } catch (const std::system_error&) {}  // No more threads to be had. Do the rest here.
    for (; k < team; ++k) part(k);
    part(0);
    for (auto& t : crew) if (t.joinable()) t.join();
}

inline constexpr float karman = .4f;
inline constexpr float grain = .00025f;  // Diameter of the sand in meters.
inline constexpr float heavy = 1.65f;    // Weight of quartz under water over the weight of water.

// ---- Gusts. The force on the bed swings by about a third around its mean, so gusts move soil that the mean can't.
// This is the mean excess over the threshold, from the fit in van Prooijen and Winterwerp (2010, equation 12). It
// starts at 52% of the threshold, and from 1.7 times the threshold on it equals the plain difference.
inline float excess(float force, float threshold) {
    if (!(threshold > 0)) return std::max(0.f, force);
    const float x = force / threshold;
    if (x > 1.7f) return force - threshold;
    if (!(x > .52f)) return 0;
    return threshold * (((-.144f * x + .904f) * x - .823f) * x + .204f);
}

// ---- Roughness. Firm ground keeps the reference Manning value. Loose sand is smoother, and the current piles it into
// ripples and dunes that roughen it again until fast water planes them off. Heights are from van Rijn (2007a, equations
// 5 to 7) for a current without waves. Water fast enough to plane the dunes off leaves none of the larger ripples either,
// which matches the Manning values that the USGS gives for flat sand (Arcement and Schneider 1989). `uneven` is the share of Manning's n that comes from the shape of the channel.
inline constexpr float uneven = .005f;
inline float sandRoughness(const Params& p, float speed, float depth) {
    const float push = speed * speed / (heavy * gravity * grain), h = std::max(depth, .02f);
    const float ripple = std::min(.02f * h, grain * (push <= 50 ? 150 : push <= 250 ? 182.5f - .65f * push : 20));
    const float mega = push <= 50 ? .0002f * push * h : push <= 550 ? (.011f - .00002f * push) * h : 0;
    const float dune = push <= 100 ? .0004f * push * h : push <= 600 ? (.048f - .00008f * push) * h : 0;
    const float height = std::max(3 * grain, std::sqrt(ripple * ripple + std::min(mega, .2f) * std::min(mega, .2f) + dune * dune));
    const float n = uneven + std::pow(h, 1.f / 6) / (18 * std::log10(12 * h / height));
    return p.n2 > 0 ? n * n / p.n2 : 1;  // As a multiple of the reference drag.
}
// Share of the bed's surface that is loose sand.
inline float sandShare(const World& w, int i) {
    const float loose = w.f[DEP][i];
    if (loose > .02f) return std::clamp(w.f[DEPS][i] / loose, 0.f, 1.f);
    return w.f[K][i] > 0 && !(w.f[MIX][i] > 0) ? w.f[SAND][i] : 0;
}
// The part of the force that works on the grains. Ripples, dunes, and bumps take the rest (Wu and others 2000).
inline float grainShare(const World& w, const Params& p, int i) {
    if (!(p.n2 > 0)) return 1;
    constexpr float smooth = .01255f;  // Manning's n of flat sand: diameter^(1/6) / 20.
    const float ratio = smooth / std::sqrt(p.n2 * (1 + w.f[ROUGH][i]));
    return std::min(1.f, ratio * std::sqrt(ratio));
}

// How much longer the wet bed across a current is than the cell is wide: next to nothing on a slope, and nearly the
// height of a wall. The edge of the map is no wall.
inline float walls(const World& w, int i, int t, float dx) {
    const float depth = w.f[H][i], bed = w.bed(i);
    if (!(depth > .02f) || !(bed < 1e5f)) return 0;
    const auto side = [&](int j) {
        const float rise = w.bed(j) - bed;
        if (!(rise > 0 && rise < 1e5f)) return 0.f;
        // Loose ground can't stand steeper than about 35 degrees, so a steeper rise is a wall.
        const float tall = std::min(rise, depth), slanted = std::sqrt(tall * tall + dx * dx) - dx;
        return slanted + (tall - slanted) * std::clamp((rise / dx - .7f) / .6f, 0.f, 1.f);
    };
    return side(i - t) + side(i + t);
}
// ---- The mean current's force on the bed, averaged over 10 s. Walls alongside the current slow it down, and the bed and
// the walls share the push of the water: Manning's equation with the hydraulic radius for the depth.
inline void stress(World& w, const Params& p) {
    const float settle = std::min(1.f, p.tick / 10.f);
    const V quarter = set(0.25f * density * gravity * p.n2), blend = set(settle), one = set(1);
    eachRow(w, [&](int by) {
        for (int y = by * 8; y < by * 8 + 8; y++)
            for (int u = w.rowStart[by]; u < w.rowStart[by + 1]; u++) {
                int i = w.at(y, w.use[u] * 8);
                V h = _mm256_load_ps(w.f[H] + i), a = _mm256_add_ps(_mm256_load_ps(w.f[Q] + i), _mm256_loadu_ps(w.f[Q] + i - 1));
                V b = _mm256_add_ps(_mm256_load_ps(w.f[R] + i), _mm256_load_ps(w.f[R] + i - w.stride)), y1 = icbrt(_mm256_max_ps(h, set(0.02f)));
                V y2 = _mm256_mul_ps(y1, y1), y4 = _mm256_mul_ps(y2, y2), y7 = _mm256_mul_ps(_mm256_mul_ps(y4, y2), y1);
                const V norm2 = _mm256_fmadd_ps(a, a, _mm256_mul_ps(b, b)), wet = _mm256_cmp_ps(h, set(0.02f), _CMP_GE_OQ);
                V rough = _mm256_load_ps(w.f[ROUGH] + i);
                const V sandy = _mm256_or_ps(_mm256_cmp_ps(_mm256_load_ps(w.f[DEP] + i), set(.02f), _CMP_GT_OQ),
                                             _mm256_or_ps(_mm256_cmp_ps(_mm256_load_ps(w.f[SAND] + i), set(.5f), _CMP_GT_OQ), _mm256_cmp_ps(rough, set(0), _CMP_NEQ_OQ)));
                if (_mm256_movemask_ps(_mm256_and_ps(wet, sandy))) {
                    for (int j = i; j < i + 8; ++j) {
                        if (!(w.f[H][j] >= .02f)) continue;
                        const float share = std::clamp((sandShare(w, j) - .5f) / .4f, 0.f, 1.f);
                        const float x = w.f[Q][j] + w.f[Q][j - 1], z = w.f[R][j] + w.f[R][j - w.stride];
                        const float want = share > 0 ? share * (sandRoughness(p, .5f * std::sqrt(x * x + z * z) / w.f[H][j], w.f[H][j]) - 1) : 0;
                        w.f[ROUGH][j] += (want - w.f[ROUGH][j]) * settle;
                    }
                    rough = _mm256_load_ps(w.f[ROUGH] + i);
                }
                V t = _mm256_and_ps(_mm256_mul_ps(_mm256_mul_ps(_mm256_mul_ps(quarter, _mm256_add_ps(one, rough)), y7), norm2), wet);
                if (_mm256_movemask_ps(wet)) {
                    alignas(32) float narrow[8], east[8], south[8];
                    _mm256_store_ps(east, _mm256_mul_ps(a, a)), _mm256_store_ps(south, _mm256_mul_ps(b, b));
                    for (int j = 0; j < 8; ++j) {
                        const float both = east[j] + south[j];
                        const float longer = both > 0 ? (walls(w, i + j, w.stride, p.dx) * east[j] + walls(w, i + j, 1, p.dx) * south[j]) / (both * p.dx) : 0;
                        narrow[j] = longer > .01f ? std::cbrt(1 + longer) : 1;
                    }
                    t = _mm256_mul_ps(t, _mm256_load_ps(narrow));
                }
                if (w.special[size_t(by) * w.bc + w.use[u]]) {
                    // Q and R stop at the map's edge. Water that leaves there pulls on the bed as steady flow on that slope.
                    alignas(32) float T[8];
                    _mm256_store_ps(T, t);
                    for (int j = 0; j < 8; j++)
                        if (w.f[EDGE][i + j] > 0 && w.f[H][i + j] > 0.02f)
                            T[j] = std::max(T[j], density * gravity * w.f[H][i + j] * w.f[EDGE][i + j]);
                    t = _mm256_load_ps(T);
                }
                V o = _mm256_load_ps(w.f[TAU] + i);
                _mm256_store_ps(w.f[TAU] + i, _mm256_fmadd_ps(_mm256_sub_ps(t, o), blend, o));
            }
    });
}

// ---- Turbulence that the bed's own friction doesn't explain, as energy per kilogram near the bed. Its extra force is
// `bedShare` times the density times that energy (Soulsby 1997). Behind a sill, this matches the scour rate that
// Hoffmans measured: twice the uniform rate at a relative turbulence of 0.3.
//
// At the foot of a waterfall the jet plunges and scours the bed 2 to 9 times harder than the mean flow would (Schiereck
// and Verhagen 2012, sections 2.3 to 4.3). About 3% of the impact speed squared reaches the bed, which is 6% of the head
// lost per kilogram. In a hydraulic jump, 7% of the head lost gets there: 0.5% of the squared speed of the current ahead
// of the jump at Froude 2, and 1.3% at 3.3 (from the measurements of Liu, Rajaratnam, and Zhu 2004).
inline constexpr float overfall = 0.3f;   // A face whose bed drops this much more than the face upstream is a fall.
inline constexpr float plunge = 0.06f;    // Share of a fall's head that becomes turbulent energy at the bed.
inline constexpr float roller = 0.07f;    // The same for a hydraulic jump.
inline constexpr float wake = 10;         // The excess fades over about this many depths downstream.
inline constexpr float bedShare = 0.2f;
// Where the bed falls away under the water, the current shoots past the edge and leaves an eddy under it. The current
// comes back down to the bed about 6 drop heights downstream, and the scour peaks there. The Scour Manual (Hoffmans and
// Verheij 1997, equation 3.6) gives the energy, 0.045 times the squared speed over the edge, of which 30% acts at the bed.
inline constexpr float reattach = 6;
inline constexpr float steep = .18f;      // On falls from 10 to 17 degrees the current leaves the bed part of the time,
inline constexpr float sheer = .30f;      // and on steeper ones all of it (Lefebvre and Cisneros 2023, Broekema and others).
inline constexpr float lee = .0135f;
inline constexpr float recovered = 20;    // Drop heights downstream where the current is back to normal.
// Eddies help the current dig until the pool is as deep as the water would be at the critical speed over 1 + 3r (Dietz
// 1969), where r is the relative turbulence, up to 0.4 next to a structure. So eddies multiply the force of the flow that
// feeds them, spread over the depth of the pool, by at most (1 + 3r) squared. Water that only circles in the pool doesn't
// count. Without this limit, a deep pool keeps the eddies of a jump alive, and they dig without end.
inline constexpr float amplify = 2.2f * 2.2f - 1;
// A seam between fast and slow water rolls up into eddies. In simulations that resolve them, they make the force on the
// bed swing by a fifth of the current's own where the two sides differ by three quarters of its speed (Cheng and
// Constantinescu 2021). Bed friction kills the eddies of a weak seam (Chu and Babarutsi 1988). Only the difference across
// two depths counts, because wider eddies don't reach the bed.
inline constexpr float seamShare = .004f;
// Spiral flow in bends, as in Delft3D-FLOW (manual section 9.6): depth over bend radius, at most 0.1.
inline constexpr float tightest = .1f;
// At the foot of a pier, the force on a flat bed is 4.14 times what the approaching current exerts, and it falls back to
// what that current exerts as the hole reaches its full depth (HEC-18, fifth edition, equation 7.39).
inline constexpr float horseshoe = 3.14f;

inline float fade(float x) { return 1 / (1 + x * (1 + x * (.5f + x * (1.f / 6 + x * (1.f / 24))))); }  // exp(-x) for x >= 0.
inline float square(float x) { return x * x; }

// Friction over the von Karman constant. The spiral's strength at the bed and its reach depend on it.
inline float friction(const World& w, const Params& p, int i) {
    return std::min(.49f, std::sqrt(gravity * p.n2 * (1 + w.f[ROUGH][i]) / std::cbrt(std::max(w.f[H][i], .02f))) / karman);
}
// The sideways slant of the flow at the bed, positive toward the left of the current, which is inward in a left bend.
inline float slant(const World& w, const Params& p, int i) {
    const float spin = w.f[SPIN][i];
    return spin == 0 ? 0 : 2 / (karman * karman) * (1 - .5f * friction(w, p, i)) * spin;
}

// Water that runs into a wall, a pillar, or a boulder dives and curls into a horseshoe around its foot. The force there
// depends on the current that approaches, not on the stalled water at the foot, and it fades as the hole nears the depth
// that the HEC-18 pier equation gives (7.1). Returns the energy near the bed that makes up the difference.
inline float impact(World& w, const Params& p, int i, const float* ux, const float* uz) {
    const float *h = w.f[H], here = w.bed(i);
    const int st = w.stride;
    // Water that leaves the map meets no wall there.
    const float highest = w.f[EDGE][i] > 0 ? 1e5f : 1e9f;
    const auto rise = [&](int j) { const float top = w.bed(j); return top < highest ? top - here : 0.f; };
    // An obstacle counts from half the water's depth, and in full once it reaches the surface.
    const float tall = std::max({rise(i - 1), rise(i + 1), rise(i - st), rise(i + st)});
    if (!(tall > .5f * h[i])) return 0;
    const auto wall = [&](int j) { return rise(j) > .5f * h[i]; };
    // Which way the wall faces, over a window 5 cells wide, so that the steps of a slanted bank don't count.
    const int row = i / st, col = i % st;
    float nx = 0, nz = 0;
    for (int z = -2; z <= 2; ++z) {
        if (row + z < 0 || row + z > w.br * 8 + 1) continue;
        for (int x = -2; x <= 2; ++x)
            if ((x || z) && col + x >= 0 && col + x < st && wall(i + z * st + x)) nx -= x, nz -= z;
    }
    const float size = std::sqrt(nx * nx + nz * nz);
    if (!(size > 0)) return 0;
    nx /= size, nz /= size;
    // Step off the wall and along it in the nearest of eight directions, so that the steps follow its face.
    const int ox = nx > .383f ? 1 : nx < -.383f ? -1 : 0, oz = nz > .383f ? 1 : nz < -.383f ? -1 : 0;
    const float pace = ox && oz ? 1.4142f * p.dx : p.dx;
    const auto from = [&](int away, int along) {  // The cell that many steps off the wall and along it, or -1.
        const int x = col + ox * away - oz * along, z = row + oz * away + ox * along;
        return x < 8 || z < 1 || x >= st - 8 || z > w.br * 8 ? -1 : z * st + x;
    };
    // The width that blocks the current, up to three depths.
    const float most = std::min(3 * std::max(h[i], .25f), 4.f);
    float wide = pace;
    for (int side : {-1, 1})
        for (int k = 1; k * pace <= most; ++k) {
            const int j = from(-1, side * k);
            if (j < 0 || !wall(j)) break;
            wide += pace;
        }
    wide = std::min(wide, most);
    // The approach: the fastest water headed for the wall, up to two widths off, before the wall slows it. The hole is
    // cut into the highest bed there.
    const float span = std::max(1.f, 2 * wide);
    float toward = 0, depth = h[i], ground = here;
    for (int k = 1; k * pace <= std::max(span, 4.f); ++k) {
        const int j = from(k, 0);
        if (j < 0 || wall(j)) break;
        if (!(h[j] > .05f)) continue;
        ground = std::max(ground, w.bed(j));
        const float speed = k * pace <= span ? -(ux[j] * nx + uz[j] * nz) : 0;
        if (speed > toward) toward = speed, depth = h[j];
    }
    if (!(toward > .1f)) return 0;
    const float hole = 2 * std::pow(wide, .65f) * std::pow(depth, .35f) * std::pow(toward * toward / (gravity * depth), .215f);
    const float whirl = horseshoe * std::max(0.f, 1 - (ground - here) / hole), whole = std::min(1.f, 2 * tall / h[i] - 1);
    // Near the bed, the speed goes with the square root of the force.
    w.f[SWEEP][i] = toward * std::sqrt(whole * (1 + whirl) / (1 + horseshoe));
    const float approach = whole * density * gravity * p.n2 * (1 + w.f[ROUGH][i]) * toward * toward / std::cbrt(depth);
    // Along a slanted bank the current keeps its own force, and the whirl adds to it.
    return (std::max(0.f, approach - w.f[TAU][i]) + approach * whirl) / (bedShare * density);
}

// Carry each kind of turbulence and the spiral downstream, then work out TE, the force on the bed. The water crosses a
// cell in well under a second, so everything settles into a steady pattern within a few ticks.
inline void turbulence(World& w, const Params& p) {
    const int st = w.stride, nb[4] = { -1, 1, -st, st };
    const float *h = w.f[H], *q = w.f[Q], *r = w.f[R], *tau = w.f[TAU];
    float *kt = w.f[KT], *fall = w.f[FALL], *te = w.f[TE], *eddy = w.f[EDDY], *gap = w.f[GAP], *drop = w.f[DROP], *feed = w.f[FEED], *spare = w.f[SPARE], *spin = w.f[SPIN];
    // The bed step's work arrays are free here: the velocity in the middle of each cell, the eddies that start there, and
    // the bend.
    float *ux = w.f[DS], *uz = w.f[DM], *seams = w.f[DDEP], *bends = w.f[DDS];
    const float per = 1 / p.dx;
    const auto rows = [&](auto visit) {  // Eight cells at a time.
        eachRow(w, [&](int by) {
            for (int y = by * 8; y < by * 8 + 8; ++y)
                for (int a = w.rowStart[by]; a < w.rowStart[by + 1]; ++a) visit(w.at(y, w.use[a] * 8));
        });
    };
    const auto deep = [&](int i) { return h[i] > .02f && w.f[Z][i] < 1e5f; };
    const auto flux = [&](int i) { return .5f * std::sqrt(square(q[i] + q[i - 1]) + square(r[i] + r[i - st])); };
    rows([&](int i) {
        const V depth = _mm256_load_ps(h + i), wet = _mm256_cmp_ps(depth, set(.02f), _CMP_GT_OQ);
        const V half = _mm256_and_ps(wet, _mm256_div_ps(set(.5f), _mm256_max_ps(depth, set(.02f))));
        _mm256_store_ps(ux + i, _mm256_mul_ps(half, _mm256_add_ps(_mm256_load_ps(q + i), _mm256_loadu_ps(q + i - 1))));
        _mm256_store_ps(uz + i, _mm256_mul_ps(half, _mm256_add_ps(_mm256_load_ps(r + i), _mm256_load_ps(r + i - st))));
    });
    rows([&](int start) {
        for (int i = start; i < start + 8; ++i) {
            seams[i] = bends[i] = 0;
            w.f[SWEEP][i] = 0;
            const float s2 = ux[i] * ux[i] + uz[i] * uz[i];
            if (!(s2 > .0025f) || !deep(i)) continue;
            const float s = std::sqrt(s2), tx = ux[i] / s, tz = uz[i] / s;
            const auto slope = [&](const float* u, int d) {
                const bool a = deep(i - d), b = deep(i + d);
                return a && b ? .5f * per * (u[i + d] - u[i - d]) : b ? per * (u[i + d] - u[i]) : a ? per * (u[i] - u[i - d]) : 0.f;
            };
            // Compare the speeds one depth off on each side of the current, as far as the water reaches.
            const int reach = std::clamp(int(h[i] * per + .5f), 1, 4);
            float side[2]{s, s};
            float open[2]{};
            int cells = 0;
            for (int k = 0; k < 2; ++k)
                for (int c = 1; c <= reach; ++c) {
                    const float x = (k ? tz : -tz) * c, z = (k ? -tx : tx) * c;
                    const int j = i + int(std::lround(x)) + st * int(std::lround(z));
                    if (!deep(j)) break;
                    side[k] = ux[j] * tx + uz[j] * tz, ++cells;
                    open[k] += std::min(1.f, h[j] / h[i]) / reach;
                }
            // Depth over the radius of the current's path, positive where it turns left. The spiral needs a depth of open
            // water on both sides: a bank stops the flow across it.
            const float turn = tx * tx * slope(uz, 1) - tz * tz * slope(ux, st) + tx * tz * (slope(uz, st) - slope(ux, 1));
            bends[i] = std::clamp(h[i] * turn / s, -tightest, tightest) * open[0] * open[1];
            const float differ = cells ? std::abs(side[0] - side[1]) * std::min(1.f, 2 * h[i] * per / cells) : 0;
            // Friction over the seam's push: 1 stops the eddies.
            const float drag = 2 * tau[i] / (density * s2), calm = drag * s / (.09f * std::max(differ, 1e-6f));
            seams[i] = std::max(seamShare * differ * differ * std::max(0.f, 1 - calm), impact(w, p, i, ux, uz));
        }
    });
    const auto update = [&](int i) {
        if (!deep(i) || w.bed(i) > 1e5f) { kt[i] = fall[i] = eddy[i] = gap[i] = drop[i] = feed[i] = spin[i] = 0; return; }
        const float in[4] = { q[i - 1], -q[i], r[i - st], -r[i] };  // Flow into this cell through each face.
        const float a = std::abs(q[i] + q[i - 1]), b = std::abs(r[i] + r[i - st]);
        // A diagonal current crosses two faces for each cell's width that it travels.
        const float path = a + b > 0 ? p.dx * std::sqrt(a * a + b * b) / (a + b) : p.dx;
        const float here = w.bed(i), u2 = ux[i] * ux[i] + uz[i] * uz[i];
        float through = 0, out = 0, energy = 0, weighted = 0, carried = 0, height = 0, edge = 0, turning = 0;
        float stirred = 0, fed = 0;  // The energy that arrives or starts here, and the same times the flow that feeds it.
        for (int k = 0; k < 4; ++k) {
            if (in[k] <= 0) { out -= in[k]; continue; }
            through += in[k];
            const int j = i + nb[k], jj = j + nb[k];
            if (kt[j] > 0) {
                const float e = in[k] * kt[j] * fade(path / (wake * std::clamp(h[j], 0.05f, 0.5f)));
                energy += e, weighted += e * fall[j];
            }
            const float v2 = ux[j] * ux[j] + uz[j] * uz[j];
            const float step = w.bed(j) - here, before = w.bed(jj) < 1e5f ? std::max(0.f, w.bed(jj) - w.bed(j)) : 0;
            const float sink = step + h[j] - h[i];  // How far the surface falls.
            // The water plunges where its surface falls with the bed. Under a level surface it shoots past the edge.
            const float dive = step > 1e-3f ? std::clamp(sink / step, 0.f, 1.f) : 1;
            if (step - before > overfall) {
                // The head lost over the drop, less what the slope upstream already spends on friction.
                const float head = std::min(step - before, sink + dive * (v2 - u2) / (2 * gravity));
                if (head > 0) {
                    const float e = plunge * gravity * in[k] * head;
                    energy += e, weighted += e * head;
                }
            } else if (v2 > gravity * h[j] && h[i] > h[j]) {
                // A hydraulic jump. Losses and gains both count, so that ripples in the speed cancel.
                const float drag = 1 + (k < 2 ? w.f[DRAGX] : w.f[DRAGZ])[k == 0 ? i - 1 : k == 2 ? i - st : i];
                const float lost = sink + (v2 - u2) / (2 * gravity) - p.n2 * drag * v2 / (h[j] * std::cbrt(h[j])) * path;
                const float e = roller * gravity * in[k] * lost;
                carried += e;
                if (e > 0) stirred += e, fed += e * flux(j);
            }
            const float away = drop[j] > 0 ? std::max(0.f, -gap[j]) * reattach : 0;  // Travel since the current came back down.
            // The Scour Manual's decay, one cell at a time: energy ~ (1 + away / (6.67 depths))^-1.08. Behind a jump,
            // the energy falls by a factor of e every 4.5 depths.
            const float reach = (drop[j] > 0 ? 6.67f : 4.9f) * std::max(h[j], .05f);
            const float left = in[k] * eddy[j] * (drop[j] > 0 && gap[j] > 0 ? 1 : fade(1.08f * path / (reach + away)));
            carried += left, stirred += left, fed += left * feed[j];
            // The height of the current's lower edge over the bed. It starts at a steep drop and follows the bed after that.
            const float fresh = step * (1 - dive) * std::clamp((step / path - steep) / (sheer - steep), 0.f, 1.f);
            const bool open = gap[j] > 0, starts = !open && fresh > .3f * drop[j];
            height += in[k] * (open ? gap[j] + std::min(step, fresh) : starts ? fresh : gap[j]);
            edge += in[k] * (starts ? fresh : drop[j]);
            turning += in[k] * spin[j];
        }
        const bool some = energy > 1e-9f;  // Traces count as none, as in plan().
        kt[i] = some ? energy / std::max({ through, out, 1e-4f }) : 0;
        fall[i] = some ? weighted / energy : 0;
        float g = 0, d = 0;
        if (through > 1e-6f) {
            g = std::min(height / through, .8f * h[i]);
            d = std::max(edge / through, g);
            if (g > 0 && d > .05f) {
                // The speed over the edge sets the eddies. A low sill can't stir more energy than its drag supplies.
                const float over = std::sqrt(u2) * h[i] / std::max(h[i] - d, .2f * h[i]);
                const float low = std::min(1.f, square(d / (.21f * h[i])));
                const float e = through * lee * over * over * low;
                if (e > carried) carried = stirred = e, fed = e * flux(i);
            }
            g -= path / reattach;
            if (!(d > .05f) || g < d * (1 - recovered / reattach)) g = d = 0;
        }
        gap[i] = g, drop[i] = d;
        const float e = std::max(carried / std::max({ through, out, 1e-4f }), seams[i]);
        eddy[i] = e > 1e-9f ? e : 0;
        feed[i] = eddy[i] == 0 ? 0 : e > seams[i] ? fed / stirred : flux(i);
        const float alpha = friction(w, p, i);
        const float keep = fade(path * 2 * karman * karman * alpha / ((1 - 2 * alpha) * h[i]));
        const float s = through > 1e-6f ? turning / through * keep + bends[i] * (1 - keep) : bends[i];
        spin[i] = std::abs(s) > 1e-5f ? s : 0;
    };
    // One sweep each way, so that turbulence reaches the cells downstream whichever way the water runs. Every other block
    // row takes its turn, so that rows worked on at the same time never read each other.
    for (int turn : {0, 1})
        eachRow(w, [&](int by) {
            for (int y = by * 8; y < by * 8 + 8; ++y)
                for (int a = w.rowStart[by]; a < w.rowStart[by + 1]; ++a)
                    for (int i = w.at(y, w.use[a] * 8), e = i + 8; i < e; ++i) update(i);
            for (int y = by * 8 + 7; y >= by * 8; --y)
                for (int a = w.rowStart[by + 1] - 1; a >= w.rowStart[by]; --a)
                    for (int b = w.at(y, w.use[a] * 8), i = b + 7; i >= b; --i) update(i);
        }, turn, 2);
    rows([&](int start) {
        for (int i = start; i < start + 8; ++i) {
            spare[i] = 0;
            if (!deep(i)) { te[i] = tau[i]; continue; }
            float t = tau[i], open = 1;
            if (drop[i] > 0) {
                // Measured behind a step (Driver and Seegmiller 1985): a weak backward current, slack water where the
                // current lands at 6 drop heights, then a slow recovery.
                const float x = reattach * (1 - gap[i] / drop[i]);
                t *= x < reattach ? .44f * std::max(0.f, 1 - square((x - 3.9f) / 2.1f)) : 1 - fade((x - reattach) / 4.6f);
                open = std::clamp(x / reattach, 0.f, 1.f);
            }
            if (kt[i] > 0 && fall[i] > 1e-3f) {
                // A fall's jet fades as its pool nears the depth that Veronese (1937) gives, D = 1.9 H^0.225 q^0.54 in meters.
                const float pool = 1.9f * std::pow(fall[i], 0.225f) * std::pow(std::max(flux(i), 1e-3f), 0.54f);
                t += bedShare * density * kt[i] * std::clamp(1 - h[i] / pool, 0.f, 1.f);
            }
            // Under the edge's own eddy the bed is sheltered from its turbulence, but not from a seam or an obstacle here.
            const float speed = std::min(feed[i], flux(i)) / h[i];
            const float most = amplify * density * gravity * p.n2 * (1 + w.f[ROUGH][i]) * speed * speed / std::cbrt(h[i]);
            const float whole = bedShare * density * std::max(eddy[i] * open, seams[i]), digs = std::max(std::min(whole, most), bedShare * density * seams[i]);
            t += digs;
            const float across = slant(w, p, i);
            const float slanted = std::sqrt(1 + across * across);
            te[i] = t * slanted, spare[i] = (whole - digs) * slanted;
        }
    });
    // The spiral carries fast water toward the outer bank. Delft3D-FLOW equations 9.149 to 9.155: the stress that moves
    // momentum across the current is beta |u|^2, with beta = (5 a - 15.6 a^2 + 37.5 a^3) depth / radius. That fit is for
    // smooth beds. On rough ones, integrating the same profiles over the depth levels off at half of depth / radius.
    float *along = seams, *cross = bends, *fx = w.f[SQ], *fz = w.f[SR];
    rows([&](int start) {
        for (int i = start; i < start + 8; ++i) {
            along[i] = cross[i] = 0;
            if (spin[i] == 0) continue;
            const float a = friction(w, p, i), beta = std::min(.5f, a * (5 - a * (15.6f - 37.5f * a))) * spin[i];
            along[i] = 2 * beta * ux[i] * uz[i], cross[i] = beta * (uz[i] * uz[i] - ux[i] * ux[i]);
        }
    });
    rows([&](int start) {
        for (int i = start; i < start + 8; ++i) {
            fx[i] = fz[i] = 0;
            if (!deep(i)) continue;
            // The stress acts through the depth that both cells share, so deep water can't fling a thin sheet beside it.
            const auto face = [&](const float* m, int j) {
                const float both = m[i] + m[j];
                if (both == 0 || !deep(j)) return 0.f;
                const float a = w.bed(i), b = w.bed(j);
                return .5f * both * std::max(0.f, std::min(a + h[i], b + h[j]) - std::max(a, b));
            };
            const float scale = per / h[i];
            fx[i] = -scale * (face(along, i + 1) - face(along, i - 1) + face(cross, i + st) - face(cross, i - st));
            fz[i] = -scale * (face(cross, i + 1) - face(cross, i - 1) - face(along, i + st) + face(along, i - st));
        }
    });
    rows([&](int start) {
        for (int i = start; i < start + 8; ++i) {
            // As the difference in water level that would push as hard. The current answers a tick later, so ease the push
            // in over 10 s. Otherwise the two can chase each other.
            const float level = .5f * p.dx / gravity, ease = std::min(1.f, p.tick / 10.f);
            const auto settle = [&](float& push, int j, const float* force) {
                push = deep(i) && deep(j) ? push + (level * (force[i] + force[j]) - push) * ease : 0;
            };
            settle(w.f[PUSHX][i], i + 1, fx), settle(w.f[PUSHZ][i], i + st, fz);
        }
    });
}
}  // namespace erosion
#pragma float_control(pop)
