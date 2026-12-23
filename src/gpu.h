// One physics worker owns the GPU context and both copies of the active blocks.
#pragma once

namespace erosion { struct GpuPacing; }
namespace erosion::cuda_flow {
enum Slot { H, Q, R, S, M, EXPORT_MASS, REM, Z, LIFT, SPEED, MIX, MIXS, SRC, LEVEL, EDGE, PUSHX, PUSHZ, DRAGX, DRAGZ, STIR, ROLLX, ROLLZ, TARGET,
            C, CM, VX, VZ, PX, PZ, KEEP, SQ, SR, MQ, MR, fields };
constexpr int inputs = C, outputs = Z;
struct Neighbors { int left, right, up, down, northeast, southwest, southeast, northwest; };
struct Slice {
    int pitch, end;
    float dx, dt, vdt, gdt, gdtn2, fastest, lim, band, pull, n2;
    bool nudge, hasLoad;
};
struct Profile {
    // GPU timestamp intervals overlap CPU submission and blocking readback time.
    double compute{}, upload{}, wait{}, pack{}, download{}, sleep{}, longest{};
    double prepare{}, stress{}, turbulence{};
    int valid{}, slices{}, steps{}, reads{};
    unsigned long long reused{}, dryTiles{}, sampledTiles{};
};
struct Pool {
    Profile stats{};
    void* direct{};
    char adapter[128]{};
    float *data{}, *device{};
    Neighbors *adj{}, *table{};
    unsigned *wet{}, *flags{};
    void *stream{}, *event{};
    int capacity{};
    // Host input planes mirror the last DirectCompute download. Only the
    // seven output planes can be modified by the shaders.
    int mirrored{};
    unsigned changed{};
    char failure[192] = "GPU is closed";

    bool open();
    bool reserve(int tiles);
    bool run(Slice p, int resident, int steps);
    bool download(int tiles);
    void release();
    bool fail(const char* operation, int status = 0);
    bool wait();
};
bool directOpen(Pool&);
bool directReserve(Pool&, int);
bool directRun(Pool&, Slice, int, int, bool finalBatch, GpuPacing*);
bool directDownload(Pool&, int);
void directRelease(Pool&);
}  // namespace erosion::cuda_flow

#ifndef __CUDACC__
#include "physics.h"
#include "budget.h"

namespace erosion {
class Gpu {
    cuda_flow::Pool pool;
    std::vector<int> offset;
    void pack(World&, int resident);
    void unpack(World&);
    bool solve(World&, const Params&, bool nudge, GpuPacing*);

