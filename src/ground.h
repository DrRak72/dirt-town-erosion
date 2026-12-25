// Reads and edits the live ground. Use only on the simulation thread. Other threads get copies.
#pragma once
#include "surface.h"
#include "rivers.h"
#include "soil.h"

namespace erosion {

struct Timer {
    LARGE_INTEGER from{};
    Timer() { QueryPerformanceCounter(&from); }
    double ms() const {
        static const double rate = [] {
            LARGE_INTEGER r{};
            QueryPerformanceFrequency(&r);
            return double(r.QuadPart) / 1000;
        }();
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        return double(now.QuadPart - from.QuadPart) / rate;
    }
};

// A flow cell represents one column in native mode and a 4x4 average otherwise.
struct Spot {
    float z, rate, threshold, lag, room, sandy;
    bool mix;
    EditHold shut;
    float edge{};  // On the map's edge: the slope at which water leaves.
    std::vector<Portion> portions;
    float available{};  // Depth to the hard floor, including any measured deposit.
};
// One 8x8 group of flow cells. The game locks and sends 32x32 groups of columns.
struct Sample {
    int block{};
    bool detail{};  // False: only `z` is filled in, because no water is near.
    bool wrote{};   // Answers a job. `made` holds the height change of each cell.
    Spot spot[64]{};
    float made[64]{};
    uint64_t asked{};  // One bit for each cell that the job wanted to change.
};
struct Job {
    uint64_t changed{};  // Pending columns in row-major write order.
    int block{};
    float change[64]{};
    Relief shape[64]{};
};

inline constexpr float offMap = 1e6f;

struct Ground {
    bool native{};
    gt::earth::Surface surface{};
    Materials materials{};
    double filled{}, sandFilled{};  // Cubic meters of successful deposits, measured from the terrain layers.
    Frame frame{};
    const Cell* column{};
    const std::vector<float>* original{};    // One height per column.
    const std::vector<uint8_t>* rivers{};    // One flag per 4x4 columns in both modes. Null during the search.
    struct Retry {
        uint32_t until{};
        EditHold hold{};
        void record(uint32_t now, float requested, float made, bool lostContact = false, uint32_t wait = 60) {
            // A dry tip can lose contact between the survey and the write.
            // Recheck on the next flow update instead of freezing it for a minute.
            if (made || (requested < 0 && lostContact)) hold = writable;
            else until = now + wait, hold = requested < 0 ? noCut : noFill;
        }
        EditHold state(uint32_t now, bool stuck) const {
            return stuck ? lockedCell : until > now ? hold : writable;
        }
    };
    std::vector<Retry> shutUntil;
    // Allocate a history only for blocks the mod edits. The next write must include the part
    // of the shape already on the ground, without treating a player's earlier dig as erosion.
    std::vector<std::vector<float>> moved;
    struct Shore {
        float level{};
        float covered{-INFINITY}; // Last level over all columns during this drawdown.
        uint16_t wet{};
        bool film{};
        bool dry{true};
    };
    std::vector<Shore> shore;   // Last submerged columns where the current could carry soil.
    std::vector<float> nativeShore;  // Last water level per column. Never wet starts at negative infinity.

    // Reopen every tick so that no pointer survives a change of site.
    bool open(uintptr_t site, const gt::earth::Engine& engine) {
        column = nullptr;
        if (!surface.open(site, engine)) return false;
        const auto& g = surface.grid;
        const int span = native ? 1 : 4;
        frame = {(g.h + span - 1) / span, (g.w + span - 1) / span, g.size * span, g.x0 * g.size, g.z0 * g.size};
        column = reinterpret_cast<const Cell*>(surface.terrain.columns);
        return surface.terrain.depths != 0;
    }
    int blockRows() const { return (frame.rows + 7) / 8; }
    int blockCols() const { return (frame.cols + 7) / 8; }
    int blocks() const { return blockRows() * blockCols(); }
    int physical(int block) const {
        if (!native) return block;
        const int across = blockCols();
        return block / across / 4 * surface.grid.blocks + block % across / 4;
    }
    bool locked(int block) const { return Peek<uint8_t>(surface.tiles + size_t(physical(block)) * 72 + 0x30) != 0; }
    bool inRiver(int r, int c) const {
        if (!rivers) return false;
        if (native) return (*rivers)[size_t(r / 4) * ((frame.cols + 3) / 4) + c / 4] != 0;
        return (*rivers)[size_t(r) * frame.cols + c] != 0;
    }

