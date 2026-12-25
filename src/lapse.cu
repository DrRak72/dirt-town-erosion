// Every step of the time-lapse erosion on the GPU. Memory holds the active 8x8 tiles, each with all of its planes side by
// side, so that a pass touches few memory pages.
//
// An update is about 200 short passes over the cells, and each one needs the complete result of the one before. A launch
// costs more than such a pass, so one launch runs many of them, and all of its blocks wait for each other in between. That
// needs a cooperative launch, which starts only when the card can hold all the blocks at the same time. On a card without
// it, or with too many tiles for one, each pass is a launch of its own.
#include "lapse.h"
#include <cooperative_groups.h>
#include <cooperative_groups/reduce.h>
#include <cuda_runtime.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <type_traits>
#include <utility>
#undef near  // A Windows header has macros with these names.
#undef far

namespace erosion::lapse {
#define FLOW __device__ __forceinline__
typedef unsigned long long Set;         // One bit for each cell of a tile.
constexpr int crew = 256, most = 128;   // Threads in a block, and the most tiles that a block can work on.
// The tiles of a block, and which of their cells take part in a small step.
struct Share { int tile; Neighbors links; };
__shared__ Share shares[most];
__shared__ Set chosen[most], before[most], special[most];
struct Links {
    const Neighbors* all;
    int tile, slot;  // The tile that this thread works on, and its place in `shares`.
    FLOW Neighbors operator[](int t) const { return t == tile ? shares[slot].links : all[t]; }
};
struct View {
    float* base;
    Links tiles;
    Slice p;
    Pars q;
    Device::Tables t;
    int count;   // Of tiles in use.
    bool plain;  // This cell has no water source, drain, or water too deep for waves.
    FLOW float& operator()(int k, int i) const {
        // All cells without a tile have the same values, so plain cells share one of them instead of reading six planes.
        if (k == SRC || k == LEVEL || k == EDGE || k == LIFT || k == EXPORT_MASS || k == REM) i = plain ? 0 : i;
        return base[size_t(i >> 6) * (planes * 64) + k * 64 + (i & 63)];
    }
};
FLOW float divide(float a, float b) { return a / b; }
#define VIEW View v,
#define ARG v,
#define PARAM v.p
#define TILES v.tiles
#define INDEX
#define KERNEL(name) FLOW void name(View v, int i, unsigned* flags = nullptr)
// The pool of a cell that holds a level, or -1. Sloshing in a pool takes no soil off the map, but a drain takes all of it.
FLOW int poolOf(const View& v, int i) { return v(LEVEL, i) > -1e8f && !(v(SRC, i) > 0) ? int(v(SID, i)) : -1; }
FLOW float drains(const View& v, int i) {
    const int k = poolOf(v, i);
    return k < 0 ? 1 : v.t.pools[k].lost;
}
#define DRAINS(i) drains(v, i)
#define GIVES(i, depth) v(GIVEN, i) += depth
#include "flow.inl"
#define CELLS(name) FLOW void name(const View& v, int i)
#define EACH const int i = 64 + int(blockIdx.x * blockDim.x + threadIdx.x); if (i >= v.p.end) return
#include "lapse_water.inl"
#include "lapse_bed.inl"
#include "lapse_springs.inl"

// ---- Passes
FLOW int nth(Set set, int n) {  // Place of bit `n` among the ones that are set.
    int at = 0;
    for (int half = 32; half; half >>= 1) {
        const int low = __popcll(set & ((1ull << half) - 1));
        if (n >= low) n -= low, set >>= half, at += half;
    }
    return at;
}
// The threads of a launch. Each block has a list of tiles, and shares out their cells among its threads. `only` is the
// one pass that this launch does, or -1 for all of them.
template <int only> struct Crew {
    static constexpr bool together = only < 0;
    View v;
    int pass = 0, tiles = 0, rounds = 1, first = threadIdx.x;
    bool every = true;  // All cells take part.
    FLOW Crew(const View& view) : v(view) {
        v.plain = false, v.tiles.tile = -1;
        if constexpr (together) {
            tiles = blockIdx.x < v.count ? (v.count - 1 - int(blockIdx.x)) / int(gridDim.x) + 1 : 0;
            for (int k = threadIdx.x; k < tiles; k += crew) {
                const int t = v.t.order[blockIdx.x + k * gridDim.x];
                shares[k] = {t, v.tiles.all[t]};
            }
            __syncthreads();
            everywhere();
        }
    }
    FLOW void everywhere() { every = true, rounds = (tiles * 64 + crew - 1) / crew; }
    // Run `go` for each cell that takes part, and `after` once for each thread. Then wait for the other blocks.
    template <class Go, class After> FLOW void operator()(Go go, After after) {
        if constexpr (together) {
            for (int k = 0; k < rounds; ++k) {
                const int spot = every ? threadIdx.x + k * crew : k ? find(threadIdx.x + k * crew) : first;
                if (spot >= tiles * 64) break;
                v.tiles.slot = spot >> 6, v.tiles.tile = shares[spot >> 6].tile;
                go(v.tiles.tile * 64 + (spot & 63));
            }
            after();
            cooperative_groups::this_grid().sync();
        } else if (pass++ == only) {
            const int i = 64 + blockIdx.x * crew + threadIdx.x;
            if (i < v.p.end) go(i);
            after();
        }
    }
    template <class Go> FLOW void operator()(Go go) { (*this)(go, [] {}); }
    FLOW int find(int n) const {
        for (int k = 0; k < tiles; ++k) {
            const int here = __popcll(chosen[k]);
            if (n < here) return k * 64 + nth(chosen[k], n);
            n -= here;
        }
        return most * 64;
    }
    // The cells that have water, or that touch one with water. Only these can change in a small step.
    FLOW Set near(int slot) const {
        const Set* wet = reinterpret_cast<const Set*>(v.t.flags);
        const Neighbors n = shares[slot].links;
        const auto of = [&](int cell) { return wet[cell >> 6]; };
        const Set own = wet[shares[slot].tile], left = of(n.left), right = of(n.right), up = of(n.up), down = of(n.down);
        const Set nw = of(n.northwest), ne = of(n.northeast), sw = of(n.southwest), se = of(n.southeast);
        const Set columns = own | (own << 1 & 0xfefefefefefefefe) | (own >> 1 & 0x7f7f7f7f7f7f7f7f) | (left >> 7 & 0x0101010101010101) | (right << 7 & 0x8080808080808080);
        const auto row = [](Set cells, Set west, Set east) { return (cells | cells << 1 | cells >> 1 | west | east << 7) & 0xff; };
        return columns | columns << 8 | columns >> 8 | row(up >> 56, nw >> 63, ne >> 56 & 1) | row(down & 0xff, sw >> 7 & 1, se & 1) << 56;
    }
    // Choose the cells for a small step. A cell that dries takes part once more, which sets its flows to zero.
    FLOW void choose(bool all) {
        if constexpr (together) {
            for (int k = threadIdx.x >> 5; k < tiles; k += crew / 32) {
                const Set now = near(k) | special[k];
                if (!(threadIdx.x & 31)) chosen[k] = now | before[k], before[k] = now;
            }
            __syncthreads();
            if (all) return everywhere();
            int total = 0;
            for (int k = 0; k < tiles; ++k) total += __popcll(chosen[k]);
            every = false, rounds = (total + crew - 1) / crew, first = find(threadIdx.x);
        }
    }
    FLOW void remember() {
        if constexpr (together) {
            for (int k = threadIdx.x; k < tiles; k += crew) special[k] = reinterpret_cast<const Set*>(v.t.marks)[shares[k].tile], before[k] = 0;
            __syncthreads();
        }
    }
};
// Combine one value from each thread of a block.
template <class T, class Op> FLOW T combine(T x, Op op) {
    namespace cg = cooperative_groups;
    __shared__ T parts[crew / 32];
    x = cg::reduce(cg::tiled_partition<32>(cg::this_thread_block()), x, op);
    if (!(threadIdx.x & 31)) parts[threadIdx.x >> 5] = x;
    __syncthreads();
    x = parts[0];
    for (int k = 1; k < crew / 32; ++k) x = op(x, parts[k]);
    return x;
}
// A word with a bit for each cell of the warp, which has one half of a tile while all cells take part.
FLOW void note(unsigned* words, int i, bool x) {
    const unsigned bits = __ballot_sync(~0u, x);
    if (!(i & 31)) words[i >> 5] = bits;
}
// What substeps() needs to choose the time step of the next update. The counts share a word, with 21 bits each.
struct Gauge {
    float deep = .1f, rush = 0;
    Set fast = 0;
    FLOW void depth(const View& v, int i) { deep = fmaxf(deep, nextDepth(v, i)); }
    FLOW void deepest(const View& v) {
        const int bits = combine(__float_as_int(deep), cooperative_groups::greater<int>());
        if (!threadIdx.x) atomicMax(reinterpret_cast<int*>(&v.t.pace->deep), bits);
    }
    FLOW void limit(const View& v) { rush = v.q.rush * v.q.dx / fminf(.5f * v.q.dx / sqrtf(gravity * v.t.pace->deep), v.q.dtmax * v.q.dx); }
    FLOW void speed(const View& v, int i) {
        const float speed = nextSpeed(v, i);
        fast += Set(speed > .3f) | Set(speed > rush) << 21 | Set(speed > 2 * rush) << 42;
    }
    FLOW void count(const View& v) {
        const Set sum = combine(fast, cooperative_groups::plus<Set>());
        if (!threadIdx.x && sum) atomicAdd(&v.t.pace->moving, unsigned(sum & 0x1fffff)), atomicAdd(&v.t.pace->over1, unsigned(sum >> 21 & 0x1fffff)), atomicAdd(&v.t.pace->over2, unsigned(sum >> 42));
    }
};
FLOW void restart(const View& v) {
    if (blockIdx.x + threadIdx.x == 0) *v.t.pace = {.1f, 0, 0, 0, 0}, v.t.flags[0] = v.t.flags[1] = 0;
}

// The small steps from `from` to `to`, with the preparation before the first one, and the forces on the bed after the last.
constexpr int waterStart = 2, waterStep = 6, waterEnd = 9;
template <int only> __global__ void waterPasses(View view, Span s) {
    Crew<only> run(view);
    const View& v = run.v;
    if (!s.from || !run.together) {
        run([&](int i) { layerCells(v, i); });
        run([&](int i) {
            layerFaces(v, i);
            start(v, i);
            if (v(LEVEL, i) > -1e8f) v(GIVEN, i) = 0;
            note(v.t.flags, i, v(H, i) >= .002f);
            note(v.t.marks, i, v(SRC, i) != 0 || v(LEVEL, i) > -1e8f || v(LIFT, i) != 0 || v(EDGE, i) > 0);
        }, [&] { restart(v); });
    }
    run.remember();
    for (int k = s.from; k < s.to; ++k) {
        run.choose(k == s.from);
        run([&](int i) { momentum(v, i); });
        run([&](int i) { friction(v, i); });
        run([&](int i) { budget(v, i); });
        run([&](int i) { flux(v, i); });
        run([&](int i) { diagonal(v, i); });
        run([&](int i) {
            run.v.plain = run.together && !(special[v.tiles.slot] >> (i & 63) & 1);
            const bool before = v(H, i) >= .002f;
            update(v, i);
            run.v.plain = false;
            if ((v(H, i) >= .002f) != before) atomicXor(&v.t.flags[i >> 5], 1u << (i & 31));
        });
        if (!run.together) break;
    }
    if (s.to < s.steps) return;
    run.everywhere();
    Gauge gauge;
    run([&](int i) {
        finished(v, i), stressCells(v, i), currents(v, i), gauge.depth(v, i);
        if (!isfinite(v(H, i) + v(S, i) + v(M, i) + v(Q, i) + v(R, i) + v(EXPORT_MASS, i) + v(REM, i))) v.t.pace->broken = 1;
    }, [&] { gauge.deepest(v); });
    gauge.limit(v);
    run([&](int i) { seamsAndBends(v, i), gauge.speed(v, i); }, [&] { gauge.count(v); });
    for (int turn : {0, 1, 0, 1}) run([&](int i) { sweepCells(v, i, turn); });
    run([&](int i) { forces(v, i), spiral(v, i); });
    run([&](int i) { spiralForce(v, i); });
    run([&](int i) {
        pushes(v, i);
        if (s.survey) note(v.t.wet, i, needed(v, i));
    });
}
// A round of slides is as much as falls in real time during an update, so `slides` is how many times faster the bed is.
// In a launch for one pass, it's the number of the round instead.
constexpr int slideStart = 8, slideEnd = 12, bedCount = 14;
template <int only> __global__ void bedPasses(View view, int slides) {
    Crew<only> run(view);
    const View& v = run.v;
    run([&](int i) { poolCells(v, i); });
    run([](int) {}, [&] { if (!blockIdx.x && !threadIdx.x) sumPools(v); });
    run([&](int i) { upstreamCells(v, i); });
    run([&](int i) { mixFaces(v, i); });
    run([&](int i) { mixCells(v, i), planDrains(v, i), soak(v, i); });
    run([&](int i) { planBanks(v, i); });
    run([&](int i) { planShares(v, i); });
    run([&](int i) { planCells(v, i); });
    for (int turn = 0; turn < (run.together ? slides : 1); ++turn) {
        run([&](int i) { slideOffers(v, i, run.together ? !turn : !slides); });
        run([&](int i) { slideRoom(v, i); });
        run([&](int i) { slideOut(v, i); });
        run([&](int i) { slideMoves(v, i); });
    }
    run([&](int i) { applyCells(v, i), note(v.t.marks, i, overdue(v, i)); });
    run([&](int i) {
        if (reinterpret_cast<const Set*>(v.t.marks)[i >> 6]) commitCells(v, i);
        derived(v, i);
        note(v.t.wet, i, needed(v, i));
    });
}
// What the end of an update leaves for the next one, after a change from outside.
constexpr int surveyCount = 3;
template <int only> __global__ void surveyPasses(View view) {
    Crew<only> run(view);
    const View& v = run.v;
    Gauge gauge;
    run([&](int i) { derived(v, i), note(v.t.wet, i, needed(v, i)); }, [&] { restart(v); });
    run([&](int i) { gauge.depth(v, i); }, [&] { gauge.deepest(v); });
    gauge.limit(v);
    run([&](int i) { gauge.speed(v, i); }, [&] { gauge.count(v); });
}

// ---- Memory, transfers, and the order of the launches
#define CHECK(call) do { const cudaError_t status = (call); if (status != cudaSuccess) return fail(#call, status); } while (0)
#define WORK static_cast<cudaStream_t>(stream)
// CUDA refuses a launch without blocks, but a dry map has no tiles.
#define BLOCKS(size) std::max(1, (end * 64 - 64 + (size) - 1) / (size))
#define ON(kernel) kernel<<<BLOCKS(128), 128, 0, WORK>>>
#define VIEWS slice.end = end * 64; const View v{device, {gpu.tiles}, slice, pars, gpu, count, false}
// Run every pass of a kernel in one launch, whose blocks wait for each other.
template <class... Types> static cudaError_t launch(void (*kernel)(Types...), int blocks, cudaStream_t stream, Types... values) {
    cudaLaunchAttribute together{};
    together.id = cudaLaunchAttributeCooperative, together.val.cooperative = 1;
    cudaLaunchConfig_t config{};
    config.gridDim = blocks, config.blockDim = crew, config.stream = stream, config.attrs = &together, config.numAttrs = 1;
    return cudaLaunchKernelEx(&config, kernel, values...);
}
template <int first, class Go, int... k> static void each(std::integer_sequence<int, k...>, Go go) { (go(std::integral_constant<int, first + k>()), ...); }
// Run passes number `first` to `first + count - 1` in launches of their own.
#define APART(kernel, first, count, ...) \
    each<first>(std::make_integer_sequence<int, count>(), [&](auto k) { \
        kernel<decltype(k)::value><<<BLOCKS(crew), crew, 0, WORK>>>(__VA_ARGS__); \
    })
#define TOHOST(name, count) CHECK(cudaMemcpyAsync(host.name, gpu.name, size_t(count) * sizeof(*host.name), cudaMemcpyDeviceToHost, WORK))
#define TOGPU(name, count) CHECK(cudaMemcpyAsync(gpu.name, host.name, size_t(count) * sizeof(*host.name), cudaMemcpyHostToDevice, WORK))
bool Device::fail(const char* what, int status) {
    std::snprintf(failure, sizeof failure, "%.160s (%s)", what, cudaGetErrorString(cudaError_t(status)));
    cudaGetLastError();  // Another river on this card must not report this error as its own.
    return false;
}
struct Blanks { float values[planes]; };
__global__ void blankTiles(float* base, Blanks blanks) {
    for (int k = threadIdx.x; k < planes * 64; k += blockDim.x) base[size_t(blockIdx.x) * (planes * 64) + k] = blanks.values[k / 64];
}
bool Device::open(int tiles) {
    // Fails on a card that can't run this file's machine code.
    cudaFuncAttributes attributes{};
    CHECK(cudaFuncGetAttributes(&attributes, waterPasses<-1>));
    int low, high;
    CHECK(cudaDeviceGetStreamPriorityRange(&low, &high));
    cudaStream_t work{};
    CHECK(cudaStreamCreateWithPriority(&work, cudaStreamNonBlocking, low));
    stream = work;
    // Blocks that wait for each other must all fit on the card at the same time.
    int card, cooperative, processors, blocks[3];
    CHECK(cudaGetDevice(&card));
    CHECK(cudaDeviceGetAttribute(&cooperative, cudaDevAttrCooperativeLaunch, card));
    CHECK(cudaDeviceGetAttribute(&processors, cudaDevAttrMultiProcessorCount, card));
    CHECK(cudaOccupancyMaxActiveBlocksPerMultiprocessor(&blocks[0], waterPasses<-1>, crew, 0));
    CHECK(cudaOccupancyMaxActiveBlocksPerMultiprocessor(&blocks[1], bedPasses<-1>, crew, 0));
    CHECK(cudaOccupancyMaxActiveBlocksPerMultiprocessor(&blocks[2], surveyPasses<-1>, crew, 0));
    teams = cooperative && !apart ? processors * *std::min_element(blocks, blocks + 3) : 0;
    constexpr size_t MiB = 1024 * 1024, perTile = size_t(planes) * 256;
    size_t free, total;
    CHECK(cudaMemGetInfo(&free, &total));
    const size_t budget = std::min(768 * MiB, free - std::min(free, reserve));
    capacity = int(std::min(size_t(tiles), budget / perTile));
    if (capacity < 256 && capacity < tiles) {
        std::snprintf(failure, sizeof failure, "Not enough free video memory");
        return false;
    }
    const size_t bytes = size_t(capacity) * perTile;
    CHECK(cudaMalloc(&device, bytes));
    CHECK(cudaMallocHost(&pin, size_t(capacity) * 256));
    CHECK(cudaMalloc(&packed, size_t(capacity) * 256));
    const auto lay = [&](char* base, Tables& t) {
        char* at = base;
        const auto take = [&](auto*& p, size_t count) {
            p = reinterpret_cast<std::remove_reference_t<decltype(p)>>(at);
            at += (count * sizeof(*p) + 255) / 256 * 256;
        };
        take(t.tiles, capacity), take(t.where, capacity), take(t.order, capacity), take(t.flags, 2 * size_t(capacity)), take(t.marks, 2 * size_t(capacity));
        take(t.pace, 1), take(t.wet, 2 * size_t(capacity)), take(t.changed, 1), take(t.courses, maxSprings);
        take(t.roots, 2 * maxSprings), take(t.rows, maxSprings), take(t.shares, maxSprings), take(t.pools, maxSprings), take(t.fed, maxSprings);
        take(t.slots, maxBatch), take(t.batch, size_t(maxBatch) * planes * 64);
        return size_t(at - base);
    };
    const size_t size = lay(nullptr, host);
    CHECK(cudaMalloc(&tablesGpu, size));
    CHECK(cudaMallocHost(&tablesHost, size));
    std::memset(tablesHost, 0, size);
    lay(static_cast<char*>(tablesHost), host), lay(static_cast<char*>(tablesGpu), gpu);
    CHECK(cudaMemsetAsync(gpu.fed, 0, maxSprings * sizeof *gpu.fed, WORK));
    // Everything without a tile is a dry wall.
    Blanks blanks;
    for (int k = 0; k < planes; ++k) blanks.values[k] = blank(k);
    blankTiles<<<capacity, 256, 0, WORK>>>(device, blanks);
    if (!wait()) return false;
    std::fill_n(host.where, capacity, -1);
    return true;
}
void Device::close() {
    if (stream) cudaStreamSynchronize(WORK);
    if (device) cudaFree(device);
    if (pin) cudaFreeHost(pin);
    if (packed) cudaFree(packed);
    if (tablesGpu) cudaFree(tablesGpu);
    if (tablesHost) cudaFreeHost(tablesHost);
    if (stream) cudaStreamDestroy(WORK);
    device = pin = packed = nullptr, tablesGpu = tablesHost = stream = nullptr;
}
bool Device::wait() {
    // This keeps a processor core busy. An event that lets the thread sleep would make each update almost 1 ms longer.
    CHECK(cudaGetLastError());
    CHECK(cudaStreamSynchronize(WORK));
    return true;
}
bool Device::links() {
    TOGPU(tiles, end);
    TOGPU(where, end);
    return wait();
}
bool Device::sort() {
    TOGPU(order, count);
    return true;
}
__global__ void copyPlane(View v, float* packed, int k, bool out) {
    EACH;
    if (out) packed[i] = v(k, i); else v(k, i) = packed[i];
}
bool Device::send(int plane) {
    VIEWS;
    CHECK(cudaMemcpyAsync(packed + 64, pin + 64, size_t(end - 1) * 256, cudaMemcpyHostToDevice, WORK));
    ON(copyPlane)(v, packed, plane, false);
    return wait();
}
bool Device::fetch(int plane) {
    VIEWS;
    ON(copyPlane)(v, packed, plane, true);
    CHECK(cudaMemcpyAsync(pin + 64, packed + 64, size_t(end - 1) * 256, cudaMemcpyDeviceToHost, WORK));
    return wait();
}
__global__ void copyTiles(View v, float* batch, const int* slots, int count, bool out) {
    const int n = blockIdx.x * blockDim.x + threadIdx.x, tile = n / 64;
    if (tile >= count) return;
    const int i = slots[tile] * 64 + n % 64;
    for (int k = 0; k < planes; ++k) {
        float& there = batch[size_t(tile) * planes * 64 + k * 64 + n % 64];
        if (out) there = v(k, i); else v(k, i) = there;
    }
}
bool Device::scatter(int tiles) {
    VIEWS;
    TOGPU(slots, tiles);
    TOGPU(batch, tiles * planes * 64);
    copyTiles<<<(tiles * 64 + 127) / 128, 128, 0, WORK>>>(v, gpu.batch, gpu.slots, tiles, false);
    return wait();
}
bool Device::gather(int tiles) {
    VIEWS;
    TOGPU(slots, tiles);
    copyTiles<<<(tiles * 64 + 127) / 128, 128, 0, WORK>>>(v, gpu.batch, gpu.slots, tiles, true);
    TOHOST(batch, tiles * planes * 64);
    return wait();
}
bool Device::together() const { return teams && count <= teams * most; }
bool Device::survey() {
    VIEWS;
    if (together()) CHECK(launch(surveyPasses<-1>, teams, WORK, v));
    else APART(surveyPasses, 0, surveyCount, v);
    return finish();
}
bool Device::water(Span s) {
    VIEWS;
    if (together()) CHECK(launch(waterPasses<-1>, teams, WORK, v, s));
    else {
        if (!s.from) APART(waterPasses, 0, waterStart, v, s);
        for (int k = s.from; k < s.to; ++k) APART(waterPasses, waterStart, waterStep, v, s);
        if (s.to == s.steps) APART(waterPasses, waterStart + waterStep, waterEnd, v, s);
    }
    return true;
}
bool Device::bed() {
    VIEWS;
    const int slides = std::max(1, int(pars.fast + .5f));
    if (together()) CHECK(launch(bedPasses<-1>, teams, WORK, v, slides));
    else {
        APART(bedPasses, 0, slideStart, v, 0);
        for (int turn = 0; turn < slides; ++turn) APART(bedPasses, slideStart, slideEnd - slideStart, v, turn);
        APART(bedPasses, slideEnd, bedCount - slideEnd, v, 0);
    }
    return true;
}
bool Device::finish() {
    TOHOST(pace, 1);
    TOHOST(wet, 2 * size_t(end));
    if (!wait()) return false;
    if (!host.pace->broken) return true;
    std::snprintf(failure, sizeof failure, "CUDA returned nonfinite flow");
    return false;
}
bool Device::trace() {
    VIEWS;
    for (int relaxing : {0, 1}) {
        CHECK(cudaMemsetAsync(gpu.flags, 1, end * sizeof(unsigned), WORK));
        do {
            CHECK(cudaMemsetAsync(gpu.changed, 0, sizeof *gpu.changed, WORK));
            for (int k = 0; k < 16; ++k) for (int turn : {0, 1}) traceTiles<<<end - 1, 64, 0, WORK>>>(v, gpu.changed, gpu.flags, turn, relaxing);
            TOHOST(changed, 1);
            if (!wait()) return false;
        } while (*host.changed);
    }
    return true;
}
bool Device::join(int springs) {
    VIEWS;
    int* roots = host.roots;
    for (int k = 0; k < springs; ++k) roots[k] = k;
    for (bool more = springs > 0; more;) {
        std::copy_n(roots, springs, roots + springs);
        TOGPU(roots, 2 * springs);
        ON(joinCells)(v, gpu.roots, gpu.roots + springs);
        TOHOST(roots, 2 * springs);
        if (!wait()) return false;
        more = false;
        for (int k = 0; k < springs; ++k)
            if (const int found = roots[springs + k]; found < roots[k]) roots[roots[k]] = std::min(roots[roots[k]], found), more = true;
        for (int k = 0; k < springs; ++k) while (roots[roots[k]] != roots[k]) roots[k] = roots[roots[k]];
    }
    return true;
}
bool Device::course(int rivers, int springs) {
    VIEWS;
    TOGPU(rows, springs);
    CHECK(cudaMemsetAsync(gpu.courses, 0, rivers * sizeof(Course), WORK));
    ON(courseCells)(v, gpu.rows, gpu.courses);
    TOHOST(courses, rivers);
    return wait();
}
bool Device::sendShares(int springs) {
    TOGPU(shares, springs);
    return wait();
}
bool Device::clearPools() {
    CHECK(cudaMemsetAsync(gpu.pools, 0, maxSprings * sizeof *gpu.pools, WORK));
    return wait();
}
bool Device::takeFed(int springs) {
    TOHOST(fed, springs);
    CHECK(cudaMemsetAsync(gpu.fed, 0, springs * sizeof *gpu.fed, WORK));
    return wait();
}
}  // namespace erosion::lapse
