// Checks turbulence, spiral flow, and bed roughness against published measurements, on beds that hold and beds that wear.
#include "../src/physics.h"
#ifdef RAK_EROSION_GPU
#include "../src/gpu.h"
#endif
#include <cstdio>
#include <functional>

using namespace erosion;
namespace {
std::atomic<int> failures{};
#define CHECK(x) do { if (!(x)) { ++failures; std::printf("%s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

constexpr float dx = .25f, wall = 24;

// Water enters over the first four rows and leaves over the last one. Soil that leaves comes back in at the top, as in a
// laboratory flume that recirculates its sand.
struct Flume : World {
    Params p;
    std::vector<float> start;
    std::vector<int> feed;
    double returned{}, loaded{};

    // `bed` gives the height at a row and column, or `wall`.
    Flume(int r, int c, float flow, float slope, float speed, const std::function<float(int, int)>& bed)
        : World(r, c), p(defaults(speed)) {
        p.dx = dx, p.cells = 1 << 28, p.step = .001f;
        each([&](int i, int y, int x) {
            f[Z][i] = bed(y, x);
            if (f[Z][i] >= wall) return;
            if (y < 4) f[SRC][i] = flow, feed.push_back(i);
            if (y == rows - 1) f[EDGE][i] = slope;
        });
    }
    template <class Visit> void each(Visit visit) const {
        for (int y = 0; y < rows; ++y)
            for (int x = 0; x < cols; ++x) visit(at(y, x), y, x);
    }
    void settleFlow(int seconds) {
        mark(), prime();
        for (int t = 0; t < seconds; t += p.tick) advance(*this, p, false);
        start.assign(f[Z], f[Z] + size());
    }
    // Loose, sandy ground that starts with the load that the current can carry.
    void soften() {
        each([&](int i, int, int) {
            if (f[Z][i] >= wall - 2) return;
            f[K][i] = .0248f / 1600 * p.kdep / (.0085f / 1600), f[TC][i] = 2.1f, f[SAND][i] = .9f, f[ZMIN][i] = f[Z][i] - 10;
            if (!(f[H][i] > .02f)) return;
            const float load = capacity(*this, p, i) * f[H][i];
            f[S][i] = .9f * load, f[M][i] = .1f * load, loaded += load;
        });
    }
    void wear(int seconds) {
        for (int t = 0; t < seconds; t += p.tick) {
            double left = -returned;
            each([&](int i, int, int) { left += exported(i); });
            returned += left;
            for (int i : feed) f[S][i] += float(left / feed.size());
            advance(*this, p, false), plan(*this, p), erosion::soften(*this, p), commit(*this, p);
        }
    }
    float change(int i) const { return bed(i) - start[i]; }
    double error() const {
        double sum = -returned - loaded;
        each([&](int i, int, int) { if (start[i] < wall - 2) sum += double(change(i)) + f[S][i] + f[M][i] + exported(i); });
        return sum;
    }
    float speed(int i) const {
        return f[H][i] > .02f ? .5f * std::hypot(f[Q][i] + f[Q][i - 1], f[R][i] + f[R][i - stride]) / f[H][i] : 0;
    }
};
float channel(int y, int x, int cols, float slope) { return x >= 4 && x < cols - 4 ? 20 - slope * (y + .5f) * dx : wall; }

void gusts() {
    // Van Prooijen and Winterwerp (2010): nothing under 0.52 of the threshold, 14% of it at the threshold, and the plain
    // difference from 1.7 times on.
    CHECK(excess(1, 2) == 0 && std::abs(excess(2, 2) - .282f) < .001f && excess(4, 2) == 2);
    for (float x = 0; x < 3; x += .001f) CHECK(std::abs(excess(x + .001f, 1) - excess(x, 1)) < .012f);
}

void roughness() {
    // Manning's n in sand channels: 0.018 to 0.028 with ripples, 0.020 to 0.040 with dunes, and 0.012 to 0.022 once fast
    // water has planed them off.
    const Params p = defaults();
    const auto manning = [&](float speed, float depth) { return std::sqrt(p.n2 * sandRoughness(p, speed, depth)); };
    const float ripples = manning(.4f, .5f), dunes = manning(.8f, 1), plane = manning(2.2f, .5f);
    std::printf("  Manning's n over ripples %.4f, dunes %.4f, and planed sand %.4f\n", ripples, dunes, plane);
    CHECK(ripples > .018f && ripples < .028f);
    CHECK(dunes > .020f && dunes < .040f);
    CHECK(plane > .012f && plane < .022f);
}

// Water in a slot one column wide feels its sides. Manning's equation with the hydraulic radius gives its speed. The bed
// and the sides together carry the weight of the water down the slope.
void slot() {
    const float slope = .01f;
    // The exit ignores the walls, so a gentler slope there keeps the water from speeding up toward it.
    Flume w(200, 9, .6f, slope / 11, 20, [&](int y, int x) { return x == 4 ? 20 - slope * y * dx : wall; });
    w.settleFlow(200);
    const int i = w.at(140, 4);
    const float h = w.f[H][i], radius = h * dx / (2 * h + dx), expected = std::cbrt(radius * radius) * std::sqrt(slope / w.p.n2);
    std::printf("  a slot %.2f m deep runs at %.2f m/s, Manning %.2f\n", h, w.speed(i), expected);
    CHECK(h > .5f && std::abs(w.speed(i) / expected - 1) < .15f);
    const float force = density * gravity * radius * (w.f[Z][w.at(120, 4)] + w.f[H][w.at(120, 4)] - w.f[Z][w.at(160, 4)] - w.f[H][w.at(160, 4)]) / (40 * dx);
    std::printf("  its bed feels %.1f Pa, the water's weight pulls with %.1f\n", w.f[TAU][i], force);
    CHECK(std::abs(w.f[TAU][i] / force - 1) < .1f);
}

// Behind a drowned drop 1 m high, the bed lies in slack water at the foot. The force peaks past the point where the
// current lands, about 6 drop heights downstream, and is stronger there than the mean current explains.
void drownedDrop() {
    const int rows = 320, cols = 24;
    Flume w(rows, cols, .4f, .0008f, 20, [&](int y, int x) { const float z = channel(y, x, cols, .0008f); return z < wall && y >= 120 ? z - 1 : z; });
    w.each([&](int i, int y, int) { if (y == rows - 1 && w.f[Z][i] < wall) w.f[EDGE][i] = -1, w.f[LEVEL][i] = 20.4f; });
    w.settleFlow(400);
    const auto force = [&](float heights) { return w.f[TE][w.at(120 + int(heights / dx), cols / 2)]; };
    float most = 0, where = 0;
    for (float x = .5f; x < 30; x += dx) if (force(x) > most) most = force(x), where = x;
    const float mean = w.f[TAU][w.at(120 + int(where / dx), cols / 2)], beyond = w.f[TAU][w.at(300, cols / 2)];
    std::printf("  behind a drowned drop, force %.2f Pa at the foot, peak %.2f at %.1f heights, mean current %.2f\n", force(.5f), most, where, mean);
    CHECK(force(.5f) < .3f * most && where > 4 && where < 12 && most > 1.5f * mean && std::abs(force(45) / beyond - 1) < .5f);
}

// Fast, shallow water that runs into a deep pool jumps. Near the bed, turbulence holds 0.3% to 2% of the squared speed
// ahead of the jump (Liu, Rajaratnam, and Zhu 2004).
void jump() {
    const int rows = 240, cols = 24;
    Flume w(rows, cols, .5f, .03f, 20, [&](int y, int x) { return x < 4 || x >= cols - 4 ? wall : 20 - (y < 120 ? .04f * y * dx : .04f * 120 * dx); });
    w.each([&](int i, int y, int) { if (y == rows - 1 && w.f[Z][i] < wall) w.f[EDGE][i] = -1, w.f[LEVEL][i] = 20 - .04f * 120 * dx + .75f; });
    w.settleFlow(300);
    float ahead = 0, froude = 0, energy = 0;
    for (int y = 40; y < 200; ++y) {
        const int i = w.at(y, cols / 2);
        const float u = w.speed(i), fr = u / std::sqrt(gravity * std::max(.02f, w.f[H][i]));
        if (fr > froude) froude = fr, ahead = u;
        energy = std::max(energy, w.f[EDDY][i]);
    }
    std::printf("  a jump at Froude %.1f stirs %.2f%% of the squared speed\n", froude, 100 * energy / (ahead * ahead));
    CHECK(froude > 1.4f && energy > .001f * ahead * ahead && energy < .02f * ahead * ahead);
}

// Fast water that runs down a rock slope into a pool digs the soil at the foot, but not without end. Hoffmans and Verheij
// (2011, equation 28) fitted the final depth of such pools in 125 experiments. With 1 mm sand, it is 4 sqrt(q (u1 - u2) / g)
// below the first bed. At speed 10,000, a pool gets there within two minutes.
void pool() {
    const int rows = 200, cols = 24, foot = 72;
    const float flow = 2, water = 2.6f;
    Flume w(rows, cols, flow / (4 * dx), 0, 10000, [&](int y, int x) { return x < 4 || x >= cols - 4 ? wall : 14 + (y < foot ? .25f * (foot - y) * dx : 0); });
    w.each([&](int i, int y, int) { if (y == rows - 1 && w.f[Z][i] < wall) w.f[EDGE][i] = -1, w.f[LEVEL][i] = 14 + water; });
    w.settleFlow(200);
    float ahead = 0;
    for (int y = 20; y < rows - 20; ++y) ahead = std::max(ahead, w.speed(w.at(y, cols / 2)));
    const float measured = 4 * std::sqrt(flow * (ahead - w.speed(w.at(rows - 20, cols / 2))) / gravity);
    w.each([&](int i, int y, int) {
        if (w.f[Z][i] < wall && y >= foot) w.f[K][i] = w.p.kdep, w.f[TC][i] = 3.3f, w.f[SAND][i] = .25f, w.f[ZMIN][i] = w.f[Z][i] - 20;
    });
    w.wear(120);
    float deepest = 0;
    w.each([&](int i, int, int) { if (w.start[i] < wall) deepest = std::max(deepest, -w.change(i)); });
    std::printf("  water at %.1f m/s digs a pool %.1f m below the bed, measured pools %.1f m\n", ahead, deepest, measured);
    CHECK(ahead > 6 && deepest > .5f * measured && deepest < 1.4f * measured);
    CHECK(std::abs(w.error()) < .01);
}

// A pillar 1 m wide. On a flat bed, the force at its nose is up to 4.14 times the current's (HEC-18, equation 7.39). The
// hole that it digs is deepest at the nose. The design equation (7.1) is an upper bound for its depth. Sand keeps sliding
// into the hole and washing out of it, so take the mean depth over 10 minutes.
void pillar() {
    const int cols = 40, rows = 100;
    Flume w(rows, cols, .5f, .002f, 200, [&](int y, int x) {
        return std::abs((y + .5f) * dx - 11) < .5f && std::abs((x + .5f - cols / 2) * dx) < .5f ? 22 : channel(y, x, cols, .002f);
    });
    w.settleFlow(120);
    const int above = w.at(24, cols / 2), nose = w.at(41, cols / 2);
    const float ratio = w.f[TE][nose] / w.f[TE][above], h = w.f[H][above], u = w.speed(above);
    const float design = 2.2f * std::pow(h, .35f) * std::pow(u / std::sqrt(gravity * h), .43f);
    w.soften(), w.wear(300);
    float low = 0;
    for (int minute = 0; minute < 10; ++minute) {
        w.wear(60);
        float deepest = 0;
        int at = 0;
        w.each([&](int i, int y, int) { if (y > 32 && y < 70 && w.start[i] < 21 && w.change(i) < deepest) deepest = w.change(i), at = i; });
        CHECK(at / w.stride - 1 == 41 && std::abs(at % w.stride - 8 - cols / 2 + .5f) < 2);
        low += deepest / 10;
    }
    std::printf("  a pillar's nose feels %.2f times the current's force, and its hole is %.2f m deep, HEC-18 %.2f\n", ratio, -low, design);
    CHECK(ratio > 3 && ratio < 4.2f);
    CHECK(-low > .4f * design && -low < design);
    CHECK(std::abs(w.error()) < .01);
}

// A channel that turns left by 90 degrees, on a square grid. Gives the distance along it, and the distance from its middle
// toward the outer bank.
constexpr float radius = 9, leg = 10;
constexpr int across(float wide) { return int((leg + radius + wide + 3) / dx); }
void place(float wide, int y, int x, float& s, float& n) {
    const float px = (x + .5f) * dx, pz = (y + .5f) * dx, middle = 2 + wide / 2 + radius;
    if (pz <= leg) s = pz, n = middle - radius - px;
    else if (px >= middle) s = leg + radius * 1.5708f + px - middle, n = pz - leg - radius;
    else s = leg + std::atan2(pz - leg, middle - px) * radius, n = std::hypot(middle - px, pz - leg) - radius;
}

// A bend digs its outer bank and builds a bar inside. A mirrored bend does the same on the other side.
void bend() {
    const float wide = 3, slope = .002f;
    const int size = across(wide);
    double sides[2][2]{};
    for (int mirrored : {0, 1}) {
        const auto place = [&](int y, int x, float& s, float& n) { ::place(wide, y, mirrored ? size - 1 - x : x, s, n); };
        Flume w(size, size, .5f, slope, 200, [&](int y, int x) { float s, n; place(y, x, s, n); return std::abs(n) < wide / 2 ? 20 - slope * s : wall; });
        w.each([&](int i, int y, int x) { w.f[EDGE][i] = x == (mirrored ? 0 : size - 1) && y > size / 2 && w.f[Z][i] < wall ? slope : -1; });
        w.settleFlow(120), w.soften(), w.wear(300);
        int count[2]{};
        w.each([&](int i, int y, int x) {
            float s, n;
            place(y, x, s, n);
            if (std::abs(n) > wide / 2 || std::abs(n) < wide / 6 || s < leg + radius * .6f || s > leg + radius * 1.5708f) return;
            sides[mirrored][n > 0] += w.change(i), ++count[n > 0];
        });
        for (int k : {0, 1}) sides[mirrored][k] /= count[k];
        CHECK(std::abs(w.error()) < .01);
    }
    std::printf("  a bend builds %.2f m inside and digs %.2f m outside, mirrored %.2f and %.2f\n", sides[0][0], -sides[0][1], sides[1][0], -sides[1][1]);
    CHECK(sides[0][0] > .08 && sides[0][1] < -.08);
    for (int k : {0, 1}) CHECK(std::abs(sides[0][k] - sides[1][k]) < .05);
}

// A straight, shallow river stays wide. Spiral flow that ignores the banks, or sand that ignores side slopes, cuts it into
// a trench within minutes.
void straight() {
    const int rows = 160, cols = 40;
    Flume w(rows, cols, .5f, .002f, 1000, [&](int y, int x) { return channel(y, x, cols, .002f) + (x * 7 + y * 13) % 5 * .004f; });
    w.settleFlow(120);
    // The open edge of the map is no wall. Water leaves there with about the force that it has upstream.
    CHECK(w.f[TE][w.at(rows - 1, cols / 2)] < 1.5f * w.f[TE][w.at(rows - 12, cols / 2)]);
    w.soften(), w.wear(300);
    double sum = 0, squares = 0;
    int n = 0, dry = 0;
    w.each([&](int i, int y, int) {
        if (w.start[i] >= wall - 2 || y < 40 || y > 140) return;
        const double d = w.change(i);
        sum += d, squares += d * d, ++n, dry += w.f[H][i] < .05f;
    });
    const double spread = std::sqrt(squares / n - sum / n * (sum / n));
    std::printf("  a straight river's bed varies by %.3f m, %d of %d cells dry\n", spread, dry, n);
    CHECK(spread < .2 && dry < n / 20);
    CHECK(std::abs(w.error()) < .01);
}

// Whirls that carry sand off faster than the water runs must not make sand from nothing.
void whirls() {
    const int rows = 80, cols = 24;
    Flume w(rows, cols, .5f, .16f, 20, [&](int y, int x) { return channel(y, x, cols, .16f); });
    w.settleFlow(60);
    const auto sand = [&] {
        double sum = 0;
        w.each([&](int i, int, int) { sum += double(w.f[S][i]) + w.exported(i); });
        return sum;
    };
    for (int y = 20; y < 60; y += 4)
        for (int x = 6; x < cols - 4; x += 3) w.f[S][w.at(y, x)] = .01f, w.f[SWEEP][w.at(y, x)] = 40;
    const double before = sand();
    advance(w, w.p, false);
    std::printf("  whirls in a current of %.1f m/s change its sand by %.1e\n", w.speed(w.at(40, cols / 2)), sand() / before - 1);
    CHECK(std::abs(sand() / before - 1) < 1e-5);
}

// Where a bend's deep channel runs between drowned shelves, its spiral must not fling the thin water on them.
void shelf(float slope, float step) {
    const float wide = 6;
    const int size = across(wide);
    std::vector<uint8_t> high(size_t(size) * size);
    Flume w(size, size, 3, slope, 200, [&](int y, int x) {
        float s, n;
        place(wide, y, x, s, n);
        high[size_t(y) * size + x] = std::abs(n) > 1.5f;
        return std::abs(n) < wide / 2 ? 20 - slope * s + (std::abs(n) > 1.5f ? step : 0) : wall;
    });
    w.each([&](int i, int y, int x) {
        if (high[size_t(y) * size + x]) w.f[SRC][i] = 0;
        w.f[EDGE][i] = x == size - 1 && y > size / 2 && w.f[Z][i] < wall ? slope : -1;
    });
    w.settleFlow(200);
    float push = 0, swing = 0;
    std::vector<float> was(w.f[H], w.f[H] + w.size());
    for (int k = 0; k < 10; ++k) {
        advance(w, w.p, false);
        w.each([&](int i, int y, int) {
            if (y < 6) return;
            push = std::max({push, std::abs(w.f[PUSHX][i]), std::abs(w.f[PUSHZ][i])});
            swing = std::max(swing, std::abs(w.f[H][i] - was[i])), was[i] = w.f[H][i];
        });
    }
    std::printf("  beside a drowned shelf, a bend pushes with up to %.3f m of head, and the depth swings %.3f m\n", push, swing);
    CHECK(push < .05f && swing < .02f);
}

// Water on both sides of a drowned step wears its face back. A gentle slope under water has no face.
void drownedFace() {
    for (float tall : {.05f, 1.f}) {
        World w(8, 16);
        Params p = defaults();
        p.dx = dx;
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 16; ++x) {
                const int i = w.at(y, x);
                w.f[Z][i] = x < 8 ? 20 : 20 - tall, w.f[H][i] = 21 - w.f[Z][i];
                w.f[K][i] = .001f, w.f[TC][i] = 2, w.f[ZMIN][i] = 10, w.f[TE][i] = w.f[TAU][i] = 8;
            }
        const float worn = bank(w, p, w.at(4, 7), w.at(4, 8));
        CHECK(tall == 1 ? worn > 0 : worn == 0);
    }
}

