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
};

#define FLOW __device__ __forceinline__
FLOW float divide(float a, float b) { return a / b; }
#define VIEW View v,
#define ARG v,
#define PARAM v.p
#define TILES v.tiles
#define INDEX int i = 64 + blockIdx.x * blockDim.x + threadIdx.x
#define KERNEL(name) __global__ void name(View v, unsigned* flags = nullptr)
#include "flow.inl"
#undef KERNEL
#undef INDEX
#undef TILES
#undef PARAM
#undef ARG
#undef VIEW
#undef FLOW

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
    int index;
    cudaDeviceProp props{};
    CUDA_CHECK(cudaGetDevice(&index));
    CUDA_CHECK(cudaGetDeviceProperties(&props, index));
    std::snprintf(adapter, sizeof adapter, "%.127s", props.name);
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
