// Runs the whole mod, threads included, on a made-up site in memory. A second copy of the flow physics stands in for
// the game's water, and coop.h stands in for its co-op queues. Checks what moved, what must not move, the soil balance,
// and in co-op that every change reaches the other players without crowding out their own digging.
//
// With no argument, each scenario runs in a separate process. A build with CUDA runs only the time lapse.
#include "../src/rak_erosion.cpp"
#include "coop.h"
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <map>

using namespace erosion;
#define CHECK(x) ((x) ? void() : (std::printf("%s:%d: %s\n", __FILE__, __LINE__, #x), std::_Exit(1)))  // The mod's threads can still run.

namespace {
constexpr int N = 512, cellsAcross = N / 4, blocksAcross = N / 32, X0 = -256, Z0 = 64;
enum { Sand, Gravel, Clay, Rock, Moraine, Dirt };
std::vector<uint8_t> memory(0x36000);
const uintptr_t site = uintptr_t(memory.data());
std::vector<Cell> ground(size_t(N) * N), untouched;
float largestLayer{};
std::vector<float> depth(size_t(N) * N);
std::vector<uint8_t> tiles(size_t(blocksAcross) * blocksAcross * 72), kinds(6 * 0x178);
std::vector<Outlet> outlets;
struct Definition {
    float x, z, radius, level, rate, width, length, closedEdge;
};
std::vector<Definition> recipe;
std::atomic<int> holding{}, rebuilds{}, together{};
std::atomic<bool> pauseBuilders{};
int writes{}, player{}, session_{}, lockedWrites{};
uintptr_t freed{};
std::wstring saves;
bool key{};
int shown[4]{}, stoppingCards{}, clockCards{};
std::map<std::string, std::string> values;
std::vector<std::string> logs;
coop::Net net;
bool online{}, refusing{};  // The game refuses every change while `refusing` is set.
// Fails a hung thread. A busy computer can keep the low-priority builders waiting well past ten seconds.
constexpr DWORD patience = 60000;
std::function<void()> extra;  // Runs every step, for a player who digs or rain that wets the ground.

template <class T> void write(size_t offset, T value) { std::memcpy(memory.data() + offset, &value, sizeof value); }
template <class T> void table(size_t offset, std::vector<T>& v, size_t stride = sizeof(T)) {
    const size_t n = v.size() * sizeof(T) / stride;
    write(offset, GameList{uintptr_t(v.data()), n, n});
}
size_t at(int z, int x) { return size_t(z) * N + x; }

// A valley that falls 2.5 m over its first 80 m and then only 12 cm, so that soil can settle. The map's own river runs
// at x = 160, on a bed that is packed solid, as on the game's maps. Players dug a second channel at x = 352.
void build() {
    const char* names[] = {"sand", "gravel", "clay", "rock", "moraine", "dirt"};
    const float rate[] = {1, .8f, 1, 0, .8f, 1}, cohesion[] = {0, .01f, 1.2f, 100, .1f, 1.2f};
    for (int i = 0; i < 6; ++i) {
        const auto p = uintptr_t(kinds.data()) + i * 0x178;
        const size_t n = std::strlen(names[i]);
        std::memcpy((void*)p, &names[i], 8);
        std::memcpy((void*)(p + 8), &n, 8);
        *(uint8_t*)(p + 0x40) = i == Rock;
        std::memcpy((void*)(p + 0xB8), &rate[i], 4);
        std::memcpy((void*)(p + 0xB0), &cohesion[i], 4);
    }
    for (int z = 0; z < N; ++z)
        for (int x = 0; x < N; ++x) {
            float top = 20 - 2.5f * std::min(z, 320) / 320 - .12f * std::max(z - 320, 0) / 192 + .002f * std::abs(x - 256);
            const float river = std::abs(x - 160.f);
            if (river < 14) top -= 1;
            else if (river < 20) top -= (20 - river) / 6;
            // Bands of other ground along the flow: rock, gravel, moraine, sand, and clay.
            const int band = z / 64;
            const int surface = band == 1 ? Rock : band == 2 ? Gravel : band == 3 ? Moraine : band == 4 ? Sand : band == 5 ? Clay : Dirt;
            Cell c{top - 5, 0, uint16_t(river < 20 ? 65535 : 32767), 9, {Rock, uint8_t(Dirt | 0x40), uint8_t(surface | 0x40), 0x20}, {2, 1, 2, 0}};
            ground[at(z, x)] = c;
        }
    untouched = ground;
    for (int z = 0; z < N; ++z)
        for (int x = 340; x < 364; ++x) {
            auto& c = ground[at(z, x)];
            // A pool 1 m deep, where soil settles.
            if (z >= 392 && z < 440) c.base -= 1;
            // Here the channel has only 50 cm of dirt left over the column's base, 20 cm more than the gravel bed needs.
            if (z / 64 == 0 || z / 64 >= 6) c.base += 3.7f, c.thickness[0] = c.thickness[1] = 0, c.thickness[2] = 1.3f;
            c.thickness[2] -= .8f;
        }
    const size_t g = 0x3978;
    write(g + 0x9C, N), write(g + 0xA0, N), write(g + 0xA4, blocksAcross), write(g + 0xA8, blocksAcross);
    write(g + 0xAC, .25f), write(g + 0xBC, X0), write(g + 0xC0, Z0);
    table(g + 0xF0, ground), table(g + 0x1E0, depth), table(g + 0x238, tiles, 24), table(0x16498, tiles, 72);
    table(0x31B8, kinds, 0x178);
    write(0x38E8, uint8_t(1));
    const float wx = (160 + X0 + .5f) * .25f, wz = (8 + Z0 + .5f) * .25f;
    recipe = {{wx, wz, 2, -100002, 3, 0, 0, 0}};
    table(0x25A8, recipe);
    for (int x : {158, 159, 160, 161}) outlets.push_back({x + X0, 8 + Z0, -100002, .75f});
    for (int x : {350, 351, 352, 353}) outlets.push_back({x + X0, 8 + Z0, -100002, .75f});
    table(0x244C0, outlets);
    // The block that holds the dug channel near z = 480 belongs to another player.
    tiles[size_t(15 * blocksAcross + 11) * 72 + 0x30] = 1;
}

// The stand-in for the game's water: the same flow rules on the live ground, without any pull toward a target.
struct Water {
    World w{cellsAcross, cellsAcross};
    Params p = defaults();
    void ground_() {
        for (int r = 0; r < cellsAcross; ++r)
            for (int c = 0; c < cellsAcross; ++c) {
                float z = 0;
                for (int i = 0; i < 16; ++i) z += ground[at(r * 4 + i / 4, c * 4 + i % 4)].height();
                w.f[Z][w.at(r, c)] = z / 16;
            }
        // The game's own rule for its open edges: a column lets water out where the one behind it stands higher.
        for (int c = 0; c < cellsAcross; ++c)
            for (int side = 0; side < 4; ++side) {
                float sum = 0;
                for (int i = c * 4; i < c * 4 + 4; ++i) {
                    const size_t out[] = {at(0, i), at(N - 1, i), at(i, 0), at(i, N - 1)}, in[] = {at(1, i), at(N - 2, i), at(i, 1), at(i, N - 2)};
                    sum += std::sqrt(std::max(0.f, ground[in[side]].height() - ground[out[side]].height()) * 4);
                }
                const int last = cellsAcross - 1, cell[] = {w.at(0, c), w.at(last, c), w.at(c, 0), w.at(c, last)};
                w.f[EDGE][cell[side]] = std::min(sum * sum / 16, .5f);
            }
    }
    void start() {
        ground_();
        w.mark();
        run();
    }
    // Five minutes with the springs as they are now.
    void run() {
        std::memset(w.f[SRC], 0, w.size() * 4);
        for (const auto& o : outlets) w.f[SRC][w.at((o.z - Z0) / 4, (o.x - X0) / 4)] += o.rate;
        for (int i = 0; i < 300; ++i) advance(w, p, false);
        show();
    }
    void show() {
        for (int z = 0; z < N; ++z)
            for (int x = 0; x < N; ++x) {
                const int i = w.at(z / 4, x / 4);
                depth[at(z, x)] = w.f[H][i] > 0 ? std::max(0.f, w.f[Z][i] + w.f[H][i] - ground[at(z, x)].height()) : 0;
            }
    }
    void step() {
        ground_();
        advance(w, p, false);
        show();
    }
};

void connectApi(MLApi& a) {
    a = {};
    a.game = reinterpret_cast<uint8_t*>(&a);
    a.version = 5;
    a.engine = 1;
    a.game_id = "8bc760ee0dcf";
    a.Log = [](const char*, const char* f, ...) {
        char line[512];
        va_list v;
        va_start(v, f);
        std::vsnprintf(line, sizeof line, f, v);
        va_end(v);
        logs.push_back(line);
    };
    a.Toast = [](const char*) {};
    a.Card = [](const MLCard* card) {
        CHECK(card && card->title && card->state);
        CHECK(std::strlen(card->state) < 112 && (!card->hint || std::strlen(card->hint) < 96));
        if (card->state[0] >= '1' && card->state[0] <= '3') {
            ++shown[card->state[0] - '0'];
            if (const char* n = std::strrchr(card->state, ' '); n && std::strchr(n, '%'))
                CHECK(std::atoi(n) >= 0 && std::atoi(n) <= 100);
        } else if (!std::strncmp(card->state, "River day ", 10)) {
            CHECK(session && session->lapse && session->stage == Stage::Running && !session->unloading());
            ++clockCards;
        } else {
            CHECK(session && (session->unloading() || session->stage == Stage::Unloading || session->stage == Stage::Done));
            CHECK(card->hint && std::strstr(card->hint, "Stay on this site"));
            CHECK(!std::strstr(card->hint, "~0 column") && std::strncmp(card->hint, "0.000 m3", 8) != 0);
            ++stoppingCards;
        }
    };
    a.KeyPressed = [](const char*, const char*) { return int(std::exchange(key, false)); };
    a.Session = [](int* p) { return *p = player, session_; };
    a.Setting = [](const char*, const char* k, char* out, int n) { return std::snprintf(out, n, "%s", values[k].c_str()); };
    api = &a;
    ready = true;
    engine.ground = {[](gt::earth::Address* o, uintptr_t, uint32_t i, float) { return *o = {i, -1, i}, o; },
                     [](uintptr_t, uint32_t i) -> const Cell* { return &ground.at(i); },
                     [](uintptr_t, const gt::earth::Address* o, const Cell* c) {
                         if (refusing) return;
                         ++writes;
                         lockedWrites += tiles[(o->index / N / 32 * blocksAcross + o->index % N / 32) * 72 + 0x30];
                         if (session && session->stage == Stage::Unloading)
                             largestLayer = std::max(largestLayer, c->height() - ground.at(o->index).height());
                         ground.at(o->index) = *c;
                         if (online) net.mark(o->index);
                     }};
    engine.lock = [](uintptr_t) { return ++holding, 0; };
    engine.unlock = [](uintptr_t) { return --holding, 0; };
    engine.rebuild = [](uintptr_t s, int bx, int bz, Cell* out, void*, void*, void*) {
        if (s != site || holding < 1) std::abort();
        ++rebuilds;
        while (pauseBuilders) Sleep(1);
        for (int was = together; holding > was && !together.compare_exchange_weak(was, holding);) {}
        // Take a little time, as the game does, so that builders overlap.
        LARGE_INTEGER f, a, b;
        QueryPerformanceFrequency(&f), QueryPerformanceCounter(&a);
        do QueryPerformanceCounter(&b);
        while ((b.QuadPart - a.QuadPart) * 100000 < 3 * f.QuadPart);
        const int x = bx * 32 - X0, z = bz * 32 - Z0;
        for (int i = 0; i < 1024; ++i) out[i] = untouched[at(z + i / 32, x + i % 32)];
    };
}

// One simulation step: the mod's turn, then the game's co-op step.
void turn() {
    Tick(site);
    if (extra) extra();
    if (online) NetStep(net.address(), site, 0, 0);
}

double total(const std::vector<Cell>& g, int material) {
    double t = 0;
    for (const auto& c : g)
        for (int i = 0; i < 4; ++i)
            if ((c.material[i] & 31) == material) t += c.thickness[i];
    return t / 16;
}

struct Result {
    Totals t;
    int worst{};  // Most columns written in any second.
};
// Start erosion and wait for the physics.
void begin() {
    key = true;
    turn();
    CHECK(on && session);
    int before = writes;
    for (int i = 0; session->stage != Stage::Running; ++i) {
        turn();
        if (i % 60 == 0) Sleep(1);
        CHECK(i < 2000000 && on);
    }
    CHECK(writes == before);
    while (!session->riversDone) Sleep(5);
}
Result run(Water& water, int seconds) {
    Result out;
    // Parallel sites on a small runner can advance the fake clock faster than the worker runs.
    // Leave room for two bed updates without triggering the game's 10-second skip threshold.
    const auto start = session->report().simulated;
    const auto pace = [&](int elapsed) {
        const auto deadline = GetTickCount64() + patience;
        while (session->report().simulated + 2 * defaults().tick < start + elapsed) {
            CHECK(session->stage == Stage::Running && GetTickCount64() < deadline);
            Sleep(1);
        }
    };
    for (int s = 0; s < seconds; ++s) {
        const int before = writes;
        for (int i = 0; i < 60; ++i) turn();
        out.worst = std::max(out.worst, writes - before);
        if (s % 2) water.step();
        Sleep(4);
        pace(s + 1);
    }
    // Let the physics catch up and the last answers come back.
    for (int i = 0; i < 1200; ++i) {
        turn();
        if (i % 12 == 0) Sleep(2);
        if (i % 60 == 59) pace(seconds + (i + 1) / 60);
    }
    out.t = session->report();
    CHECK(out.t.late == 0);
    return out;
}

// Water wears the packed river bed at full speed. Packed ground elsewhere, and a packed fill in the river, wear at a
// tenth of it. The rows are more than 4 m from the springs, where the original ground stays.
void packed() {
    constexpr int row = 40;
    turn();
    const auto rate = [](int z, int x) {
        static Sample s;
        session->live().inspect(z / 32 * blocksAcross + x / 32, 0, s);
        return s.spot[z % 32 / 4 * 8 + x % 32 / 4].rate / session->live().materials.soil[Dirt].rate;
    };
    const auto change = [](int x, uint16_t packing, float rise) {
        for (int i = 0; i < 16; ++i) {
            auto& c = ground[at(row + i / 4, x + i % 4)];
            c.packing = packing, c.thickness[2] += rise;
        }
    };
    CHECK(std::abs(rate(row, 160) - 1) < .01 && std::abs(rate(row, 352) - 1) < .01);
    change(352, 65535, 0), change(160, 65535, .5f);
    CHECK(std::abs(rate(row, 160) - .1) < .01 && std::abs(rate(row, 352) - .1) < .01);
    change(352, 32767, 0), change(160, 65535, -.5f);
}

// The physics works in 1 m squares. They must not show: along the flow, the change from one column to the next is about
// as large inside a square as between two squares.
void smooth(const std::vector<Cell>& start) {
    double between = 0, inside = 0;
    for (int z = 1; z < N; ++z)
        for (int x = 0; x < N; ++x) {
            const float a = ground[at(z - 1, x)].height() - start[at(z - 1, x)].height(), b = ground[at(z, x)].height() - start[at(z, x)].height();
            if (z % 64 && (std::abs(a) > .01f || std::abs(b) > .01f)) (z % 4 ? inside : between) += std::abs(a - b) / (z % 4 ? 3 : 1);
        }
    std::printf("  steps between squares are %.1f times those inside\n", between / inside);
    CHECK(between < 2 * inside);
}

// `stale` is the share of the cut that the water's own count can miss: it is up to 10 seconds old.
void inspect(const std::vector<Cell>& start, const Totals& t, double stale = .02) {
    double cut = 0, fill = 0, river = 0, dug = 0;
    int under = 0, deepest = 0;
    const float deep = values["depth limit"].empty() ? 3 : std::stof(values["depth limit"]);
    for (int z = 0; z < N; ++z)
        for (int x = 0; x < N; ++x) {
            const auto i = at(z, x);
            const float h = ground[i].height(), was = start[i].height(), first = untouched[i].height();
            const float d = h - was;
            (d < 0 ? cut : fill) += std::abs(d) / 16;
            if (d < 0) (x < 256 ? river : dug) -= d / 16;
            // Cuts stop at the depth limit, or 30 cm over the column's base, and leave the soil that lies there.
            const float limit = std::max(first - deep, ground[i].base + .3f);
            if (d < -.001f && h < limit - .003f) ++under;
            deepest += d < -.001f && h < limit + .003f;
            // The rock and gravel bands never lose height.
            if ((z / 64 == 1 || z / 64 == 2) && d < -.001f) ++under;
            CHECK(std::isfinite(h) && ground[i].base == start[i].base);
        }
    std::printf("  cut %.0f m3 (river %.0f, dug channel %.0f), settled %.0f, in the water %.1f, left %.1f, waiting %.1f, %d columns reached the depth limit, physics %.2f ms per second\n",
                cut, river, dug, fill, t.water, t.left, t.pending, deepest, t.flowMs);
    CHECK(!under && !lockedWrites && deepest > 500);
    CHECK(std::abs(total(ground, Rock) - total(start, Rock)) < .01);
    CHECK(total(ground, Gravel) >= total(start, Gravel) - .01);
    for (int z = 0; z < N; ++z)  // Only moraine leaves gravel behind.
        for (int x = 0; x < N; ++x)
            if (const auto i = at(z, x); !total({start[i]}, Moraine)) CHECK(total({ground[i]}, Gravel) < total({start[i]}, Gravel) + 1e-6);
    CHECK(std::abs((cut - fill) - (t.cut - t.fill)) < .05);
    // Every cubic meter cut is in a deposit, in the water, or off the map, give or take changes still waiting.
    CHECK(std::abs(cut - fill - t.water - t.left) < t.pending + stale * cut + .5);
    CHECK(dug > 2 && (fill > 2 || values["speed"] == "10000"));  // At the highest speed, the pool wears away again.
    smooth(start);
}

// The game's own folder, with one player's saves.
std::wstring testFolder() { return saves.substr(0, saves.find_last_of(L'\\')); }
std::wstring gameSaves() { return testFolder() + L"\\game\\1\\saves"; }
// The game writes a save. Returns the ground in it.
std::vector<Cell> saveGame() {
    const auto kept = ground;
    if (FILE* f = _wfsopen((gameSaves() + L"\\site.save").c_str(), L"wb", _SH_DENYNO)) std::fputs("ground", f), std::fclose(f);
    return kept;
}
// The soil that the ground lost since `first`, in cubic meters.
double missing(const std::vector<Cell>& first, const std::vector<Cell>& now) {
    double sum = 0;
    for (size_t i = 0; i < now.size(); ++i) sum += double(first[i].height()) - now[i].height();
    return sum / 16;
}

int unloadSeconds{};
constexpr int mostPerSecond = 11 * 222;  // A second of 60 steps touches up to 11 sends.
// Switch erosion off and tick until the soil in the water is written and the session ends. `worst` gets the most
// columns written in one second.
Totals unload(int& worst) {
    const int beforeStop = stoppingCards;
    key = true;
    turn();
    CHECK(!on && session && session->unloading());
    worst = 0;
    for (int s = 0; session; ++s) {
        const int before = writes;
        for (int i = 0; i < 60 && session; ++i) turn();
        worst = std::max(worst, writes - before);
        Sleep(4);
        CHECK(s < 3600);
        unloadSeconds = s + 1;
    }
    CHECK(stoppingCards > beforeStop);
    return ended;
}
// After an unload, every cubic meter cut is in a deposit or off the map.
void settled(const std::vector<Cell>& start, const Totals& t) {
    double cut = 0, fill = 0;
    for (size_t i = 0; i < ground.size(); ++i) {
        const float d = ground[i].height() - start[i].height();
        (d < 0 ? cut : fill) += std::abs(d) / 16;
    }
    std::printf("  off: the water dropped %.1f m3, carried %.3f away, and kept %.3f. Cut %.1f m3, settled %.1f, left %.1f, not written %.2f\n", t.dropped, t.carried, t.water, cut, fill, t.left, t.pending);
    // The river takes along the soil over ground that just ran dry. On a busy computer the flow lags, and that can be a
    // hundred liters.
    CHECK(t.water < .01 && t.dropped > .1 && t.carried < .01 + .05 * t.dropped);
    CHECK(std::abs((cut - fill) - (t.cut - t.fill)) < .05);
    CHECK(std::abs(cut - fill - t.left) < t.pending + .1);
    CHECK(std::abs(t.cut - t.fill - t.left - t.balance) < .02);
    CHECK(t.dry <= t.pending && std::abs(t.balance) <= t.pending + 1e-7);
    // Films thinner than 0.1 mm and deposits with no writable columns can remain.
    // Some columns in a cut through moraine already hold all four layers. They can
    // refuse a coating of dirt, so a few percent of the last load can stay unwritten.
    CHECK(t.pending < std::max({1., .004 * cut, .03 * t.dropped}));
}
}  // namespace

