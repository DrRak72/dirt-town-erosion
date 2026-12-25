// Bed change for lapse.cu: mixing, digging, settling, banks, and slides.
//
// Only published river physics, without limits that were tuned for play. The bed changes `fast` times as much as the
// water's load does (the morphological factor in Delft3D). 1 is real time.
//
// ACC holds the changes that the game hasn't written yet, and the bed already includes them. The physics stops at
// `ahead` meters of them, so a slow game or co-op link can't fall behind for good.
FLOW int hop(const View& v, int i, int dir) {  // One cell left, right, up, or down.
    const Neighbors& b = v.tiles[i >> 6];
    const int n = i & 63;
    if (dir == 0) return n & 7 ? i - 1 : b.left + n + 7;
    if (dir == 1) return (n & 7) != 7 ? i + 1 : b.right + n - 7;
    if (dir == 2) return n >> 3 ? i - 8 : b.up + n + 56;
    return (n >> 3) != 7 ? i + 8 : b.down + n - 56;
}
FLOW bool canCut(const View& v, int i) { return accepts(v, i, -1) && v(ACC, i) > -v.q.ahead; }
FLOW bool canFill(const View& v, int i) { return accepts(v, i, 1) && v(ACC, i) < v.q.ahead; }
FLOW float natural(const View& v, int i) { return v(KD, i) <= 0 ? 0 : fmaxf(0.f, v(BED, i) - v(DEP, i) - v(ZMIN, i)); }
// The water already stands on every change up to the start of this update, written or not. Only later ones take up room.
FLOW float fillSpace(const View& v, int i) { return fmaxf(0.f, .5f * v(FULL, i) - fmaxf(0.f, v(GROUND, i) + v(ACC, i) - v(BED, i))); }
struct Wear { float rate, sandy, gravel; };
FLOW Wear wear(const View& v, int i, float shear) {
    const Wear none = {0, 0, 0};
    if (!(v(KD, i) > 0)) return none;
    const float rate = v(KD, i) * excess(shear, v(TC, i));
    if (!(rate > 0)) return none;
    if (v(GRAVEL, i) > 0) {
        const Wear mixed = {rate * fmaxf(0.f, 1 - v(LAG, i) / v.q.armor) * (1 - v.q.coarse), v(SAND, i), v.q.coarse / (1 - v.q.coarse)};
        return mixed;
    }
    const Wear plain = {rate, v(SAND, i), 0};
    return plain;
}
FLOW float sideForce(const View& v, int bank, int water) {
    return v(FULL, bank) > .05f ? .5f * (v(TE, bank) + v(TE, water)) : v(TE, water);
}
FLOW bool stalled(const View& v, int i, const Neighbors& n) {
    const float h = v(FULL, i);
    if (h > .02f || !(v(S, i) + v(M, i) > 0)) return false;
    return !(h > .002f) || discharge(v, i, n) < trickle * h;
}
FLOW float channel(const View& v, int i, int j) {
    const float depth = v(FULL, j);
    return depth > .02f && v(BED, j) <= v(BED, i) + v(FULL, i) ? depth : 0;
}
constexpr float movingSand = .05f;    // Shields number at which sand starts to move.
constexpr float sandWeight = 1000 * gravity * heavy * grain;  // Pascals for each unit of the Shields number.
constexpr float dense = .2f;          // Water with this much soil by volume no longer flows like water.
constexpr float commitStep = .002f;   // Meters.
constexpr float mudRest = .1f;        // Mud settles only where the force on the bed is less than this, in pascals (Krone 1962).
// Sand that a current carries in balance with its bed, as a share of the discharge (Engelund and Hansen 1967).
FLOW float sandLoad(float speed, float depth, float force) {
    const float shields = force / sandWeight;
    if (!(shields > movingSand) || !(depth > 0)) return 0;
    return fminf(dense, .05f * sqrtf(grain / (heavy * gravity)) * speed / depth * shields * sqrtf(shields));
}
FLOW float fullForce(const View& v, int i) { return fmaxf(v(TAU, i), v(TE, i)) + v(SPARE, i); }
FLOW float heldSand(const View& v, int i, float h, float q) {  // As a depth of sand in this cell's water.
    return fminf(dense, sandLoad(q / h, h, fullForce(v, i)) / fmaxf(.05f, v(SPEED, i))) * h;
}
FLOW float sandCreep(const View& v, float force) {  // Share of a step in loose sand that rolls downhill in one update.
    const float shields = force / sandWeight;
    if (!(shields > movingSand)) return 0;
    const float rolling = 8 * powf(shields - movingSand, 1.5f) * sqrtf(heavy * gravity * grain) * grain / .6f;  // Meyer-Peter and Mueller
    return fminf(.2f, v.q.fast * 1.5f * sqrtf(movingSand / shields) * rolling * v.q.tick / (v.q.dx * v.q.dx));  // Ikeda 1982
}
// ---- Mixing between neighbors. T0 and T1 hold sand and mud through the right face, T2 and T3 through the lower one.
CELLS(mixFaces) {
    const Neighbors n = neighbors(v, i);
    const float a = v(FULL, i), dx = v.q.dx, scale = v.q.tick / (dx * dx);
    const auto across = [&](int j, float flow, int sandPlane, int mudPlane) {
        v(sandPlane, i) = v(mudPlane, i) = 0;
        const float b = v(FULL, j);
        if (!(a > .002f && b > .002f) || !(v(S, i) + v(S, j) + v(M, i) + v(M, j) > 0)) return;
        const float step = v(BED, j) - v(BED, i), shared = fminf(a - fmaxf(0.f, step), b + fminf(0.f, step));
        if (!(shared > .002f)) return;
        const float stress = .5f * (v(TE, i) + v(TE, j)), speed = fabsf(flow) / shared;
        const float artificial = .5f * speed * fmaxf(0.f, dx - speed * v.q.dt), turbulent = .5f * shared * sqrtf(stress / density);
        const float diffuse = turbulent - artificial;
        if (!(diffuse > 0)) return;
        const float volume = shared * fminf(.2f, scale * diffuse);
        const float mixed = shared * fminf(.2f, scale * fmaxf(0.f, suspendedSand(stress, v.q.ws) * turbulent - artificial));
        v(sandPlane, i) = mixed * (v(S, i) / v(FULL, i) - v(S, j) / v(FULL, j));
        v(mudPlane, i) = volume / v(FULL, i) * v(M, i) - volume / v(FULL, j) * v(M, j);
    };
    across(n.right, v(Q, i), T0, T1);
    across(n.down, v(R, i), T2, T3);
}
CELLS(mixCells) {
    const Neighbors n = neighbors(v, i);
    v(S, i) += (v(T0, n.left) - v(T0, i)) + (v(T2, n.up) - v(T2, i));
    v(M, i) += (v(T1, n.left) - v(T1, i)) + (v(T3, n.up) - v(T3, i));
}
// ---- Banks. T0 to T3 hold what the water to the left, right, above, and below takes from this cell. T4 and T5 limit it
// to the soil that this cell has and the room in its water. T7 is the depth of the channels that a drying film drains to.
CELLS(planDrains) {
    const Neighbors n = neighbors(v, i);
    v(T7, i) = stalled(v, i, n) ? channel(v, i, n.left) + channel(v, i, n.right) + channel(v, i, n.up) + channel(v, i, n.down) : 0;
}
CELLS(planBanks) {
    for (int k = 0; k < 4; ++k) v(T0 + k, i) = 0;
    if (!canCut(v, i) || v(GROUND, i) >= 1e5f) return;
    const float here = v(BED, i), own = v(FULL, i);
    const bool loose = v(DEP, i) > .01f;
    for (int k = 0; k < 4; ++k) {
        const int j = hop(v, i, k);
        const float face = v(FULL, j), tall = here - v(BED, j);
        if (face < .05f || tall < .1f || tall > 1e5f) continue;
        const float shear = own > .05f ? .5f * (v(TE, i) + v(TE, j)) : v(TE, j), have = loose ? v(DEP, i) : natural(v, i);
        const float rate = loose ? v.q.kdep * excess(shear, v.q.tcdep) : wear(v, i, shear).rate;
        float wet = fminf(tall, face);
        if (own > .05f) wet *= clampf((tall / v.q.dx - .4f) / .4f, 0, 1);
        const float room = fmaxf(0.f, 1 - (v(S, j) + v(M, j)) / face / dense);
        v(T0 + k, i) = fminf(v.q.side * rate * room * wet / v.q.dx * v.q.tick, have);
    }
}
CELLS(planShares) {
    const Neighbors n = neighbors(v, i);
    const float offered = v(T0, i) + v(T1, i) + v(T2, i) + v(T3, i);
    const float requested = v(T1, n.left) + v(T0, n.right) + v(T3, n.up) + v(T2, n.down);
    v(T4, i) = offered > 0 ? fminf(v(DEP, i) > .01f ? v(DEP, i) : natural(v, i), .25f) / offered : 0;
    v(T5, i) = requested > 0 ? fmaxf(0.f, dense * v(FULL, i) - v(S, i) - v(M, i)) / requested : 0;
}
FLOW float bank(const View& v, int i, int j, int dir) {
    const float ask = v(T0 + dir, i);
    return ask > 0 ? ask * fminf(1.f, fminf(v(T4, i), v(T5, j))) : 0;
}
FLOW float spare(const View& v, int i) {
    const int b = v.t.where[i >> 6], y = b / v.q.bc * 8 + ((i >> 3) & 7), x = b % v.q.bc * 8 + (i & 7);
    const bool rows = y == 0 || y == v.q.rows - 1;
    const int in = (rows ? y : x) == 0 ? 1 : -1, most = (rows ? v.q.rows : v.q.cols) - 1;
    const auto bed = [&](int cells) { const int d = (cells < most ? cells : most) * in; return v(BED, shift(v, i, rows ? 0 : d, rows ? d : 0)); };
    // Where the river bends, there can be no water straight inland from here, and so no tile.
    const float behind = bed(8), near = bed(16), away = bed(40), none = near < 1e5f || away < 1e5f ? 1e9f : 0;
    const float slope = fminf(near < 1e5f ? (near - behind) / 8 : none, away < 1e5f ? (away - behind) / 32 : none) / v.q.dx;
    return fmaxf(0.f, v(BED, i) - behind + 8 * v.q.dx * clampf(slope, spill, .1f));
}
CELLS(planCells) {
    const float fast = v.q.fast, slow = 1 / fast;
    float dz = 0, ds = 0, dm = 0, dd = 0, dds = 0, dl = 0;
    const float h = v(FULL, i), dep = v(DEP, i), s = v(S, i), m = v(M, i);
    if (v(GROUND, i) < 1e5f) {
        const Neighbors near = neighbors(v, i);
        const float tau = v(TE, i), sandy = dep > 1e-6f ? clampf(v(DEPS, i) / dep, 0, 1) : 0;
        for (int k = 0; k < 4; ++k) {
            const int n = hop(v, i, k);
            const float lose = bank(v, i, n, k);
            if (lose > 0) {
                const float side = sideForce(v, i, n);
                v(PEAK, i) = fmaxf(v(PEAK, i), side);
                dz -= lose;
                if (dep > .01f) dd -= lose, dds -= lose * sandy;
                else dl += lose * wear(v, i, side).gravel;
            }
            if (h > .02f && v(T7, n) > 0 && channel(v, n, i) > 0) {
                const float share = h / v(T7, n);
                ds += share * v(S, n), dm += share * v(M, n);
            }
            const float gain = bank(v, n, i, k ^ 1) * slow;
            if (gain > 0) {
                const float there = v(DEP, n), share = there > .01f ? clampf(v(DEPS, n) / there, 0, 1) : wear(v, n, sideForce(v, n, i)).sandy;
                ds += gain * share, dm += gain * (1 - share);
            }
        }
        if (h <= .02f) {
            if (stalled(v, i, near)) {
                if (v(T7, i) > 0) ds -= s, dm -= m;
                else if (accepts(v, i, 1)) dz += (s + m) * fast, dd += (s + m) * fast, dds += s * fast, ds -= s, dm -= m;
            }
        } else {
            const float held = heldSand(v, i, h, discharge(v, i, near)), reach = -expm1f(-v.q.ws * v.q.tick / h);
            const float calm = fmaxf(0.f, 1 - tau / mudRest);
            if (canFill(v, i)) {
                float vs = reach * fmaxf(0.f, s - held), vm = -expm1f(-mudSettle * v.q.tick * calm / h) * m;
                const float most = fillSpace(v, i) * slow;
                if (vs + vm > most) { const float k = most / (vs + vm); vs *= k, vm *= k; }
                dz += (vs + vm) * fast, dd += (vs + vm) * fast, dds += vs * fast, ds -= vs, dm -= vm;
            }
            if (canCut(v, i)) {
                const float already = fmaxf(0.f, dd - dz), loose = fmaxf(0.f, dep + dd);
                float most = scourFraction * h;
                if (v(EDGE, i) > 0) most = fminf(most, spare(v, i));
                const float room = fmaxf(0.f, 1 - (s + m) / (dense * h));
                // Loose sand leaves until the water carries its balance. Loose mud leaves as its own force allows.
                float a = fminf(fast * reach * fmaxf(0.f, held - s), loose) * sandy;
                float b = fminf(v.q.kdep * excess(tau, v.q.tcdep) * v.q.tick * room, loose) * (1 - sandy);
                if (a + b > most) { const float k = most / (a + b); a *= k, b *= k; }
                dz -= a + b, dd -= a + b, dds -= a, ds += a * slow, dm += b * slow;
                if (loose - a - b < .005f) {
                    const Wear soil = wear(v, i, tau);
                    const float c = fminf(fminf(soil.rate * room * v.q.tick, fmaxf(0.f, natural(v, i) - already)), most - a - b);
                    dz -= c, ds += c * soil.sandy * slow, dm += c * (1 - soil.sandy) * slow, dl += c * soil.gravel;
                }
            }
        }
        // The water takes back a deposit that the game refused.
        if (const float acc = v(ACC, i); acc > 0 && h > .002f && !accepts(v, i, 1)) {
            const float back = fminf(dep, acc), grains = back * sandy;
            dz -= back, dd -= back, dds -= grains, ds += grains * slow, dm += (back - grains) * slow;
        }
    }
    v(DZ, i) = dz, v(DS, i) = ds, v(DM, i) = dm, v(DDEP, i) = dd, v(DDS, i) = dds, v(DLAG, i) = dl;
}
// ---- Slides
FLOW float height(const View& v, int i) { return v(BED, i) + v(DZ, i); }
constexpr float looseLayer = .01f;  // Meters of deposit that slide on their own, even over rock and gravel.
FLOW float layerOf(const View& v, int i) { return fmaxf(0.f, v(DEP, i) + v(DDEP, i)); }
FLOW bool mobile(const View& v, int i) {
    const bool soft = v(KD, i) > 0 && v(GRAVEL, i) == 0;
    return v(GROUND, i) < 1e5f && (soft || layerOf(v, i) >= looseLayer) && canCut(v, i) && v(ACC, i) + v(DZ, i) > -v.q.ahead;
}
// How wet the ground is, from 0 to 1.
CELLS(soak) {
    if (v(GROUND, i) >= 1e5f) return;
    float wet = fminf(1.f, v(FULL, i) / .02f);
    if (wet < 1) for (int k = 0; k < 4; ++k) wet = fmaxf(wet, fminf(.95f, v(FULL, hop(v, i, k)) / .12f));
    const float s = v(SOAK, i);
    v(SOAK, i) = s + (wet - s) * (wet > s ? -expm1f(-v.q.tick / 10.f) : -expm1f(-v.q.tick / 90.f));
}
// T0 to T3 hold what slides left, right, up, and down. T4 holds how far, in two bits each. Loose sand rolls only in the
// first round, because sandCreep() covers the whole update.
FLOW void slideOffers(const View& v, int i, bool first) {
    for (int k = 0; k < 5; ++k) v(T0 + k, i) = 0;
    if (!mobile(v, i)) return;
    const float here = height(v, i), own = v(FULL, i);
    int exposed = 0, code = 0;
    for (int k = 0; k < 4; ++k) {
        const int j = hop(v, i, k);
        exposed += v(FULL, j) > .002f && here > height(v, j) + .03f;
    }
    const float saturation = v(SOAK, i), layer = layerOf(v, i);
    const bool loose = layer >= looseLayer;
    const float supply = layer + (loose ? 0.f : fmaxf(0.f, natural(v, i) + fminf(0.f, v(DZ, i) - v(DDEP, i))));
    if (!(supply > 1e-5f)) return;
    const float sand = loose ? (layer > 0 ? clampf((v(DEPS, i) + v(DDS, i)) / layer, 0, 1) : 0) : v(SAND, i);
    const float cohesion = loose ? 0.f : (1 - sand) * clampf(v(TC, i) / 8.f, .2f, 2.f);
    const float confinement = fmaxf(0.f, 1.f - exposed * .25f);
    const float strength = cohesion * (.055f + .32f * confinement) * (1 - .8f * saturation), rubbing = (.67f + .1f * sand) * (1 - .25f * saturation);
    for (int dir = 0; dir < 4; ++dir) {
        int way[4] = {i, hop(v, i, dir), 0, 0}, reach = 1;
        if (v(FULL, way[1]) <= .002f) {
            if (own > .002f || exposed || here < height(v, way[1]) - .1f) continue;
            while (reach < 3 && mobile(v, way[reach]) && v(FULL, way[reach]) <= .002f) way[reach + 1] = hop(v, way[reach], dir), ++reach;
        }
        const int j = way[reach];
        const float h = v(FULL, j), low = height(v, j);
        if (h <= .002f || !(low < here) || !canFill(v, j) || !(v(ACC, j) + v(DZ, j) < v.q.ahead)) continue;
        const float drop = here - low, stress = fmaxf(v(TE, i), v(TE, j));
        const bool rolls = loose && reach == 1 && (own > .002f || exposed >= 3 || saturation > .35f);
        float move = rolls && first ? drop * sand * sandCreep(v, stress) : 0;
        const float sat = reach == 1 ? saturation : v(SOAK, way[reach - 1]);
        if (exposed >= 3 || loose || own > .002f || sat > .35f) {
            const float resistance = strength + rubbing * v.q.dx * reach + fminf(h, drop) * .15f * confinement;
            bool connected = true;
            for (int k = 1; k < reach; ++k)
                if (height(v, way[reach - k]) <= low + resistance * k / reach) connected = false;
            if (connected) move = fmaxf(move, .2f * (drop - resistance));
        }
        move = fminf(fminf(move, .25f * supply), .0625f);
        if (move <= 1e-5f) continue;
        v(T0 + dir, i) = move;
        code |= reach << (2 * dir);
    }
    v(T4, i) = float(code);
}
CELLS(slideRoom) {
    float offered = 0;
    for (int dir = 0; dir < 4; ++dir)
        for (int r = 1, s = i; r < 4; ++r) {
            s = hop(v, s, dir ^ 1);
            if (s < 64) break;
            if ((int(v(T4, s)) >> (2 * dir) & 3) == r) offered += v(T0 + dir, s);
        }
    v(T5, i) = offered > 0 ? clampf((fillSpace(v, i) - fmaxf(0.f, v(DZ, i))) / offered, 0, 1) : 0;
}
CELLS(slideOut) {  // MQ holds the soil that leaves, T6 the loose share of it, and T7 the sand in that.
    float total = 0;
    const int code = int(v(T4, i));
    if (code)
        for (int dir = 0; dir < 4; ++dir) {
            const int reach = code >> (2 * dir) & 3;
            if (!reach) continue;
            int j = i;
            for (int r = 0; r < reach; ++r) j = hop(v, j, dir);
            total += v(T0 + dir, i) * v(T5, j);
        }
    const float layer = layerOf(v, i);
    v(MQ, i) = total, v(T6, i) = total > 0 ? fminf(1.f, layer / total) : 0;
    v(T7, i) = layer > 0 ? clampf((v(DEPS, i) + v(DDS, i)) / layer, 0, 1) : 0;
}
CELLS(slideMoves) {
    const float room = v(T5, i), out = v(MQ, i), gone = out * v(T6, i);
    float z = -out, d = -gone, s = -gone * v(T7, i);
    if (room > 0)
        for (int dir = 0; dir < 4; ++dir)
            for (int r = 1, j = i; r < 4; ++r) {
                j = hop(v, j, dir ^ 1);
                if (j < 64) break;
                if ((int(v(T4, j)) >> (2 * dir) & 3) != r) continue;
                const float amount = v(T0 + dir, j) * room, loose = amount * v(T6, j);
                z += amount, d += amount, s += loose * v(T7, j) + (amount - loose) * v(SAND, j);
            }
    v(DZ, i) += z, v(DDEP, i) += d, v(DDS, i) += s;
}
CELLS(applyCells) {
    const float dz = v(DZ, i), acc = v(ACC, i) + dz, dep = fmaxf(0.f, v(DEP, i) + v(DDEP, i));
    v(PEAK, i) = acc < -1e-5f ? fmaxf(dz < 0 ? v(TE, i) : 0, v(PEAK, i)) : 0;
    v(ACC, i) = acc, v(S, i) += v(DS, i), v(M, i) += v(DM, i);
    v(DEP, i) = dep, v(DEPS, i) = fminf(dep, fmaxf(0.f, v(DEPS, i) + v(DDS, i))), v(LAG, i) += v(DLAG, i);
}
// Without a game, the ground takes the changes at once, in each tile where one of them is large enough.
FLOW bool overdue(const View& v, int i) { return v.q.commit && accepts(v, i, v(ACC, i)) && fabsf(v(ACC, i)) >= commitStep; }
CELLS(commitCells) {
    if (fabsf(v(ACC, i)) >= commitStep / 2) v(GROUND, i) += v(ACC, i), v(ACC, i) = 0;
}
