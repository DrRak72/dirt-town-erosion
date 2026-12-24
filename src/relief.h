// Reconstruct the change in bed height on the game's columns. A flow cell holds an average,
// not the height of a flat tile. Adjacent cells share a face value, even across job boundaries.
#pragma once
#include "physics.h"

namespace erosion {
struct Relief {
    float bed[16]{};         // Preferred change in height, including earlier writes.
    uint16_t sand{};         // One bit per column where the deposit is mostly sand.
    float sandShare{};       // Sand volume fraction of the loose sediment.
    uint8_t bank{};          // Faces where a neighboring current can erode the bank.
    uint8_t failurePath{};
    float shear{};           // Stress on the exposed soil in pascals.
    float limit{INFINITY};   // Maximum rise per column in this pass.
    // The level of the solver's own water, which can lie under the game's old bed, or infinity where the solver has none.
    // Not a number: the writer uses the game's water.
    float surface{NAN};

    // A tall deposit can slump into the neighboring block before its turn.
    // Add at most 15 cm across a 25 cm column. Leave some room to shape the bed.
    static constexpr float lift = .12f;
    static constexpr float maxRise = .15f;
    // With a single writable column, a 12 cm mean lift needs up to
    // 16 passes at the column limit. Failed edits close the slot sooner.
    static constexpr int lastPasses = 16;

    enum Face : uint8_t { west = 1, east = 2, north = 4, south = 8 };
    // The 4 by 4 patch and its one-column border. Diagonal neighbors
    // don't share a face and a still pool doesn't drive bank retreat.
    bool contact(int x, int z) const {
        if (x == 0 || x == 5) return z > 0 && z < 5 && (bank & (x ? east : west));
        if (z == 0 || z == 5) return bank & (z ? south : north);
        return true;
    }

    // Piecewise parabolic reconstruction. Preserve the mean of the four subintervals.
    // Limiting the common edge to twice the smaller magnitude prevents sign reversals.
    static float part(float left, float middle, float right, int k) {
        const auto face = [](float a, float b) {
            if (a * b <= 0) return 0.f;
            const float limit = 2 * std::min(std::abs(a), std::abs(b));
            return std::clamp(.5f * (a + b), -limit, limit);
        };
        const float l = face(left, middle), r = face(middle, right);
        const float x = (k + .5f) * .25f;
        return l + (r - l) * x + (6 * middle - 3 * (l + r)) * (x * (1 - x) - 1.f / 192);
    }

    // Use the planned bed, independent of the order in which the game can accept writes.
    void sample(const World& w, int i, bool settling = false, bool native = false) {
        limit = settling ? maxRise : INFINITY;
        const auto change = [&](int j) {
            return settling ? std::min(w.planned(j), lift) : w.planned(j);
        };
        const auto bedAt = [&](int j) {
            const int k = w.f[Z][j] < 1e5f ? j : i;
            return w.f[MOVED][k] + change(k);
        };
        const int st = w.stride;
        const float layer = change(i);
        bank = 0;
        failurePath = native && layer < 0 && !w.failurePath.empty() ? w.failurePath[i] : 0;
        shear = std::max(w.f[PEAK][i], w.f[TE][i]);
        if (w.leads) {
            surface = w.f[H][i] > .002f ? w.bed(i) + w.f[H][i] : INFINITY;
            shear = std::max(shear, 2 * w.f[TC][i]);  // The solver already moved the soil on top. Only firmer soil can refuse.
        }
        float faceX = 0, faceZ = 0;
        if (layer < 0 && contactDepth(w, i) <= .05f) {
            // A current can wear down a bank from several directions. Favor
            // the exposed toe even when the whole crest stays dry.
            const auto force = [&](int o) {
                const float depth = bankDepth(w, i, i + o);
                const float height = w.f[Z][i] - w.bed(i + o);
                if (depth < .05f || height < .1f) return 0.f;
                const float tau = w.f[TE][i + o];
                shear = std::max(shear, tau);
                return std::min(height, depth) * excess(tau, w.f[TC][i]);
            };
            const float left = force(-1), right = force(1), top = force(-st), bottom = force(st);
            const float total = left + right + top + bottom;
            if (total > 0) {
                if (left > 0) bank |= west;
                if (right > 0) bank |= east;
                if (top > 0) bank |= north;
                if (bottom > 0) bank |= south;
                // The first few centimeters pick out the toe. After it
                // retreats, use the eroded profile along the whole bank.
                const float dry = 1 - contactDepth(w, i) / .05f;
                const float start = dry * .05f / std::max(.05f, -bedAt(i));
                faceX = start * (right - left) / total;
                faceZ = start * (bottom - top) / total;
            }
        }
        sand = 0;
        const float loose = w.f[DEP][i];
        sandShare = loose > 1e-6f ? std::clamp(w.f[DEPS][i] / loose, 0.f, 1.f) : 0;
        if (native) return;  // This cell already represents one terrain column.
        // The face limiter is nonlinear. Average the two reconstruction
        // orders so rotating a sharp bend doesn't change its height.
        float heights[3][3], rows[4][3], cols[4][3];
        for (int y = 0; y < 3; ++y)
            for (int x = 0; x < 3; ++x)
                heights[y][x] = bedAt(i + (y - 1) * st + x - 1);
        for (int k = 0; k < 4; ++k)
            for (int j = 0; j < 3; ++j) {
                rows[k][j] = part(heights[j][0], heights[j][1], heights[j][2], k);
                cols[k][j] = part(heights[0][j], heights[1][j], heights[2][j], k);
            }
        for (int x = 0; x < 4; ++x) {
            for (int y = 0; y < 4; ++y) {
                const int k = y * 4 + x;
                bed[k] = .5f * (part(rows[x][0], rows[x][1], rows[x][2], y) +
                                part(cols[y][0], cols[y][1], cols[y][2], x));
                if (layer == 0) continue;
                // Interpolate the two sediment volumes before deciding what is visible.
                // An empty neighbor contributes neither sand nor mud.
                const int h = x < 2 ? -1 : 1, v = y < 2 ? -st : st;
                const float a = std::abs(x - 1.5f) / 4, b = std::abs(y - 1.5f) / 4;
                const auto interpolate = [&](auto value) {
                    const float nearRow = (1 - a) * value(i) + a * value(i + h);
                    const float farRow = (1 - a) * value(i + v) + a * value(i + v + h);
                    return (1 - b) * nearRow + b * farRow;
                };
                const auto balance = [&](int j) { return 2 * w.f[DEPS][j] - w.f[DEP][j]; };
                if (layer > 0 && interpolate(balance) > 0) sand |= uint16_t(1 << k);
                // Let each front taper inside the cell, especially when a shoal
                // meets a scour hole. Both profiles use the same signed change.
                const auto cover = [&](int j) {
                    if (w.f[Z][j] >= 1e5f || j == i) return 1.f;
                    if (change(j) * layer < 0) return std::max(-4.f, change(j) / layer);
                    if (layer < 0) return std::min(change(j), bedAt(j)) < -.0005f ? 1.f : 0.f;
                    return std::max(w.f[DEP][j], bedAt(j)) > .0005f ? 1.f : 0.f;
                };
                bed[k] += 2.5f * layer * (interpolate(cover) - 1);
                // The current can occupy a cell that resists cutting. The
                // scoured bank meets that cell instead of tapering away from it.
                const float front = std::abs(faceX) + std::abs(faceZ);
                bed[k] += front * (heights[1][1] - bed[k]) + layer * ((x - 1.5f) * faceX + (y - 1.5f) * faceZ);
            }
        }
    }
};
}  // namespace erosion