// The number of threads must not change the answer. Helpers must run at this thread's priority, which the mod lowers so
// that the game comes first.
void sameOnEveryThread() {
    std::vector<float> want[4];
    const int fields[4]{TE, SPIN, ROLLX, DZ}, usual = workers;
    for (int team : {1, 2, 4}) {
        workers = team;
        const int rows = 448, cols = 448;  // Enough for four threads.
        Flume w(rows, cols, .4f, .01f, 1000, [&](int y, int x) { return channel(y, x, cols, .01f) - .2f * std::sin(x * .13f) * std::sin(y * .09f) + (x % 40 < 3 && y % 40 == 20 ? 2 : 0); });
        w.settleFlow(12), w.soften(), w.wear(6);
        for (int k = 0; k < 4; ++k) {
            const std::vector<float> now(w.f[fields[k]], w.f[fields[k]] + w.size());
            if (team == 1) want[k] = now;
            CHECK(!std::memcmp(now.data(), want[k].data(), now.size() * sizeof(float)));
        }
    }
    World w(4096, 64);
    std::fill(w.live.begin(), w.live.end(), uint8_t(1));
    activeRows(w);
    std::vector<int> levels(w.br, 99);
    const int normal = GetThreadPriority(GetCurrentThread());
    SetThreadPriority(GetCurrentThread(), -1);
    eachRow(w, [&](int by) { levels[by] = GetThreadPriority(GetCurrentThread()); });
    SetThreadPriority(GetCurrentThread(), normal);
    CHECK(std::all_of(levels.begin(), levels.end(), [](int level) { return level == -1; }));
    workers = usual;
}

