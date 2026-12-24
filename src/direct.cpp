// The physics worker owns this device. It never touches the game's render context.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d11.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <memory>
#include <thread>
#include "gpu.h"
#include "flow_shaders.h"

namespace erosion::cuda_flow {
namespace {
using Microsoft::WRL::ComPtr;

// HLSL packs booleans in 32-bit slots in constant buffers.
struct Constants {
    int pitch, end;
    float dx, dt, vdt, gdt, gdtn2, fastest, lim, band, pull, n2;
    UINT nudge, hasLoad, last, initialEnd;
};
static_assert(sizeof(Constants) == 64 && sizeof(Neighbors) == 32);

struct TileBuffers {
    ComPtr<ID3D11Buffer> flow, flags, links, staging;
    ComPtr<ID3D11UnorderedAccessView> flowView, flagView, maskView, scratchView;
    ComPtr<ID3D11ShaderResourceView> linkView;
    std::unique_ptr<float[]> data;
    std::unique_ptr<Neighbors[]> adj;
    std::unique_ptr<unsigned[]> wet;
};

struct Direct {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGIAdapter3> adapter;
    ComPtr<ID3D11ComputeShader> start, momentum, friction, budget, flux, diagonal, update;
    ComPtr<ID3D11Buffer> constants;
    TileBuffers tiles;
    using Clock = std::chrono::steady_clock;
    ComPtr<ID3D11Query> disjoint, stamp[33];
    bool timing{};
    double stepMs = 6.0;
    int lastCells{}, initialEnd{};
    void initQueries() {
        D3D11_QUERY_DESC desc{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
        if (FAILED(device->CreateQuery(&desc, &disjoint))) return;
        desc.Query = D3D11_QUERY_TIMESTAMP;
        for (auto& q : stamp)
            if (FAILED(device->CreateQuery(&desc, &q))) return;
        timing = true;
    }
    void begin() {
        if (!timing) return;
        context->Begin(disjoint.Get());
        context->End(stamp[0].Get());
    }
    // One disjoint interval around up to sixteen submissions. Each burst
    // has its own pair of timestamps so pacing gaps are never timed as work.
    double measure(Profile& stats, int bursts, double fallback) {
        stats.slices += bursts;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT clock{};
        if (!timing || context->GetData(disjoint.Get(), &clock, sizeof clock, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
            clock.Disjoint || !clock.Frequency) return fallback;
        UINT64 t[33]{};
        for (int i = 0; i <= 2 * bursts; ++i) {
            if (context->GetData(stamp[i].Get(), &t[i], sizeof t[i], D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
                (i && t[i] < t[i - 1])) return fallback;
        }
        const double ms = 1000. / clock.Frequency;
        stats.upload += (t[1] - t[0]) * ms;
        double compute = 0;
        for (int i = 1; i <= bursts; ++i) {
            const double cost = (t[2*i] - t[2*i-1]) * ms;
            stats.longest = std::max(stats.longest, cost);
            compute += cost;
        }
        stats.compute += compute;
        stats.valid += bursts;
        return compute;
    }

    HRESULT buffer(ComPtr<ID3D11Buffer>& out, UINT bytes, UINT bind, UINT stride = 0) {
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = bytes;
        desc.BindFlags = bind;
        if (stride) {
            desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
            desc.StructureByteStride = stride;
        }
        if (!bind) {
            desc.Usage = D3D11_USAGE_STAGING;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        }
        return device->CreateBuffer(&desc, nullptr, &out);
    }

    // A blocking map synchronizes just this device's queue. Read wet masks
    // after each batch and the seven output fields only at the end of a tick.
    HRESULT read(ID3D11Buffer* source, void* dest, UINT bytes) {
        const D3D11_BOX box{0, 0, 0, bytes, 1, 1};
        context->CopySubresourceRegion(tiles.staging.Get(), 0, 0, 0, 0, source, 0, &box);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        const HRESULT hr = context->Map(tiles.staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);
        if (FAILED(hr)) return hr;
        std::memcpy(dest, mapped.pData, bytes);
        context->Unmap(tiles.staging.Get(), 0);
        return device->GetDeviceRemovedReason();
    }
};
}  // namespace

void directRelease(Pool& pool) {
    delete static_cast<Direct*>(pool.direct);
    pool.direct = nullptr;
    pool.mirrored = 0;
    pool.capacity = 0;
    pool.data = nullptr;
    pool.adj = nullptr;
    pool.wet = nullptr;
}

static bool failed(Pool& pool, const char* operation, HRESULT hr) {
    std::snprintf(pool.failure, sizeof pool.failure, "DirectCompute %.142s (0x%08lX)", operation, static_cast<unsigned long>(hr));
    directRelease(pool);
    return false;
}

#define DX_CHECK(call) do { const HRESULT hr = (call); if (FAILED(hr)) return failed(pool, #call, hr); } while (0)

bool directOpen(Pool& pool) {
    if (pool.direct) return true;
    auto* d = new (std::nothrow) Direct;
    if (!d) return failed(pool, "device allocation", E_OUTOFMEMORY);
    pool.direct = d;
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    DX_CHECK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1, D3D11_SDK_VERSION,
                               &d->device, nullptr, &d->context));
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC desc{};
    DX_CHECK(d->device.As(&dxgi));
    DX_CHECK(dxgi->GetAdapter(&adapter));
    DX_CHECK(adapter->GetDesc(&desc));
    WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, pool.adapter, sizeof pool.adapter, nullptr, nullptr);
    adapter.As(&d->adapter);  // Older DXGI versions lack the optional memory budget query.
    D3D11_FEATURE_DATA_DOUBLES doubles{};
    DX_CHECK(d->device->CheckFeatureSupport(D3D11_FEATURE_DOUBLES, &doubles, sizeof doubles));
    if (!doubles.DoublePrecisionFloatShaderOps) return failed(pool, "requires double precision for exported sediment", E_NOTIMPL);
    DX_CHECK(d->buffer(d->constants, sizeof(Constants), D3D11_BIND_CONSTANT_BUFFER));
#define SHADER(name) DX_CHECK(d->device->CreateComputeShader(cs_##name, sizeof cs_##name, nullptr, &d->name))
    SHADER(start);
    SHADER(momentum);
    SHADER(friction);
    SHADER(budget);
    SHADER(flux);
    SHADER(diagonal);
    SHADER(update);
#undef SHADER
    d->initQueries();
    pool.failure[0] = 0;
    return true;
}

bool directReserve(Pool& pool, int tiles) {
    if (tiles <= pool.capacity) return true;
    auto& d = *static_cast<Direct*>(pool.direct);
    auto& b = d.tiles;
    if (pool.capacity) {
        d.context->ClearState();
        b = {};
        d.context->Flush();
    }
    // The single structured buffer has a limit of 2^27 elements. On an
    // integrated GPU leave at least half the available budget for the game.
    constexpr UINT row = 64 * sizeof(float);
    constexpr UINT perTile = (fields + outputs) * row + sizeof(Neighbors) + 4 * sizeof(UINT);
    int limit = (1 << D3D11_REQ_BUFFER_RESOURCE_TEXEL_COUNT_2_TO_EXP) / (fields * 64);
    DXGI_QUERY_VIDEO_MEMORY_INFO memory{};
    if (d.adapter && SUCCEEDED(d.adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memory)) && memory.Budget) {
        const auto available = memory.Budget - std::min(memory.Budget, memory.CurrentUsage);
        limit = std::min(limit, int(available / (2 * perTile)));
    }
    if (tiles > limit) return failed(pool, "active water exceeds memory budget", E_OUTOFMEMORY);
    const UINT n = std::min(tiles + std::max(32, tiles / 4), limit);
    DX_CHECK(d.buffer(b.flow, n * fields * row, D3D11_BIND_UNORDERED_ACCESS, sizeof(float)));
    DX_CHECK(d.buffer(b.flags, n * 4 * sizeof(UINT), D3D11_BIND_UNORDERED_ACCESS, sizeof(UINT)));
    DX_CHECK(d.buffer(b.links, n * sizeof(Neighbors), D3D11_BIND_SHADER_RESOURCE, sizeof(Neighbors)));
    DX_CHECK(d.buffer(b.staging, n * outputs * row, 0));
    DX_CHECK(d.device->CreateUnorderedAccessView(b.flow.Get(), nullptr, &b.flowView));
    // All active input slots are overwritten by pack, including the sentinel.
    // Still zero scratch for the sentinel and tiles that join partway through.
    D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
    view.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    view.Buffer.FirstElement = inputs * n * 64;
    view.Buffer.NumElements = (fields - inputs) * n * 64;
    DX_CHECK(d.device->CreateUnorderedAccessView(b.flow.Get(), &view, &b.scratchView));
    DX_CHECK(d.device->CreateUnorderedAccessView(b.flags.Get(), nullptr, &b.flagView));
    // Clear just the readback masks between batches. The two tile state
    // planes after them persist for all substeps of the current advance.
    view.Buffer.FirstElement = 0;
    view.Buffer.NumElements = 2 * n;
    DX_CHECK(d.device->CreateUnorderedAccessView(b.flags.Get(), &view, &b.maskView));
    DX_CHECK(d.device->CreateShaderResourceView(b.links.Get(), nullptr, &b.linkView));
    b.data.reset(new (std::nothrow) float[n * inputs * 64]{});
    b.adj.reset(new (std::nothrow) Neighbors[n]);
    b.wet.reset(new (std::nothrow) unsigned[n * 2]);
    if (!b.data || !b.adj || !b.wet) return failed(pool, "host memory allocation", E_OUTOFMEMORY);
    pool.data = b.data.get();
    pool.adj = b.adj.get();
    pool.wet = b.wet.get();
    pool.mirrored = 0;
    pool.capacity = n;
    ID3D11UnorderedAccessView* views[] = {b.flowView.Get(), b.flagView.Get()};
    d.context->CSSetUnorderedAccessViews(0, 2, views, nullptr);
    d.context->CSSetShaderResources(0, 1, b.linkView.GetAddressOf());
    d.context->CSSetConstantBuffers(0, 1, d.constants.GetAddressOf());
    return true;
}

