// Time-lapse erosion: the speed is a time scale, so speed 100 for a day of play follows the course of 100 real days.
//
// Water can run faster than real time, and the bed can change by a multiple of what the water moves. The water keeps the
// river's course the same as in real time, so it makes up as much of the speed as the graphics card allows. The bed makes
// up the rest, by at most 10. At more than that, the bed would change faster than the water can answer.
//
// The springs bring soil, because a real river has flowed over the same kind of ground before it reaches the map. How
// much differs between maps and between speeds of the bed. So a copy of the map runs for two days of erosion first, and
// each spring then brings the average share of soil that its river's own water held.
//
// The solver needs CUDA. It runs on a grid of 1 m cells, or of 25 cm cells at a much lower speed.
#pragma once
#include "gpu.h"

namespace erosion::lapse {
using cuda_flow::Neighbors;
using cuda_flow::Slice;
// The first group must match cuda_flow::Slot, because flow.inl uses those names.
enum Plane { H, Q, R, S, M, EXPORT_MASS, REM, Z, LIFT, SPEED, MIX, MIXS, SRC, LEVEL, EDGE, PUSHX, PUSHZ, DRAGX, DRAGZ, STIR, ROLLX, ROLLZ, TARGET,
             C, CM, VX, VZ, PX, PZ, KEEP, SQ, SR, MQ, MR,
             FULL,     // Depth of the water. H leaves out the part that lies too deep to matter for waves.
             GROUND,   // Height of the ground in the game.
             FIRST,    // Height of the original ground.
             BED,      // GROUND with the changes in ACC.
             ACC, DEP, DEPS, LAG, ZMIN, KD, TC, GRAVEL, SAND, SHUT, PEAK, SOAK,
             TAU, TE, SPARE, KT, FALL, EDDY, GAP, DROP, FEED, SPIN, ROUGH, SWEEP,
             DZ, DS, DDEP, DDS, DLAG,
             SID,      // Number of the spring in this cell, or -1.
             OWNER,    // Number of the spring that this water comes from, or -1.
             DIST,     // Distance to that spring along the water, in cells.
             GIVEN,    // Water that flowed out of a cell that holds a level, in this update, as a depth.
             UX, UZ, T0, T1, T2, T3, T4, T5, T6, T7, planes };
constexpr float blank(int plane) {  // The value where there is no tile: a dry wall.
    return plane == Z || plane == GROUND || plane == BED ? 1e6f : plane == LEVEL ? -1e9f : plane == SID || plane == OWNER ? -1.f : plane == DIST ? 1e9f : 0.f;
}
struct Pars {
    float n2, ws, kdep, tcdep, armor, coarse, side, dx, dtmax, cap, dt;
    float fast;   // How many times faster than in real time the bed changes.
    float tick;   // Seconds of water between two updates of the bed.
    float ahead;  // Most meters by which the bed can differ from the game's ground.
    float rush;   // Fastest water to allow for in the time step, in cells for each step.
    int rows, cols, bc;
    bool commit;  // Without a game: write the changes to the ground at once.
    int pools;    // How many of the springs are pools. They come first.
    float sorting;  // Pascals that the map's own ground gains for each meter that the water cuts.
};
struct Pace { float deep; unsigned moving, over1, over2, broken; };  // What the next update needs to choose its time step.
struct Span { int from, to, steps; bool survey; };                   // Some of the small steps of an update.
struct Course { float flow, sand; };
struct Fed { double sand, water; };                                  // What a spring brought, as depths summed over cells.
// Neighboring cells that a spring holds at a level. All volumes are depths summed over cells.
struct Pool {
    float net, out, cells;  // Water that left all of its cells together in this update, and that left the ones with an outflow.
    float river;            // Water that left since the last time that some of it brought sand.
    float gives;            // Share of the water leaving its cells that brings sand.
    float lost;             // Share of the water removed from its cells that takes soil off the map.
};
struct Device {
    static constexpr int maxSprings = 4096, maxBatch = 256;
    static inline bool apart = false;  // Run the passes one by one, as on a card that can't combine them.
    static inline size_t reserve = size_t(1536) << 20;  // Bytes of video memory to leave for the renderer.
    float* device{};
    float *pin{}, *packed{};     // Room for one whole plane on the host and on the card.
    // Each of these has a copy on the host.
    struct Tables {
        Neighbors* tiles;
        int* where;              // Block of each tile, or -1.
        int* order;              // Tiles in use, in the order in which the blocks of a launch take turns.
        // Two words for each tile, with a bit for each cell.
        unsigned* flags;         // Cells with water.
        unsigned* marks;         // A note from one pass to a later one.
        unsigned* wet;           // Cells that need the tile and the ones around it.
        Pace* pace;
        int* changed;
        Course* courses;         // By river.
        int *roots, *rows;       // By spring: the first spring of its river, and the number of its river.
        float* shares;           // By spring: the sand that its water brings.
        Pool* pools;             // By spring that is a pool.
        Fed* fed;                // By spring, since the last `takeFed`.
        int* slots;
        float* batch;
    } host{}, gpu{};
    void *stream{}, *tablesHost{}, *tablesGpu{};
    int capacity{}, end{1};      // In tiles.
    int count{};                 // Of tiles in use.
    int teams{};                 // Blocks in a launch that runs many passes, or 0 if the card can't do that.
    Slice slice{};
    Pars pars{};
    char failure[256]{};
    bool open(int tiles);
    void close();
    bool wait();
    bool fail(const char* what, int status);
    bool links();                           // Send the neighbor table and block numbers.
    bool send(int plane);                   // Whole planes through `pin`.
    bool fetch(int plane);
    bool scatter(int count);                // The tiles in host.slots, through host.batch: [tile][plane][64].
    bool gather(int count);
    bool sort();                            // Send host.order.
    bool together() const;                  // Whether one launch can run many passes.
    bool survey();                          // Fill host.pace and host.wet from planes that changed outside an update.
    bool water(Span);                       // The small steps, and after the last one the forces on the bed.
    bool bed();
    bool finish();                          // Wait, and read host.pace and host.wet.
    bool trace();                           // Which spring reaches each cell, and how far away it is.
    bool join(int springs);                 // Fill host.roots.
    bool course(int rivers, int springs);   // Fill host.courses.
    bool sendShares(int springs);
    bool clearPools();
    bool takeFed(int springs);              // Read host.fed and start over.
};
}  // namespace erosion::lapse