void clearSaves() {
    for (const auto& folder : {saves, gameSaves()})
        eachFile(folder + L"\\*", [&](const WIN32_FIND_DATAW& f) { DeleteFileW((folder + L"\\" + f.cFileName).c_str()); });
}

// Another player's ground after the queues have emptied must be this player's ground.
void same(const coop::Player& p) {
    size_t differ = 0;
    for (size_t i = 0; i < ground.size(); ++i) differ += std::memcmp(&p.ground[i], &ground[i], sizeof(Cell)) != 0;
    std::printf("  player %d: %lld columns received, %zu differ, %lld blocks forgotten\n", p.number, p.received, differ, p.forgotten);
    CHECK(!differ && !p.forgotten);
}
void drain() {
    extra = {};
    for (int i = 0; i < 3000; ++i) turn();
}
// A weak current can take exposed sand between pieces of native clay.
void mixedBed() {
    Ground g;
    CHECK(g.open(site, engine.ground) && g.materials.read(site));
    const auto before = ground;
    std::vector<float> original(ground.size(), 30);
    g.original = &original;
    g.shutUntil.resize(size_t(cellsAcross) * cellsAcross);
    g.shutUntil[0].record(1, -.1f, 0);
    CHECK(g.shutUntil[0].state(2, false) == noCut && g.shutUntil[0].state(61, false) == writable);
    CHECK(g.shutUntil[0].state(2, true) == lockedCell);
    g.shutUntil[0].record(3, .1f, 0);
    CHECK(g.shutUntil[0].state(4, false) == noFill);
    g.shutUntil[0].record(5, -.1f, -.02f);
    CHECK(g.shutUntil[0].state(6, false) == writable);
    for (int z = 0; z < 4; ++z)
        for (int x = 0; x < 4; ++x)
            ground[at(z, x)] = Cell{25, 0, 32767, 0, {uint8_t(x % 2 ? Sand : Clay)}, {5}};
    Sample s;
    g.inspect(0, 0, s);
    ground = before;
    const auto& cell = s.spot[0];
    CHECK(std::abs(cell.threshold - 2.1f) < .001f && cell.portions.size() == 2);
    World bed(8, 8);
    const int i = bed.at(0, 0);
    bed.f[K][i] = cell.rate, bed.f[TC][i] = cell.threshold;
    bed.portions[i] = cell.portions;
    const auto slow = wear(bed, defaults(), i, 5), rapid = wear(bed, defaults(), i, 30);
    const auto& sand = g.materials.soil[Sand];
    CHECK(std::abs(slow.rate - .5f * sand.rate * (5 - sand.threshold)) < 1e-8f);
    CHECK(std::abs(slow.sandy - sand.sandy) < 1e-5f);
    const float sandRate = .5f * sand.rate * (30 - sand.threshold);
    const float clayRate = .5f * g.materials.soil[Clay].rate * (30 - 16);
    CHECK(std::abs(rapid.rate - sandRate - clayRate) < 1e-8f);
    CHECK(std::abs(rapid.rate * rapid.sandy - sandRate * sand.sandy - clayRate * g.materials.soil[Clay].sandy) < 1e-8f);
}

