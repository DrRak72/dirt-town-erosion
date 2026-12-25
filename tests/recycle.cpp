// Checks that soil which leaves the map returns to its own river, without loss and without building a mound.
#include "../src/loan.h"
#include <atomic>
#include <cstdio>
#include <thread>

using namespace erosion;
namespace {
std::atomic<int> failures{};
#define CHECK(x) do { if (!(x)) { ++failures; std::printf("%s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

constexpr float deep = 10;  // The deepest cut under the original ground, in meters.

// Straight channels side by side, `lane` cells wide. Each falls 1.2% to an open edge, with dry banks between them.
struct Rivers : World {
    static constexpr int lane = 48;
    std::vector<float> original;
    Params p = defaults(10000);
    Recycler recycler;
    Loan loan;
    bool feeding = true, lending = true;
    int ticks{};

    Rivers(int length, int count) : World(length, lane * count), original(size()) {
        for (int y = 0; y < rows; ++y)
            for (int x = 0; x < cols; ++x) {
                const int i = at(y, x);
                const float side = std::abs(x % lane - (lane - 1) / 2.f);
                original[i] = f[Z][i] = 60 - .012f * y + std::clamp((side - 6) * .35f, 0.f, 4.f);
                f[ZMIN][i] = f[Z][i] - deep;
                f[K][i] = 1.0625e-4f * 500, f[TC][i] = 3.3f, f[SAND][i] = .25f;
                if (y == rows - 1) f[EDGE][i] = .012f;
            }
    }
    void spring(int river, float rate) {
        for (int y = 4; y < 8; ++y)
            for (int x = 20; x < 28; ++x) f[SRC][at(y, river * lane + x)] = rate / 32;
    }
    void start() {
        mark();
        prime();
        recycler.original = original;
        recycler.connect(*this);
    }
    void run(int seconds) {
        for (int t = 0; t < seconds; t += p.tick) {
            advance(*this, p, false);
            if (ticks++ % 5 == 0) recycler.survey(*this);
            recycler.collect(*this);
            if (feeding) recycler.feed(*this, p);
            plan(*this, p);
            if (lending) loan.settle(*this, p, recycler);
            soften(*this, p);
            commit(*this, p);
        }
    }
    template <class Visit> void each(Visit visit) const {
        for (int y = 0; y < rows; ++y)
            for (int x = 0; x < cols; ++x) visit(at(y, x), x / lane);
    }
    // Less the borrowed soil, which never came out of the ground.
    double exportedSoil() const {
        double sum = -recycler.repaid;
        each([&](int i, int) { sum += exported(i); });
        return sum;
    }
    double load(int field, int river) const {
        double sum = 0;
        each([&](int i, int r) { sum += r == river ? f[field][i] : 0; });
        return sum;
    }
    // The ground's loss, less the soil in the water that isn't on loan, off the map, and waiting. Nothing may appear or vanish.
    double error() const {
        double sum = 0;
        each([&](int i, int) { sum += double(original[i]) - f[Z][i] - f[ACC][i] - f[S][i] - f[M][i]; });
        return sum + loan.total() - (exportedSoil() - recycler.returned);
    }
    double lost() const {
        double sum = 0;
        each([&](int i, int) { sum += double(original[i]) - f[Z][i]; });
        return sum;
    }
};

// Share of the flowing bed at the deepest cut, and the thickest deposit in meters. Leave out the last 40 m. The river
// drops off the map there, and the fall digs its own pool.
struct Shape {
    double lowest{}, highest{};
};
Shape shape(const Rivers& w) {
    Shape out;
    int flowing = 0, bare = 0;
    w.each([&](int i, int) {
        if (i >= w.at(w.rows - 40, 0)) return;
        const double change = double(w.f[Z][i]) + w.f[ACC][i] - w.original[i];
        out.highest = std::max(out.highest, change);
        if (w.f[H][i] > .05f && w.f[TE][i] > 3.3f) ++flowing, bare += change < .1 - deep;
    });
    out.lowest = double(bare) / std::max(1, flowing);
    return out;
}

// Clean springs cut the river down as far as it can go. With the soil returned, the same river keeps its bed.
void steady() {
    Rivers clean(200, 1), fed(200, 1);
    clean.feeding = false;
    const auto wear = [](Rivers* w) { w->spring(0, 4), w->start(), w->run(2400); };
    {
        std::jthread other(wear, &clean);
        wear(&fed);
    }
    const auto a = shape(clean), b = shape(fed);
    const double middle = fed.lost();
    fed.run(1200);
    const auto c = shape(fed);
    std::printf("  after 40 minutes, %.0f%% of a clean river and %.0f%% of a fed one can't get deeper. Lost %.0f and %.0f m3\n",
                a.lowest * 100, b.lowest * 100, clean.lost(), middle);
    std::printf("  after 60 minutes, the fed river lost %.0f m3, returned %.0f, holds %.0f, thickest deposit %.2f m\n", fed.lost(),
                fed.recycler.returned, fed.recycler.waiting(), c.highest);
    CHECK(a.lowest > .5 && b.lowest < .05 && c.lowest < .05);
    CHECK(clean.recycler.returned == 0 && fed.recycler.returned > fed.lost());
    CHECK(fed.lost() < .5 * clean.lost() && middle < .5 * clean.lost());
    CHECK(c.highest < 1);
    for (const Rivers* w : {&clean, &fed}) {
        CHECK(std::abs(w->error()) < .5);
        CHECK(std::abs(w->recycler.waiting() - (w->exportedSoil() - w->recycler.returned)) < .01);
    }
}

// A steep reach, worn by `depth`, leads to level ground that stands `risen` over the original ground. Return the share of
// soil in the steep reach's water when plenty waits at the spring, and what the water on the level ground can carry.
struct Reaches {
    double steep{}, level{};
};
Reaches reaches(float depth, float risen, bool lake) {
    Rivers w(200, 1);
    w.each([&](int i, int) {
        const int y = i / w.stride - 1;
        w.f[Z][i] += .012f * y - (.05f * std::min(y, 80) + .0005f * std::clamp(y - 80, 0, 60) + .05f * std::max(y - 140, 0));
        w.f[K][i] = 0;
        // Without a lake, the ground downstream has risen too, so the original river ran freely.
        w.original[i] = w.f[Z][i] + (y < 80 ? depth : y < 140 || !lake ? -risen : 0);
    });
    w.spring(0, 4);
    w.feeding = false;
    w.start();
    w.run(600);
    w.recycler.add(w, w.recycler.sources[0].cell, 25000, 75000);
    w.recycler.feed(w, w.p);
    double load = 0, water = 0, carry = 0, area = 0;
    w.each([&](int i, int) {
        const int y = i / w.stride - 1;
        const float h = w.f[H][i];
        if (!(h > .02f)) return;
        if (y >= 20 && y < 70) load += w.f[S][i] + w.f[M][i], water += h;
        if (y >= 90 && y < 130) carry += capacity(w, w.p, i), ++area;
    });
    return {load / water, carry / area};
}

// Soil that the steep water takes on settles on the level ground. Once that ground has risen, load no more than its water
// can carry. A lake can fill up to its original water level, and a bed close to the deepest cut gets its soil anyway.
void builtUp() {
    const auto even = reaches(fullLoad, 0, false), risen = reaches(fullLoad, 2, false);
    const auto lake = reaches(fullLoad, 2, true), deepest = reaches(2 * fullLoad, 2, false);
    std::printf("  steep water carries %.2f of its volume in soil, %.2f above built-up ground that can pass on %.2f, %.2f above a lake, "
                "and %.2f over a deeply worn bed\n", even.steep, risen.steep, risen.level, lake.steep, deepest.steep);
    CHECK(even.steep > 1.25 * even.level && risen.level > 0);
    CHECK(risen.steep < 1.1 * risen.level && risen.steep > .5 * risen.level);
    CHECK(lake.steep > .95 * even.steep && deepest.steep > .95 * even.steep);
}

// At low speeds, the river must still carve new ground at nearly the full rate.
void carving() {
    Rivers clean(120, 1), fed(120, 1);
    clean.feeding = false;
    const auto wear = [](Rivers* w) {
        w->p = defaults(20);
        w->each([&](int i, int) { w->f[K][i] /= 500; });
        w->spring(0, 4), w->start(), w->run(2400);
    };
    {
        std::jthread other(wear, &clean);
        wear(&fed);
    }
    std::printf("  at speed 20, a clean river carves %.0f m3 in 40 minutes, and a fed one %.0f\n", clean.lost(), fed.lost());
    CHECK(clean.lost() > 50 && fed.lost() > .85 * clean.lost() && fed.recycler.returned > 0);
}

// One river runs through sand and one through mud. Each gets back only its own soil.
void ownRiver() {
    Rivers w(120, 2);
    w.each([&](int i, int river) { w.f[SAND][i] = river ? 0.f : 1.f; });
    w.spring(0, 4), w.spring(1, 2);
    w.start();
    w.run(600);
    CHECK(w.recycler.returned > 100);
    CHECK(w.load(S, 0) > 1 && w.load(M, 1) > 1);
    CHECK(w.load(M, 0) < 1e-3 && w.load(S, 1) < 1e-3);
    CHECK(std::abs(w.error()) < .5);
    // One river's spring runs dry. Its soil goes to the other river. With no spring left, the soil waits.
    w.feeding = false;
    w.run(60);
    const double held = w.recycler.waiting();
    double other = 0;
    for (const auto& s : w.recycler.sources) other += s.mud;
    CHECK(other > 0);
    w.spring(1, 0);
    w.recycler.connect(w);
    CHECK(w.recycler.sources.size() == 32 && std::abs(w.recycler.strayed.mud - other) < 1e-5 * other);
    w.recycler.feed(w, w.p);
    CHECK(w.recycler.strayed.mud == 0 && w.load(M, 0) > 0);
    w.spring(0, 0);
    w.recycler.connect(w);
    const double waiting = w.recycler.waiting(), returned = w.recycler.returned;
    w.recycler.feed(w, w.p);
    CHECK(w.recycler.sources.empty() && w.recycler.waiting() == waiting && w.recycler.returned == returned);
    CHECK(waiting <= held && std::abs(waiting - (w.exportedSoil() - returned)) < .01);
}

// A channel joins the two rivers halfway. Their springs then share the soil by flow.
void confluence() {
    Rivers w(120, 2);
    w.spring(0, 3), w.spring(1, 1);
    for (int y = 50; y < 60; ++y)
        for (int x = 20; x < 76; ++x) w.original[w.at(y, x)] = w.f[Z][w.at(y, x)] = 58.8f, w.f[K][w.at(y, x)] = 0;
    w.feeding = false;
    w.start();
    w.run(300);
    w.recycler.survey(w);
    w.recycler.add(w, w.recycler.sources[0].cell, 0, 1000);
    w.each([&](int i, int) { w.f[TAU][i] = 0; });  // Water that carries nothing takes nothing.
    w.recycler.feed(w, w.p);
    double share[2]{};
    for (const auto& s : w.recycler.sources) share[(s.cell % w.stride - 8) / Rivers::lane] += s.sand + s.mud;
    CHECK(w.recycler.returned == 0 && share[1] > 0);
    CHECK(std::abs(share[0] / share[1] - 3) < 1e-6);
}

// A lake held at a level feeds a river. The drain at the river's end isn't a spring.
void levelSpring() {
    Rivers w(120, 1);
    for (int x = 20; x < 28; ++x) {
        w.f[LEVEL][w.at(4, x)] = w.f[Z][w.at(4, x)] + .5f;
        w.f[LEVEL][w.at(118, x)] = -1000;
    }
    w.start();
    CHECK(w.recycler.sources.size() == 8);
    w.run(600);
    std::printf("  a lake's river returned %.0f m3 and lost %.0f\n", w.recycler.returned, w.lost());
    CHECK(w.recycler.returned > 50 && std::abs(w.error()) < .5);
    // A spring with a flow rate takes over once its water meets the lake.
    w.spring(0, 1);
    w.recycler.connect(w);
    w.recycler.feed(w, w.p);
    for (const auto& s : w.recycler.sources) CHECK(!s.level || s.sand + s.mud == 0);
}

// Water at the original ground gets nothing. Over a worn bed, feeding starts at the spring. Slow water gets nothing, and
// no water gets more than its current and eddies hold up.
void nearestFirst() {
    Rivers w(200, 1);
    w.spring(0, 4);
    w.feeding = false;
    w.each([&](int i, int) { w.f[K][i] = 0; });
    w.start();
    w.run(600);
    w.recycler.add(w, w.recycler.sources[0].cell, 5, 15);
    w.recycler.feed(w, w.p);
    CHECK(w.recycler.returned == 0 && std::abs(w.recycler.waiting() - 20) < 1e-9);
    for (float& z : w.recycler.original) z += fullLoad;
    w.recycler.feed(w, w.p);
    CHECK(std::abs(w.recycler.returned - 20) < 1e-3 && w.recycler.waiting() < 1e-3);
    CHECK(std::abs(w.load(S, 0) - 5) < 1e-3 && std::abs(w.load(M, 0) - 15) < 1e-3);
    int last = 0;
    w.each([&](int i, int) {
        const float load = w.f[S][i] + w.f[M][i];
        if (load > 0) last = std::max(last, i / w.stride - 1);
        CHECK(load <= 0 || (w.f[TAU][i] > 1 && load <= capacity(w, w.p, i) * w.f[H][i] + 1e-4f));
    });
    std::printf("  20 m3 loads the first %d m of the river\n", last - 7);
    CHECK(last > 4 && last < 100);
    w.recycler.add(w, w.recycler.sources[0].cell, 25000, 75000);
    w.recycler.feed(w, w.p);
    double held = 0, most = 0;
    w.each([&](int i, int) {
        held += w.f[S][i] + w.f[M][i];
        if (w.f[H][i] > .02f) most += capacity(w, w.p, i) * w.f[H][i];
        const float load = w.f[S][i] + w.f[M][i];
        CHECK(load <= 0 || (w.f[TAU][i] > 1 && load <= capacity(w, w.p, i) * w.f[H][i] + 1e-4f));
    });
    std::printf("  a full river holds %.0f m3 of the %.0f m3 that it can carry\n", held, most);
    CHECK(held > .8 * most && held < most + 1e-2);
}

// Erosion stops at a high speed. The soil that the river takes away then waits for the springs too.
void stopping() {
    Rivers w(120, 1);
    w.lending = false;
    w.spring(0, 4);
    w.start();
    w.run(300);
    const double before = w.recycler.waiting();
    drop(w, w.p);
    w.recycler.collect(w, true);
    std::printf("  soil held for the spring before the stop %.0f m3, and after it %.0f\n", before, w.recycler.waiting());
    CHECK(w.recycler.waiting() > before + 1 && w.load(S, 0) + w.load(M, 0) == 0);
    CHECK(std::abs(w.recycler.waiting() - (w.exportedSoil() - w.recycler.returned)) < .01);
    CHECK(std::abs(w.error()) < .5);
}
// At a high speed, the water needs far more soil than a real river to fill it. Lend it that soil, so that the bed keeps
// its height, and take back every bit when erosion slows down or stops.
void borrowed() {
    Rivers paid(200, 1), lent(200, 1);
    paid.lending = false;
    const auto wear = [](Rivers* w) { w->spring(0, 4), w->start(), w->run(900); };
    {
        std::jthread other(wear, &paid);
        wear(&lent);
    }
    const auto water = [](const Rivers& w) { return w.load(S, 0) + w.load(M, 0); };
    const double real = realCarry / lent.p.cmax, owed = lent.loan.total(), full = water(lent);
    std::printf("  at speed 10,000, the ground lost %.0f m3 with a loan of %.0f and %.0f m3 without one\n", lent.lost(), owed, paid.lost());
    CHECK(lent.lost() < .9 * paid.lost() && water(paid) > .2 * paid.lost());
    CHECK(std::abs(owed - (1 - real) * full) < .05 * full);
    CHECK(std::abs(lent.error()) < .5 && std::abs(paid.error()) < .5);
    // Slow down. The water drops most of its load, and none of it was real.
    const double ground = lent.lost();
    lent.p = defaults(20);
    lent.each([&](int i, int) { lent.f[K][i] /= 500; });
    lent.run(600);
    std::printf("  after 10 minutes at speed 20, it lost %.0f m3 and owes %.2f\n", lent.lost(), lent.loan.total());
    CHECK(lent.loan.total() < .05 * owed && std::abs(lent.lost() - ground) < .1 * owed);
    CHECK(shape(lent).highest < .5 && std::abs(lent.error()) < .5);
}

// Stop at a high speed. Only real soil settles, and nothing is left on loan.
void stopLending() {
    Rivers w(120, 1);
    w.spring(0, 4);
    w.start();
    w.run(300);
    const double load = w.load(S, 0) + w.load(M, 0), owed = w.loan.total();
    w.loan.forgive(w, w.recycler);
    const double left = w.load(S, 0) + w.load(M, 0);
    std::printf("  at a stop, the water holds %.0f m3, and %.0f of it is real\n", load, left);
    CHECK(owed > .9 * load && left < .1 * load && std::abs(w.loan.total()) < .01 && std::abs(w.error()) < .5);
    drop(w, w.p);
    w.recycler.collect(w, true);
    CHECK(w.load(S, 0) + w.load(M, 0) == 0 && std::abs(w.error()) < .5);
}

// At speed 200 or less, the loan changes nothing.
void slow() {
    Rivers with(80, 1), without(80, 1);
    without.lending = false;
    for (Rivers* w : {&with, &without}) {
        w->p = defaults(200);
        w->each([&](int i, int) { w->f[K][i] /= 50; });
        w->spring(0, 4), w->start(), w->run(300);
    }
    CHECK(with.loan.total() == 0 && with.lost() > 1);
    for (int k : {Z, ACC, S, M, DEP}) CHECK(!std::memcmp(with.f[k], without.f[k], with.size() * 4));
}

// A large river that fills up doesn't change a small one beside it.
void separateLoans() {
    Rivers alone(120, 2), both(120, 2);
    for (Rivers* w : {&alone, &both}) {
        w->spring(0, 1), w->start(), w->run(600);
        if (w == &both) w->spring(1, 8), w->recycler.connect(*w);
        w->run(120);
    }
    const auto ground = [](const Rivers& w) {
        double sum = 0;
        w.each([&](int i, int river) { sum += river ? 0 : double(w.original[i]) - w.f[Z][i] - w.f[ACC][i]; });
        return sum;
    };
    std::printf("  a small river lost %.1f m3 alone, and %.1f beside a large one that fills up\n", ground(alone), ground(both));
    CHECK(ground(alone) > 10 && std::abs(ground(both) - ground(alone)) < .05 * ground(alone));
    CHECK(both.load(S, 1) + both.load(M, 1) > 100 && std::abs(both.error()) < .5);
}
}  // namespace

int main() {
    {
        std::vector<std::jthread> crew;
        for (auto check : {steady, builtUp, carving, ownRiver, confluence, levelSpring, nearestFirst, stopping, borrowed, stopLending,
                           slow, separateLoans})
            crew.emplace_back(check);
    }
    std::puts(failures ? "recycle: FAILED" : "recycle: passed");
    return failures != 0;
}