#ifndef __CUDACC__
#include <array>
#include <bit>
#include <map>
#include <memory>
#include <numeric>
#include <stdexcept>

namespace erosion {
// How to reach a speed: seconds of water for each second of play, and how many times faster than in real time the bed
// changes. The river keeps its real course best with a slow bed, so use the slowest step for which the card can still
// run the water. In its first two days a new river changes the most, so begin in real time and take the steps up one by one.
struct Split {
    static constexpr float steps[] = {1, 2, 5, 10}, usual = 250, days = 2;
    int step{};
    // Water on a grid of `cell` meters costs 1 / cell^3 as much: more cells, and more steps for each second.
    static Split of(float speed, float cell = 1) {
        Split s;
        while (s.step < 3 && speed > usual * cell * cell * cell * steps[s.step]) ++s.step;
        return s;
    }
    float bed() const { return steps[step]; }
    // The speed of the bed on an untouched map after so many days of erosion.
    float early(double day) const { return steps[std::min(step, day < .05 ? 0 : day < .2 ? 1 : day < Split::days ? 2 : 3)]; }
};

struct Inlet {
    int cell;            // For a pool, its first cell.
    double rate;         // Meters of depth a second, or the number of cells in a pool.
    double share{};      // Sand by volume in its water.
};

// One river world on the graphics card. Every member function throws std::runtime_error when the card fails.
class Lapse {
    typedef lapse::Device Device;
    World& w;
    Device d;
    std::vector<int> slot, spare;       // Tile of each block, or 0, and tiles without a block.
    std::vector<float> soak, springOf;  // Host copies of SOAK and SID.
    std::vector<double> total;          // By spring: sum of the shares measured so far.
    std::vector<uint8_t> wet;           // The tiles with water when the tiles were last chosen.
    bool stale = true;                  // The planes changed since the last update.
    int updates = 0, measures = 0;
    double brought_ = 0;
    bool clear = false;
    // The soil that left the map with the water of each spring and hasn't come back, in meters of ground summed over cells.
    struct Account {
        double owed{};
        double flow{};  // Water from the spring, in meters of depth a second.
        double fed{};   // Water since the last estimate of the flow.
    };
    std::vector<Account> accounts;         // By spring.
    std::vector<Account> basins;           // By river.
    double stray = 0;                      // Soil that left through water that no spring reaches.
    std::vector<double> counted;           // By cell: the soil that left there and is in an account.
    std::vector<float> ownerOf, distance;  // Host copies of OWNER and DIST.
    int unpaced = 0;                       // Updates since the last estimate of the flow.