// A 4 m wide channel drops 2 m at an 8 by 8 tile boundary.
constexpr int lip = 31, width = 24;
float waterfall(int y, int x) {
    if (x < 4 || x >= width - 4) return wall;
    return y <= lip ? 10.f : 8.f - .02f * (y - lip - 1) * dx;
}

// Hold both ends closed so any water and sediment reaching the lower pool must cross the lip.
// Start a 50 cm deep current toward a 75 cm ridge.
template <class Step> void waterfallLip(Step step) {
    for (bool blocked : {false, true}) {
        Flume w(64, width, 0, 0, 20, [&](int y, int x) {
            const float z = waterfall(y, x);
            return blocked && y == lip && z < wall ? z + .75f : z;
        });
        w.each([&](int i, int y, int) {
            if (y >= lip || w.f[Z][i] >= wall) return;
            w.f[H][i] = .5f;
            w.f[S][i] = .005f;
            w.f[M][i] = .01f;
            if (y == lip - 1) w.f[R][i] = .2f;
        });
        w.mark(), w.prime();
        double waterBelow = 0, soilBelow = 0;
        const double area = lip * (width - 8) * dx * dx;
        for (int t = 0; t < 10; t += w.p.tick) {
            step(w, w.p, false);
            double water = 0, soil = 0;
            waterBelow = soilBelow = 0;
            w.each([&](int i, int y, int) {
                const double h = w.f[H][i] * dx * dx, load = (w.f[M][i] + w.f[S][i]) * dx * dx;
                water += h;
                soil += load;
                if (y > lip) waterBelow += h, soilBelow += load;
                if (blocked && y == lip) CHECK(h == 0 && load == 0 && w.f[R][i] == 0);
            });
            CHECK(std::abs(water - .5 * area) < 1e-4 && std::abs(soil - .015 * area) < 1e-5);
            if (blocked) CHECK(waterBelow == 0 && soilBelow == 0);
        }
        if (!blocked) CHECK(waterBelow > 5 && soilBelow > .1);
        std::printf("  %s lip, %.3f m3 of water and %.3f m3 of sediment reached the lower pool in 10 s\n",
                    blocked ? "blocked" : "open", waterBelow, soilBelow);
    }
}