bool directRun(Pool& pool, Slice p, int resident, int steps, bool finalBatch, GpuPacing* pacing) {
    using Clock = Direct::Clock;
    const auto begin = Clock::now();
    auto& d = *static_cast<Direct*>(pool.direct);
    auto& b = d.tiles;
    auto* ctx = d.context.Get();
    d.begin();
    const UINT zeros[4]{};
    if (!resident) d.initialEnd = p.end;
    ctx->ClearUnorderedAccessViewUint(resident ? b.maskView.Get() : b.flagView.Get(), zeros);
    if (!resident) ctx->ClearUnorderedAccessViewUint(b.scratchView.Get(), zeros);
    if (resident * 64 < p.end) {
        // Preserve every existing tile on the device while the front grows.
        for (int k = 0; k < inputs; ++k) {
            if (!(pool.changed & (1u << k))) {
                pool.stats.reused += p.end * sizeof(float);
                continue;
            }
            const int first = k * p.pitch + resident * 64;
            const D3D11_BOX box{UINT(first * sizeof(float)), 0, 0, UINT((k * p.pitch + p.end) * sizeof(float)), 1, 1};
            ctx->UpdateSubresource(b.flow.Get(), 0, &box, pool.data + first, 0, 0);
        }
    }
    const UINT tiles = p.end / 64;
    if (resident * 64 < p.end) {
        const D3D11_BOX box{0, 0, 0, UINT(tiles * sizeof(Neighbors)), 1, 1};
        ctx->UpdateSubresource(b.links.Get(), 0, &box, pool.adj, 0, 0);
    }
    const UINT groups = (p.end - 64 + 63) / 64;
    // 2 requests the nonfinite check alone. No flood mask is needed
    // on the last batch or when there are no front tiles to expand.
    const UINT check = finalBatch ? 2 : 1;
    Constants constants{p.pitch, p.end, p.dx, p.dt, p.vdt, p.gdt, p.gdtn2, p.fastest, p.lim, p.band, p.pull, p.n2,
                        p.nudge, p.hasLoad, steps == 1 ? check : 0, UINT(d.initialEnd)};
    ctx->UpdateSubresource(d.constants.Get(), 0, nullptr, &constants, 0, 0);
    auto dispatch = [&](const ComPtr<ID3D11ComputeShader>& shader) {
        ctx->CSSetShader(shader.Get(), nullptr, 0);
        ctx->Dispatch(groups, 1, 1);
    };
    if (d.timing) ctx->End(d.stamp[1].Get());
    if (!resident) dispatch(d.start);
    // Pace the producer without forcing the render queue to finish before
    // every submission. The original wet-mask boundary limits queue depth.
    // A previous flood or another site can have a very different cost.
    // Scale the first prediction before issuing work on the new footprint.
    if (p.end != d.lastCells) {
        const int previous = d.lastCells ? d.lastCells : 960000;
        d.stepMs = std::clamp(d.stepMs * p.end / previous, .03, 20.);
        d.lastCells = p.end;
    }
    // One batch holds up to eight substeps. When paced, submit each
    // substep in two parts with one timestamp pair per submission.
    const bool split = pacing && pacing->percent < 100;
    const int burst = split ? 1 : steps;
    // Pace to a cumulative deadline. At readback, correct the estimate with
    // GPU timestamps. Time already spent submitting, waiting or sleeping counts.
    const auto pace = [&](double work, bool final) {
        if (!pacing) return;
        const auto start = Clock::now();
        auto now = start;
        for (;;) {
            const double elapsed = std::chrono::duration<double, std::milli>(now - begin).count();
            const double delay = pacing->batchDelay(work, elapsed, final);
            if (!delay) break;
            std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(delay));
            now = Clock::now();
        }
        pool.stats.sleep += std::chrono::duration<double, std::milli>(now - start).count();
    };
    const double priorSleep = pool.stats.sleep;
    int bursts = 0;
    for (int k = 0; k < steps; ++k) {
        dispatch(d.momentum);
        dispatch(d.friction);
        dispatch(d.budget);
        if (split) {
            ++bursts;
            if (d.timing) ctx->End(d.stamp[2 * bursts].Get());
            ctx->Flush();
            // The first three passes took about half the time on the 780M.
            // Settle actual GPU time at the existing readback boundary.
            pace((k + .48) * d.stepMs, false);
            if (pacing->stop) {
                if (d.timing) ctx->End(d.disjoint.Get());
                return false;
            }
            if (d.timing) ctx->End(d.stamp[2 * bursts + 1].Get());
        }
        dispatch(d.flux);
        if (p.hasLoad) dispatch(d.diagonal);
        if (k && k + 1 == steps) {
            constants.last = check;
            ctx->UpdateSubresource(d.constants.Get(), 0, nullptr, &constants, 0, 0);
        }
        dispatch(d.update);
        if ((k + 1) % burst && k + 1 != steps) continue;
        ++bursts;
        if (d.timing) ctx->End(d.stamp[2 * bursts].Get());
        if (k + 1 == steps) break;
        ctx->Flush();
        pace((k + 1) * d.stepMs, false);
        if (pacing && pacing->stop) {
            if (d.timing) ctx->End(d.disjoint.Get());
            return false;
        }
        if (d.timing) ctx->End(d.stamp[2 * bursts + 1].Get());
    }
    if (d.timing) ctx->End(d.disjoint.Get());
    DX_CHECK(d.read(b.flags.Get(), pool.wet, (finalBatch ? 2 : tiles * 2) * sizeof(UINT)));
    ++pool.stats.reads;
    pool.stats.dryTiles += pool.wet[1];
    pool.stats.sampledTiles += tiles - 1;
    if (pool.wet[0]) return failed(pool, "returned nonfinite flow", E_FAIL);
    const double wall = std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
    const double submit = std::max(0., wall - (pool.stats.sleep - priorSleep));
    pool.stats.wait += submit;
    const double previousUpload = pool.stats.upload;
    const double elapsed = d.measure(pool.stats, bursts, submit);
    d.stepMs = std::clamp(.4 * d.stepMs + .6 * elapsed / steps, .01, 20.);
    pace(elapsed + (pool.stats.upload - previousUpload), true);
    return true;
}

