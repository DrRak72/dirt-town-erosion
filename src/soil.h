// Which materials water can move, and how a change in surface height becomes layers in the game's ground columns.
// Nothing here touches the game, so the offline test covers all of it.
#pragma once
#include "surface.h"
#include "relief.h"
#include <array>
#include <cstring>
#include <string_view>

namespace erosion {
using hover::Cell;

inline constexpr float armor = .15f;       // Gravel this thick stops water from cutting a mix.
inline constexpr float coarse = 1.f / 3;   // Share of a mix that stays behind as gravel.
inline constexpr float lastSoil = .30f;    // Meters of ground that a cut leaves over the base of a column.
inline constexpr float cutLimit = 10;      // Meters under the map's original surface where every cut stops.
inline constexpr float thin = .0005f;      // Deposit threshold in meters. Existing seams can be thinner.
inline constexpr float bedDepth = .10f;    // In a river, soil up to this far over the original bed belongs to the bed.

template <class T> T Peek(uintptr_t p) {
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(p), sizeof value);
    return value;
}

enum class Kind : uint8_t { Stays, Fine, Mix };
struct Soil {
    Kind kind{Kind::Stays};
    float rate{};       // Meters of bed per second for each pascal over the threshold, before the speed multiplier.
    float threshold{};  // Pascals, for soil that was dug, dumped, or tilled.
    float sandy{.25f};  // Share that water carries off as sand; the rest is mud. For a mix, the share of its fines.
    float firm{};       // Pascals, once it has settled in place: native ground or ground packed to 90%.
};

struct Materials {
    std::array<Soil, 32> soil{};
    int gravel{-1}, fine{-1};
    int sand{-1};  // Settled sand becomes this. Without one, it becomes `fine`.

    bool natural{};  // Ground that still lies where the map put it is as tough as a natural streambed. See `look`.
    Kind kind(int id) const { return soil[id & 31].kind; }

    // Keep known rock, mineral and paving materials out of the soil supply
    // even if a custom map changes their strength, price or overlay flags.
    static bool protectedMaterial(std::string_view name) {
        return name == "rock" || name == "quartz" || name == "ice" || name == "snow" ||
               name == "asphalt" || name == "concrete" || name.ends_with("_gravel") ||
               name == "ore" || name.ends_with("_ore") || name.find("_ore_") != name.npos;
    }

    // Properties decide which soils can erode. The map's gravel forms a permanent bed, even if the map makes it loose.
    // Sand shares follow the SWAT and Foster split of eroded soil: loam gives about a quarter as primary sand.
    // Clay that has sat in place for years holds against about 16 Pa (Julian and Torres 2006), against 4.7 Pa for
    // tilled clay in WEPP.
    // Anything worth more than soil stays, whatever else it is: in the game's table soils sell for 10 to 50, and ore and
    // quartz for 200 to 600. The ores are already too firm to erode; this keeps them in place if an update loosens one.
    void add(int id, std::string_view name, bool hard, bool overlay, float rate, float cohesion, float value = 0) {
        if (id < 0 || id >= 32) return;
        Soil s{};
        const bool usable = !hard && !overlay && std::isfinite(value) && value <= valuable &&
                            std::isfinite(rate) && std::isfinite(cohesion);
        if (usable && name == "gravel") gravel = id;
        else if (usable && !protectedMaterial(name)) {
            // USDA WEPP rill rates and thresholds over the soil's density.
            if (rate >= 1) s = {Kind::Fine, .0085f / 1600, 3.3f};
            else if (rate >= .5f && cohesion >= .05f) s = {Kind::Mix, .0085f / 1600, 3.3f, .5f};
            if (s.kind == Kind::Fine) {
                if (cohesion < .05f) s.rate = .0248f / 1600, s.threshold = 2.1f, s.sandy = .9f;
                else if (name == "clay") s.rate = .0048f / 1600, s.threshold = 4.7f, s.sandy = .05f, s.firm = 16;
                else if (name == "topsoil") s.rate = .0085f / 1300, s.sandy = .2f;
                else if (name == "duff") s.rate = .0085f / 1300, s.sandy = .1f;
            }
        }
        s.firm = std::max(s.firm, s.threshold);
        soil[id] = s;
        if (s.kind != Kind::Fine) return;
        // Settled sand becomes the material named sand, else the first loose soil without cohesion.
        if (cohesion < .05f && (name == "sand" || sand < 0)) sand = id;
        // Settled soil becomes dirt. Maps without dirt use topsoil, then sand, then their first soil.
        const int rank = name == "dirt" ? 4 : name == "topsoil" ? 3 : name == "sand" ? 2 : 1;
        if (rank > fineRank) fine = id, fineRank = rank;
    }