    float limit{cutLimit};      // Meters under the original surface where cuts stop. 0 for no limit.
    std::vector<uint8_t> kept;  // By column: original ground here stays, but deposits on it can wash away.

    // A column as water finds it.
    Cell layers(uint32_t index) const {
        const Cell c = thaw(column[index], materials, (*original)[index]);
        return limit > 0 ? c : deepen(c, materials);
    }
    // Keep the bed at the map's edge and around the springs. The river that continues past the edge holds up the bed
    // there, and without it the outlet drops and the cut works its way up the whole river.
    template <class Springs> void keep(const Springs& springs) {
        const auto& g = surface.grid;
        const int edge = std::max(1, int(std::lround(1 / g.size))), reach = 4 * edge;
        kept.assign(size_t(g.w) * g.h, 0);
        for (int z = 0; z < g.h; ++z)
            for (int x = 0; x < g.w; ++x)
                if (z < edge || x < edge || z >= g.h - edge || x >= g.w - edge) kept[size_t(z) * g.w + x] = 1;
        for (const auto& s : springs)
            for (int z = std::max(0, s.z - g.z0 - reach); z <= std::min(g.h - 1, s.z - g.z0 + reach); ++z)
                for (int x = std::max(0, s.x - g.x0 - reach); x <= std::min(g.w - 1, s.x - g.x0 + reach); ++x) {
                    const int dz = z - (s.z - g.z0), dx = x - (s.x - g.x0);
                    if (dz * dz + dx * dx <= reach * reach) kept[size_t(z) * g.w + x] = 1;
                }
    }
    // The height where every cut stops. Maps come with 10 m of ground above the column's base.
    float line(uint32_t index) const {
        const float last = limit > 0 ? std::max((*original)[index] - limit, column[index].base + lastSoil) : layers(index).base + lastSoil;
        return !kept.empty() && kept[index] ? std::max(last, (*original)[index]) : last;
    }
    // Visit the flow cells of a block that lie on the map: k is 0 to 63.
    template <class Visit> void cells(int block, Visit visit) const {
        const int by = block / blockCols() * 8, bx = block % blockCols() * 8;
        for (int k = 0; k < 64; ++k) {
            const int r = by + k / 8, c = bx + k % 8;
            if (r < frame.rows && c < frame.cols) visit(k, r, c);
        }
    }
    template <class Visit> int columns(int r, int c, Visit visit) const {
        if (native) {
            visit(0, uint32_t(r) * surface.grid.w + c);
            return 1;
        }
        int n = 0;
        for (int i = 0; i < 16; ++i) {
            const int z = r * 4 + i / 4, x = c * 4 + i % 4;
            if (z < surface.grid.h && x < surface.grid.w) visit(i, uint32_t(z) * surface.grid.w + x), ++n;
        }
        return n;
    }

    // The slope at which water leaves the map from a flow cell on its edge. The game's water program (water_out.dxil)
    // lets water out of an edge column only where the column behind it stands higher, as if the ground went on falling
    // like that beyond the map. The flow grows with the root of that slope, so this averages the roots.
    float exit(int r, int c) const {
        const auto& g = surface.grid;
        if (r && c && r < frame.rows - 1 && c < frame.cols - 1) return 0;
        float sum = 0;
        columns(r, c, [&](int, uint32_t i) {
            const int z = int(i / g.w), x = int(i % g.w);
            const auto side = [&](bool here, int behind) {
                if (here) sum += std::sqrt(std::max(0.f, column[int(i) + behind].height() - column[i].height()) / g.size);
            };
            if (g.h > 1) side(z == 0, g.w), side(z == g.h - 1, -g.w);
            if (g.w > 1) side(x == 0, 1), side(x == g.w - 1, -1);
        });
        return std::min(sum * sum / (native ? 1 : 16), .5f);
    }

