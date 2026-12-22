// The six passes mirror physics.h. Contract only the operations that use FMA
// on the CPU. Automatic contraction here would amplify differences at dry banks.
#include "gpu.h"
#include <cuda_runtime.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <thread>

namespace erosion::cuda_flow {
struct View {
    float* base;
    const Neighbors* tiles;
    Slice p;
    __device__ __forceinline__ float& operator()(int k, int i) const { return base[k * p.pitch + i]; }
    __device__ __forceinline__ Neighbors neighbors(int i) const {
        const Neighbors b = tiles[i >> 6];
        int n = i & 63, x = n & 7, y = n >> 3;
        int l = x ? i - 1 : b.left + n + 7, r = x != 7 ? i + 1 : b.right + n - 7;
        int a = y ? i - 8 : b.up + n + 56, d = y != 7 ? i + 8 : b.down + n - 56;
        int ne = x != 7 ? a + 1 : (y ? r - 8 : b.northeast + 56);
        int sw = x ? d - 1 : (y != 7 ? l + 8 : b.southwest + 7);
        int se = x != 7 ? d + 1 : (y != 7 ? r + 8 : b.southeast);
        return {l, r, a, d, ne, sw, se};
    }
};
__device__ float upstream(float a, float b, float za, float zb, float v) {
    const float crest = fmaxf(za, zb);
    return fmaxf(0.f, v < 0 ? b - (crest - zb) : a - (crest - za));
}
__device__ float icb(float x) {
    const int bits = __float2int_rn(__int2float_rn(__float_as_int(x)) * (1.f / 3));
    float y = __int_as_float(0x54a2fa8c - bits);
#pragma unroll
    for (int k = 0; k < 2; k++) y = (y * (1.f / 3)) * __fmaf_rn(-x, (y * y) * y, 4.f);
    return y;
}
__device__ float limited(float a, float bound) {
    return fminf(bound, fmaxf(-bound, a));
}
__device__ float velocity(View v, int i, int j, int q) {
    const float d = upstream(v(H, i), v(H, j), v(Z, i), v(Z, j), v(q, i));
    return d >= .002f ? limited(v(q, i) / d, v.p.fastest) : 0;
}
__global__ void start(View v) {
    int i = 64 + blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= v.p.end) return;
    Neighbors n = v.neighbors(i);
    v(VX, i) = velocity(v, i, n.right, Q);
    v(VZ, i) = velocity(v, i, n.down, R);
    const float full = v(H, i) + v(LIFT, i);
    v(C, i) = full > 1e-5f ? v(S, i) * v(SPEED, i) / full : 0;
    v(CM, i) = full > 1e-5f ? v(M, i) / full : 0;
}
__device__ __forceinline__ float advect(View v, int i, int back, int ahead, int lo, int hi, int corner, int far, int q, int cross, int u, int push) {
    const float here = v(u, i), flux = v(q, i);
    const float from = fmaxf(0.f, v(q, back) + flux), to = -fminf(0.f, flux + v(q, ahead));
    const float sideA = v(cross, lo) + v(cross, corner), sideB = v(cross, i) + v(cross, ahead), own = v(STIR, i) + v(STIR, ahead);
    const float tradeA = fmaxf(0.f, __fmaf_rn(-.5f, fabsf(sideA), fminf(own, v(STIR, lo) + v(STIR, corner))));
    const float tradeB = fmaxf(0.f, __fmaf_rn(-.5f, fabsf(sideB), fminf(own, v(STIR, hi) + v(STIR, far))));
    const float up = fmaxf(0.f, sideA) + tradeA, down = tradeB - fminf(0.f, sideB);
    const float incoming = (from + to) + (up + down);
    const float along = __fmaf_rn(from, v(u, back), to * v(u, ahead));
    const float across = __fmaf_rn(up, v(u, lo), down * v(u, hi));
    const float net = __fmaf_rn(-incoming, here, along + across);
    const float a = v(H, i), b = v(H, ahead), za = v(Z, i), zb = v(Z, ahead);
    const float depth = fmaxf(fmaxf(.004f, incoming * v.p.vdt), a + b);
    const float speed = __fmaf_rn(v.p.vdt / depth, net, here);
    const float head = (a - b) + (za - zb), drop = fmaxf(-(b + v(LIFT, ahead)), fminf(a + v(LIFT, i), head));
    const float next = __fmaf_rn(v.p.gdt, drop + v(push, i), speed);
    return upstream(a, b, za, zb, next) >= .002f ? limited(next, v.p.fastest) : 0;
}
__global__ void momentum(View v) {
    int i = 64 + blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= v.p.end) return;
    Neighbors n = v.neighbors(i);
    if (v(H, i) + v(H, n.right) + v(H, n.down) == 0) {
        v(PX, i) = v(PZ, i) = 0;
        return;
    }
    v(PX, i) = advect(v, i, n.left, n.right, n.up, n.down, n.northeast, n.southeast, Q, R, VX, PUSHX);
    v(PZ, i) = advect(v, i, n.up, n.down, n.left, n.right, n.southwest, n.southeast, R, Q, VZ, PUSHZ);
}
__device__ __forceinline__ void slow(View v, int i, int ahead, int side, int diagonal, int pred, int cross, int u, int q, int resist) {
    const float speed = v(pred, i);
    if (speed == 0) {
        v(u, i) = v(q, i) = 0;
        return;
    }
    const float trans = .25f * ((v(cross, i) + v(cross, ahead)) + (v(cross, side) + v(cross, diagonal)));
    const float norm = sqrtf(__fmaf_rn(speed, speed, trans * trans));
    const float a = v(H, i), b = v(H, ahead), za = v(Z, i), zb = v(Z, ahead);
    const float face = fmaxf(a - fmaxf(zb - za, 0.f), b - fmaxf(za - zb, 0.f));
    const float depth = fmaxf(.002f, fminf(face, .5f * (a + b)));
    const float y = icb(depth), y2 = y * y, y4 = y2 * y2;
    const float rough = __fmaf_rn(v.p.gdtn2, v(resist, i), v.p.gdtn2);
    const float factor = __fmaf_rn(4.f * (rough * y4), norm, 1.f);
    const float speed2 = (speed + speed) / (1 + sqrtf(factor));
    v(u, i) = speed2;
    v(q, i) = speed2 * upstream(a, b, za, zb, speed);
}
__global__ void friction(View v) {
    int i = 64 + blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= v.p.end) return;
    const Neighbors n = v.neighbors(i);
    slow(v, i, n.right, n.up, n.northeast, PX, PZ, VX, Q, DRAGX);
    slow(v, i, n.down, n.left, n.southwest, PZ, PX, VZ, R, DRAGZ);
}
__global__ void budget(View v) {
    int i = 64 + blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= v.p.end) return;
    const Neighbors n = v.neighbors(i);
    const float outgoing = (fmaxf(0.f, v(Q, i)) - fminf(0.f, v(Q, n.left))) + (fmaxf(0.f, v(R, i)) - fminf(0.f, v(R, n.up)));
    v(KEEP, i) = fminf(1.f, v.p.lim * v(H, i) / fmaxf(1e-9f, outgoing));
    // Where sand outruns the water, thin it so that a cell keeps a fifth of it for the drift sideways.
    v(C, i) *= fminf(1.f, .79f * v(S, i) / fmaxf(1e-12f, v.p.vdt * outgoing * v(KEEP, i) * v(C, i)));
}
__device__ __forceinline__ void faceFlux(View v, int i, int j, int q, int u, int sand, int mud, float roll) {
    int donor = v(q, i) < 0 ? j : i;
    float f = v(q, i) * v(KEEP, donor);
    v(q, i) = f;
    v(u, i) *= v(KEEP, donor);
    v(sand, i) = __fmaf_rn(f, v(C, donor), roll * v(S, roll < 0 ? j : i));
    v(mud, i) = f * v(CM, donor);
}
__global__ void flux(View v) {
    int i = 64 + blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= v.p.end) return;
    const Neighbors n = v.neighbors(i);
    const bool moving = v(Q, i) != 0 || v(R, i) != 0;
    faceFlux(v, i, n.right, Q, VX, SQ, MQ, moving ? v(ROLLX, i) : 0.f);
    faceFlux(v, i, n.down, R, VZ, SR, MR, moving ? v(ROLLZ, i) : 0.f);
}
__device__ float through(float a, float b) {
    return a > 0 ? fmaxf(0.f, fminf(a, b)) : fminf(0.f, fmaxf(a, b));
}
__device__ __forceinline__ void turn(View v, Neighbors n, int i, int a, int fx, int fz, int mix, float x, float z, float common,
                                     float quarter, float factor) {
    const float diag = fminf(common, fmaxf(0.f, __fmaf_rn(-factor, v(mix, i), quarter)));
    if (diag == 0) return;
    const float dx = diag * (v(a, z < 0 ? n.down : n.up) - v(a, i));
    const float dz = diag * (v(a, x < 0 ? n.right : n.left) - v(a, i));
    // Each correction belongs to its upstream donor, so no two threads
    // update the same face. Positive and negative flow are exclusive.
    if (x < 0)
        v(fx, n.left) -= dx;
    else
        v(fx, i) += dx;
    if (z < 0)
        v(fz, n.up) -= dz;
    else
        v(fz, i) += dz;
}
__global__ void diagonal(View v) {
    int i = 64 + blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= v.p.end) return;
    Neighbors n = v.neighbors(i);
    const float x = through(v(Q, n.left), v(Q, i)), z = through(v(R, n.up), v(R, i));
    const float a = fabsf(x), b = fabsf(z), common = .5f * fminf(a, b);
    if (common == 0) return;
    const float quarter = .25f * (a + b), norm = __fmaf_rn(a, a, b * b), factor = norm / fmaxf(1e-12f, 2.f * (a * b));
    turn(v, n, i, C, SQ, SR, MIXS, x, z, common, quarter, factor);
    turn(v, n, i, CM, MQ, MR, MIX, x, z, common, quarter, factor);
}
__global__ void update(View v, unsigned* flags) {
    int i = 64 + blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= v.p.end) return;
    auto n = v.neighbors(i);
    const float dv = (__fmaf_rn(v.p.dx, v(SRC, i), v(Q, n.left)) + v(R, n.up)) - (v(Q, i) + v(R, i));
    const float ds = (v(SQ, n.left) + v(SR, n.up)) - (v(SQ, i) + v(SR, i));
    const float dm = (v(MQ, n.left) + v(MR, n.up)) - (v(MQ, i) + v(MR, i));
    float h = __fmaf_rn(v.p.vdt, dv, v(H, i)), sand = fmaxf(0.f, __fmaf_rn(v.p.vdt, ds, v(S, i))),
          mud = fmaxf(0.f, __fmaf_rn(v.p.vdt, dm, v(M, i)));
    const float lift = v(LIFT, i), error = (v(TARGET, i) - lift) - h;
    if (v.p.nudge && fabsf(error) > v.p.band) h += error * v.p.pull;
    h = fmaxf(0.f, h);
    const float e = v(EDGE, i), lv = v(LEVEL, i);
    if (e > 0 || lv > -1e8f) {
        const float full = h + lift;
        float lose = 0;
        if (e > 0 && full > .002f) lose = fminf(full * cbrtf(full * full) * sqrtf(e / v.p.n2) * v.p.dt / v.p.dx, .25f * h);
        if (lv > -1e8f) {
            const float want = fmaxf(0.f, lv - v(Z, i));
            if (want < h)
                lose = fmaxf(lose, h - want);
            else
                h = want;
        }
        if (lose > 0 && full > 0) {
            const float ratio = fminf(1.f, lose / full), a = ratio * sand * (lv > -1e8f ? 1.f : v(SPEED, i)), b = ratio * mud;
            sand -= a;
            mud -= b;
            h -= fminf(lose, h);
            double sum = (double(v(EXPORT_MASS, i)) + v(REM, i)) + (double(a) + b);
            v(EXPORT_MASS, i) = float(sum);
            v(REM, i) = float(sum - double(v(EXPORT_MASS, i)));
        }
    }
    v(H, i) = h;
    v(S, i) = sand;
    v(M, i) = mud;
    const float full = h + lift;
    v(C, i) = full > 1e-5f ? sand * v(SPEED, i) / full : 0;
    v(CM, i) = full > 1e-5f ? mud / full : 0;

    // Each active tile occupies exactly two whole warps. Send only their
    // bit masks to the worker until all substeps are ready to publish.
    if (flags) {
        const unsigned mask = __ballot_sync(0xffffffffu, h >= .002f);
        if ((i & 31) == 0) flags[i >> 5] = mask;
        if (!isfinite(h + sand + mud + v(Q, i) + v(R, i) + v(EXPORT_MASS, i) + v(REM, i))) atomicExch(flags, 1u);
    }
}