    // Read the site's own table. A mix needs gravel to leave behind, so without gravel it stays put.
    bool read(uintptr_t site) {
        *this = {};
        const auto table = Peek<GameList>(site + 0x31B8);
        const size_t n = std::min<size_t>(32, table.count(0x178));
        for (size_t i = 0; i < n; ++i) {
            const auto p = table.first + i * 0x178;
            const auto name = Peek<const char*>(p);
            const auto length = Peek<size_t>(p + 8);
            if (!name || length > 64) continue;
            add(int(i), {name, length}, Peek<uint8_t>(p + 0x40), Peek<uint8_t>(p + 0x48), Peek<float>(p + 0xB8),
                Peek<float>(p + 0xB0), Peek<float>(p + 0xC4));
        }
        if (gravel < 0)
            for (auto& s : soil)
                if (s.kind == Kind::Mix) s = {};
        return n && fine >= 0;
    }

  private:
    static constexpr float valuable = 100;
    int fineRank{};
};

// The strata of one column, bottom first. Holds more than the game's four while an edit is in progress.
struct Strata {
    int n{};
    int id[7]{};
    float t[7]{};

    bool from(const Cell& c) {
        n = 0;
        for (int i = 0; i < 4; ++i) {
            if (!(c.thickness[i] >= 0) || !std::isfinite(c.thickness[i])) return false;
            // Adjacent layers of the same material share one native slot.
            if (c.thickness[i] > 0) push(c.material[i] & 31, c.thickness[i]);
        }
        return std::isfinite(c.base);
    }
    float height(float base) const {
        for (int i = 0; i < n; ++i) base += t[i];
        return base;
    }
    void push(int material, float thickness) {
        if (n && id[n - 1] == material) t[n - 1] += thickness;
        else if (n < 7) id[n] = material, t[n++] = thickness;
    }
    void drop(int i) {
        for (; i + 1 < n; ++i) id[i] = id[i + 1], t[i] = t[i + 1];
        --n;
    }
    // The top three bits of each material byte are fields of the column, not of the layer. Keep them in place.
    bool to(Cell& c) {
        for (int i = n - 1; i > 0; --i)
            if (id[i] == id[i - 1]) t[i - 1] += t[i], drop(i);
        if (n > 4) return false;
        for (int i = 0; i < 4; ++i) {
            c.material[i] = uint8_t((c.material[i] & 0xE0) | (i < n ? id[i] : c.material[i] & 31));
            c.thickness[i] = i < n ? t[i] : 0;
        }
        return true;
    }
};

// Packed ground resists water: full speed up to 60% packing, a tenth of it from 90%.
inline float looseness(uint16_t packing) {
    return std::clamp(1 - .9f * (packing / 65535.f - .6f) / .3f, .1f, 1.f);
}

// Wear the surface as the game does: no tire prints or scuffs, one step of grass wear for each 8 mm, and bare at 7.
inline void disturb(Cell& c, float moved) {
    c.data = 0;
    c.material[0] &= 31;
    const int wear = (c.material[2] >> 5) + std::max(1, int(std::lround(std::min(moved, 1.f) / .008f)));
    if (!(c.material[1] >> 5) || wear >= 7) gt::earth::clearGrass(c);
    else c.material[2] = uint8_t((c.material[2] & 31) | wear << 5);
}

// Up to 0.2.4, cuts stopped 0.3 m under original rivers and 1 m under everything else, and left up to 30 cm of gravel
// there. Read such a bed as the soil under it, so that water can wear the bed down to today's limit. `ground` is the
// column's original height.
inline Cell thaw(Cell c, const Materials& m, float ground) {
    // Only exposed gravel over another layer can be a legacy bed.
    // Avoid unpacking the strata twice on every other terrain survey.
    int top = 3;
    while (top && !(c.thickness[top] > 0)) --top;
    if (!top || (c.material[top] & 31) != m.gravel) return c;
    Strata s;
    if (!std::isfinite(ground) || !s.from(c) || s.n < 2) return c;
    const int i = s.n - 1;
    const float deep = ground - s.height(c.base);
    if (s.id[i] != m.gravel || s.t[i] < armor + .01f || s.t[i] > .305f || m.kind(s.id[i - 1]) == Kind::Stays ||
        (std::abs(deep - .3f) > .006f && std::abs(deep - 1) > .006f)) return c;
    s.id[i] = s.id[i - 1];
    s.to(c);
    return c;
}

