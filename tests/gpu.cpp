// Offline GPU regression. No site or game libraries required.
#include "../src/gpu.h"
#include <cstdio>
#include <cstdlib>
#include <limits>

using namespace erosion;
#define CHECK(x) ((x) ? void() : (std::printf("%s:%d: %s\n", __FILE__, __LINE__, #x), std::exit(1)))

namespace {
void seed(World& w, bool flood) {
    for (int y = 0; y < w.rows; ++y)
        for (int x = 0; x < w.cols; ++x) {
            const int i = w.at(y, x);
            const float h = flood ? (x < 16 && y >= 24 && y < 40 ? 5.f : 0.f)
                                  : 1.f + .003f * x + .01f * y;
            w.f[Z][i] = 9.f - .012f * x - .003f * y;
            w.f[H][i] = h;
            w.f[SEEN][i] = h * .95f;
            w.f[OFFSET][i] = .09f * h;
            w.f[S][i] = h * (.002f + .0001f * x);
            w.f[M][i] = h * (.008f + .0003f * y);
            w.f[TE][i] = h * 6.f;
            w.f[SPIN][i] = .002f * (x % 17 - 8);
            w.f[ROUGH][i] = .05f * (y % 13 - 6);
            w.f[PUSHX][i] = .0004f * (y % 7 - 3);
            w.f[PUSHZ][i] = .0003f * (x % 5 - 2);
            w.f[SWEEP][i] = (x * 7 + y * 13) % 11 ? 0.f : 4.f;  // Whirls that can carry off more sand than a cell holds.
            if (flood) continue;
            w.f[Q][i] = x + 1 < w.cols ? .05f * h : 0;
            w.f[R][i] = y + 1 < w.rows ? -.03f * h : 0;
            if (x == w.cols - 1) {
                w.f[EDGE][i] = spill;
                w.carryOut(i, 1200.00001);
            }
        }
    if (!flood) {
        w.f[LEVEL][w.at(10, 7)] = 9.25f;
        w.f[SRC][w.at(18, 3)] = .2f;
        w.f[ACC][w.at(20, 7)] = .8f;
    }
    w.mark();
    w.prime();
}

void adaptiveBudget() {
    FrameBudget b;
    double now = 5000;
    auto frames = [&](int count, int ms, bool solving) {
        for (int i = 0; i < count; ++i) b.frame(now += ms, solving);
    };
    frames(34, 33, false);
    CHECK(b.baselineMs == 33);
    frames(36, 83, true);  // A drop from 30 to 12 fps.
    CHECK(b.percent == FrameBudget::minimum && b.baselineMs == 33);
    frames(32, 36, true);
    CHECK(b.percent == FrameBudget::minimum);  // Stay put in the dead band.
    frames(32, 33, true);
    CHECK(b.percent > FrameBudget::minimum && b.percent < FrameBudget::initial);
    frames(400, 33, true);
    CHECK(b.percent == FrameBudget::defaultCap);
    b.limit(25);
    CHECK(b.percent == 25);
    frames(100, 33, true);
    CHECK(b.percent == 25);
    frames(1, 5000, true);
    CHECK(b.percent == 25 && b.baselineMs == 33);
    FrameBudget lapse;  // The game drops from 77 to 56 fps because of the ground that changes.
    lapse.limit(100), lapse.allowedMs = 1000. / 30;
    for (int i = 0; i < 100; ++i) lapse.frame(now += 13, false);
    for (int i = 0; i < 1000; ++i) lapse.frame(now += 18, true);
    CHECK(lapse.percent == 100);
    for (int i = 0; i < 300; ++i) lapse.frame(now += 45, true);
    CHECK(lapse.percent == FrameBudget::minimum);
    frames(50, 20, false);
    CHECK(b.baselineMs < 33);
    b.limit(5);
    CHECK(b.percent == FrameBudget::minimum);
    std::atomic<int> percent{100};
    std::atomic<bool> stop{}, unload{};
    GpuPacing pace{percent, stop, unload};
    CHECK(pace.burst(8) == 1);
    CHECK(pace.pause(.25, 1) == 0 && pace.burst(8) == 8 && pace.burst(2) == 2);
    CHECK(pace.pause(20, 1) == 0 && pace.burst(8) == 1);
    percent = 50;
    CHECK(pace.batchDelay(4, 4, true) == 4);
    CHECK(pace.batchDelay(4, 16, true) == 0 && pace.debtMs == -8);
    CHECK(pace.batchDelay(2, 1, false) == 0 && pace.debtMs == -8);
    CHECK(pace.batchDelay(4, 4, true) == 0 && pace.debtMs == -4);
    CHECK(pace.batchDelay(4, 4, true) == 0 && pace.debtMs == 0);
    CHECK(pace.pause(4, 1) >= 3);  // Leave at most a fractional millisecond for the next burst.
    percent = 10;
    unload = true;
    CHECK(pace.batchDelay(20, 1, true) == 0 && pace.debtMs == 0);
    CHECK(pace.pause(20, 1) == 0);
    unload = false;
    stop = true;
    CHECK(pace.pause(20, 1) == 0);
}

void paced(Gpu& gpu, bool flood) {
    World original(69, 93), paced(69, 93);
    Params p = defaults();
    p.dx = .25f;
    seed(original, flood);
    seed(paced, flood);
    std::atomic<int> percent{35};
    std::atomic<bool> stop{true}, unload{};
    GpuPacing pace{percent, stop, unload};
    CHECK(!gpu.advance(paced, p, true, &pace) && paced.steps == 0);
    stop = false;
    for (int pass = 0; pass < 2; ++pass) {
        CHECK(gpu.advance(original, p, true));
        CHECK(gpu.advance(paced, p, true, &pace));
        if (gpu.backend() == 2) {
            const auto& stats = gpu.profile();
            CHECK(stats.steps > 0 && stats.reads == (stats.steps + 7) / 8);
            CHECK(stats.valid <= stats.slices && stats.slices >= stats.reads);
            CHECK(stats.sleep == gpu.waitMs && stats.sleep >= 0 && stats.sleep <= gpu.lastMs);
            // The first wave reaches the adjacent tiles before the first readback.
            if (flood && pass == 1) CHECK(stats.dryTiles > 0);
            if (!flood) CHECK(stats.dryTiles == 0);
        }
        CHECK(original.live == paced.live && original.use == paced.use && original.front == paced.front);
        CHECK(original.steps == paced.steps && original.dt == paced.dt);
        for (int f = 0; f < COUNT; ++f)
            CHECK(!std::memcmp(original.f[f], paced.f[f], original.size() * sizeof(float)));
        percent = 60;
    }
}

void retry(Gpu& gpu, int backend) {
    World cpu(31, 29), device(31, 29);
    Params p = defaults();
    seed(cpu, false);
    seed(device, false);
    // Force the device to reject the first batch after computing it.
    // A subsequent CPU advance must see the original water and load.
    const int i = device.at(3, 5);
    device.f[OUT_][i] = std::numeric_limits<float>::quiet_NaN();
    CHECK(!gpu.advance(device, p, true));
    CHECK(*gpu.error() && device.steps == 0 && device.flowMs == 0);
    device.f[OUT_][i] = 0;
    advance(cpu, p, true);
    advance(device, p, true);
    for (int field : {H, Q, R, S, M, OUT_, OUT_REM, TE})
        CHECK(!std::memcmp(cpu.f[field], device.f[field], device.size() * sizeof(float)));
    CHECK(gpu.open(backend));
}

void compare(Gpu& gpu, float dx, bool flood, bool nudge) {
    World cpu(69, 93), device(69, 93);
    Params p = defaults(10000);
    p.dx = dx;
    seed(cpu, flood);
    seed(device, flood);
    refresh(cpu, nudge);
    const size_t initial = cpu.use.size();
    advance(cpu, p, nudge);
    if (!gpu.advance(device, p, nudge)) {
        std::printf("%s\n", gpu.error());
        std::exit(1);
    }
    CHECK(device.steps == cpu.steps && device.dt == cpu.dt);
    CHECK(device.measured == nudge && device.flowMs == gpu.lastMs);
    CHECK(device.live == cpu.live);
    if (flood) CHECK(device.use.size() > initial);
    for (int field : {H, HE, Q, R, S, M, OUT_, OUT_REM, TAU, KT, FALL, TE, EDDY, GAP, DROP, FEED, SPARE, SPIN, ROUGH, PUSHX, PUSHZ, DRAGX, DRAGZ, STIR, ROLLX, ROLLZ}) {
        double diff = 0, scale = 0;
        for (size_t i = 0; i < cpu.size(); ++i) {
            CHECK(std::isfinite(device.f[field][i]));
            diff += std::abs(device.f[field][i] - cpu.f[field][i]);
            scale += std::abs(cpu.f[field][i]);
        }
        if (diff > 2e-5 * std::max(1., scale)) {
            std::printf("Field %d, total error %.9g on %.9g at %.2f m\n", field, diff, scale, dx);
            std::exit(1);
        }
    }
    std::printf("%s %.2f m, %lld steps, %zu to %zu blocks, %.2f ms\n", gpu.backend() == 1 ? "CUDA" : "DirectCompute",
                dx, device.steps, initial, device.use.size(), gpu.lastMs);
}
}  // namespace