// When a stream recedes over several depth surveys, the last 1 mm film
// mustn't erase evidence of where the moving water carried the sediment.
// A current only touches one end of a bank. An unrelated pool on the
// opposite side must not make the entire strip retreat by the same amount.
void bend() {
    const auto before = ground;
    const auto saved = depth;
    Ground g;
    CHECK(g.open(site, engine.ground) && g.materials.read(site));
    g.shore.resize(size_t(cellsAcross) * cellsAcross);
    g.moved.resize(g.blocks());
    std::vector<float> original(ground.size(), 30);
    g.original = &original;
    for (int z = 11; z <= 16; ++z)
        for (int x = 11; x <= 16; ++x) {
            ground[at(z, x)] = Cell{25, 0, 32767, 0, {Dirt}, {5}};
            depth[at(z, x)] = 0;
        }
    for (int a : {0, 3}) {
        depth[at(12 + a, 11)] = .5f;
        depth[at(15 - a, 16)] = .5f;
        World w(8, 8);
        const int i = w.at(3, 3);
        w.f[Z][i] = 30, w.f[Z][i - 1] = w.f[Z][i + 1] = 29;
        w.f[H][i - 1] = w.f[H][i + 1] = .125f;
        w.f[TE][i - 1] = 12, w.f[ACC][i] = -.02f;
        Relief shape;
        shape.sample(w, i);
        CHECK(shape.bank);
        uint32_t columns[16];
        int written = 0;
        const float made = g.change(3, 3, -.02f, shape, columns, written);
        const float nearWater = 30 - ground[at(12 + a, 12)].height();
        const float away = 30 - ground[at(15 - a, 12)].height();
        std::printf("  bend near the stream %.4f m, away %.4f m, mean %.4f m\n", nearWater, away, made);
        CHECK(std::abs(made + .02f) < .0001f);
        CHECK(nearWater > .04f && away == 0);
        for (int z = 12; z < 16; ++z)
            for (int x = 11; x <= 16; ++x) {
                ground[at(z, x)].thickness[0] = 5;
                depth[at(z, x)] = 0;
            }
        g.moved[0].clear();
    }
    ground = before;
    depth = saved;
}

void receding() {
    Ground g;
    CHECK(g.open(site, engine.ground));
    g.shore.resize(size_t(cellsAcross) * cellsAcross);
    WaterSurvey depths;
    depths.resize(g.shore.size(), g.native);
    std::vector<uint8_t> wet(g.blocks());
    constexpr int r = 10, c = 4;
    const int cell = r * cellsAcross + c;
    const auto a = at(r * 4, c * 4), b = a + 1;
    const auto sample = [&](float low, float high) {
        depth[a] = low, depth[b] = high;
        g.depths(r, r + 1, depths, wet);
    };
    sample(.26f, .22f);
    sample(.001f, 0);
    sample(0, 0);
    CHECK(!depths.cells[cell].depth && depths.cells[cell].bed > 1e5f);
    for (auto mm : depths.sides[cell].mm) CHECK(mm == 65535);
    CHECK(g.shore[cell].wet == 3);
    CHECK(g.shore[cell].level > ground[a].height() + .2f);
    // A 25 cm stream along the west edge of a cell can only reach that bank.
    g.columns(r, c, [&](int k, uint32_t i) { depth[i] = k % 4 ? 0.f : .4f; });
    g.depths(r, r + 1, depths, wet);
    World w(16, 16);
    const int j = w.at(8, 8);
    w.measured = true;
    w.f[Z][j] = 10, w.f[H][j] = depths.cells[cell].depth;
    w.f[TE][j] = w.f[TAU][j] = 12;
    w.observe(j, depths, cell, 1);
    for (int i : {j - 1, j + 1}) {
        w.f[Z][i] = 10.5f, w.f[K][i] = .001f, w.f[TC][i] = 2;
    }
    const auto p = defaults();
    const float west = bankDemand(w, p, j - 1, j), east = bankDemand(w, p, j + 1, j);
    std::printf("  narrow stream west %.5f m, east %.5f m\n", west, east);
    CHECK(std::abs(west - .006f) < 1e-5f && !east);
    g.columns(r, c, [&](int, uint32_t i) { depth[i] = 0; });
    // A second channel wets a different part of the bank.
    sample(0, .08f);
    CHECK(g.shore[cell].wet == 2 && std::abs(g.shore[cell].level - ground[b].height() - .08f) < .0001f);
    float bed = 0;
    g.columns(r, c, [&](int, uint32_t i) { depth[i] = .3f, bed += ground[i].height(); });
    sample(.3f, .3f);
    CHECK(std::abs(depths.cells[cell].depth - .3f) < 1e-5f && std::abs(depths.cells[cell].bed - bed / 16) < 1e-5f);
    // A falling lake crosses a gentle slope. Preserve the submerged strip
    // that received a thin deposit before the last trickle left the low row.
    const auto before = ground;
    CHECK(g.materials.read(site));
    g.moved.resize(g.blocks());
    std::vector<float> original(ground.size(), 30);
    g.original = &original;
    for (int z = r * 4 - 1; z <= r * 4 + 4; ++z)
        for (int x = c * 4 - 1; x <= c * 4 + 4; ++x) {
            const auto index = at(z, x);
            original[index] = 30 + .04f * (z - r * 4);
            ground[index] = Cell{original[index] - 5, 0, 32767, 0, {Dirt}, {5}};
        }
    for (float level : {30.2f, 30.14f, 30.09f, 30.045f, 30.001f, 30.f}) {
        g.columns(r, c, [&](int, uint32_t i) { depth[i] = std::max(0.f, level - original[i]); });
        g.depths(r, r + 1, depths, wet);
    }
    Relief thinLayer;
    thinLayer.sand = 0xffff;
    thinLayer.sandShare = 1;
    std::fill_n(thinLayer.bed, 16, .005f);
    int written = 0;
    uint32_t columns[16];
    CHECK(std::abs(g.change(r, c, .005f, thinLayer, columns, written) - .005f) < .0001f);
    std::printf("  receding lake, %d of 16 wet columns received the layer\n", written);
    CHECK(written == 16);
    g.columns(r, c, [&](int, uint32_t i) {
        CHECK(std::abs(ground[i].height() - original[i] - .005f) < .0001f);
    });
    ground = before;
    sample(0, .05f);
    CHECK(!std::isfinite(g.shore[cell].covered) && g.shore[cell].wet == 2);
    g.columns(r, c, [&](int, uint32_t i) { depth[i] = 0; });
    sample(0, 0);
    CHECK(!depths.cells[cell].depth && depths.cells[cell].bed > 1e5f);
}

// Hold the last packet after the physics has finished. The off message must wait for the send.
void lastPacket() {
    session_ = 1, online = true;
    net.open(true, N, blocksAcross, blocksAcross * blocksAcross);
    net.join(1, false, 32, ground);
    begin();
    key = true;
    turn();
    net.mark(0);
    session->link.add(0, 0);
    for (int i = 0; session && session->stage != Stage::Done; ++i) {
        CHECK(i < 10000);
        Tick(site);
        if (i % 60 == 0) Sleep(1);
    }
    CHECK(session && !on && session->link.limited);
    Tick(site);
    CHECK(session && session->link.pending() == 1);
    for (int i = 0; i < 50 && session; ++i) turn();
    CHECK(!session);
    same(net.players[0]);
}
void inspectQueue(const char* when) {
    std::printf("  %s: %.0f columns a second, longest queue %d blocks\n", when, session->link.sent * 60. / std::max(1, session->ticks), net.most);
}

void startup() {
    clearSaves();
    std::vector<float> original;
    const auto check = [&](int requested, bool cached) {
        values["builders"] = std::to_string(requested);
        const int prior = rebuilds;
        pauseBuilders = true;
        key = true;
        turn();
        CHECK(session && session->stage == Stage::Rebuilding);
        const int threads = std::max(1, int(std::thread::hardware_concurrency()));
        const int builders = session->builderCount();
        CHECK(builders == std::clamp(requested ? requested : threads / 2 - 1, 1, std::min(threads, 8)));
        CHECK(session->checks() == 16 && session->blockCount() == blocksAcross * blocksAcross);
        // Hold each probe until every builder has entered the shared lock.
        const auto deadline = GetTickCount64() + patience;
        while (holding != builders) {
            CHECK(GetTickCount64() < deadline);
            Sleep(1);
        }
        turn();
        CHECK(shown[1]);
        pauseBuilders = false;
        while (session->stage == Stage::Rebuilding) {
            CHECK(GetTickCount64() < deadline);
            Sleep(1);
            turn();
            CHECK(session);
        }
        CHECK(session->fromCopy == cached);
        // A saved copy holds whole millimeters, so the blocks around the map's edge still come from the game.
        CHECK(rebuilds - prior == (cached ? session->checks() + 4 * (blocksAcross - 1) : session->blockCount()));
        CHECK(!holding && !writes);
        const auto& heights = *session->live().original;
        if (original.empty()) original = heights;
        else if (cached) CHECK(heights == original);
        else CHECK(heights[0] == original[0] + 1.f);
        std::printf("  %s, builders %d, blocks %d\n", cached ? "warm" : "cold", builders, rebuilds - prior);
        detach();
        ready = true;
        on = false;
    };
    check(0, false);
    check(1, true);
    check(8, true);
    untouched[0].base += 1.f;
    check(0, false);
}

