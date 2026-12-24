// Return the soil that a river takes off the map to the springs that feed that river.
//
// A spring supplies clean water. With nothing to replace the soil that leaves the map, that water
// cuts its whole course down to gravel. A laboratory flume that recirculates its sediment settles
// into a steady bed instead (Parker and Wilcock 1993), so put the soil back where the water enters.
//
// Load the water nearest the spring first, and continue down the current until the soil runs out.
// Spread the load in proportion to what the steady current carries. On Valley, filling the extra
// capacity at the foot of each fall raised the next pool by up to 9 m, and the river broke out of its channel.
//
// The load grows with the depth that the river has already worn. Fully loaded water saturates within
// minutes, and at speed 20 it stopped nearly all erosion before a river had carved anything.
//
// Never load more than a built-up stretch downstream can pass along. Soil settles where the current weakens,
// not where it was loaded. In the game, a flat stretch 100 m below Valley's spring rose 4.5 m over its
// original ground in 18 minutes and dammed the river, and then the dam burst. Soil can still fill a lake up
// to its original water level, as a delta does. The limit fades where the bed nears the gravel line.
#pragma once
#include "physics.h"
#include <queue>

namespace erosion {
// Water carries a full load of returned soil where the bed is this far under the original ground, in
// meters, and none at the original ground. The gravel line is at 10 m.
inline constexpr float fullLoad = 4;
// A stretch that has risen this far, in meters, gets no more soil than its water can carry.
inline constexpr float fullBed = .5f;
inline constexpr float unlimited = 1e9f;

class Recycler {
  public:
    // Soil that waits off the map for one spring. Like the other soil fields, amounts are depths
    // summed over cells. Multiply by the cell area for the volume.
    struct Source {
        int cell;
        double rate;
        bool level;  // Holds the water at a fixed level instead of supplying a fixed flow.
        double sand{}, mud{};
        double mix = .25;  // Share of sand in the soil that this spring's water took away last.
    };
    double returned{};  // Soil put back into the water so far.
    double repaid{};    // Borrowed soil that left the map, and was taken off the waiting soil.
    std::vector<float> original;  // The map's own ground at each cell of the world. Set it before `feed`.

    double waiting() const {
        double sum = strayed.sand + strayed.mud;
        for (const auto& s : sources) sum += s.sand + s.mud;
        return sum;
    }

    // Read the springs. Call again after the water sources change. The soil of a spring that is gone
    // goes to the springs that remain.
    void connect(const World& w) {
        collect(w);
        std::vector<Source> now;
        gates.clear();
        for (int y = 0; y < w.rows; ++y)
            for (int x = 0; x < w.cols; ++x) {
                const int i = w.at(y, x);
                const float level = w.f[LEVEL][i];
                if (w.f[SRC][i] > 0) now.push_back({i, w.f[SRC][i], false});
                // A level under the ground is a drain.
                else if (level > -1e8f && level > w.f[Z][i]) now.push_back({i, 1, true});
                if (level > -1e8f || !y || !x || y == w.rows - 1 || x == w.cols - 1) gates.push_back(i);
            }
        for (const auto& old : sources) {
            const auto same = std::lower_bound(now.begin(), now.end(), old.cell, [](const Source& s, int cell) { return s.cell < cell; });
            Source& to = same != now.end() && same->cell == old.cell ? *same : strayed;
            to.sand += old.sand, to.mud += old.mud;
            if (&to != &strayed) to.mix = old.mix;
        }
        sources.swap(now);
        owner.assign(w.size(), -1);
        reached.assign(w.size(), 0);
        reach.clear();
        survey(w);
    }

