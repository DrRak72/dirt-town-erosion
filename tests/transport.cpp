// Small, deterministic water and sediment budgets. No loader or live terrain required.
#include "../src/physics.h"
#include "../src/transfer.h"
#include <cstdio>
#include <cstdlib>

using namespace erosion;

namespace {
int failures{};
#define CHECK(x) do { if (!(x)) { ++failures; std::printf("%s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

struct Channel : World {
    Channel(int n = 16) : World(n, n) {
        for (int y = 0; y < rows; ++y)
            for (int x = 0; x < cols; ++x)
                f[Z][at(y, x)] = 10;
    }
    void start() { prime(); refresh(*this, false); }
    double soil() const {
        double total = 0;
        for (int y = 0; y < rows; ++y)
            for (int x = 0; x < cols; ++x) {
                const int i = at(y, x);
                total += double(f[ACC][i]) + f[S][i] + f[M][i] + f[OUT_][i];
            }
        return total;
    }
    void bed(const Params& p) {
        std::vector<std::pair<float, int>> work;
        plan(*this, p);
        soften(*this, p);
        settle(*this, p, work);
    }
};

void uniformFlow() {
    // The same reach at five bearings. Manning drag depends on total speed.
    // A stream on a constant slope should maintain its initial normal depth.
    const Params p = defaults();
    const float h = .5f, slope = .002f;
    const float speed = std::pow(h, 2.f / 3) * std::sqrt(slope / p.n2);
    for (float angle : {0.f, 22.5f, 45.f, 90.f, 135.f}) {
        Channel w(112);
        const float a = angle * .01745329252f, u = std::cos(a), v = std::sin(a);
        for (int y = 0; y < w.rows; ++y)
            for (int x = 0; x < w.cols; ++x) {
                const int i = w.at(y, x);
                w.f[H][i] = h;
                w.f[Z][i] -= slope * (x * u + y * v);
                w.f[Q][i] = speed * h * u;
                w.f[R][i] = speed * h * v;
                w.f[TAU][i] = density * gravity * h * slope;
            }
        w.prime();
        for (int k = 0; k < 8; k += p.tick) advance(w, p, false);
        const int i = w.at(56, 56);
        const float measured = std::hypot(w.f[Q][i], w.f[R][i]) / w.f[H][i];
        std::printf("  %g degrees, speed %.5f of %.5f m/s, shear %.3f Pa\n", angle, measured, speed, w.f[TE][i]);
        CHECK(std::abs(w.f[H][i] - h) < .0001f);
        CHECK(std::abs(measured - speed) < .001f);
        CHECK(std::abs(w.f[TE][i] - density * gravity * h * slope) < .02f);
    }
}

// A thin stream down a steep slope, where each step in the bed is taller
// than the water is deep. It must still run at Manning's normal depth.
// Capping its pull at that depth left it too deep, with too little force.
void steepStream() {
    Params p = defaults();
    const float discharge = .1f, n = std::sqrt(p.n2);
    for (float dx : {1.f, .25f})
        for (float slope : {.05f, .2f, .5f})
            for (int way = 0; way < 4; ++way) {
                p.dx = dx;
                const int length = int(48 / dx) / 8 * 8;
                const bool across = way & 1, back = way & 2;
                const float normal = std::pow(n * discharge / std::sqrt(slope), .6f), force = density * gravity * normal * slope;
                World w(across ? length : 8, across ? 8 : length);
                for (int y = 0; y < w.rows; ++y)
                    for (int x = 0; x < w.cols; ++x) {
                        const int i = w.at(y, x), along = across ? y : x, k = back ? length - 1 - along : along;
                        w.f[Z][i] = 100 - slope * dx * k;
                        w.f[H][i] = normal;
                        if (along + 1 < length) w.f[across ? R : Q][i] = back ? -discharge : discharge;
                        if (!k) w.f[SRC][i] = discharge / dx;
                        if (k == length - 1) w.f[EDGE][i] = slope;
                    }
                w.mark();
                w.prime();
                refresh(w, false);
                for (int t = 0; t < 60; t += p.tick) advance(w, p, false);
                const int middle = across ? w.at(length / 2, 4) : w.at(4, length / 2);
                const float depth = w.f[H][middle] / normal, tau = w.f[TAU][middle] / force;
                if (!way) std::printf("  steep stream %.2f m cells, slope %.2f, %.3f of the exact depth, %.3f of the exact force\n", dx, slope, depth, tau);
                CHECK(std::abs(depth - 1) < .02f && std::abs(tau - 1) < .03f);
            }
}

void fastFlow() {
    // Bed force follows the square of the speed, with no ceiling short of the
    // bound on turbulence. Clay that holds 16 Pa must feel a 3 m/s current.
    Params p = defaults();
    p.tick = 10;
    const auto force = [&](float speed) {
        Channel w;
        const int i = w.at(8, 8);
        w.f[H][i] = 1;
        w.start();
        w.f[Q][i] = w.f[Q][i - 1] = speed;
        stress(w, p);
        turbulence(w, p);
        return w.f[TE][i];
    };
    CHECK(std::abs(force(1) - 8.829f) < .01f);
    CHECK(std::abs(force(3) - 79.46f) < .1f);
}

void rotatingPlume() {
    // The same sediment pulse travels down a plane for 12 seconds.
    // Rotating the stream shouldn't double the width of the plume.
    const Params p = defaults();
    const float h = .5f, slope = p.n2 / std::pow(h, 4.f / 3);
    const float stress = density * gravity * h * slope;
    const float diffusion = .5f * h * std::sqrt(stress / density);
    for (float angle : {0.f, 5.f, 11.25f, 22.5f, 30.f, 45.f, 67.5f, 112.5f, 135.f, 202.5f, 225.f, 292.5f, 315.f}) {
        Channel w(136);
        const float a = angle * .01745329252f, u = std::cos(a), v = std::sin(a);
        double initial = 0, variance = 0;
        for (int y = 0; y < w.rows; ++y)
            for (int x = 0; x < w.cols; ++x) {
                const int i = w.at(y, x), dx = x - 68, dy = y - 68;
                w.f[Z][i] = -slope * (dx * u + dy * v);
                w.f[H][i] = h;
                w.f[Q][i] = h * u;
                w.f[R][i] = h * v;
                w.f[TAU][i] = w.f[TE][i] = stress;
                const float load = .001f * std::exp(-(dx * dx + dy * dy) / 8.f);
                w.f[S][i] = w.f[M][i] = load;
                initial += load;
                variance += load * (dx * v - dy * u) * (dx * v - dy * u);
            }
        w.prime();
        for (int t = 0; t < 12; t += p.tick) {
            advance(w, p, false);
            mixSuspended(w, p);
        }
        for (int field : {S, M}) {
            double mass = 0, along = 0, lateral = 0, width = 0;
            for (int y = 0; y < w.rows; ++y)
                for (int x = 0; x < w.cols; ++x) {
                    const double load = w.f[field][w.at(y, x)];
                    const float dx = x - 68.f, dy = y - 68.f, cross = dx * v - dy * u;
                    CHECK(load >= 0 && load <= .00101);
                    mass += load;
                    along += load * (dx * u + dy * v);
                    lateral += load * cross;
                    width += load * cross * cross;
                }
            const double measured = std::sqrt(width / mass);
            const double expected = std::sqrt(variance / initial + 24 * diffusion);
            std::printf("  plume %g degrees, %s, spread %.3f m, expected %.3f m\n",
                        angle, field == S ? "sand" : "mud", measured, expected);
            CHECK(std::abs(mass - initial) < 1e-6);
            CHECK(std::abs(along / mass - 12) < .002 && std::abs(lateral / mass) < .002);
            CHECK(std::abs(measured - expected) < .01);
        }
    }
}

void sharpPlume() {
    // A patch with sharp edges crosses clear water between the grid
    // directions. Narrowing the plume can't make any cell muddier than
    // the patch or take more soil from a cell than it holds.
    const Params p = defaults();
    const float h = .5f, slope = p.n2 / std::pow(h, 4.f / 3), stress = density * gravity * h * slope;
    for (float angle : {11.25f, 22.5f, 67.5f, 202.5f}) {
        Channel w(136);
        const float a = angle * .01745329252f, u = std::cos(a), v = std::sin(a);
        double initial = 0;
        for (int y = 0; y < w.rows; ++y)
            for (int x = 0; x < w.cols; ++x) {
                const int i = w.at(y, x), dx = x - 68, dy = y - 68;
                w.f[Z][i] = -slope * (dx * u + dy * v);
                w.f[H][i] = h;
                w.f[Q][i] = h * u;
                w.f[R][i] = h * v;
                w.f[TAU][i] = w.f[TE][i] = stress;
                w.f[S][i] = w.f[M][i] = std::abs(dx) < 5 && std::abs(dy) < 5 ? .001f : 0.f;
                initial += w.f[M][i];
            }
        w.prime();
        for (int t = 0; t < 12; t += p.tick) advance(w, p, false);
        for (int field : {S, M}) {
            double mass = 0;
            float low = 1, high = 0;
            for (int y = 0; y < w.rows; ++y)
                for (int x = 0; x < w.cols; ++x) {
                    const float load = w.f[field][w.at(y, x)];
                    mass += load;
                    low = std::min(low, load);
                    high = std::max(high, load);
                }
            std::printf("  sharp plume %g degrees, %s, %.6f to %.6f m\n", angle, field == S ? "sand" : "mud", low, high);
            CHECK(low >= 0 && high <= .0010001f);
            CHECK(std::abs(mass - initial) < 1e-6);
        }
    }
}

void dryFront() {
    // One meter of water breaks onto a dry bed of ordinary roughness.
    // A separate second-order HLL solver puts the 2 cm contour 38.3 m out
    // after 16 seconds, on both 2.5 cm and 5 cm cells. The ideal front
    // without friction would be at 79 m, so it can't judge this one.
    Params p = defaults();
    for (float dx : {1.f, .25f}) {
        p.dx = dx;
        const int left = int(64 / dx);
        World w(8, int(128 / dx));
        for (int y = 0; y < w.rows; ++y)
            for (int x = 0; x < w.cols; ++x) {
                w.f[Z][w.at(y, x)] = 0;
                w.f[H][w.at(y, x)] = x < left ? 1.f : 0.f;
            }
        w.prime();
        refresh(w, false);
        for (int t = 0; t < 16; t += p.tick) advance(w, p, false);
        float front = 0;
        for (int x = left; x < w.cols; ++x)
            if (w.f[H][w.at(4, x)] > .02f) front = (x + 1 - left) * dx;
        std::printf("  dry front %.2f m cells, %.2f m, reference 38.3 m\n", dx, front);
        CHECK(std::abs(front - 38.3f) < 1.5f * dx + .5f);
    }
}

void sorting() {
    // One meter of water on a uniform slope. Release sand and fine sediment
    // together and measure how far each class travels before bed exchange.
    // The expected sand speeds use the van Rijn-Wu and Greimann equations
    // for 0.25 mm grains. Only the grains' share of the force rolls them,
    // (0.01255 / 0.03)^1.5 of it on this rough bed, so a weak current leaves
    // them in place. A strong one suspends the entire pulse.
    const Params p = defaults();
    for (auto [stress, grains] : {std::pair{.5f, 0.f}, {1.f, .09919f}, {2.f, .22702f}, {8.f, .95190f}}) {
        const float slope = stress / (gravity * density);
        const float speed = std::sqrt(slope / p.n2);
        for (int sign : {1, -1}) {
            Channel w(112);
            for (int y = 0; y < w.rows; ++y)
                for (int x = 0; x < w.cols; ++x) {
                    const int i = w.at(y, x);
                    w.f[Z][i] = (56 - x) * sign * slope;
                    w.f[H][i] = 1;
                    w.f[Q][i] = sign * speed;
                    w.f[TE][i] = w.f[TAU][i] = stress;
                    if (x == 56) w.f[S][i] = w.f[M][i] = .001f;
                }
            w.prime();
            for (int t = 0; t < 6; t += p.tick) advance(w, p, false);
            for (int field : {S, M}) {
                double first = 0, mass = 0;
                for (int x = 0; x < w.cols; ++x) {
                    const float load = w.f[field][w.at(56, x)];
                    first += (x - 56) * load;
                    mass += load;
                    CHECK(load >= 0);
                }
                const double expected = sign * (field == S ? grains : speed);
                std::printf("  %g Pa, %s %.5f of %.5f m/s\n", stress, field == S ? "sand" : "mud", first / mass / 6, expected);
                CHECK(std::abs(mass - .001) < 1e-8);
                CHECK(std::abs(first / mass / 6 - expected) < .001);
            }
        }
    }
}

void movingCurrent() {
    // A frictionless uniform stream advects a transverse velocity pulse
    // without changing water depth or the integral of the pulse.
    Params p = defaults();
    p.n2 = 0;
    for (float speed : {-2.f, 2.f}) {
        Channel w(160);
        double initial = 0;
        for (int x = 0; x < w.cols; ++x) {
            const float r = (x - 80.f) / 6;
            const float pulse = .5f * std::exp(-r * r);
            initial += pulse;
            for (int y = 0; y < w.rows; ++y) {
                const int i = w.at(y, x);
                w.f[H][i] = 1, w.f[Q][i] = speed, w.f[R][i] = pulse;
            }
        }
        w.prime();
        for (int t = 0; t < 6; t += p.tick) advance(w, p, false);
        double mass = 0, first = 0;
        for (int x = 40; x < 120; ++x) {
            const int i = w.at(80, x);
            mass += w.f[R][i];
            first += (x - 80) * w.f[R][i];
            CHECK(std::abs(w.f[H][i] - 1) < .001f);
        }
        std::printf("  pulse traveled %.4f m, expected %.4f m\n", first / mass, speed * 6);
        CHECK(std::abs(mass - initial) < .0001);
        CHECK(std::abs(first / mass - speed * 6) < .01);
    }
}

void weir() {
    // A raised sill blocks a previous current. The upper pool can spill
    // over it, but the old discharge must not pump water back up the step.
    for (int side : {-1, 1}) {
        Channel w;
        const int i = w.at(6, 6), j = i + side;
        w.f[Z][j] += 3;
        w.f[H][i] = .25f, w.f[H][j] = .15f;
        w.f[Q][std::min(i, j)] = side * .5f;
        w.start();
        const Params p = defaults();
        layer(w, p);
        flow(w, p, .01f, false);
        CHECK(w.f[Q][std::min(i, j)] * side <= 0);
    }
}

void gravelBar() {
    // Sediment can settle next to a scouring channel. Smoothing a cut
    // into that deposit must preserve the gravel floor under it.
    for (int dx : {-1, 1}) for (bool fromNeighbor : {false, true}) {
        Channel w;
        const int bar = w.at(7, 7), stream = bar + dx;
        for (int i : {bar, stream}) {
            w.f[H][i] = 1;
            w.f[TE][i] = 10;
            w.f[K][i] = .01f;
            w.f[TC][i] = 3;
        }
        w.f[ZMIN][bar] = w.f[Z][bar];
        const int source = fromNeighbor ? bar - w.stride : bar;
        w.f[H][source] = 1;
        const float fill = fromNeighbor ? .20f : .04f;
        w.f[DZ][source] = w.f[DDEP][source] = w.f[DDS][source] = fill;
        w.f[DZ][stream] = -.04f;
        w.start();
        soften(w, defaults());
        const float floor = w.f[Z][bar] + w.f[DZ][bar] - w.f[DDEP][bar];
        CHECK(floor >= w.f[ZMIN][bar] - 1e-6f);
        const int neighbor = bar - w.stride;
        CHECK(std::abs(w.f[DZ][bar] + w.f[DZ][stream] + w.f[DZ][neighbor] - fill + .04f) < 1e-6f);
        CHECK(std::abs(w.f[DDS][bar] + w.f[DDS][stream] + w.f[DDS][neighbor] - fill) < 1e-6f);
    }
}

void shoal() {
    // Deep water depositing sand surrounds a submerged rock that has
    // only 4 cm of water over it. A smoothing pass can't bury the rock
    // under the average deposit in the deep channel.
    Channel w;
    const int i = w.at(7, 7);
    for (int y = 6; y <= 8; ++y)
        for (int x = 6; x <= 8; ++x) {
            const int j = w.at(y, x);
            w.f[H][j] = j == i ? .04f : 1;
            w.f[Z][j] = 10;
            if (j != i) w.f[DZ][j] = w.f[DDEP][j] = w.f[DDS][j] = .4f;
        }
    w.f[ACC][i] = .01f;
    w.start();
    soften(w, defaults());
    std::printf("  shoal under 40 mm of water got %.2f mm\n", 1000 * w.f[DZ][i]);
    CHECK(w.f[DZ][i] > 0 && w.f[ACC][i] + w.f[DZ][i] <= .02001f);
    for (int f : {DZ, DDEP, DDS}) {
        double sum = 0;
        for (size_t j = 0; j < w.size(); ++j) sum += w.f[f][j];
        CHECK(std::abs(sum - 3.2) < 1e-6);
    }
}

void films() {
    // The last trickle returns its soil to the stream, even across a block boundary.
    for (int x : {6, 7, 8}) {
        Channel w;
        const int i = w.at(5, x), j = i + (x == 8 ? -1 : 1);
        w.f[H][i] = .003f, w.f[S][i] = .01f, w.f[M][i] = .02f;
        w.f[H][j] = .2f;
        w.start();
        const double before = w.soil();
        w.bed(defaults());
        std::printf("  film at %d, returned %.6f of %.6f m3\n", x, w.soil(), before);
        CHECK(std::abs(w.soil() - before) < 1e-7);
        CHECK(std::abs(w.f[M][j] - .02f) < 1e-7 && std::abs(w.f[S][j] - .01f) < 1e-7);
    }
}

void recedingFilm() {
    // The game has drained this reach. A remnant in the flow model cannot
    // build a mound. Keep the grains available when the current returns.
    Channel w;
    const int i = w.at(7, 7);
    w.f[H][i] = .001f, w.f[M][i] = .02f;
    w.start();
    refresh(w, true);
    w.bed(defaults());
    CHECK(!w.f[ACC][i] && w.f[M][i] == .02f);
    w.f[H][i + 1] = w.f[SEEN][i + 1] = .1f;
    refresh(w, true);
    w.bed(defaults());
    CHECK(!w.f[M][i] && w.f[M][i + 1] == .02f);
    CHECK(std::abs(w.soil() - .02) < 1e-7);
}

void splitFilm() {
    // Two equal channels meet a drying shoal. A deeper pool sits on a high ledge.
    Channel w;
    const int i = w.at(7, 7), ledge = i + w.stride;
    w.f[H][i] = .005f, w.f[S][i] = .002f, w.f[M][i] = .001f;
    w.f[H][i - 1] = w.f[H][i + 1] = .08f;
    w.f[Z][ledge] = 11, w.f[H][ledge] = 1;
    w.start();
    w.bed(defaults());
    CHECK(!w.f[S][ledge] && !w.f[M][ledge]);
    for (int j : {i - 1, i + 1}) {
        CHECK(std::abs(w.f[S][j] - .001f) < 1e-7f);
        CHECK(std::abs(w.f[M][j] - .0005f) < 1e-7f);
    }
    CHECK(std::abs(w.soil() - .003) < 1e-6);
}

void wetToe() {
    // A taller dry cliff leaves the submerged face and hydraulic attack unchanged.
    Channel w;
    const int i = w.at(7, 7), j = i + 1;
    w.f[H][j] = .20f, w.f[TE][j] = w.f[TAU][j] = 10;
    w.f[K][i] = .0001f, w.f[TC][i] = 2;
    const Params p = defaults();
    w.f[Z][i] = 10.5f;
    const float low = bankDemand(w, p, i, j);
    w.f[Z][i] = 15;
    const float tall = bankDemand(w, p, i, j);
    CHECK(low > 0 && std::abs(low - tall) < 1e-7);
    w.f[H][j] = .4f;
    CHECK(std::abs(bankDemand(w, p, i, j) - 2 * low) < 1e-7);
}

void settling() {
    // Ordinary dirt releases one part sand to three parts mud. The first deposit
    // in a 1 m pool can be mostly sand while the remaining load is mostly mud.
    {
        Channel w;
        const int i = w.at(7, 7);
        w.f[H][i] = 1;
        w.f[S][i] = .01f;
        w.f[M][i] = .03f;
        w.start();
        const Params p = defaults();
        w.bed(p);
        const float sand = w.f[DEPS][i], mud = w.f[DEP][i] - sand;
        CHECK(std::abs(sand - .01f * -std::expm1(-p.ws * p.tick)) < 1e-7f);
        CHECK(std::abs(mud - .03f * -std::expm1(-mudSettle * p.tick)) < 1e-7f);
        CHECK(std::abs(sand + w.f[S][i] - .01f) < 1e-7f && std::abs(mud + w.f[M][i] - .03f) < 1e-7f);
        std::printf("  25%% sand in suspension, %.1f%% sand in the first deposit\n", 100 * sand / (sand + mud));
        drop(w, p, false);
        CHECK(std::abs(w.f[DEPS][i] - .01f) < 1e-7f && std::abs(w.f[DEP][i] - .04f) < 1e-7f);
    }
    // A well-mixed pool loses mass at fall velocity times concentration. Over one settling
    // time, 1/e of each class stays suspended. Halving the time step gives the same answer.
    for (int tick : {1, 2}) {
        Channel w;
        const int s = w.at(3, 3), m = w.at(8, 8);
        w.f[H][s] = .12f, w.f[S][s] = .003f;
        w.f[H][m] = .10f, w.f[M][m] = .003f;
        Params p = defaults();
        p.tick = tick;
        w.start();
        for (int t = 0; t < 100; t += tick) {
            w.bed(p);
            if (t + tick == 4) {
                std::printf("  sand after 4 s, tick %d, %.5f suspended\n", tick, w.f[S][s] / .003f);
                CHECK(std::abs(w.f[S][s] / .003f - std::exp(-1.f)) < .001f);
            }
        }
        std::printf("  mud after 100 s, tick %d, %.5f suspended\n", tick, w.f[M][m] / .003f);
        CHECK(std::abs(w.f[M][m] / .003f - std::exp(-1.f)) < .001f);
        CHECK(std::abs(w.soil() - .006) < 1e-6);
    }
}

void raisedBed() {
    // Live water depth already accounts for the raised bed.
    Channel w;
    int i = w.at(7, 7);
    w.f[H][i] = .10f, w.f[S][i] = .003f;
    w.f[DEP][i] = .20f;
    w.start();
    w.bed(defaults());
    CHECK(w.f[S][i] < .002f && w.f[DEP][i] > .201f);
    CHECK(std::abs(w.soil() - .003) < 1e-6);
}

void shallowScour() {
    // The fast setting multiplies the load grains represent. It must still
    // give the water a chance to respond before carving a deep channel.
    for (float h : {.15f, .4f, 1.2f}) {
        Channel w;
        const int i = w.at(6, 6);
        w.f[H][i] = h, w.f[TE][i] = w.f[TAU][i] = 20;
        w.f[K][i] = .155f, w.f[TC][i] = 2.1f, w.f[SAND][i] = .9f;
        w.start();
        w.bed(defaults(10000));
        std::printf("  %.2f m stream: initial scour %.3f m\n", h, -w.f[ACC][i]);
        CHECK(std::abs(-w.f[ACC][i] - .05f * h) < 1e-6f);
        CHECK(std::abs(w.soil()) < 1e-6);
    }
}

void urgentChange() {
    // A 30 cm step at a block edge needs attention before a broad 2 cm film.
    Channel w;
    const int urgent = w.at(8, 0);
    for (int y = 0; y < 8; ++y)
        for (int x = 0; x < 8; ++x) w.f[ACC][w.at(y, x)] = .021f;
    w.f[H][urgent] = 2;
    w.f[ACC][urgent] = -.30f;
    w.start();
    std::vector<std::pair<float, int>> jobs;
    settle(w, defaults(), jobs);
    CHECK(jobs.size() == 2 && jobs.front().second == urgent);
    w.f[SHUT][urgent] = 1;
    settle(w, defaults(), jobs);
    CHECK(jobs.size() == 1 && jobs.front().second == w.at(0, 0));
}

void delayedScour() {
    // One 8 m block reached the game. Its neighbor still waits. Both have
    // the same scoured bed and current, so both should surrender the same soil.
    Channel w(32);
    const auto p = defaults(10000);
    for (int y = 0; y < w.rows; ++y)
        for (int x = 0; x < w.cols; ++x) {
            const int i = w.at(y, x);
            w.f[H][i] = 3, w.f[K][i] = .05f;
            w.f[TE][i] = w.f[TAU][i] = 18, w.f[TC][i] = 3.3f;
            if ((x / 8 + y / 8) % 2) w.f[ACC][i] = -.3f;
            else w.f[Z][i] -= .3f, w.f[MOVED][i] = -.3f;
        }
    w.start();
    w.bed(p);
    const float a = w.World::bed(w.at(10, 12)), b = w.World::bed(w.at(10, 20));
    std::printf("  delayed cut edge %.4f m\n", std::abs(b - a));
    CHECK(a < 9.69f && std::abs(a - b) < 1e-5f);
}

void delayedBed() {
    // A uniform bed change reaches the game in 8 m blocks. A partial reply must
    // not put a temporary dam in the middle of a calm, level lake.
    for (float amount : {-.45f, .45f}) {
        Channel w(32);
        for (int y = 0; y < w.rows; ++y) {
            for (int x = 0; x < w.cols; ++x) {
                const int i = w.at(y, x);
                w.f[H][i] = w.f[SEEN][i] = .6f;
                if ((x / 8 + y / 8) % 2) w.f[ACC][i] = amount;
                else w.f[Z][i] += amount, w.f[MOVED][i] = amount;
            }
        }
        w.start();
        advance(w, defaults(), true);
        float ripple = 0, attack = 0;
        for (int y = 0; y < w.rows; ++y)
            for (int x = 0; x < w.cols; ++x) {
                const int i = w.at(y, x);
                ripple = std::max(ripple, std::abs(w.f[H][i] - .6f));
                attack = std::max(attack, w.f[TE][i]);
            }
        std::printf("  waiting for %.2f m, artificial ripple %.5f m, stress %.3f Pa\n", amount, ripple, attack);
        CHECK(ripple < .0001f && attack < .001f);
    }
}

void observedLevel() {
    // A lake has already leveled over the old and new parts of the real bed.
    // Its depth changes across the block boundary, but the surface does not.
    Channel w(32);
    for (int y = 0; y < w.rows; ++y)
        for (int x = 0; x < w.cols; ++x) {
            const int i = w.at(y, x);
            w.f[H][i] = 1;
            if ((x / 8 + y / 8) % 2) w.f[ACC][i] = -.3f;
            else w.f[Z][i] -= .3f, w.f[MOVED][i] = -.3f;
            w.observe(i, {10.7f - w.f[Z][i], w.f[Z][i]});
        }
    w.start();
    for (int step = 0; step < 5; ++step) advance(w, defaults(), true);
    float ripple = 0, stress = 0;
    for (int y = 0; y < w.rows; ++y)
        for (int x = 0; x < w.cols; ++x) {
            const int i = w.at(y, x);
            ripple = std::max(ripple, std::abs(w.f[H][i] - 1));
            stress = std::max(stress, w.f[TE][i]);
        }
    std::printf("  level survey ripple %.6f m, shear %.5f Pa\n", ripple, stress);
    CHECK(ripple < .0001f && stress < .001f);
    const int i = w.at(5, 10);
    CHECK(std::abs(w.f[SEEN][i] - .7f) < 1e-5f && std::abs(contactDepth(w, i) - 1) < 1e-5f);
    w.observe(i, {.01f, 10});
    CHECK(contactDepth(w, i) <= .01f);
    w.observe(i, {.1f});
    CHECK(contactDepth(w, i) <= .1f);
    w.observe(i, {0});
    CHECK(!contactDepth(w, i));
}

void front() {
    // A dam break can travel farther than the halo of one block in two seconds.
    double reach[4]{};
    for (int axis = 0; axis < 4; ++axis) {
        Channel w(64);
        for (int k = 0; k < w.rows; ++k)
            for (int j = 0; j < w.cols; ++j) {
                const int d = (axis & 1) ? 63 - j : j;
                const int i = axis < 2 ? w.at(k, d) : w.at(d, k);
                w.f[Z][i] = 40 - j * .5f + (k != 24 ? 10 : 0);
                if (k == 24 && j < 16) w.f[H][i] = 4, w.f[S][i] = .04f, w.f[M][i] = .02f;
            }
        w.start();
        const double before = w.soil();
        advance(w, defaults(), false);
        double water = 0;
        for (size_t k = 0; k < w.size(); ++k) water += w.f[H][k];
        for (int j = 24; j < w.cols; ++j) {
            const int d = (axis & 1) ? 63 - j : j;
            reach[axis] += w.f[H][axis < 2 ? w.at(24, d) : w.at(d, 24)];
        }
        std::printf("  flow direction %d, water %.6f/64, soil %.6f/%.6f, downstream %.6f\n", axis, water, w.soil(), before, reach[axis]);
        CHECK(std::abs(water - 64) < .0002 && std::abs(w.soil() - before) < 2e-6);
        CHECK(reach[axis] > 10 && std::abs(reach[axis] - reach[0]) < .001);
    }
}

void rejected() {
    // A cut loses 12 cm of its original 20 cm allowance when the game exposes gravel.
    // The forecast sand and mud have already entered the next flow cell.
    Channel w;
    const int i = w.at(7, 7), j = i + 1, far = w.at(5, 14);
    w.f[ACC][i] = -.20f;
    w.f[S][j] = .06f, w.f[M][j] = .14f;
    w.f[M][far] = .02f;
    const double before = w.soil();
    SedimentBudget budget;
    budget.limit(w, i, .08f);
    budget.reconcile(w);
    CHECK(std::abs(w.soil() - before) < 1e-6);
    CHECK(w.f[ACC][i] == -.08f && w.f[M][far] == .02f);
    CHECK(std::abs(w.f[S][j] - .024f) < 1e-6 && std::abs(w.f[M][j] - .056f) < 1e-6);
    // A late reply can arrive after the water has moved on or drained.
    w.f[M][far] += w.f[M][j] + w.f[S][j];
    w.f[S][j] = w.f[M][j] = 0;
    budget.limit(w, i, .03f);
    budget.reconcile(w);
    CHECK(std::abs(w.soil() - before) < 1e-6 && std::abs(w.f[M][far] - .05f) < 1e-6);
    w.f[OUT_][far] = w.f[M][far], w.f[M][far] = 0;
    budget.limit(w, i, 0);
    budget.reconcile(w);
    CHECK(std::abs(w.soil() - before) < 1e-6 && std::abs(budget.refused - .20) < 1e-6);
    CHECK(budget.owed < 1e-6);
}

void blocked() {
    Channel w;
    // The nearest place for a refused deposit is across a block boundary.
    // Don't use a dry low point, a locked cell or a wet bed uphill.
    const int i = w.at(7, 7), x = i + 1, y = i + w.stride;
    w.f[ACC][i] = w.f[DEP][i] = .15f, w.f[DEPS][i] = .06f;
    w.f[SHUT][i] = w.f[SHUT][i - 1] = 1;
    w.f[Z][i - 1 - w.stride] = 9;
    w.f[Z][i - w.stride] = 12;
    w.f[SEEN][x] = .2f, w.f[SEEN][y] = .4f;
    w.f[SEEN][i - w.stride] = w.f[SEEN][i - 1] = 1;
    const auto open = [](int) { return true; };
    redirect(w, i, open);
    CHECK(std::abs(w.f[ACC][x] - .05f) < 1e-6f && std::abs(w.f[ACC][y] - .10f) < 1e-6f);
    CHECK(std::abs(w.soil() - .15) < 1e-6 && std::abs(w.f[DEP][i]) < 1e-6f);
    CHECK(std::abs(w.f[DEPS][x] - .02f) < 1e-6f && std::abs(w.f[DEPS][y] - .04f) < 1e-6f);
    w.f[ACC][i] = w.f[DEP][i] = .25f;
    redirect(w, i, [&](int j) { return j != x; });
    CHECK(std::abs(w.f[ACC][y] - .2f) < 1e-6f && std::abs(w.f[ACC][i] - .15f) < 1e-6f);
    CHECK(std::abs(w.soil() - .4) < 1e-6);
    // One receiver fills to the local water surface before taking its share.
    w.f[SEEN][x] = 1.f;
    w.f[SEEN][y] = 1.f;
    w.f[SEEN][i] = .3f;
    w.f[Z][x] = 10.23f;
    redirect(w, i, open);
    CHECK(std::abs(w.f[ACC][x] - .07f) < 2e-6 && std::abs(w.f[ACC][y] - .30f) < 2e-6);
    CHECK(std::abs(w.f[ACC][i] - .03f) < 2e-6 && std::abs(w.soil() - .4) < 1e-6);
}

void blockedBar() {
    // A pier on a level submerged bed displaces a load. The corners of a
    // square ring are farther away than its sides. Test a small load and
    // another one that spreads beyond the first eight neighbors.
    for (float volume : {.32f, 2.1f}) {
        Channel w(24);
        const int i = w.at(12, 12), st = w.stride;
        for (int z = 0; z < w.rows; ++z)
            for (int x = 0; x < w.cols; ++x) w.f[SEEN][w.at(z, x)] = .4f;
        w.f[SHUT][i] = noFill;
        w.f[ACC][i] = w.f[DEP][i] = volume;
        w.f[DEPS][i] = .6f * volume;
        redirect(w, i, [](int) { return true; });
        const int r = volume < 1 ? 1 : 2;
        const float side = w.f[ACC][i + r], corner = w.f[ACC][i + r * (st + 1)];
        std::printf("  displaced %.2f m3, side %.5f m, corner %.5f m\n", volume, side, corner);
        CHECK(side > 1.3f * corner && side <= .20001f);
        CHECK(std::abs(side - w.f[ACC][i - r * st]) < 1e-6f);
        CHECK(std::abs(w.soil() - volume) < 1e-5 && w.f[ACC][i] < 1e-5f);
        for (int z = 0; z < w.rows; ++z)
            for (int x = 0; x < w.cols; ++x) {
                const int j = w.at(z, x);
                CHECK(std::abs(w.f[DEPS][j] - .6f * w.f[ACC][j]) < 1e-5f);
            }
    }
}

void blockedStream() {
    // Soil rejected at a bridge can keep moving. The sand and mud should
    // neither vanish nor wait on the same locked tile for a full minute.
    Channel w;
    const int bridge = w.at(6, 6), film = w.at(7, 6);
    w.f[H][bridge] = .40f;
    w.f[ACC][bridge] = .04f, w.f[DEP][bridge] = .08f, w.f[DEPS][bridge] = .06f;
    w.f[SHUT][bridge] = w.f[SHUT][film] = 1;
    w.f[H][film] = .001f, w.f[M][film] = .002f;
    w.start();
    w.bed(defaults());
    CHECK(!w.f[ACC][bridge] && !w.f[M][film]);
    CHECK(std::abs(w.f[S][bridge] - .03f) < 1e-6 && std::abs(w.f[M][bridge] - .012f) < 1e-6);
    CHECK(std::abs(w.f[DEP][bridge] - .04f) < 1e-6 && std::abs(w.f[DEPS][bridge] - .03f) < 1e-6);
    CHECK(std::abs(w.soil() - .042) < 1e-6);
}

void refusedDirection() {
    Channel w;
    const int i = w.at(8, 8);
    w.f[H][i] = 4;
    w.f[SHUT][i] = noCut;
    w.f[M][i] = 1.6f;
    w.start();
    drop(w, defaults(10000));
    CHECK(std::abs(w.planned(i) - 1.6f) < 1e-6f);
    w.f[H][i + 1] = 4;
    w.f[SHUT][i + 1] = noFill;
    w.f[ACC][i + 1] = -.2f;
    w.f[SHUT][i + 2] = lockedCell;
    w.f[ACC][i + 2] = .4f;
    w.f[SHUT][i + 3] = noCut;
    w.f[ACC][i + 3] = -.1f;
    w.f[SHUT][i + 4] = noFill;
    w.f[ACC][i + 4] = .1f;
    layer(w, defaults());
    CHECK(std::abs(w.f[ZE][i] - 11.6f) < 1e-6f);
    CHECK(std::abs(w.f[ZE][i + 1] - 9.8f) < 1e-6f);
    CHECK(!w.planned(i + 2) && !w.planned(i + 3) && !w.planned(i + 4));
    std::vector<std::pair<float, int>> score;
    settle(w, defaults(), score);
    CHECK(score.size() == 1 && std::abs(score[0].first + 1.6f) < 1e-5f);
}

void blockedChannel() {
    Channel w;
    const int i = w.at(7, 7);
    w.f[ACC][i] = w.f[DEP][i] = w.f[DEPS][i] = .08f;
    w.f[SHUT][i] = 1;
    w.f[SEEN][i + 1] = .02f;
    w.f[SEEN][i + 2] = .2f;
    w.f[SEEN][i - 2] = 2.f;  // A separate pond across a dry divide.
    w.f[H][i - 1] = .3f;     // The flow estimate still connects the former channel.
    refresh(w, true);
    redirect(w, i, [](int) { return true; });
    CHECK(std::abs(w.f[ACC][i + 1] - .01f) < 1e-6);
    CHECK(std::abs(w.f[DEPS][i + 2] - .07f) < 1e-6 && w.f[ACC][i - 2] == 0);
    CHECK(std::abs(w.soil() - .08) < 1e-6);

    // A reach of full columns can refuse mixed sediment. Pass through
    // two wet blocks to the next free column without changing the load.
    Channel river(40);
    const int origin = river.at(20, 10);
    river.f[ACC][origin] = river.f[DEP][origin] = .08f;
    river.f[DEPS][origin] = .02f;
    for (int k = 0; k <= 16; ++k) {
        river.f[SEEN][origin + k] = .2f;
        if (k < 16) river.f[SHUT][origin + k] = noFill;
    }
    redirect(river, origin, [](int) { return true; });
    CHECK(std::abs(river.f[ACC][origin + 16] - .08f) < 1e-6f);
    CHECK(std::abs(river.f[DEPS][origin + 16] - .02f) < 1e-6f);
    CHECK(std::abs(river.soil() - .08) < 1e-6);
}

void drySurvey() {
    // A player diverted the stream since the solver last reached this bed.
    Channel w;
    const int i = w.at(7, 7), j = i + 1, pool = w.at(3, 4);
    w.f[H][i] = .3f, w.f[TE][i] = w.f[TAU][i] = 12;
    w.f[K][i] = w.f[K][j] = .001f;
    w.f[TC][i] = w.f[TC][j] = 2;
    w.f[Z][j] = 11;
    w.f[H][pool] = .30f, w.f[S][pool] = .02f;
    w.prime();
    refresh(w, true);
    w.bed(defaults());
    CHECK(!w.f[ACC][i] && !w.f[ACC][j] && !w.f[ACC][pool]);
    CHECK(std::abs(w.soil() - .02) < 1e-6);
    w.f[SEEN][i] = w.f[SEEN][pool] = .15f;
    refresh(w, true);
    w.bed(defaults());
    CHECK(w.f[ACC][i] < 0 && w.f[ACC][j] < 0 && w.f[ACC][pool] > 0);
    CHECK(std::abs(w.soil() - .02) < 1e-6);
}

void fallingWater() {
    Channel w;
    const int i = w.at(5, 5);
    w.f[H][i] = 1, w.f[SEEN][i] = .1f, w.f[M][i] = 2;
    // The hydraulic estimate lags the real channel during a flood recession.
    // A fast stop can use at most half the water still present in the game.
    const double fell = drop(w, defaults(10000), true);
    CHECK(std::abs(fell - .05) < 1e-6 && std::abs(w.soil() - 2) < 1e-6);
}

void smallExports() {
    // After a flood, the same outlet still drains fine sediment at low flow.
    Channel w;
    const int i = w.at(7, 7);
    w.f[Z][i] = 8;
    w.f[LEVEL][i] = 8;
    w.f[OUT_][i] = 10000;
    w.mark();
    for (int step = 0; step < 256; ++step) {
        w.f[H][i] = .1f;
        w.f[M][i] = .00025f;
        w.prime();
        advance(w, defaults(), false);
    }
    std::printf("  exported %.4f of .064 m3 after flood\n", w.exported(i) - 10000);
    CHECK(std::abs(w.f[OUT_][i] - 10000.064) < .0005);
    CHECK(std::abs(w.exported(i) - 10000.064) < 1e-7);
}

void closedLake() {
    // A fast stop can't export sediment out of a basin with no path to an outlet.
    Channel w;
    const int i = w.at(6, 6), other = w.at(6, 10);
    for (int n = 0; n < w.rows; ++n) {
        w.f[EDGE][w.at(0, n)] = w.f[EDGE][w.at(w.rows - 1, n)] = -1;
        w.f[EDGE][w.at(n, 0)] = w.f[EDGE][w.at(n, w.cols - 1)] = -1;
    }
    for (int j : {i, i + 1, i - 1, i - w.stride, other})
        w.f[H][j] = w.f[SEEN][j] = 1;
    w.f[S][i] = .25f, w.f[M][i] = .75f;
    const double fell = drop(w, defaults(10000), true);
    CHECK(std::abs(fell - 1) < 1e-6 && !w.f[OUT_][i] && !w.f[DEP][other]);
    double sand = 0;
    for (int j : {i, i + 1, i - 1, i - w.stride}) {
        CHECK(w.f[DEP][j] <= .5f);
        sand += w.f[DEPS][j];
    }
    CHECK(std::abs(sand - .25) < 1e-6 && std::abs(w.soil() - 1) < 1e-6);
    // A full basin keeps its remaining load in the water. An actual drain
    // in that pool can then carry it away.
    w.f[M][i] = 2;
    CHECK(std::abs(drop(w, defaults(10000), true) - 1.) < 1e-5);
    CHECK(std::abs(w.f[M][i] - 1.) < 1e-5 && !w.f[OUT_][i]);
    CHECK(std::abs(w.soil() - 3.) < 1e-5);
    w.f[LEVEL][i + 1] = 11;
    drop(w, defaults(10000), true);
    CHECK(!w.f[M][i] && w.f[OUT_][i + 1] > .9f && std::abs(w.soil() - 3.) < 1e-5);
}

void isolatedPool() {
    // A lake and a river can share an open map. Only the river drains.
    Channel w;
    const int river = w.at(6, 1), pond = w.at(6, 4);
    w.f[EDGE][river - 1] = .01f;
    for (int j : {river - 1, river, river + 1, pond, pond + 1})
        w.f[H][j] = w.f[SEEN][j] = 1;
    w.f[H][pond - 1] = .25f;  // No longer submerged in the game.
    w.f[S][river] = w.f[M][pond] = 1;
    const double fell = drop(w, defaults(10000), true);
    CHECK(std::abs(fell - 1.5) < 1e-6 && std::abs(w.soil() - 2) < 1e-6);
    CHECK(w.f[DEP][pond + 1] == .5f && !w.f[DEPS][pond + 1] && !w.f[OUT_][pond]);
    CHECK(w.f[DEP][river] == .5f && !w.f[DEP][river - 1] && !w.f[DEP][river + 1]);
    CHECK(!w.f[DEP][pond - 1]);
}

void flowingRiffle() {
    // A thin riffle can go dry in the depth survey while a current is
    // still crossing it. Only a continuous current toward the exit counts.
    for (float discharge : {-.01f, 0.f, .01f}) {
        Channel w;
        const int i = w.at(6, 4);
        w.f[EDGE][i - 4] = .02f;
        for (int j = i - 4; j <= i; ++j) {
            w.f[H][j] = .1f;
            w.f[SEEN][j] = j == i - 1 ? 0.f : .1f;
            w.f[Q][j] = discharge;
        }
        w.f[M][i] = .2f;
        drop(w, defaults(10000), true);
        CHECK(std::abs(w.soil() - .2) < 1e-6 && std::abs(w.f[DEP][i] - .05f) < 1e-6);
        CHECK(discharge < 0 ? w.f[OUT_][i] > .149f : !w.f[OUT_][i] && w.f[M][i] > .149f);
    }
}

void cascadingPools() {
    // The game can show no depth under a waterfall. The current must
    // cross each fall, but it can slow down in the intervening pools.
    for (int broken : {-1, 1, 2, 5, 6}) {
        Channel w;
        const int i = w.at(6, 0);
        w.f[EDGE][i] = .02f;
        for (int k = 0; k < 9; ++k) {
            const bool fall = k == 2 || k == 6;
            w.f[Z][i + k] += .5f * k;
            w.f[H][i + k] = .2f;
            w.f[SEEN][i + k] = fall ? 0.f : .2f;
            if (k % 4 == 1 || k % 4 == 2) w.f[Q][i + k] = k == broken ? .2f : -.2f;
        }
        w.f[M][i + 8] = .4f;
        drop(w, defaults(10000), true);
        CHECK(std::abs(w.soil() - .4) < 1e-6);
        CHECK(broken == -1 ? w.exported(i + 8) > .299 : !w.exported(i + 8) && w.f[M][i + 8] > .199f);
    }
}

void recededChannel() {
    // Terrain updates can move the game's channel while the simulated current
    // still carries a load to an outlet. Isolated puddles must keep their load.
    Channel w;
    const int shore = w.at(5, 4), pool = w.at(5, 6);
    w.f[EDGE][shore - 4] = .02f;
    for (int j = shore - 4; j <= shore; ++j) w.f[H][j] = .2f;
    w.f[H][pool] = .2f;
    w.f[S][shore] = w.f[S][pool] = .2f;
    for (int j = shore - 4; j <= shore - 2; ++j) w.f[SEEN][j] = .2f;
    drop(w, defaults(10000), true);
    CHECK(!w.f[S][shore] && w.f[OUT_][shore] > .19f);
    CHECK(w.f[S][pool] > .19f && !w.f[OUT_][pool]);
    CHECK(std::abs(w.soil() - .4) < 1e-6);
}

void speedChange() {
    // Slowing down right before stopping can't turn an accelerated sediment load into a dam.
    Channel w;
    const int i = w.at(5, 5);
    w.f[H][i] = 1;
    w.start();
    w.bed(defaults(10000));
    w.f[S][i] = .5f, w.f[M][i] = 1.5f;
    const double fell = drop(w, defaults(20));
    CHECK(std::abs(fell - .5) < .0001 && std::abs(w.f[OUT_][i] - 1.5) < .0001);
    CHECK(std::abs(w.soil() - 2) < 1e-6);
}

void mixedDepths() {
    Channel w;
    constexpr int x = 7;
    const int i = w.at(7, x), j = i + 1, k = j + 1;
    w.f[Z][i] += 1;
    for (int n : {i, j, k}) {
        w.f[H][n] = w.f[SEEN][n] = n == i ? 1.f : 2.f;
        w.f[TE][n] = 500;
    }
    w.f[S][i] = .1f, w.f[S][j] = .2f, w.f[M][i] = .2f;
    w.f[SEEN][k] = 0;
    w.prime();
    refresh(w, true);
    mixSuspended(w, defaults());
    // Uniform concentration survives a step over a depth change. A mud
    // plume crosses the block edge, but a dry divide stops mixing.
    CHECK(std::abs(w.f[S][i] - .1f) < 1e-7 && std::abs(w.f[S][j] - .2f) < 1e-7);
    CHECK(w.f[M][i] > 0 && w.f[M][j] > 0 && !w.f[M][k] && !w.f[S][k]);
    CHECK(std::abs(w.soil() - .5) < 1e-6);
    w.f[Z][i] += 2;
    const float left = w.f[M][i];
    mixSuspended(w, defaults());
    CHECK(w.f[M][i] == left);
}

void transverseMixing() {
    // A narrow plume in a straight stream spreads across the current. Its
    // transverse variance grows by 2 D t while the two masses stay constant.
    for (int seconds : {1, 2}) {
        Channel w(32);
        auto p = defaults();
        p.tick = seconds;
        constexpr int center = 15;
        for (int y = 0; y < w.rows; ++y)
            for (int x = 0; x < w.cols; ++x) {
                const int i = w.at(y, x);
                w.f[H][i] = 1;
                w.f[TAU][i] = w.f[TE][i] = 4;
                w.f[R][i] = .8f;
                if (x == center) w.f[S][i] = .004f, w.f[M][i] = .008f;
            }
        w.start();
        for (int t = 0; t < 2; t += seconds) w.bed(p);
        double grains = 0, mud = 0, variance = 0, fineVariance = 0;
        for (int x = 0; x < w.cols; ++x) {
            const int i = w.at(14, x);
            grains += w.f[S][i], mud += w.f[M][i];
            variance += w.f[S][i] * (x - center) * (x - center);
            fineVariance += w.f[M][i] * (x - center) * (x - center);
            CHECK(w.f[S][i] >= 0 && w.f[M][i] >= 0);
        }
        CHECK(std::abs(grains - .004) < 1e-7 && std::abs(mud - .008) < 1e-7);
        const double expected = 2 * .5 * std::sqrt(4. / density) * 2;
        // At 4 Pa, the Rouse number for sand is 1.18585. About 76% mixes
        // with the water. The mud remains in full suspension.
        std::printf("  lateral variance after 2 s, mud %.5f m2, sand %.5f m2\n", fineVariance / mud, variance / grains);
        CHECK(std::abs(fineVariance / mud - expected) < 1e-5);
        CHECK(std::abs(variance / grains - .763713 * expected) < 1e-5);
    }
}

void bankEdges() {
    // A stream may undercut its own bank. It must not also wear down the dry slope
    // a cell farther inland or remove clay that resists the applied shear.
    Channel w;
    const int i = w.at(7, 7), bank = i + 1, hill = i + 2, clay = i - 1;
    const int mud = i - w.stride, armor = i + w.stride;
    for (int j : {i, bank, hill, clay, mud, armor}) {
        w.f[K][j] = .001f;
        w.f[TC][j] = 2;
        w.f[ZMIN][j] = 8;
        w.f[SAND][j] = 1;
    }
    w.f[Z][bank] = 10.5f, w.f[Z][hill] = 11;
    w.f[H][i] = .4f, w.f[TE][i] = w.f[TAU][i] = 9;
    w.f[H][clay] = w.f[H][mud] = w.f[H][armor] = .1f;
    w.f[TC][clay] = 16;
    w.f[SAND][mud] = 0;
    w.f[MIX][armor] = 1, w.f[LAG][armor] = .15f;
    w.start();
    w.bed(defaults(10000));
    CHECK(w.f[ACC][i] < 0 && w.f[ACC][bank] < 0);
    CHECK(!w.f[ACC][hill]);
    CHECK(!w.f[ACC][clay]);
    CHECK(!w.f[ACC][armor]);
    // The load came from a sandy bed. Smoothing it onto mud changes the source.
    CHECK(!w.f[ACC][mud] && !w.f[M][i]);
    CHECK(std::abs(w.soil()) < 1e-6);
}

void banks() {
    // A spur surrounded by flow can collapse once in a step, not once per face.
    for (float wet : {0.f, .04f}) {
        Channel w;
        const int i = w.at(7, 7);
        const float have = wet ? .18f : 2.f;
        w.f[Z][i] = 12, w.f[ZMIN][i] = 12 - have;
        w.f[K][i] = .05f, w.f[TC][i] = 2, w.f[SAND][i] = .25f;
        w.f[H][i] = wet, w.f[TAU][i] = w.f[TE][i] = wet ? 20.f : 0.f;
        for (int j : {i - 1, i + 1, i - w.stride, i + w.stride}) {
            w.f[H][j] = .5f;
            w.f[TAU][j] = w.f[TE][j] = 20;
        }
        w.start();
        w.bed(defaults(10000));
        std::printf("  spur with %.2f m of soil lowered %.5f m\n", have, -w.f[ACC][i]);
        CHECK(w.f[ACC][i] < -.01f && w.f[ACC][i] >= -std::min(.25f, have) - 1e-5f);
        CHECK(std::abs(w.soil()) < 1e-6);
    }
}
}  // namespace

