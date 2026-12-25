// The time lapse on a channel, without the game. It needs an NVIDIA GPU.
#include "../src/lapse.h"
#include <cstdio>
#include <cstdlib>

using namespace erosion;
#define CHECK(x) ((x) ? void() : (std::printf("%s:%d: %s\n", __FILE__, __LINE__, #x), std::exit(1)))

namespace {
constexpr int rows = 192, cols = 48;
// A dirt valley that falls 0.3%, with a stream bed 8 m wide, a spring at its head, and an open edge at its foot.
std::unique_ptr<World> valley(float bed) {
    auto w = std::make_unique<World>(rows, cols);
    for (int y = 0; y < rows; ++y)
        for (int x = 0; x < cols; ++x) {
            const int i = w->at(y, x);
            const float side = std::max(0.f, std::abs(x - 24 - 5 * std::sin(y * .06f)) - 4);
            w->f[Z][i] = 20 - .003f * y + std::min(3.f, .4f * side);
            w->f[ZMIN][i] = w->f[Z][i] - 10;
            w->f[K][i] = .0085f / 1600 * bed, w->f[TC][i] = 3.3f, w->f[SAND][i] = .25f;
            w->f[LEVEL][i] = -1e9f;
            if (y == rows - 1) w->f[EDGE][i] = .05f;
            if (y == 2 && side == 0) w->f[SRC][i] = .45f;
        }
    w->mark(), w->prime();
    return w;
}
Params settings(float bed) {
    Params p = defaults(bed);
    p.dx = 1, p.cells = 1 << 28;
    return p;
}
struct Bed {
    std::vector<float> z;
    double cut = 0, fill = 0, held = 0, left = 0;
};
Bed look(const World& w, const std::vector<float>& start, float times) {
    Bed g;
    for (int y = 0; y < rows; ++y)
        for (int x = 0; x < cols; ++x) {
            const int i = w.at(y, x);
            CHECK(std::isfinite(w.bed(i)) && std::isfinite(w.f[H][i]) && w.f[H][i] >= 0 && w.f[S][i] >= 0 && w.f[M][i] >= 0);
            const double d = double(w.f[Z][i]) - start[i] + w.f[ACC][i];
            (d < 0 ? g.cut : g.fill) += std::abs(d), g.z.push_back(w.bed(i));
            g.held += (double(w.f[S][i]) + w.f[M][i]) * times, g.left += w.exported(i) * times;
        }
    return g;
}

void speeds() {
    const auto bed = [](float speed) { return Split::of(speed).bed(); };
    CHECK(bed(1) == 1 && bed(100) == 1 && bed(250) == 1 && bed(251) == 2 && bed(500) == 2 && bed(1000) == 5);
    CHECK(bed(2500) == 10 && bed(5000) == 10 && bed(10000) == 10);
    const auto early = [](float speed, double day) { return Split::of(speed).early(day); };
    CHECK(early(5000, 0) == 1 && early(5000, .1) == 2 && early(5000, .3) == 5 && early(5000, 2) == 10);
    CHECK(early(1000, .1) == 2 && early(1000, 1) == 5 && early(1000, 3) == 5 && early(500, 0) == 1 && early(500, 1) == 2 && early(100, 1) == 1);
}

// Erode for an eighth of a day. Every cubic meter must be on the bed, in the water, or off the map, whatever the speed.
Bed erode(float bed, bool commit) {
    auto map = valley(bed);
    const std::vector<float> start(map->f[Z], map->f[Z] + map->size());
    Lapse river(*map, settings(bed), bed, commit);
    if (!commit) river.ahead(1e9f);
    for (int k = 0; k < 450; ++k) river.update(false);
    river.store();
    const size_t cells = river.springs.size();
    CHECK(cells > 5 && river.brought() == 0);
    for (const auto& s : river.springs) CHECK(s.share == 0);
    river.measuring = true;
    const int updates = int(10800 / (river.beat() * bed));
    for (int k = 0; k < updates; ++k) {
        if (k == updates / 2) river.startMeasuring();
        // The mod exchanges the ground with the game between updates.
        if (!commit && k % 100 == 0) river.store(), river.load();
        river.update();
    }
    river.hold();
    CHECK(!river.measuring && river.rivers == 1 && river.springs[0].share > 0 && river.springs[0].share < .15);
    river.store();
    const auto g = look(*map, start, bed);
    const double brought = river.brought() * bed;
    std::printf("  bed at %.0f: cut %.1f m3, filled %.1f, in the water %.1f, off the map %.1f, from the spring %.1f, spring %.2f%% sand\n",
                bed, g.cut, g.fill, g.held, g.left, brought, 100 * river.springs[0].share);
    CHECK(g.cut > 20 && brought > .5);
    CHECK(std::abs(g.cut + brought - g.fill - g.held - g.left) < .002 * (g.cut + brought));
    return g;
}
// The soil in the difference between two beds, as a share of the soil that moved.
double apart(const Bed& a, const Bed& b) {
    double sum = 0;
    for (size_t i = 0; i < a.z.size(); ++i) sum += std::abs(double(a.z[i]) - b.z[i]);
    return sum / (a.cut + a.fill);
}

// A run beside the river finds the spring's sand on a copy and leaves the map alone.
void trial() {
    auto map = valley(1);
    const std::vector<float> start(map->f[Z], map->f[Z] + map->size());
    Trial run(copyMap(*map), settings(10), 10);
    int steps = 1;
    while (!run.step()) ++steps;
    const double share = run.springs()[0].share;
    // Without the slow steps of the first hours, it would take 9090.
    CHECK(run.bed() == 10 && share > 0 && share < .15 && steps > 15000);
    // It can go on from a river that has those hours behind it.
    float bed = 1;
    double days = 0;
    const auto old = copyMap(*map);
    Lapse first(*old, settings(1), bed, true);
    first.measuring = true;
    for (int k = 0; k < settling / first.beat(); ++k) first.update(false);
    for (; days < sampleFrom; days += first.beat() * bed / 86400) {
        if (const float now = Split::of(5000).early(days); now != bed) {
            first.store();
            for (size_t i = 0; i < old->size(); ++i) old->f[K][i] *= now / bed;
            bed = now, first.bed(bed), first.load();
        }
        first.update();
    }
    first.store();
    Trial rest(copyMap(*old, 1 / bed), settings(10), 10, days, first.springs);
    int more = 1;
    while (!rest.step()) ++more;
    const double later = rest.springs()[0].share;
    std::printf("  a trial of %d updates gives %.2f%% sand, and %d more after the river's first hours give %.2f%%\n", steps, 100 * share, more, 100 * later);
    CHECK(more < 6000 && std::abs(later / share - 1) < .2);
    CHECK(!std::memcmp(start.data(), map->f[Z], start.size() * 4));
    // The river adopts what the trial found. A spring that the trial didn't have brings the mean.
    Lapse river(*map, settings(1), 1, true);
    river.adopt(run.springs());
    CHECK(river.springs.size() == run.springs().size() && river.springs[0].share == share);
    river.adopt({{map->at(0, 0), 1, .02}, {map->at(0, 1), 3, .06}});
    CHECK(std::abs(river.springs[0].share - .05) < 1e-9);
    // Clean springs bring nothing.
    river.clean(true);
    for (int k = 0; k < 60; ++k) river.update();
    river.store();
    CHECK(river.brought() == 0);
    river.clean(false);
    for (int k = 0; k < 60; ++k) river.update();
    river.store();
    CHECK(river.brought() > 0);
}

// Switching off one river's spring renumbers the other river's spring. The other river must go on like a river alone.
void switched() {
    const auto one = valley(5);
    const auto lone = copyMap(*one);
    Lapse alone(*lone, settings(5), 5, true);
    for (int k = 0; k < 450; ++k) alone.update(false);
    alone.measuring = true;
    for (int k = 0; k < 1000; ++k) alone.update();
    auto both = std::make_unique<World>(rows, 2 * cols);
    for (int k : {Z, ZMIN, K, TC, SAND, LEVEL, EDGE, SRC})
        for (int y = 0; y < rows; ++y)
            for (int x = 0; x < 2 * cols; ++x) both->f[k][both->at(y, x)] = one->f[k][one->at(y, x % cols)];
    both->mark(), both->prime();
    Lapse river(*both, settings(5), 5, true);
    for (int k = 0; k < 450; ++k) river.update(false);
    river.measuring = true;
    for (int k = 0; k < 1000; ++k) river.update();
    const size_t cells = river.springs.size() / 2;
    CHECK(river.rivers == 2);
    for (int x = 0; x < cols; ++x) both->f[SRC][both->at(2, x)] = 0;
    river.store();
    river.connect();
    CHECK(river.springs.size() == cells);
    for (int k = 0; k < 600; ++k) river.update(), alone.update();
    const double share = river.springs[0].share, wanted = alone.springs[0].share;
    std::printf("  a river brings %.2f%% sand after the other river's spring closed, and %.2f%% alone\n", 100 * share, 100 * wanted);
    CHECK(river.rivers == 1 && wanted > .001 && std::abs(share / wanted - 1) < .1);
}

// A map can start dry, and water can come later.
void dry() {
    auto map = valley(5);
    std::vector<float> source(map->f[SRC], map->f[SRC] + map->size());
    std::fill_n(map->f[SRC], map->size(), 0.f);
    map->mark(), map->prime();
    Lapse river(*map, settings(5), 5, false);
    CHECK(river.springs.empty() && river.tiles() == 0);
    for (int k = 0; k < 10; ++k) river.load(), river.update(), river.store();
    CHECK(river.waiting() == 0 && river.brought() == 0);
    std::copy(source.begin(), source.end(), map->f[SRC]);
    river.connect();
    for (int k = 0; k < 300; ++k) river.update();
    river.store();
    double water = 0;
    for (size_t i = 0; i < map->size(); ++i) water += map->f[H][i];
    CHECK(river.springs.size() > 5 && water > 100);
}

// A pond with walls that are too steep to stand.
constexpr int pondSize = 96;
std::unique_ptr<World> pond(float bed, float level) {
    auto map = std::make_unique<World>(pondSize, pondSize);
    for (int y = 0; y < pondSize; ++y)
        for (int x = 0; x < pondSize; ++x) {
            const int i = map->at(y, x);
            map->f[Z][i] = std::min(24.f, 2.5f * std::max(0.f, std::hypot(x - 47.5f, y - 47.5f) - 12));
            map->f[ZMIN][i] = -10, map->f[H][i] = std::max(0.f, level - map->f[Z][i]);
            map->f[K][i] = .0085f / 1600 * bed, map->f[TC][i] = 3.3f, map->f[SAND][i] = .25f, map->f[LEVEL][i] = -1e9f;
        }
    map->mark(), map->prime();
    return map;
}
double dug(const World& map, const std::vector<float>& start) {
    double cut = 0;
    for (size_t i = 0; i < map.size(); ++i) cut += std::max(0., double(start[i]) - map.f[Z][i] - map.f[ACC][i]);
    return cut;
}
// The walls slide as far in the same river time, whatever the speed of the bed. The water covers them, because slides at
// the edge of a small pond also make waves, and a fast bed makes higher ones.
double slid(float bed, bool own = false) {
    const auto map = pond(bed, 30);
    const std::vector<float> start(map->f[Z], map->f[Z] + map->size());
    if (own) std::copy(start.begin(), start.end(), map->f[FIRST]);
    Lapse water(*map, settings(bed), bed, true);
    for (int k = int(1200 / (water.beat() * bed)); k > 0; --k) water.update();
    water.store();
    return dug(*map, start);
}
void slides() {
    const double real = slid(1), quick = slid(10);
    std::printf("  a steep pond wall slides %.0f m3 in real time and %.0f m3 at ten times the speed\n", real, quick);
    CHECK(real > 100 && std::abs(quick / real - 1) < .05);
    CHECK(slid(10, true) < 1);  // The map came with these walls, so they stand.
}

// Sand can't stand as a pillar, even on rock. Only the sand slides.
void pillars() {
    const auto map = pond(1, 30);
    std::fill_n(map->f[K], map->size(), 0.f);
    const std::vector<float> rock(map->f[Z], map->f[Z] + map->size());
    const int middle = map->at(48, 48);
    map->f[Z][middle] += 8, map->f[H][middle] -= 8, map->f[DEP][middle] = map->f[DEPS][middle] = 8;
    map->mark(), map->prime();
    Lapse water(*map, settings(1), 1, true);
    for (int k = 0; k < 600; ++k) water.update();
    water.store();
    double sand = 0, most = 0, least = 0;
    for (size_t i = 0; i < map->size(); ++i) {
        const double d = double(map->f[Z][i]) + map->f[ACC][i] - rock[i];
        sand += d, most = std::max(most, d), least = std::min(least, d);
    }
    std::printf("  a pillar of 8.0 m3 of sand on rock slumps to %.1f m, and %.2f m3 of it stays\n", most, sand);
    CHECK(most < 2 && least > -.001 && std::abs(sand - 8) < .05);
}

// A spring can hold a level over many cells. Waves push water out of such a pool and back. Only water that leaves it for
// good brings sand: here, what fills the space that slides open up around the pool at first.
void pools() {
    const auto map = pond(10, 16);
    for (int y = 0; y < pondSize; ++y)
        for (int x = 0; x < pondSize; ++x)
            if (std::hypot(x - 47.5f, y - 47.5f) < 20) map->f[LEVEL][map->at(y, x)] = 16;  // Its bank is still dry.
    map->mark(), map->prime();
    const auto around = [&] {
        double sum = 0;
        for (size_t i = 0; i < map->size(); ++i) if (map->f[LEVEL][i] < -1e8f) sum += map->f[H][i];
        return sum;
    };
    const std::vector<float> start(map->f[Z], map->f[Z] + map->size());
    const double before = around();
    Lapse water(*map, settings(10), 10, true);
    CHECK(water.springs.size() == 1);
    for (auto& s : water.springs) s.share = .01;
    double most = 0;
    for (int k = 0; k < 600; ++k) {
        water.update();
        if (k % 5 == 4) water.store(), most = std::max(most, around() - before);
    }
    double left = 0;
    for (size_t i = 0; i < map->size(); ++i) left += map->exported(int(i)) * 10;
    const double cut = dug(*map, start), river = water.brought() / .01;
    std::printf("  slides move %.0f m3 and %.0f m3 of water leaves the pool, the springs bring sand for %.0f, and %.1f m3 of soil leaves\n", cut, most, river, left);
    CHECK(cut > 1000 && most > 100 && std::abs(river / most - 1) < .15 && left < .01 * cut);
}

// Some cards can't combine the passes in one launch. They get the same bed.
void alone() {
    const auto dig = [](bool apart) {
        lapse::Device::apart = apart;
        auto map = valley(10);
        Lapse river(*map, settings(10), 10, true);
        river.measuring = true;
        for (int k = 0; k < 400; ++k) river.update();
        river.store();
        lapse::Device::apart = false;
        return map;
    };
    const auto one = dig(false), many = dig(true), before = valley(1);
    double moved = 0, gap = 0;
    for (size_t i = 0; i < one->size(); ++i) moved += std::abs(double(one->f[Z][i]) - before->f[Z][i]), gap += std::abs(double(one->f[Z][i]) - many->f[Z][i]);
    std::printf("  with the passes one by one, %.1f%% of the soil that moved ends up elsewhere\n", 100 * gap / moved);
    CHECK(moved > 10 && gap < .1 * moved);
}

// Everything that leaves the map waits for the springs of its own river and comes back with their water.
void returned() {
    // Two valleys side by side. Nothing erodes in the second one.
    const auto one = valley(10);
    World map(rows, 2 * cols);
    for (int y = 0; y < rows; ++y)
        for (int x = 0; x < 2 * cols; ++x) {
            const int i = map.at(y, x), from = one->at(y, x % cols);
            for (int k : {Z, ZMIN, K, TC, SAND, LEVEL, EDGE, SRC}) map.f[k][i] = one->f[k][from];
            if (x >= cols) map.f[K][i] = 0;
            if (x % cols == 0 || x % cols == cols - 1) map.f[Z][i] += 5;
        }
    map.mark(), map.prime();
    const std::vector<float> start(map.f[Z], map.f[Z] + map.size());
    Lapse river(map, settings(10), 10, true);
    river.payback = 86400;
    for (int k = 0; k < 450; ++k) river.update(false);
    for (auto& s : river.springs) s.share = .001;
    double before = 0, brought = 0, came = 0;
    for (int day = 1; day <= 3; ++day) {
        for (int k = 0; k < 86400 / (river.beat() * 10); ++k) river.update();
        river.store();
        double net = 0, held = 0, left = 0, first = 0, second = 0;
        for (int y = 0; y < rows; ++y)
            for (int x = 0; x < 2 * cols; ++x) {
                const int i = map.at(y, x);
                net += double(start[i]) - map.f[Z][i] - map.f[ACC][i], held += (double(map.f[S][i]) + map.f[M][i]) * 10, left += map.exported(i) * 10;
            }
        river.eachAccount([&](int cell, double soil) { (cell >= 0 && cell % map.stride - map.at(0, 0) % map.stride >= cols ? second : first) += soil; });
        CHECK(std::abs(river.owed() - (left - river.brought() * 10)) < 1e-6 * left + .01 && std::abs(net - held - river.owed()) < .002 * (left + net) + .1);
        CHECK(river.rivers == 2 && first > 100 && std::abs(second) < .1 * first);
        const double part = (river.brought() * 10 - brought) / (left - before);
        std::printf("  day %d: %.0f m3 left, %.0f%% of it came back, and %.0f m3 wait\n", day, left - before, 100 * part, river.owed());
        CHECK(part > came);
        before = left, brought = river.brought() * 10, came = part;
    }
    CHECK(came > .7);
}

// Water sorts the map's own ground, and the stones that stay behind slow the cut. Ground that players placed on top has
// no such protection. Returns the cubic meters cut by the end of each third.
std::array<double, 3> sorted(float sorting, float placed) {
    auto map = valley(10);
    const std::vector<float> start(map->f[Z], map->f[Z] + map->size());
    for (size_t i = 0; i < map->size(); ++i) map->f[FIRST][i] = start[i] - placed;
    Params p = settings(10);
    p.sorting = sorting;
    Lapse river(*map, p, 10, true);
    for (int k = 0; k < 450; ++k) river.update(false);
    std::array<double, 3> cut;
    for (double& c : cut) {
        for (int k = 0; k < 1500; ++k) river.update();
        river.store(), c = dug(*map, start);
    }
    double lag = 0;
    for (int y = 0; y < rows; ++y) for (int x = 0; x < cols; ++x) lag += map->f[LAG][map->at(y, x)];
    CHECK(sorting > 0 && !placed ? lag > .3 * cut[2] : lag == 0);
    return cut;
}
void stops() {
    const auto free = sorted(0, 0), own = sorted(55, 0), fill = sorted(55, 20);
    std::printf("  water cut %.0f, %.0f, and %.0f m3 of ordinary soil, but %.0f, %.0f, and %.0f of the map's own ground, and %.0f of placed soil\n",
                free[0], free[1], free[2], own[0], own[1], own[2], fill[2]);
    CHECK(own[2] < .7 * free[2] && std::abs(fill[2] / free[2] - 1) < .1);
}

// The bed waits at the limit when the game doesn't take the changes.
void limit() {
    auto map = valley(10);
    Lapse river(*map, settings(10), 10, false);
    river.ahead(.05f);
    for (int k = 0; k < 450; ++k) river.update(false);
    CHECK(river.waiting() == 0);
    for (int k = 0; k < 1500; ++k) river.update();
    CHECK(river.waiting() > 100);
    river.store();
    for (size_t i = 0; i < map->size(); ++i) CHECK(std::abs(map->f[ACC][i]) < .06f);
}
}  // namespace

int main() try {
    std::puts("Time lapse");
    speeds();
    const auto real = erode(1, true), quick = erode(5, true), game = erode(5, false);
    std::printf("  five times faster differs by %.0f%% of the soil that moved, and by %.1f%% through the game\n", 100 * apart(real, quick), 100 * apart(quick, game));
    CHECK(std::abs(quick.cut / real.cut - 1) < .15 && apart(real, quick) < .35);
    // The card adds in a different order each time, so even two equal runs differ by up to 2%.
    CHECK(apart(quick, game) < .05);
    trial();
    switched();
    dry();
    slides();
    pillars();
    pools();
    alone();
    returned();
    stops();
    limit();
    std::puts("lapse: passed");
} catch (const std::exception& e) {
    std::printf("lapse: %s\n", e.what());
    return 1;
}