    // Planes that `World` holds too. The game changes the first group, and the solver the second.
    static constexpr int fromGame[][2] = {{Z, lapse::GROUND}, {K, lapse::KD}, {TC, lapse::TC}, {MIX, lapse::GRAVEL}, {SAND, lapse::SAND}, {ZMIN, lapse::ZMIN},
                                          {SHUT, lapse::SHUT}, {EDGE, lapse::EDGE}};
    static constexpr int shared[][2] = {{ACC, lapse::ACC}, {DEP, lapse::DEP}, {DEPS, lapse::DEPS}, {LAG, lapse::LAG}, {PEAK, lapse::PEAK},
                                        {S, lapse::S}, {M, lapse::M}, {OUT_, lapse::EXPORT_MASS}, {OUT_REM, lapse::REM}};
    static constexpr int fixed[][2] = {{SRC, lapse::SRC}, {LEVEL, lapse::LEVEL}, {FIRST, lapse::FIRST}};
    static constexpr int results[][2] = {{H, lapse::FULL}, {TE, lapse::TE}};

    void must(bool ok) const { if (!ok) throw std::runtime_error(d.failure); }
    int corner(int b) const { return w.at(b / w.bc * 8, b % w.bc * 8); }
    void send(const float* from, int plane) {
        for (int t = 1; t < d.end; ++t)
            if (d.host.where[t] < 0) std::fill_n(d.pin + t * 64, 64, lapse::blank(plane));
            else if (closed(plane, d.host.where[t])) std::fill_n(d.pin + t * 64, 64, float(lockedCell));
            else for (int r = 0, i = corner(d.host.where[t]); r < 8; ++r) std::memcpy(d.pin + t * 64 + r * 8, from + i + r * w.stride, 32);
        must(d.send(plane));
    }
    void fetch(float* to, int plane) {
        must(d.fetch(plane));
        for (int t = 1; t < d.end; ++t)
            if (d.host.where[t] >= 0)
                for (int r = 0, i = corner(d.host.where[t]); r < 8; ++r) std::memcpy(to + i + r * w.stride, d.pin + t * 64 + r * 8, 32);
    }
    template <class Visit> void kept(Visit visit) {  // The planes that a block without a tile keeps on the host.
        for (const auto& k : shared) visit(w.f[k[0]], k[1]);
        for (const auto& k : results) if (k[1] == lapse::FULL) visit(w.f[k[0]], k[1]);
        visit(soak.data(), lapse::SOAK);
        if (d.pars.commit) visit(w.f[erosion::Z], lapse::GROUND);
    }
    bool closed(int plane, int b) const { return plane == lapse::SHUT && !reached.empty() && !reached[b]; }
    // Give each live block a tile, and take back the tiles of the others.
    bool residency() {  // True if a tile got another block.
        std::vector<int> gone, fresh;
        for (int b = 0; b < int(slot.size()); ++b) {
            if (slot[b] && !w.live[b]) gone.push_back(b);
            if (!slot[b] && w.live[b]) fresh.push_back(b);
        }
        if (gone.empty() && fresh.empty()) return false;
        const auto batches = [](const std::vector<int>& list, auto go) {
            for (size_t first = 0; first < list.size(); first += Device::maxBatch) go(&list[first], int(std::min(list.size() - first, size_t(Device::maxBatch))));
        };
        const auto tile = [&](int n, int k) { return d.host.batch + (size_t(n) * lapse::planes + k) * 64; };
        batches(gone, [&](const int* list, int count) {
            for (int n = 0; n < count; ++n) d.host.slots[n] = slot[list[n]];
            must(d.gather(count));
            for (int n = 0; n < count; ++n) {
                const int b = list[n], i = corner(b);
                kept([&](float* to, int k) { for (int r = 0; r < 8; ++r) std::memcpy(to + i + r * w.stride, tile(n, k) + r * 8, 32); });
                for (int r = 0; r < 8; ++r) std::memset(w.f[TE] + i + r * w.stride, 0, 32);
                for (int k = 0; k < lapse::planes; ++k) std::fill_n(tile(n, k), 64, lapse::blank(k));
                d.host.where[slot[b]] = -1, spare.push_back(slot[b]), slot[b] = 0;
            }
            must(d.scatter(count));
        });
        batches(fresh, [&](const int* list, int count) {
            for (int n = 0; n < count; ++n) {
                const int b = list[n], i = corner(b);
                int t = d.end;
                if (!spare.empty()) t = spare.back(), spare.pop_back();
                else if (++d.end > d.capacity) throw std::runtime_error("The water covers too much ground for the video memory");
                slot[b] = t, d.host.where[t] = b, d.host.slots[n] = t;
                for (int k = 0; k < lapse::planes; ++k) std::fill_n(tile(n, k), 64, lapse::blank(k));
                const auto fill = [&](const float* from, int k) { for (int r = 0; r < 8; ++r) std::memcpy(tile(n, k) + r * 8, from + i + r * w.stride, 32); };
                kept(fill);
                for (const auto& k : fromGame)
                    if (closed(k[1], b)) std::fill_n(tile(n, k[1]), 64, float(lockedCell));
                    else fill(w.f[k[0]], k[1]);
                for (const auto& k : fixed) fill(w.f[k[0]], k[1]);
                fill(springOf.data(), lapse::SID);
                // The rest of an update that is already running needs these.
                fill(w.f[erosion::H], lapse::H);
                for (int c = 0; c < 64; ++c) tile(n, lapse::BED)[c] = tile(n, lapse::Z)[c] = w.bed(i + c / 8 * w.stride + c % 8);
            }
            must(d.scatter(count));
        });
        const auto at = [&](int y, int x) { return y >= 0 && y < w.br && x >= 0 && x < w.bc ? 64 * slot[size_t(y) * w.bc + x] : 0; };
        d.host.tiles[0] = {};
        for (int t = 1; t < d.end; ++t) {
            const int b = d.host.where[t], y = b / w.bc, x = b % w.bc;
            if (b < 0) d.host.tiles[t] = {};
            else d.host.tiles[t] = {at(y, x - 1), at(y, x + 1), at(y - 1, x), at(y + 1, x), at(y - 1, x + 1), at(y + 1, x - 1), at(y + 1, x + 1), at(y - 1, x - 1)};
        }
        must(d.links());
        return true;
    }
    // Drop the tiles that dried out, and add the ones next to water. This happens once for each update. Water that gets
    // through the added tiles before that meets a wall, and goes on with the next update.
    void refreshTiles() {
        if (stale) must(d.survey());
        const auto cells = [&](int t) { return int(std::popcount(d.host.wet[2 * t]) + std::popcount(d.host.wet[2 * t + 1])); };
        bool same = !stale && int(wet.size()) == d.end;
        for (int t = 1; t < d.end && same; ++t) same = wet[t] == (cells(t) > 0);
        if (same) return;
        const int stride = w.bc + 2;
        std::vector<uint8_t> grid(size_t(w.br + 2) * stride, 0);
        const auto at = [&](int b) -> uint8_t& { return grid[size_t(b / w.bc + 1) * stride + b % w.bc + 1]; };
        wet.assign(d.end, 0);
        for (int t = 1; t < d.end; ++t)
            if (const int b = d.host.where[t]; b >= 0) at(b) = uint8_t(cells(t)), wet[t] = at(b) > 0;
        w.front.clear();
        for (int by = 0, b = 0; by < w.br; ++by)
            for (int bx = 0; bx < w.bc; ++bx, ++b) {
                bool any = false;
                const uint8_t* own = &at(b);
                for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx) any |= own[dy * stride + dx] != 0;
                w.live[b] = any;
                if (any && !*own) w.front.push_back(b);
            }
        activeRows(w);
        if (residency()) wet.clear();  // A tile got another block, so its next flag can't be compared with this one.
        sort([&](int b) { return at(b); });
        stale = false;
    }
    // Deal the tiles to the blocks of a launch like cards, back and forth from the wettest to the driest, so that all blocks
    // get about the same number of wet cells.
    template <class Cells> void sort(Cells cells) {
        std::array<std::vector<int>, 65> piles;
        for (int t = 1; t < d.end; ++t) if (const int b = d.host.where[t]; b >= 0) piles[64 - cells(b)].push_back(t);
        d.count = 0;
        for (const auto& pile : piles) for (int t : pile) d.host.order[d.count++] = t;
        for (int k = d.teams; d.teams && k + d.teams <= d.count; k += 2 * d.teams) std::reverse(d.host.order + k, d.host.order + k + d.teams);
        must(d.sort());
    }
    void water(bool survey) {
        const auto& a = *d.host.pace;
        const float beat = d.pars.tick, dx = d.pars.dx, wave = std::sqrt(gravity * a.deep);
        float dt = std::min(.5f * dx / wave, d.pars.dtmax * dx);
        if (a.over2 * 20ll > a.moving) dt /= 3;
        else if (a.over1 * 20ll > a.moving) dt /= 2;
        dt = std::min(dt, .35f * dx / wave);
        const int n = int(std::ceil(beat / dt));
        dt = beat / n;
        auto& c = d.slice;
        c.dt = dt, c.vdt = dt / dx, c.gdt = gravity * dt / dx, c.gdtn2 = gravity * dt * d.pars.n2, c.fastest = .45f * dx / dt, c.lim = .7f * dx / dt;
        d.pars.dt = dt;
        // The game draws between two launches, so none of them may take long.
        const int longest = std::max(3, 120 / (1 + d.count / (4 * d.teams + 1)));
        for (int k = 0; k < n; k += longest) must(d.water({k, std::min(n, k + longest), n, survey}));
        w.dt = dt, w.steps += n;
    }
    // Charge each spring for the soil it brought.
    void collect() {
        if (springs.empty()) return;
        must(d.takeFed(int(springs.size())));
        for (size_t k = 0; k < springs.size(); ++k) {
            const auto& fed = d.host.fed[k];
            brought_ += fed.sand, accounts[k].owed -= fed.sand * d.pars.fast, accounts[k].fed += fed.water;
        }
    }
    // Credit the springs with the soil that left the map in their water.
    void credit() {
        fetch(ownerOf.data(), lapse::OWNER), fetch(distance.data(), lapse::DIST);
        settle();
    }
    // Spread what a river lost over its springs, by how much water each one brings. What left through other water goes to
    // all rivers.
    void share() {
        if (unpaced) {
            const double seconds = unpaced * double(d.pars.tick), blend = 1 - std::exp(-seconds / smoothing);
            for (auto& a : accounts) a.flow += (a.fed / seconds - a.flow) * (a.flow > 0 ? blend : 1), a.fed = 0;
            unpaced = 0;
        }
        basins.assign(rivers, {});
        double all = 0;
        for (size_t k = 0; k < accounts.size(); ++k) {
            auto& river = basins[d.host.rows[k]];
            river.owed += accounts[k].owed, river.flow += accounts[k].flow, all += accounts[k].flow;
        }
        if (!(all > 0)) return;
        for (auto& river : basins) river.owed += stray * river.flow / all;
        stray = 0;
        for (size_t k = 0; k < accounts.size(); ++k)
            if (const auto& river = basins[d.host.rows[k]]; river.flow > 0) accounts[k].owed = river.owed * accounts[k].flow / river.flow;
    }
    void supply() {
        const int count = int(springs.size());
        if (!count) return;
        bool changed = false;
        if (updates % 50 == 0) {
            must(d.trace());
            must(d.join(count));
            std::vector<int> row(count, -1);
            rivers = 0;
            for (int k = 0; k < count; ++k) {
                int& r = row[d.host.roots[k]];
                if (r < 0) r = rivers++;
                d.host.rows[k] = r;
            }
            if (payback > 0) {
                fetch(w.f[OUT_], lapse::EXPORT_MASS), fetch(w.f[OUT_REM], lapse::REM);
                collect(), credit(), share();
            }
            changed = true;
        }
        if (measuring && updates % 5 == 0) {
            must(d.course(rivers, count));
            const double blend = 1 - std::exp(-5. * d.pars.tick / smoothing);
            ++measures;
            for (int k = 0; k < count; ++k) {
                const auto& river = d.host.courses[d.host.rows[k]];
                const double now = river.flow > 0 ? std::min(.15, double(river.sand) / river.flow) : 0;
                springs[k].share += (now - springs[k].share) * blend, total[k] += now;
            }
            changed = true;
        }
        if (changed) {
            // Springs that share a river bring the same water.
            std::vector<double> sum(rivers), rate(rivers);
            for (int k = 0; k < count; ++k) sum[d.host.rows[k]] += springs[k].share * (springs[k].rate + 1e-9), rate[d.host.rows[k]] += springs[k].rate + 1e-9;
            for (int k = 0; k < count; ++k) {
                const int r = d.host.rows[k];
                double sand = sum[r] / rate[r];
                if (payback > 0 && !measuring && basins[r].flow > 0) sand += basins[r].owed / (basins[r].flow * payback);
                d.host.shares[k] = clear ? 0.f : float(std::clamp(sand, 0., mostSand));
            }
            must(d.sendShares(count));
        }
        ++unpaced;
    }

