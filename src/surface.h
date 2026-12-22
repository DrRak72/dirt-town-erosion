// The game's ground columns, material table, water depths, and pipes, read from a loaded site of build 27535554.
// Offsets are specific to that build. Use only on the simulation thread.
#pragma once
#include "game_list.h"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <vector>

namespace hover {

template <class T> T Read(uintptr_t address) {
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(T));
    return value;
}

// The game's 32-byte ground column. Layers go from the bottom up.
struct Cell {
    float base;
    uint32_t data;
    uint16_t packing, moisture;
    uint8_t material[4];
    float thickness[4];

    float height() const {
        float y = base;
        for (float layer : thickness) y += layer;
        return y;
    }
};
static_assert(sizeof(Cell) == 32 && offsetof(Cell, packing) == 8 && offsetof(Cell, thickness) == 16);

struct Point {
    double x, z;
    Point operator-(Point b) const { return {x - b.x, z - b.z}; }
    Point operator*(double scale) const { return {x * scale, z * scale}; }
    double dot(Point b) const { return x * b.x + z * b.z; }
    double length() const { return std::sqrt(dot(*this)); }
};

struct Grid {
    int w, h, blocks;
    float size;
    int x0, z0;

    bool operator==(const Grid&) const = default;

    Point center(uint32_t index) const {
        return {(int(index % w) + x0 + 0.5) * size, (int(index / w) + z0 + 0.5) * size};
    }

    bool valid() const {
        return w > 0 && w <= 16384 && h > 0 && h <= 16384 && blocks == (w + 31) / 32 && size >= 0.05f && size <= 2 &&
               std::abs(double(x0)) < 1000000 && std::abs(double(z0)) < 1000000;
    }
};

// Each end is a point on the pipe floor. Project the entire cell onto
// the sloping bore so diagonal crossings leave no gaps at either mouth.
enum class Crossing { Clear, Cover, Protected };

struct Culvert {
    Point start, axis;
    double length, radius, floor, slope, padding, approachA, approachB;
    double workSpan = 0;

    bool from(Point a, Point b, double floorA, double floorB, double bore, double cell, double reachA, double reachB) {
        const Point d = b - a;
        length = d.length();
        if (!(length > 0 && std::isfinite(length) && std::isfinite(floorA) && std::isfinite(floorB) && bore > 0 &&
              std::isfinite(bore) && std::isfinite(reachA) && std::isfinite(reachB))) return false;
        start = a;
        axis = d * (1 / length);
        radius = bore * 0.5;
        floor = floorA;
        slope = (floorB - floorA) / length;
        padding = cell * 0.5 * (std::abs(axis.x) + std::abs(axis.z));
        // A stock mouth sample can reach one radius past its center.
        approachA = reachA + radius + padding;
        approachB = reachB + radius + padding;
        return true;
    }

    Crossing crossing(Point p, double surface, double grade) const {
        const auto d = p - start;
        const double along = d.dot(axis);
        const bool beyondMouth = along < -approachA || along > length + approachB;
        if (beyondMouth && (grade <= surface || along < -workSpan || along > length + workSpan)) return Crossing::Clear;
        const double across = std::max(0.0, std::abs(d.x * axis.z - d.z * axis.x) - padding);
        if (across > radius) return Crossing::Clear;
        // Keep every cell the game probes at either opening intact.
        if (!beyondMouth && (along <= padding || along >= length - padding)) return Crossing::Protected;
        const double center = floor + slope * along + radius;
        const double half =
            std::abs(slope) * padding + std::sqrt((radius * radius - across * across) * (1 + slope * slope));
        // A short pipe can drain across the rest of the work area. Beyond
        // the probes, reject only fill that enters the extended bore.
        if (beyondMouth) return surface < center + half && grade > center - half ? Crossing::Protected : Crossing::Clear;
        // A single ground column can't represent a void under new fill.
        // Both surfaces must clear the bore to grade existing cover.
        return std::min(surface, grade) > center + half ? Crossing::Cover : Crossing::Protected;
    }
};

// Rebuild from the site's current pipes, because a player can move or lay one at any time.
inline bool ReadPipes(std::vector<Culvert>& out, uintptr_t site, const Grid& grid, Point forward, double length,
                      double width) {
    out.clear();
    const auto table = Read<GameList>(site + 0x37E0);
    if (table.empty()) return true;
    if (!table.first || !table.valid() || table.size > size_t(grid.w) * grid.h) return false;
    const float reach = Read<float>(site + 0x12558);
    for (auto c = table.first; c < table.end(0xB8); c += 0xB8) {
        const auto a = Read<float>(c + 0x18), b = Read<float>(c + 0x1C);
        const auto bore = Read<float>(c + 0x24);
        const bool pipe = Read<int>(c + 0x98) >= 0;
        // Laid pipes probe outward to the site's mouth reach.
        // Road culverts can specify a separate reach at each end.
        const float fallback = Read<float>(site + 0x3608);
        const float first = pipe ? reach : (a > 0 ? a : fallback);
        const float last = pipe ? reach : (b > 0 ? b : fallback);
        Culvert shape{};
        if (!shape.from({Read<float>(c), Read<float>(c + 8)}, {Read<float>(c + 12), Read<float>(c + 20)},
                        Read<float>(c + 4), Read<float>(c + 16), bore > 0 ? bore : Read<float>(site + 0x3600), grid.size,
                        std::max(first, grid.size), std::max(last, grid.size))) return false;
        // Project the full work rectangle onto the pipe. Even a
        // crossing at one corner can affect the opposite edge.
        const Point across{forward.z, -forward.x};
        shape.workSpan = (length + grid.size) * std::abs(shape.axis.dot(forward)) +
                         width * std::abs(shape.axis.dot(across)) + shape.radius + shape.padding;
        out.push_back(shape);
    }
    return true;
}

}

