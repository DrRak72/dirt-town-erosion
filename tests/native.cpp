// Exercise one-column writes with a partial block at both edges of an offline site.
#define NOMINMAX
#include "modloader.h"
#include "../src/ground.h"
#include <cstdio>
#include <cstdlib>
#undef near

using namespace erosion;
#define CHECK(x) ((x) ? void() : (std::printf("%s:%d: %s\n", __FILE__, __LINE__, #x), std::exit(1)))

namespace {
constexpr int width = 43, rows = 35, columnCount = width * rows;
enum { Dirt, Sand, Clay, Rock, Gravel };
std::vector<uint8_t> bytes(0x18000), tiles(4 * 72), kinds(5 * 0x178);
std::vector<Cell> bed(columnCount, Cell{0, 0, 65535, 0, {Dirt}, {11}});
std::vector<float> water(columnCount), original(columnCount, 11);
int writes{};
template <class T> void put(size_t offset, T value) { std::memcpy(bytes.data() + offset, &value, sizeof value); }
template <class T> void table(size_t offset, std::vector<T>& v, size_t stride = sizeof(T)) {
    const size_t n = v.size() * sizeof(T) / stride;
    put(offset, GameList{uintptr_t(v.data()), n, n});
}
bool near(float a, float b) { return std::abs(a - b) < 1e-5f; }

// Repeatedly settle and recover the same load over bare rock. The column
// cannot supply extra soil, so any change in the sand share is measurable.
void sedimentCycles(Ground& g, float initial, bool tracked, bool separateCuts) {
    constexpr int r = 4, c = 4, id = r * width + c;
    // Use enough shear and acceleration for water depth to limit each cut.
    constexpr float load = .0625f, speed = 10000;
    Params p = defaults(speed);
    p.dx = g.frame.dx;
    bed[id] = Cell{0, 0, 0, 0, {Rock}, {1}};
    original[id] = 1;
    World w(8, 8);
    const int i = w.at(r, c);
    w.f[Z][i] = 1;
    w.f[H][i] = water[id] = 2;
    w.f[S][i] = load * initial;
    w.f[M][i] = load - w.f[S][i];
    w.prime();
    refresh(w, false);
    const auto write = [&] {
        Relief shape;
        shape.sample(w, i, false, true);
        uint32_t columns[16]{};
        int written = 0;
        const float made = g.change(r, c, w.f[ACC][i], shape, columns, written);
        CHECK(written == 1 && columns[0] == id && near(made, w.f[ACC][i]));
        w.f[Z][i] = bed[id].height();
        w.f[ACC][i] -= made;
    };
    const float expected = initial;
    std::vector<std::pair<float, int>> work;
    for (int cycle = 0; cycle < 10; ++cycle) {
        const double priorSand = g.sandFilled, priorFill = g.filled;
        w.f[H][i] = water[id] = 2;
        CHECK(std::abs(drop(w, p) - load) < 1e-5);
        write();
        CHECK(near(bed[id].height(), 1 + load));
        CHECK(std::abs(g.filled - priorFill - load * p.dx * p.dx) < 1e-6);
        CHECK(std::abs((g.sandFilled - priorSand) / (g.filled - priorFill) - expected) < 1e-4);
        // A fresh solver sees the stock layers but has no loose deposit record.
        if (!tracked) w.f[DEP][i] = w.f[DEPS][i] = 0;
        for (int pass = 0; pass < 2 && !near(bed[id].height(), 1); ++pass) {
            Sample survey;
            g.inspect(0, 0, survey);
            const auto& spot = survey.spot[r * 8 + c];
            w.f[K][i] = spot.rate * speed;
            w.f[TC][i] = spot.threshold;
            w.f[SAND][i] = spot.sandy;
            w.f[ZMIN][i] = spot.z - spot.room;
            Strata layers;
            CHECK(layers.from(bed[id]) && layers.n > 1);
            if (!pass) CHECK(layers.id[layers.n - 1] == (expected > .5f ? Sand : Dirt));
            // First cut the thickness of the top seam, then resurvey the remainder.
            const float cut = separateCuts && !pass ? layers.t[layers.n - 1] : spot.room;
            w.f[H][i] = water[id] = cut / scourFraction;
            w.f[TE][i] = w.f[TAU][i] = 20;
            plan(w, p);
            soften(w, p);
            settle(w, p, work);
            CHECK(near(w.f[ACC][i], -cut));
            write();
        }
        // The rock cannot supply sand. Neither restarting nor cutting through
        // both fractions in one pass may change the mixture.
        CHECK(near(bed[id].height(), 1) && near(w.f[DEP][i], 0) && near(w.f[DEPS][i], 0));
        CHECK(near(w.f[S][i] + w.f[M][i], load) && !w.exported(i));
        CHECK(near(w.f[S][i], load * expected) && near(w.f[M][i], load * (1 - expected)));
    }
    std::printf("  10 cycles, %s, %s, sand %.2f%% to %.2f%%, total %.8f m3\n",
                tracked ? "tracked" : "reloaded", separateCuts ? "per layer" : "whole deposit",
                initial * 100, w.f[S][i] / load * 100, (w.f[S][i] + w.f[M][i]) * p.dx * p.dx);
}
}  // namespace