    // Surface heights only.
    void glance(int block, Sample& s) const {
        s.block = block;
        s.detail = false;
        for (auto& spot : s.spot) spot.z = offMap;
        cells(block, [&](int k, int r, int c) {
            float z = 0;
            const int n = columns(r, c, [&](int, uint32_t i) { z += column[i].height(); });
            s.spot[k].z = std::isfinite(z) ? z / n : offMap;
        });
    }
    void inspect(int block, uint32_t now, Sample& s) const {
        s.block = block;
        s.detail = true;
        // A full native survey replaces every spot. Only partial blocks need padding.
        const auto clear = [](Spot& spot) { spot = {offMap, 0, 0, 0, 0, 0, false, lockedCell}; };
        if (!native || frame.rows % 8 || frame.cols % 8)
            for (auto& spot : s.spot) clear(spot);
        const bool stuck = locked(block);
        cells(block, [&](int k, int r, int c) {
            const size_t cell = size_t(r) * frame.cols + c;
            float z = 0, rate = 0, threshold = INFINITY, lag = 0, room = 0, sandy = 0, available = 0;
            Portion part[16];
            int types = 0, mix = 0;
            const bool river = inRiver(r, c);
            if (native) {
                const float height = column[cell].height();
                if (!std::isfinite(height)) return clear(s.spot[k]);
                const auto l = surveySoil(layers(uint32_t(cell)), materials, line(uint32_t(cell)),
                                          (*original)[cell], river);
                s.spot[k] = {height, l.room > 0 ? l.rate : 0, l.threshold, l.lag, l.room, l.sandy, l.mix,
                             shutUntil[cell].state(now, stuck), exit(r, c)};
                s.spot[k].available = l.available;
                return;
            }
            const int n = columns(r, c, [&](int, uint32_t i) {
                const auto l = surveySoil(layers(i), materials, line(i), (*original)[i], river);
                z += column[i].height();
                if (!(l.rate > 0 && l.room > 0)) return;
                rate += l.rate, room += l.room, sandy += l.sandy * l.rate;
                available += l.available;
                threshold = std::min(threshold, l.threshold);
                int j = 0;
                while (j < types && (part[j].threshold != l.threshold || part[j].sandy != l.sandy || part[j].mix != l.mix)) ++j;
                if (j == types) part[types++] = {0, l.threshold, l.sandy, l.mix};
                part[j].weight += l.rate;
                if (l.mix) ++mix, lag += l.lag;
            });
            if (!std::isfinite(z)) return;
            auto& spot = s.spot[k];
            spot = {z / n, rate / n, types ? threshold : 0, mix ? lag / mix : 0, room / n, types ? sandy / rate : .25f, mix > 0,
                    shutUntil[cell].state(now, stuck), exit(r, c)};
            spot.available = available / n;
            if (types > 1) {
                for (int j = 0; j < types; ++j) part[j].weight /= rate;
                spot.portions.assign(part, part + types);
            } else if (types) spot.sandy = part[0].sandy;
        });
    }