  public:
    static constexpr double smoothing = 600;  // Seconds of water over which the measured share changes.
    std::vector<Inlet> springs;
    int rivers = 0;
    bool measuring = false;  // The springs follow the sand in the river's own water.
    double payback = 0;      // Seconds of erosion over which lost soil comes back, or 0 to keep no accounts.
    // By block: whether the game's own water got near. The bed stays as it is in the other blocks. Empty: no block waits.
    std::vector<uint8_t> reached;
    static constexpr double mostSand = .15;  // By volume, in the water of a spring.

    // The world holds the water in H and the ground in Z. `commit` is for a world without a game.
    Lapse(World& world, const Params& p, float bed, bool commit) : w(world) {
        d.pars = {p.n2, p.ws, 0, p.tcdep, p.armor, p.coarse, p.side, p.dx, p.dtmax, p.cap, 0, bed, 2 * p.dx, commit ? 1e9f : .5f, .35f, w.rows, w.cols, w.bc, commit, 0, p.sorting};
        d.pars.kdep = defaults(bed).kdep;
        d.slice.dx = p.dx, d.slice.band = p.band, d.slice.n2 = p.n2, d.slice.nudge = false, d.slice.hasLoad = true;
        try {
            must(d.open(int(std::min(w.live.size() + 2, size_t(p.dx < .5f ? 48000 : 20000)))));
            slot.assign(w.live.size(), 0);
            soak.assign(w.size(), 0), counted.assign(w.size(), 0), ownerOf.assign(w.size(), -1), distance.assign(w.size(), 1e9f);
            connect();
        } catch (...) {
            d.close();
            throw;
        }
    }
    ~Lapse() { d.close(); }
    Lapse(const Lapse&) = delete;
    Lapse& operator=(const Lapse&) = delete;

