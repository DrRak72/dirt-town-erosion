// The state that the erosion physics works on: water, bed, and soil on a grid, in blocks of 8x8 cells.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <immintrin.h>
#include <new>
#include <unordered_map>
#include <vector>

#pragma float_control(precise, off, push)
#pragma fp_contract(on)

namespace erosion {
typedef __m256 V;
inline constexpr float gravity = 9.81f;
// S carries sand, which settles within meters and lands as sand. M carries mud (silt, clay, and soil crumbs), which
// travels far and lands as dirt in still water. DEP is loose soil that settled here, DEPS the sand in it.
enum { H, Z, Q, R, SRC, LEVEL, S, ACC, DEP, LAG, ZMIN, K, TC, MIX, EDGE, OUT_, SEEN, TAU, // shared with Python
       SHUT,  // EditHold. The original value 1 still blocks both directions.
       M, DEPS,
       SAND,  // Share of this cell's own soil that leaves as sand when water cuts it.
       KT,    // Turbulence a drop adds near the bed, as kinetic energy per kilogram (m2/s2).
       FALL,  // The fall that feeds that turbulence, in meters.
       TE,    // The force on the bed in pascals: TAU with everything in eddies.h. Cutting, carrying, and banks use it.
       SQ, SR, MQ, MR, C, CM, HE, ZE, LIFT, KEEP, DZ, DS, DM, DDEP, DDS, DLAG,
       AZ, ADEP, ADS,  // What `soften` adds to DZ, DDEP, and DDS.
       MOVED,  // Cumulative change acknowledged by the game, for subcell reconstruction.
       PEAK,   // Strongest shear that contributed to an outstanding cut.
       OFFSET, // Translate a depth survey to the bed used for the next flow calculation.
       FIRST,   // Height of the map's original ground, or 0 where it doesn't matter. Its own slopes don't slide.
       OUT_REM, // Low bits of cumulative export after rounding to the shared float array.
       EDDY,   // Turbulence from eddies behind drops, hydraulic jumps, and seams between currents (m2/s2).
       GAP,    // Height of the main current's lower edge over the bed behind a drop. Under 0 once it has landed.
       DROP,   // Height of that drop in meters.
       FEED,   // The flow that feeds those eddies where they start, in m2/s.
       SPARE,  // The eddies' force that lifts soil but can't deepen the bed, in pascals. TE leaves it out.
       SPIN,   // Strength of the spiral flow: depth over bend radius, positive in left turns.
       ROUGH,  // Drag of the bed against the reference, less 1.
       PUSHX, PUSHZ,  // The spiral's push on the current at each face, as meters of head.
       DRAGX, DRAGZ,  // Drag on the current at each face against the reference, less 1: the bed's and the sides'.
       STIR,   // Half of the water that a cell's eddies trade with the current alongside, in m2/s.
       ROLLX, ROLLZ,  // Speed of sand across the current at each face, in m/s.
       SWEEP,  // How fast the whirl at the foot of an obstacle sweeps sand around it, in m/s.
       COUNT };

struct Params {
    float n2, cmax, taufull, ws, kdep, tcdep, armor, coarse, side, guard, hold, step, band, pull, cap, dtmax, share, dx;
    int tick, cells;  // Seconds between bed updates, and cells that the offline test may write per second.
    float sorting = 0;  // Time lapse: pascals that the map's own ground gains for each meter that the water cuts. See `stones`.
};

// The tuned values. `speed` is the erosion multiplier: 1 is the published field rate. `ws` is how fast sand settles:
// 0.03 m/s is fine to medium sand (Ferguson and Church 2004).
//
// Use 5% by volume as the normal carrying capacity. Beyond speed 200, raise the capacity in proportion
// to erosion so the upstream reach cannot use up the entire allowance. At speed 10,000 each grain
// represents 50 times its volume. This speeds up bed change while the water runs in real time.
inline constexpr float realCarry = 0.05f;
// Limit vertical scour between hydraulic updates to 5% of local flow depth
// (the DzMax approach in Delft3D). A deepening channel gets a fresh velocity
// and shear estimate before the next cut. Carrying capacity still follows speed.
inline constexpr float scourFraction = .05f;
inline Params defaults(float speed = 20) {
    return { 0.03f * 0.03f, realCarry * std::max(1.f, speed / 200), 10, 0.03f, 0.0085f / 1600 * speed, 2, 0.15f, 1.f / 3, 0.75f, 0.15f, 0.10f, 0.02f, 0.03f, 20, 4, 0.08f, 0.98f, 1, 2, 937 };
}

// Mud settles at 1 mm/s, the speed of coarse silt and small soil crumbs: it crosses a pond 1 m deep in about 17
// minutes and travels about 100 m in a stream 20 cm deep at 0.5 m/s. Real clay is far slower; this keeps ponds
// silting up within a session.
inline constexpr float mudSettle = 0.001f;
inline constexpr float density = 1000;
// Once water leaves the map somewhere, it keeps leaving there at this slope or more. That is about the critical slope of
// water 0.3 to 1 m deep, the speed at which it runs freely over a drop. Without it, a pool dug behind the lip, or soil
// settled on the lip, closes the exit, and the river stops at a dam that nothing wears down.
inline constexpr float spill = 0.01f;
inline constexpr float trickle = 0.3f;  // Water under 2 cm deep and slower than this many m/s drops what it carries.

// Relative contributions to erodibility within a cell. Keep the individual
// thresholds only where more than one kind of soil is exposed.
struct Portion {
    float weight, threshold, sandy;
    bool mix;
};

// Rock that resists cutting can receive a deposit. A full column that
// refuses a deposit can still erode. A player lock prevents both.
enum EditHold : uint8_t { writable, lockedCell, noCut, noFill };

struct Faces {
    // Mean depths along the four sides in millimeters, west, east, north, south.
    // Unmeasured sides use the depth of the whole cell.
    uint16_t mm[4]{65535, 65535, 65535, 65535};
};
struct WaterSample {
    float depth{};
    float bed{1e6f};  // Mean bed height where water covers the whole cell.
};
// A 25 cm flow cell is a single column. Only a 1 m cell can have a
// different measured depth at each of its four sides.
struct WaterSurvey {
    std::vector<WaterSample> cells;
    std::vector<Faces> sides;
    void resize(size_t count, bool native) {
        cells.resize(count);
        sides.resize(native ? 0 : count);
    }
};

struct World {
    int rows, cols, br, bc, stride;  // Cells, blocks, and floats per row with padding.
    float* f[COUNT]{};
    std::vector<uint8_t> live, special;
    std::vector<int> use;      // Active blocks, row by row.
    std::vector<int> rowStart; // First entry in `use` for each block row.
    std::vector<int> front;    // Dry blocks that the current wave can reach.
    std::vector<Faces> faces;  // Empty when each cell already represents a single column.
    std::vector<float> saturation;
    std::vector<uint8_t> failurePath;  // Two bits per direction for the distance to a wet toe.
    std::unordered_map<int, std::vector<Portion>> portions;
    double flowMs = 0, tickMs = 0;
    long long steps = 0, written = 0, blocks = 0;
    float dt = 0;
    float carry = realCarry;   // Highest acceleration of the suspended load since the last stop.
    int threads = 4;           // The most threads that may share the work on this world.
    bool hasLoad{};            // A river search needs only water fluxes.
    bool leads{};              // A time lapse runs its own water, far ahead of the game's.
    bool measured{};           // SEEN contains a survey from the running game.
    int at(int y, int x) const { return (y + 1) * stride + 8 + x; }
    // The bed moves when soil enters or leaves the flow. The game can
    // acknowledge adjacent blocks seconds apart without changing that bed.
    // Once the game refuses a change, water flows over the actual ground.
    bool accepts(int i, float change) const {
        const float hold = f[SHUT][i];
        return hold == float(writable) || hold == float(change < 0 ? noFill : noCut);
    }
    V allowed(int i, V change) const {
        const V hold = _mm256_load_ps(f[SHUT] + i);
        const V opposite = _mm256_blendv_ps(_mm256_set1_ps(noCut), _mm256_set1_ps(noFill), change);
        return _mm256_or_ps(_mm256_cmp_ps(hold, _mm256_setzero_ps(), _CMP_EQ_OQ), _mm256_cmp_ps(hold, opposite, _CMP_EQ_OQ));
    }
    float planned(int i) const { return accepts(i, f[ACC][i]) ? f[ACC][i] : 0.f; }
    float bed(int i) const { return f[Z][i] + planned(i); }
    // A low-flow step can carry less sediment than the spacing between
    // two float values at an outlet that already drained a large flood.
    double exported(int i) const { return double(f[OUT_][i]) + f[OUT_REM][i]; }
    void carryOut(int i, double amount) {
        const double sum = exported(i) + amount;
        f[OUT_][i] = float(sum);
        f[OUT_REM][i] = float(sum - f[OUT_][i]);
    }
    // A depth measured before a queued cut belongs to the higher, old bed.
    // Match surface levels in submerged cells. Keep the raw depth for the
    // shoreline and the final deposits. Bound the effect of other terrain edits.
    void observe(int i, WaterSample sample) {
        f[SEEN][i] = sample.depth;
        const float limit = .5f * sample.depth;
        f[OFFSET][i] = sample.depth > .02f && sample.bed < 1e5f && f[Z][i] < 1e5f && (planned(i) || f[MOVED][i])
            ? std::clamp(sample.bed - bed(i), -limit, limit) : 0.f;
    }
    void observe(int i, const WaterSurvey& survey, size_t cell, int count) {
        if (!survey.sides.empty()) {
            if (faces.empty()) faces.resize(size());
            std::copy_n(survey.sides.data() + cell, count, faces.data() + i);
        }
        for (int c = 0; c < count; ++c) observe(i + c, survey.cells[cell + c]);
    }
    V beds(int i) const {
        const V change = _mm256_load_ps(f[ACC] + i);
        return _mm256_add_ps(_mm256_load_ps(f[Z] + i), _mm256_and_ps(allowed(i, change), change));
    }