    // Mean depth of the water over each flow cell in rows [first, last). Marks blocks that hold water.
    void depths(int first, int last, WaterSurvey& seen, std::vector<uint8_t>& wet) {
        const auto* depth = reinterpret_cast<const float*>(surface.terrain.depths);
        const auto& g = surface.grid;
        if (native) {
            const int across = blockCols();
            for (int r = first; r < std::min(last, frame.rows); ++r) {
                size_t i = size_t(r) * frame.cols;
                const size_t row = size_t(r / 8) * across;
                for (int c = 0; c < frame.cols; ++c, ++i) {
                    const float h = depth[i];
                    auto& sample = seen.cells[i];
                    sample = {h > 0 && h < 1e4f ? h : 0};
                    if (sample.depth <= thin) continue;
                    const float bed = column[i].height();
                    nativeShore[i] = bed + h;
                    if (h > .02f) {
                        sample.bed = bed;
                        wet[row + c / 8] = 2;
                    }
                }
            }
            return;
        }
        for (int r = first; r < std::min(last, frame.rows); ++r) {
            for (int c = 0; c < frame.cols; ++c) {
                const int x1 = std::min(4, g.w - c * 4), z1 = std::min(4, g.h - r * 4);
                float sum = 0, deepest = 0;
                float side[4]{};
                size_t low = 0;
                uint16_t area = 0;
                for (int z = 0; z < z1; ++z) {
                    const size_t start = size_t(r * 4 + z) * g.w + c * 4;
                    for (int x = 0; x < x1; ++x) {
                        const float h = depth[start + x];
                        if (!(h > 0 && h < 1e4f)) continue;
                        sum += h;
                        if (!x) side[0] += h;
                        if (x + 1 == x1) side[1] += h;
                        if (!z) side[2] += h;
                        if (z + 1 == z1) side[3] += h;
                        if (h > thin) area |= uint16_t(1 << (z * 4 + x));
                        if (h > deepest) deepest = h, low = start + x;
                    }
                }
                // A retreating film holds little sediment. Keep the last mobile
                // footprint until a fresh channel wets the bed again.
                auto& prior = shore[size_t(r) * frame.cols + c];
                if (area) {
                    const float level = column[low].height() + deepest;
                    // A lagging thin deposit arrived before the last trickle
                    // narrowed to one row. Forget the earlier shore when a
                    // new channel flows in or the level starts to rise.
                    if (area == 0xffff) prior.covered = level;
                    else if (prior.dry || (area & ~prior.wet) || level > prior.level + .002f)
                        prior.covered = -INFINITY;
                    const bool film = deepest <= .02f;
                    if (!film || prior.film || prior.dry || !(area & prior.wet)) {
                        prior.level = level;
                        prior.wet = area;
                        prior.film = film;
                    }
                }
                prior.dry = !area;
                sum /= float(x1 * z1);
                if (!(sum > 0 && sum < 1e4f)) sum = 0;
                const size_t cell = size_t(r) * frame.cols + c;
                auto& sample = seen.cells[cell];
                sample = {sum};
                auto& sides = seen.sides[cell];
                sides = {};
                if (area)
                    for (int k = 0; k < 4; ++k)
                        sides.mm[k] = uint16_t(std::min(65534.f, side[k] * 1000 / (k < 2 ? z1 : x1) + .5f));
                if (area == 0xffff && sum > .02f) {
                    float bed = 0;
                    columns(r, c, [&](int, uint32_t i) { bed += column[i].height(); });
                    sample.bed = bed / 16;
                }
                if (sum > .02f) wet[size_t(r / 8) * g.blocks + c / 8] = 2;
            }
        }
    }