// Simulate stale game depths by freezing one survey for a minute. A third flow with no
// survey correction supplies a fresh reference every two seconds. No springs feed the pond.
template <class Step> void staleSurvey(Step step) {
    Flume reference(64, width, 0, .02f, 20, waterfall), fresh(64, width, 0, .02f, 20, waterfall),
          stale(64, width, 0, .02f, 20, waterfall);
    for (auto* w : {&reference, &fresh, &stale}) {
        w->each([&](int i, int y, int) {
            if (w->f[Z][i] >= wall) return;
            if (y <= lip) w->f[H][i] = .5f;
            w->f[K][i] = w->p.kdep;
            w->f[TC][i] = w->p.tcdep;
        });
        w->mark(), w->prime();
    }
    const auto advanceTo = [&](int from, int end) {
        for (int t = from; t < end; t += reference.p.tick) {
            for (auto* w : {&fresh, &stale}) {
                w->each([&](int i, int y, int) {
                    const float initial = y <= lip && w->f[Z][i] < wall ? .5f : 0.f;
                    const float depth = w == &stale && t < 60 ? initial : reference.f[H][i];
                    w->observe(i, {depth, w->f[Z][i]});
                });
                step(*w, w->p, true);
            }
            advance(reference, reference.p, false);
        }
    };
    // Evaluate the next proposed cut without applying it. Keep the channel fixed across runs.
    struct Reading { double pond, flow, cut; };
    const auto measure = [](Flume& w, const char* label) {
        double volume = 0, discharge = 0, cut = 0;
        plan(w, w.p);
        w.each([&](int i, int y, int) {
            if (y <= lip) volume += w.f[H][i] * dx * dx;
            if (y == lip) {
                discharge += w.f[R][i] * dx;
                cut += std::max(0.f, -w.f[DZ][i]) * dx * dx;
            }
        });
        std::printf("  %s survey, %.3f m3 upstream, %.4f m3/s over lip, %.6f m3 of proposed cuts at lip\n",
                    label, volume, discharge, cut);
        return Reading{volume, discharge, cut};
    };
    advanceTo(0, 60);
    const auto current = measure(fresh, "fresh"), frozen = measure(stale, "frozen");
    CHECK(current.pond < 1 && current.flow < .02 && current.cut == 0);
    CHECK(frozen.pond > current.pond && frozen.flow > current.flow && frozen.cut > 0);
    advanceTo(60, 120);
    const auto resumed = measure(stale, "resumed");
    CHECK(resumed.pond < 1 && resumed.flow < .02 && resumed.cut == 0);
}

