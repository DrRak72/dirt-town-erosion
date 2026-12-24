// Preparation, bed force, and turbulence for lapse.cu. One cell at a time, these mirror world.h, eddies.h, and physics.h.
constexpr float gravity = 9.81f, density = 1000, karman = .4f, grain = .00025f, heavy = 1.65f, stirring = .15f, uneven = .005f;
constexpr float mudSettle = .001f, trickle = .3f, spill = .01f, scourFraction = .05f;
constexpr float overfall = .3f, plunge = .06f, roller = .07f, wake = 10, bedShare = .2f, reattach = 6, steep = .18f, sheer = .30f, lee = .0135f, recovered = 20;
constexpr float amplify = 2.2f * 2.2f - 1, seamShare = .004f, tightest = .1f, horseshoe = 3.14f;
FLOW float clampf(float x, float a, float b) { return fminf(b, fmaxf(a, x)); }
FLOW float square(float x) { return x * x; }
FLOW float fade(float x) { return 1 / (1 + x * (1 + x * (.5f + x * (1.f / 6 + x * (1.f / 24))))); }
// Any cell within a few tiles. Tile 0 stands for all the ground without a tile.
FLOW int shift(const View& v, int i, int dx, int dz) {
    int t = i >> 6, x = (i & 7) + dx, y = ((i >> 3) & 7) + dz;
    if (x >= -8 && x < 16 && y >= -8 && y < 16) {  // No need to look up the neighbor's own links.
        const Neighbors n = v.tiles[t];
        const int beside = x < 0 ? n.left : x > 7 ? n.right : t * 64;
        const int there = y < 0 ? (x < 0 ? n.northwest : x > 7 ? n.northeast : n.up) : y > 7 ? (x < 0 ? n.southwest : x > 7 ? n.southeast : n.down) : beside;
        return (beside ? there : 0) + (y & 7) * 8 + (x & 7);
    }
    while (x < 0) t = v.tiles[t].left >> 6, x += 8;
    while (x > 7) t = v.tiles[t].right >> 6, x -= 8;
    while (y < 0) t = v.tiles[t].up >> 6, y += 8;
    while (y > 7) t = v.tiles[t].down >> 6, y -= 8;
    return t * 64 + y * 8 + x;
}
FLOW bool accepts(const View& v, int i, float change) {
    const float hold = v(SHUT, i);
    return hold == 0 || hold == (change < 0 ? 3.f : 2.f);
}
FLOW float excess(float force, float threshold) {
    if (!(threshold > 0)) return fmaxf(0.f, force);
    const float x = force / threshold;
    if (x > 1.7f) return force - threshold;
    if (!(x > .52f)) return 0;
    return threshold * (((-.144f * x + .904f) * x - .823f) * x + .204f);
}
FLOW float suspendedSand(float shear, float fall) {
    if (!(shear > 0)) return 0;
    return fminf(1.f, 2.5f * expf(-fall / (.4f * sqrtf(shear / density))));
}
FLOW float sandRoughness(const View& v, float speed, float depth) {
    const float push = speed * speed / (heavy * gravity * grain), h = fmaxf(depth, .02f);
    const float ripple = fminf(.02f * h, grain * (push <= 50 ? 150.f : push <= 250 ? 182.5f - .65f * push : 20.f));
    const float mega = push <= 50 ? .0002f * push * h : push <= 550 ? (.011f - .00002f * push) * h : 0;
    const float dune = push <= 100 ? .0004f * push * h : push <= 600 ? (.048f - .00008f * push) * h : 0;
    const float height = fmaxf(3 * grain, sqrtf(ripple * ripple + square(fminf(mega, .2f)) + dune * dune));
    const float n = uneven + powf(h, 1.f / 6) / (18 * log10f(12 * h / height));
    return v.q.n2 > 0 ? n * n / v.q.n2 : 1;
}
FLOW float sandShare(const View& v, int i) {
    const float loose = v(DEP, i);
    if (loose > .02f) return clampf(v(DEPS, i) / loose, 0, 1);
    return v(KD, i) > 0 && !(v(GRAVEL, i) > 0) ? v(SAND, i) : 0;
}
FLOW float grainShare(const View& v, int i) {
    if (!(v.q.n2 > 0)) return 1;
    const float ratio = .01255f / sqrtf(v.q.n2 * (1 + v(ROUGH, i)));
    return fminf(1.f, ratio * sqrtf(ratio));
}
FLOW float wallSide(const View& v, float depth, float bed, int j) {
    const float rise = v(BED, j) - bed;
    if (!(rise > 0 && rise < 1e5f)) return 0;
    const float tall = fminf(rise, depth), slanted = sqrtf(tall * tall + v.q.dx * v.q.dx) - v.q.dx;
    return slanted + (tall - slanted) * clampf((rise / v.q.dx - .7f) / .6f, 0, 1);
}
FLOW float walls(const View& v, int i, int a, int b) {
    const float depth = v(FULL, i), bed = v(BED, i);
    return depth > .02f && bed < 1e5f ? wallSide(v, depth, bed, a) + wallSide(v, depth, bed, b) : 0;
}
FLOW float rub(const View& v, int i) {  // friction() in eddies.h
    return fminf(.49f, sqrtf(gravity * v.q.n2 * (1 + v(ROUGH, i)) / cbrtf(fmaxf(v(FULL, i), .02f))) / karman);
}
FLOW float slant(const View& v, int i) {
    const float spin = v(SPIN, i);
    return spin == 0 ? 0 : 2 / (karman * karman) * (1 - .5f * rub(v, i)) * spin;
}
FLOW bool joined(const View& v, int i, int j) {
    const float a = v(FULL, i), b = v(FULL, j), za = v(BED, i), zb = v(BED, j);
    return a > .02f && b > .02f && fmaxf(za, zb) < fminf(za + a, zb + b);
}
CELLS(derived) {
    v(BED, i) = v(GROUND, i) + (accepts(v, i, v(ACC, i)) ? v(ACC, i) : 0.f);
}