bool directDownload(Pool& pool, int tiles) {
    auto& d = *static_cast<Direct*>(pool.direct);
    // Leave capacity padding on the GPU. Keep the CPU pitch for unpack().
    const UINT pitch = pool.capacity * 64 * sizeof(float), bytes = tiles * 64 * sizeof(float);
    auto* ctx = d.context.Get();
    for (UINT j = 0; j < outputs; ++j) {
        const D3D11_BOX box{j * pitch, 0, 0, j * pitch + bytes, 1, 1};
        ctx->CopySubresourceRegion(d.tiles.staging.Get(), 0, j * bytes, 0, 0, d.tiles.flow.Get(), 0, &box);
    }
    D3D11_MAPPED_SUBRESOURCE mapped{};
    DX_CHECK(ctx->Map(d.tiles.staging.Get(), 0, D3D11_MAP_READ, 0, &mapped));
    for (UINT j = 0; j < outputs; ++j)
        std::memcpy(pool.data + j * pool.capacity * 64, static_cast<const char*>(mapped.pData) + j * bytes, bytes);
    ctx->Unmap(d.tiles.staging.Get(), 0);
    DX_CHECK(d.device->GetDeviceRemovedReason());
    return true;
}
#undef DX_CHECK
}  // namespace erosion::cuda_flow