    // Read the springs. Call again after the water sources change. A spring that stays keeps its share of sand, and a new
    // one gets the mean.
    void connect() {
        collect();
        std::vector<Inlet> now;
        springOf.assign(w.size(), -1);
        const auto cells = [&](auto visit) { for (int y = 0; y < w.rows; ++y) for (int x = 0; x < w.cols; ++x) visit(w.at(y, x)); };
        // Neighboring cells with a level are one pool. Its dry bank can still slide under the water, so take that along. If
        // the level is under everything that can wear away, the cell is a drain.
        const auto held = [&](int i) { return w.f[LEVEL][i] > std::max(-1e8f, w.f[erosion::ZMIN][i]) && w.f[erosion::Z][i] < 1e5f && !(w.f[SRC][i] > 0); };
        std::vector<int> open;
        const auto visit = [&](int i) { if (springOf[i] < 0 && held(i)) springOf[i] = float(now.size()), open.push_back(i); };
        cells([&](int first) {
            double size = 0;
            for (visit(first); !open.empty(); ++size) {
                const int i = open.back();
                open.pop_back();
                for (int j : {i - 1, i + 1, i - w.stride, i + w.stride}) visit(j);
            }
            if (size) now.push_back({first, size});
        });
        d.pars.pools = int(now.size());
        cells([&](int i) { if (w.f[SRC][i] > 0) springOf[i] = float(now.size()), now.push_back({i, w.f[SRC][i]}); });
        if (now.size() > Device::maxSprings) throw std::runtime_error("The map has too many springs");
        now.swap(springs);
        adopt(now);
        // A spring that stays keeps its account.
        std::vector<Account> books(springs.size());
        for (size_t k = 0; k < now.size(); ++k) {
            const auto same = std::find_if(springs.begin(), springs.end(), [&](const Inlet& s) { return s.cell == now[k].cell; });
            if (same != springs.end()) books[same - springs.begin()] = accounts[k];
            else stray += accounts[k].owed;
        }
        accounts.swap(books), unpaced = 0;
        for (auto& a : accounts) a.fed = 0;
        std::fill(distance.begin(), distance.end(), 1e9f);
        must(d.clearPools());
        total.assign(springs.size(), 0), measures = 0;
        updates = 0;  // Trace the rivers again.
        w.hasLoad = true, stale = true;
        std::copy_n(w.f[erosion::H], w.size(), w.f[HE]);
        refresh(w, false);
        for (const auto& b : slot)  // Water that the host doesn't know about stays.
            if (b) w.live[&b - slot.data()] = 1;
        residency();
        sort([](int) { return 0; });
        for (const auto& k : fixed) send(w.f[k[0]], k[1]);
        send(springOf.data(), lapse::SID);
        // The springs have other numbers now. Forget which one feeds each cell.
        std::fill_n(d.pin, size_t(d.end) * 64, lapse::blank(lapse::DIST));
        must(d.send(lapse::DIST));
    }
    // Bring the sand that was measured for each of these springs. A spring that isn't among them brings the mean.
    void adopt(const std::vector<Inlet>& from) {
        double sum = 0, rate = 0;
        for (const auto& s : from) sum += s.share * s.rate, rate += s.rate;
        for (auto& s : springs) {
            const auto same = std::find_if(from.begin(), from.end(), [&](const Inlet& f) { return f.cell == s.cell; });
            s.share = same != from.end() ? same->share : rate > 0 ? sum / rate : 0;
        }
        updates = 0;  // Send them with the next update.
    }
    void clean(bool yes) { if (yes != clear) clear = yes, updates = 0; }  // The springs bring no sand.
    float bed() const { return d.pars.fast; }
    void bed(float fast) { d.pars.fast = fast, d.pars.kdep = defaults(fast).kdep, stale = true; }
    // Take the ground and the soil from the world after the game changed them, and give the results back.
    void load() {
        for (const auto& k : fromGame) send(w.f[k[0]], k[1]);
        for (const auto& k : shared) send(w.f[k[0]], k[1]);
        stale = true;
    }
    void store() {
        for (const auto& k : shared) fetch(w.f[k[0]], k[1]);
        for (const auto& k : results) fetch(w.f[k[0]], k[1]);
        if (d.pars.commit) fetch(w.f[erosion::Z], lapse::GROUND);
        collect();
        if (payback > 0) credit();
    }
    // How far the bed may get ahead of the game's ground, in meters, and the number of cells that are close to that and
    // that the game still accepts.
    void ahead(float most) { d.pars.ahead = most; }
    int waiting() {
        must(d.fetch(lapse::ACC));
        int count = 0;
        for (int t = 1; t < d.end; ++t)
            if (d.host.where[t] >= 0)
                for (int k = 0; k < 64; ++k)
                    if (const float change = d.pin[t * 64 + k]; std::abs(change) > .8f * d.pars.ahead)
                        count += w.accepts(corner(d.host.where[t]) + k / 8 * w.stride + k % 8, change);
        return count;
    }
    // The soil that left the map and hasn't come back, in meters of ground summed over cells.
    double owed() const { return std::accumulate(accounts.begin(), accounts.end(), stray, [](double sum, const Account& a) { return sum + a.owed; }); }
    // Add soil that waits to come back. It goes to the spring nearest to `cell`, or to all rivers.
    void owe(double soil, int cell = -1) {
        double* to = &stray;
        double nearest = 1e30;
        for (size_t k = 0; k < springs.size() && cell >= 0; ++k) {
            const double dy = springs[k].cell / w.stride - cell / w.stride, dx = springs[k].cell % w.stride - cell % w.stride;
            if (dx * dx + dy * dy < nearest) nearest = dx * dx + dy * dy, to = &accounts[k].owed;
        }
        *to += soil;
    }
    // Credit the soil that left the map since the last call. This looks at every cell, because a border that wears down can
    // become a way out, and the world also sends soil off the map outside an update.
    void settle() {
        for (size_t i = 0; i < counted.size(); ++i)
            if (const double now = w.exported(int(i)) * d.pars.fast; now != counted[i])
                (distance[i] < 1e9f ? accounts[int(ownerOf[i])].owed : stray) += now - counted[i], counted[i] = now;
    }
    template <class Visit> void eachAccount(Visit visit) const {  // The cell of the spring, or -1, and the soil.
        visit(-1, stray);
        for (size_t k = 0; k < springs.size(); ++k) visit(springs[k].cell, accounts[k].owed);
    }
    double brought() const { return brought_; }  // The sand from the springs so far, as a depth summed over cells.
    double beat() const { return d.pars.tick; }  // Seconds of water in each update.
    int tiles() const { return d.end - 1 - int(spare.size()); }
    // Advance the water by `beat` seconds, and the bed by `beat` times `bed`.
    void update(bool erode = true) {
        refreshTiles();
        water(!erode);
        if (erode) supply(), must(d.bed());
        must(d.finish());
        updates += erode;
    }
    void startMeasuring() { std::fill(total.begin(), total.end(), 0.), measures = 0; }
    // From now on, each spring brings the average share of sand in its river's water since `startMeasuring`.
    void hold() {
        measuring = false;
        for (size_t k = 0; k < springs.size() && measures; ++k) springs[k].share = total[k] / measures;
        updates = 0;
    }
};