// Reuse the map cache, slot, site pointer, column addresses and surface
// heights. Only the saved layers distinguish the two worlds.
void reloadDeposits() {
    Materials m;
    CHECK(m.read(site));
    constexpr float lift = .0625f;
    // Test a flat bed exactly and a sloping bed at the cache's precision.
    const auto save = [&](float sand, int x) {
        std::array<Cell, 16> cells;
        for (int k = 0; k < 16; ++k) {
            auto& c = cells[k];
            c = untouched[at(k / 4, x + k % 4)];
            CHECK(std::abs(fill(c, m, lift, sand > .5f ? Sand : Dirt, sand) - lift) < 1e-5f);
        }
        return cells;
    };
    for (int k = 0; k < 16; ++k) untouched[at(k / 4, k % 4)].base = 15;
    const auto mud = save(0, 0), bar = save(.75f, 0);
    const auto slopeMud = save(0, 4), slopeBar = save(.75f, 4);
    for (const char* mode : {"solo", "host", "guest"}) {
        player = std::string(mode) == "guest" ? 2 : 0;
        session_ = online = std::string(mode) != "solo";
        for (bool native : {false, true}) {
            values["gpu"] = native ? "1" : "0";
            for (bool other : {false, true, false}) {
                const auto& saved = other ? bar : mud;
                const auto& slope = other ? slopeBar : slopeMud;
                for (int k = 0; k < 16; ++k) {
                    ground[at(k / 4, k % 4)] = saved[k];
                    ground[at(k / 4, 4 + k % 4)] = slope[k];
                }
                if (online) {
                    net.open(player == 0, N, blocksAcross, blocksAcross * blocksAcross);
                    net.join(player ? 0 : 1, player != 0, 0, ground);
                }
                // The regular site test is built without either GPU backend.
                // Exercise its native survey too, before a solver is needed.
#ifndef RAK_EROSION_GPU
                if (native) {
                    turn();
                    on = true;
                    session = std::make_unique<Session>(site, player, engine, Recipe{}, saves, visitSoil, true);
                } else
#endif
                {
                    key = true;
                    turn();
                }
                CHECK(on && session && session->player == player && visitSoil.entries.empty());
                const auto deadline = GetTickCount64() + patience;
                while (session->stage == Stage::Rebuilding) {
                    CHECK(GetTickCount64() < deadline);
                    Sleep(1);
                    turn();
                }
                CHECK(session->stage == Stage::Scanning);
                Sample sample;
                const auto& g = session->live();
                CHECK(g.native == native);
                g.inspect(0, 0, sample);
                const auto& surface = sample.spot[0];
                CHECK(std::abs(surface.sandy - (other ? .75f : 0.f)) < 1e-4f);
                CHECK(std::abs(surface.room - lift) < 1e-5f);
                const auto& angled = sample.spot[g.native ? 4 : 1];
                CHECK(std::abs(angled.room - lift) <= .00051f);
                CHECK(std::abs(angled.room * angled.sandy - lift * (other ? .75f : 0.f)) < 1e-5f);
                CHECK(writes == 0);
                visitSoil.entries.push_back({-1, -1, 99, 101});
                leaving(site);
                CHECK(!session && visitSoil.entries.empty());
            }
            std::printf("  %s, %s, mud to 75%% sand to mud, no waiting soil\n", mode, native ? "25 cm" : "1 m");
        }
    }
}

void diagnostic(const std::vector<Cell>& first) {
    values["self test"] = "1";  // This normally digs and restores a live patch.
    values["speed"] = "200";
    for (const char* mode : {"solo", "host", "guest"}) {
        leaving(site);
        values["solver only"] = "1";
        player = std::string(mode) == "guest" ? 2 : 0;
        session_ = online = std::string(mode) != "solo";
        if (online) {
            net.open(player == 0, N, blocksAcross, blocksAcross * blocksAcross);
            net.join(player ? 0 : 1, player != 0, 0, ground);
        }
        for (int i = 0; i < 605; ++i) turn();
        CHECK(!on && !session && !writes);
        visitSoil = {123, {{-1, -1, 2., 3.}}};
        begin();
        CHECK(session->solverOnly);
#ifdef RAK_EROSION_GPU
        CHECK(session->live().native && session->backend > 0);
#endif
        // Changing settings mid-run must never enable writes, even on fallback.
        values["solver only"] = "0";
        readSettings();
        if (!online) {
            session->backend = -1;
            turn();
            CHECK(on && session && session->solverOnly);
            for (int i = 0; session->stage != Stage::Running; ++i) {
                CHECK(i < 2000000);
                turn();
                if (i % 60 == 0) Sleep(1);
            }
        }
        // Supply fixed frame intervals independent of how fast the test machine is.
        for (int k = 0; k <= 100; ++k) session->recordFrame(1000 + 20 * k);
        const auto deadline = GetTickCount64() + patience;
        while (session->report().simulated < 12) {
            CHECK(GetTickCount64() < deadline);
            for (int i = 0; i < 12; ++i) turn();
            Sleep(1);
        }
        const auto t = session->report();
        CHECK(t.active > 0 && t.pending > 0 && t.cut == 0 && t.fill == 0);
        CHECK(!session->link.pending() && !session->columnsWritten && !session->writeMs);
        CHECK(session->frames == 100 && session->frameTime == 2000);
        key = true;
        turn();
        CHECK(!on && !session && !writes && !stoppingCards);
        CHECK(!std::memcmp(first.data(), ground.data(), ground.size() * sizeof(Cell)));
        CHECK(visitSoil.key == 123 && visitSoil.entries.size() == 1);
        CHECK(visitSoil.entries[0].sand == 2 && visitSoil.entries[0].mud == 3);
        if (online) CHECK(!net.players[0].received);
        std::printf("  %s, predicted %.3f m3, no changes or co-op sends\n", mode, t.pending);
    }
    int summaries = 0;
    for (const auto& line : logs) {
        CHECK(line.find("Self-test") == std::string::npos);
        if (line.find("Performance ") == 0 && line.find("50.0 FPS") != std::string::npos) {
            CHECK(line.find("solver only") != std::string::npos && line.find("0 columns written") != std::string::npos);
            CHECK(line.find("0 tile updates across 0 writing ticks") != std::string::npos);
            ++summaries;
        }
    }
    CHECK(summaries >= 3);
    values.erase("self test");
    values.erase("solver only");
    leaving(site);
    session_ = online = false;
    player = 0;
    begin();
    CHECK(!session->solverOnly);
    const auto deadline = GetTickCount64() + patience;
    for (int i = 0; !writes; ++i) {
        CHECK(GetTickCount64() < deadline);
        turn();
        if (i % 12 == 0) Sleep(1);
    }
    CHECK(session->columnsWritten && session->writeMs > 0);
}

void solo(Water& water, const std::vector<Cell>& first) {
    begin();
    CHECK(shown[2]);
    // A short warmup can finish between two calls to Tick.
    progress(*session, Stage::Settling);
    CHECK(shown[3]);
    const int cards = shown[1] + shown[2] + shown[3];
    turn();
    CHECK(cards == shown[1] + shown[2] + shown[3]);
    CHECK(renderBudget.cap == FrameBudget::defaultCap && session->gpuPercent == FrameBudget::initial);
    values["gpu budget"] = "25";
    readSettings();
    CHECK(renderBudget.cap == 25 && session->gpuPercent == 25);
    values["gpu budget"] = "0";
    readSettings();
    CHECK(renderBudget.cap == FrameBudget::defaultCap);
    values.erase("gpu budget");
    CHECK(rebuilds >= blocksAcross * blocksAcross);
    if (std::thread::hardware_concurrency() >= 8) CHECK(together > 1);
    packed();
    const auto played = run(water, 1200);
    inspect(first, played.t);
    CHECK(played.t.cut > 230);
    for (const auto& l : logs)
        if (l.find("Original rivers: found") != std::string::npos) { std::printf("  %s\n", l.c_str()); break; }

    // Off: the water drops what it carries, the mod writes it, and then no more writes and the threads are gone.
    int worst = 0;
    settled(first, unload(worst));
    CHECK(!on && !session);
    int before = writes;
    for (int i = 0; i < 600; ++i) turn();
    CHECK(writes == before && !holding);

    // The next start finds the saved copies of the original map and its rivers.
    begin();
    CHECK(std::any_of(logs.begin(), logs.end(), [](const std::string& l) { return l.find("from the saved copy") != std::string::npos; }));
    CHECK(session->riversCached);
    detach();
    ready = true, on = false;

    // Erosion stays off on sites that the game frees through other calls.
    sessionSite = [](uintptr_t) { return false; };
    key = true;
    turn();
    CHECK(!on && !session);
    sessionSite = [](uintptr_t) { return true; };

    // Leaving the site, or a loading screen, stops it at once.
    begin();
    memory[0x163BA] = 1;
    before = writes;
    turn();
    CHECK(!on && !session && writes == before);
    memory[0x163BA] = 0;
    turn();
    CHECK(!session);
    // A live update ends the threads even in the middle of reading the original map.
    clearSaves();
    key = true;
    turn();
    turn();
    CHECK(session && session->stage == Stage::Rebuilding);
    detach();
    CHECK(!session && !holding);
    // The game freeing the site ends the builders first, even in the middle of the map.
    ready = true, on = false;
    clearSaves();
    key = true;
    turn();
    CHECK(session && session->stage == Stage::Rebuilding);
    Teardown<0>(site, 0, 0, 0);
    CHECK(!session && !on && !holding && freed == site);
}

void guest(Water& water) {
    player = 2, session_ = 1, online = true;
    net.open(false, N, blocksAcross, blocksAcross * blocksAcross);
    auto& host = net.join(0, true, 0, ground);
    // The river's banks stay damp: the game marks 400 columns there every step, without a real change.
    const auto rain = [] {
        for (int z = 200; z < 300; ++z)
            for (int x = 172; x < 176; ++x) net.mark(uint32_t(at(z, x)));
    };
    // Every 20 seconds the player digs 2,000 columns at once on dry land. Count the steps until the host has them all.
    int dug = 0, digStep = 0, slowest = 0;
    long long waited = 0;
    int digs = 0;
    const auto dig = [&] {
        if (net.step % 1200 == 0) {
            digStep = net.step, dug = 1;
            for (int z = 100; z < 150; ++z)
                for (int x = 440; x < 480; ++x) ground[at(z, x)].moisture ^= 0x4000, net.mark(uint32_t(at(z, x)));
        }
        if (!dug) return;
        for (int b = 3; b < 5; ++b)
            for (int x = 13; x < 15; ++x)
                if (host.queue.count(b * blocksAcross + x)) return;
        if (net.step == digStep) return;
        dug = 0, waited += net.step - digStep, ++digs, slowest = std::max(slowest, net.step - digStep);
    };
    extra = [&] { rain(), dig(); };
    // How long the same digging takes without erosion.
    for (int i = 0; i < 7200; ++i) turn();
    const double alone = double(waited) / digs;
    waited = digs = slowest = 0;
    auto start = ground;
    begin();
    session->link.sent = session->ticks = 0;
    const auto played = run(water, 1200);
    inspectQueue("eroding");
    std::printf("  at most %d columns written in one second. Digging reaches the host after %.2f s, %.2f s without erosion\n", played.worst,
                double(waited) / digs / 60, alone / 60);
    inspect(start, played.t);
    CHECK(played.worst <= mostPerSecond && played.t.cut > 230);
    CHECK(double(waited) / digs < alone + 30);

    // The connection drops: no writes until it is back.
    host.queue.clear();
    extra = {};
    auto away = std::move(net.players);
    net.players.clear(), net.publish();
    turn(), turn();
    int before = writes;
    for (int s = 0; s < 30; ++s) {
        for (int i = 0; i < 60; ++i) turn();
        Sleep(4);
    }
    CHECK(writes == before);
    net.players = std::move(away);
    net.players[0].ground = ground;  // The host sends the whole site again.
    net.publish();

    // On again while the soil is still being written: erosion carries on, with clear water.
    key = true;
    turn();
    for (int i = 0; session->stage != Stage::Unloading; ++i) {
        turn();
        if (i % 60 == 0) Sleep(1);
        CHECK(i < 100000 && session);
    }
    key = true;
    turn();
    CHECK(on && session && !session->unloading());
    for (int i = 0; session->stage != Stage::Running; ++i) {
        turn();
        if (i % 60 == 0) Sleep(1);
        CHECK(i < 100000 && session);
    }
    run(water, 120);
    CHECK(session->report().water > .1);
    int worst = 0;
    settled(start, unload(worst));
    std::printf("  settling took %d s, at most %d columns in one second\n", unloadSeconds, worst);
    CHECK(worst <= mostPerSecond);
    same(net.players[0]);
    drain();
}