namespace gt::earth {
using hover::Cell;
using hover::Read;

// The game's column API. It queues the column and refreshes collision and the visible ground.
struct Address { uint32_t index; int layer; uint32_t local; };
struct Engine {
    Address* (*resolve)(Address*, uintptr_t, uint32_t, float);
    const Cell* (*get)(uintptr_t, uint32_t);
    void (*set)(uintptr_t, const Address*, const Cell*);
};

// Stock soil wear clears these two fields at full wear. The flags stay at
// fixed byte offsets in the column, independent of the material layers.
inline void clearGrass(Cell& cell) {
    cell.material[1] &= 31;
    cell.material[2] &= 31;
}

// The addresses of the site's columns and water depths.
struct Terrain {
    uintptr_t columns{}, depths{};

    bool read(uintptr_t site, const hover::Grid& grid) {
        columns = depths = 0;
        const auto ground = site + 0x3978;
        const auto cells = size_t(grid.w) * grid.h;
        const auto data = Read<GameList>(ground + 0xF0);
        if (data.count(sizeof(Cell)) < cells) return false;
        columns = data.first;
        const auto water = Read<GameList>(ground + 0x1E0);
        if (!water.empty()) {
            if (water.count(sizeof(float)) != cells) return false;
            depths = water.first;
        }
        return diggable(site);
    }
    float depth(uint32_t index) const { return depths ? Read<float>(depths + index * sizeof(float)) : 0.f; }

private:
    // Reject a site whose material table has nothing that a player can dig.
    static bool diggable(uintptr_t site) {
        const auto table = Read<GameList>(site + 0x31B8);
        const size_t n = std::min<size_t>(32, table.count(0x178));
        for (size_t i = 0; i < n; ++i) {
            const auto p = table.first + i * 0x178;
            if (Read<uint8_t>(p + 0x48)) continue;
            if (!Read<uint8_t>(p + 0x40)) return true;
            const auto name = Read<const char*>(p);
            const auto length = Read<size_t>(p + 8);
            if (!name || (length != 4 && length != 6)) continue;
            const std::string_view hard(name, length);
            if (hard == "rock" || hard == "quartz") return true;
        }
        return false;
    }
};

struct Surface {
    uintptr_t site, ground, tiles;
    Terrain terrain{};
    hover::Grid grid{};
    std::vector<hover::Culvert> pipes;
    Engine engine;
    // The game's queue of changed columns. Callers leave the simulation half of it.
    static constexpr size_t capacity = 0x1FFFF;
    size_t pending() const { return Read<size_t>(ground + 0x150); }

    bool open(uintptr_t s, Engine functions) {
        site = s;
        ground = s + 0x3978;
        engine = functions;
        grid = {Read<int>(ground + 0x9C), Read<int>(ground + 0xA0), Read<int>(ground + 0xA4),
                Read<float>(ground + 0xAC), Read<int>(ground + 0xBC), Read<int>(ground + 0xC0)};
        if (!grid.valid() || !terrain.read(s, grid)) return false;
        const auto table = Read<GameList>(s + 0x16498);
        const size_t count = size_t(grid.blocks) * ((grid.h + 31) / 32);
        tiles = table.first;
        return table.count(72) >= count && Read<GameList>(ground + 0x238).count(24) >= count;
    }
    bool available(uint32_t index, bool wall = false) const {
        const auto tile = index / grid.w / 32 * grid.blocks + index % grid.w / 32;
        const auto depth = terrain.depth(index);
        return !Read<uint8_t>(tiles + tile * 72 + 0x30) && std::isfinite(depth) && (wall || depth <= .1f);
    }
    // Resolve the column for an edit. Refuse one that would block or uncover a pipe.
    bool clear(uint32_t index, float from, float to, Address& a) const {
        for (const auto& pipe : pipes)
            if (pipe.crossing(grid.center(index), from, to) == hover::Crossing::Protected) return false;
        engine.resolve(&a, ground, index, from);
        if (a.layer != -1 || a.index != index) return false;
        engine.resolve(&a, ground, index, to);
        return a.layer == -1 && a.index == index;
    }
    bool matches(uint32_t index, const Cell& expected) const {
        const auto* current = engine.get(ground, index);
        return current && !std::memcmp(current, &expected, sizeof(Cell));
    }
};

}  // namespace gt::earth