  public:
    Gpu() = default;
    Gpu(const Gpu&) = delete;
    Gpu& operator=(const Gpu&) = delete;
    ~Gpu() {
        if (pool.direct) directRelease(pool);
#ifdef RAK_EROSION_CUDA
        else pool.release();
#endif
    }
    // 0 selects CUDA first and retries DirectCompute. Tests can require a specific device API.
    bool open(int choice = 0) {
#ifdef RAK_EROSION_CUDA
        if (choice != 2 && pool.open()) return true;
#endif
        return choice != 1 && (pool.direct || directOpen(pool));
    }
    int backend() const { return pool.direct ? 2 : pool.stream ? 1 : 0; }
    const char* adapter() const { return pool.adapter; }
    bool advance(World&, const Params&, bool nudge, GpuPacing* pace = nullptr);
    const char* error() const { return pool.failure; }
    const cuda_flow::Profile& profile() const { return pool.stats; }
    double lastMs{}, waitMs{};
};

namespace cuda_flow {
inline constexpr int mapping[] = {HE, erosion::Q, erosion::R, erosion::S, erosion::M, OUT_, OUT_REM,
                                  ZE, erosion::LIFT, AZ, ADEP, ADS, erosion::SRC, erosion::LEVEL, erosion::EDGE,
                                  erosion::PUSHX, erosion::PUSHZ, erosion::DRAGX, erosion::DRAGZ, erosion::STIR,
                                  erosion::ROLLX, erosion::ROLLZ};
static_assert(sizeof(mapping) / sizeof(*mapping) == TARGET);
}  // namespace cuda_flow

inline void Gpu::pack(World& w, int resident) {
    const int pitch = pool.capacity * 64;
    // Block zero stands for every missing neighbor. Its high floor closes
    // the face. The front grows before water can reach this wall.
    if (!resident) {
        offset.assign(w.live.size(), 0);
        pool.adj[0] = {};
        for (int j = 0; j < cuda_flow::inputs; ++j)
            std::fill_n(pool.data + j * pitch, 64, j == cuda_flow::Z ? 1e6f : 0.f);
    }
    const bool reuse = pool.direct && !resident && int(w.use.size()) + 1 <= pool.mirrored;
    pool.changed = reuse ? 0u : (1u << cuda_flow::inputs) - 1;
    // A cancelled batch may have changed the device without a download.
    pool.mirrored = 0;
    int next = std::max(1, resident);
    for (int b = 0; b < int(w.live.size()); ++b)
        if (w.live[b] && !offset[b]) offset[b] = 64 * next++;
    const auto get = [&](int r, int c) {
        return r >= 0 && r < w.br && c >= 0 && c < w.bc ? offset[r * w.bc + c] : 0;
    };
    for (int b = 0; b < int(offset.size()); ++b) {
        const int o = offset[b];
        if (!o) continue;
        const int y = b / w.bc, x = b % w.bc;
        pool.adj[o / 64] = {get(y, x - 1), get(y, x + 1), get(y - 1, x), get(y + 1, x), get(y - 1, x + 1), get(y + 1, x - 1), get(y + 1, x + 1), get(y - 1, x - 1)};
        if (o / 64 < resident) continue;
        const int i = w.at(y * 8, x * 8);
        for (int j = 0; j < cuda_flow::TARGET; ++j) {
            float* dst = pool.data + j * pitch + o;
            const float* src = w.f[cuda_flow::mapping[j]] + i;
            // Compare by packed slot, even if the tile order changed. Stop
            // comparing a plane on the first different bit, including -0.
            int r = 0;
            if (!(pool.changed & (1u << j))) {
                while (r < 8 && !std::memcmp(dst + r * 8, src + r * w.stride, 32)) ++r;
                if (r == 8) continue;
                pool.changed |= 1u << j;
            }
            for (; r < 8; ++r) std::memcpy(dst + r * 8, src + r * w.stride, 32);
        }
        for (int r = 0; r < 8; ++r) {
            const int k = i + r * w.stride;
            const V target = _mm256_add_ps(_mm256_load_ps(w.f[SEEN] + k), _mm256_load_ps(w.f[OFFSET] + k));
            auto* dst = pool.data + cuda_flow::TARGET * pitch + o + r * 8;
            if (!(pool.changed & (1u << cuda_flow::TARGET)) && !std::memcmp(dst, &target, 32)) continue;
            pool.changed |= 1u << cuda_flow::TARGET;
            _mm256_storeu_ps(dst, target);
        }
    }
}

inline void Gpu::unpack(World& w) {
    const int pitch = pool.capacity * 64;
    for (int b = 0; b < int(offset.size()); ++b) {
        const int o = offset[b];
        if (!o) continue;
        const int i = w.at(b / w.bc * 8, b % w.bc * 8);
        for (int j = 0; j < cuda_flow::outputs; ++j)
            for (int r = 0; r < 8; ++r)
                std::memcpy(w.f[cuda_flow::mapping[j]] + i + r * w.stride, pool.data + j * pitch + o + r * 8, 32);
        for (int r = i; r < i + 8 * w.stride; r += w.stride)
            _mm256_store_ps(w.f[H] + r, _mm256_add_ps(_mm256_load_ps(w.f[HE] + r), _mm256_load_ps(w.f[LIFT] + r)));
    }
}

inline bool Gpu::solve(World& w, const Params& p, bool nudge, GpuPacing* pace) {
    const int n = substeps(w, p, float(p.tick));
    const float dt = float(p.tick) / n;
    pool.stats.steps = n;
    using Clock = std::chrono::steady_clock;
    const auto elapsed = [](auto when) { return std::chrono::duration<double, std::milli>(Clock::now() - when).count(); };
    int resident = 0;
    for (int k = 0; k < n;) {
        const int tiles = int(w.use.size()) + 1;
        if (tiles > pool.capacity) {
            if (pool.direct) {
                if (!directReserve(pool, tiles)) return false;
            }
#ifdef RAK_EROSION_CUDA
            else if (!pool.reserve(tiles)) return false;
#endif
            // A flood outgrew the buffer. All flow changes still live on
            // the device, so restart from the original state with more room.
            k = resident = 0;
        }
        if (resident < tiles) {
            const auto begin = Clock::now();
            pack(w, resident);
            pool.stats.pack += elapsed(begin);
        }
        const cuda_flow::Slice slice{pool.capacity * 64, tiles * 64, p.dx, dt, dt / p.dx, gravity * dt / p.dx,
                                     gravity * dt * p.n2, .45f * p.dx / dt, std::min(p.share, .7f) * p.dx / dt,
                                     p.band, dt / p.pull, p.n2, nudge, w.hasLoad};
        const int count = std::min(8, n - k);
        // Expand the front only at eight-step boundaries. DirectCompute
        // paces submissions within a batch and reads the mask once.
        if (pace && pace->stop) return false;
        if (pool.direct) {
            const auto begin = Clock::now();
            if (!directRun(pool, slice, resident, count, k + count == n || w.front.empty(), pace)) return false;
            waitMs = pool.stats.sleep;
            if (!pace && elapsed(begin) > 2) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
#ifdef RAK_EROSION_CUDA
        else for (int left = count; left;) {
            if (pace && pace->stop) return false;
            const int steps = pace ? pace->burst(left) : left;
            const auto begin = Clock::now();
            if (!pool.run(slice, resident, steps)) return false;
            resident = tiles;
            left -= steps;
            const double ms = elapsed(begin);
            if (pace) waitMs += pace->pause(ms, steps);
            else if (ms > 2) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
#endif
        resident = tiles;
        k += count;
        if (k < n) expand(w, [&](int b) {
            const int mask = offset[b] / 32;
            return pool.wet[mask] || pool.wet[mask + 1];
        });
    }
    if (pool.direct) {
        const auto begin = Clock::now();
        if (!directDownload(pool, resident)) return false;
        pool.mirrored = resident;
        pool.stats.download += elapsed(begin);
    }
#ifdef RAK_EROSION_CUDA
    else if (!pool.download(resident)) return false;
#endif
    unpack(w);
    w.dt = dt;
    w.steps += n;
    expand(w);
    return true;
}

inline bool Gpu::advance(World& w, const Params& p, bool nudge, GpuPacing* pace) {
    waitMs = 0;
    if (!backend()) return false;
    const auto start = std::chrono::steady_clock::now();
    pool.stats = {};
    const auto now = [] { return std::chrono::steady_clock::now(); };
    const auto since = [&](auto when) { return std::chrono::duration<double, std::milli>(now() - when).count(); };
    refresh(w, nudge);
    layer(w, p);
    pool.stats.prepare = since(start);
    if (!w.use.empty() && !solve(w, p, nudge, pace)) return false;
    const auto beforeStress = now();
    stress(w, p);
    pool.stats.stress = since(beforeStress);
    const auto beforeEddies = now();
    turbulence(w, p);
    pool.stats.turbulence = since(beforeEddies);
    lastMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    w.flowMs += lastMs - waitMs;
    return true;
}
}  // namespace erosion
#endif