void hosting(Water& water, const std::vector<Cell>& first) {
    session_ = 1, online = true;
    net.open(true, N, blocksAcross, blocksAcross * blocksAcross);
    begin();
    // Nobody has joined, so nothing holds the mod back. Then two players come. One is still loading at first.
    const auto alone = run(water, 200);
    auto& one = net.join(1, false, 32, ground);
    one.loading = true, net.publish();
    run(water, 20);
    CHECK(!session->link.limited);
    one.ground = ground, one.loading = false;
    net.join(2, false, 32, ground);
    net.most = 0;
    turn();
    CHECK(session->link.limited);
    // Eight blocks of damp ground keep themselves in both queues.
    extra = [] {
        for (int b = 0; b < 8; ++b) net.mark(uint32_t(at(40, b * 32 + 5)));
    };
    session->link.sent = session->ticks = 0;
    const auto played = run(water, 980);
    inspectQueue("eroding for two players");
    std::printf("  at most %d columns in one second alone, %d with players\n", alone.worst, played.worst);
    inspect(first, played.t);
    CHECK(played.worst <= mostPerSecond && played.t.cut > 230 && net.most <= 32);
    int worst = 0;
    settled(first, unload(worst));
    std::printf("  settling took %d s, at most %d columns in one second\n", unloadSeconds, worst);
    CHECK(worst <= mostPerSecond);
    for (const auto& p : net.players) same(p);
    drain();
}

// At the highest speed, the soil still balances and the limits still hold. Three minutes in, the water carries more soil
// than its channel has room for. Most of it is on loan (see loan.h), so stopping leaves nothing to the river.
void fastest(Water& water, const std::vector<Cell>& first) {
    values["speed"] = "10000";
    begin();
    CHECK(session->speed == 10000 && session->live().limit == 3);
    // Two seconds of time lapse can change a 200 m reach of a 20 m channel
    // (64,000 columns). Avoid forcing whole blocks to wait for the next solve.
    CHECK(session->columnsPerSecond() * defaults().tick >= 64000);
    const auto played = run(water, 180);
    inspect(first, played.t, 10. / 180);
    CHECK(played.t.cut > 400 && played.t.water < .05 * played.t.cut);
    int worst = 0;
    const auto t = unload(worst);
    settled(first, t);
    CHECK(worst <= 62000 && played.worst <= 62000);
    std::printf("  thickest layer during stop %.3f m in %d s\n", largestLayer, unloadSeconds);
    // Don't put a cliff at the edge of an 8 m block while its neighbor waits.
    CHECK(largestLayer > 0 && largestLayer < .151f);
}

// Soil has settled where the river leaves the map, and it rises toward the edge except in one narrow gap. The water
// that leaves through the gap wears the whole dam down, and the river takes its soil off the map.
void edge(Water& water) {
    const auto mean = [] {
        double z = 0;
        for (int x = 146; x < 174; ++x) z += ground[at(N - 1, x)].height();
        return z / 28;
    };
    const double clear = mean();
    for (int z = N - 48; z < N; ++z)
        for (int x = 138; x < 182; ++x) {
            const float rise = .5f * float(z - (N - 48)) / 47;
            const bool gap = x >= 158 && x < 162 && z == N - 1;
            ground[at(z, x)].thickness[2] += gap ? rise - .05f : rise;
        }
    for (int i = 0; i < 150; ++i) water.step();
    const double dam = mean();
    values["speed"] = "2000", values["recycle"] = "0";
    begin();
    const auto t = run(water, 300).t;
    std::printf("  the river's exit: %.2f m before, %.2f m with the dam, %.2f m after 5 minutes. Off the map: %.0f of %.0f m3\n", clear, dam, mean(), t.left, t.cut);
    CHECK(mean() < clear + .1 && t.left > .1 * t.cut);
    int worst = 0;
    unload(worst);
}

// The soil that leaves the map comes back at the springs. Waiting soil belongs to this visit.
void recycling(Water& water) {
    values["speed"] = "10000";
    begin();
    const auto t = run(water, 300).t;
    std::printf("  cut %.0f m3, settled %.0f, left the map %.0f, came back %.0f, held %.0f\n", t.cut, t.fill, t.left + t.returned, t.returned, t.held);
    CHECK(t.returned > 10 && t.returned < t.left + t.returned);
    CHECK(std::abs(t.held - t.left) < .02);
    int worst = 0;
    const auto off = unload(worst);
    CHECK(off.water < .01 && std::abs(off.cut - off.fill - off.left - off.balance) < .02);

    // Restarting during this visit preserves soil even with recycling off.
    values["recycle"] = "0";
    begin();
    const auto next = run(water, 12).t;
    // Deposits that the game refused at the stop wait there too.
    const double saved = off.left + off.balance;
    std::printf("  saved %.1f m3 at the stop, and read %.1f on restart\n", saved, next.held - next.left);
    CHECK(off.left > 1 && next.returned == 0);
    CHECK(std::abs(next.held - next.left - saved) < .1);
    auto stop = unload(worst);

    // A new visit to the same ground finds the soil that waited there, in every mode.
    for (const char* mode : {"solo", "host", "guest"}) {
        leaving(site);
        player = std::string(mode) == "guest" ? 2 : 0;
        online = std::string(mode) != "solo";
        session_ = online;
        if (online) net.open(player == 0, N, blocksAcross, blocksAcross * blocksAcross);
        if (player) net.join(0, true, 0, ground);
        begin();
        const auto first = run(water, 12).t;
        std::printf("  %s new visit read %.1f m3 of %.1f\n", mode, first.held - first.left, stop.held + stop.balance);
        CHECK(std::abs(first.held - first.left - stop.held - stop.balance) < .1);
        const auto paused = unload(worst);
        CHECK(paused.held + paused.balance > .2);
        begin();
        const auto resumed = run(water, 12).t;
        CHECK(std::abs(resumed.held - resumed.left - paused.held - paused.balance) < .1);
        stop = unload(worst);
    }
    leaving(site);
    player = 0, session_ = 0, online = false;

    // In another world, the river on this map wore a third less. It gets back what that ground lost.
    const auto here = ground;
    double less = 0;
    for (int i = 0; i < int(ground.size()); ++i)
        if (const float worn = untouched[i].height() - ground[i].height(); worn > .02f) ground[i].thickness[2] += worn / 3, less += worn / 48;
    begin();
    const auto world = run(water, 12).t;
    std::printf("  another world read %.1f m3 of %.1f\n", world.held - world.left, stop.held + stop.balance - less);
    CHECK(less > 10 && std::abs(world.held - world.left - (stop.held + stop.balance - less)) < .05 * less);
    leaving(site);
    ground = here;
    begin();
    const auto back = run(water, 12).t;
    CHECK(std::abs(back.held - back.left - stop.held - stop.balance) < .1);
    leaving(site);

    // Another save of the same map lost no soil, so it gets none.
    ground = untouched;
    begin();
    const auto other = run(water, 12).t;
    CHECK(std::abs(other.held - other.left) < .1);
    unload(worst);
}