// ---- layer()
CELLS(layerCells) {
    const Neighbors n = neighbors(v, i);
    const float h = v(FULL, i), lift = fmaxf(0.f, h - v.q.cap), shear = v(TE, i);
    v(LIFT, i) = lift, v(H, i) = h - lift, v(Z, i) = v(BED, i) + lift;
    const float a = v(Q, i) + v(Q, n.left), b = v(R, i) + v(R, n.up);
    const float share = suspendedSand(shear, v.q.ws);
    float az = 1;
    if (h > .02f && shear > 0) {
        const float speed = .5f * sqrtf(a * a + b * b) / h;
        if (v(SWEEP, i) > speed) az = fminf(4.f, v(SWEEP, i) / fmaxf(speed, .01f));
        else if (share < 1) {
            const float bed = 1.64f * sqrtf(heavy * gravity * grain * fmaxf(0.f, shear * grainShare(v, i) / .16779f - 1));
            az = speed <= bed ? 1.f : bed / (share * bed + (1 - share) * speed);
        }
    }
    v(SPEED, i) = az;
    float cx = 0, cz = 0;
    if (h > .02f && shear > .1f && az > 0) {
        const float x = .5f * a / h, z = .5f * b / h, speed = sqrtf(x * x + z * z);
        if (speed > .05f) {
            const auto slope = [&](int back, int ahead) {
                const bool p = joined(v, i, back), q = joined(v, i, ahead);
                const float rise = p && q ? .5f * (v(BED, ahead) - v(BED, back)) : q ? v(BED, ahead) - v(BED, i) : p ? v(BED, i) - v(BED, back) : 0;
                return clampf(rise / v.q.dx, -.6f, .6f);
            };
            const float u = sqrtf(shear / density), drift = tanhf(.55f * v.q.ws / (karman * u)) * fmaxf(0.f, 1.28f - 1.9f * rub(v, i));
            float across = ((1 - share) + share * drift) * slant(v, i);
            const float pull = 9 * powf(grain / h, .3f) * sqrtf(shear / (density * heavy * gravity * grain));
            across -= (slope(n.up, n.down) * x - slope(n.left, n.right) * z) / (speed * pull);
            across *= az;
            cx = -z * across, cz = x * across;
        }
    }
    v(T0, i) = cx, v(T1, i) = cz;
    const float eddies = h * h * sqrtf(shear / density) / v.q.dx, mix = .5f * eddies;
    v(STIR, i) = stirring * eddies;
    v(MIX, i) = mix;
    v(MIXS, i) = mix > 0 ? mix * share / fmaxf(az, .001f) : 0;
    v(T2, i) = walls(v, i, n.left, n.right), v(T3, i) = walls(v, i, n.up, n.down);
}
CELLS(layerFaces) {
    const Neighbors n = neighbors(v, i);
    const float most = .05f / v.q.dtmax, per = .5f / v.q.dx;
    const auto roll = [&](int k, int j) {
        const float mean = .5f * (v(k, i) + v(k, j));
        return mean != 0 && joined(v, i, j) ? clampf(mean, -most, most) : 0.f;
    };
    v(ROLLX, i) = roll(T0, n.right), v(ROLLZ, i) = roll(T1, n.down);
    const auto drag = [&](int k, int j) {
        const float longer = 1 + per * (v(k, i) + v(k, j));
        return (1 + .5f * (v(ROUGH, i) + v(ROUGH, j))) * (longer > 1 ? longer * cbrtf(longer) : 1) - 1;
    };
    v(DRAGX, i) = drag(T3, n.right), v(DRAGZ, i) = drag(T2, n.down);
}
CELLS(finished) {
    v(FULL, i) = v(H, i) + v(LIFT, i);
}
// The test in refresh() for tiles that need work.
FLOW bool needed(const View& v, int i) { return v(H, i) >= .002f || v(SRC, i) > 0 || v(S, i) + v(M, i) > 1e-6f || v(LEVEL, i) > -1e8f; }
// Speed of the water for the choice of the next time step. The next update splits the water into H and LIFT again.
FLOW float nextDepth(const View& v, int i) { const float h = v(FULL, i); return h - fmaxf(0.f, h - v.q.cap); }
FLOW float nextSpeed(const View& v, int i) {
    const float a = v(Q, i), b = v(R, i);
    return a == 0 && b == 0 ? 0 : sqrtf(a * a + b * b) / fmaxf(nextDepth(v, i), .05f);
}