// Maps come with 10 m of ground in each column. With the depth limit off, lower the column's base by whole meters and
// thicken the soil on it as much, so that water always has that depth to cut. The surface stays where it is.
inline Cell deepen(Cell c, const Materials& m) {
    int i = 0;
    while (i < 4 && !(c.thickness[i] > 0)) ++i;
    if (i == 4 || !std::isfinite(c.height()) || m.kind(c.material[i] & 31) == Kind::Stays) return c;
    if (const float more = std::ceil(c.base + cutLimit - c.height()); more > 0) c.base -= more, c.thickness[i] += more;
    return c;
}

struct Look {
    float top{};                // Surface height.
    float rate{}, threshold{};  // Zero rate: the surface stays.
    float sandy{};              // Share of what water cuts here that travels as sand.
    float lag{};                // Gravel cover on a mix.
    float room{};               // How far water can lower the surface.
    bool mix{};
    float available{};          // Physical limit before stopping at a change of composition.
};

// The game's saved layers already separate settled mud (dirt) from sand.
// Read only the exposed cap, down to the original surface or a different
// material. The map cache rounds original heights to the nearest millimeter.
struct Deposit {
    static constexpr float mud = .5f;  // Settled mud in a cut is rarely thicker than this.
    float depth{}, sand{};
    float layer[4]{};  // Thickness from each exposed stratum. A buried seam stays untouched.
};

inline Deposit deposit(const Cell& c, const Strata& s, const Materials& m, float ground) {
    Deposit d;
    if (!s.n || !std::isfinite(ground) || m.fine < 0 || m.fine == m.sand) return d;
    float raised = s.height(c.base) - ground;
    if (raised <= thin) {
        // A refilled cut can still sit in a trench. A loose, bare surface
        // can be reworked soil. Only use the exposed seam here. A deeper
        // seam could be the native bed, even when it's also dirt or sand.
        if (raised >= -thin || c.packing == 65535 || c.data || ((c.material[0] | c.material[1]) & 0xe0)) return d;
        raised = s.t[s.n - 1];
        // Many maps have deep dirt under their topsoil. Once a river cuts down to it, that's native soil and not mud.
        if (s.id[s.n - 1] == m.fine && raised > Deposit::mud) return d;
    }
    for (int k = s.n - 1; k >= 0 && raised > 0; --k) {
        if (s.id[k] != m.fine && s.id[k] != m.sand) break;
        const float part = d.layer[k] = std::min(raised, s.t[k]);
        d.depth += part;
        if (s.id[k] == m.sand) d.sand += part;
        raised -= part;
    }
    return d;
}

// How fast a natural streambed wears, in meters per second for each pascal over the threshold. Jet tests on 176 streambeds
// found about 0.1 cm3 for each newton-second, divided by the square root of the threshold (USDA NSL Technical Report 26).
// The rates in `Materials` are for freshly tilled fields.
inline float naturalRate(float threshold) { return 1e-7f / std::sqrt(threshold); }