    // Change one flow cell and return the mean change that reached the game.
    float change(int r, int c, float amount, const Relief& shape, uint32_t (&wrote)[16], int& written,
                 bool* lostContact = nullptr) {
        if (lostContact) *lostContact = false;
        if (native) return changeColumn(r, c, amount, shape, wrote, written, lostContact);
        const auto& g = surface.grid;
        const auto* depth = reinterpret_cast<const float*>(surface.terrain.depths);
        const bool own = !std::isnan(shape.surface), flooded = own && shape.surface < INFINITY;
        Patch p;
        for (int y = 0; y < 6; ++y)
            for (int x = 0; x < 6; ++x) {
                const int z = r * 4 + y - 1, q = c * 4 + x - 1;
                p.rise[y][x] = offMap;
                if (z < 0 || z >= g.h || q < 0 || q >= g.w) continue;
                const size_t id = size_t(z) * g.w + q;
                const float h = column[id].height();
                const bool ring = x == 0 || x == 5 || y == 0 || y == 5;
                if (shape.bank && shape.contact(x, y) &&
                    (own ? ring || (flooded && shape.surface - h > damp) : depth[id] > damp && depth[id] < 1e4f))
                    p.touch(x - 1, y - 1, g.size);
                // Deposition fills local hollows. Bank retreat follows the change
                // in height relative to the original surface.
                p.rise[y][x] = amount > 0 ? h : h - (*original)[id];
            }
        const auto last = shore[size_t(r) * frame.cols + c];
        p.river = inRiver(r, c);
        p.level = last.level;
        p.wetted = last.wet;
        float surfaceLevel = -INFINITY;
        uint32_t index[16]{};
        Cell before[16];
        p.size = columns(r, c, [&](int i, uint32_t id) {
            index[i] = id;
            before[i] = column[id];
            p.column[i] = amount < 0 ? layers(id) : before[i];
            p.line[i] = line(id);
            p.original[i] = (*original)[id];
            p.depth[i] = depth[id] > 0 && depth[id] < 1e4f ? depth[id] : 0;
            if (p.depth[i] > .002f) surfaceLevel = std::max(surfaceLevel, before[i].height() + p.depth[i]);
            p.open[i] = std::isfinite(before[i].height()) && surface.available(id, true);
        });
        if (surfaceLevel > -INFINITY) p.level = surfaceLevel;
        else if (amount > 0 && amount <= .02f && std::isfinite(last.covered)) {
            p.level = last.covered;
            p.wetted = 0xffff;
        }
        if (own) {
            // The solver's water covers the bed that it cut. Where it left soil dry, any column can take the change.
            float top = -INFINITY;
            for (int i = 0; i < 16; ++i)
                if (p.open[i]) top = std::max(top, before[i].height());
            p.wetted = 0xffff;
            p.level = flooded ? shape.surface : top + std::abs(amount) + thin;
            for (int i = 0; i < 16; ++i)
                p.depth[i] = flooded && p.open[i] ? std::max(amount < 0 ? .05f : 0.f, shape.surface - before[i].height()) : 0;
        }
        auto& block = moved[size_t(r / 8) * g.blocks + c / 8];
        if (block.empty()) block.resize(1024);
        float* history = block.data() + (r % 8 * 8 + c % 8) * 16;
        p.shape(materials, amount, materials.fine, &shape, history);
        float made = 0;
        for (int i = 0; i < 16; ++i)
            if (p.changed[i] && commit(index[i], before[i], p.column[i])) {
                const float change = p.column[i].height() - before[i].height();
                history[i] += change;
                made += change;
                wrote[written++] = index[i];
            }
        return made / p.size;
    }