// ---- stress()
CELLS(stressCells) {
    const Neighbors n = neighbors(v, i);
    const float blend = fminf(1.f, v.q.tick / 10.f), h = v(FULL, i);
    float t = 0;
    if (h >= .02f) {
        const float a = v(Q, i) + v(Q, n.left), b = v(R, i) + v(R, n.up);
        const float y1 = icb(h), y2 = y1 * y1, y4 = y2 * y2, y7 = y4 * y2 * y1;
        const float a2 = a * a, b2 = b * b, both = a2 + b2;
        if (v(DEP, i) > .02f || v(SAND, i) > .5f || v(ROUGH, i) != 0) {
            const float share = clampf((sandShare(v, i) - .5f) / .4f, 0, 1);
            const float want = share > 0 ? share * (sandRoughness(v, .5f * sqrtf(both) / h, h) - 1) : 0;
            v(ROUGH, i) += (want - v(ROUGH, i)) * blend;
        }
        t = .25f * density * gravity * v.q.n2 * (1 + v(ROUGH, i)) * y7 * both;
        const float longer = both > 0 ? (walls(v, i, n.up, n.down) * a2 + walls(v, i, n.left, n.right) * b2) / (both * v.q.dx) : 0;
        if (longer > .01f) t *= cbrtf(1 + longer);
        if (v(EDGE, i) > 0) t = fmaxf(t, density * gravity * h * v(EDGE, i));
    }
    v(TAU, i) += (t - v(TAU, i)) * blend;
}