// `ground` is the column's original height. A surface at or under it is native ground. `river` marks the bed of one of
// the map's own rivers. Maps come with those beds packed solid, so packing slows water there only on soil that stands
// more than `bedDepth` over the bed, such as a packed causeway. Fresh deposits that thick are loose anyway.
inline Look look(const Cell& c, const Materials& m, float line, float ground = -INFINITY, bool river = false,
                 float shear = INFINITY, bool survey = false) {
    Look out;
    Strata s;
    if (!s.from(c)) return out;
    out.top = s.height(c.base);
    int i = s.n - 1;
    if (i < 0 || !std::isfinite(line)) return out;
    if (i > 0 && s.id[i] == m.gravel && s.t[i] < armor && m.kind(s.id[i - 1]) == Kind::Mix) out.lag = s.t[i--];
    const auto& soil = m.soil[s.id[i]];
    if (soil.kind == Kind::Stays) return out;
    out.mix = soil.kind == Kind::Mix;
    if (out.mix && !out.lag && s.n == 4) return out;  // No slot for the gravel it leaves.
    const bool native = out.top <= ground + .02f;
    const float settled = native ? 1.f : std::clamp((c.packing / 65535.f - .6f) / .3f, 0.f, 1.f);
    out.threshold = soil.threshold + (soil.firm - soil.threshold) * settled;
    // Sand has no such strength.
    if (m.natural && native && soil.sandy < .5f) out.rate = std::min(soil.rate, naturalRate(out.threshold));
    else out.rate = soil.rate * (river && out.top <= ground + bedDepth ? 1 : looseness(c.packing));
    out.sandy = soil.sandy;
    // Gusts cut a firm surface slowly, but the rate of the loose soil above must not run on into it.
    const auto gives = [&](float threshold) { return out.room > 0 ? shear > threshold : excess(shear, threshold) > 0; };
    for (; i >= 0 && !out.mix && m.kind(s.id[i]) == Kind::Fine; --i) {
        const auto& next = m.soil[s.id[i]];
        const float settledHere = out.top - out.room <= ground + .02f ? 1.f : settled;
        if (!gives(next.threshold + (next.firm - next.threshold) * settledHere)) break;
        out.room += s.t[i];
    }
    // A mix stops giving way once its gravel cover reaches `armor`.
    if (i >= 0 && m.kind(s.id[i]) == Kind::Mix && gives(m.soil[s.id[i]].threshold))
        out.room += std::min(s.t[i], (armor - out.lag) / coarse) * (1 - coarse);
    out.available = out.room = std::max(0.f, std::min(out.room, out.top - line));
    // Limit the forecast to the material it actually sampled. The writer
    // can still honor an earlier cut when a new seam has appeared.
    if (survey && out.room > 0 && !out.mix) {
        const auto d = deposit(c, s, m, ground);
        if (d.depth > 0) {
            out.sandy = std::clamp(d.sand / d.depth, 0.f, 1.f);
            out.room = std::min(out.room, d.depth);
        }
    }
    return out;
}

inline Look surveySoil(const Cell& c, const Materials& m, float line, float ground, bool river) {
    return look(c, m, line, ground, river, INFINITY, true);
}

// Lower the surface by up to `drop`, splitting any mix. Returns the drop made. The column changes only on success.
inline float cut(Cell& c, const Materials& m, float line, float drop, float ground = -INFINITY) {
    Strata s;
    if (!std::isfinite(line) || !s.from(c)) return 0;
    const float start = s.height(c.base);
    drop = std::min(drop, start - line);
    if (!(drop > 1e-5f)) return 0;
    const auto d = deposit(c, s, m, ground);
    // The solver takes both fractions in proportion. Leave that same
    // mixture on the ground if the game saves between two partial cuts.
    if (d.sand > 0 && d.sand < d.depth && drop < d.depth) {
        const float fraction = drop / d.depth;
        for (int k = 0; k < s.n; ++k) s.t[k] -= d.layer[k] * fraction;
        drop = 0;
    }
    for (int guard = 0; guard < 8 && drop > 1e-5f && s.n; ++guard) {
        int i = s.n - 1;
        const bool covered = i > 0 && s.id[i] == m.gravel && s.t[i] < armor && m.kind(s.id[i - 1]) == Kind::Mix;
        if (covered) --i;
        const auto kind = m.kind(s.id[i]);
        if (kind == Kind::Stays) break;
        if (kind == Kind::Fine) {
            const float q = std::min(drop, s.t[i]);
            s.t[i] -= q;
            drop -= q;
        } else {
            if (!covered && s.n == 4) break;  // No slot for the gravel it leaves.
            const float left = armor - (covered ? s.t[i + 1] : 0);
            const float q = std::min({drop, s.t[i] * (1 - coarse), left * (1 - coarse) / coarse});
            if (q <= 1e-5f) break;
            s.t[i] -= q / (1 - coarse);
            drop -= q;
            s.push(m.gravel, q * coarse / (1 - coarse));
        }
        // Remove roundoff only from the soil we cut. The deposit threshold
        // would discard real remainders and let water cut past the floor.
        if (s.t[i] <= 1e-5f) s.drop(i);
    }
    if (!(s.height(c.base) < start)) return 0;
    Cell next = c;
    if (!s.to(next)) return 0;
    const float made = start - next.height();
    if (!(made > 0)) return 0;
    disturb(next, made);
    c = next;
    return made;
}