// Copy what a measurement needs: the ground, its soil, and the water. `soil` scales how fast the soil erodes.
inline std::unique_ptr<World> copyMap(const World& w, float soil = 1) {
    auto copy = std::make_unique<World>(w.rows, w.cols);
    for (int k : {Z, FIRST, H, SRC, LEVEL, EDGE, ZMIN, K, TC, MIX, SAND, SHUT, DEP, DEPS, LAG, ACC}) std::memcpy(copy->f[k], w.f[k], w.size() * 4);
    for (size_t i = 0; i < w.size(); ++i) copy->f[K][i] *= soil;
    copy->mark(), copy->prime();
    return copy;
}
// The same on a grid with cells four times as wide, where a river day takes about a 35th of the time.
inline std::unique_ptr<World> coarser(const World& w) {
    auto copy = std::make_unique<World>((w.rows + 3) / 4, (w.cols + 3) / 4);
    for (int r = 0; r < copy->rows; ++r)
        for (int c = 0; c < copy->cols; ++c) {
            const int to = copy->at(r, c);
            double sum[COUNT]{};
            float level = -1e9f, open = 0, closed = 0;
            int ground = 0, soft = 0;
            for (int y = r * 4; y < std::min(w.rows, r * 4 + 4); ++y)
                for (int x = c * 4; x < std::min(w.cols, c * 4 + 4); ++x) {
                    const int i = w.at(y, x);
                    level = std::max(level, w.f[LEVEL][i]), open = std::max(open, w.f[EDGE][i]), closed = std::min(closed, w.f[EDGE][i]);
                    sum[SRC] += w.f[SRC][i] / 16;
                    if (!(w.f[Z][i] < 1e5f)) continue;
                    ++ground;
                    for (int k : {Z, FIRST, H, ZMIN, K, SAND, MIX}) sum[k] += w.f[k][i];
                    if (w.f[K][i] > 0) ++soft, sum[TC] += w.f[TC][i];
                }
            copy->f[SRC][to] = float(sum[SRC]), copy->f[LEVEL][to] = level, copy->f[EDGE][to] = closed < 0 ? closed : open;
            if (!ground) {
                copy->f[Z][to] = copy->f[FIRST][to] = copy->f[ZMIN][to] = w.f[Z][w.at(r * 4, c * 4)];
                continue;
            }
            for (int k : {Z, FIRST, H, ZMIN, K, SAND}) copy->f[k][to] = float(sum[k] / ground);
            copy->f[MIX][to] = sum[MIX] > .5 * ground, copy->f[TC][to] = soft ? float(sum[TC] / soft) : 0;
        }
    copy->mark(), copy->prime();
    return copy;
}
// What each of `springs` on the grid of `w` brings, if `from` was measured on the grid of `map`, a coarser copy.
inline std::vector<Inlet> refined(std::vector<Inlet> springs, const World& w, const std::vector<Inlet>& from, const World& map) {
    for (auto& s : springs) {
        const int y = (s.cell / w.stride - 1) / 4, x = (s.cell % w.stride - 8) / 4;
        double least = 1e18;
        for (const auto& f : from) {
            const double dy = f.cell / map.stride - 1 - y, dx = f.cell % map.stride - 8 - x, d = dy * dy + dx * dx;
            if (d < least) least = d, s.share = f.share;
        }
    }
    return springs;
}

