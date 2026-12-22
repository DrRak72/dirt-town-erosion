// DirectCompute workload with Valley's observed active block count, no save data.
// Build with direct.cpp. Argument 1 = output file, 2 = budget, 3 = number of advances.
#define RAK_BENCHMARK
#include "gpu.cpp"


int main(int argc, char** argv) {
    CHECK(argc >= 2);
    FILE* file = std::fopen(argv[1], "wb");
    CHECK(file);
    Gpu gpu;
    CHECK(gpu.open(2));
    Params p = defaults(20);
    p.dx = .25f;
    const int budget = argc > 2 ? std::atoi(argv[2]) : 100;
    const int repeats = argc > 3 ? std::atoi(argv[3]) : 3;
    CHECK(budget >= 10 && budget <= 100 && repeats > 0);
    std::printf("%s, budget %d%%\n", gpu.adapter(), budget);
    // Compare every cell after each advance, including wet-front growth and
    // reuse of the large device buffers for a smaller site.
    for (int mode : {0, 1, 2, 3}) {
        World w(mode == 0 || mode == 3 ? 104 * 8 : 80, mode == 0 || mode == 3 ? 143 * 8 : 104);
        seed(w, mode == 1);
        if (mode == 3) {
            // Narrow channels spaced three tiles apart. A dry halo can
            // become wet during the advance, including across tile edges.
            for (int y = 0; y < w.rows; ++y)
                for (int x = 0; x < w.cols; ++x) {
                    const int i = w.at(y, x);
                    const int bank = std::abs(x % 24 - 11);
                    w.f[Z][i] = 9.f - .003f * y + .09f * std::max(0, bank - 1);
                    const float h = bank <= 1 ? .25f : 0.f;
                    w.f[H][i] = w.f[SEEN][i] = h;
                    w.f[OFFSET][i] = w.f[Q][i] = 0;
                    w.f[R][i] = y + 1 < w.rows ? h * .02f : 0;
                    w.f[S][i] = h * .001f;
                    w.f[M][i] = h * .002f;
                }
            w.mark();
            w.prime();
        }
        if (!mode) {
            for (int y = 0; y < w.rows; ++y)
                for (int x = 0; x < w.cols; ++x) {
                    const int i = w.at(y,x);
                    w.f[H][i] = .25f + .002f * (x % 90) + .001f * (y % 110);
                    w.f[SEEN][i] = w.f[H][i];
                    w.f[OFFSET][i] = 0;
                    w.f[S][i] = .001f;
                    w.f[M][i] = .002f;
                    w.f[Q][i] *= .05f;
                    w.f[R][i] *= .05f;
                }
            w.mark();
            w.prime();
        }
        for (int r = 0; r < repeats; ++r) {
            const auto before = w.steps;
#ifndef BASELINE
            gpu.setBudget(budget);
#endif
            CHECK(gpu.advance(w, p, true));
            std::printf("case %d pass %d blocks %zu steps %lld wall %.2f ms", mode, r, w.use.size(), w.steps-before, gpu.lastMs);
#ifndef BASELINE
            const auto t = gpu.profile();
            CHECK(t.reads == (t.steps + 7) / 8);
            CHECK(t.sampledTiles > 0 && t.dryTiles <= t.sampledTiles);
            if (mode == 3 && !r) CHECK(t.dryTiles > 0);
            std::printf(" dry %.1f%%", 100. * t.dryTiles / t.sampledTiles);
            if (mode == 0 && r > 0) CHECK(t.reused > 0);
            std::printf(" reads %d reusedMB %.2f", t.reads, double(t.reused) / 1e6);
            std::printf(" prepare %.2f stress %.2f turbulence %.2f maxBurst %.2f", t.prepare, t.stress, t.turbulence, t.longest);
            std::printf(" kernel %.2f upload %.2f wait %.2f pack %.2f download %.2f rest %.2f sleeps %.2f queries %d/%d",
                t.compute, t.upload, t.wait, t.pack, t.download, t.other, t.sleep, t.valid, t.slices);
#endif
            std::puts("");
            std::fflush(stdout);
            CHECK(std::fwrite(&w.steps, sizeof w.steps, 1, file) == 1);
            CHECK(std::fwrite(&w.dt, sizeof w.dt, 1, file) == 1);
            for (int f : {H, HE, Q, R, S, M, OUT_, OUT_REM, TAU, KT, FALL, TE, EDDY, GAP, DROP, SPIN, ROUGH, PUSHX, PUSHZ, DRAGX, DRAGZ, STIR, ROLLX, ROLLZ})
                CHECK(std::fwrite(w.f[f], sizeof(float), w.size(), file) == w.size());
        }
    }
    CHECK(!std::fclose(file));
}