// With no free slot, a mixed bar can grow in place. A single exposed
// material can accept only its own fraction. Otherwise a full column of
// sand could turn an entire muddy load into more sand.
inline bool fits(const Strata& s, const Materials& m, float sandShare) {
    if (s.n < 4) return true;
    if (m.kind(s.id[3]) != Kind::Fine) return false;
    if (sandShare < 0 || m.sand < 0 || m.fine == m.sand) return true;
    if (s.id[3] == m.sand) return s.id[2] == m.fine || sandShare == 1;
    if (s.id[3] == m.fine) return s.id[2] == m.sand || sandShare == 0;
    return false;
}

// A profile supplies a sand fraction and a preferred surface. A direct
// fill without a profile supplies only one material.
inline float fill(Cell& c, const Materials& m, float rise, int material = -1, float sandShare = -1) {
    Strata s;
    if (material < 0) material = m.fine;
    if (material < 0 || material >= 32 || m.kind(material) != Kind::Fine || !(rise > thin) || !s.from(c)) return 0;
    if (!fits(s, m, sandShare)) return 0;
    const float start = c.height();
    const bool blend = sandShare >= 0 && sandShare <= 1 && m.sand >= 0 && m.fine >= 0 && m.sand != m.fine &&
                       (material == m.sand || material == m.fine);
    const int other = material == m.sand ? m.fine : m.sand;
    const float lower = blend ? rise * (material == m.sand ? 1 - sandShare : sandShare) : 0;
    const bool split = lower > thin && rise - lower > thin;
    if (blend && s.n == 4 && ((s.id[3] == m.sand && s.id[2] == m.fine) || (s.id[2] == m.sand && s.id[3] == m.fine))) {
        // Reuse the exposed pair in either order when both slots are full.
        const float top = rise * (s.id[3] == m.sand ? sandShare : 1 - sandShare);
        s.t[2] += rise - top;
        s.t[3] += top;
    } else if (split && s.n >= 2 && s.id[s.n - 1] == material && s.id[s.n - 2] == other) {
        s.t[s.n - 2] += lower;
        s.t[s.n - 1] += rise - lower;
    } else if (split && (s.n <= 2 || (s.n == 3 && s.id[2] == other))) {
        s.push(other, lower);
        s.push(material, rise - lower);
    } else if (split && s.n == 3 && s.id[2] == material) {
        // With one slot left, merge the matching surface and put the second
        // fraction just underneath. Appending it would cap a muddy bar with sand.
        const float top = s.t[2] + (rise - lower);
        s.id[2] = other;
        s.t[2] = lower;
        s.push(material, top);
    } else if (s.n == 4 && m.kind(s.id[3]) == Kind::Fine) s.t[3] += rise;
    else {
        // Without two layers, surface interpolation alone could turn a
        // sheet of pure mud into sand from a neighboring bar.
        if (blend) material = sandShare > .5f ? m.sand : m.fine;
        s.push(material, rise);
    }
    Cell next = c;
    if (!s.to(next)) return 0;
    const float made = next.height() - start;
    if (!(made > 0) || !std::isfinite(made)) return 0;
    // Packing belongs to the whole column. Blend toward loose soil over the first 10 cm.
    const float share = std::min(1.f, rise / .1f), fresh = std::min<float>(next.packing, .5f * 65535);
    next.packing = uint16_t(next.packing + (fresh - next.packing) * share);
    disturb(next, made);
    c = next;
    return made;
}

inline constexpr float damp = .01f;       // Water deeper than this counts when a change picks its columns.

// Exclude full columns before distributing a deposit. Otherwise one low, unwritable column can
// absorb the whole plan and stall deposits across the cell. Adjacent identical layers share a slot.
inline float fillRoom(const Cell& c, const Materials& m, float available, float sandShare = -1) {
    if (!(available > thin)) return 0;
    Strata s;
    if (!s.from(c)) return 0;
    if (!fits(s, m, sandShare)) return 0;
    return std::min(available, 10.f);
}