// The soil that a river loses comes back in its springs over about this many river days, so the river ends up about this many
// days of its own loss behind. In 3 days, Valley loses half as much, but the piles along its middle grow from 3 m to 5 m.
constexpr double paybackDays = 10;
constexpr double settling = 900;  // Seconds of water that let the currents develop before soil can move.
// The part of the first two days of erosion that sets what the springs bring. Before it, the river sheds the loose soil
// that lies in its way.
constexpr double sampleFrom = Split::days * 3. / 8;

// Measure the sand that each spring brings, on a copy of the map. The springs bring what their river's own water holds.
// The copy goes through the first hours as slowly as an untouched river does. When a small stream starts with a fast bed,
// it digs another course, and holds more than twice the sand from then on.
class Trial {
    std::unique_ptr<World> map;
    Lapse river;
    float fast;
    double days;  // River days since the map was untouched.
    int calm;
    bool sampling = false;

    float pace() const { return days < sampleFrom ? std::min(fast, Split::of(fast * Split::usual).early(days)) : fast; }
    void change(float bed) {
        river.store();
        const float ratio = bed / river.bed();
        for (size_t i = 0; i < map->size(); ++i) map->f[K][i] *= ratio;
        river.bed(bed), river.load();
    }

  public:
    // `world` holds the map as it was after `age` days of erosion, with soil that erodes at real speed. The measurement goes
    // on from what the springs brought then.
    Trial(std::unique_ptr<World> world, const Params& p, float bed, double age = 0, const std::vector<Inlet>& then = {})
        : map(std::move(world)), river(*map, p, 1, true), fast(bed), days(age), calm(int(settling / river.beat())) {
        river.measuring = true;
        if (!then.empty()) river.adopt(then);
    }
    float bed() const { return fast; }
    const std::vector<Inlet>& springs() const { return river.springs; }
    const World& world() const { return *map; }
    // Run one update. Returns true once the measurement is ready.
    bool step() {
        if (calm) {
            river.update(false), --calm;
            return false;
        }
        if (pace() != river.bed()) change(pace());
        if (!sampling && days >= sampleFrom) sampling = true, river.startMeasuring();
        river.update(), days += river.beat() * river.bed() / 86400;
        if (days < Split::days) return false;
        river.hold();
        return true;
    }
};
}  // namespace erosion
#endif