// The game owns the process. Keep every operation on this worker's stream,
// leave other CUDA clients alone, and let the caller retry on the CPU.
#define CUDA_CHECK(call)                                                                                                           \
    do {                                                                                                                           \
        cudaError_t status = (call);                                                                                               \
        if (status != cudaSuccess) return fail(#call, status);                                                                     \
    } while (0)

void Pool::release() {
    if (stream) cudaStreamSynchronize(static_cast<cudaStream_t>(stream));
    if (device) cudaFree(device);
    if (data) cudaFreeHost(data);
    if (event) cudaEventDestroy(static_cast<cudaEvent_t>(event));
    if (stream) cudaStreamDestroy(static_cast<cudaStream_t>(stream));
    capacity = 0;
    device = data = nullptr;
    table = adj = nullptr;
    wet = flags = nullptr;
    event = stream = nullptr;
}

bool Pool::fail(const char* operation, int status) {
    if (status)
        std::snprintf(failure, sizeof failure, "%.96s (%s)", operation, cudaGetErrorString(static_cast<cudaError_t>(status)));
    else
        std::snprintf(failure, sizeof failure, "%s", operation);
    release();
    return false;
}

bool Pool::open() {
    if (stream) return true;
    cudaFuncAttributes attrs{};
    CUDA_CHECK(cudaFuncGetAttributes(&attrs, momentum));
    int low, high;
    CUDA_CHECK(cudaDeviceGetStreamPriorityRange(&low, &high));
    cudaStream_t work{};
    CUDA_CHECK(cudaStreamCreateWithPriority(&work, cudaStreamNonBlocking, low));
    stream = work;
    cudaEvent_t ready{};
    CUDA_CHECK(cudaEventCreateWithFlags(&ready, cudaEventBlockingSync | cudaEventDisableTiming));
    event = ready;
    failure[0] = 0;
    return true;
}

bool Pool::wait() {
    auto ready = static_cast<cudaEvent_t>(event);
    CUDA_CHECK(cudaEventRecord(ready, static_cast<cudaStream_t>(stream)));
    CUDA_CHECK(cudaEventSynchronize(ready));
    return true;
}

bool Pool::reserve(int tiles) {
    if (tiles <= capacity) return true;
    if (device) {
        CUDA_CHECK(cudaFree(device));
        device = nullptr;
        CUDA_CHECK(cudaFreeHost(data));
        data = nullptr;
        capacity = 0;
    }
    // Keep space for the renderer. The pinned mirror holds only the
    // inputs and outputs. Intermediate fluxes never leave the device.
    constexpr size_t MiB = 1024 * 1024, meta = sizeof(Neighbors) + 2 * sizeof(unsigned);
    constexpr size_t perTile = fields * 64 * sizeof(float) + meta;
    size_t free, total;
    CUDA_CHECK(cudaMemGetInfo(&free, &total));
    const size_t budget = std::min(768 * MiB, free - std::min(free, 1536 * MiB));
    if (size_t(tiles) > budget / perTile) return fail("Active water exceeds CUDA memory budget");
    capacity = std::min(tiles + std::max(32, tiles / 4), int(budget / perTile));
    CUDA_CHECK(cudaMalloc(&device, capacity * perTile));
    CUDA_CHECK(cudaMallocHost(&data, capacity * (inputs * 64 * sizeof(float) + meta)));
    table = reinterpret_cast<Neighbors*>(device + capacity * fields * 64);
    adj = reinterpret_cast<Neighbors*>(data + capacity * inputs * 64);
    flags = reinterpret_cast<unsigned*>(table + capacity);
    wet = reinterpret_cast<unsigned*>(adj + capacity);
    return true;
}

bool Pool::run(Slice p, int resident, int steps) {
    const auto begin = std::chrono::steady_clock::now();
    auto work = static_cast<cudaStream_t>(stream);
    View v{device, table, p};
    const int tiles = p.end / 64;
    const int blocks = (p.end - 64 + 127) / 128;
    if (resident < tiles) {
        // Existing tile numbers stay fixed as the front grows. Append
        // newly active cells and update the neighbor links in both directions.
        const int first = resident * 64;
        const size_t stride = p.pitch * sizeof(float), width = (p.end - first) * sizeof(float);
        CUDA_CHECK(cudaMemcpy2DAsync(device + first, stride, data + first, stride, width, inputs, cudaMemcpyHostToDevice, work));
        CUDA_CHECK(cudaMemcpyAsync(table, adj, tiles * sizeof(Neighbors), cudaMemcpyHostToDevice, work));
        CUDA_CHECK(cudaMemset2DAsync(device + inputs * p.pitch + first, stride, 0, width, fields - inputs, work));
        if (!resident) {
            CUDA_CHECK(cudaMemsetAsync(flags, 0, 2 * sizeof(unsigned), work));
            start<<<blocks, 128, 0, work>>>(v);
        }
    }
    for (int k = 0; k < steps; ++k) {
        momentum<<<blocks, 128, 0, work>>>(v);
        friction<<<blocks, 128, 0, work>>>(v);
        budget<<<blocks, 128, 0, work>>>(v);
        flux<<<blocks, 128, 0, work>>>(v);
        if (p.hasLoad) diagonal<<<blocks, 128, 0, work>>>(v);
        update<<<blocks, 128, 0, work>>>(v, k + 1 == steps ? flags : nullptr);
    }
    CUDA_CHECK(cudaGetLastError());
    CUDA_CHECK(cudaMemcpyAsync(wet, flags, 2 * tiles * sizeof(unsigned), cudaMemcpyDeviceToHost, work));
    if (!wait()) return false;
    if (wet[0]) return fail("CUDA returned nonfinite flow");
    // Never queue more than eight steps. Yield additional time to the
    // renderer on larger maps without spinning on the physics worker.
    if (std::chrono::steady_clock::now() - begin > std::chrono::milliseconds(2))
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return true;
}

bool Pool::download(int tiles) {
    auto work = static_cast<cudaStream_t>(stream);
    const size_t stride = capacity * 64 * sizeof(float);
    CUDA_CHECK(cudaMemcpy2DAsync(data, stride, device, stride, tiles * 64 * sizeof(float), outputs, cudaMemcpyDeviceToHost, work));
    return wait();
}
#undef CUDA_CHECK
} // namespace erosion::cuda_flow
