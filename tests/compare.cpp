// Compare one production 25 cm flow interval, including packing, transfers, stress, and turbulence.
// Pass --quick for a short test or --paced to compare the original CUDA schedule with paced DirectCompute.
// Use --full to run both production controllers at 100% without the legacy benchmark sleeps.
// Optional filenames select 25 cm Valley captures. No live game or terrain writes.
#include "../src/gpu.h"
#include <bit>
#include <cstdio>
#include <fstream>

using namespace erosion;
namespace {
void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "compare: %s\n", what);
        std::exit(2);
    }
}

// Valley replay files store three int32 values followed by three float32 planes:
// rows, columns, column spacing in quarter meters, then bed elevation, depth, and outlet slope.
constexpr int rows = 3712, cols = 2720, cells = rows * cols;
std::vector<float> survey(const char* path) {
    std::ifstream in(path, std::ios::binary);
    int header[3]{};
    in.read(reinterpret_cast<char*>(header), sizeof header);
    check(in && header[0] == rows && header[1] == cols && header[2] == 1, "Expected a 25 cm Valley replay");
    std::vector<float> data(3 * cells);
    in.read(reinterpret_cast<char*>(data.data()), data.size() * sizeof(float));
    check(in && in.peek() == EOF, "Wrong Valley replay length");
    for (int i = 0; i < cells; ++i)
        check(std::isfinite(data[i]) && std::isfinite(data[i + cells]) && data[i + cells] >= 0 &&
              data[i + 2 * cells] >= 0 && data[i + 2 * cells] <= .5f, "Invalid Valley replay sample");
    return data;
}

// Start at rest, with measured water and synthetic sand and mud as in the offline Valley CUDA replay.
void valley(World& w, const Params& p, const std::vector<float>& data) {
    for (int y = 0; y < rows; ++y)
        for (int x = 0; x < cols; ++x) {
            const int i = w.at(y, x), u = y * cols + x;
            const float h = data[u + cells];
            w.f[Z][i] = data[u];
            w.f[EDGE][i] = data[u + 2 * cells];
            w.f[H][i] = w.f[SEEN][i] = h;
            w.f[S][i] = h * (.004f + .002f * std::sin(x * p.dx * .17f));
            w.f[M][i] = h * (.008f + .003f * std::cos(y * p.dx * .11f));
            w.f[TE][i] = h > .002f ? 6.f : 0;
            w.f[K][i] = p.kdep;
            w.f[ZMIN][i] = data[u] - 10;
            w.f[TC][i] = 3.3f;
            w.f[SAND][i] = .25f;
        }
}

