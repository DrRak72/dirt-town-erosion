// Finds a map's original rivers from its base ground and its own water settings. Never reads live water, so water that
// a player redirected doesn't count as an original river.
#pragma once
#include "physics.h"
#include <array>
#include <atomic>
#include <queue>

namespace erosion {

struct Spring {
    float x, z, radius, level, rate, closedEdge;  // Meters. A rate over 0 is a fixed flow in cubic meters per second.
};
struct Pond {
    float x, z, radius, level;
    std::vector<std::array<float, 2>> outline{};  // World x and z. Replaces the circle when it holds three or more points.
};
struct Recipe {
    std::vector<Spring> springs;
    std::vector<Pond> ponds;
    bool openEdge{};
};

// One column that the game feeds (rate over 0, in cubic meters per second) or holds at a level.
struct Outlet {
    int x, z;
    float level, rate;
};

inline constexpr float drainLevel = -100001, never = 1e30f;

// Cell geometry: world position of the center of cell (y, x).
struct Frame {
    int rows{}, cols{};
    float dx{1}, x0{}, z0{};
    float x(int c) const { return x0 + (c + .5f) * dx; }
    float z(int r) const { return z0 + (r + .5f) * dx; }
};

// Visit every cell within `radius` of a point, and always the nearest cell. Nothing if the point is off the map.
template <class Visit> void around(const Frame& f, float px, float pz, float radius, Visit visit) {
    const int c = int(std::floor((px - f.x0) / f.dx)), r = int(std::floor((pz - f.z0) / f.dx));
    if (c < -2 || r < -2 || c > f.cols + 1 || r > f.rows + 1) return;
    const int nc = std::clamp(c, 0, f.cols - 1), nr = std::clamp(r, 0, f.rows - 1);
    const int reach = int(std::ceil(radius / f.dx)) + 1;
    for (int y = std::max(0, nr - reach); y <= std::min(f.rows - 1, nr + reach); ++y)
        for (int x = std::max(0, nc - reach); x <= std::min(f.cols - 1, nc + reach); ++x)
            if ((y == nr && x == nc) || std::hypot(f.x(x) - px, f.z(y) - pz) <= radius) visit(y, x);
}

// Visit the cells that a pond covers.
template <class Visit> void inside(const Frame& f, const Pond& p, Visit visit) {
    if (p.outline.size() < 3) return around(f, p.x, p.z, p.radius, visit);
    float x1 = never, x2 = -never, z1 = never, z2 = -never;
    for (const auto& q : p.outline) x1 = std::min(x1, q[0]), x2 = std::max(x2, q[0]), z1 = std::min(z1, q[1]), z2 = std::max(z2, q[1]);
    const auto index = [](float v, int n) { return int(std::clamp(v, 0.f, float(n - 1))); };
    for (int y = index((z1 - f.z0) / f.dx, f.rows); y <= index((z2 - f.z0) / f.dx, f.rows); ++y)
        for (int x = index((x1 - f.x0) / f.dx, f.cols); x <= index((x2 - f.x0) / f.dx, f.cols); ++x) {
            bool in = false;
            const float px = f.x(x), pz = f.z(y);
            for (size_t i = 0, j = p.outline.size() - 1; i < p.outline.size(); j = i++) {
                const auto &a = p.outline[i], &b = p.outline[j];
                if ((a[1] > pz) != (b[1] > pz) && px < (b[0] - a[0]) * (pz - a[1]) / (b[1] - a[1]) + a[0]) in = !in;
            }
            if (in) visit(y, x);
        }
}

// Close the edges that the map closes, by setting EDGE to -1 there. Everywhere else, the session reads EDGE from the
// game's columns (Ground::exit).
inline void closeEdges(World& w, const Frame& f, const Recipe& recipe) {
    std::memset(w.f[EDGE], 0, w.size() * 4);
    const auto close = [&](int y, int x) { w.f[EDGE][w.at(y, x)] = -1; };
    if (!recipe.openEdge) {
        for (int x = 0; x < f.cols; ++x) close(0, x), close(f.rows - 1, x);
        for (int y = 0; y < f.rows; ++y) close(y, 0), close(y, f.cols - 1);
    }
    for (const auto& s : recipe.springs)
        if (s.closedEdge > 0) around(f, s.x, s.z, s.closedEdge, close);
}

// The slope at which water leaves the map from a flow cell of `per` by `per` columns, or 0 away from the map's edge. The
// game's water program (water_out.dxil) lets water out of an edge column only where the column behind it stands higher, as
// if the ground went on falling like that beyond the map. The flow grows with the root of that slope, so this averages the
// roots. The map has `rows` by `cols` columns of `size` meters, and `height` takes a column's row and column.
template <class Height> float exitSlope(int rows, int cols, float size, int per, int r, int c, Height height) {
    if (r && c && (r + 1) * per < rows && (c + 1) * per < cols) return 0;
    float sum = 0;
    for (int z = r * per; z < std::min(rows, (r + 1) * per); ++z)
        for (int x = c * per; x < std::min(cols, (c + 1) * per); ++x) {
            const auto side = [&](bool here, int dz, int dx) {
                if (here) sum += std::sqrt(std::max(0.f, height(z + dz, x + dx) - height(z, x)) / size);
            };
            if (rows > 1) side(z == 0, 1, 0), side(z == rows - 1, -1, 0);
            if (cols > 1) side(x == 0, 0, 1), side(x == cols - 1, 0, -1);
        }
    return std::min(sum * sum / (per * per), .5f);
}

// For a search on the original map. `exits` holds the slope at which water leaves each cell, row by row.
inline void openEdges(World& w, const Frame& f, const Recipe& recipe, const std::vector<float>& exits) {
    std::memset(w.f[EDGE], 0, w.size() * 4);
    if (recipe.openEdge)
        for (int y = 0; y < f.rows; ++y) std::memcpy(w.f[EDGE] + w.at(y, 0), &exits[size_t(y) * f.cols], f.cols * sizeof(float));
    for (const auto& s : recipe.springs)
        if (s.closedEdge > 0)
            around(f, s.x, s.z, s.closedEdge, [&](int y, int x) { w.f[EDGE][w.at(y, x)] = 0; });
}

// The map's own sources, drains, and level springs.
inline void plumb(World& w, const Frame& f, const Recipe& recipe, const std::vector<float>& exits) {
    openEdges(w, f, recipe, exits);
    std::memset(w.f[SRC], 0, w.size() * 4);
    std::fill(w.f[LEVEL], w.f[LEVEL] + w.size(), -1e9f);
    for (const auto& s : recipe.springs) {
        int n = 0;
        around(f, s.x, s.z, s.radius, [&](int, int) { ++n; });
        around(f, s.x, s.z, s.radius, [&](int y, int x) {
            const int i = w.at(y, x);
            if (s.rate > 0) w.f[SRC][i] += s.rate / (n * f.dx * f.dx);
            else w.f[LEVEL][i] = std::max(s.level, -1e7f);
        });
    }
    w.mark();
}

// The water that the map's recipe puts on its original ground: placed ponds, level springs filled to their height,
// and every hollow that a fixed spring runs through, filled to the point where it spills.
inline std::vector<float> standing(const Frame& f, const Recipe& recipe, const std::vector<float>& z) {
    const int rows = f.rows, cols = f.cols;
    const size_t n = z.size();
    std::vector<float> h(n, 0.f);
    const auto id = [&](int y, int x) { return size_t(y) * cols + x; };
    const auto beside = [&](size_t i, auto visit) {
        const int y = int(i / cols), x = int(i % cols);
        if (x + 1 < cols) visit(i + 1);
        if (y + 1 < rows) visit(i + cols);
        if (x) visit(i - 1);
        if (y) visit(i - cols);
    };
    for (const auto& p : recipe.ponds)
        inside(f, p, [&](int y, int x) { h[id(y, x)] = std::max(h[id(y, x)], p.level - z[id(y, x)]); });
    std::vector<uint8_t> outlet(n, 0), seen(n, 0);
    if (recipe.openEdge) {
        for (int x = 0; x < cols; ++x) outlet[id(0, x)] = outlet[id(rows - 1, x)] = 1;
        for (int y = 0; y < rows; ++y) outlet[id(y, 0)] = outlet[id(y, cols - 1)] = 1;
    }
    const float lowest = *std::min_element(z.begin(), z.end());
    std::vector<size_t> stack;
    for (const auto& s : recipe.springs) {
        if (s.closedEdge > 0) around(f, s.x, s.z, s.closedEdge, [&](int y, int x) { outlet[id(y, x)] = 0; });
        if (s.rate > 0) continue;
        if (s.level < lowest) {
            around(f, s.x, s.z, s.radius, [&](int y, int x) { outlet[id(y, x)] = 1; });
            continue;
        }
        std::fill(seen.begin(), seen.end(), uint8_t(0));
        const auto visit = [&](size_t i) {
            if (!seen[i] && z[i] < s.level) seen[i] = 1, stack.push_back(i);
        };
        around(f, s.x, s.z, s.radius, [&](int y, int x) { visit(id(y, x)); });
        while (!stack.empty()) {
            const size_t i = stack.back();
            stack.pop_back();
            h[i] = std::max(h[i], s.level - z[i]);
            beside(i, visit);
        }
    }
    if (std::find(outlet.begin(), outlet.end(), uint8_t(1)) == outlet.end()) return h;

    // The level at which water leaves each cell, and the next cell on its way out.
    std::vector<float> level(n, never);
    std::vector<int32_t> next(n, -1);
    using Item = std::pair<float, size_t>;
    std::priority_queue<Item, std::vector<Item>, std::greater<Item>> heap;
    for (size_t i = 0; i < n; ++i)
        if (outlet[i]) level[i] = z[i], heap.push({z[i], i});
    while (!heap.empty()) {
        const auto [e, i] = heap.top();
        heap.pop();
        beside(i, [&](size_t j) {
            if (level[j] != never) return;
            level[j] = std::max(e, z[j]);
            next[j] = int32_t(i);
            heap.push({level[j], j});
        });
    }
    // Follow each spring downhill and fill the hollows it crosses.
    std::fill(seen.begin(), seen.end(), uint8_t(0));
    const auto hollow = [&](size_t i) { return level[i] != never && level[i] > z[i] + .02f; };
    const auto flood = [&](size_t first) {
        if (seen[first] || !hollow(first)) return;
        seen[first] = 1;
        stack.push_back(first);
        while (!stack.empty()) {
            const size_t i = stack.back();
            stack.pop_back();
            h[i] = std::max(h[i], level[i] - z[i]);
            beside(i, [&](size_t j) {
                if (!seen[j] && hollow(j)) seen[j] = 1, stack.push_back(j);
            });
        }
    };
    for (const auto& s : recipe.springs) {
        if (s.rate <= 0) continue;
        int64_t i = -1;
        around(f, s.x, s.z, 0, [&](int y, int x) { i = int64_t(id(y, x)); });
        for (; i >= 0; i = next[i]) flood(size_t(i));
    }
    return h;
}

// Mark every cell that the map's own water reaches, plus one cell around it. Runs up to an hour of flow, so it takes
// seconds to minutes. Returns false if `stop` was set. `progress` counts minutes of flow.
inline bool findRivers(const Frame& f, const Recipe& recipe, const std::vector<float>& z, const std::vector<float>& exits,
                       const std::atomic<bool>& stop, std::vector<uint8_t>& out, std::atomic<int>* progress = nullptr) {
    const size_t n = z.size();
    World w(f.rows, f.cols);
    w.threads = 1;  // Nobody waits for this search.
    for (int y = 0; y < f.rows; ++y)
        for (int x = 0; x < f.cols; ++x) w.f[Z][w.at(y, x)] = z[size_t(y) * f.cols + x];
    plumb(w, f, recipe, exits);
    const auto h = standing(f, recipe, z);
    if (stop) return false;
    std::vector<uint8_t> ever(n, 0);
    size_t count = 0;
    for (size_t i = 0; i < n; ++i) {
        w.f[H][w.at(int(i / f.cols), int(i % f.cols))] = h[i];
        if (h[i] > .02f) ever[i] = 1, ++count;
    }
    w.prime();
    Params p = defaults();
    p.dx = f.dx;
    // A map with springs or standing water needs the flow. A dry map doesn't.
    const bool wet = count || std::any_of(recipe.springs.begin(), recipe.springs.end(), [](const Spring& s) { return s.rate > 0 || s.level > drainLevel; });
    for (int minute = 0; wet && minute < 60; ++minute) {
        for (int s = 0; s < 60; s += p.tick) {
            if (stop) return false;
            advance(w, p, false);
        }
        size_t now = 0;
        for (int y = 0; y < f.rows; ++y) {
            const float* row = w.f[H] + w.at(y, 0);
            for (int x = 0; x < f.cols; ++x) now += ever[size_t(y) * f.cols + x] |= uint8_t(row[x] > .02f);
        }
        if (progress) *progress = minute + 1;
        static constexpr int pause = 5;
        if (minute % pause != pause - 1) continue;
        if (double(now - count) < .002 * double(now)) break;
        count = now;
    }
    out.assign(n, 0);
    for (int y = 0; y < f.rows; ++y)
        for (int x = 0; x < f.cols; ++x) {
            if (!ever[size_t(y) * f.cols + x]) continue;
            const auto mark = [&](int r, int c) {
                if (r >= 0 && r < f.rows && c >= 0 && c < f.cols) out[size_t(r) * f.cols + c] = 1;
            };
            mark(y, x), mark(y - 1, x), mark(y + 1, x), mark(y, x - 1), mark(y, x + 1);
        }
    return true;
}

}  // namespace erosion