// One 4x4 group of columns, the size of a flow cell, with the ring of ground around it. The physics works in squares of
// this size. Spreading a change by what has already changed around it keeps those squares out of the banks.
struct Patch {
    Cell column[16]{};
    float line[16]{};
    float original[16]{};
    bool river{};
    bool open[16]{};       // False where the game refuses edits or the column lies off the map.
    float rise[6][6]{};    // Bed heights for a fill, relative changes for a cut. Large values mark the map edge.
    float depth[16]{};     // Water over each column.
    float distance2[16]{}; // Squared distance to the nearest current, in square meters.
    bool contact{};
    float level{INFINITY}; // Last measured water surface, for a receding shoreline.
    uint16_t wetted{0xffff}; // Actual submerged footprint at that measurement.
    bool changed[16]{};
    int size{16};          // Columns on the map.

    float& at(int i) { return rise[i / 4 + 1][i % 4 + 1]; }
    void touch(int x, int z, float pitch) {
        for (int i = 0; i < 16; ++i) {
            const int dx = i % 4 - x, dz = i / 4 - z;
            const float d = pitch * pitch * (dx * dx + dz * dz);
            if (!contact || d < distance2[i]) distance2[i] = d;
        }
        contact = true;
    }
    // How far the change in a column stands over the change in the columns next to it.
    float lean(int i) const {
        const int y = i / 4 + 1, x = i % 4 + 1;
        float sum = 0;
        for (float next : {rise[y - 1][x], rise[y + 1][x], rise[y][x - 1], rise[y][x + 1]})
            if (next < 1e5f) sum += std::clamp(rise[y][x] - next, -1.f, 1.f);
        return sum / 4;
    }

    // Find the closest profile with the requested volume. A common height offset
    // conserves soil as the layer pinches out against high spots and the water's edge.
    void distribute(const Relief* profile, const float* moved, float want, const float* room, const float* mobility,
                    float* plan, bool wet, bool down) const {
        if (!(want > 0)) return;
        float weight[16]{}, mean = 0;
        float offset[16]{};
        bool covered = true;
        int count = 0;
        for (int i = 0; i < 16; ++i) {
            if (!(room[i] > 0)) continue;
            const float z = column[i].height();
            mean += z, ++count;
            covered &= depth[i] > .04f;
            offset[i] = z;
        }
        if (!count) return;
        mean /= count;
        // Fit a plane before looking for hollows. Keep the slope during
        // drawdown or every meter of an exposed lake bed gets a stripe.
        // The sum of squared distances from each centerline is 20.
        const bool plane = count == 16 && (covered || !down);
        float dx = 0, dy = 0;
        if (plane)
            for (int i = 0; i < 16; ++i) {
                dx += (i % 4 - 1.5f) * (offset[i] - mean) / 20;
                dy += (i / 4 - 1.5f) * (offset[i] - mean) / 20;
            }
        float low = INFINITY, high = -INFINITY;
        for (int i = 0; i < 16; ++i) {
            if (!(room[i] > 0)) continue;
            offset[i] -= mean + (i % 4 - 1.5f) * dx + (i / 4 - 1.5f) * dy;
            low = std::min(low, offset[i]), high = std::max(high, offset[i]);
        }
        // A neighboring job can already be on the ground. Its edge alone
        // mustn't create a ridge on a flat bed.
        const float roughness = std::min(.05f, high - low);
        float lo = INFINITY, hi = -INFINITY;
        for (int i = 0; i < 16; ++i) {
            if (!(room[i] > 0)) continue;
            const float target = profile ? profile->bed[i] - (moved ? moved[i] : 0) : 0;
            // Fill small hollows first. Limit the influence of cliffs to keep
            // a high bank from pushing a whole bar into one low column.
            const float slope = std::clamp(offset[i], -.12f, .12f);
            const float ridge = std::clamp(lean(i), -roughness, roughness);
            // The profile already corrects for earlier writes. A checkerboard
            // has twice its amplitude in lean(), so a full correction would
            // amplify it on every pass. Keep the combined gain less than one.
            if (down) {
                const float dry = depth[i] > damp ? 0.f : .05f;
                // Taper lateral cuts inland from the actual contact point.
                // A 1:2 slope lets the bank retreat as the toe erodes.
                const float inland = contact ? .5f * std::sqrt(distance2[i]) : 0;
                weight[i] = -target + (plane ? ridge : lean(i)) * .25f - slope * .1f - dry - inland;
            } else {
                const float shallow = wet && !plane ? std::max(0.f, .04f - depth[i]) : 0;
                weight[i] = target - slope / 3 - ridge * .125f - shallow;
            }
            lo = std::min(lo, -weight[i]);
            hi = std::max(hi, std::min(want, room[i]) / mobility[i] - weight[i]);
        }
        for (int pass = 0; pass < 24; ++pass) {
            const float mid = (lo + hi) * .5f;
            float volume = 0;
            for (int i = 0; i < 16; ++i) volume += std::clamp(mobility[i] * (weight[i] + mid), 0.f, room[i]);
            if (volume < want) lo = mid;
            else hi = mid;
        }
        for (int i = 0; i < 16; ++i) plan[i] = std::clamp(mobility[i] * (weight[i] + lo), 0.f, room[i]);
        float dust = 0;
        const float minimum = down ? 1e-5f : thin;
        for (int i = 0; i < 16; ++i)
            if (plan[i] <= minimum) dust += plan[i], plan[i] = 0;
        for (int round = 0; round < 16 && dust > 1e-5f; ++round) {
            int best = -1;
            for (int i = 0; i < 16; ++i) {
                if (room[i] <= plan[i] || plan[i] + dust <= minimum) continue;
                if (best < 0 || weight[i] > weight[best]) best = i;
            }
            if (best < 0) break;
            const float add = std::min(dust, room[best] - plan[best]);
            plan[best] += add;
            dust -= add;
        }
    }