#ifdef RAK_EROSION_GPU
void gpuWater(int backend) {
    Gpu gpu;
    CHECK(gpu.open(backend));
    if (!gpu.backend()) return;
    std::printf("%s water surveys at 25 cm\n", backend == 1 ? "CUDA" : "DirectCompute");
    const auto step = [&](World& w, const Params& p, bool nudge) { CHECK(gpu.advance(w, p, nudge)); };
    waterfallLip(step);
    staleSurvey(step);
}
#endif
}  // namespace

int main() {
    {
        std::vector<std::jthread> crew;
        for (auto check : {gusts, roughness, slot, drownedDrop, jump, pool, pillar, bend, straight, whirls, drownedFace})
            crew.emplace_back(check);
        crew.emplace_back(shelf, .01f, 1.6f), crew.emplace_back(shelf, .002f, 1.4f);
    }
    sameOnEveryThread();
    std::puts("CPU water surveys at 25 cm");
    waterfallLip(erosion::advance);
    staleSurvey(erosion::advance);
#ifdef RAK_EROSION_GPU
#ifdef RAK_EROSION_CUDA
    gpuWater(1);
#endif
    gpuWater(2);
#endif
    std::puts(failures ? "eddies: FAILED" : "eddies: passed");
    return failures != 0;
}