    // Trace the water from each spring, nearest first. Springs whose water meets share one river.
    void survey(const World& w) {
        for (int i : reach) reached[i] = 0;
        reach.clear();
        parent.resize(sources.size());
        for (int k = 0; k < int(parent.size()); ++k) parent[k] = k;
        size_t next = 0;
        // Count a level spring only where no other spring supplies the water. A lake's level often
        // comes from the river that runs through it.
        for (bool level : {false, true}) {
            for (int k = 0; k < int(sources.size()); ++k) {
                const int i = sources[k].cell;
                if (sources[k].level != level || reached[i]) continue;
                reached[i] = 1, owner[i] = k;
                reach.push_back(i);
            }
            for (; next < reach.size(); ++next) {
                const int i = reach[next];
                for (int j : {i - 1, i + 1, i - w.stride, i + w.stride}) {
                    if (reached[j]) {
                        join(owner[i], owner[j]);
                    } else if (w.f[H][j] > .002f && w.f[Z][j] < 1e5f) {
                        reached[j] = 1, owner[j] = owner[i];
                        reach.push_back(j);
                    }
                }
            }
        }
        supply.assign(sources.size(), 0);
        for (int k = 0; k < int(sources.size()); ++k)
            if (active(k)) supply[root(k)] += sources[k].rate;
        traced = true;
    }

    // Take in the soil that left the map since the last call. `everywhere` also finds the soil that the
    // river carries away when erosion stops. Otherwise, soil leaves only at the map's edge and at drains.
    void collect(const World& w, bool everywhere = false) {
        // A river can reach the edge between two traces. Leave its soil until the next one finds its spring.
        for (int i : gates)
            if (owner[i] >= 0 || traced || everywhere) take(w, i);
        traced = false;
        if (!everywhere) return;
        for (int y = 0; y < w.rows; ++y)
            for (int i = w.at(y, 0), e = i + w.cols; i < e; ++i)
                if (w.f[OUT_][i] != 0 || w.f[OUT_REM][i] != 0) take(w, i);
    }

    // Add soil saved on an earlier visit. It goes to the spring nearest to where it waited.
    void add(const World& w, int cell, double sand, double mud) {
        Source* to = &strayed;
        double nearest = 1e30;
        if (cell >= 0)
            for (auto& s : sources) {
                const double dy = s.cell / w.stride - cell / w.stride, dx = s.cell % w.stride - cell % w.stride;
                if (dx * dx + dy * dy < nearest) nearest = dx * dx + dy * dy, to = &s;
            }
        to->sand += sand, to->mud += mud;
    }

    // Load the water that leaves the springs. Call after the flow moves and before the bed changes.
    void feed(World& w, const Params& p) {
        double rates = 0;
        for (double rate : supply) rates += rate;
        if (!(rates > 0)) return;
        std::vector<Source> pool(sources.size());
        for (int k = 0; k < int(sources.size()); ++k) {
            auto& s = sources[k];
            auto& to = pool[root(owner[s.cell])];
            const double share = active(k) ? s.rate / rates : 0;
            to.sand += s.sand + strayed.sand * share, to.mud += s.mud + strayed.mud * share;
            s.sand = s.mud = 0;
        }
        strayed.sand = strayed.mud = 0;
        // Turbulence keeps more soil in the water than the steady current could carry, and most of that soil is too fine to
        // settle before it leaves the map. Load the water with as much as the whole river holds up on average, but never
        // with more than the water in a cell can carry itself. A calm reach above a chain of falls would silt up.
        std::vector<double> steady(sources.size()), total(sources.size());
        for (int i : reach) {
            const double h = w.f[H][i];
            if (!(h > .02f)) continue;
            const int k = root(owner[i]);
            steady[k] += h * current(w, p, i), total[k] += h * capacity(w, p, i);
        }
        const Ceiling ceiling = ceilings(w, p);
        int left = 0;
        for (const auto& s : pool) left += s.sand + s.mud > tiny;
        for (size_t n = 0; n < reach.size() && left; ++n) {
            const int i = reach[n];
            const int river = root(owner[i]);
            auto& from = pool[river];
            const double have = from.sand + from.mud;
            const float a = w.f[S][i], b = w.f[M][i], h = w.f[H][i];
            const float depth = (original[i] - w.bed(i)) / fullLoad, worn = std::clamp(depth, 0.f, 1.f);
            const float held = steady[river] > 0 ? float(std::min(mostHeld, total[river] / steady[river])) : 1;
            const float limit = depth < 2 ? ceiling.at(w, river, i) / std::min(2 - depth, 1.f) : unlimited;
            const float free = std::min({worn * held * current(w, p, i), capacity(w, p, i), limit}) * h - a - b;
            if (!(have > tiny) || !(free > 0) || !(h > .02f)) continue;
            const double amount = std::min(have, double(free)), sand = std::clamp(from.sand / have, 0., 1.);
            w.f[S][i] = float(a + amount * sand), w.f[M][i] = float(b + amount * (1 - sand));
            // Charge the pool for what the rounded fields received.
            const double gotSand = double(w.f[S][i]) - a, gotMud = double(w.f[M][i]) - b;
            from.sand -= gotSand, from.mud -= gotMud;
            returned += gotSand + gotMud;
            left -= !(from.sand + from.mud > tiny);
        }
        for (int k = 0; k < int(sources.size()); ++k)
            if (active(k)) {
                const auto& from = pool[root(k)];
                const double share = sources[k].rate / supply[root(k)];
                sources[k].sand += from.sand * share, sources[k].mud += from.mud * share;
            }
    }

