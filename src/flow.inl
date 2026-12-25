// Both device compilers use these passes. Keep the order of operations and explicit fused products.
#ifndef DRAINS
#define DRAINS(i) 1.f  // How much of the soil in the water that a cell removes to hold its level leaves the map.
#define GIVES(i, depth)  // Takes the water that flowed out of such a cell.
#endif
FLOW Neighbors neighbors(VIEW int i) {
    const Neighbors b = TILES[i >> 6];
    int n = i & 63, x = n & 7, y = n >> 3;
    int l = x ? i - 1 : b.left + n + 7, r = x != 7 ? i + 1 : b.right + n - 7;
    int a = y ? i - 8 : b.up + n + 56, d = y != 7 ? i + 8 : b.down + n - 56;
    int ne = x != 7 ? a + 1 : (y ? r - 8 : b.northeast + 56);
    int sw = x ? d - 1 : (y != 7 ? l + 8 : b.southwest + 7);
    int se = x != 7 ? d + 1 : (y != 7 ? r + 8 : b.southeast);
    int nw = x ? a - 1 : (y ? l - 8 : b.northwest + 63);
    Neighbors result = {l, r, a, d, ne, sw, se, nw};
    return result;
}
FLOW float upstream(float a, float b, float za, float zb, float v) {
    const float crest = fmaxf(za, zb);
    return fmaxf(0.f, v < 0 ? b - (crest - zb) : a - (crest - za));
}
FLOW float icb(float x) {
    const int bits = __float2int_rn(__int2float_rn(__float_as_int(x)) * (1.f / 3));
    float y = __int_as_float(0x54a2fa8c - bits);
#ifdef __CUDACC__
#pragma unroll
#endif
    for (int k = 0; k < 2; k++) y = (y * (1.f / 3)) * __fmaf_rn(-x, (y * y) * y, 4.f);
    return y;
}
// Both compilers must use the same cube root at a spillway. The input is positive.
FLOW float outletRoot(float x) {
    float y = icb(x);
    y = divide(1.f, y);
    for (int k = 0; k < 2; ++k)
        y = (2.f * y + divide(x, y * y)) * (1.f / 3);
    return y;
}
FLOW float limited(float a, float bound) {
    return fminf(bound, fmaxf(-bound, a));
}
FLOW float velocity(VIEW int i, int j, int q) {
    const float d = upstream(v(H, i), v(H, j), v(Z, i), v(Z, j), v(q, i));
    return d >= .002f ? limited(divide(v(q, i), d), PARAM.fastest) : 0;
}
KERNEL(start) {
    INDEX;
    if (i >= PARAM.end) return;
    Neighbors n = neighbors(ARG i);
#ifndef __CUDACC__
    // These input planes stay fixed throughout the advance. Keep tile metadata
    // separate from the wake bit, including while a dry tile sleeps.
    if (asuint(v(SRC, i)) != 0 || asuint(v(LIFT, i)) != 0 || v(EDGE, i) > 0 || v(LEVEL, i) > -1e8f)
        InterlockedOr(flags[2 * (params.pitch >> 6) + (i >> 6)], tileBoundary);
    if (asuint(v(ROLLX, i)) != 0 || asuint(v(ROLLZ, i)) != 0)
        InterlockedOr(flags[2 * (params.pitch >> 6) + (i >> 6)], tileRoll);
    // Only skip initially empty tiles with zero velocities and load.
    // Keep trace depths, sources, imposed levels and nudges live.
    if (v(H, i) != 0 || v(Q, i) != 0 || v(R, i) != 0 || v(S, i) != 0 || v(M, i) != 0 ||
        v(LIFT, i) != 0 || v(SRC, i) != 0 || v(LEVEL, i) > -1e8f ||
        (PARAM.nudge && fabsf(v(TARGET, i)) > PARAM.band) ||
        !isfinite(v(EXPORT_MASS, i) + v(REM, i))) wake(i);
    if (v(H, i) != 0) wetEdge(i, n);
#endif
    v(VX, i) = velocity(ARG i, n.right, Q);
    v(VZ, i) = velocity(ARG i, n.down, R);
    const float full = v(H, i) + v(LIFT, i);
    v(C, i) = full > 1e-5f ? divide(v(S, i) * v(SPEED, i), full) : 0;
    v(CM, i) = full > 1e-5f ? divide(v(M, i), full) : 0;
}
// The part of a step in the bed that belongs to a slope. See `chute` in physics.h.
FLOW float chute(VIEW float step, float before) {
    if (before >= 1e5f) return 0;
    const float fall = fmaxf(0.f, fminf(step, before));
    return fall * fminf(1.f, fmaxf(0.f, divide(1.3f * PARAM.dx - fall, .6f * PARAM.dx)));
}
FLOW float advect(VIEW int i, int back, int ahead, int lo, int hi, int corner, int farCell, int q, int transverse, int u, int forceSlot) {
    const float here = v(u, i), flux = v(q, i);
    const float from = fmaxf(0.f, v(q, back) + flux), to = -fminf(0.f, flux + v(q, ahead));
    const float sideA = v(transverse, lo) + v(transverse, corner), sideB = v(transverse, i) + v(transverse, ahead), own = v(STIR, i) + v(STIR, ahead);
    const float tradeA = fmaxf(0.f, __fmaf_rn(-.5f, fabsf(sideA), fminf(own, v(STIR, lo) + v(STIR, corner))));
    const float tradeB = fmaxf(0.f, __fmaf_rn(-.5f, fabsf(sideB), fminf(own, v(STIR, hi) + v(STIR, farCell))));
    const float up = fmaxf(0.f, sideA) + tradeA, down = tradeB - fminf(0.f, sideB);
    const float incoming = (from + to) + (up + down);
    const float along = __fmaf_rn(from, v(u, back), to * v(u, ahead));
    const float atransverse = __fmaf_rn(up, v(u, lo), down * v(u, hi));
    const float net = __fmaf_rn(-incoming, here, along + atransverse);
    const float a = v(H, i), b = v(H, ahead), za = v(Z, i), zb = v(Z, ahead);
    const float depth = fmaxf(fmaxf(.004f, incoming * PARAM.vdt), a + b);
    const float speed = __fmaf_rn(divide(PARAM.vdt, depth), net, here);
    const float head = (a - b) + (za - zb);
    float most = a + v(LIFT, i), least = -(b + v(LIFT, ahead));
    if (head > most)
        most += chute(ARG za - zb, v(Z, back) - za);
    else if (head < least && zb < 1e5f) {
        const Neighbors past = neighbors(ARG ahead);
        least -= chute(ARG zb - za, v(Z, u == VX ? past.right : past.down) - zb);
    }
    const float drop = fmaxf(least, fminf(most, head));
    const float next = __fmaf_rn(PARAM.gdt, drop + v(forceSlot, i), speed);
    return upstream(a, b, za, zb, next) >= .002f ? limited(next, PARAM.fastest) : 0;
}
KERNEL(momentum) {
    INDEX;
    if (i >= PARAM.end) return;
#ifndef __CUDACC__
    if (sleeping(i)) return;
#endif
    Neighbors n = neighbors(ARG i);
    if (v(H, i) + v(H, n.right) + v(H, n.down) == 0) {
        v(PX, i) = v(PZ, i) = 0;
        return;
    }
    v(PX, i) = advect(ARG i, n.left, n.right, n.up, n.down, n.northeast, n.southeast, Q, R, VX, PUSHX);
    v(PZ, i) = advect(ARG i, n.up, n.down, n.left, n.right, n.southwest, n.southeast, R, Q, VZ, PUSHZ);
}
FLOW void slow(VIEW int i, int ahead, int side, int diagonal, int pred, int transverse, int u, int q, int resist) {
    const float speed = v(pred, i);
    if (speed == 0) {
        v(u, i) = v(q, i) = 0;
        return;
    }
    const float trans = .25f * ((v(transverse, i) + v(transverse, ahead)) + (v(transverse, side) + v(transverse, diagonal)));
    const float norm = sqrtf(__fmaf_rn(speed, speed, trans * trans));
    const float a = v(H, i), b = v(H, ahead), za = v(Z, i), zb = v(Z, ahead);
    const float face = fmaxf(a - fmaxf(zb - za, 0.f), b - fmaxf(za - zb, 0.f));
    const float depth = fmaxf(.002f, fminf(face, .5f * (a + b)));
    const float y = icb(depth), y2 = y * y, y4 = y2 * y2;
    const float rough = __fmaf_rn(PARAM.gdtn2, v(resist, i), PARAM.gdtn2);
    const float factor = __fmaf_rn(4.f * (rough * y4), norm, 1.f);
    const float speed2 = divide(speed + speed, 1 + sqrtf(factor));
    v(u, i) = speed2;
    v(q, i) = speed2 * upstream(a, b, za, zb, speed);
}
KERNEL(friction) {
    INDEX;
    if (i >= PARAM.end) return;
#ifndef __CUDACC__
    if (!flags[snapshot(i)]) return;
#endif
    const Neighbors n = neighbors(ARG i);
    slow(ARG i, n.right, n.up, n.northeast, PX, PZ, VX, Q, DRAGX);
    slow(ARG i, n.down, n.left, n.southwest, PZ, PX, VZ, R, DRAGZ);
}
KERNEL(budget) {
    INDEX;
    if (i >= PARAM.end) return;
#ifndef __CUDACC__
    if (!flags[snapshot(i)]) return;
#endif
    const Neighbors n = neighbors(ARG i);
    const float outgoing = (fmaxf(0.f, v(Q, i)) - fminf(0.f, v(Q, n.left))) + (fmaxf(0.f, v(R, i)) - fminf(0.f, v(R, n.up)));
    v(KEEP, i) = fminf(1.f, divide(PARAM.lim * v(H, i), fmaxf(1e-9f, outgoing)));
    // Where sand outruns the water, thin it so that a cell keeps a fifth of it for the drift sideways.
    v(C, i) *= fminf(1.f, divide(.79f * v(S, i), fmaxf(1e-12f, PARAM.vdt * outgoing * v(KEEP, i) * v(C, i))));
}
FLOW void faceFlux(VIEW int i, int j, int q, int u, int sand, int mud, float roll) {
    int donor = v(q, i) < 0 ? j : i;
    float f = v(q, i) * v(KEEP, donor);
#ifndef __CUDACC__
    // Keep the existing flow and velocity if the donor needs no limiting.
    [branch] if (v(KEEP, donor) != 1.f)
#endif
    {
        v(q, i) = f;
        v(u, i) *= v(KEEP, donor);
    }
    v(sand, i) = __fmaf_rn(f, v(C, donor), roll * v(S, roll < 0 ? j : i));
    v(mud, i) = f * v(CM, donor);
}
KERNEL(flux) {
    INDEX;
    if (i >= PARAM.end) return;
#ifndef __CUDACC__
    if (!flags[snapshot(i)]) return;
#endif
    const Neighbors n = neighbors(ARG i);
#ifndef __CUDACC__
    float rx = 0, rz = 0;
    [branch] if (flags[snapshot(i)] & tileRoll) {
        rx = v(ROLLX, i);
        rz = v(ROLLZ, i);
    }
#else
    const float rx = v(ROLLX, i), rz = v(ROLLZ, i);
#endif
    const bool moving = v(Q, i) != 0 || v(R, i) != 0;
    faceFlux(ARG i, n.right, Q, VX, SQ, MQ, moving ? rx : 0.f);
    faceFlux(ARG i, n.down, R, VZ, SR, MR, moving ? rz : 0.f);
}
FLOW float through(float a, float b) {
    return a > 0 ? fmaxf(0.f, fminf(a, b)) : fminf(0.f, fmaxf(a, b));
}
FLOW int corner(Neighbors n, bool west, bool north) {
    return north ? (west ? n.northwest : n.northeast) : (west ? n.southwest : n.southeast);
}
FLOW void turn(VIEW Neighbors n, int i, int a, int fx, int fz, int mix, float x, float z, float sharedFlow,
                                     float quarter, float factor, float rest, float spread, float spare) {
    const float diag = fminf(sharedFlow, fmaxf(0.f, __fmaf_rn(-factor, v(mix, i), quarter)));
    if (diag == 0) return;
    const float fromX = v(a, x < 0 ? n.right : n.left), fromZ = v(a, z < 0 ? n.down : n.up), here = v(a, i);
    float dx = diag * (fromZ - here), dz = diag * (fromX - here);
    const float sharpen = __fmaf_rn(-spread, v(mix, i), rest);
    if (sharpen > 0) {
        // Half the smaller discharge can't cancel all the spread between the
        // grid axis and the diagonal. The rest is spread across the weaker
        // axis, so take it back there, one cell upstream.
        const bool steep = fabsf(z) > fabsf(x), west = !(x < 0), north = !(z < 0);
        const float from = steep ? fromZ : fromX;
        const float u = from - v(a, corner(n, west, north)), next = v(a, corner(n, west != steep, north == steep)) - from;
        const float near = fabsf(u), far = u < 0 ? -next : next;
        // Limit the slope so a sharp edge can't overshoot, then spend no
        // more than this cell passes on from the cell upstream.
        const float size = sharpen * fmaxf(0.f, fminf(2.f * fminf(near, far), .5f * (near + far)));
        const float change = u < 0 ? -fminf(size, diag * from) : fminf(size, spare * from);
        if (steep)
            dx += change;
        else
            dz += change;
    }
#ifndef __CUDACC__
    // Avoid reading and rewriting both sediment faces for an exactly zero correction.
    [branch] if (dx == 0 && dz == 0) return;
#endif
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
KERNEL(diagonal) {
    INDEX;
    if (i >= PARAM.end) return;
#ifndef __CUDACC__
    if (!flags[snapshot(i)]) return;
#endif
    Neighbors n = neighbors(ARG i);
    const float x = through(v(Q, n.left), v(Q, i)), z = through(v(R, n.up), v(R, i));
    const float a = fabsf(x), b = fabsf(z), sharedFlow = .5f * fminf(a, b);
    if (sharedFlow == 0) return;
    const float quarter = .25f * (a + b), norm = __fmaf_rn(a, a, b * b), factor = divide(norm, fmaxf(1e-12f, 2.f * (a * b)));
    const float slope = divide(2.f * sharedFlow, fmaxf(1e-12f, fmaxf(a, b)));
    const float rest = sharedFlow * (1.f - slope), spread = __fmaf_rn(slope, slope, 1.f), spare = .5f * fabsf(a - b);
    turn(ARG n, i, C, SQ, SR, MIXS, x, z, sharedFlow, quarter, factor, rest, spread, spare);
    turn(ARG n, i, CM, MQ, MR, MIX, x, z, sharedFlow, quarter, factor, rest, spread, spare);
}
KERNEL(update) {
    INDEX;
    if (i >= PARAM.end) return;
#ifndef __CUDACC__
    if (!flags[snapshot(i)]) {
        // Word 1 belongs to the sentinel, outside the wet masks.
        if (last && (i & 63) == 0) InterlockedAdd(flags[1], 1u);
        return;
    }
#endif
    Neighbors n = neighbors(ARG i);
#ifndef __CUDACC__
    float src = 0, lift = 0, e = 0, lv = -1e9f;
    [branch] if (flags[snapshot(i)] & tileBoundary) {
        src = v(SRC, i);
        lift = v(LIFT, i);
        e = v(EDGE, i);
        lv = v(LEVEL, i);
    }
#else
    const float src = v(SRC, i), lift = v(LIFT, i), e = v(EDGE, i), lv = v(LEVEL, i);
#endif
    const float dv = (__fmaf_rn(PARAM.dx, src, v(Q, n.left)) + v(R, n.up)) - (v(Q, i) + v(R, i));
    const float ds = (v(SQ, n.left) + v(SR, n.up)) - (v(SQ, i) + v(SR, i));
    const float dm = (v(MQ, n.left) + v(MR, n.up)) - (v(MQ, i) + v(MR, i));
    float h = __fmaf_rn(PARAM.vdt, dv, v(H, i)), sand = fmaxf(0.f, __fmaf_rn(PARAM.vdt, ds, v(S, i))),
          mud = fmaxf(0.f, __fmaf_rn(PARAM.vdt, dm, v(M, i)));
    const float error = (v(TARGET, i) - lift) - h;
    if (PARAM.nudge && fabsf(error) > PARAM.band) h += error * PARAM.pull;
    h = fmaxf(0.f, h);
    if (e > 0 || lv > -1e8f) {
        const float full = h + lift;
        float lose = 0;
        if (e > 0 && full > .002f) lose = fminf(divide(full * outletRoot(full * full) * sqrtf(divide(e, PARAM.n2)) * PARAM.dt, PARAM.dx), .25f * h);
        if (lv > -1e8f) {
            GIVES(i, -PARAM.vdt * dv);
            const float want = fmaxf(0.f, lv - v(Z, i));
            if (want < h)
                lose = fmaxf(lose, h - want);
            else
                h = want;
        }
        if (lose > 0 && full > 0) {
            const bool held = lv > -1e8f;
            const float ratio = fminf(1.f, divide(lose, full)), a = ratio * sand * (held ? DRAINS(i) : v(SPEED, i)), b = ratio * mud * (held ? DRAINS(i) : 1.f);
            sand -= a;
            mud -= b;
            h -= fminf(lose, h);
            double sum = (double(v(EXPORT_MASS, i)) + v(REM, i)) + (double(a) + b);
            v(EXPORT_MASS, i) = float(sum);
            v(REM, i) = float(sum - double(v(EXPORT_MASS, i)));
        }
    }
#ifndef __CUDACC__
    // Momentum snapshots the active set before any update can change it.
    // Incoming water wakes the next ring on the very next substep.
    if (v(H, i) == 0 && h != 0) wetEdge(i, n);
#endif
    v(H, i) = h;
    v(S, i) = sand;
    v(M, i) = mud;
    const float full = h + lift;
    v(C, i) = full > 1e-5f ? divide(sand * v(SPEED, i), full) : 0;
    v(CM, i) = full > 1e-5f ? divide(mud, full) : 0;

#ifdef __CUDACC__
    // Each active tile occupies exactly two whole warps. Send only their
    // bit masks to the worker until all substeps are ready to publish.
    if (flags) {
        const unsigned mask = __ballot_sync(0xffffffffu, h >= .002f);
        if ((i & 31) == 0) flags[i >> 5] = mask;
        if (!isfinite(h + sand + mud + v(Q, i) + v(R, i) + v(EXPORT_MASS, i) + v(REM, i))) atomicExch(flags, 1u);
    }
#else
    if (last) {
        if (last == 1 && h >= .002f) InterlockedOr(flags[i >> 5], 1u << (i & 31));
        if (!isfinite(h + sand + mud + v(Q, i) + v(R, i) + v(EXPORT_MASS, i) + v(REM, i))) InterlockedOr(flags[0], 1u);
    }
#endif
}