// ---- turbulence()
FLOW bool deep(const View& v, int i) { return v(FULL, i) > .02f && v(GROUND, i) < 1e5f; }
FLOW float discharge(const View& v, int i, const Neighbors& n) { return .5f * sqrtf(square(v(Q, i) + v(Q, n.left)) + square(v(R, i) + v(R, n.up))); }
CELLS(currents) {
    const Neighbors n = neighbors(v, i);
    const float h = v(FULL, i), half = h > .02f ? .5f / h : 0;
    v(UX, i) = half * (v(Q, i) + v(Q, n.left)), v(UZ, i) = half * (v(R, i) + v(R, n.up));
}
FLOW float impact(const View& v, int i, const Neighbors& n) {
    const float here = v(BED, i), h = v(FULL, i), highest = v(EDGE, i) > 0 ? 1e5f : 1e9f, dx = v.q.dx;
    const auto rise = [&](int j) { const float top = v(BED, j); return top < highest ? top - here : 0.f; };
    const float tall = fmaxf(fmaxf(rise(n.left), rise(n.right)), fmaxf(rise(n.up), rise(n.down)));
    if (!(tall > .5f * h)) return 0;
    const auto wall = [&](int j) { return rise(j) > .5f * h; };
    float nx = 0, nz = 0;
    for (int z = -2; z <= 2; ++z)
        for (int x = -2; x <= 2; ++x)
            if ((x || z) && wall(shift(v, i, x, z))) nx -= x, nz -= z;
    const float size = sqrtf(nx * nx + nz * nz);
    if (!(size > 0)) return 0;
    nx /= size, nz /= size;
    const int ox = nx > .383f ? 1 : nx < -.383f ? -1 : 0, oz = nz > .383f ? 1 : nz < -.383f ? -1 : 0;
    const float pace = ox && oz ? 1.4142f * dx : dx;
    const auto from = [&](int away, int along) { return shift(v, i, ox * away - oz * along, oz * away + ox * along); };
    const float most = fminf(3 * fmaxf(h, .25f), 4.f);
    float wide = pace;
    for (int side = -1; side <= 1; side += 2)
        for (int k = 1; k * pace <= most; ++k) {
            if (!wall(from(-1, side * k))) break;
            wide += pace;
        }
    wide = fminf(wide, most);
    const float span = fmaxf(1.f, 2 * wide);
    float toward = 0, depth = h, ground = here;
    for (int k = 1; k * pace <= fmaxf(span, 4.f); ++k) {
        const int j = from(k, 0);
        if (j < 64 || wall(j)) break;
        if (!(v(FULL, j) > .05f)) continue;
        ground = fmaxf(ground, v(BED, j));
        const float speed = k * pace <= span ? -(v(UX, j) * nx + v(UZ, j) * nz) : 0;
        if (speed > toward) toward = speed, depth = v(FULL, j);
    }
    if (!(toward > .1f)) return 0;
    const float hole = 2 * powf(wide, .65f) * powf(depth, .35f) * powf(toward * toward / (gravity * depth), .215f);
    const float whirl = horseshoe * fmaxf(0.f, 1 - (ground - here) / hole), whole = fminf(1.f, 2 * tall / h - 1);
    v(SWEEP, i) = toward * sqrtf(whole * (1 + whirl) / (1 + horseshoe));
    const float approach = whole * density * gravity * v.q.n2 * (1 + v(ROUGH, i)) * toward * toward / cbrtf(depth);
    return (fmaxf(0.f, approach - v(TAU, i)) + approach * whirl) / (bedShare * density);
}
CELLS(seamsAndBends) {  // T0 holds the seams, and T1 the bends.
    v(T0, i) = v(T1, i) = 0, v(SWEEP, i) = 0;
    const float ux = v(UX, i), uz = v(UZ, i), s2 = ux * ux + uz * uz;
    if (!(s2 > .0025f) || !deep(v, i)) return;
    const Neighbors n = neighbors(v, i);
    const float s = sqrtf(s2), tx = ux / s, tz = uz / s, per = 1 / v.q.dx, h = v(FULL, i);
    const auto slope = [&](int k, int back, int ahead) {
        const bool a = deep(v, back), b = deep(v, ahead);
        return a && b ? .5f * per * (v(k, ahead) - v(k, back)) : b ? per * (v(k, ahead) - v(k, i)) : a ? per * (v(k, i) - v(k, back)) : 0.f;
    };
    const int reach = int(clampf(floorf(h * per + .5f), 1, 4));
    float side[2] = {s, s}, open[2] = {0, 0};
    int cells = 0;
    for (int k = 0; k < 2; ++k)
        for (int c = 1; c <= reach; ++c) {
            const float x = (k ? tz : -tz) * c, z = (k ? -tx : tx) * c;
            const int j = shift(v, i, int(roundf(x)), int(roundf(z)));
            if (!deep(v, j)) break;
            side[k] = v(UX, j) * tx + v(UZ, j) * tz, ++cells;
            open[k] += fminf(1.f, v(FULL, j) / h) / reach;
        }
    const float turned = tx * tx * slope(UZ, n.left, n.right) - tz * tz * slope(UX, n.up, n.down) + tx * tz * (slope(UZ, n.up, n.down) - slope(UX, n.left, n.right));
    v(T1, i) = clampf(h * turned / s, -tightest, tightest) * open[0] * open[1];
    const float differ = cells ? fabsf(side[0] - side[1]) * fminf(1.f, 2 * h * per / cells) : 0;
    const float drag = 2 * v(TAU, i) / (density * s2), calm = drag * s / (.09f * fmaxf(differ, 1e-6f));
    v(T0, i) = fmaxf(seamShare * differ * differ * fmaxf(0.f, 1 - calm), impact(v, i, n));
}
FLOW void relax(const View& v, int i) {
    if (!deep(v, i) || v(BED, i) > 1e5f) {
        v(KT, i) = v(FALL, i) = v(EDDY, i) = v(GAP, i) = v(DROP, i) = v(FEED, i) = v(SPIN, i) = 0;
        return;
    }
    const Neighbors n = neighbors(v, i);
    const int from[4] = {n.left, n.right, n.up, n.down};
    const float in[4] = {v(Q, n.left), -v(Q, i), v(R, n.up), -v(R, i)}, dx = v.q.dx, h = v(FULL, i);
    const float a = fabsf(v(Q, i) + v(Q, n.left)), b = fabsf(v(R, i) + v(R, n.up));
    const float path = a + b > 0 ? dx * sqrtf(a * a + b * b) / (a + b) : dx;
    const float here = v(BED, i), u2 = square(v(UX, i)) + square(v(UZ, i));
    float through = 0, out = 0, energy = 0, weighted = 0, carried = 0, height = 0, edge = 0, turning = 0, stirred = 0, fed = 0;
    for (int k = 0; k < 4; ++k) {
        if (in[k] <= 0) { out -= in[k]; continue; }
        through += in[k];
        const int j = from[k];
        const Neighbors m = neighbors(v, j);
        const int jj = k == 0 ? m.left : k == 1 ? m.right : k == 2 ? m.up : m.down;
        const float hj = v(FULL, j), zj = v(BED, j), zjj = v(BED, jj);
        if (v(KT, j) > 0) {
            const float e = in[k] * v(KT, j) * fade(path / (wake * clampf(hj, .05f, .5f)));
            energy += e, weighted += e * v(FALL, j);
        }
        const float v2 = square(v(UX, j)) + square(v(UZ, j));
        const float step = zj - here, before = zjj < 1e5f ? fmaxf(0.f, zjj - zj) : 0, sink = step + hj - h;
        const float dive = step > 1e-3f ? clampf(sink / step, 0, 1) : 1;
        if (step - before > overfall) {
            const float head = fminf(step - before, sink + dive * (v2 - u2) / (2 * gravity));
            if (head > 0) {
                const float e = plunge * gravity * in[k] * head;
                energy += e, weighted += e * head;
            }
        } else if (v2 > gravity * hj && h > hj) {
            const float drag = 1 + (k == 0 ? v(DRAGX, n.left) : k == 1 ? v(DRAGX, i) : k == 2 ? v(DRAGZ, n.up) : v(DRAGZ, i));
            const float lost = sink + (v2 - u2) / (2 * gravity) - v.q.n2 * drag * v2 / (hj * cbrtf(hj)) * path;
            const float e = roller * gravity * in[k] * lost;
            carried += e;
            if (e > 0) stirred += e, fed += e * discharge(v, j, m);
        }
        const float dropj = v(DROP, j), gapj = v(GAP, j);
        const float away = dropj > 0 ? fmaxf(0.f, -gapj) * reattach : 0;
        const float reach = (dropj > 0 ? 6.67f : 4.9f) * fmaxf(hj, .05f);
        const float left = in[k] * v(EDDY, j) * (dropj > 0 && gapj > 0 ? 1 : fade(1.08f * path / (reach + away)));
        carried += left, stirred += left, fed += left * v(FEED, j);
        const float fresh = step * (1 - dive) * clampf((step / path - steep) / (sheer - steep), 0, 1);
        const bool open = gapj > 0, starts = !open && fresh > .3f * dropj;
        height += in[k] * (open ? gapj + fminf(step, fresh) : starts ? fresh : gapj);
        edge += in[k] * (starts ? fresh : dropj);
        turning += in[k] * v(SPIN, j);
    }
    const bool some = energy > 1e-9f;
    const float widest = fmaxf(fmaxf(through, out), 1e-4f);
    v(KT, i) = some ? energy / widest : 0, v(FALL, i) = some ? weighted / energy : 0;
    const float own = discharge(v, i, n);
    float g = 0, d = 0;
    if (through > 1e-6f) {
        g = fminf(height / through, .8f * h);
        d = fmaxf(edge / through, g);
        if (g > 0 && d > .05f) {
            const float over = sqrtf(u2) * h / fmaxf(h - d, .2f * h), low = fminf(1.f, square(d / (.21f * h)));
            const float e = through * lee * over * over * low;
            if (e > carried) carried = stirred = e, fed = e * own;
        }
        g -= path / reattach;
        if (!(d > .05f) || g < d * (1 - recovered / reattach)) g = d = 0;
    }
    v(GAP, i) = g, v(DROP, i) = d;
    const float seam = v(T0, i), e = fmaxf(carried / widest, seam), kept = e > 1e-9f ? e : 0;
    v(EDDY, i) = kept;
    v(FEED, i) = kept == 0 ? 0 : e > seam ? fed / stirred : own;
    const float alpha = rub(v, i), keep = fade(path * 2 * karman * karman * alpha / ((1 - 2 * alpha) * h));
    const float s = through > 1e-6f ? turning / through * keep + v(T1, i) * (1 - keep) : v(T1, i);
    v(SPIN, i) = fabsf(s) > 1e-5f ? s : 0;
}
// All cells of one color at a time, like the squares of a chessboard. No cell reads another that changes with it.
FLOW void sweepCells(const View& v, int i, int turn) {
    if ((((i >> 3) + i) & 1) == turn) relax(v, i);
}
CELLS(forces) {
    v(SPARE, i) = 0;
    if (!deep(v, i)) { v(TE, i) = v(TAU, i); return; }
    const float h = v(FULL, i), d = v(DROP, i), eddy = v(EDDY, i), seam = v(T0, i);
    float t = v(TAU, i), open = 1;
    if (d > 0) {
        const float x = reattach * (1 - v(GAP, i) / d);
        t *= x < reattach ? .44f * fmaxf(0.f, 1 - square((x - 3.9f) / 2.1f)) : 1 - fade((x - reattach) / 4.6f);
        open = clampf(x / reattach, 0, 1);
    }
    const Neighbors n = neighbors(v, i);
    const float own = discharge(v, i, n);
    if (v(KT, i) > 0 && v(FALL, i) > 1e-3f) {
        const float pool = 1.9f * powf(v(FALL, i), .225f) * powf(fmaxf(own, 1e-3f), .54f);
        t += bedShare * density * v(KT, i) * clampf(1 - h / pool, 0, 1);
    }
    const float speed = fminf(v(FEED, i), own) / h;
    const float most = amplify * density * gravity * v.q.n2 * (1 + v(ROUGH, i)) * speed * speed / cbrtf(h);
    const float whole = bedShare * density * fmaxf(eddy * open, seam), digs = fmaxf(fminf(whole, most), bedShare * density * seam);
    t += digs;
    const float across = slant(v, i), slanted = sqrtf(1 + across * across);
    v(TE, i) = t * slanted, v(SPARE, i) = (whole - digs) * slanted;
}
CELLS(spiral) {  // T2 along the current, T3 across it.
    v(T2, i) = v(T3, i) = 0;
    const float spin = v(SPIN, i);
    if (spin == 0) return;
    const float a = rub(v, i), beta = fminf(.5f, a * (5 - a * (15.6f - 37.5f * a))) * spin, ux = v(UX, i), uz = v(UZ, i);
    v(T2, i) = 2 * beta * ux * uz, v(T3, i) = beta * (uz * uz - ux * ux);
}
CELLS(spiralForce) {  // T4 and T5
    v(T4, i) = v(T5, i) = 0;
    if (!deep(v, i)) return;
    const Neighbors n = neighbors(v, i);
    const auto face = [&](int k, int j) {
        const float both = v(k, i) + v(k, j);
        if (both == 0 || !deep(v, j)) return 0.f;
        const float a = v(BED, i), b = v(BED, j);
        return .5f * both * fmaxf(0.f, fminf(a + v(FULL, i), b + v(FULL, j)) - fmaxf(a, b));
    };
    const float scale = 1 / v.q.dx / v(FULL, i);
    v(T4, i) = -scale * (face(T2, n.right) - face(T2, n.left) + face(T3, n.down) - face(T3, n.up));
    v(T5, i) = -scale * (face(T3, n.right) - face(T3, n.left) - face(T2, n.down) + face(T2, n.up));
}
CELLS(pushes) {
    const Neighbors n = neighbors(v, i);
    const float level = .5f * v.q.dx / gravity, ease = fminf(1.f, v.q.tick / 10.f);
    const bool here = deep(v, i);
    v(PUSHX, i) = here && deep(v, n.right) ? v(PUSHX, i) + (level * (v(T4, i) + v(T4, n.right)) - v(PUSHX, i)) * ease : 0;
    v(PUSHZ, i) = here && deep(v, n.down) ? v(PUSHZ, i) + (level * (v(T5, i) + v(T5, n.down)) - v(PUSHZ, i)) * ease : 0;
}