// An unchanged plane can stay on the GPU only when every packed bit
// matches. Exercise edits in the last tile, equal-size replacements and
// smaller worlds using the same allocation. Force fresh uploads in control.
void residency() {
    Gpu cached;
    CHECK(cached.open(2));
    Params p = defaults();
    p.dx = .25f;
    for (int pass = 0; pass < 3; ++pass) {
        const int rows = pass == 2 ? 40 : 64;
        World a(rows, 64), b(rows, 64);
        seed(a, false);
        seed(b, false);
        Gpu fresh;
        CHECK(fresh.open(2));
        for (auto* w : {&a, &b}) {
            const int i = w->at(rows - 1, 63);
            w->f[Z][i] += .125f * pass;
            w->f[SRC][i] = .01f * pass;
            w->f[SEEN][i] += .5f * pass;
            w->f[S][i] += .003f * pass;
            w->f[OUT_REM][i] = pass == 1 ? -0.f : 0.f;
        }
        CHECK(cached.advance(a, p, true) && fresh.advance(b, p, true));
        CHECK(a.live == b.live && a.steps == b.steps && a.dt == b.dt);
        if (pass) CHECK(cached.profile().reused > 0);
        for (int f = 0; f < COUNT; ++f)
            CHECK(!std::memcmp(a.f[f], b.f[f], a.size() * sizeof(float)));
    }
}