void channel(World& w, bool flood) {
    for (int y = 0; y < w.rows; ++y)
        for (int x = 0; x < w.cols; ++x) {
            const int i = w.at(y, x);
            const float h = flood ? (x < 16 && y >= 24 && y < 40 ? 5.f : 0.f) : 1.f + .003f * x + .001f * y;
            w.f[Z][i] = 9.f - .012f * x - .003f * y;
            w.f[H][i] = h;
            w.f[SEEN][i] = .95f * h;
            if (flood) continue;  // Clear water, no diagonal sediment pass, growing active tiles.
            w.f[S][i] = h * (.002f + .0001f * (x % 19));
            w.f[M][i] = h * (.008f + .0003f * (y % 17));
            w.f[TE][i] = h * 6.f;
            w.f[SPIN][i] = .002f * (x % 17 - 8);
            w.f[ROUGH][i] = .05f * (y % 13 - 6);
            w.f[SWEEP][i] = (x * 7 + y * 13) % 11 ? 0.f : 4.f;
            w.f[Q][i] = x + 1 < w.cols ? .08f * h : 0;
            w.f[R][i] = y + 1 < w.rows ? -.06f * h : 0;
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
}

bool identical(const World& a, const World& b, bool details) {
    const bool metadata = a.live == b.live && a.use == b.use && a.front == b.front && a.rowStart == b.rowStart &&
                          a.hasLoad == b.hasLoad && a.measured == b.measured && a.steps == b.steps && a.dt == b.dt;
    size_t changed = 0;
    double worst = 0;
    // Check the entire padded domain, including exported sediment, dry cells and the CPU's derived fields.
    for (int field = 0; field < COUNT; ++field) {
        const float *left = a.f[field], *right = b.f[field];
        // A scalar scan of two Valley worlds keeps the GPU idle for seconds between timed pairs.
        // Compare aligned rows eight cells at a time. Fall through for exact mismatch diagnostics.
        const auto exponent = _mm256_set1_epi32(0x7f800000);
        auto different = _mm256_setzero_si256(), invalid = different;
        for (size_t i = 0; i < a.size(); i += 8) {
            const auto x = _mm256_castps_si256(_mm256_load_ps(left + i));
            const auto y = _mm256_castps_si256(_mm256_load_ps(right + i));
            different = _mm256_or_si256(different, _mm256_xor_si256(x, y));
            invalid = _mm256_or_si256(invalid, _mm256_cmpeq_epi32(_mm256_and_si256(x, exponent), exponent));
        }
        check(_mm256_testz_si256(invalid, invalid), "Nonfinite CUDA output");
        if (_mm256_testz_si256(different, different)) continue;
        size_t count = 0, pos = 0;
        double error = 0;
        for (size_t i = 0; i < a.size(); ++i) {
            check(std::isfinite(left[i]) && std::isfinite(right[i]), "Nonfinite flow output");
            if (std::bit_cast<uint32_t>(left[i]) == std::bit_cast<uint32_t>(right[i])) continue;
            const double delta = std::abs(double(left[i]) - right[i]);
            if (!count || delta > error) error = delta, pos = i;
            ++count;
        }
        if (count && details)
            std::printf("  field %d: %zu mismatched, max %.9g at %zu (CUDA %.9g, DirectCompute %.9g)\n",
                        field, count, error, pos, left[pos], right[pos]);
        changed += count;
        worst = std::max(worst, error);
    }
    if (details || changed || !metadata)
        std::printf("  %zu bit mismatches across %d fields, max absolute error %.9g, active tiles and steps %s\n",
                    changed, COUNT, worst, metadata ? "match" : "differ");
    return metadata && !changed;
}

enum class Schedule { Legacy, Paced, Full };
bool benchmark(Gpu& cuda, Gpu& direct, const char* name, int height, int width, bool nudge, int runs,
               Schedule schedule, const std::vector<float>& data = {}) {
    std::atomic<int> percent{schedule == Schedule::Full ? 100 : FrameBudget::defaultCap};
    std::atomic<bool> stop{}, unloading{};
    GpuPacing cudaPace{percent, stop, unloading}, directPace{percent, stop, unloading};
    Params p = defaults(10000);
    p.dx = .25f;
    std::printf("%s: %d x %d, %.2f m, %d simulated seconds\n", name, height, width, p.dx, p.tick);
    std::vector<double> ct, dt;
    bool match = true;
    World a(height, width), b(height, width);
    for (World* w : {&a, &b}) {
        if (data.empty()) channel(*w, !nudge);
        else valley(*w, p, data);
        w->mark();
        w->prime();
    }
    // Keep advancing the same flow so a small discrepancy cannot hide behind a reset.
    for (int k = 0; k <= runs; ++k) {
        // Warm both devices once, alternate which one runs first, and exclude setup and comparison.
        auto run = [&](Gpu& gpu, World& w) {
            GpuPacing* pace = nullptr;
            if (&gpu == &direct && schedule != Schedule::Legacy) pace = &directPace;
            if (&gpu == &cuda && schedule == Schedule::Full) pace = &cudaPace;
            if (!gpu.advance(w, p, nudge, pace)) check(false, gpu.error());
            check(w.steps > 0 && !w.use.empty() && gpu.lastMs > 0, "No flow simulated");
        };
        if (k & 1) run(cuda, a), run(direct, b);
        else run(direct, b), run(cuda, a);
        std::printf("  %s %d: %lld steps, %zu tiles, CUDA %.3f ms, DirectCompute %.3f ms\n",
                    k ? "pair" : "warmup", k, a.steps, a.use.size(), cuda.lastMs, direct.lastMs);
        if (schedule == Schedule::Full) check(!cuda.waitMs && !direct.waitMs, "Unexpected pacing at full budget");
        if (schedule != Schedule::Legacy) {
            const auto& g = direct.profile();
            std::printf("  DirectCompute budget %d%%, waited %.3f ms, GPU %.3f ms (%d/%d bursts), %d readbacks, %.1f%% dry tiles skipped\n",
                        percent.load(), direct.waitMs, g.compute, g.valid, g.slices, g.reads,
                        g.sampledTiles ? 100. * g.dryTiles / g.sampledTiles : 0.);
        }
        match &= identical(a, b, !k || match);
        std::fflush(stdout);
        if (k) ct.push_back(cuda.lastMs), dt.push_back(direct.lastMs);
    }
    std::sort(ct.begin(), ct.end());
    std::sort(dt.begin(), dt.end());
    const auto median = [runs](const auto& times) { return (times[(runs - 1) / 2] + times[runs / 2]) * .5; };
    const double c = median(ct), d = median(dt);
    std::printf("  %s median of %d: CUDA %.3f ms, DirectCompute %.3f ms, time ratio %.3f, bitwise %s\n",
                name, runs, c, d, d / c, match ? "identical" : "DIFFERENT");
    return match;
}
}  // namespace

int main(int argc, char** argv) {
    Gpu cuda, direct;
    if (!cuda.open(1)) check(false, cuda.error());
    if (!direct.open(2)) check(false, direct.error());
    std::printf("CUDA: %s\nDirectCompute: %s\n", cuda.adapter(), direct.adapter());
    const bool quick = argc > 1 && !std::strcmp(argv[1], "--quick");
    const auto schedule = argc > 1 && !std::strcmp(argv[1], "--full") ? Schedule::Full :
                          argc > 1 && !std::strcmp(argv[1], "--paced") ? Schedule::Paced : Schedule::Legacy;
    const int first = quick || schedule != Schedule::Legacy ? 2 : 1;
    bool ok = benchmark(cuda, direct, "dry front", 69, 93, false, 1, schedule);
    ok &= benchmark(cuda, direct, "outlet", 69, 93, true, 1, schedule);
    if (!quick && first == argc) ok &= benchmark(cuda, direct, "channel", 512, 512, true, 6, schedule);
    for (int i = first; i < argc; ++i)
        ok &= benchmark(cuda, direct, argv[i], rows, cols, true, quick ? 1 : 6, schedule, survey(argv[i]));
    return ok ? 0 : 1;
}
