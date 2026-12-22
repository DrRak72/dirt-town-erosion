// Check the height and the visible material separately. A flat square of dirt can stand out on sand
// even where the step in the ground is only a few millimeters.
#include "../src/physics.h"
#include "../src/soil.h"
#include <cstdio>
#include <cstdlib>

using namespace erosion;
#define CHECK(x) ((x) ? void() : (std::printf("%s:%d: %s\n", __FILE__, __LINE__, #x), std::exit(1)))

namespace {
constexpr int cells = 24, width = cells * 4;
enum { Dirt, Sand, Rock };
struct Bar {
    World w{cells, cells};
    Materials m;
    float height[width][width]{};
    bool sand[width][width]{};
    Bar() {
        m.add(Dirt, "dirt", false, false, 1, 1);
        m.add(Sand, "sand", false, false, 1, 0);
        m.add(Rock, "rock", true, false, 0, 1);
        for (int y = 0; y < cells; ++y)
            for (int x = 0; x < cells; ++x) {
                const int i = w.at(y, x);
                const float a = x - 11.5f, b = y - 11.5f;
                // A bar along a diagonal channel, with coarser sediment on its upstream side.
                const float u = .8f * a + .6f * b, v = .8f * b - .6f * a;
                w.f[Z][i] = 10;
                w.f[H][i] = 1;
                w.f[ACC][i] = w.f[DEP][i] = .34f * std::exp(-u * u / 32 - v * v / 5);
                w.f[DEPS][i] = w.f[DEP][i] * std::clamp(.5f + .1f * u, 0.f, 1.f);
            }
    }
    void lay(int y, int x) {
        const int i = w.at(y, x);
        const float amount = w.f[ACC][i];
        if (amount < .0001f) return;
        Patch p;
        for (int r = 0; r < 6; ++r)
            for (int c = 0; c < 6; ++c) {
                const int z = 4 * y + r - 1, q = 4 * x + c - 1;
                p.rise[r][c] = z >= 0 && z < width && q >= 0 && q < width ? height[z][q] : 1e6f;
            }
        for (int k = 0; k < 16; ++k) {
            p.column[k] = Cell{9, 0, 32767, 0, {Rock}, {1}};
            p.open[k] = true;
            p.depth[k] = 1;
        }
        Relief profile;
        profile.sample(w, i);
        const float made = p.shape(m, amount, Dirt, &profile);
        CHECK(std::abs(made - amount) < .0003f);
        for (int k = 0; k < 16; ++k) {
            const int z = 4 * y + k / 4, q = 4 * x + k % 4;
            height[z][q] = p.column[k].height() - 10;
            for (int n = 1; n < 4; ++n)
                if (p.column[k].thickness[n] > 0) sand[z][q] = (p.column[k].material[n] & 31) == Sand;
        }
    }
    void check() const {
        double sum = 0, target = 0;
        for (int r = 0; r < cells; ++r)
            for (int c = 0; c < cells; ++c) target += w.f[ACC][w.at(r, c)];
        for (const auto& row : height)
            for (float h : row) sum += h / 16;
        std::printf("bar %.4f of %.4f m3\n", sum, target);
        CHECK(std::abs(sum - target) < .005);
        for (int axis = 0; axis < 2; ++axis) {
            double step[2]{}, edge[2]{};
            for (int y = 1; y < width; ++y)
                for (int x = 1; x < width; ++x) {
                    const int z = y - axis, q = x - (1 - axis), seam = (axis ? y : x) % 4 == 0;
                    if (std::max(height[y][x], height[z][q]) < .01f) continue;
                    step[seam] += std::abs(height[y][x] - height[z][q]);
                    if (std::min(height[y][x], height[z][q]) > .01f) edge[seam] += sand[y][x] != sand[z][q];
                }
            std::printf("  %c height seam ratio %.3f, %g of %g material edges at seams\n",
                        "XZ"[axis], 3 * step[1] / step[0], edge[1], edge[0] + edge[1]);
            CHECK(step[0] > 0 && 3 * step[1] < 1.2 * step[0]);
            CHECK(edge[0] > 0 && edge[1] < edge[0]);
        }
    }
    void bendOrientation() {
        // Turning a sharp bend across the diagonal should only transpose the profile.
        const float layer[3][3]{{0, .08f, -.24f}, {.03f, .20f, .01f}, {.18f, .02f, .16f}};
        World bend(8, 8);
        const int i = bend.at(3, 3);
        Relief profiles[2];
        for (int flip = 0; flip < 2; ++flip) {
            for (int y = 0; y < 3; ++y)
                for (int x = 0; x < 3; ++x) {
                    const int j = bend.at(2 + y, 2 + x);
                    bend.f[Z][j] = 10;
                    const float v = flip ? layer[x][y] : layer[y][x];
                    bend.f[ACC][j] = v;
                    bend.f[DEP][j] = std::max(0.f, v);
                }
            profiles[flip].sample(bend, i);
        }
        float mismatch = 0;
        for (int k = 0; k < 16; ++k)
            mismatch = std::max(mismatch, std::abs(profiles[0].bed[k] - profiles[1].bed[k % 4 * 4 + k / 4]));
        std::printf("  transposed bed difference %.7f m\n", mismatch);
        CHECK(mismatch < 1e-6f);
    }
    void thinBank() {
        Patch p;
        for (int k = 0; k < 16; ++k) {
            p.column[k] = Cell{9, 0, 32767, 0, {Dirt}, {1}};
            p.line[k] = 9.96f;
            p.open[k] = true;
        }
        CHECK(std::abs(p.shape(m, -.025f) + .025f) < .0001f);
    }
    void lowWater() {
        // The solver still has a film after the game's water has receded. It must
        // neither paint a square on dry land nor climb the bank as the film drains.
        Patch p;
        Relief shape;
        for (int k = 0; k < 16; ++k) {
            p.column[k] = Cell{9 + .04f * (k / 4 + k % 4), 0, 32767, 0, {Rock}, {1}};
            p.open[k] = true;
            shape.bed[k] = .025f;
        }
        CHECK(!p.shape(m, .025f, Dirt, &shape));
        p.level = 10.18f;
        CHECK(std::abs(p.shape(m, .025f, Dirt, &shape) - .025f) < .0001f);
        CHECK(p.changed[0] && !p.changed[15] && !p.changed[14]);
        CHECK(p.at(0) > p.at(5) && p.at(5) > p.at(10));
        // A millimeter of water on the last submerged column shouldn't
        // strand the load that reached the same bank during drawdown.
        Patch film;
        film.open[0] = film.open[1] = true;
        film.column[0] = film.column[1] = Cell{9, 0, 32767, 0, {Rock}, {1}};
        film.level = 10.1f;
        film.wetted = 1;
        film.depth[0] = .001f;
        CHECK(std::abs(film.shape(m, .002f, Dirt, &shape) - .002f) < .0001f);
        CHECK(film.changed[0] && !film.changed[1]);
    }
    void trough() {
        // The game resolves a shallow channel between high shoulders inside one flow cell.
        // Even if the whole bed is underwater, a small load should settle in that trough.
        Patch p;
        Relief shape;
        for (int k = 0; k < 16; ++k) {
            const float step = (k % 4 == 1 || k % 4 == 2) ? 0.f : .10f;
            p.column[k] = Cell{9 + step, 0, 32767, 0, {Rock}, {1}};
            p.depth[k] = .5f - step;
            p.open[k] = true;
            shape.bed[k] = .015f;
        }
        CHECK(std::abs(p.shape(m, .015f, Dirt, &shape) - .015f) < .0001f);
        for (int k = 0; k < 16; ++k) CHECK(p.changed[k] == (p.depth[k] > .45f));
    }
    void isolated(float amount) {
        // Even deep water over a flat bed shouldn't turn one parcel into a square bar.
        World pool(8, 8);
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 8; ++x) pool.f[Z][pool.at(y, x)] = 10;
        int i = pool.at(3, 3);
        pool.f[ACC][i] = pool.f[DEP][i] = amount;
        Relief shape;
        shape.sample(pool, i);
        Patch p;
        for (int k = 0; k < 16; ++k) {
            p.column[k] = Cell{9, 0, 32767, 0, {Rock}, {1}};
            p.depth[k] = 1;
            p.open[k] = true;
        }
        CHECK(std::abs(p.shape(m, amount, Dirt, &shape) - amount) < .0001f);
        CHECK(p.at(5) > p.at(1) && p.at(1) > p.at(0));
        for (int k : {0, 3, 12, 15}) CHECK(!p.changed[k]);
    }
    void scour(float amount) {
        // A local scour hole should deepen first at its center, in any orientation.
        World pool(8, 8);
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 8; ++x) pool.f[Z][pool.at(y, x)] = 10;
        int i = pool.at(3, 3);
        pool.f[ACC][i] = -amount;
        Relief shape;
        shape.sample(pool, i);
        Patch p;
        for (int k = 0; k < 16; ++k) {
            p.column[k] = Cell{9, 0, 32767, 0, {Dirt}, {1}};
            p.depth[k] = 1;
            p.open[k] = true;
        }
        CHECK(std::abs(p.shape(m, -amount, Dirt, &shape) + amount) < .0001f);
        CHECK(p.at(5) < p.at(1) && p.at(1) < p.at(0));
        for (int k : {0, 3, 12, 15}) CHECK(!p.changed[k]);
    }
    void mixed() {
        // An 8 Pa current mobilizes sand. Even its gusts can't cut native clay (16 Pa).
        constexpr int clay = 3;
        m.add(clay, "clay", false, false, 1, .2f);
        World pool(8, 8);
        const int i = pool.at(3, 3);
        pool.f[Z][i] = 10, pool.f[H][i] = .4f;
        pool.f[TE][i] = 8, pool.f[ACC][i] = -.04f;
        Relief shape;
        shape.sample(pool, i);
        Patch p;
        for (int k = 0; k < 16; ++k) {
            const auto soil = uint8_t(k % 2 ? Sand : clay);
            p.column[k] = Cell{9, 0, 65535, 0, {soil}, {1}};
            p.open[k] = true;
            p.depth[k] = .4f;
        }
        CHECK(std::abs(p.shape(m, -.04f, Dirt, &shape) + .04f) < .0001f);
        for (int k = 0; k < 16; k += 2) CHECK(!p.changed[k]);

        // Stop on the clay even if an earlier reading saw only a sand veneer.
        for (auto& column : p.column)
            column = Cell{9, 0, 65535, 0, {clay, Sand}, {.985f, .015f}};
        // Gusts would cut bare clay at 15 Pa, but far slower than the sand.
        shape.shear = 15;
        CHECK(std::abs(p.shape(m, -.04f, Dirt, &shape) + .015f) < .0001f);
        for (const auto& column : p.column) CHECK(std::abs(column.height() - 9.985f) < .0001f);
        // Multiple slots of the same sand are one exposed layer.
        for (auto& column : p.column)
            column = Cell{9, 0, 65535, 0, {Sand, Sand}, {.985f, .015f}};
        CHECK(std::abs(p.shape(m, -.04f, Dirt, &shape) + .04f) < .0001f);

        // At equal stress a fully rolled surface loses about a tenth as much dirt.
        for (int k = 0; k < 16; ++k) {
            p.column[k] = Cell{9, 0, uint16_t(k % 2 ? 0 : 65535), 0, {Dirt}, {1}};
            p.at(k) = 0;
            shape.bed[k] = -.04f;
        }
        CHECK(std::abs(p.shape(m, -.04f, Dirt, &shape) + .04f) < .0001f);
        for (int k = 0; k < 16; k += 2)
            CHECK(std::abs(p.at(k) * 10 - p.at(k + 1)) < .0001f);
    }
    void waning() {
        // The writer may get a turn after the current that caused a cut subsides.
        World pool(8, 8);
        const int i = pool.at(4, 4);
        pool.f[Z][i] = 10, pool.f[H][i] = .3f, pool.f[TE][i] = 9;
        pool.f[DZ][i] = -.03f;
        pool.prime();
        refresh(pool, false);
        std::vector<std::pair<float, int>> jobs;
        settle(pool, defaults(), jobs);
        pool.f[TE][i] = .2f;
        Patch p;
        for (int k = 0; k < 16; ++k) {
            p.column[k] = Cell{9, 0, 32767, 0, {Sand}, {1}};
            p.open[k] = true;
            p.depth[k] = .3f;
        }
        Relief shape;
        shape.sample(pool, i);
        CHECK(std::abs(p.shape(m, -.03f, Dirt, &shape) + .03f) < .0001f);
    }
    void toe() {
        World pool(8, 8);
        for (int o : {-1, 1, -pool.stride, pool.stride}) {
            const int i = pool.at(4, 4);
            pool.f[Z][i] = 11, pool.f[Z][i + o] = 10;
            pool.f[H][i + o] = .5f, pool.f[TE][i + o] = 12;
            pool.f[ACC][i] = -.04f;
            Patch p;
            for (int k = 0; k < 16; ++k) {
                p.column[k] = Cell{10, 0, 32767, 0, {Dirt}, {1}};
                p.open[k] = true;
            }
            Relief shape;
            shape.sample(pool, i);
            CHECK(std::abs(p.shape(m, -.04f, Dirt, &shape) + .04f) < .0001f);
            float nearWater = 0, inland = 0;
            for (int k = 0; k < 16; ++k) {
                const int pos = std::abs(o) == 1 ? k % 4 : k / 4;
                ((o > 0) == (pos >= 2) ? nearWater : inland) -= p.at(k);
            }
            CHECK(nearWater > 3 * inland);
            pool.f[H][i + o] = pool.f[TE][i + o] = 0;
        }
    }
    void narrowChannel() {
        // A stream only one column wide does not scour the entire meter
        // even if a delayed write delivers several cuts at the same time.
        for (bool receded : {false, true}) {
            Patch p;
            Relief shape;
            shape.shear = 12;
            p.wetted = 0x2222;
            p.level = 10.4f;
            for (int k = 0; k < 16; ++k) {
                p.column[k] = Cell{9, 0, 32767, 0, {Sand}, {1}};
                p.open[k] = true;
                p.depth[k] = !receded && k % 4 == 1 ? .4f : 0;
                shape.bed[k] = -.02f;
            }
            CHECK(std::abs(p.shape(m, -.02f, Dirt, &shape) + .02f) < 1e-5f);
            for (int k = 0; k < 16; ++k) CHECK(p.changed[k] == (k % 4 == 1));
        }
    }
    void mixedDeposit() {
        // A visibly muddy bar can contain a substantial layer of sand.
        // Repeated passes must preserve the two volumes and the original rock.
        for (float share : {.25f, .75f}) {
            World river(8, 8);
            const int i = river.at(4, 4);
            river.f[Z][i] = 10;
            river.f[H][i] = 2;
            river.f[ACC][i] = river.f[DEP][i] = .36f;
            river.f[DEPS][i] = share * .36f;
            Patch p;
            for (int k = 0; k < 16; ++k) {
                p.column[k] = Cell{9, 0, 32767, 0, {Rock}, {1}};
                p.open[k] = true;
                p.depth[k] = 2;
            }
            for (int j = 0; j < 3; ++j) {
                Relief profile;
                profile.sample(river, i, true);
                const float change = p.shape(m, .12f, Dirt, &profile);
                CHECK(std::abs(change - .12f) < 1e-5f);
                river.f[ACC][i] -= change;
                river.f[MOVED][i] += change;
            }
            double grains = 0, mud = 0;
            for (const auto& c : p.column) {
                CHECK(c.thickness[0] == 1 && (c.material[0] & 31) == Rock);
                for (int n = 1; n < 4; ++n)
                    ((c.material[n] & 31) == Sand ? grains : mud) += c.thickness[n] / 16;
            }
            std::printf("  mixed deposit, %.4f m3 sand and %.4f m3 mud\n", grains, mud);
            CHECK(std::abs(grains - .36 * share) < 1e-4);
            CHECK(std::abs(mud - .36 * (1 - share)) < 1e-4);
        }
    }
    void grainBoundary() {
        // A thick bar next to a thin sheet can change the interpolated surface
        // color. It can't supply a grain that the current never delivered here.
        World stream(8, 8);
        const int i = stream.at(4, 4);
        float worst = 0;
        for (float share : {0.f, 1.f, .005f, .995f}) {
            for (int offset : {-1, 1, -stream.stride, stream.stride}) {
                for (int y = 3; y <= 5; ++y)
                    for (int x = 3; x <= 5; ++x) {
                        const int j = stream.at(y, x);
                        stream.f[Z][j] = 10;
                        stream.f[H][j] = 1;
                        stream.f[ACC][j] = .02f;
                        stream.f[DEP][j] = j == i + offset ? .4f : .02f;
                        stream.f[DEPS][j] = stream.f[DEP][j] * (j == i + offset ? 1 - share : share);
                    }
                Relief profile;
                profile.sample(stream, i);
                Patch p;
                for (int k = 0; k < 16; ++k) {
                    p.column[k] = Cell{9, 0, 32767, 0, {Rock}, {1}};
                    p.open[k] = true;
                    p.depth[k] = 1;
                }
                CHECK(std::abs(p.shape(m, .02f, Dirt, &profile) - .02f) < 1e-5f);
                float grains = 0;
                for (const auto& c : p.column)
                    for (int n = 1; n < 4; ++n)
                        if ((c.material[n] & 31) == Sand) grains += c.thickness[n] / 16;
                worst = std::max(worst, std::abs(grains - share * .02f));
            }
        }
        std::printf("  thin layer, largest sand error %.4f m3\n", worst);
        CHECK(worst <= thin);
    }
    void lastLayer() {
        // One exposed column between obstructions can take the whole bar
        // in several thin passes while staying submerged.
        Patch p;
        p.open[5] = true;
        p.column[5] = Cell{9, 0, 32767, 0, {Rock}, {1}};
        p.level = 14;
        p.depth[5] = 4;
        Relief shape;
        shape.sample(w, w.at(6, 6), true);
        float left = Relief::lift;
        int passes = 0;
        while (left > 1e-4f && passes < Relief::lastPasses) {
            const float made = p.shape(m, left, Dirt, &shape);
            CHECK(made > 0 && made * 16 <= .15001f);
            left -= made;
            p.depth[5] -= 16 * made;
            ++passes;
        }
        std::printf("  narrow slot after %d passes, %.5f m3 unplaced\n", passes, left);
        CHECK(std::abs(left) < 1e-4f);
    }
    void ramp() {
        // A constant layer on a sloping riverbed must follow the slope.
        // Leveling each 1 m patch independently leaves a sawtooth profile.
        for (float layer : {.08f, -.08f}) {
            Patch p;
            Relief shape;
            const auto plane = [](int x, int y) { return 10.f + .06f * x - .02f * y; };
            for (int y = -1; y <= 4; ++y)
                for (int x = -1; x <= 4; ++x)
                    p.rise[y + 1][x + 1] = (layer > 0 ? plane(x, y) : 0) + (x == -1 ? layer : 0);
            for (int k = 0; k < 16; ++k) {
                const float z = plane(k % 4, k / 4);
                p.column[k] = Cell{z - 1, 0, 32767, 0, {Dirt}, {1}};
                p.original[k] = z;
                p.open[k] = true;
                p.depth[k] = 11 - z;
                shape.bed[k] = layer;
            }
            CHECK(std::abs(p.shape(m, layer, Dirt, &shape) - layer) < 1e-5f);
            float error = 0;
            for (int k = 0; k < 16; ++k)
                error = std::max(error, std::abs(p.column[k].height() - p.original[k] - layer));
            std::printf("  ramp layer %.2f m, largest deviation %.4f mm\n", layer, error * 1000);
            CHECK(error < .00001f);
        }
    }
    void drawdown() {
        // A sloping lake bed has dried since the last survey. Carry a thin
        // layer over the old shoreline without restarting it every meter.
        for (bool receded : {false, true}) {
            Patch p;
            p.level = 10.055f;
            Relief shape;
            shape.sand = 0xffff;
            shape.sandShare = 1;
            constexpr float layer = .005f;
            for (int y = 0; y < 6; ++y)
                for (int x = 0; x < 6; ++x) p.rise[y][x] = 10.f + .012f * (y - 1);
            for (int k = 0; k < 16; ++k) {
                p.column[k] = Cell{p.at(k) - 1, 0, 32767, 0, {Dirt}, {1}};
                p.original[k] = p.at(k);
                p.open[k] = true;
                p.depth[k] = receded ? 0 : p.level - p.at(k);
                shape.bed[k] = layer;
            }
            CHECK(std::abs(p.shape(m, layer, Dirt, &shape) - layer) < 1e-5f);
            float error = 0;
            for (int k = 0; k < 16; ++k)
                error = std::max(error, std::abs(p.column[k].height() - p.original[k] - layer));
            std::printf("  drawdown, %s, largest deviation %.4f mm\n", receded ? "dry" : "wet", error * 1000);
            CHECK(error < .00001f);
        }
    }
    void repeated() {
        // A millimeter of alternating roughness must decay under uniform scour
        // or deposition. Reapplying a full curvature correction can amplify it.
        for (float sign : {-1.f, 1.f}) {
            float moved[16]{};
            for (int k = 0; k < 16; ++k)
                moved[k] = sign * .04f + ((k + k / 4) % 2 ? .001f : -.001f);
            for (int turn = 2; turn <= 7; ++turn) {
                Patch p;
                Relief shape;
                for (int r = 0; r < 6; ++r)
                    for (int c = 0; c < 6; ++c)
                        p.rise[r][c] = (sign > 0 ? 10.f : 0.f) + moved[(r + 3) % 4 * 4 + (c + 3) % 4];
                for (int k = 0; k < 16; ++k) {
                    p.column[k] = Cell{9, 0, 32767, 0, {Dirt}, {1 + moved[k]}};
                    p.depth[k] = 1 - moved[k];
                    p.open[k] = true;
                    shape.bed[k] = turn * sign * .04f;
                }
                const float made = p.shape(m, sign * .04f, Dirt, &shape, moved);
                CHECK(std::abs(made - sign * .04f) < .0001f);
                for (int k = 0; k < 16; ++k) moved[k] = p.column[k].height() - 10;
            }
            const auto [lo, hi] = std::minmax_element(moved, moved + 16);
            std::printf("  repeated %s: %.3f mm of 2 mm roughness left\n", sign < 0 ? "cuts" : "fills", (*hi - *lo) * 1000);
            CHECK(*hi - *lo < .0002f);
        }
    }
    void shore() {
        Patch p;
        Relief shape;
        p.level = 10.25f;
        for (int k = 0; k < 16; ++k) {
            // The diagonal shoreline crosses a shallow bank, inside the 1 m cell.
            p.depth[k] = .05f * std::max(0, 4 - k / 4 - k % 4);
            p.column[k] = Cell{9.25f - p.depth[k], 0, 32767, 0, {Rock}, {1}};
            p.open[k] = true;
            shape.bed[k] = .03f;
        }
        CHECK(std::abs(p.shape(m, .03f, Dirt, &shape) - .03f) < .0001f);
        for (int k = 0; k < 16; ++k) {
            CHECK(p.changed[k] == (p.depth[k] > 0));
            CHECK(p.column[k].height() <= 10.251f);
        }
    }
};
}  // namespace

int main() {
    Bar bar;
    for (int r = 0; r < cells; ++r)
        for (int c = 0; c < cells; ++c) bar.lay(r, c);
    bar.check();
    bar.bendOrientation();
    bar.thinBank();
    bar.shore();
    bar.lowWater();
    for (float depth : {.04f, .20f}) {
        bar.isolated(depth);
        bar.scour(depth);
    }
    bar.repeated();
    bar.ramp();
    bar.drawdown();
    bar.narrowChannel();
    bar.lastLayer();
    bar.mixedDeposit();
    bar.grainBoundary();
    bar.trough();
    bar.mixed();
    bar.toe();
    bar.waning();
    std::puts("relief: passed");
}