// Three-cell channels with dry banks, adapted from phiresky's Valley workload.
void sparse(Gpu& gpu) {
    Params p = defaults(20);
    p.dx = .25f;
    World control(80, 144), paced(80, 144);
    for (auto* w : {&control, &paced}) {
        for (int y = 0; y < w->rows; ++y)
            for (int x = 0; x < w->cols; ++x) {
                const int i = w->at(y, x), bank = std::abs(x % 24 - 11);
                const float h = bank <= 1 ? .25f : 0.f;
                w->f[Z][i] = 9.f - .003f * y + .09f * std::max(0, bank - 1);
                w->f[H][i] = w->f[SEEN][i] = h;
                w->f[R][i] = y + 1 < w->rows ? h * .02f : 0;
                w->f[S][i] = h * .001f;
                w->f[M][i] = h * .002f;
            }
        w->mark();
        w->prime();
    }
    std::atomic<int> percent{20};
    std::atomic<bool> stop{}, unload{};
    GpuPacing pace{percent, stop, unload};
    Gpu reference;
#ifdef RAK_EROSION_CUDA
    CHECK(reference.open(1));
#else
    CHECK(reference.open(2));
#endif
    for (int pass = 0; pass < 2; ++pass) {
        CHECK(reference.advance(control, p, true));
        CHECK(gpu.advance(paced, p, true, &pace));
        const auto& stats = gpu.profile();
        CHECK(stats.dryTiles > 0 && stats.dryTiles < stats.sampledTiles);
        if (percent == 100) CHECK(gpu.waitMs == 0);
        CHECK(control.live == paced.live && control.steps == paced.steps && control.front == paced.front);
        for (int f = 0; f < COUNT; ++f)
            CHECK(!std::memcmp(control.f[f], paced.f[f], control.size() * sizeof(float)));
        for (auto* w : {&control, &paced}) {
            plan(*w, p);
            soften(*w, p);
            commit(*w, p);
        }
        for (int f = 0; f < COUNT; ++f)
            CHECK(!std::memcmp(control.f[f], paced.f[f], control.size() * sizeof(float)));
        percent = 100;
    }
}