void unsupportedSoil() {
    Params p = defaults();
    p.dx = .25f;
    for (int mode = 0; mode < 7; ++mode) {
        Channel w;
        const int i = w.at(7, 7);
        w.f[Z][i] += .65f;
        w.f[ZMIN][i] = mode == 4 ? 10.6f : 9;
        w.f[K][i] = mode == 1 ? 0 : .01f;
        w.f[TC][i] = 2;
        w.f[SAND][i] = .4f;
        if (mode == 2) w.f[SHUT][i] = noCut;
        if (mode == 5) w.f[DEP][i] = .1f, w.f[DEPS][i] = .04f;
        // A 2 mm sand film over dirt must leave first without shielding the dirt.
        if (mode == 6) w.f[DEP][i] = w.f[DEPS][i] = .002f;
        for (int o : {-1, 1, -w.stride, w.stride}) {
            if (mode == 3 && std::abs(o) == 1) continue;
            w.f[H][i + o] = .5f;
            w.f[TE][i + o] = 20;
        }
        w.start();
        soften(w, p);
        const float fall = (mode == 0 || mode == 6) ? .25f : mode == 4 ? .05f : mode == 5 ? .1f : 0;
        CHECK(std::abs(w.f[DZ][i] + fall) < 1e-5f);
        CHECK(w.failurePath[i] == (fall > 0 ? 0x55 : 0));
        for (int o : {-1, 1, -w.stride, w.stride}) {
            CHECK(std::abs(w.f[DZ][i + o] - fall / 4) < 1e-5f);
            const float grains = .4f * fall + (mode == 6 ? .6f * .002f : 0);
            CHECK(std::abs(w.f[DDS][i + o] - grains / 4) < 1e-5f);
        }
        CHECK(std::abs(w.f[DDEP][i] + (mode == 5 ? .1f : mode == 6 ? .002f : 0)) < 1e-5f);
    }
}

