// Shader model 5. Field offsets match Slot in gpu.h.
static const int H = 0;
static const int Q = 1;
static const int R = 2;
static const int S = 3;
static const int M = 4;
static const int EXPORT_MASS = 5;
static const int REM = 6;
static const int Z = 7;
static const int LIFT = 8;
static const int SPEED = 9;
static const int MIX = 10;
static const int MIXS = 11;
static const int SRC = 12;
static const int LEVEL = 13;
static const int EDGE = 14;
static const int PUSHX = 15;
static const int PUSHZ = 16;
static const int DRAGX = 17;
static const int DRAGZ = 18;
static const int STIR = 19;
static const int ROLLX = 20;
static const int ROLLZ = 21;
static const int TARGET = 22;
static const int C = 23;
static const int CM = 24;
static const int VX = 25;
static const int VZ = 26;
static const int PX = 27;
static const int PZ = 28;
static const int KEEP = 29;
static const int SQ = 30;
static const int SR = 31;
static const int MQ = 32;
static const int MR = 33;
static const int fields = 34;
struct Neighbors { int left, right, up, down, northeast, southwest, southeast, northwest; };
struct Slice {
    int pitch, end;
    float dx, dt, vdt, gdt, gdtn2, fastest, lim, band, pull, n2;
    uint nudge, hasLoad, lastStep, initialEnd;
};
cbuffer Constants : register(b0) { Slice params; };
StructuredBuffer<Neighbors> tiles : register(t0);
RWStructuredBuffer<float> data : register(u0);
RWStructuredBuffer<uint> flags : register(u1);

#define FLOW
#define VIEW
#define ARG
#define PARAM params
#define TILES tiles
#define last params.lastStep
#define v(k,i) data[(k) * params.pitch + (i)]
#define KERNEL(name) [numthreads(64,1,1)] void name(uint3 groupId : SV_GroupID, uint lane : SV_GroupIndex)
#define INDEX int i = 64 + groupId.x * 64 + lane
#define fmaxf max
#define fminf min
#define fabsf abs
#define __float_as_int asint
#define __int_as_float asfloat
#define __int2float_rn float
#define __float2int_rn(x) int(round(x))
#define __fmaf_rn mad
// Shader model 5 permits approximate div and sqrt. Correct their residuals before the next pass.
float divide(float a, float b) {
    // Scale by 2^48 so even a trace of mud retains the low bits of the division residual.
    float scaled = a * 281474976710656.f;
    float q = scaled / b;
    return mad(mad(-q, b, scaled), 1.f / b, q) * (1.f / 281474976710656.f);
}
float sqrtf(float a) {
    float y = sqrt(a);
    return a == 0 ? 0 : mad(mad(-y, y, a), .5f / y, y);
}
static const uint tileAwake = 1u, tileBoundary = 2u, tileRoll = 4u;
// Tiles only wake during an advance. A tile added by front expansion
// never ran start(), so always treat it as awake, including its halo.
void wake(int i) {
    InterlockedOr(flags[2 * (params.pitch >> 6) + (i >> 6)], tileAwake);
}
// Only a face at the edge can send water into the neighboring tile.
// Mark it before momentum reads the next substep's inputs.
void wetEdge(int i, Neighbors n) {
    if ((i & 7) == 0) wake(n.left);
    if ((i & 7) == 7) wake(n.right);
    if ((i & 56) == 0) wake(n.up);
    if ((i & 56) == 56) wake(n.down);
}
uint snapshot(int i) { return 3 * (params.pitch >> 6) + (i >> 6); }
bool sleeping(int i) {
    uint on = flags[2 * (params.pitch >> 6) + (i >> 6)];
    if (uint(params.end) > params.initialEnd) {
        Neighbors b = tiles[i >> 6];
        if (uint(max(i, max(max(b.left, b.right), max(b.up, b.down)))) >= params.initialEnd) on = tileAwake | tileBoundary | tileRoll;
    }
    if (!(on & tileAwake)) on = 0;
    if ((i & 63) == 0) flags[snapshot(i)] = on;
    return on == 0;
}
#include "flow.inl"