    // Take up to `amount` of the waiting soil to repay a loan (see loan.h).
    double withdraw(Source& s, double amount) {
        const double have = s.sand + s.mud, taken = std::clamp(amount, 0., std::max(0., have));
        if (!(taken > 0)) return 0;
        const double left = 1 - taken / have;
        s.sand *= left, s.mud *= left;
        repaid += taken;
        return taken;
    }
    // The spring whose water last reached a cell, or -1.
    int spring(int cell) const { return owner[cell]; }
    // One spring that stands for all the springs of the same river.
    int river(int spring) { return root(spring); }

    std::vector<Source> sources;   // By cell, in rising order.
    Source strayed{-1, 0, false};  // Soil that left through water no spring has reached.
    std::vector<int> reach;        // Water that the springs supply, nearest first.

  private:
    static constexpr double tiny = 1e-6;
    static constexpr double mostHeld = 4;  // Limit on the load over what the steady current carries, as in capacity().
    // The part of the capacity that the steady current supplies, without turbulence from falls and eddies.
    static float current(const World& w, const Params& p, int i) {
        return p.cmax * std::clamp((std::min(w.f[TAU][i], w.f[TE][i]) - 1) / p.taufull, 0.f, 1.f);
    }
    // The highest load that the water at each level can take on without adding to a built-up stretch downstream.
    struct Ceiling {
        float low{}, step{1};
        int levels{};
        std::vector<int> row;     // Each river's row in `most`, by root. -1 if it has none.
        std::vector<float> most;
        int level(const World& w, int i) const {
            return std::clamp(int((w.f[Z][i] + w.f[H][i] - low) / step), 0, levels - 1);
        }
        float at(const World& w, int river, int i) const {
            return row[river] < 0 ? unlimited : most[size_t(row[river]) * levels + level(w, i)];
        }
    };
    // Water runs downhill, so the height of its surface tells what lies downstream. Divide each river by that height into
    // stretches with an equal share of its flow and length. Average each one over its area, because soil settles from the slow
    // water at the sides too, and compare what it can carry with how far it has risen.
    Ceiling ceilings(const World& w, const Params& p) {
        struct Sum { double flow, area, carry, rise; };
        constexpr double stretches = 100;
        if (pond.empty()) findPonds(w);
        Ceiling c;
        c.row.assign(sources.size(), -1);
        float low = unlimited, high = -unlimited;
        int rivers = 0;
        for (int i : reach) {
            if (!(w.f[H][i] > .02f)) continue;
            low = std::min(low, w.f[Z][i] + w.f[H][i]), high = std::max(high, w.f[Z][i] + w.f[H][i]);
            int& row = c.row[root(owner[i])];
            if (row < 0) row = rivers++;
        }
        if (!rivers) return c;
        c.low = low, c.step = std::max(.1f, (high - low) / 2000), c.levels = int((high - low) / c.step) + 1;
        std::vector<Sum> sums(size_t(rivers) * c.levels);
        std::vector<double> all(rivers);
        for (int i : reach) {
            if (!(w.f[H][i] > .02f)) continue;
            const int row = c.row[root(owner[i])];
            const double flow = std::hypot(w.f[Q][i] + w.f[Q][i - 1], w.f[R][i] + w.f[R][i - w.stride]);
            Sum& s = sums[size_t(row) * c.levels + c.level(w, i)];
            s.flow += flow, s.area += 1, s.carry += capacity(w, p, i), s.rise += rise(w, i);
            all[row] += flow;
        }
        c.most.assign(sums.size(), unlimited);
        for (int row = 0; row < rivers; ++row) {
            const size_t start = size_t(row) * c.levels;
            Sum part{};
            float most = unlimited;
            for (int k = 0, first = 0; k < c.levels; ++k) {
                const Sum& s = sums[start + k];
                part.flow += s.flow, part.area += s.area, part.carry += s.carry, part.rise += s.rise;
                if (part.flow * stretches >= all[row] && part.flow > 0) {
                    const double full = std::clamp(part.rise / part.area / fullBed, 0., 1.);
                    if (full > 0) most = std::min(most, float(part.carry / part.area / full));
                    for (; first <= k; ++first) c.most[start + first] = most;
                    part = {};
                }
                if (k == c.levels - 1)
                    for (; first <= k; ++first) c.most[start + first] = most;
            }
        }
        return c;
    }
    // Find the level that water stands at in each hollow of the original ground, for blocks of 4x4 cells. Start at the
    // map's edge and at drains, and always continue from the lowest ground reached so far (Barnes et al. 2014).
    void findPonds(const World& w) {
        const int rows = (w.rows + 3) / 4, cols = (w.cols + 3) / 4;
        std::vector<float> low(size_t(rows) * cols, unlimited);
        pond.assign(low.size(), unlimited);
        typedef std::pair<float, int> Spot;
        std::priority_queue<Spot, std::vector<Spot>, std::greater<Spot>> open;
        const auto visit = [&](int b, float level) {
            if (pond[b] < unlimited) return;
            open.push({pond[b] = std::max(low[b], level), b});
        };
        for (int y = 0; y < w.rows; ++y)
            for (int x = 0; x < w.cols; ++x) {
                float& z = low[size_t(y / 4) * cols + x / 4];
                z = std::min(z, original[w.at(y, x)]);
            }
        // Some maps hold a lake at a fixed level.
        for (int i : gates) visit((i - w.at(0, 0)) / w.stride / 4 * cols + (i - w.at(0, 0)) % w.stride / 4, w.f[LEVEL][i]);
        while (!open.empty()) {
            const auto [level, b] = open.top();
            open.pop();
            const int y = b / cols, x = b % cols;
            if (x) visit(b - 1, level);
            if (y) visit(b - cols, level);
            if (x + 1 < cols) visit(b + 1, level);
            if (y + 1 < rows) visit(b + cols, level);
        }
    }
    // How far the bed stands over its original ground, or over the original water level in a hollow.
    float rise(const World& w, int i) const {
        const int k = i - w.at(0, 0), b = k / w.stride / 4 * ((w.cols + 3) / 4) + k % w.stride / 4;
        return w.bed(i) - std::max(original[i], pond[b]);
    }
    std::vector<float> pond;       // By block of 4x4 cells.
    std::vector<int> gates;        // Where soil can leave the map.
    std::vector<int> owner;        // The spring that last reached each cell. Kept after a cell dries.
    std::vector<uint8_t> reached;
    std::vector<int> parent;       // Joins the springs of one river.
    std::vector<double> supply;    // Combined rate of each river's springs, at its root.
    bool traced{};                 // `owner` is up to date.
    std::unordered_map<int, double> counted;

    int root(int k) {
        while (parent[k] != k) k = parent[k] = parent[parent[k]];
        return k;
    }
    void join(int a, int b) {
        a = root(a), b = root(b);
        if (a != b) parent[std::max(a, b)] = std::min(a, b);
    }
    bool active(int k) const { return owner[sources[k].cell] == k; }
    void take(const World& w, int i) {
        const double now = w.exported(i);
        const auto known = counted.find(i);
        // A later ground survey can lower an earlier estimate, so the amount can be negative.
        const double amount = now - (known == counted.end() ? 0 : known->second);
        if (amount == 0) return;
        counted[i] = now;
        Source& to = owner[i] < 0 ? strayed : sources[owner[i]];
        // The last of the soil can leave a cell empty. Its neighbors carry the same mixture.
        double sand = 0, load = 0;
        for (int j : {i, i - 1, i + 1, i - w.stride, i + w.stride}) sand += w.f[S][j], load += double(w.f[S][j]) + w.f[M][j];
        if (load > 0) to.mix = sand / load;
        to.sand += amount * to.mix, to.mud += amount * (1 - to.mix);
    }
};
}  // namespace erosion
