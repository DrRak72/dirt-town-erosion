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
    for (int field : {H, HE, Q, R, S, M, OUT_, OUT_REM, TAU, KT, FALL, TE, EDDY, GAP, DROP, SPIN, ROUGH, PUSHX, PUSHZ, DRAGX, DRAGZ, STIR, ROLLX, ROLLZ}) {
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
        for (int f : {H, HE, Q, R, S, M, OUT_, OUT_REM, TAU, TE, SPIN, SWEEP})
            CHECK(!std::memcmp(a.f[f], b.f[f], a.size() * sizeof(float)));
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
    compare(gpu, .25f, true, false);
    compare(gpu, .5f, false, true);
    retry(gpu, backend);
    compare(gpu, 1.f, false, false);
}

#ifndef RAK_BENCHMARK
int main() {
#ifdef RAK_EROSION_CUDA
    exercise(1);
#endif
    exercise(2);
    residency();
}
#endif
