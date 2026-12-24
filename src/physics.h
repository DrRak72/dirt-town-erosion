// Erosion physics for one CPU core: flow, carried soil, and bed change on cells about 1 m wide, in blocks of 8x8.
// Works 8 cells at a time, skips dry ground, and treats water deeper than `cap` as `cap` deep when it works out
// the flow. The mod and research/erosion/core share this file, so the offline results describe the shipped code.
#pragma once
#include "eddies.h"
#include <atomic>
#include <chrono>

#pragma float_control(precise, off, push)
#pragma fp_contract(on)

namespace erosion {
// Only water that clears the higher bed can cross a face. A previous
// current cannot pump water uphill through a newly raised sill.
inline V upstreamDepth(V a, V b, V za, V zb, V speed) {
    const V crest = _mm256_max_ps(za, zb);
    const V head = _mm256_blendv_ps(a, b, speed);
    const V ground = _mm256_blendv_ps(za, zb, speed);
    return _mm256_max_ps(set(0), _mm256_sub_ps(head, _mm256_sub_ps(crest, ground)));
}

// The flow solver borrows the sediment work arrays until plan(). DS and
// DM hold face velocities. DDEP and DDS hold their values before friction.
// Rebuild velocities at the start of each interval, after any bed changes.
inline void velocities(World& w, V fastest) {
    const auto face = [&](int i, int d, int q, int u) {
        const V flow = _mm256_load_ps(w.f[q] + i);
        const V depth = upstreamDepth(_mm256_load_ps(w.f[HE] + i), _mm256_loadu_ps(w.f[HE] + i + d),
                                      _mm256_load_ps(w.f[ZE] + i), _mm256_loadu_ps(w.f[ZE] + i + d), flow);
        const V wet = _mm256_cmp_ps(depth, set(.002f), _CMP_GE_OQ);
        const V speed = _mm256_and_ps(wet, _mm256_div_ps(flow, _mm256_max_ps(set(.002f), depth)));
        _mm256_store_ps(w.f[u] + i, _mm256_min_ps(fastest, _mm256_max_ps(_mm256_sub_ps(set(0), fastest), speed)));
    };
    for (int by = 0; by < w.br; ++by)
        for (int y = by * 8; y < by * 8 + 8; ++y)
            for (int b = w.rowStart[by]; b < w.rowStart[by + 1]; ++b) {
                const int i = w.at(y, w.use[b] * 8);
                face(i, 1, Q, DS);
                face(i, w.stride, R, DM);
            }
}

// How much of a step in the bed belongs to a slope: as much as the bed also falls just upstream. From 35 degrees on,
// the slope turns into a wall and the water falls instead.
inline V chute(V step, V upstream, float dx) {
    const V fall = _mm256_and_ps(_mm256_max_ps(set(0), _mm256_min_ps(step, upstream)), _mm256_cmp_ps(upstream, set(1e5f), _CMP_LT_OQ));
    return _mm256_mul_ps(fall, _mm256_min_ps(set(1), _mm256_max_ps(set(0), _mm256_mul_ps(_mm256_sub_ps(set(1.3f * dx), fall), set(1 / (.6f * dx))))));
}

// Upwind momentum advection on a staggered grid (MCS-2d, equations 15 to 19).
// Each face controls half of each adjacent cell. The halves in the mean
// depth and the incoming discharges cancel. A uniform velocity stays uniform.
inline void momentum(World& w, int by, V step, V gdt, V fastest, float dx) {
    const int st = w.stride, last = w.br * 8 - 1;
    const float *h = w.f[HE], *z = w.f[ZE], *lift = w.f[LIFT], *stir = w.f[STIR];
    const V zero = set(0);
    for (int y = by * 8; y < by * 8 + 8; ++y)
        for (int b = w.rowStart[by]; b < w.rowStart[by + 1]; ++b) {
            const int i = w.at(y, w.use[b] * 8);
            const V left = _mm256_load_ps(h + i);
            if (none(any(left, any(_mm256_loadu_ps(h + i + 1), _mm256_load_ps(h + i + st))))) {
                _mm256_store_ps(w.f[DDEP] + i, zero);
                _mm256_store_ps(w.f[DDS] + i, zero);
                continue;
            }
            const V za = _mm256_load_ps(z + i), full = _mm256_add_ps(left, _mm256_load_ps(lift + i));
            const auto transport = [&](int d, int t, const float* flux, const float* cross, const float* vel, const float* push, float* out) {
                const V right = _mm256_loadu_ps(h + i + d), zb = _mm256_loadu_ps(z + i + d);
                const V here = _mm256_load_ps(vel + i), flow = _mm256_load_ps(flux + i);
                const V from = _mm256_max_ps(zero, _mm256_add_ps(_mm256_loadu_ps(flux + i - d), flow));
                const V to = _mm256_sub_ps(zero, _mm256_min_ps(zero, _mm256_add_ps(flow, _mm256_loadu_ps(flux + i + d))));
                const V sideA = _mm256_add_ps(_mm256_loadu_ps(cross + i - t), _mm256_loadu_ps(cross + i - t + d));
                const V sideB = _mm256_add_ps(_mm256_load_ps(cross + i), _mm256_loadu_ps(cross + i + d));
                // Eddies trade water with the currents alongside, through the depth that both share. The upwind
                // scheme already blurs the current by half of the discharge between them.
                const V own = _mm256_add_ps(_mm256_load_ps(stir + i), _mm256_loadu_ps(stir + i + d));
                const auto trade = [&](int o, V side) {
                    const V other = _mm256_add_ps(_mm256_loadu_ps(stir + i + o), _mm256_loadu_ps(stir + i + o + d));
                    return _mm256_max_ps(zero, _mm256_fnmadd_ps(set(.5f), _mm256_andnot_ps(set(-0.f), side), _mm256_min_ps(own, other)));
                };
                const V up = _mm256_add_ps(_mm256_max_ps(zero, sideA), trade(-t, sideA));
                const V down = _mm256_sub_ps(trade(t, sideB), _mm256_min_ps(zero, sideB));
                const V incoming = _mm256_add_ps(_mm256_add_ps(from, to), _mm256_add_ps(up, down));
                const V along = _mm256_fmadd_ps(from, _mm256_loadu_ps(vel + i - d), _mm256_mul_ps(to, _mm256_loadu_ps(vel + i + d)));
                const V across = _mm256_fmadd_ps(up, _mm256_loadu_ps(vel + i - t), _mm256_mul_ps(down, _mm256_loadu_ps(vel + i + t)));
                const V net = _mm256_fnmadd_ps(incoming, here, _mm256_add_ps(along, across));
                // Even a thin film can only replace all of its momentum once per step.
                const V depth = _mm256_max_ps(_mm256_max_ps(set(.004f), _mm256_mul_ps(incoming, step)), _mm256_add_ps(left, right));
                const V speed = _mm256_fmadd_ps(_mm256_div_ps(step, depth), net, here);
                // At a free fall the jet accelerates vertically past the brink, so at most its own depth
                // drives it across. Include the full pressure head in deep pools fed by springs.
                const V head = _mm256_add_ps(_mm256_sub_ps(left, right), _mm256_sub_ps(za, zb));
                const V other = _mm256_add_ps(right, _mm256_loadu_ps(lift + i + d));
                V most = full, least = _mm256_sub_ps(zero, other);
                if (const V tall = any(_mm256_cmp_ps(head, most, _CMP_GT_OQ), _mm256_cmp_ps(head, least, _CMP_LT_OQ)); !none(tall)) {
                    // On a slope the bed already falls as much upstream of this face. Water runs down that part
                    // of the step, however thin it is.
                    const V before = _mm256_loadu_ps(z + i - d), after = _mm256_loadu_ps(z + i + (d == st && y == last ? d : 2 * d));
                    most = _mm256_add_ps(most, chute(_mm256_sub_ps(za, zb), _mm256_sub_ps(before, za), dx));
                    least = _mm256_sub_ps(least, chute(_mm256_sub_ps(zb, za), _mm256_sub_ps(after, zb), dx));
                }
                const V drop = _mm256_max_ps(least, _mm256_min_ps(most, head));
                const V next = _mm256_fmadd_ps(gdt, _mm256_add_ps(drop, _mm256_load_ps(push + i)), speed);
                const V wet = _mm256_cmp_ps(upstreamDepth(left, right, za, zb, next), set(.002f), _CMP_GE_OQ);
                const V bounded = _mm256_min_ps(fastest, _mm256_max_ps(_mm256_sub_ps(zero, fastest), next));
                _mm256_store_ps(out + i, _mm256_and_ps(bounded, wet));
            };
            transport(1, st, w.f[Q], w.f[R], w.f[DS], w.f[PUSHX], w.f[DDEP]);
            transport(st, 1, w.f[R], w.f[Q], w.f[DM], w.f[PUSHZ], w.f[DDS]);
        }
}

// Implicit Manning friction uses the magnitude of both velocity components.
// The four perpendicular faces straddle the face whose drag we need.
inline V drag(V a, V b, V za, V zb, const float* along, const float* cross, int d, int t, V gdtn2, float* velocity) {
    const V speed = _mm256_load_ps(along);
    const V side = _mm256_mul_ps(set(.25f), _mm256_add_ps(
        _mm256_add_ps(_mm256_load_ps(cross), _mm256_loadu_ps(cross + d)),
        _mm256_add_ps(_mm256_loadu_ps(cross - t), _mm256_loadu_ps(cross - t + d))));
    const V norm = _mm256_sqrt_ps(_mm256_fmadd_ps(speed, speed, _mm256_mul_ps(side, side)));
    const V face = _mm256_max_ps(_mm256_sub_ps(a, _mm256_max_ps(_mm256_sub_ps(zb, za), set(0))),
                                 _mm256_sub_ps(b, _mm256_max_ps(_mm256_sub_ps(za, zb), set(0))));
    const V depth = _mm256_max_ps(set(.002f), _mm256_min_ps(face, _mm256_mul_ps(set(.5f), _mm256_add_ps(a, b))));
    const V y = icbrt(depth), y2 = _mm256_mul_ps(y, y), y4 = _mm256_mul_ps(y2, y2);
    const V factor = _mm256_fmadd_ps(_mm256_mul_ps(set(4), _mm256_mul_ps(gdtn2, y4)), norm, set(1));
    const V slowed = _mm256_div_ps(_mm256_add_ps(speed, speed), _mm256_add_ps(set(1), _mm256_sqrt_ps(factor)));
    _mm256_store_ps(velocity, slowed);
    return _mm256_mul_ps(slowed, upstreamDepth(a, b, za, zb, speed));
}

inline void activeRows(World& w) {
    w.use.clear();
    w.rowStart.resize(w.br + 1);
    for (int by = 0; by < w.br; ++by) {
        w.rowStart[by] = int(w.use.size());
        for (int bx = 0; bx < w.bc; ++bx)
            if (w.live[by * w.bc + bx]) w.use.push_back(bx);
    }
    w.rowStart[w.br] = int(w.use.size());
}

inline void refresh(World& w, bool nudge) {
    w.measured = nudge;
    std::vector<uint8_t> wet((w.br + 2) * (w.bc + 2), 0);
    const __m256 tiny = set(0.002f), zero = _mm256_setzero_ps();
    for (int by = 0; by < w.br; by++)
        for (int bx = 0; bx < w.bc; bx++) {
            V any = zero;
            for (int y = 0; y < 8; y++) {
                int i = w.at(by * 8 + y, bx * 8);
                any = _mm256_or_ps(any, _mm256_cmp_ps(_mm256_load_ps(w.f[HE] + i), tiny, _CMP_GE_OQ));
                any = _mm256_or_ps(any, _mm256_cmp_ps(_mm256_load_ps(w.f[SRC] + i), zero, _CMP_GT_OQ));
                any = _mm256_or_ps(any, _mm256_cmp_ps(_mm256_add_ps(_mm256_load_ps(w.f[S] + i), _mm256_load_ps(w.f[M] + i)), set(1e-6f), _CMP_GT_OQ));
                any = _mm256_or_ps(any, _mm256_cmp_ps(_mm256_load_ps(w.f[LEVEL] + i), set(-1e8f), _CMP_GT_OQ));
                if (nudge) any = _mm256_or_ps(any, _mm256_cmp_ps(_mm256_load_ps(w.f[SEEN] + i), tiny, _CMP_GT_OQ));
            }
            wet[(by + 1) * (w.bc + 2) + bx + 1] = _mm256_movemask_ps(any) != 0;
        }
    w.front.clear();
    for (int by = 0; by < w.br; by++) {
        for (int bx = 0; bx < w.bc; bx++) {
            bool on = false;
            for (int dy = 0; dy < 3; dy++)
                for (int dx = 0; dx < 3; dx++) on |= wet[(by + dy) * (w.bc + 2) + bx + dx] != 0;
            uint8_t& was = w.live[by * w.bc + bx];
            if (was && !on)
                for (int y = 0; y < 8; y++)
                    for (int k : { Q, R, SQ, SR, MQ, MR, TAU, KT, FALL, TE, DS, DM, DDEP, DDS, EDDY, GAP, DROP, FEED, SPARE, SPIN, ROUGH, PUSHX, PUSHZ, DRAGX, DRAGZ, STIR, ROLLX, ROLLZ, SWEEP }) std::memset(w.f[k] + w.at(by * 8 + y, bx * 8), 0, 32);
            was = on;
            if (on && !wet[(by + 1) * (w.bc + 2) + bx + 1]) w.front.push_back(by * w.bc + bx);
        }
    }
    activeRows(w);
}

// Greimann's fraction of the sand flux in suspension. The rest rolls or
// hops along the bed. Fine mud stays in suspension while the water moves.
inline float suspendedSand(float shear, float fall) {
    if (!(shear > 0)) return 0;
    const float rouse = fall / (.4f * std::sqrt(shear / density));
    return std::min(1.f, 2.5f * std::exp(-rouse));
}

// van Rijn-Wu bed-load velocity and the HEC-RAS total-load correction.
// A grain in suspension moves with the water. Combine travel times for
// the two modes. This changes sand flux, never the amount already moving.
inline float sandSpeed(const World& w, const Params& p, int i) {
    const float h = w.f[H][i], shear = w.f[TE][i];
    // A new flood front or thin sheet has no previous bed shear estimate.
    if (!(h > .02f && shear > 0)) return 1;
    const float a = w.f[Q][i] + w.f[Q][i - 1], b = w.f[R][i] + w.f[R][i - w.stride];
    const float speed = .5f * std::sqrt(a * a + b * b) / h;
    // The mean current stalls in front of an obstacle, but the whirl there moves the sand on. The flow step keeps a cell
    // from sending out more sand than it holds.
    if (w.f[SWEEP][i] > speed) return std::min(4.f, w.f[SWEEP][i] / std::max(speed, .01f));
    const float share = suspendedSand(shear, p.ws);
    if (share >= 1) return 1;
    // Soulsby-Whitehouse threshold for already loose 0.25 mm quartz grains
    // in fresh water. The intact soil has a separate threshold for erosion.
    constexpr float critical = .16779f;
    const float bed = 1.64f * std::sqrt(heavy * gravity * grain * std::max(0.f, shear * grainShare(w, p, i) / critical - 1));
    return speed <= bed ? 1.f : bed / (share * bed + (1 - share) * speed);
}

// Eddies as wide as the water is deep mix a current with its neighbors at 0.15 times the depth and the friction velocity
// (van Prooijen and Uijttewaal 2002).
inline constexpr float stirring = .15f;
inline bool joined(const World& w, int i, int j) {
    const float a = w.f[H][i], b = w.f[H][j];
    return a > .02f && b > .02f && std::max(w.bed(i), w.bed(j)) < std::min(w.bed(i) + a, w.bed(j) + b);
}
// Sand doesn't follow the mean current exactly. Spiral flow slants the water at the bed toward the inside of a bend, and
// grains on a side slope roll downhill (Talmon and others 1995). Bars grow inside bends until the two balance. Leaves the
// velocity across the current in DS and DM.
inline void crossing(World& w, const Params& p, int i) {
    w.f[DS][i] = w.f[DM][i] = 0;
    const float h = w.f[H][i], shear = w.f[TE][i];
    if (!(h > .02f && shear > .1f && w.f[AZ][i] > 0)) return;
    const float x = .5f * (w.f[Q][i] + w.f[Q][i - 1]) / h, z = .5f * (w.f[R][i] + w.f[R][i - w.stride]) / h;
    const float speed = std::sqrt(x * x + z * z);
    if (!(speed > .05f)) return;
    const auto slope = [&](int d) {
        const bool a = joined(w, i, i - d), b = joined(w, i, i + d);
        const float rise = a && b ? .5f * (w.bed(i + d) - w.bed(i - d)) : b ? w.bed(i + d) - w.bed(i) : a ? w.bed(i) - w.bed(i - d) : 0;
        return std::clamp(rise / p.dx, -.6f, .6f);
    };
    // Rolling grains feel all of the slant. Suspended ones drift inward low in the water and outward near its surface.
    // Integrating both profiles over the depth leaves tanh(0.55 Rouse numbers) of the slant at the bed. The other factor
    // corrects slant(), which runs up to a third too high for this on a rough bed.
    const float share = suspendedSand(shear, p.ws), rolling = 1 - share;
    const float rouse = p.ws / (karman * std::sqrt(shear / density));
    const float drift = std::tanh(.55f * rouse) * std::max(0.f, 1.28f - 1.9f * friction(w, p, i));
    float across = (rolling + share * drift) * slant(w, p, i);
    const float pull = 9 * std::pow(grain / h, .3f) * std::sqrt(shear / (density * heavy * gravity * grain));
    across -= (slope(w.stride) * x - slope(1) * z) / (speed * pull);
    across *= w.f[AZ][i];
    w.f[DS][i] = -z * across;
    w.f[DM][i] = x * across;
}

// Split depth into a moving layer of at most `cap` and still water below it.
inline void layer(World& w, const Params& p) {
    std::atomic<bool> carrying{};
    const V cap = set(p.cap), zero = _mm256_setzero_ps();
    eachRow(w, [&](int by) {
        V loaded = zero;
        for (int y = by * 8; y < by * 8 + 8; y++)
            for (int u = w.rowStart[by]; u < w.rowStart[by + 1]; u++) {
                int i = w.at(y, w.use[u] * 8);
                V h = _mm256_load_ps(w.f[H] + i), lift = _mm256_max_ps(zero, _mm256_sub_ps(h, cap));
                _mm256_store_ps(w.f[LIFT] + i, lift);
                _mm256_store_ps(w.f[HE] + i, _mm256_sub_ps(h, lift));
                _mm256_store_ps(w.f[ZE] + i, _mm256_add_ps(w.beds(i), lift));
                V wet = _mm256_cmp_ps(h, set(1e-5f), _CMP_GT_OQ), d = _mm256_max_ps(h, set(1e-5f));
                loaded = any(loaded, any(_mm256_load_ps(w.f[S] + i), _mm256_load_ps(w.f[M] + i)));
                // Reuse the bed smoothing workspace for one flow interval.
                for (int k = i; k < i + 8; ++k) {
                    w.f[AZ][k] = sandSpeed(w, p, k);
                    crossing(w, p, k);
                    const float depth = w.f[H][k], stress = w.f[TE][k];
                    w.f[STIR][k] = stirring * depth * depth * std::sqrt(stress / density) / p.dx;
                    // Reserve h*D/dx for mixing in diagonal currents. Sand
                    // flux already includes its speed relative to the water.
                    const float mix = .5f * depth * depth * std::sqrt(stress / density) / p.dx;
                    w.f[ADEP][k] = mix;
                    w.f[ADS][k] = mix > 0 ? mix * suspendedSand(stress, p.ws) / std::max(w.f[AZ][k], .001f) : 0;
                }
                const V flux = _mm256_mul_ps(_mm256_load_ps(w.f[S] + i), _mm256_load_ps(w.f[AZ] + i));
                _mm256_store_ps(w.f[C] + i, _mm256_and_ps(wet, _mm256_div_ps(flux, d)));
                _mm256_store_ps(w.f[CM] + i, _mm256_and_ps(wet, _mm256_div_ps(_mm256_load_ps(w.f[M] + i), d)));
            }
        if (!none(loaded)) carrying = true;
    });
    w.hasLoad = carrying;
    // Sand crosses a face only where water connects the two beds. Four faces together stay under a fifth of a cell per step.
    // The drag on a face counts the walls alongside the current: a deep slot has far more wall than bed.
    const float most = .05f / p.dtmax;
    eachRow(w, [&](int by) {
        for (int y = by * 8; y < by * 8 + 8; y++)
            for (int u = w.rowStart[by]; u < w.rowStart[by + 1]; u++)
                for (int i = w.at(y, w.use[u] * 8), e = i + 8; i < e; ++i) {
                    const auto face = [&](const float* speed, int j) {
                        const float mean = .5f * (speed[i] + speed[j]);
                        return mean != 0 && joined(w, i, j) ? std::clamp(mean, -most, most) : 0.f;
                    };
                    w.f[ROLLX][i] = face(w.f[DS], i + 1);
                    w.f[ROLLZ][i] = face(w.f[DM], i + w.stride);
                    const auto drag = [&](int d, int t) {
                        // Manning's friction depends on the hydraulic radius: the area over the length of the wet bed.
                        const float longer = 1 + .5f * (walls(w, i, t, p.dx) + walls(w, i + d, t, p.dx)) / p.dx;
                        return (1 + .5f * (w.f[ROUGH][i] + w.f[ROUGH][i + d])) * (longer > 1 ? longer * std::cbrt(longer) : 1) - 1;
                    };
                    w.f[DRAGX][i] = drag(1, w.stride);
                    w.f[DRAGZ][i] = drag(w.stride, 1);
                }
    });
}

// A face can wet at most one new column per substep. Every eight substeps, give
// the front another block to flow into. Both sides of each face must update.
template<class Wet>
inline void expand(World& w, Wet wet) {
    const size_t count = w.front.size();
    size_t keep = 0;
    for (size_t k = 0; k < count; ++k) {
        const int b = w.front[k], by = b / w.bc, bx = b % w.bc;
        if (!wet(b)) {
            w.front[keep++] = b;
            continue;
        }
        for (int y = std::max(0, by - 1); y <= std::min(w.br - 1, by + 1); ++y)
            for (int x = std::max(0, bx - 1); x <= std::min(w.bc - 1, bx + 1); ++x) {
                const int next = y * w.bc + x;
                if (w.live[next]) continue;
                w.live[next] = 1;
                w.front.push_back(next);
                // Newly active blocks were dry at the start. Preserve their residual films
                // and refresh their bed elevations, including any recent player edits.
                for (int r = 0; r < 8; ++r) {
                    const int i = w.at(y * 8 + r, x * 8);
                    _mm256_store_ps(w.f[ZE] + i, w.beds(i));
                    std::memcpy(w.f[HE] + i, w.f[H] + i, 8 * sizeof(float));
                    for (int f : {LIFT, C, CM, ADEP, ADS}) std::memset(w.f[f] + i, 0, 8 * sizeof(float));
                    _mm256_store_ps(w.f[AZ] + i, set(1));
                }
            }
    }
    if (w.front.size() > count) activeRows(w);
    w.front.erase(w.front.begin() + keep, w.front.begin() + count);
}

inline void expand(World& w) {
    expand(w, [&](int b) {
        const int by = b / w.bc, bx = b % w.bc;
        V deep = _mm256_setzero_ps();
        for (int y = 0; y < 8; ++y) deep = _mm256_max_ps(deep, _mm256_load_ps(w.f[HE] + w.at(by * 8 + y, bx * 8)));
        return _mm256_movemask_ps(_mm256_cmp_ps(deep, set(.002f), _CMP_GE_OQ)) != 0;
    });
}

// Only share a path if the current crosses both faces in the same direction.
inline V through(V a, V b) {
    const V pos = _mm256_max_ps(set(0), _mm256_min_ps(a, b));
    const V neg = _mm256_min_ps(set(0), _mm256_max_ps(a, b));
    return _mm256_or_ps(pos, neg);
}

// Sending two independent loads along X and Z makes a diagonal stream
// disperse soil sideways. Route some of the X load through the outgoing
// Z face and some of the Z load through the outgoing X face. Each face
// can contribute to one path at either end. Give each at most half its
// discharge so no cell spends the same sediment twice. Water fluxes stay unchanged.
inline void carryDiagonally(World& w, int i) {
    const int st = w.stride;
    const float *q = w.f[Q], *r = w.f[R];
    const V zero = set(0), sign = set(-0.f);
    const V x = through(_mm256_loadu_ps(q + i - 1), _mm256_load_ps(q + i));
    const V z = through(_mm256_load_ps(r + i - st), _mm256_load_ps(r + i));
    const V ax = _mm256_andnot_ps(sign, x), az = _mm256_andnot_ps(sign, z);
    const V common = _mm256_mul_ps(set(.5f), _mm256_min_ps(ax, az));
    if (none(common)) return;
    // For through discharges a and b, sending 2d diagonally leaves
    // transverse diffusivity dx*a*b*(a+b-4d)/(2*h*(a*a+b*b)).
    // Reserve the share that turbulent mixing would have dispersed.
    const V quarter = _mm256_mul_ps(set(.25f), _mm256_add_ps(ax, az));
    const V norm2 = _mm256_fmadd_ps(ax, ax, _mm256_mul_ps(az, az));
    const V twiceProduct = _mm256_mul_ps(set(2), _mm256_mul_ps(ax, az));
    const V factor = _mm256_div_ps(norm2, _mm256_max_ps(set(1e-12f), twiceProduct));
    // Half the smaller discharge can't cancel all the spread between the
    // grid axis and the diagonal. The rest is spread across the weaker
    // axis, so take it back there, one cell upstream.
    const V major = _mm256_max_ps(ax, az), minor = _mm256_add_ps(common, common);
    const V slope = _mm256_div_ps(minor, _mm256_max_ps(set(1e-12f), major));
    const V rest = _mm256_mul_ps(common, _mm256_sub_ps(set(1), slope)), spread = _mm256_fmadd_ps(slope, slope, set(1));
    const V spare = _mm256_mul_ps(set(.5f), _mm256_sub_ps(major, minor)), zLeads = _mm256_cmp_ps(az, ax, _CMP_GT_OQ);
    const auto turn = [&](const float* a, float* fx, float* fz, const float* mix) {
        const V wanted = _mm256_fnmadd_ps(factor, _mm256_load_ps(mix + i), quarter);
        const V diag = _mm256_min_ps(common, _mm256_max_ps(zero, wanted));
        const V here = _mm256_load_ps(a + i);
        const V fromX = _mm256_blendv_ps(_mm256_loadu_ps(a + i - 1), _mm256_loadu_ps(a + i + 1), x);
        const V fromZ = _mm256_blendv_ps(_mm256_load_ps(a + i - st), _mm256_load_ps(a + i + st), z);
        V dx = _mm256_mul_ps(diag, _mm256_sub_ps(fromZ, here));
        V dz = _mm256_mul_ps(diag, _mm256_sub_ps(fromX, here));
        const V sharpen = _mm256_max_ps(zero, _mm256_fnmadd_ps(spread, _mm256_load_ps(mix + i), rest));
        if (!none(sharpen)) {
            const V nw = _mm256_loadu_ps(a + i - st - 1), ne = _mm256_loadu_ps(a + i - st + 1);
            const V sw = _mm256_loadu_ps(a + i + st - 1), se = _mm256_loadu_ps(a + i + st + 1);
            const V top = _mm256_blendv_ps(nw, ne, x), bottom = _mm256_blendv_ps(sw, se, x);
            const V behind = _mm256_blendv_ps(top, bottom, z);
            const V ahead = _mm256_blendv_ps(_mm256_blendv_ps(bottom, top, z),
                                             _mm256_blendv_ps(_mm256_blendv_ps(ne, nw, x), _mm256_blendv_ps(se, sw, x), z), zLeads);
            const V from = _mm256_blendv_ps(fromX, fromZ, zLeads);
            const V u = _mm256_sub_ps(from, behind), v = _mm256_sub_ps(ahead, from);
            const V side = _mm256_and_ps(sign, u), au = _mm256_andnot_ps(sign, u), av = _mm256_xor_ps(side, v);
            // Limit the slope so a sharp edge can't overshoot, then spend no
            // more than this cell passes on from the cell upstream.
            const V low = _mm256_min_ps(au, av), mean = _mm256_mul_ps(set(.5f), _mm256_add_ps(au, av));
            const V size = _mm256_mul_ps(sharpen, _mm256_max_ps(zero, _mm256_min_ps(_mm256_add_ps(low, low), mean)));
            const V change = _mm256_blendv_ps(_mm256_min_ps(size, _mm256_mul_ps(spare, from)),
                                              _mm256_sub_ps(zero, _mm256_min_ps(size, _mm256_mul_ps(diag, from))), side);
            dx = _mm256_add_ps(dx, _mm256_and_ps(zLeads, change));
            dz = _mm256_add_ps(dz, _mm256_andnot_ps(zLeads, change));
        }
        const auto update = [&](float* out, int d, V velocity, V change) {
            _mm256_store_ps(out, _mm256_add_ps(_mm256_load_ps(out), _mm256_blendv_ps(change, zero, velocity)));
            _mm256_storeu_ps(out - d, _mm256_sub_ps(_mm256_loadu_ps(out - d), _mm256_blendv_ps(zero, change, velocity)));
        };
        update(fx + i, 1, x, dx);
        update(fz + i, st, z, dz);
    };
    turn(w.f[C], w.f[SQ], w.f[SR], w.f[ADS]);
    turn(w.f[CM], w.f[MQ], w.f[MR], w.f[ADEP]);
}

inline int substeps(const World& w, const Params& p, float seconds) {
    // The fastest wave sets the step.
    float deep = 0.1f;
    for (int by = 0; by < w.br; by++)
        for (int u = w.rowStart[by]; u < w.rowStart[by + 1]; u++)
            for (int y = by * 8; y < by * 8 + 8; y++)
                for (int i = w.at(y, w.use[u] * 8), e = i + 8; i < e; i++) deep = std::max(deep, w.f[HE][i]);
    float dt = std::min(0.5f * p.dx / std::sqrt(gravity * deep), p.dtmax * p.dx);
    // Water must not cross more than about half a cell per step. Ignore the fastest 5% of moving cells.
    long long moving = 0, over[2] = { 0, 0 };
    const V some = set(0.3f), limit1 = set(0.35f * p.dx / dt), limit2 = set(.7f * p.dx / dt);
    for (int by = 0; by < w.br; by++)
        for (int u = w.rowStart[by]; u < w.rowStart[by + 1]; u++)
            for (int y = by * 8; y < by * 8 + 8; y++) {
                int i = w.at(y, w.use[u] * 8);
                V d = _mm256_max_ps(_mm256_load_ps(w.f[HE] + i), set(0.05f)), a = _mm256_load_ps(w.f[Q] + i), b = _mm256_load_ps(w.f[R] + i);
                V v = _mm256_div_ps(_mm256_sqrt_ps(_mm256_fmadd_ps(a, a, _mm256_mul_ps(b, b))), d);
                moving += _mm_popcnt_u32(_mm256_movemask_ps(_mm256_cmp_ps(v, some, _CMP_GT_OQ)));
                over[0] += _mm_popcnt_u32(_mm256_movemask_ps(_mm256_cmp_ps(v, limit1, _CMP_GT_OQ)));
                over[1] += _mm_popcnt_u32(_mm256_movemask_ps(_mm256_cmp_ps(v, limit2, _CMP_GT_OQ)));
            }
    if (over[1] * 20 > moving) dt /= 3;
    else if (over[0] * 20 > moving) dt /= 2;
    // A dam break can start with no horizontal motion. Resolve the
    // first gravity wave before its speed appears in the discharge.
    dt = std::min(dt, .35f * p.dx / std::sqrt(gravity * deep));
    return (int)std::ceil(seconds / dt);
}

inline void flow(World& w, const Params& p, float seconds, bool nudge) {
    if (w.use.empty()) return;
    const int n = substeps(w, p, seconds);
    const float dt = seconds / n;
    w.dt = dt;
    w.steps += n;
    const V gdt = set(gravity * dt / p.dx), gdtn2 = set(gravity * dt * p.n2);
    const V one = set(1), vdt = set(dt / p.dx), wide = set(p.dx), zero = set(0), tiny = set(1e-5f);
    // Short steep reaches can run faster than the speeds that set dt.
    // Limit travel there before the donor empties into a single grid line.
    const V fastest = set(.45f * p.dx / dt), lim = set(std::min(p.share, .7f) * p.dx / dt);
    const V band = set(p.band), pull = set(dt / p.pull), sign = set(-0.f);
    float *h = w.f[HE], *z = w.f[ZE], *q = w.f[Q], *r = w.f[R], *sq = w.f[SQ], *sr = w.f[SR], *c = w.f[C], *s = w.f[S], *mq = w.f[MQ], *mr = w.f[MR], *cm = w.f[CM], *m = w.f[M], *src = w.f[SRC], *lift = w.f[LIFT], *keep = w.f[KEEP];
    const int st = w.stride;
    velocities(w, fastest);
    for (int k = 0; k < n; k++) {
        if (k && k % 8 == 0) expand(w);
        // Predict one block row ahead, before its neighboring velocities
        // change. Apply drag here and update water one block row behind.
        momentum(w, 0, vdt, gdt, fastest, p.dx);
        for (int by = 0; by <= w.br; by++) {
            if (by + 1 < w.br) momentum(w, by + 1, vdt, gdt, fastest, p.dx);
            if (by < w.br)
                for (int y = by * 8; y < by * 8 + 8; y++)
                    for (int u = w.rowStart[by]; u < w.rowStart[by + 1]; u++) {
                        int i = w.at(y, w.use[u] * 8);
                        V h0 = _mm256_load_ps(h + i), z0 = _mm256_load_ps(z + i);
                        if (none(any(h0, any(_mm256_loadu_ps(h + i + 1), _mm256_load_ps(h + i + st))))) {
                            _mm256_store_ps(w.f[DS] + i, zero);
                            _mm256_store_ps(w.f[DM] + i, zero);
                            _mm256_store_ps(q + i, zero);
                            _mm256_store_ps(r + i, zero);
                            continue;
                        }
                        const float *vx = w.f[DDEP] + i, *vz = w.f[DDS] + i;
                        const auto friction = [&](int k) { return _mm256_fmadd_ps(gdtn2, _mm256_load_ps(w.f[k] + i), gdtn2); };
                        _mm256_store_ps(q + i, drag(h0, _mm256_loadu_ps(h + i + 1), z0, _mm256_loadu_ps(z + i + 1),
                                                    vx, vz, 1, st, friction(DRAGX), w.f[DS] + i));
                        _mm256_store_ps(r + i, drag(h0, _mm256_load_ps(h + i + st), z0, _mm256_load_ps(z + i + st),
                                                    vz, vx, st, 1, friction(DRAGZ), w.f[DM] + i));
                    }
            // Share of the planned outflow that each cell's water can cover. Where sand outruns the water, thin it so that a
            // cell keeps a fifth of it for the drift sideways.
            if (by < w.br)
                for (int y = by * 8; y < by * 8 + 8; y++)
                    for (int u = w.rowStart[by]; u < w.rowStart[by + 1]; u++) {
                        int i = w.at(y, w.use[u] * 8);
                        if (none(any(any(_mm256_load_ps(q + i), _mm256_loadu_ps(q + i - 1)), any(_mm256_load_ps(r + i), _mm256_load_ps(r + i - st))))) continue;
                        V o = _mm256_sub_ps(_mm256_max_ps(_mm256_load_ps(q + i), zero), _mm256_min_ps(_mm256_loadu_ps(q + i - 1), zero));
                        o = _mm256_add_ps(o, _mm256_sub_ps(_mm256_max_ps(_mm256_load_ps(r + i), zero), _mm256_min_ps(_mm256_load_ps(r + i - st), zero)));
                        const V kept = _mm256_min_ps(one, _mm256_div_ps(_mm256_mul_ps(lim, _mm256_load_ps(h + i)), _mm256_max_ps(o, set(1e-9f)))), sand = _mm256_load_ps(c + i);
                        _mm256_store_ps(keep + i, kept);
                        const V leaving = _mm256_mul_ps(_mm256_mul_ps(_mm256_mul_ps(vdt, o), kept), sand);
                        _mm256_store_ps(c + i, _mm256_mul_ps(sand, _mm256_min_ps(one, _mm256_div_ps(_mm256_mul_ps(set(.79f), _mm256_load_ps(s + i)), _mm256_max_ps(leaving, set(1e-12f))))));
                    }
            const int block = by - 1;
            if (block < 0) continue;
            // The next row can still change the sediment flux on its north face.
            // Keep the old concentrations until every neighbor has read them.
            const int end = by * 8 + (by == w.br);
            for (int row = block * 8; row < end; ++row) {
                if (row < w.br * 8)
                    for (int u = w.rowStart[block]; u < w.rowStart[block + 1]; u++) {
                        int i = w.at(row, w.use[u] * 8);
                        if (none(any(_mm256_load_ps(q + i), _mm256_load_ps(r + i)))) {
                            for (float* f : { sq, sr, mq, mr }) _mm256_store_ps(f + i, zero);
                            continue;
                        }
                        V k0 = _mm256_load_ps(keep + i), c0 = _mm256_load_ps(c + i), m0 = _mm256_load_ps(cm + i), v = _mm256_load_ps(q + i);
                        const V moving = any(_mm256_cmp_ps(v, zero, _CMP_NEQ_OQ), _mm256_cmp_ps(_mm256_load_ps(r + i), zero, _CMP_NEQ_OQ));
                        const auto across = [&](const float* roll, int d) {
                            const V speed = _mm256_and_ps(moving, _mm256_load_ps(roll + i));
                            return _mm256_mul_ps(speed, _mm256_blendv_ps(_mm256_load_ps(s + i), _mm256_loadu_ps(s + i + d), speed));
                        };
                        const V scaleX = _mm256_blendv_ps(k0, _mm256_loadu_ps(keep + i + 1), v);
                        _mm256_store_ps(w.f[DS] + i, _mm256_mul_ps(scaleX, _mm256_load_ps(w.f[DS] + i)));
                        v = _mm256_mul_ps(v, scaleX);
                        _mm256_store_ps(q + i, v);
                        _mm256_store_ps(sq + i, _mm256_fmadd_ps(v, _mm256_blendv_ps(c0, _mm256_loadu_ps(c + i + 1), v), across(w.f[ROLLX], 1)));
                        _mm256_store_ps(mq + i, _mm256_mul_ps(v, _mm256_blendv_ps(m0, _mm256_loadu_ps(cm + i + 1), v)));
                        v = _mm256_load_ps(r + i);
                        const V scaleZ = _mm256_blendv_ps(k0, _mm256_load_ps(keep + i + st), v);
                        _mm256_store_ps(w.f[DM] + i, _mm256_mul_ps(scaleZ, _mm256_load_ps(w.f[DM] + i)));
                        v = _mm256_mul_ps(v, scaleZ);
                        _mm256_store_ps(r + i, v);
                        _mm256_store_ps(sr + i, _mm256_fmadd_ps(v, _mm256_blendv_ps(c0, _mm256_load_ps(c + i + st), v), across(w.f[ROLLZ], st)));
                        _mm256_store_ps(mr + i, _mm256_mul_ps(v, _mm256_blendv_ps(m0, _mm256_load_ps(cm + i + st), v)));
                        if (w.hasLoad) carryDiagonally(w, i);
                    }
                if (!row) continue;
                const int y = row - 1, b = y / 8;
                for (int u = w.rowStart[b]; u < w.rowStart[b + 1]; u++) {
                    int bx = w.use[u], i = w.at(y, bx * 8);
                    V here = any(any(_mm256_load_ps(h + i), any(_mm256_load_ps(s + i), _mm256_load_ps(m + i))), any(any(_mm256_load_ps(q + i), _mm256_loadu_ps(q + i - 1)), any(_mm256_load_ps(r + i), _mm256_load_ps(r + i - st))));
                    here = any(here, _mm256_load_ps(src + i));
                    if (nudge) here = any(here, _mm256_load_ps(w.f[SEEN] + i));
                    if (none(here) && !w.special[b * w.bc + bx]) continue;
                    V dv = _mm256_sub_ps(_mm256_add_ps(_mm256_fmadd_ps(wide, _mm256_load_ps(src + i), _mm256_loadu_ps(q + i - 1)), _mm256_load_ps(r + i - st)), _mm256_add_ps(_mm256_load_ps(q + i), _mm256_load_ps(r + i)));
                    V dc = _mm256_sub_ps(_mm256_add_ps(_mm256_loadu_ps(sq + i - 1), _mm256_load_ps(sr + i - st)), _mm256_add_ps(_mm256_load_ps(sq + i), _mm256_load_ps(sr + i)));
                    V dcm = _mm256_sub_ps(_mm256_add_ps(_mm256_loadu_ps(mq + i - 1), _mm256_load_ps(mr + i - st)), _mm256_add_ps(_mm256_load_ps(mq + i), _mm256_load_ps(mr + i)));
                    V a = _mm256_fmadd_ps(vdt, dv, _mm256_load_ps(h + i)), so = _mm256_max_ps(zero, _mm256_fmadd_ps(vdt, dc, _mm256_load_ps(s + i)));
                    V mo = _mm256_max_ps(zero, _mm256_fmadd_ps(vdt, dcm, _mm256_load_ps(m + i)));
                    V li = _mm256_load_ps(lift + i);
                    if (nudge) {
                        const V target = _mm256_add_ps(_mm256_load_ps(w.f[SEEN] + i), _mm256_load_ps(w.f[OFFSET] + i));
                        V e = _mm256_sub_ps(_mm256_sub_ps(target, li), a);
                        V apart = _mm256_cmp_ps(_mm256_andnot_ps(sign, e), band, _CMP_GT_OQ);
                        a = _mm256_add_ps(a, _mm256_and_ps(apart, _mm256_mul_ps(e, pull)));
                    }
                    a = _mm256_max_ps(a, zero);
                    if (w.special[b * w.bc + bx]) {  // Open edges and level springs.
                        alignas(32) float A[8], SO[8], MO[8];
                        _mm256_store_ps(A, a);
                        _mm256_store_ps(SO, so);
                        _mm256_store_ps(MO, mo);
                        for (int j = 0; j < 8; j++) {
                            float full = A[j] + lift[i + j], lose = 0, e = w.f[EDGE][i + j], lv = w.f[LEVEL][i + j];
                            if (e > 0 && full > 0.002f) lose = std::min(full * std::cbrt(full * full) * std::sqrt(e / p.n2) * dt / p.dx, 0.25f * A[j]);
                            if (lv > -1e8f) {
                                float want = std::max(0.f, lv - z[i + j]);
                                if (want < A[j]) lose = std::max(lose, A[j] - want); else A[j] = want;
                            }
                            if (lose > 0 && full > 0) {
                                const float share = std::min(1.f, lose / full), mud = share * MO[j];
                                const float part = share * SO[j] * (lv > -1e8f ? 1.f : w.f[AZ][i + j]);
                                SO[j] -= part;
                                MO[j] -= mud;
                                w.carryOut(i + j, double(part) + mud);
                                A[j] -= std::min(lose, A[j]);
                            }
                        }
                        a = _mm256_load_ps(A);
                        so = _mm256_load_ps(SO);
                        mo = _mm256_load_ps(MO);
                    }
                    _mm256_store_ps(h + i, a);
                    _mm256_store_ps(s + i, so);
                    _mm256_store_ps(m + i, mo);
                    // Concentrations for the next flow step.
                    V full = _mm256_add_ps(a, li);
                    if (none(full)) { _mm256_store_ps(c + i, zero); _mm256_store_ps(cm + i, zero); continue; }
                    V wet = _mm256_cmp_ps(full, tiny, _CMP_GT_OQ), d = _mm256_max_ps(full, tiny);
                    const V flux = _mm256_mul_ps(so, _mm256_load_ps(w.f[AZ] + i));
                    _mm256_store_ps(c + i, _mm256_and_ps(wet, _mm256_div_ps(flux, d)));
                    _mm256_store_ps(cm + i, _mm256_and_ps(wet, _mm256_div_ps(mo, d)));
                }
            }
        }
    }
    expand(w);
    for (int by = 0; by < w.br; by++)
        for (int y = by * 8; y < by * 8 + 8; y++)
            for (int u = w.rowStart[by]; u < w.rowStart[by + 1]; u++) {
                int i = w.at(y, w.use[u] * 8);
                _mm256_store_ps(w.f[H] + i, _mm256_add_ps(_mm256_load_ps(h + i), _mm256_load_ps(lift + i)));
            }
}

// ---- Bed change. One call covers p.tick seconds.

// How much soil the water can carry, as a share of its volume. The mean flow carries up to `cmax`. Turbulence lifts more,
// at the same rate per pascal, up to four times `cmax` (20% by volume, where flow turns hyperconcentrated).
inline float capacity(const World& w, const Params& p, int i) {
    const float tau = std::min(w.f[TAU][i], w.f[TE][i]), extra = w.f[TE][i] - tau + w.f[SPARE][i];
    return p.cmax * (std::clamp((tau - 1) / p.taufull, 0.f, 1.f) + std::min(extra / p.taufull, 3.f));
}
inline float room(const World& w, const Params& p, int i) {
    float cap = capacity(w, p, i), h = w.f[H][i];
    return cap > 0 && h > 0.02f ? std::max(0.f, 1 - (w.f[S][i] + w.f[M][i]) / h / cap) : 0;
}
inline float natural(const World& w, int i) {
    return w.f[K][i] <= 0 ? 0 : std::max(0.f, w.bed(i) - w.f[DEP][i] - w.f[ZMIN][i]);
}
// Keep simulating a receding current, but don't scour a channel that the
// player has already drained. The moving layer can lag the game by seconds.
inline float contactDepth(const World& w, int i) {
    return w.measured ? std::min(w.f[H][i], w.f[SEEN][i] + w.f[OFFSET][i]) : w.f[H][i];
}

// Allow several bed updates while the game writes earlier ones. A fixed
// 10 cm backlog stalled deep channels after a single update, one block at a time.
inline float backlog(const World& w, const Params& p, int i) {
    return std::max(p.hold, .25f * contactDepth(w, i));
}
// Pending deposits still need room. A layer already on the ground
// counts in the bed elevation and must not use that room a second time.
inline float fillSpace(const World& w, int i) {
    return std::max(0.f, .5f * contactDepth(w, i) - std::max(0.f, w.f[ACC][i]));
}
struct Wear {
    float rate{}, sandy{}, gravel{}; // Net lowering rate, sand fraction and gravel left per unit of mobile soil.
};

// Average the erosion caused by the current, after testing each soil's own
// threshold. Averaging the thresholds would protect sand beside strong clay.
inline Wear wear(const World& w, const Params& p, int i, float shear) {
    if (!(w.f[K][i] > 0)) return {};
    const float bare = std::max(0.f, 1 - w.f[LAG][i] / p.armor);
    if (!w.portions.empty()) {
        const auto it = w.portions.find(i);
        if (it != w.portions.end()) {
            float net = 0, sand = 0, gravel = 0;
            for (const auto& soil : it->second) {
                const float raw = soil.weight * excess(shear, soil.threshold) * (soil.mix ? bare : 1);
                const float left = soil.mix ? raw * p.coarse : 0;
                gravel += left;
                net += raw - left;
                sand += (raw - left) * soil.sandy;
            }
            return net > 0 ? Wear{w.f[K][i] * net, sand / net, gravel / net} : Wear{};
        }
    }
    const float rate = w.f[K][i] * excess(shear, w.f[TC][i]);
    if (!(rate > 0)) return {};
    if (w.f[MIX][i] > 0)
        return {rate * bare * (1 - p.coarse), w.f[SAND][i], p.coarse / (1 - p.coarse)};
    return {rate, w.f[SAND][i], 0};
}

// A narrow current can cross one side of a flow cell without reaching the
// opposite bank. Scale the wetted face down if the modeled flow recedes.
inline float bankDepth(const World& w, int bank, int water) {
    const float depth = contactDepth(w, water);
    if (!w.measured || w.faces.empty() || depth <= .002f) return depth;
    const int side = bank == water - 1 ? 0 : bank == water + 1 ? 1 : bank < water ? 2 : 3;
    const uint16_t mm = w.faces[water].mm[side];
    if (mm == 65535) return depth;
    return mm * .001f * std::min(1.f, depth / w.f[SEEN][water]);
}

// The force on the side of a step. Water works on a dry bank at its foot, and on a drowned ledge from both ends.
inline float sideForce(const World& w, int bank, int water) {
    return contactDepth(w, bank) > .05f ? .5f * (w.f[TE][bank] + w.f[TE][water]) : w.f[TE][water];
}

inline float bankDemand(const World& w, const Params& p, int i, int j) {
    if (contactDepth(w, j) < .05f || w.f[ACC][i] < -p.hold || !w.accepts(i, -1)) return 0;
    const float face = bankDepth(w, i, j);
    if (face < .05f) return 0;
    const float tall = w.bed(i) - w.bed(j);
    if (tall < 0.1f || tall > 1e5f) return 0;
    bool loose = w.f[DEP][i] > 0.01f;
    const float shear = sideForce(w, i, j), have = loose ? w.f[DEP][i] : natural(w, i);
    const float rate = loose ? p.kdep * excess(shear, p.tcdep) : wear(w, p, i, shear).rate;
    // Shear acts on the submerged face. The game handles collapse of the dry bank.
    float wet = std::min(tall, face);
    // The bed step already lowers a drowned slope. Only a face too steep for that wears back sideways as well.
    if (contactDepth(w, i) > .05f) wet *= std::clamp((tall / p.dx - .4f) / .4f, 0.f, 1.f);
    return std::min(p.side * rate * room(w, p, j) * wet / p.dx * p.tick, have);
}
// The four faces share one bank. Compute the same flux from either side without depending on sweep order.
inline float bank(const World& w, const Params& p, int i, int j) {
    const float ask = bankDemand(w, p, i, j);
    if (!(ask > 0)) return 0;
    const bool loose = w.f[DEP][i] > .01f;
    const float have = loose ? w.f[DEP][i] : natural(w, i);
    float offered = 0, requested = 0;
    for (int side : {-1, 1, -w.stride, w.stride}) {
        offered += bankDemand(w, p, i, i + side);
        requested += bankDemand(w, p, j + side, j);
    }
    const float free = std::max(0.f, capacity(w, p, j) * w.f[H][j] - w.f[S][j] - w.f[M][j]);
    return ask * std::min({1.f, std::min(have, .25f) / offered, free / requested});
}

// Thin, slow water can't hold what it carries. Thin, fast water, as at the lip of a drop, carries it on.
inline bool stalled(const World& w, int i) {
    const float h = w.f[H][i];
    if (h > 0.02f || !(w.f[S][i] + w.f[M][i] > 0)) return false;
    const float a = w.f[Q][i] + w.f[Q][i - 1], b = w.f[R][i] + w.f[R][i - w.stride];
    return !(h > 0.002f) || 0.5f * std::sqrt(a * a + b * b) < trickle * h;
}
// A drying film sheds its load into the connected channels in proportion to
// their depth. An elevated pool across a dry ledge can't take that load.
inline float channel(const World& w, int i, int j) {
    const float depth = w.f[H][j];
    return depth > .02f && w.bed(j) <= w.bed(i) + w.f[H][i] ? depth : 0;
}
inline float channels(const World& w, int i) {
    return channel(w, i, i - 1) + channel(w, i, i + 1) +
           channel(w, i, i - w.stride) + channel(w, i, i + w.stride);
}

// How far the bed may drop where water leaves the map. The river beyond the map wears down too, but nothing models it, so
// the exit follows the river on the map: over its last 8 m the bed falls at most as steeply as before that, within 1% to
// 10%. The gentler of the slopes over 8 m and 32 m counts, so that a step that wears its way upstream doesn't. Without
// this, the exit wears down to the gravel line at once and leaves a waterfall at the edge.
inline float spare(const World& w, const Params& p, int y, int x) {
    const bool rows = y == 0 || y == w.rows - 1;
    const int i = w.at(y, x), in = (rows ? w.stride : 1) * ((rows ? y : x) == 0 ? 1 : -1), most = (rows ? w.rows : w.cols) - 1;
    const auto bed = [&](int cells) { return w.bed(i + std::min(cells, most) * in); };
    const float behind = bed(8), slope = std::min((bed(16) - behind) / 8, (bed(40) - behind) / 32) / p.dx;
    return std::max(0.f, bed(0) - behind + 8 * p.dx * std::clamp(slope, spill, 0.1f));
}

// Turbulent eddies exchange sediment across the current, even on reaches
// aligned with the grid. Use D = 0.5 h u* (Schmidt number 1), less the
// diffusion already supplied by upstream differencing along each face.
// Each face exchanges the same volume in both directions. Only the water
// column common to both sides can mix across a ledge or a receding bank.
inline void mixSuspended(World& w, const Params& p) {
    const auto cells = [&](auto visit) {
        for (int by = 0; by < w.br; ++by)
            for (int u = w.rowStart[by]; u < w.rowStart[by + 1]; ++u) {
                const int a = w.at(by * 8, w.use[u] * 8);
                for (int y = 0; y < 8; ++y)
                    for (int i = a + y * w.stride, end = i + 8; i < end; ++i) visit(i);
            }
    };
    // These work arrays are free between the flow step and the bed step.
    float *sand = w.f[S], *mud = w.f[M], *ds = w.f[DS], *dm = w.f[DM];
    cells([&](int i) { ds[i] = dm[i] = 0; });
    const float scale = p.tick / (p.dx * p.dx);
    cells([&](int i) {
        const float a = contactDepth(w, i);
        if (!(a > .002f)) return;
        const auto across = [&](int j, float discharge) {
            const float b = contactDepth(w, j);
            if (!(b > .002f) || !(sand[i] + sand[j] + mud[i] + mud[j] > 0)) return;
            const float step = w.bed(j) - w.bed(i);
            const float shared = std::min(a - std::max(0.f, step), b + std::min(0.f, step));
            if (!(shared > .002f)) return;
            const float stress = .5f * (w.f[TE][i] + w.f[TE][j]);
            const float speed = std::abs(discharge) / shared;
            const float artificial = .5f * speed * std::max(0.f, p.dx - speed * w.dt);
            const float turbulent = .5f * shared * std::sqrt(stress / density);
            const float diffuse = turbulent - artificial;
            if (!(diffuse > 0)) return;
            // Four neighbors together can take at most 80% of either load.
            const float volume = shared * std::min(.2f, scale * diffuse);
            const float first = volume / w.f[H][i], second = volume / w.f[H][j];
            // Eddies act on the suspended fraction. Neglect lateral dispersion
            // of grains in contact with the bed at this grid spacing.
            const float share = suspendedSand(stress, p.ws);
            const float mixed = shared * std::min(.2f, scale * std::max(0.f, share * turbulent - artificial));
            const float s = mixed * (sand[i] / w.f[H][i] - sand[j] / w.f[H][j]);
            const float m = first * mud[i] - second * mud[j];
            ds[i] -= s, ds[j] += s;
            dm[i] -= m, dm[j] += m;
        };
        across(i + 1, w.f[Q][i]);
        across(i + w.stride, w.f[R][i]);
    });
    cells([&](int i) { sand[i] += ds[i], mud[i] += dm[i]; });
}

inline void plan(World& w, const Params& p) {
    w.carry = std::max(w.carry, p.cmax);
    mixSuspended(w, p);
    const int nb[4] = { -1, 1, -w.stride, w.stride };
    eachRow(w, [&](int by) {
        for (int u = w.rowStart[by]; u < w.rowStart[by + 1]; u++) {
            // Calm water with no soil in it, next to calm water, has nothing to do.
            V busy = _mm256_setzero_ps();
            int corner = w.at(by * 8, w.use[u] * 8);
            for (int y = -1; y < 9; y++) {
                int i = corner + y * w.stride;
                // A drying film can send its load across any of the four block edges.
                for (int o : { -1, 0, 1 }) {
                    busy = _mm256_or_ps(busy, _mm256_cmp_ps(_mm256_loadu_ps(w.f[TE] + i + o), set(1), _CMP_GT_OQ));
                    const V load = _mm256_add_ps(_mm256_loadu_ps(w.f[S] + i + o), _mm256_loadu_ps(w.f[M] + i + o));
                    busy = _mm256_or_ps(busy, _mm256_cmp_ps(load, set(1e-6f), _CMP_GT_OQ));
                }
            }
            bool go = _mm256_movemask_ps(busy) != 0;
            for (int y = 0; y < 8; y++)
                for (int x = 0; x < 8; x++) {
                    int i = corner + y * w.stride + x;
                    float dz = 0, ds = 0, dm = 0, dd = 0, dds = 0, dl = 0;
                    if (go && w.f[Z][i] < 1e5f) {
                        float h = w.f[H][i], s = w.f[S][i], m = w.f[M][i], load = s + m, acc = w.f[ACC][i], dep = w.f[DEP][i], tau = w.f[TE][i];
                        float sandy = dep > 1e-6f ? std::clamp(w.f[DEPS][i] / dep, 0.f, 1.f) : 0;  // Sand share of the loose soil.
                        for (int o : nb) {
                            int n = i + o;
                            float lose = bank(w, p, i, n);
                            if (lose > 0) {
                                const float side = sideForce(w, i, n);
                                w.f[PEAK][i] = std::max(w.f[PEAK][i], side);
                                dz -= lose;
                                if (dep > 0.01f) { dd -= lose; dds -= lose * sandy; }
                                else dl += lose * wear(w, p, i, side).gravel;
                            }
                            if (h > .02f && stalled(w, n) && channel(w, n, i) > 0) {
                                const float share = h / channels(w, n);
                                ds += share * w.f[S][n];
                                dm += share * w.f[M][n];
                            }
                            float gain = bank(w, p, n, i);
                            if (gain > 0) {
                                const float there = w.f[DEP][n];
                                const bool loose = there > 0.01f;
                                const float share = loose ? std::clamp(w.f[DEPS][n] / there, 0.f, 1.f) : wear(w, p, n, sideForce(w, n, i)).sandy;
                                ds += gain * share; dm += gain * (1 - share);
                            }
                        }
                        if (h <= 0.02f) {
                            if (stalled(w, i)) {
                                if (channels(w, i)) {
                                    ds -= s; dm -= m;
                                } else if (w.accepts(i, 1)) {
                                    // A residual film can outlast the real water. Leave the excess
                                    // mobile until a channel returns or the water rises again.
                                    const float part = std::min(1.f, fillSpace(w, i) / load);
                                    dz += load * part; dd += load * part; dds += s * part;
                                    ds -= s * part; dm -= m * part;
                                }
                            }
                        } else if (contactDepth(w, i) > .002f) {
                            float cap = capacity(w, p, i), c = load / h;
                            // Ignore traces: the game's threads can flush tiny numbers to zero, and then s / load is 0 / 0.
                            if (c > cap && load > 1e-9f) {
                                // Each settles at its own speed: sand within meters, mud only in still water.
                                // Integrate the fall flux over the step as the concentration falls.
                                // Shallow flows keep fines moving, but a still puddle can settle too.
                                const float surplus = (c - cap) * h / load;
                                const float shelter = 1 - std::clamp(tau / p.tcdep, 0.f, 1.f) * std::max(0.f, 1 - h / p.guard);
                                float vs = -std::expm1(-p.ws * p.tick / h) * surplus * s;
                                float vm = -std::expm1(-mudSettle * p.tick * shelter / h) * surplus * m;
                                if (acc > backlog(w, p, i) || !w.accepts(i, 1)) vs = vm = 0;
                                const float limit = fillSpace(w, i);
                                if (vs + vm > limit) { const float k = limit / (vs + vm); vs *= k; vm *= k; }
                                dz += vs + vm; dd += vs + vm; dds += vs; ds -= vs; dm -= vm;
                            } else if (acc > -backlog(w, p, i) && w.accepts(i, -1)) {
                                // Soil from the bank already occupies part of the water. A wet bank
                                // can itself be scoured, but only down to the ground left after collapse.
                                const float already = std::max(0.f, dd - dz);
                                const float loose = std::max(0.f, dep + dd);
                                float most = std::max(0.f, (cap - c) * contactDepth(w, i) - (ds + dm));
                                float fr = cap > 0 ? std::min(1.f, most / (cap * h)) : 0;
                                most = std::min(most, scourFraction * contactDepth(w, i));
                                if (w.f[EDGE][i] > 0) most = std::min(most, spare(w, p, by * 8 + y, w.use[u] * 8 + x));
                                float a = std::min(std::min(p.kdep * excess(tau, p.tcdep) * fr * p.tick, loose), most);
                                dz -= a; dd -= a; dds -= a * sandy; ds += a * sandy; dm += a * (1 - sandy);
                                if (loose - a < 0.005f) {
                                    const auto soil = wear(w, p, i, tau);
                                    const float exposed = std::max(0.f, natural(w, i) - already);
                                    const float b = std::min({soil.rate * fr * p.tick, exposed, most - a});
                                    dz -= b; ds += b * soil.sandy; dm += b * (1 - soil.sandy);
                                    dl += b * soil.gravel;
                                }
                            }
                        }
                    }
                    // A build or a lock can block deposition without blocking
                    // the water. Return only the unwritten part to the current.
                    if (!w.accepts(i, 1) && w.f[ACC][i] > 0 && w.f[H][i] > .002f) {
                        const float loose = w.f[DEP][i], back = std::min(loose, w.f[ACC][i]);
                        const float grains = loose > 0 ? back * std::clamp(w.f[DEPS][i] / loose, 0.f, 1.f) : 0;
                        dz -= back; dd -= back; dds -= grains;
                        ds += grains; dm += back - grains;
                    }
                    w.f[DZ][i] = dz; w.f[DS][i] = ds; w.f[DM][i] = dm; w.f[DDEP][i] = dd; w.f[DDS][i] = dds; w.f[DLAG][i] = dl;
                }
        }
    });
}

// Soil moisture is a relative saturation estimate. It rises faster than it
// drains, so loss of water support can outpace drainage after a flood.
struct Slide {
    int from, to;
    float height, coating, coatingSand;
    uint8_t path, mask;
};

template <class Blocks> inline void moveSoil(World& w, const Params& p, Blocks blocks) {
    if (w.saturation.empty()) {
        w.saturation.resize(w.size());
        w.failurePath.resize(w.size());
    }
    const int step[] = {-1, 1, -w.stride, w.stride};
    const float wetting = -std::expm1(-p.tick / 10.f), draining = -std::expm1(-p.tick / 90.f);
    auto height = [&](int i) { return w.bed(i) + w.f[DZ][i]; };
    auto wetDepth = [&](int i) { return std::max(0.f, contactDepth(w, i)); };
    auto mobile = [&](int i) {
        return w.f[Z][i] < 1e5f && w.f[K][i] > 0 && !w.f[MIX][i] &&
               w.accepts(i, -1) && w.f[ACC][i] >= -backlog(w, p, i);
    };
    std::vector<Slide> slides;
    blocks([&](int top, int left) {
        for (int y = top; y < top + 8; ++y)
            for (int i = w.at(y, left), end = i + 8; i < end; ++i) {
                if (w.f[Z][i] >= 1e5f) continue;
                float wet = std::min(1.f, wetDepth(i) / .02f);
                if (wet < 1) for (int o : step) wet = std::max(wet, std::min(.95f, wetDepth(i + o) / .12f));
                float& s = w.saturation[i];
                s += (wet - s) * (wet > s ? wetting : draining);
            }
    });
    // AZ holds the total offered to each receiver. Scale all offers together
    // before moving anything so competing banks get the same share in reverse order.
    blocks([&](int top, int left) {
        for (int y = top; y < top + 8; ++y)
            for (int x = left; x < left + 8; ++x) {
                const int i = w.at(y, x);
                if (!mobile(i)) continue;
                const float here = height(i), localDepth = wetDepth(i);
                int exposed = 0;
                for (int o : step) {
                    const float h = wetDepth(i + o);
                    if (h > .002f && here > height(i + o) + .03f) ++exposed;
                }
                const float saturation = w.saturation[i];
                const float layer = std::max(0.f, w.f[DEP][i] + w.f[DDEP][i]);
                // A thin veneer can leave in the same failure as its substrate.
                // Use the stronger underlying soil to decide whether it fails.
                const bool loose = layer >= .01f;
                const float substrate = natural(w, i) + std::min(0.f, w.f[DZ][i] - w.f[DDEP][i]);
                const float supply = layer + (loose ? 0.f : std::max(0.f, substrate));
                if (!(supply > 1e-5f)) continue;
                const float coatingSand = layer > 0 ? std::clamp((w.f[DEPS][i] + w.f[DDS][i]) / layer, 0.f, 1.f) : 0;
                const float sand = loose ? coatingSand : w.f[SAND][i];
                // Approximate cohesive strength as an equivalent supported head
                // in meters. Packing and clay raise TC. Loose deposits have no cohesion.
                const float cohesion = loose ? 0.f : (1 - sand) * std::clamp(w.f[TC][i] / 8.f, .2f, 2.f);
                const float confinement = std::max(0.f, 1.f - exposed * .25f);
                const float strength = cohesion * (.055f + .32f * confinement) * (1 - .8f * saturation);
                const float friction = (.67f + .1f * sand) * (1 - .25f * saturation);
                for (int dir = 0; dir < 4; ++dir) {
                    const int o = step[dir];
                    // Trace a connected wedge back from the wet toe. Stop at a
                    // protected layer, a gap, or the first submerged column.
                    int j = i + o, reach = 1;
                    if (wetDepth(j) <= .002f) {
                        if (localDepth > .002f || exposed || here < height(j) - .1f) continue;
                        while (reach < 3 && mobile(j) && wetDepth(j) <= .002f) j += o, ++reach;
                    }
                    const float h = wetDepth(j);
                    if (h <= .002f || !(height(j) < here) || !w.accepts(j, 1) ||
                        w.f[ACC][j] > backlog(w, p, j)) continue;
                    const float drop = here - height(j);
                    const float stress = std::max(w.f[TE][i], w.f[TE][j]);
                    const float critical = loose ? p.tcdep : w.f[TC][i];
                    const float mobility = std::min(1.f, excess(stress, critical) / std::max(1.f, stress));
                    float move = 0;
                    if (reach == 1 && (localDepth > .002f || exposed >= 3 || saturation > .35f)) {
                        // Gravity deflects mobile grains downhill even below repose.
                        // Flow already advects the suspended share of the load.
                        const float rolling = sand * (1 - suspendedSand(stress, p.ws));
                        const float creep = rolling + (1 - rolling) * saturation * (1 - confinement);
                        move = drop * .1f * mobility * creep;
                    }
                    // An unsupported column sheds its cap. A connected bank
                    // keeps lateral support until its toe has soaked through.
                    const int toe = j - o;
                    const float sat = reach == 1 ? saturation : w.saturation[toe];
                    const bool isolated = exposed >= 3;
                    if (isolated || loose || localDepth > .002f || sat > .35f) {
                        const float support = std::min(h, drop) * .15f * confinement;
                        const float resistance = strength + friction * p.dx * reach + support;
                        bool connected = true;
                        for (int k = 1; k < reach; ++k)
                            if (height(j - k * o) <= height(j) + resistance * k / reach) connected = false;
                        if (connected) move = std::max(move, .2f * (drop - resistance));
                    }
                    move = std::min({move, .25f * supply, .0625f});
                    if (move <= 1e-5f) continue;
                    slides.push_back({i, j, move, layer, coatingSand, uint8_t(reach << (2 * dir)), uint8_t(3 << (2 * dir))});
                    w.f[AZ][j] += move;
                }
            }
    });
    for (const Slide& slide : slides) {
        const int j = slide.to;
        // Cache the fraction as a negative value before any bed changes.
        if (w.f[AZ][j] > 0) {
            const float room = fillSpace(w, j) - std::max(0.f, w.f[DZ][j]);
            w.f[AZ][j] = -std::clamp(room / w.f[AZ][j], 0.f, 1.f);
        }
        // Sum the accepted outflow before splitting the coating among faces.
        w.f[ADEP][slide.from] -= slide.height * w.f[AZ][j];
    }
    for (const Slide& slide : slides) {
        const int i = slide.from, j = slide.to;
        const float amount = -slide.height * w.f[AZ][j];
        if (!(amount > 0)) continue;
        w.f[DZ][i] -= amount;
        const float loose = amount * std::min(1.f, slide.coating / w.f[ADEP][i]);
        w.f[DDEP][i] -= loose;
        w.f[DDS][i] -= loose * slide.coatingSand;
        w.f[DZ][j] += amount;
        w.f[DDEP][j] += amount;
        w.f[DDS][j] += loose * slide.coatingSand + (amount - loose) * w.f[SAND][i];
        // One crest can feed several faces. Keep the other valid paths if
        // a receiver dries between planning and the game applying the cut.
        w.failurePath[i] = uint8_t((w.failurePath[i] & ~slide.mask) | slide.path);
    }
}

// Share up to half a change along the wet bed. Bank retreat is already in plan().
// Moving a cut onto a different material would put the wrong grains into the stream.
inline void soften(World& w, const Params& p) {
    float *az = w.f[AZ], *ad = w.f[ADEP], *as = w.f[ADS], *dz = w.f[DZ], *dd = w.f[DDEP], *ds = w.f[DDS];
    const auto blocks = [&](auto visit) {
        for (int by = 0; by < w.br; by++)
            for (int u = w.rowStart[by]; u < w.rowStart[by + 1]; u++) visit(by * 8, w.use[u] * 8);
    };
    blocks([&](int top, int left) {
        for (int y = top; y < top + 8; y++)
            for (float* a : { az, ad, as }) std::memset(a + w.at(y, left), 0, 32);
    });
    blocks([&](int top, int left) {
        for (int k = 0; k < 64; k++) {
            const int y = top + k / 8, x = left + k % 8, i = w.at(y, x);
            if (dz[i] == 0) continue;
            const float here = w.bed(i);
            if (dz[i] < 0 && (w.f[H][i] < .02f || w.f[MIX][i] > 0 || w.f[DEP][i] > 0 || dd[i] != 0)) continue;
            if (dz[i] < 0 && w.portions.contains(i)) continue;
            const float sand = dd[i] != 0 ? std::clamp(ds[i] / dd[i], 0.f, 1.f) : 0;
            for (int o = 0; o < 9; o++) {
                const int ny = y + o / 3 - 1, nx = x + o % 3 - 1;
                if (o == 4 || ny < 0 || nx < 0 || ny >= w.br * 8 || nx >= w.bc * 8 || !w.live[size_t(ny / 8) * w.bc + nx / 8]) continue;
                const int n = w.at(ny, nx);
                const float there = w.bed(n), weight = o % 2 ? .1f : .025f;
                float t = dz[i] * weight;
                if (!w.accepts(n, t) || !(there < 1e5f)) continue;
                if (!(contactDepth(w, n) > .02f)) continue;
                if (!(o % 2) && contactDepth(w, w.at(y, nx)) <= .002f && contactDepth(w, w.at(ny, x)) <= .002f) continue;
                if (dz[i] < 0) {
                    if (w.portions.contains(n)) continue;
                    // A deposit scheduled here or arriving from a neighbor
                    // can't supply native soil for a second cut. Otherwise
                    // the loose layer can extend through the gravel floor.
                    const float cut = (dz[n] - dd[n]) + (az[n] - ad[n]);
                    if (cut + t < -scourFraction * contactDepth(w, n)) continue;
                    if (!(excess(w.f[TE][n], w.f[TC][n]) > 0) || w.f[K][n] <= 0 || w.f[K][n] < w.f[K][i] ||
                        w.f[SAND][n] != w.f[SAND][i] || w.f[MIX][n] > 0 || w.f[DEP][n] > 0 ||
                        there < here - .05f || w.f[ACC][n] < -backlog(w, p, n) || there - w.f[ZMIN][n] + cut < -4 * t) continue;
                } else {
                    if (there > here + 0.05f || w.f[ACC][n] > backlog(w, p, n) || dd[i] < dz[i]) continue;
                    // The eight weights sum to one half. Reserve each
                    // incoming share before the first neighbor sends sand.
                    // This keeps the limit independent of traversal order.
                    const float space = fillSpace(w, n) - std::max(0.f, dz[n]);
                    if (space <= 0) continue;
                    t = std::min(t, 2 * weight * space);
                    ad[n] += t, as[n] += t * sand;
                    ad[i] -= t, as[i] -= t * sand;
                }
                az[n] += t, az[i] -= t;
            }
        }
    });
    const auto apply = [&](int top, int left) {
        for (int y = top; y < top + 8; y++)
            for (int i = w.at(y, left), e = i + 8; i < e; i++) {
                dz[i] += az[i], dd[i] += ad[i], ds[i] += as[i];
                az[i] = ad[i] = as[i] = 0;
            }
    };
    blocks(apply);
    if (p.dx == .25f) moveSoil(w, p, blocks);
}

// Add the planned change. List the blocks with something to write, most urgent first, by their first cell.
inline void settle(World& w, const Params& p, std::vector<std::pair<float, int>>& score) {
    score.clear();
    for (int by = 0; by < w.br; by++)
        for (int u = w.rowStart[by]; u < w.rowStart[by + 1]; u++) {
            int corner = w.at(by * 8, w.use[u] * 8);
            V largest = _mm256_setzero_ps();
            for (int y = 0; y < 8; y++) {
                int i = corner + y * w.stride;
                V acc = _mm256_add_ps(_mm256_load_ps(w.f[ACC] + i), _mm256_load_ps(w.f[DZ] + i));
                const V negative = _mm256_cmp_ps(acc, set(-1e-5f), _CMP_LT_OQ);
                const V cutting = _mm256_cmp_ps(_mm256_load_ps(w.f[DZ] + i), _mm256_setzero_ps(), _CMP_LT_OQ);
                const V stress = _mm256_and_ps(cutting, _mm256_load_ps(w.f[TE] + i));
                _mm256_store_ps(w.f[PEAK] + i, _mm256_and_ps(negative, _mm256_max_ps(stress, _mm256_load_ps(w.f[PEAK] + i))));
                _mm256_store_ps(w.f[ACC] + i, acc);
                _mm256_store_ps(w.f[S] + i, _mm256_add_ps(_mm256_load_ps(w.f[S] + i), _mm256_load_ps(w.f[DS] + i)));
                _mm256_store_ps(w.f[M] + i, _mm256_add_ps(_mm256_load_ps(w.f[M] + i), _mm256_load_ps(w.f[DM] + i)));
                V dep = _mm256_max_ps(_mm256_setzero_ps(), _mm256_add_ps(_mm256_load_ps(w.f[DEP] + i), _mm256_load_ps(w.f[DDEP] + i)));
                _mm256_store_ps(w.f[DEP] + i, dep);
                V deps = _mm256_add_ps(_mm256_load_ps(w.f[DEPS] + i), _mm256_load_ps(w.f[DDS] + i));
                _mm256_store_ps(w.f[DEPS] + i, _mm256_min_ps(dep, _mm256_max_ps(_mm256_setzero_ps(), deps)));
                _mm256_store_ps(w.f[LAG] + i, _mm256_add_ps(_mm256_load_ps(w.f[LAG] + i), _mm256_load_ps(w.f[DLAG] + i)));
                const V size = _mm256_andnot_ps(set(-0.f), acc);
                largest = _mm256_max_ps(largest, _mm256_and_ps(w.allowed(i, acc), size));
            }
            // A narrow channel at a block edge gets the same priority as
            // the middle of a wide river with the same change in bed height.
            alignas(32) float t[8];
            _mm256_store_ps(t, largest);
            const float height = *std::max_element(t, t + 8);
            if (height >= p.step) score.push_back({-height, corner});
        }
    std::sort(score.begin(), score.end());
}

inline bool closedBoundary(const World& w) {
    for (int x = 0; x < w.cols; ++x)
        if (w.f[EDGE][w.at(0, x)] >= 0 || w.f[EDGE][w.at(w.rows - 1, x)] >= 0) return false;
    for (int y = 0; y < w.rows; ++y)
        if (w.f[EDGE][w.at(y, 0)] >= 0 || w.f[EDGE][w.at(y, w.cols - 1)] >= 0) return false;
    return true;
}

// An isolated pool on an open map has no river to take the excess either.
// Use the observed wet connections, even where the flow model lags the game.
// In a lake, spread the excess over the same basin before using a level drain.
inline double spreadInBasins(World& w, bool measured) {
    const auto depth = [&](int i) {
        return measured ? std::min(w.f[H][i], w.f[SEEN][i]) : w.f[H][i];
    };
    const auto wet = [&](int i) {
        return (measured ? w.f[SEEN][i] : w.f[H][i]) > .002f && w.f[Z][i] < 1e5f;
    };
    const auto space = [&](int i) {
        if (!w.accepts(i, 1)) return 0.f;
        return std::max(0.f, depth(i) / 2 - std::max(0.f, w.f[ACC][i]));
    };
    double settled = 0;
    std::vector<uint8_t> seen(w.size()), draining(w.size());
    std::vector<int> basin;
    // Follow the channel upstream from exits. During a recession, the
    // accelerated load in cells now dry can still follow the modeled channel.
    // For a wet pool behind a dry gap, require flow toward the exit on every
    // face across that gap. Standing water beyond a divide cannot drain it.
    if (measured) {
        const auto visit = [&](int i, bool current) {
            if ((!seen[i] || (current && !draining[i])) && w.f[Z][i] < 1e5f && (w.f[H][i] > .002f || (current && wet(i)))) {
                seen[i] = 1;
                draining[i] = current;
                basin.push_back(i);
            }
        };
        for (int y = 0; y < w.rows; ++y)
            for (int i = w.at(y, 0), end = i + w.cols; i < end; ++i)
                if (w.f[EDGE][i] > 0) visit(i, true);
        for (size_t k = 0; k < basin.size(); ++k) {
            const int j = basin[k];
            const bool pool = wet(j);
            if (!pool) {
                w.carryOut(j, double(w.f[S][j]) + w.f[M][j]);
                w.f[S][j] = w.f[M][j] = 0;
            }
            // A chain of falls can have nearly still pools between the
            // drops. Cross each pool on the measured water surface, then
            // require a current again where the survey shows a gap.
            const auto upstream = [&](int n, float flow) {
                visit(n, draining[j] && (flow > 0 || (pool && wet(n))));
            };
            upstream(j - 1, w.f[Q][j - 1]);
            upstream(j + 1, -w.f[Q][j]);
            upstream(j - w.stride, w.f[R][j - w.stride]);
            upstream(j + w.stride, -w.f[R][j]);
        }
        std::fill(seen.begin(), seen.end(), uint8_t(0));
    }
    for (int y = 0; y < w.rows; ++y)
        for (int i = w.at(y, 0), end = i + w.cols; i < end; ++i) {
            if (seen[i] || w.f[S][i] + w.f[M][i] <= 0 || !wet(i)) continue;
            basin.clear();
            basin.push_back(i);
            seen[i] = 1;
            double sand = 0, mud = 0, room = 0;
            bool river = false;
            int drain = -1;
            for (size_t k = 0; k < basin.size(); ++k) {
                const int j = basin[k];
                sand += w.f[S][j], mud += w.f[M][j], room += space(j);
                river |= w.f[EDGE][j] > 0 || draining[j];
                if (w.f[LEVEL][j] > -1e8f && w.f[Z][j] + depth(j) >= w.f[LEVEL][j]) drain = j;
                for (int n : {j - 1, j + 1, j - w.stride, j + w.stride})
                    if (!seen[n] && wet(n)) {
                        seen[n] = 1;
                        basin.push_back(n);
                    }
            }
            if (river) {
                for (int j : basin) {
                    w.carryOut(j, double(w.f[S][j]) + w.f[M][j]);
                    w.f[S][j] = w.f[M][j] = 0;
                }
                continue;
            }
            const double total = sand + mud;
            if (!(total > 0)) continue;
            const double fraction = room > 0 ? std::min(1., total / room) : 0;
            const double excess = std::max(0., total - room);
            if (drain >= 0) w.carryOut(drain, excess);
            const double retained = drain >= 0 ? 0 : excess / total;
            for (int j : basin) {
                const float put = float(space(j) * fraction);
                w.f[ACC][j] += put;
                w.f[DEP][j] += put;
                w.f[DEPS][j] += float(put * sand / total);
                w.f[S][j] *= float(retained);
                w.f[M][j] *= float(retained);
                settled += put;
            }
        }
    return settled;
}

// Erosion stops: the water drops what it carries on the bed under it, as planned fills. Returns the soil that settled,
// in meters summed over cells. At speeds over 200 the water can hold more soil than its channel has room for. Then the
// soil fills half the water's depth, or its real share if that is more, and the river carries the rest away.
inline double drop(World& w, const Params& p, bool measured = false) {
    // Slowing down doesn't undo the acceleration of the grains that are still in transit.
    const float carry = std::max(w.carry, p.cmax);
    const bool trace = carry > realCarry && (measured || closedBoundary(w));
    w.carry = trace ? carry : realCarry;
    double total = 0;
    for (int y = 0; y < w.rows; y++)
        for (int i = w.at(y, 0), e = i + w.cols; i < e; i++) {
            const float s = w.f[S][i], all = s + w.f[M][i];
            if (!(all > 0)) {
                w.f[S][i] = w.f[M][i] = 0;
                continue;
            }
            // During a rapid recession the flow estimate can lag behind the game.
            const float depth = measured ? std::min(w.f[H][i], w.f[SEEN][i]) : w.f[H][i];
            const float room = std::max(depth / 2, all * realCarry / carry);
            const float free = std::max(0.f, room - std::max(0.f, w.f[ACC][i]));
            const float load = carry > realCarry ? std::min(all, free) : all;
            if (trace) {
                const float remaining = std::max(0.f, 1 - load / all);
                w.f[S][i] *= remaining, w.f[M][i] *= remaining;
            } else {
                w.carryOut(i, double(all) - load);
                w.f[S][i] = w.f[M][i] = 0;
            }
            w.f[ACC][i] += load;
            w.f[DEP][i] += load;
            w.f[DEPS][i] = std::min(w.f[DEP][i], w.f[DEPS][i] + std::clamp(s * load / all, 0.f, load));
            total += load;
        }
    if (trace) total += spreadInBasins(w, measured);
    for (int k : { SQ, SR, MQ, MR, C, CM }) std::memset(w.f[k], 0, w.size() * 4);
    return total;
}

// The offline test writes straight to its own ground, within a budget.
inline void commit(World& w, const Params& p) {
    std::vector<std::pair<float, int>> score;
    settle(w, p, score);
    long long left = (long long)p.cells * p.tick;
    for (auto& b : score) {
        if (left <= 0) break;
        w.blocks++;
        for (int y = 0; y < 8; y++)
            for (int x = 0; x < 8; x++) {
                int i = b.second + y * w.stride + x;
                if (std::fabs(w.f[ACC][i]) >= p.step / 2 && left > 0) { w.f[Z][i] += w.f[ACC][i]; w.f[ACC][i] = 0; left--; w.written++; }
            }
    }
}

// Advance the flow and its force by p.tick seconds. `nudge` pulls the depth toward SEEN.
inline void advance(World& w, const Params& p, bool nudge) {
    typedef std::chrono::steady_clock clock;
    auto a = clock::now();
    refresh(w, nudge);
    layer(w, p);
    flow(w, p, (float)p.tick, nudge);
    stress(w, p);
    turbulence(w, p);
    w.flowMs += std::chrono::duration<double, std::milli>(clock::now() - a).count();
}
}  // namespace erosion
#pragma float_control(pop)