namespace erosion {
// Split a job across two ticks. The first cut exposes a dry bank across a 32-column boundary.
void testNativeWrites() {
    static std::vector<uint32_t> order;
    Engine recording = engine;
    recording.ground.set = [](uintptr_t g, const gt::earth::Address* a, const Cell* c) {
        order.push_back(a->index);
        engine.ground.set(g, a, c);
    };
    VisitSoil visit;
    Session s(site, 0, recording, Recipe{}, L"", visit, true);
    CHECK(WaitForMultipleObjects(DWORD(s.builders.size()), s.builders.data(), TRUE, patience) == WAIT_OBJECT_0);
    CHECK(s.restored && s.ground.native && s.frame.dx == .25f);
    s.stage = Stage::Running;
    s.link.limited = true;  // Give each tick an exact column limit, independent of the clock.
    constexpr int row = 264;
    World w(N, N);
    std::vector<int> busy(s.ground.blocks());
    std::deque<Sample> batch;
    const auto block = [&](int x) { return row / 8 * s.blocksX + x / 8; };
    const auto plan = [&](int x, float change, bool wet = true) {
        if (s.jobs.empty() || s.jobs.back().block != block(x)) s.jobs.emplace_back().block = block(x);
        auto& job = s.jobs.back();
        job.changed |= 1ull << (x % 8);
        job.change[x % 8] = change;
        ++busy[job.block];
        depth[at(row, x)] = wet ? .125f : 0.f;
        const int i = w.at(row, x);
        w.f[Z][i] = ground[at(row, x)].height();
        w.f[ACC][i] = change;
        if (change > 0) w.f[DEP][i] = change;
    };
    ground[at(row, 31)].base = ground[at(row, 32)].base - .015625f;
    plan(32, -.0625f);
    plan(33, .03125f);
    plan(31, -.03125f, false);
    s.jobs.back().shape[7].failurePath = 1 << 2;  // One step east to column 32.
    plan(8, .0625f);
    plan(40, -.03125f);
    plan(64, .0625f, false);  // A dry tile with no room for a deposit.
    const auto before = ground;
    s.link.room = 1;
    s.write(1. / 60);
    CHECK(s.inbox.empty() && s.answer.asked == 1 && busy[block(32)] == 2);
    CHECK(s.columnsWritten == 1 && s.report().cut == .0625 / 16 && s.report().fill == 0);
    CHECK(s.writingTicks == 1 && s.tilesWritten == 1);
    s.link.room = 5;
    s.write(1. / 60);
    CHECK(s.inbox.size() == 5 && s.inbox.front().asked == 3 && s.inbox.back().made[0] == 0);
    CHECK(s.columnsWritten == 5 && order.size() == 5);
    CHECK(s.writingTicks == 2 && s.tilesWritten == 3);  // Tiles 1, then 1 and 0. Tile 2 refused its fill.
    CHECK(s.report().cut == .125 / 16 && s.report().fill == .09375 / 16);
    s.take(w, batch, busy, 1);
    size_t n = 0;
    for (int x : {32, 33, 31, 8, 40}) {
        const auto j = at(row, x);
        const int i = w.at(row, x);
        CHECK(order[n++] == j && !busy[block(x)] && !w.f[ACC][i]);
        CHECK(w.f[Z][i] == ground[j].height() && w.f[MOVED][i] == ground[j].height() - before[j].height());
    }
    CHECK(!busy[block(64)] && !std::memcmp(&ground[at(row, 64)], &before[at(row, 64)], sizeof(Cell)));
    CHECK(w.f[ACC][w.at(row, 64)] == .0625f && w.f[MOVED][w.at(row, 64)] == 0);
    // An unreadable column must replace any previous survey in this slot.
    Sample survey;
    s.ground.inspect(block(32), 0, survey);
    CHECK(survey.spot[0].z != offMap);
    auto& base = ground[at(row, 32)].base;
    const float saved = std::exchange(base, NAN);
    s.ground.inspect(block(32), 1, survey);
    base = saved;
    CHECK(survey.spot[0].z == offMap && survey.spot[0].shut == lockedCell && !survey.spot[0].available);
    std::puts("native writes preserved the partial job, bank contact, refused fill and exact volumes");
}

// Stop with a whole job queued at 1 m or a partially written job at 25 cm.
void testQueuedDeposits(bool native) {
    static float peak;
    Engine recording = engine;
    recording.ground.set = [](uintptr_t g, const gt::earth::Address* a, const Cell* c) {
        peak = std::max(peak, c->height() - ground.at(a->index).height());
        engine.ground.set(g, a, c);
    };
    VisitSoil visit;
    Session s(site, 0, recording, Recipe{}, L"", visit, native);
    CHECK(WaitForMultipleObjects(DWORD(s.builders.size()), s.builders.data(), TRUE, patience) == WAIT_OBJECT_0);
    CHECK(s.restored && s.ground.native == native);
    s.stage = Stage::Running;
    s.link.limited = true;
    const int span = native ? 1 : 4, row = native ? 288 : 256, col = 32;
    World w(N / span, N / span);
    Params p = defaults();
    p.dx = s.frame.dx;
    const int i = w.at(row / span, col / span);
    for (int k = 0; k < 2; ++k) {
        w.f[Z][i + k] = ground[at(row, col + k * span)].height();
        w.f[SEEN][i + k] = 1.f;
        w.f[ACC][i + k] = w.f[DEP][i + k] = .4f;
        // A dry strip forces the second 1 m cell to spread its lift over only 12 columns.
        for (int r = 0; r < span; ++r) {
            const bool dry = !native && k == 1 && r == 0;
            for (int c = 0; c < span; ++c) depth[at(row + r, col + k * span + c)] = dry ? 0.f : 1.f;
        }
    }
    std::vector<int> busy(s.ground.blocks()), ending;
    std::vector<std::pair<float, int>> score{{1.f, i}};
    std::vector<Job> out;
    std::deque<Sample> replies;
    s.choose(w, p, score, busy, out);
    CHECK(s.jobs.size() == 1 && s.jobs.front().changed == 3);
    if (native) {
        peak = 0;
        s.link.room = 1;
        s.write(1. / 60);
        CHECK(s.inbox.empty() && std::abs(peak - .4f) < 1e-5f);
    }
    s.unload(true);
    if (!native) s.begin(w, p, busy, ending);
    int passes = 0;
    do {
        CHECK(++passes <= 4);
        peak = 0;
        s.link.room = Link::perSend;
        s.write(1. / 60);
        // The game can write before the worker sees the stop request.
        if (native && passes == 1) s.begin(w, p, busy, ending);
        CHECK(s.inbox.size() == 1);
        s.take(w, replies, busy, 1);
        std::printf("  %g m grid, queued deposit pass %d, peak %.6f m\n", p.dx, passes, peak);
        CHECK(peak > 0 && peak <= .15001f);
        CHECK(replies.front().made[1] <= .12001f);
        if (!native) CHECK(replies.front().made[0] <= .12001f);
    } while (!s.flush(w, p, busy, ending));
    CHECK(passes == 4 && std::abs(s.report().fill - .8 * p.dx * p.dx) < 1e-5);
    for (int j : {i, i + 1}) CHECK(std::abs(w.f[ACC][j]) < 1e-5f && std::abs(w.f[MOVED][j] - .4f) < 1e-5f);
}

// Drive the two halves of shutdown separately. No GPU or wall clock controls when a reply arrives.
void testNativeShutdown() {
    VisitSoil visit;
    Session s(site, 0, engine, Recipe{}, L"", visit, true);
    CHECK(WaitForMultipleObjects(DWORD(s.builders.size()), s.builders.data(), TRUE, patience) == WAIT_OBJECT_0);
    CHECK(s.restored && s.ground.native);
    World w(N, N);
    const Params p = defaults();
    std::vector<int> busy(s.ground.blocks()), ending;
    std::deque<Sample> replies;

    // Only 2 cm of a 10 cm deposit rises past the original grade.
    // The solver knows the actual depth until the player digs it away.
    const int patch = w.at(0, 0);
    w.f[DEP][patch] = .10f;
    w.f[DEPS][patch] = .025f;
    auto& survey = s.inbox.emplace_back();
    survey.detail = true;
    survey.spot[0].room = .02f;
    survey.spot[0].available = .40f;
    s.take(w, replies, busy, 1);
    CHECK(w.f[DEP][patch] == .10f && w.f[DEPS][patch] == .025f);
    auto& dug = s.inbox.emplace_back();
    dug.detail = true;
    dug.spot[0].room = dug.spot[0].available = .02f;
    s.take(w, replies, busy, 1);
    CHECK(std::abs(w.f[DEP][patch] - .02f) < 1e-6f && std::abs(w.f[DEPS][patch] - .005f) < 1e-6f);
    s.inbox.emplace_back().detail = true;
    s.take(w, replies, busy, 1);
    CHECK(!w.f[DEP][patch] && !w.f[DEPS][patch]);

    // 28,800 half-millimeter films total 0.9 cubic meters. No individual column can accept one.
    for (int r = 8; r < 80; ++r)
        for (int c = 8; c < 408; ++c) {
            const int i = w.at(r, c);
            w.f[Z][i] = ground[at(r, c)].height();
            w.f[SEEN][i] = .1f;
            w.f[DEP][i] = w.f[ACC][i] = thin;
            w.f[DEPS][i] = .25f * thin;
        }
    s.begin(w, p, busy, ending);
    CHECK(s.report().queued == 0 && std::abs(s.report().pending - .9) < 1e-6);
    CHECK(s.flush(w, p, busy, ending));
    CHECK(s.jobs.empty() && s.report().columns == 0 && s.report().queued == 0);
    s.saveSoil(w);
    CHECK(visit.entries.size() == 1 && std::abs(visit.entries[0].sand + visit.entries[0].mud - .9) < 1e-6);
    CHECK(std::abs(visit.entries[0].sand - .225) < 1e-6 && std::abs(visit.entries[0].mud - .675) < 1e-6);

    // A refusal can move a deposit one cell further down a wet channel on every pass.
    constexpr int row = 268;  // A sandy bed that accepts both cuts and fills.
    for (int c = 8; c < 108; ++c) {
        const int i = w.at(row, c);
        w.f[Z][i] = ground[at(row, c)].height();
        w.f[SEEN][i] = depth[at(row, c)] = .1f;
    }
    const int first = w.at(row, 8);
    w.f[DEP][first] = w.f[ACC][first] = .01f;
    const auto answer = [&] {
        for (int n = 0; n < 100 && s.inbox.empty(); ++n) s.write(1. / 60);
        CHECK(!s.inbox.empty());
        s.take(w, replies, busy, 1);
    };
    s.begin(w, p, busy, ending);
    refusing = true;
    int rounds = 0;
    while (!s.flush(w, p, busy, ending)) {
        CHECK(++rounds <= 2);
        if (rounds == 2) CHECK(w.f[ACC][first + 1] > thin);
        // A delayed write must neither count as a refusal nor let the worker finish early.
        for (int n = 0; n < 12; ++n) CHECK(!s.flush(w, p, busy, ending));
        answer();
    }
    refusing = false;
    CHECK(rounds == 2 && !writes);
    s.saveSoil(w);
    CHECK(std::abs(visit.entries[0].sand + visit.entries[0].mud - (.9 + .01 / 16)) < 1e-6);

    // On a later stop, retry the blocked fill. A 0.25 mm cut and a 0.75 mm rise are both valid.
    w.f[ACC][first + 3] = -.00025f;
    w.f[DEP][first + 4] = w.f[ACC][first + 4] = .00075f;
    s.begin(w, p, busy, ending);
    CHECK(!s.flush(w, p, busy, ending));
    answer();
    CHECK(s.report().cut > 0);
    CHECK(s.report().fill > .01 / 16);
    CHECK(writes == 3);
    CHECK(s.flush(w, p, busy, ending));
    std::puts("native shutdown preserved 0.9 m3 of films and stopped after two refusals");

    // Productive deposits can need more than 16 full lifts.
    const int deep = w.at(280, 200);
    w.f[Z][deep] = ground[at(280, 200)].height();
    w.f[SEEN][deep] = depth[at(280, 200)] = 3.f;
    w.f[DEP][deep] = w.f[ACC][deep] = 2.16f;
    s.begin(w, p, busy, ending);
    rounds = 0;
    while (!s.flush(w, p, busy, ending)) {
        CHECK(++rounds <= 18);
        answer();
    }
    CHECK(rounds == 18 && std::abs(w.f[ACC][deep]) <= thin);

    // A 4 mm rise in one column writes 0.00025 m3 per reply. The old scheduler
    // still had 2.445 of 2.450 m3 waiting after 20 replies.
    for (int r = 8; r < 198; ++r)
        for (int c = 8; c < 418; ++c) {
            const int i = w.at(r, c);
            w.f[DEP][i] = w.f[ACC][i] = thin;
        }
    const int shallow = w.at(280, 80);
    w.f[Z][shallow] = ground[at(280, 80)].height();
    w.f[SEEN][shallow] = depth[at(280, 80)] = .004f;
    w.f[DEP][shallow] = w.f[ACC][shallow] = .24f;
    // Another fill keeps seeking fresh cells on a recently dried bank.
    for (int c = 8; c < 108; ++c) {
        const int i = w.at(300, c);
        w.f[Z][i] = ground[at(300, c)].height();
        w.f[SEEN][i] = .1f;
    }
    w.f[DEP][w.at(300, 8)] = w.f[ACC][w.at(300, 8)] = .01f;
    s.begin(w, p, busy, ending);
    const auto start = s.report();
    CHECK(std::abs(start.pending - 2.45) < 1e-5);
    CHECK(start.columns > 0 && std::abs(start.queued - .25 / 16) < 1e-7);
    rounds = 0;
    while (!s.flush(w, p, busy, ending)) {
        CHECK(++rounds <= Relief::lastPasses);
        const auto active = s.report();
        CHECK(active.columns > 0 && active.queued > 0 && active.queued <= start.queued);
        answer();
    }
    const auto done = s.report();
    CHECK(done.columns == 0 && done.queued == 0 && done.pending > 2.44);
    // The earlier quarter-millimeter cut can leave a rounding residual in its column.
    CHECK(done.pendingCuts == std::max(0.f, -w.f[ACC][first + 3]) / 16);
    CHECK(std::abs(done.pendingFills - 2.446) < 1e-5);
    const double written = done.fill - start.fill;
    CHECK(rounds == Relief::lastPasses && std::abs(written - .004) < 1e-5);
    s.saveSoil(w);
    CHECK(std::abs(visit.entries[0].sand + visit.entries[0].mud + written - 2.45) < 1e-5);
    std::printf("  %d replies applied %.6f m3 and retained %.6f m3\n", rounds, written, done.balance);

    // A second shallow fill doubles the total per reply but each still advances only 4 mm.
    w.f[Z][shallow + 1] = ground[at(280, 81)].height();
    w.f[SEEN][shallow + 1] = depth[at(280, 81)] = .004f;
    w.f[DEP][shallow + 1] = w.f[ACC][shallow + 1] = .24f;
    s.begin(w, p, busy, ending);
    rounds = 0;
    while (!s.flush(w, p, busy, ending)) {
        CHECK(++rounds <= Relief::lastPasses);
        answer();
    }
    CHECK(rounds == Relief::lastPasses && std::abs(s.report().fill - done.fill - .008) < 1e-5);
}
}  // namespace erosion