// Ankle-deep water crosses the grid at eight bearings with uneven mud and sand.
// Water this shallow barely mixes, so the solvers have to narrow the plumes
// themselves and read the corner cells of neighboring tiles to do it. On a
// steep slope they also look one cell further upstream, across tile edges.
void oblique(Gpu& gpu, float h, float slope) {
    Params p = defaults();
    p.dx = .25f;
    const float speed = std::pow(h, 2.f / 3) * std::sqrt(slope / p.n2);
    for (int bearing = 0; bearing < 8; ++bearing) {
        const float a = (22.5f + 45 * bearing) * .01745329252f, u = std::cos(a), v = std::sin(a);
        World cpu(45, 53), device(45, 53), other(45, 53);
        for (auto* w : {&cpu, &device, &other}) {
            for (int y = 0; y < w->rows; ++y)
                for (int x = 0; x < w->cols; ++x) {
                    const int i = w->at(y, x);
                    w->f[Z][i] = 9 - slope * p.dx * (x * u + y * v);
                    w->f[H][i] = h;
                    w->f[Q][i] = x + 1 < w->cols ? h * speed * u : 0;
                    w->f[R][i] = y + 1 < w->rows ? h * speed * v : 0;
                    w->f[TE][i] = density * gravity * h * slope;
                    w->f[S][i] = h * (.002f + .0004f * ((x * 5 + y * 3) % 7));
                    w->f[M][i] = h * ((x / 5 + y / 6) % 2 ? .01f : 0.f);
                }
            w->mark();
            w->prime();
        }
        for (int pass = 0; pass < 2; ++pass) {
            advance(cpu, p, false);
            CHECK(gpu.advance(device, p, false));
            CHECK(device.steps == cpu.steps && device.live == cpu.live);
            for (int field : {H, Q, R, S, M}) {
                double diff = 0, scale = 0;
                for (size_t i = 0; i < cpu.size(); ++i) {
                    diff += std::abs(double(device.f[field][i]) - cpu.f[field][i]);
                    scale += std::abs(cpu.f[field][i]);
                }
                if (diff > 5e-5 * scale) std::printf("Bearing %d, field %d, error %.3g of %.3g\n", bearing, field, diff, scale);
                CHECK(diff <= 5e-5 * scale);
            }
        }
#ifdef RAK_EROSION_CUDA
        if (gpu.backend() == 1) continue;
        Gpu cuda;
        CHECK(cuda.open(1));
        for (int pass = 0; pass < 2; ++pass) CHECK(cuda.advance(other, p, false));
        for (int f = 0; f < COUNT; ++f) CHECK(!std::memcmp(other.f[f], device.f[f], device.size() * sizeof(float)));
#endif
    }
}

void exercise(int backend) {
    World empty(9, 7);
    Gpu gpu;
    CHECK(!gpu.advance(empty, defaults(), true));
    CHECK(empty.steps == 0 && empty.flowMs == 0 && *gpu.error());
    if (!gpu.open(backend)) {
        std::printf("GPU unavailable (%s)\n", gpu.error());
        std::exit(1);
    }
    CHECK(gpu.backend() == backend);
    CHECK(gpu.advance(empty, defaults(), true));
    CHECK(empty.steps == 0 && empty.use.empty());
    paced(gpu, true);
    paced(gpu, false);
    compare(gpu, .25f, true, false);
    compare(gpu, .5f, false, true);
    retry(gpu, backend);
    compare(gpu, 1.f, false, false);
    oblique(gpu, .1f, .01f);
    oblique(gpu, .04f, .3f);
    if (backend == 2) sparse(gpu);
}

int main() {
    adaptiveBudget();
#ifdef RAK_EROSION_CUDA
    exercise(1);
#endif
    exercise(2);
    residency();
}
