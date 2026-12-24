// Move a planned deposit without changing the volume or mixing up its sediment classes.
#pragma once
#include "physics.h"
#include <initializer_list>

namespace erosion {
// The solver transports soil when it plans a cut. A later ground survey can
// expose a hard layer or a player's excavation before the cut reaches the game.
// Withdraw the unearned sediment from the source and its immediate receivers first.
struct SedimentBudget {
    double refused{}, owed{};  // Sums of depth over cells. Multiply by cell area for volume.
    double times{1};           // Bed that each unit of soil in the water stands for. A time lapse multiplies the bed's changes.

    void limit(World& w, int i, float available) {
        float& acc = w.f[ACC][i];
        if (acc >= -available) return;
        double amount = -double(acc) - available;
        refused += amount;
        acc = -available;
        amount /= times;
        const auto debit = [&](int j, double share) {
            for (int f : {S, M}) {
                float& mass = w.f[f][j];
                const float before = mass;
                mass = float(mass * (1 - share));
                amount -= double(before) - mass;
            }
        };
        const double local = double(w.f[S][i]) + w.f[M][i];
        if (local > 0) debit(i, std::min(1., amount / local));
        if (amount > 0) {
            const int st = w.stride;
            const int ring[] = {i - 1, i + 1, i - st, i + st, i - st - 1, i - st + 1, i + st - 1, i + st + 1};
            double around = 0;
            for (int j : ring) around += double(w.f[S][j]) + w.f[M][j];
            if (around > 0) {
                const double share = std::min(1., amount / around);
                for (int j : ring) debit(j, share);
            }
        }
        owed += amount;
    }

    // Some of the load may already be downstream. Correct the remaining mobile
    // inventory proportionally, then the estimated export if the stream has emptied.
    // Carry rounding and any unresolved shortage into the next pass.
    void reconcile(World& w) {
        const auto reduce = [&](std::initializer_list<int> fields) {
            if (owed < 1e-5) return;
            double before = 0, after = 0;
            for (int f : fields)
                for (size_t i = 0; i < w.size(); ++i) before += w.f[f][i];
            if (!(before > 0)) return;
            const double fraction = std::max(0., 1 - owed / before);
            for (int f : fields)
                for (size_t i = 0; i < w.size(); ++i) {
                    float& mass = w.f[f][i];
                    mass = float(mass * fraction);
                    after += mass;
                }
            owed -= before - after;
        };
        reduce({S, M});
        reduce({OUT_, OUT_REM});
    }
};

inline float withdraw(World& w, int i, float amount) {
    const float loose = w.f[DEP][i];
    const float sand = loose > 0 ? amount * std::clamp(w.f[DEPS][i] / loose, 0.f, 1.f) : 0;
    w.f[ACC][i] -= amount;
    w.f[DEP][i] = std::max(0.f, loose - amount);
    w.f[DEPS][i] = std::clamp(w.f[DEPS][i] - sand, 0.f, w.f[DEP][i]);
    return sand;
}

// A pipe, newly placed road or receding shoreline can close a column after the solver
// scheduled a deposit. Let nearby water take the excess in proportion to its free depth.
template <class Available> void redirect(World& w, int i, Available available) {
    // A whole block of full columns can refuse a mixed deposit. Search
    // up to two blocks along connected water, nearest free space first.
    constexpr int reach = 16, width = 2 * reach + 1;
    struct Place { int x, y, index; float room, distance, placed; };
    Place queue[width * width];
    bool seen[width][width]{};
    seen[reach][reach] = true;
    queue[0] = {0, 0, i, 0, 0, 0};
    int first = 0, count = 1;
    const float surface = w.f[Z][i] + std::max(w.f[SEEN][i], w.f[ACC][i]);
    const auto wet = [&](int j) {
        return w.f[SEEN][j] > .002f && w.f[Z][j] < surface;
    };
    // Walk wet connections to find candidates. A diagonal hop is longer
    // than a side hop. Equal shares per hop would make square deposits.
    for (int step = 1; step <= reach + 1 && w.f[ACC][i] > 1e-5f; ++step) {
        const int end = count;
        for (; first < end && step <= reach; ++first) {
            const auto& from = queue[first];
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx) {
                    const int x = from.x + dx, y = from.y + dy, j = from.index + dy * w.stride + dx;
                    if (seen[reach + y][reach + x] || !wet(j)) continue;
                    if (dx && dy && !wet(from.index + dx) && !wet(from.index + dy * w.stride)) continue;
                    seen[reach + y][reach + x] = true;
                    const float distance = std::max(float(step), std::sqrt(float(x * x + y * y)));
                    if (distance > reach) continue;
                    float capacity = 0;
                    if (w.accepts(j, 1) && available(j))
                        capacity = std::max(0.f, .5f * w.f[SEEN][j] - std::max(0.f, w.f[ACC][j]));
                    queue[count++] = {x, y, j, capacity, distance, 0};
                }
        }
        // Grow a tapered deposit. Once it reaches the search limit, use
        // any space left under the same water surface before giving up.
        const auto increment = [&](const Place& p) {
            const float taper = step > reach ? 1.f : std::max(0.f, 1 - (p.distance - 1) / step);
            return std::max(0.f, p.room * taper * taper - p.placed);
        };
        // Weight by free depth, then cap each share at the local water
        // surface. Redistribute any excess from a high shoulder first.
        for (int pass = 1; pass < count && w.f[ACC][i] > 1e-5f; ++pass) {
            float total = 0;
            for (int k = 1; k < count; ++k) total += increment(queue[k]);
            if (!(total > 0)) break;
            const float share = std::min(1.f, w.f[ACC][i] / total);
            for (int k = 1; k < count; ++k) {
                auto& p = queue[k];
                const float space = surface - w.f[Z][p.index] - w.f[ACC][p.index];
                const float amount = std::min({w.f[ACC][i], share * increment(p), space});
                if (amount >= space) p.room = 0;
                if (!(amount > 0)) continue;
                p.placed += amount;
                w.f[DEPS][p.index] += withdraw(w, i, amount);
                w.f[DEP][p.index] += amount;
                w.f[ACC][p.index] += amount;
            }
            if (share == 1) break;
        }
    }
}
}  // namespace erosion
