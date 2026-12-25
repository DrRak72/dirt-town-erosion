// Which spring feeds each stretch of water, and the sand that the springs bring, for lapse.cu.
constexpr float far = 1e9f;
FLOW bool flowing(const View& v, int i) { return v(FULL, i) > .002f && v(GROUND, i) < 1e5f; }
// Distance to the nearest spring, in cells along the water. `relaxing` 0 first forgets each cell that no neighbor
// supports anymore, so a cut-off reach can't support itself. Neighboring tiles take turns, and a tile rests until it or a
// neighbor changes.
// Each tile works in shared memory, with a border of one cell from its neighbors.
__global__ void traceTiles(View v, int* changed, unsigned* awake, int turn, int relaxing) {
    __shared__ float dist[100], owner[100];
    __shared__ int again, ever;
    const int t = blockIdx.x + 1, c = threadIdx.x, i = t * 64 + c, b = v.t.where[t];
    if (b < 0 || ((b / v.q.bc + b % v.q.bc) & 1) != turn || !awake[t]) return;
    const int x = c & 7, y = c >> 3, me = y * 10 + x + 11;
    dist[me] = v(DIST, i), owner[me] = v(OWNER, i);
    if (c < 32) {
        const int d = c >> 3, k = c & 7, edge = t * 64 + (d == 0 ? k * 8 : d == 1 ? k * 8 + 7 : d == 2 ? k : 56 + k), j = hop(v, edge, d);
        const int at = d == 0 ? k * 10 + 10 : d == 1 ? k * 10 + 19 : d == 2 ? k + 1 : k + 91;
        dist[at] = v(DIST, j), owner[at] = v(OWNER, j);
    }
    if (!c) ever = 0;
    const bool wet = flowing(v, i);
    const float spring = wet || !(v(LEVEL, i) > -1e8f) ? v(SID, i) : -1;  // The dry bank of a pool isn't a spring yet.
    bool more = true;
    for (int pass = 0; pass < 8 && more; ++pass) {
        __syncthreads();
        if (!c) again = 0;
        __syncthreads();
        for (int k = 0; k < 8; ++k) {
            if (((x + y + k) & 1) == 0) {
                const float now = dist[me];
                float next = now;
                if (spring >= 0) next = 0, owner[me] = spring;
                else if (!wet) next = far;
                else {
                    int from = me - 1;
                    if (dist[me + 1] < dist[from]) from = me + 1;
                    if (dist[me - 10] < dist[from]) from = me - 10;
                    if (dist[me + 10] < dist[from]) from = me + 10;
                    const float best = dist[from];
                    if (relaxing) { if (best < far && best + 1 < now) next = best + 1, owner[me] = owner[from]; }
                    else if (now < far && !(best + 1 <= now)) next = far;
                }
                if (next != now) dist[me] = next, again = ever = 1;
            }
            __syncthreads();
        }
        more = again;
    }
    if (!c) awake[t] = more;
    if (!ever) return;
    v(DIST, i) = dist[me], v(OWNER, i) = owner[me];
    if (c) return;
    const Neighbors& n = v.tiles[t];
    awake[n.left >> 6] = awake[n.right >> 6] = awake[n.up >> 6] = awake[n.down >> 6] = 1;
    *changed = 1;
}
// Springs whose water meets share a river.
__global__ void joinCells(View v, const int* roots, int* hooks) {
    EACH;
    if (!(v(DIST, i) < far)) return;
    const int a = roots[int(v(OWNER, i))];
    for (int d = 1; d < 4; d += 2) {
        const int j = hop(v, i, d);
        if (j < 64 || !(v(DIST, j) < far)) continue;
        const int b = roots[int(v(OWNER, j))];
        if (a != b) atomicMin(&hooks[a > b ? a : b], a < b ? a : b);
    }
}
// The river over the part of its course where the current moves sand: its discharge, and the sand in it.
__global__ void courseCells(View v, const int* rows, Course* sums) {
    EACH;
    const float h = v(FULL, i);
    if (!(v(DIST, i) < far) || !(h > .02f) || !(v(TAU, i) > movingSand * sandWeight)) return;
    const float q = discharge(v, i, neighbors(v, i));
    Course& river = sums[rows[int(v(OWNER, i))]];
    atomicAdd(&river.flow, q), atomicAdd(&river.sand, v(S, i) * v(SPEED, i) / h * q);
}
// To hold the level of a pool, some of its cells add water while others remove it, but that only moves water around. Waves
// also push water out of the pool and back. So sand comes only with water that leaves the pool for good, and soil leaves
// the map only with water that comes in for good, beyond what waves move.
constexpr float slosh = 1;  // Meters over the whole pool.
CELLS(poolCells) {
    const int k = poolOf(v, i);
    if (k < 0) return;
    Pool& pool = v.t.pools[k];
    const float net = v(GIVEN, i);
    atomicAdd(&pool.net, net), atomicAdd(&pool.out, fmaxf(0.f, net)), atomicAdd(&pool.cells, 1.f);
}
FLOW void sumPools(const View& v) {
    for (int k = 0; k < v.q.pools; ++k) {
        Pool& pool = v.t.pools[k];
        const float river = pool.river + pool.net, least = -slosh * pool.cells;
        pool.gives = river > 0 ? river / pool.out : 0;
        pool.lost = river < least ? fminf(1.f, (least - river) / (pool.out - pool.net)) : 0;
        pool.river = fminf(0.f, fmaxf(least, river));
        pool.net = pool.out = pool.cells = 0;
    }
}
// Water enters with the sand that its river picked up before the map, as a share of the discharge.
CELLS(upstreamCells) {
    const int k = int(v(SID, i)), pool = poolOf(v, i);
    if (k < 0) return;
    const float water = pool < 0 ? v(SRC, i) * v.q.tick : fmaxf(0.f, v(GIVEN, i)) * v.t.pools[pool].gives;
    const float sand = fminf(water * v.t.shares[k], fmaxf(0.f, dense * v(FULL, i) - v(S, i) - v(M, i)));  // A thin film has no room for more.
    v(S, i) += sand;
    atomicAdd(&v.t.fed[k].sand, double(sand)), atomicAdd(&v.t.fed[k].water, double(water));
}