  private:
    // A native request already has its own volume, shear and sediment mix.
    // Check the live water and layers again before applying that one change.
    float changeColumn(int r, int c, float amount, const Relief& shape, uint32_t (&wrote)[16], int& written,
                       bool* lostContact) {
        const uint32_t i = uint32_t(r) * frame.cols + c;
        if (!surface.available(i, true)) return 0;
        const auto* depth = reinterpret_cast<const float*>(surface.terrain.depths);
        const Cell before = column[i];
        const float height = before.height();
        // The water of a time lapse covers the bed that it cut, and leaves other columns dry.
        const bool own = !std::isnan(shape.surface);
        const float water = own ? shape.surface < INFINITY ? std::max(.05f, shape.surface - height) : 0 : depth[i];
        if (!(water >= 0 && water < 1e4f) || !std::isfinite(height)) return 0;
        Cell next = before;
        if (amount < 0) {
            // A dry face can retreat only while the current still touches it.
            if (water <= .002f && !own) {
                const auto wet = [&](int face, int offset) {
                    return (shape.bank & face) && depth[i + offset] > damp && depth[i + offset] < 1e4f;
                };
                const auto connected = [&] {
                    const int delta[] = {-1, 1, -frame.cols, frame.cols};
                    const int span[] = {c, frame.cols - 1 - c, r, frame.rows - 1 - r};
                    for (int dir = 0; dir < 4; ++dir) {
                        const int n = (shape.failurePath >> (2 * dir)) & 3;
                        if (!n || n > span[dir]) continue;
                        const int j = int(i) + n * delta[dir];
                        if (!(depth[j] > .002f && depth[j] < 1e4f && column[j].height() < height)) continue;
                        bool intact = true;
                        for (int k = 1; k < n; ++k) {
                            const int m = int(i) + k * delta[dir];
                            if (!surface.available(m, true) || column[m].height() <= column[j].height() ||
                                !look(layers(m), materials, line(m),
                                      (*original)[m], inRiver(m / frame.cols, m % frame.cols)).room) intact = false;
                        }
                        if (intact) return true;
                    }
                    return false;
                };
                if (!connected() && !(c && wet(Relief::west, -1)) && !(c + 1 < frame.cols && wet(Relief::east, 1)) &&
                    !(r && wet(Relief::north, -frame.cols)) && !(r + 1 < frame.rows && wet(Relief::south, frame.cols))) {
                    // A cut planned underwater has no bank mask. If its crest
                    // emerged, verify support against the current terrain.
                    int exposed = 0;
                    for (int o : {-1, 1, -frame.cols, frame.cols}) {
                        if ((o == -1 && !c) || (o == 1 && c + 1 == frame.cols) ||
                            (o == -frame.cols && !r) || (o == frame.cols && r + 1 == frame.rows)) continue;
                        if (depth[i + o] > .002f && depth[i + o] < 1e4f &&
                            column[i + o].height() < height - .1f) ++exposed;
                    }
                    if (exposed < 3) {
                        if (lostContact) *lostContact = true;
                        return 0;
                    }
                }
            }
            next = layers(i);
            const float floor = line(i);
            const float shear = !shape.failurePath && shape.shear > 0 ? shape.shear : INFINITY;
            const auto soil = look(next, materials, floor, (*original)[i], inRiver(r, c), shear);
            if (!cut(next, materials, floor, std::min(-amount, soil.room), (*original)[i])) return 0;
        } else {
            // A delayed deposit can settle on the receding shore up to its last wet level.
            const float room = own ? amount : water > .002f ? water : nativeShore[i] - height;
            const int type = shape.sandShare > .5f && materials.sand >= 0 ? materials.sand : materials.fine;
            if (!fill(next, materials, std::min({amount, shape.limit, room}), type, shape.sandShare)) return 0;
        }
        if (!commit(i, before, next)) return 0;
        wrote[written++] = i;
        return next.height() - height;
    }

    bool commit(uint32_t i, const Cell& before, const Cell& after) {
        gt::earth::Address address{};
        if (surface.pending() >= gt::earth::Surface::capacity / 2 ||
            !surface.clear(i, before.height(), after.height(), address) || !surface.matches(i, before))
            return false;
        surface.engine.set(surface.ground, &address, &after);
        if (!surface.matches(i, after)) return false;
        if (after.height() > before.height()) {
            // Count material in all four layers. A thin cap can hide most of a deposit.
            double rise = 0, sand = 0;
            for (int k = 0; k < 4; ++k) {
                rise += double(after.thickness[k]) - before.thickness[k];
                if ((after.material[k] & 31) == materials.sand) sand += after.thickness[k];
                if ((before.material[k] & 31) == materials.sand) sand -= before.thickness[k];
            }
            const double area = double(surface.grid.size) * surface.grid.size;
            filled += area * rise;
            sandFilled += area * std::clamp(sand, 0., std::max(0., rise));
        }
        return true;
    }
};

}  // namespace erosion