    World(int r, int c) : rows(r), cols(c), br((r + 7) / 8), bc((c + 7) / 8), stride(bc * 8 + 16) {
        live.assign(size_t(br) * bc, 0);
        special.assign(size_t(br) * bc, 0);
        const size_t n = size();
        for (int k = 0; k < COUNT; ++k) {
            // The system hands out zeroed pages on first use, so ground that stays dry costs no memory.
            block[k] = std::calloc(n * 4 + 32, 1);
            if (!block[k]) { clear(); throw std::bad_alloc(); }
            f[k] = reinterpret_cast<float*>((reinterpret_cast<uintptr_t>(block[k]) + 31) & ~uintptr_t(31));
        }
        for (size_t i = 0; i < n; i++) f[Z][i] = f[ZE][i] = 1e6f, f[LEVEL][i] = -1e9f;
    }
    ~World() { clear(); }
    World(const World&) = delete;
    World& operator=(const World&) = delete;
    size_t size() const { return size_t(stride) * (br * 8 + 2); }
    // Mark blocks on the map's edge or with a level spring. Call after changing LEVEL.
    void mark() {
        std::fill(special.begin(), special.end(), uint8_t(0));
        for (int y = 0; y < rows; y++)
            for (int x = 0; x < cols; x++)
                if (y == 0 || x == 0 || y == rows - 1 || x == cols - 1 || f[LEVEL][at(y, x)] > -1e8f) special[size_t(y / 8) * bc + x / 8] = 1;
    }
    // Start the flow from the depth map in H.
    void prime() {
        for (int y = 0; y < rows; y++)
            for (int x = 0; x < cols; x++) { int i = at(y, x); f[HE][i] = f[H][i]; f[ZE][i] = bed(i); }
    }

  private:
    void* block[COUNT]{};
    void clear() { for (auto& b : block) { std::free(b); b = nullptr; } }
};

inline V set(float v) { return _mm256_set1_ps(v); }

// x^(-1/3) for x > 0: a bit-level first guess, then two Newton steps.
inline V icbrt(V x) {
    __m256i i = _mm256_cvtps_epi32(_mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_castps_si256(x)), set(1.f / 3)));
    V y = _mm256_castsi256_ps(_mm256_sub_epi32(_mm256_set1_epi32(0x54a2fa8c), i)), third = set(1.f / 3), four = set(4);
    for (int k = 0; k < 2; k++) {
        V y3 = _mm256_mul_ps(_mm256_mul_ps(y, y), y);
        y = _mm256_mul_ps(_mm256_mul_ps(y, third), _mm256_fnmadd_ps(x, y3, four));
    }
    return y;
}

inline V any(V a, V b) { return _mm256_or_ps(a, b); }
inline bool none(V a) { __m256i i = _mm256_castps_si256(a); return _mm256_testz_si256(i, i) != 0; }
}  // namespace erosion
#pragma float_control(pop)