int main() {
    constexpr size_t base = 0x3978;
    put(base + 0x9C, width), put(base + 0xA0, rows), put(base + 0xA4, 2), put(base + 0xA8, 2);
    put(base + 0xAC, .25f), put(base + 0xBC, -8), put(base + 0xC0, 12);
    table(base + 0xF0, bed), table(base + 0x1E0, water), table(base + 0x238, tiles, 24);
    table(0x16498, tiles, 72), table(0x31B8, kinds, 0x178);
    const gt::earth::Engine engine{
        [](gt::earth::Address* a, uintptr_t, uint32_t i, float) { return *a = {i, -1, i}, a; },
        [](uintptr_t, uint32_t i) -> const Cell* { return &bed.at(i); },
        [](uintptr_t, const gt::earth::Address* a, const Cell* c) { bed.at(a->index) = *c; ++writes; }};
    Ground g;
    const auto site = uintptr_t(bytes.data());
    CHECK(g.open(site, engine) && g.blocks() == 4 && g.frame.dx == 1);
    g.native = true;
    CHECK(g.open(site, engine) && g.frame.dx == .25f && g.frame.rows == rows && g.frame.cols == width);
    CHECK(g.frame.x(0) == -1.875f && g.frame.z(0) == 3.125f);
    CHECK(g.blockCols() == 6 && g.blockRows() == 5 && g.blocks() == 30);
    int seenCells = 0;
    for (int b = 0; b < g.blocks(); ++b) g.cells(b, [&](int k, int r, int c) {
        CHECK(g.physical(b) == r / 32 * 2 + c / 32);
        CHECK(k == r % 8 * 8 + c % 8);
        ++seenCells;
    });
    CHECK(seenCells == columnCount);

    g.materials.add(Dirt, "dirt", false, false, 1, 1);
    g.materials.add(Sand, "sand", false, false, 1, 0);
    g.materials.add(Clay, "clay", false, false, 1, 1);
    g.materials.add(Rock, "rock", true, false, 0, 1);
    g.materials.add(Gravel, "gravel", false, false, .8f, .01f);
    g.original = &original;
    g.shutUntil.resize(columnCount);
    g.nativeShore.assign(columnCount, -INFINITY);
    constexpr int r = 12, c = 34, id = r * width + c, block = 10, slot = 34;
    std::vector<uint8_t> rivers(11 * 9), wet(g.blocks());
    rivers[r / 4 * 11 + c / 4] = 1;
    g.rivers = &rivers;
    Sample s;
    bed[columnCount - 1].base -= .02f;
    g.glance(29, s);
    CHECK(near(s.spot[18].z, 10.98f) && s.spot[19].z == offMap);
    bed[17].base -= .02f;
    CHECK(near(g.exit(0, 17), .08f));
    // The search for the river's balance lets water out by the same rule. A 1 m cell averages the roots of its four slopes.
    const auto level = [&](int z, int x) { return bed[size_t(z) * width + x].height(); };
    CHECK(near(exitSlope(rows, width, .25f, 1, 0, 17, level), .08f) && near(exitSlope(rows, width, .25f, 4, 0, 4, level), .005f));
    CHECK(!exitSlope(rows, width, .25f, 4, 0, 5, level) && !exitSlope(rows, width, .25f, 4, 1, 4, level));
    g.inspect(block, 0, s);
    CHECK(s.spot[slot].rate == g.materials.soil[Dirt].rate && near(s.spot[slot + 2].rate / s.spot[slot].rate, .1f));
    water[id] = .2f;
    WaterSurvey survey;
    survey.resize(columnCount, g.native);
    g.depths(0, rows, survey, wet);
    CHECK(survey.sides.empty());
    CHECK(wet[block] == 2 && !wet[block - 1] && near(survey.cells[id].depth, .2f) && survey.cells[id].bed == 11);
    CHECK(!survey.cells[id - 1].depth);
    World world(rows, width);
    const int i = world.at(r, c);
    world.f[Z][i] = 11.f;
    world.f[ACC][i] = .05f;
    world.observe(i, survey, id, 1);
    CHECK(near(world.f[SEEN][i], .2f) && near(world.f[OFFSET][i], -.05f));
    CHECK(world.faces.empty());
    world.measured = true;
    world.f[H][i] = .3f;
    for (int bank : {i - 1, i + 1, i - world.stride, i + world.stride}) CHECK(near(bankDepth(world, bank, i), .15f));
    Relief shape;
    shape.shear = 6;  // Gusts start to cut bare clay at 8 Pa.
    shape.sandShare = .75f;
    uint32_t columns[16]{};
    int written = 0;
    const auto edit = [&](float amount) { return g.change(r, c, amount, shape, columns, written); };
    tiles[72 + 0x30] = 1;
    g.inspect(block, 0, s);
    CHECK(s.spot[slot].shut == lockedCell && !edit(-.2f));
    tiles[72 + 0x30] = 0;
    bed[id].material[0] = Rock;
    CHECK(!edit(-.1f));
    bed[id].material[0] = Clay;
    CHECK(!edit(-.1f));
    bed[id].material[0] = Dirt;
    CHECK(near(edit(-.1f), -.1f) && written == 1 && columns[0] == id && writes == 1);
    CHECK(near(edit(.04f), .04f) && written == 2 && columns[1] == id && writes == 2);
    CHECK((bed[id].material[1] & 31) == Sand && near(bed[id].thickness[1], .03f));
    CHECK(std::abs(g.filled - .04 / 16) < 1e-7 && std::abs(g.sandFilled - .03 / 16) < 1e-7);
    for (int j : {id - 1, id + 1, id - width, id + width}) CHECK(bed[j].height() == 11);
    written = 0;
    bool lost = false;
    CHECK(!g.change(r, c + 1, -.1f, shape, columns, written, &lost) && lost);
    Ground::Retry retry;
    retry.record(1, -.1f, 0, lost);
    CHECK(retry.state(2, false) == writable && retry.state(2, true) == lockedCell);
    for (int j : {id + 2, id + 1 - width, id + 1 + width}) {
        bed[j].thickness[0] -= .3f;
        water[j] = .15f;
    }
    CHECK(near(g.change(r, c + 1, -.05f, shape, columns, written, &lost), -.05f) && !lost);
    for (int j : {id + 2, id + 1 - width, id + 1 + width}) {
        bed[j].thickness[0] = 11;
        water[j] = 0;
    }
    CHECK(!g.change(r, c + 1, .1f, shape, columns, written));
    shape.failurePath = 2;  // Two columns west to the toe.
    CHECK(near(g.change(r, c + 2, -.01f, shape, columns, written), -.01f));
    bed[id + 1].material[0] = Rock;
    CHECK(!g.change(r, c + 2, -.01f, shape, columns, written));
    bed[id + 1].material[0] = Dirt;
    shape.failurePath = 0;
    shape.bank = Relief::west;
    CHECK(near(g.change(r, c + 1, -.01f, shape, columns, written), -.01f));
    water[id] = 0;
    CHECK(!g.change(r, c + 1, -.01f, shape, columns, written));
    CHECK(near(edit(.01f), .01f));
    CHECK(std::abs(g.filled - .05 / 16) < 1e-7 && std::abs(g.sandFilled - .0375 / 16) < 1e-7);

    // A final shallow cut exposed dirt on one corner of every 4x4 group on a
    // sloping bed, even with the same history of cuts and fills at every column.
    shape.bank = 0;
    shape.sandShare = .7f;
    for (int z = 16; z < 20; ++z)
        for (int x = 12; x < 16; ++x) {
            const int j = z * width + x;
            bed[j].base = .04f * (z - 16) - .005f * (x - 12);
            original[j] = bed[j].height();
            const auto apply = [&](float depth, float amount) {
                water[j] = depth;
                written = 0;
                CHECK(near(g.change(z, x, amount, shape, columns, written), amount));
                CHECK(written == 1 && columns[0] == uint32_t(j));
            };
            for (int pass = 0; pass < 100; ++pass) {
                apply(2, -.1f);
                apply(.05f, .021f);
            }
            apply(.02f, -.013f);
            Strata layers;
            CHECK(layers.from(bed[j]) && layers.n > 0 && layers.id[layers.n - 1] == Sand);
            CHECK(std::abs(bed[j].height() - original[j] + 7.913f) < .0002f);
        }
    for (float initial : {0.f, .25f, .75f, 1.f})
        for (bool tracked : {true, false})
            for (bool separate : {false, true}) sedimentCycles(g, initial, tracked, separate);
    std::puts("native columns: passed");
}