    // Carve a bank from its wet edge or lay sediment on the submerged part of the bed.
    // Return the mean height change so that only soil actually moved leaves the budget.
    float shape(const Materials& m, float amount, int material = -1, const Relief* profile = nullptr, const float* moved = nullptr) {
        float room[16]{}, plan[16]{}, total = 0, mobility[16]{}, fastest = 0;
        const bool down = amount < 0;
        bool wet = false;
        for (float h : depth) wet |= h > (profile && std::isfinite(level) ? .002f : thin);
        for (int i = 0; i < 16; ++i) {
            changed[i] = false;
            if (!open[i]) continue;
            mobility[i] = 1;
            if (down) {
                // Bed scour follows the channel inside a flow cell. A
                // retreating bank can also lose soil along its exposed face.
                if (profile && !profile->bank && (wet ? depth[i] <= .002f : !(wetted & (1 << i)))) continue;
                const float shear = profile && profile->shear > 0 ? profile->shear : INFINITY;
                const auto soil = look(column[i], m, line[i], original[i], river, shear);
                room[i] = soil.room;
                if (profile && profile->shear > 0) {
                    // Test each exposed material before distributing the cut.
                    // End the cut at the base of the sand before exposing buried clay.
                    const float resistance = soil.mix ? std::max(0.f, 1 - soil.lag / armor) * (1 - coarse) : 1.f;
                    mobility[i] = soil.rate * excess(profile->shear, soil.threshold) * resistance;
                    if (!(mobility[i] > 0)) room[i] = 0;
                }
            } else {
                const float share = profile ? profile->sandShare : -1;
                if (wet) room[i] = fillRoom(column[i], m, std::min(depth[i], level - column[i].height()), share);
                else if ((wetted & (1 << i)) && (!profile || std::isfinite(level)))
                    room[i] = fillRoom(column[i], m, level - column[i].height(), share);
                if (profile) room[i] = std::min(room[i], profile->limit);
            }
            total += room[i];
            if (room[i] > 0) fastest = std::max(fastest, mobility[i]);
        }
        if (!(fastest > 0)) return 0;
        for (int i = 0; i < 16; ++i)
            mobility[i] = room[i] > 0 ? std::max(.001f, mobility[i] / fastest) : 0;
        distribute(profile, moved, std::min(std::abs(amount) * size, total), room, mobility, plan, wet, down);
        float made = 0;
        for (int i = 0; i < 16; ++i) {
            if (plan[i] <= 0) continue;
            const int type = profile && m.sand >= 0 && (profile->sand & (1 << i)) ? m.sand : material;
            const float d = down ? -cut(column[i], m, line[i], plan[i], original[i])
                                 : fill(column[i], m, plan[i], type, profile ? profile->sandShare : -1.f);
            changed[i] = d != 0;
            at(i) += d;
            made += d;
        }
        return made / size;
    }
};

}  // namespace erosion