void slopeFailure() {
    Params p = defaults();
    p.dx = .25f;
    for (int mode = 0; mode < 6; ++mode) {
        Channel w;
        const int i = w.at(7, 7);
        const int toe = i + 1;
        for (int k = -2; k <= 0; ++k) {
            w.f[Z][i + k] = 11.5f;
            w.f[ZMIN][i + k] = 9;
            w.f[K][i + k] = .01f;
            w.f[TC][i + k] = 3.3f;
            w.f[SAND][i + k] = .25f;
        }
        w.f[H][toe] = 1;
        if (mode == 1) w.f[K][i - 1] = 0;
        if (mode == 2) w.f[SHUT][toe] = noFill;
        if (mode == 3) w.f[H][i] = .1f, w.f[Z][i] = 10.06f;
        if (mode == 4) w.f[H][i] = .1f, w.f[Z][i] = 10.06f, w.f[TE][i] = 16;
        if (mode == 5) w.f[MIX][i] = 1;
        w.start();
        // A dry bank resists failure. Saturation weakens the connected wedge
        // even at zero shear. Flow can roll grains on a subcritical slope.
        soften(w, p);
        if (mode <= 2) CHECK(w.f[DZ][i] == 0);
        if (mode == 3) CHECK(w.f[DZ][toe] == 0);
        if (mode == 4) CHECK(w.f[DZ][toe] > 0);
        if (mode == 3 || mode == 4) continue;
        for (int t = 0; t < 3; ++t) soften(w, p);
        if (!mode) {
            CHECK(w.f[DZ][i] < 0 && w.f[DZ][i - 1] < 0 && w.f[DZ][i - 2] < 0);
            CHECK(w.failurePath[i - 2] == (3 << 2));
            CHECK(std::abs(w.f[DZ][toe] + w.f[DZ][i] + w.f[DZ][i - 1] + w.f[DZ][i - 2]) < 1e-5f);
            const float wet = w.saturation[i];
            w.f[H][toe] = 0;
            soften(w, p);
            CHECK(w.saturation[i] < wet && w.saturation[i] > .9f * wet);
        }
        if (mode == 1) CHECK(w.f[DZ][i] < 0 && w.f[DZ][i - 2] == 0);
        if (mode == 2 || mode == 5) CHECK(w.f[DZ][toe] == 0);
    }
}

int main() {
    slopeFailure();
    unsupportedSoil();
    uniformFlow();
    steepStream();
    fastFlow();
    rotatingPlume();
    sharpPlume();
    dryFront();
    sorting();
    movingCurrent();
    weir();
    gravelBar();
    shoal();
    films();
    recedingFilm();
    splitFilm();
    wetToe();
    settling();
    transverseMixing();
    mixedDepths();
    bankEdges();
    banks();
    raisedBed();
    shallowScour();
    delayedBed();
    observedLevel();
    delayedScour();
    urgentChange();
    front();
    speedChange();
    smallExports();
    closedLake();
    isolatedPool();
    recededChannel();
    flowingRiffle();
    cascadingPools();
    drySurvey();
    fallingWater();
    blockedChannel();
    refusedDirection();
    blockedStream();
    blocked();
    blockedBar();
    rejected();
    std::puts(failures ? "transport: FAILED" : "transport: passed");
    return failures != 0;
}