// The river falls while its soil settles, and then the dry ground refuses the changes planned for it. A slow link spreads
// those refusals over a minute, so some of them always wait for another try. That must not hold the session open.
void refusals(Water& water) {
    values["speed"] = "10000";
    player = 2, session_ = 1, online = true;
    net.open(false, N, blocksAcross, blocksAcross * blocksAcross);
    net.join(0, true, 0, ground);
    begin();
    run(water, 180);
    refusing = true;
    key = true;
    turn();
    int step = 0;
    for (; session; ++step) {
        net.down = step % 200 != 0;
        turn();
        if (step % 15 == 0) Sleep(1);
        CHECK(step < 60 * 300);
    }
    refusing = net.down = false;
    const double kept = ended.water + ended.balance;
    std::printf("  ended after %d s with %.1f m3 refused. %.1f m3 of soil remains for this visit\n", step / 60, ended.pending, kept);
    CHECK(ended.pending > 10);
}

#ifdef RAK_EROSION_CUDA
// ---- The time lapse computes the water by itself, and the game's ground follows it.
bool logged(const char* text) {
    return std::any_of(logs.begin(), logs.end(), [&](const std::string& l) { return l.find(text) != std::string::npos; });
}
void untilRunning() {
    const auto deadline = GetTickCount64() + patience;
    for (int i = 0; !session || session->stage != Stage::Running; ++i) {
        CHECK(on && GetTickCount64() < deadline);
        turn();
        if (i % 20 == 0) Sleep(1);
    }
    turn();
}
int busiest = 0;  // Most columns written in a second.
// Columns at the map's edge or within 4 m of a spring that the river cut into the original ground.
int undermined(const std::vector<Cell>& first) {
    int count = 0;
    for (int z = 0; z < N; ++z)
        for (int x = 0; x < N; ++x) {
            bool kept = z < 4 || x < 4 || z >= N - 4 || x >= N - 4;
            for (const auto& o : outlets) kept |= (z - o.z + Z0) * (z - o.z + Z0) + (x - o.x + X0) * (x - o.x + X0) <= 256;
            const float h = ground[at(z, x)].height();
            count += kept && h < first[at(z, x)].height() - .001f && h < untouched[at(z, x)].height() - .001f;
        }
    return count;
}
// Play at up to about twice the normal speed until `ready`. The measurement of the springs' sand runs between the river's
// updates, so `share` leaves it the time that it has in play. That can take almost a minute.
template <class Ready> void play(Water& water, Ready ready, bool share = true) {
    const auto deadline = GetTickCount64() + (share ? 4 : 1) * patience;
    for (int s = 0; !ready(); ++s) {
        const int before = writes;
        const auto began = GetTickCount64();
        for (int i = 0; i < 60 && session; ++i) {
            turn();
            if (i % 2) Sleep(1);
        }
        busiest = std::max(busiest, writes - before);
        while (share && session && session->measuringSand && GetTickCount64() - began < 1000) Sleep(5);
        if (s % 2) water.step();
        CHECK(GetTickCount64() < deadline);
    }
}
// The soil that waits belongs to a save. Only the river and `dig` moved the ground since `first`, so the ground in a save
// tells how much waits. Starts and ends while the river runs.
void reloads(Water& water, const std::vector<Cell>& first) {
    const auto on_ = [&](float days) { const float from = session->riverDays; play(water, [&] { return session->riverDays >= from + days; }); };
    double dug = 0;  // By players, in the ground that is loaded.
    const auto dig = [&](int z0, float deep) {
        for (int z = z0; z < z0 + 40; ++z) for (int x = 300; x < 340; ++x) ground[at(z, x)].thickness[2] -= deep, dug += deep / 16;
    };
    const auto load = [&](const std::vector<Cell>& save, const char* what, bool digs = false) {
        leaving(site);
        CHECK(!session && visitSoil.entries.empty());
        ground = save;
        if (digs) dig(400, 1);  // Before erosion starts.
        const auto loaded = ground;
        begin();
        renderBudget.percent = 100;
        double waits = 0;
        for (const auto& e : visitSoil.entries) waits += e.sand + e.mud;
        const double lost = missing(first, loaded) - dug;
        std::printf("  %s: the ground lost %.1f m3, and %.1f waits\n", what, lost, waits);
        CHECK(std::abs(waits - lost) < .002 * std::abs(lost) + .2);
    };
    // At the usual flow, the channel soon settles. A flood keeps it moving.
    const auto springs = outlets;
    for (size_t k = 4; k < outlets.size(); ++k) outlets[k].rate *= 4;
    table(0x244C0, outlets);
    water.run();
    // The game saves while the river runs, and the river runs on.
    const auto early = saveGame();
    on_(.3f);
    const auto late = saveGame();
    on_(.3f);
    CHECK(missing(first, early) > 10 && std::abs(missing(first, late) - missing(first, early)) > 10);
    load(late, "saved while the river ran");
    on_(.2f);
    load(early, "an older save");
    on_(.2f);
    load(early, "the same save again, with some digging", true);
    dug = 0;
    // The river runs on while the game writes the file.
    load(late, "back to the last save");
    on_(.5f);
    const auto slow = ground;
    CHECK(std::abs(missing(first, slow) - missing(first, late)) > 1);
    on_(.05f);
    const auto then = saveGame();
    double moved = 0;
    for (size_t i = 0; i < ground.size(); ++i) moved += std::abs(then[i].height() - slow[i].height()) / 16;
    on_(.2f);
    std::printf("  the river moved %.1f m3 while the game wrote a save\n", moved);
    CHECK(moved > 1);
    load(slow, "a save that took a while");
    on_(.2f);
    load(early, "an older save once more");
    // Erosion stops, a player digs, and then the game saves.
    int worst = 0;
    unload(worst);
    dig(300, .5f);
    load(saveGame(), "saved after a stop and some digging");
    dug = 0;
    // The game closes without a save, so the player gets the last one.
    on_(.2f);
    load(late, "back to an old save");
    // Before the first erosion, nothing waits.
    load(first, "from before the river ran");
    outlets = springs, table(0x244C0, outlets);
    water.run();
}
// Cubic meters that the map's own river (left) or the channel that players dug (right) lost since `was`.
double lostBeside(bool own, const std::vector<Cell>& was) {
    double lost = 0;
    for (int z = 0; z < N; ++z)
        for (int x = own ? 120 : 330; x < (own ? 200 : 374); ++x) lost += std::max(0.f, was[at(z, x)].height() - ground[at(z, x)].height()) / 16;
    return lost;
}
void timeLapse(Water& water, const std::vector<Cell>& first) {
    values["speed"] = "5000", values["gpu budget"] = "100", values["25 cm grid"] = "0";
    begin();
    renderBudget.percent = 100;  // No player waits for a frame here.
    turn();
    CHECK(session->lapse && session->backend == 3 && !session->live().native && session->recycle);
    CHECK(logged("time lapse on CUDA at 1 m"));
    // Players dug a channel here, so the mod measures the springs' sand on a copy of the original map. The river runs on.
    play(water, [] { return session->riverDays >= .3; });
    CHECK(session->bedSpeed == 10 && session->measuringSand && clockCards);
    play(water, [] { return !session->measuringSand; });
    const float known = session->riverDays;
    play(water, [&] { return session->riverDays >= known + .2; });
    CHECK(session->bedSpeed == 10);
    std::printf("  river day %.2f, %.0f times real time, at most %d columns a second\n", session->riverDays.load(), session->pacedSpeed.load(), busiest);
    int saved = 0;
    WIN32_FIND_DATAW found;
    if (HANDLE h = FindFirstFileW((saves + L"\\*.supply").c_str(), &found); h != INVALID_HANDLE_VALUE) {
        do ++saved;
        while (FindNextFileW(h, &found));
        FindClose(h);
    }
    CHECK(saved >= 1);

    // While the river runs, everything that left waits to come back, even where the border wore down and became a way out.
    const auto running = session->report();
    std::printf("  %.1f m3 is off the map, and %.1f of it waits\n", running.left, running.held);
    CHECK(running.left > 10 && std::abs(running.held - running.left) < .002 * running.cut + .05);

    // Off: the mod writes the rest of the bed. The soil in the water goes with the water.
    int worst = 0;
    const auto t = unload(worst);
    // The map's own river has run there for ages, so its usual water moves next to nothing. The new channel wears.
    const double own = lostBeside(true, first), dugOne = lostBeside(false, first);
    std::printf("  the map's own river lost %.1f m3, and the channel that players dug %.1f\n", own, dugOne);
    CHECK(own < 2 && dugOne > 100);
    CHECK(!session && logged("Net fill pending") && logs.back().find("The rivers aged") != std::string::npos);
    double cut = 0, fill = 0;
    int under = 0;
    for (size_t i = 0; i < ground.size(); ++i) {
        const float h = ground[i].height(), d = h - first[i].height();
        (d < 0 ? cut : fill) += std::abs(d) / 16;
        const int z = int(i / N), band = z / 64;
        under += d < -.001f && (h < std::max(untouched[i].height() - 10, ground[i].base + .3f) - .003f || band == 1 || band == 2);
        CHECK(std::isfinite(h) && ground[i].base == first[i].base);
    }
    const double balance = t.cut - t.fill - t.left - t.water - t.balance;
    std::printf("  cut %.1f m3, settled %.1f, left %.1f, the springs brought %.1f, not written %.2f, balance %.3f, off in %d s\n",
                cut, fill, t.left, t.returned, t.pending, balance, unloadSeconds);
    CHECK(cut > 100 && fill > 1 && t.returned > 0 && !under && !lockedWrites && !undermined(first));
    CHECK(std::abs((cut - fill) - (t.cut - t.fill)) < .05);
    CHECK(std::abs(balance) < .002 * t.cut + .05);
    CHECK(t.water < .01 && t.pending < std::max(1., .02 * cut));
    // Everything that left the map waits to come back.
    CHECK(std::abs(t.held - t.left) < .002 * t.cut + .05);

    // The next start knows the springs' sand, and the waiting soil is still there.
    begin();
    play(water, [] { return session->riverDays >= .1; });
    CHECK(session->bedSpeed == 10 && !session->measuringSand);
    play(water, [] { return session->report().returned > 0; });
    const auto next = session->report();
    std::printf("  %.1f m3 waited at the stop, and %.1f after the restart\n", t.held + t.balance, next.held - next.left);
    CHECK(t.held > 10 && std::abs(next.held - next.left - t.held - t.balance) < .002 * t.cut + .1);
    reloads(water, first);
    // A slower bed needs its own measurement.
    values["speed"] = "1000";
    play(water, [] { return session->measuringSand.load(); });
    CHECK(session->bedSpeed == 10);
    values["speed"] = "5000";
    play(water, [] { return !session->measuringSand; });
    // So does a map with another set of springs. With the first set back, the mod remembers.
    const auto springs = outlets;
    outlets.resize(4), table(0x244C0, outlets);
    play(water, [] { return session->measuringSand.load(); });
    outlets = springs, table(0x244C0, outlets);
    play(water, [] { return !session->measuringSand; });

    // The river of the time lapse is far ahead of the game's own water. When a player opens the springs, the flood digs only
    // where the player sees it. At first, the game's water doesn't rise, neither on dry ground nor in the riverbed.
    for (auto& o : outlets) o.rate *= 40;
    table(0x244C0, outlets);
    play(water, [&, from = session->riverDays.load()] { return session->riverDays > from + .1; });  // Earlier cuts are still landing.
    const auto was = ground;
    const auto changed = [&] {
        int count = 0;
        for (size_t i = 0; i < ground.size(); ++i) count += std::abs(ground[i].height() - was[i].height()) > .05f;
        return count;
    };
    double from = session->riverDays;
    play(water, [&] { return session->riverDays > from + .5; });
    const int early = changed();
    const double kept = lostBeside(true, was);
    // Then the flood arrives.
    water.run();
    from = session->riverDays;
    play(water, [&] { return session->riverDays > from + .5; });
    std::printf("  a flood changed %d columns before the game's water rose, and %d after\n", early, changed());
    CHECK(early < 200 && kept < 2 && changed() > 1000);
    const double broken = lostBeside(true, was);
    std::printf("  the flood broke %.1f m3 out of the map's own riverbed\n", broken);
    CHECK(broken > 20);
    outlets = springs, table(0x244C0, outlets);
    leaving(site);
}
// The time lapse on the game's own 25 cm columns.
void fineLapse(Water& water, const std::vector<Cell>& first) {
    values["speed"] = "5000", values["gpu budget"] = "100";  // 25 cm is the default.
    begin();
    renderBudget.percent = 100;
    turn();
    CHECK(session->lapse && session->backend == 3 && session->live().native && session->recycle);
    CHECK(logged("time lapse on CUDA at 25 cm"));
    play(water, [] { return session->riverDays >= .3; }, false);
    CHECK(session->bedSpeed == 10);
    std::printf("  river day %.2f, %.0f times real time, at most %d columns a second\n", session->riverDays.load(), session->pacedSpeed.load(), busiest);
    // The springs' soil is measured on 1 m cells, so it doesn't take two days of this river.
    play(water, [] { return !session->measuringSand; });
    std::printf("  the springs' soil was ready on river day %.2f\n", session->riverDays.load());
    CHECK(session->riverDays < 1.5 && !logged("Can't measure the springs' sand"));
    int worst = 0;
    const auto t = unload(worst);
    double cut = 0, fill = 0;
    int under = 0;
    for (size_t i = 0; i < ground.size(); ++i) {
        const float h = ground[i].height(), d = h - first[i].height();
        (d < 0 ? cut : fill) += std::abs(d) / 16;
        const int band = int(i / N) / 64;
        under += d < -.001f && (h < std::max(untouched[i].height() - 10, ground[i].base + .3f) - .003f || band == 1 || band == 2);
        CHECK(std::isfinite(h) && ground[i].base == first[i].base);
    }
    const double balance = t.cut - t.fill - t.left - t.water - t.balance;
    std::printf("  cut %.1f m3, settled %.1f, left %.1f, the springs brought %.1f, not written %.2f, balance %.3f, off in %d s\n",
                cut, fill, t.left, t.returned, t.pending, balance, unloadSeconds);
    std::printf("  the map's own river lost %.1f m3\n", lostBeside(true, first));
    CHECK(lostBeside(true, first) < 2);
    CHECK(cut > 100 && fill > 1 && !under && !lockedWrites && !undermined(first));
    CHECK(std::abs((cut - fill) - (t.cut - t.fill)) < .05);
    CHECK(std::abs(balance) < .002 * t.cut + .05 && t.water < .01 && t.pending < std::max(1., .02 * cut));
    CHECK(std::abs(t.held - t.left) < .002 * t.cut + .05);
    // The same soil waits for a river on the other grid.
    values["25 cm grid"] = "0";
    begin();
    CHECK(session->lapse && !session->live().native);
    double waits = 0;
    for (const auto& e : visitSoil.entries) waits += e.sand + e.mud;
    std::printf("  the ground lost %.1f m3, and %.1f waits for the 1 m grid\n", missing(first, ground), waits);
    CHECK(std::abs(waits - missing(first, ground)) < .002 * cut + .2);
    leaving(site);
}
// A map that nobody has changed, and solvers that fail.
void lapseTrouble(Water& water) {
    ground = untouched;
    turn();
    // In real time, the river moves too.
    values["speed"] = "1", values["gpu budget"] = "100", values["25 cm grid"] = "0";
    begin();
    renderBudget.percent = 100;
    play(water, [] { return session->riverDays > 0; });
    CHECK(session->bedSpeed == 1);
    std::puts("  the river moves at speed 1");
    values["speed"] = "5000";
    leaving(site);

    // The river takes the bed's speed up in steps, and measures its own sand from day 0.75. Once a player digs, that sand
    // doesn't count, so the mod measures on a copy of the original map at once. The river runs on when the card has no
    // room for that.
    // Only a river that the map didn't come with needs the steps.
    const auto own = std::exchange(recipe, {});
    table(0x25A8, recipe);
    turn();
    key = true;
    for (const auto deadline = GetTickCount64() + patience; !session || session->backend != 3; Sleep(1)) {
        CHECK(GetTickCount64() < deadline);
        turn();
    }
    const size_t reserve = std::exchange(lapse::Device::reserve, SIZE_MAX);
    untilRunning();
    renderBudget.percent = 100;
    CHECK(session->bedSpeed <= 1);
    play(water, [] { return session->riverDays >= .1; }, false);
    CHECK(session->bedSpeed == 2 && !logged("Can't measure the springs' sand"));
    for (int z = 300; z < 340; ++z) for (int x = 180; x < 280; ++x) ground[at(z, x)].thickness[2] -= 1;
    play(water, [] { return logged("Can't measure the springs' sand"); }, false);
    CHECK(session->riverDays < .7 && session->backend == 3);
    play(water, [] { return session->riverDays >= .3; }, false);
    CHECK(session->bedSpeed == 5 && session->measuringSand);
    lapse::Device::reserve = reserve;

    std::printf("  without a second river, the bed reached speed %.0f on river day %.2f\n", session->bedSpeed.load(), session->riverDays.load());

    // When the solver fails, the mod writes the rest of the bed, and the next solver takes over.
    values["25 cm grid"] = "1";
    const auto springs = outlets;
    outlets.clear();
    for (int k = 0; k <= lapse::Device::maxSprings; ++k) outlets.push_back({k % 64 * 4 + X0, k / 64 * 4 + Z0, -100002, .001f});
    table(0x244C0, outlets);
    play(water, [] { return !session->lapse; }, false);
    outlets = springs, table(0x244C0, outlets);
    std::printf("  the solver stopped with %.2f m3 not written\n", ended.pending);
    CHECK(logged("too many springs") && ended.cut > 10 && ended.pending < std::max(1., .02 * ended.cut));
    CHECK(session->live().native);
    untilRunning();
    CHECK(session->backend == 1);
    session->backend = -1;
    turn();
    CHECK(session && !session->lapse && !session->live().native);
    leaving(site);
    recipe = own, table(0x25A8, recipe);
    // The settings choose the solver.
    turn();
    struct Choice { const char *lapse, *grid, *gpu; bool lapses, fine; };
    for (const Choice c : {Choice{"1", "1", "1", true, true}, {"1", "0", "1", true, false}, {"0", "1", "1", false, true},
                           {"0", "0", "1", false, false}, {"1", "1", "0", false, false}}) {
        values["time lapse"] = c.lapse, values["25 cm grid"] = c.grid, values["gpu"] = c.gpu;
        key = true;
        turn();
        CHECK(session && session->lapse == c.lapses && session->live().native == c.fine);
        leaving(site);
        turn();
    }
}
#endif

int main(int count, char** words) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (count < 2) {
        const auto start = [&](const char* mode) {
            return _popen(("\"" + std::string(words[0]) + "\" " + mode + " 2>&1").c_str(), "r");
        };
        const auto finish = [](FILE* f) {
            CHECK(f);
            char line[1024];
            while (std::fgets(line, sizeof line, f)) std::fputs(line, stdout);
            return _pclose(f) == 0;
        };
        bool good = true;
        std::vector<FILE*> runs;
#ifdef RAK_EROSION_CUDA
        for (const char* mode : {"lapse", "fine", "trouble"}) runs.push_back(start(mode));
#else
        // These fixtures wait for low-priority builders. Running the simulations
        // alongside them would starve the builders.
        for (const char* mode : {"native", "startup", "reload"}) good &= finish(start(mode));
        for (const char* mode : {"solo", "guest", "host", "fastest", "edge", "recycle", "refused", "packet", "diagnostic"})
            runs.push_back(start(mode));
#endif
        for (FILE* f : runs) good &= finish(f);
        std::puts(good ? "site: passed" : "site: FAILED");
        return !good;
    }
    const std::string mode = words[1];
    if (mode == "startup") std::puts("Ground reconstruction and cache checks");
    else if (mode == "reload") std::puts("Saved deposit composition");
    else if (mode == "diagnostic") std::puts("Solver only");
    else if (mode == "native") std::puts("native shutdown");
    else if (mode == "packet") std::puts("co-op final send");
    else if (mode == "lapse") std::puts("Time lapse in the mod");
    else if (mode == "fine") std::puts("Time lapse at 25 cm");
    else if (mode == "trouble") std::puts("Time lapse with failures");
    else std::printf("%s, %d minutes\n", mode.c_str(), mode == "fastest" || mode == "refused" ? 3 : mode == "edge" || mode == "recycle" ? 5 : 20);
    static MLApi a;
    connectApi(a);
    sessionSite = [](uintptr_t) { return true; };
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    saves = std::wstring(temp) + L"rak_erosion_site_" + std::to_wstring(GetCurrentProcessId()) + L"\\rak_erosion";
    savedFolder = [] { return saves; };
    savesRoot = [] { return testFolder() + L"\\game"; };
    for (const auto& folder : {testFolder(), testFolder() + L"\\game", testFolder() + L"\\game\\1", gameSaves()}) CreateDirectoryW(folder.c_str(), nullptr);
    freeSite[0] = [](uintptr_t s, uintptr_t, uintptr_t, uintptr_t) { return freed = s, uintptr_t{}; };
    netStep = [](uintptr_t, uintptr_t, uintptr_t, uintptr_t) { return net.run(ground), uintptr_t{}; };
    build();
    if (mode == "native") {
        testNativeShutdown();
        testNativeWrites();
        testQueuedDeposits(false);
        testQueuedDeposits(true);
        return 0;
    }
    if (mode == "packet") mixedBed();
    const auto first = ground;
    const auto water = std::make_unique<Water>();
    water->start();
    Tick(site);
    CHECK(!on && !session && !writes);
    if (mode == "startup") startup();
    else if (mode == "reload") reloadDeposits();
    else if (mode == "diagnostic") diagnostic(first);
#ifdef RAK_EROSION_CUDA
    else if (mode == "lapse") timeLapse(*water, first);
    else if (mode == "fine") fineLapse(*water, first);
    else if (mode == "trouble") lapseTrouble(*water);
#endif
    else if (mode == "solo") solo(*water, first);
    else if (mode == "packet") receding(), bend(), lastPacket();
    else if (mode == "guest") guest(*water);
    else if (mode == "fastest") fastest(*water, first);
    else if (mode == "edge") edge(*water);
    else if (mode == "recycle") recycling(*water);
    else if (mode == "refused") refusals(*water);
    else hosting(*water, first);
    detach();
    clearSaves();
    for (const auto& folder : {saves, gameSaves(), testFolder() + L"\\game\\1", testFolder() + L"\\game", testFolder()}) RemoveDirectoryW(folder.c_str());
}
