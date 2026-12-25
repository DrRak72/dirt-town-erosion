// Offline checks for column edits: what water may move, how a mix splits, and where a cut stops.
#include "../src/physics.h"
#include "../src/soil.h"
#include "../src/soilfile.h"
#include <climits>
#include <cstdio>
#include <cstdlib>
#undef near

using namespace erosion;
#define CHECK(x) ((x) ? void() : (std::printf("%s:%d: %s\n", __FILE__, __LINE__, #x), std::exit(1)))

namespace {
enum { Sand, Gravel, Clay, Rock, Topsoil, Moraine, Dirt, Ore, Snow, Custom };
Materials stock() {
    Materials m;
    m.add(Sand, "sand", false, false, 1, 0);
    m.add(Gravel, "gravel", false, false, .8f, .01f);
    m.add(Clay, "clay", false, false, 1, 1.2f);
    m.add(Rock, "rock", true, false, 0, 100);
    m.add(Topsoil, "topsoil", false, false, 1, .5f);
    m.add(Moraine, "moraine", false, false, .8f, .1f);
    m.add(Dirt, "dirt", false, false, 1, 1.2f);
    m.add(Ore, "rusty_ore", false, false, .3f, .6f);
    m.add(Snow, "snow", false, true, 1, .05f);
    m.add(Custom, "swamp_mud", false, false, 1, .4f);
    return m;
}
bool near(float a, float b, float e = 2e-4f) { return std::abs(a - b) <= e; }
Cell column(std::initializer_list<std::pair<int, double>> layers, float base = 100) {
    Cell c{base, 7, 30000, 111, {0x20, 0x40, 0x60, 0x80}, {}};
    int i = 0;
    for (auto [id, t] : layers) c.material[i] = uint8_t(c.material[i] | id), c.thickness[i++] = float(t);
    return c;
}
float total(const Cell& c, int id) {
    float t = 0;
    for (int i = 0; i < 4; ++i)
        if ((c.material[i] & 31) == id) t += c.thickness[i];
    return t;
}
}  // namespace

// The records of waiting soil: damaged files, other rivers, and old files.
void records() {
    constexpr int rows = 60, cols = 90;
    constexpr uint64_t key = 0xabcdef;
    const auto at = [](int y, int x) { return size_t(y) * cols + x; };
    // A river 6 m wide that cut 1 m on average, and a pit beside it.
    const auto river = [&](int middle, int deep) {
        std::vector<uint32_t> g(size_t(rows) * cols);
        for (int y = 0; y < rows; ++y)
            for (int x = middle - 3; x < middle + 3; ++x) g[at(y, x)] = SoilRecord::pack(-deep - 7 * y, true);
        for (int y = 20; y < 30; ++y)
            for (int x = 70; x < 85; ++x) g[at(y, x)] = SoilRecord::pack(-3000, false);
        return g;
    };
    for (int mm : {0, 1, -1, 20, -12345, 9'000'000, -9'000'000})
        for (bool wet : {false, true}) CHECK(SoilRecord::change(SoilRecord::pack(mm, wet)) == mm && SoilRecord::wet(SoilRecord::pack(mm, wet)) == wet);

    const SoilRecord r{123456789, true, {{-1, -1, 1.5, 2.5}, {40, 80, 100, 300}}, river(30, 800)};
    const auto bytes = encode(r, key, rows, cols);
    SoilRecord back;
    CHECK(decode(bytes, key, rows, cols, back) && back.time == r.time && back.running && back.ground == r.ground);
    CHECK(back.entries.size() == 2 && back.entries[1].x == 40 && back.entries[1].z == 80 && back.entries[1].mud == 300);
    CHECK(!decode(bytes, key + 1, rows, cols, back) && !decode(bytes, key, cols, rows, back));
    for (size_t n = 0; n < bytes.size(); ++n) CHECK(!decode({bytes.begin(), bytes.begin() + n}, key, rows, cols, back));
    auto longer = bytes;
    longer.push_back(0);
    CHECK(!decode(longer, key, rows, cols, back));
    CHECK(decode(bytes, key, rows, cols, back) && back.worn == std::vector<uint32_t>(r.ground.size()));
    auto cut = r;
    cut.worn.assign(r.ground.size(), 0), cut.worn[at(30, 70)] = 1234, cut.worn.back() = 200;
    const auto more = encode(cut, key, rows, cols);
    CHECK(decode(more, key, rows, cols, back) && back.worn == cut.worn && back.ground == r.ground);
    for (size_t n = bytes.size() - 8; n < more.size(); ++n) CHECK(!decode({more.begin(), more.begin() + n}, key, rows, cols, back));
    // A record of version 1 ends after the ground: the run of zeros for `worn` takes a 0 and the number of cells.
    size_t run = 2;
    for (size_t n = r.ground.size(); n >= 128; n >>= 7) ++run;
    auto old = bytes;
    old[7] = '1', old.resize(old.size() - run);
    CHECK(decode(old, key, rows, cols, back) && back.worn.empty() && back.ground == r.ground);

    // The same ground matches. A pit doesn't change that.
    auto now = r.ground;
    CHECK(match(r, now).apart == 0 && match(r, now).alike == 1 && takenSince(r, now, rows, cols, 1, INT_MAX) == 0);
    for (int y = 40; y < 50; ++y) for (int x = 60; x < 80; ++x) now[at(y, x)] = SoilRecord::pack(-2000, false);
    CHECK(match(r, now).apart == 0 && takenSince(r, now, rows, cols, 1, INT_MAX) == 0);
    // A map that no river has worn is as far off as can be, and a river elsewhere too.
    const std::vector<uint32_t> untouched(r.ground.size());
    CHECK(match(r, untouched).apart == 1 && match(r, river(45, 800)).apart == 1 && match({}, {}).apart == 1);
    // At another depth, the ground tells the difference: 360 cells by 100 mm.
    CHECK(match(r, river(30, 900)).apart < .11 && match(r, river(30, 900)).alike == 0);
    CHECK(std::abs(takenSince(r, river(30, 900), rows, cols, 1, INT_MAX) - 36) < 1e-9);
    // The river wore 100 cells down by 30 mm after the save, and the record came then. A player also dug 1 m deep there.
    now = r.ground;
    const auto lift = [&](int y, int x, int mm) { now[at(y, x)] = SoilRecord::pack(SoilRecord::change(now[at(y, x)]) + mm, true); };
    for (int y = 0; y < 20; ++y) for (int x = 28; x < 33; ++x) lift(y, x, 30);
    for (int x = 28; x < 33; ++x) lift(50, x, -1000);
    CHECK(std::abs(match(r, now).alike - 255. / 360) < 1e-9);
    CHECK(std::abs(takenSince(r, now, rows, cols, 1, 500) + 3) < 1e-9 && std::abs(takenSince(r, now, rows, cols, 1, INT_MAX) - 2) < 1e-9);

    // Old records go, except the one that a save still needs.
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    const auto root = std::wstring(temp) + L"rak_erosion_soil_" + std::to_wstring(GetCurrentProcessId()), folder = root + L"\\rak_erosion";
    const auto saves = root + L"\\game\\1\\saves";
    for (const auto& d : {root, root + L"\\game", root + L"\\game\\1", saves}) CreateDirectoryW(d.c_str(), nullptr);
    FILETIME clock;
    GetSystemTimeAsFileTime(&clock);
    const int64_t minute = 60 * 10'000'000ll, start = fileTime(clock) - 100 * minute;
    const auto name = [&](uint64_t map, int i) {
        wchar_t text[56];
        swprintf_s(text, L"\\%016llx-%016llx.account", map, uint64_t(start + i * minute));
        return folder + text;
    };
    for (int i = 0; i < 20; ++i) keep(folder, name(key, i), bytes);
    keep(folder, name(key + 1, 0), bytes);
    keep(saves, saves + L"\\valley.save", bytes);
    const HANDLE f = CreateFileW((saves + L"\\valley.save").c_str(), FILE_WRITE_ATTRIBUTES, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    const int64_t written = start + 5 * minute + minute / 2;
    const FILETIME stamp{DWORD(written), DWORD(written >> 32)};
    CHECK(f != INVALID_HANDLE_VALUE && SetFileTime(f, nullptr, nullptr, &stamp) && CloseHandle(f));
    pruneSoil(folder, key, root + L"\\game", 8);
    const auto left = soilRecords(folder, key);
    CHECK(left.size() == 9 && left[0].first == start + 5 * minute && left[1].first == start + 12 * minute && left[8].first == start + 19 * minute);
    CHECK(soilRecords(folder, key + 1).size() == 1);
    for (const auto& d : {folder, saves}) eachFile(d + L"\\*", [&](const WIN32_FIND_DATAW& e) { DeleteFileW((d + L"\\" + e.cFileName).c_str()); });
    for (const auto& d : {folder, saves, root + L"\\game\\1", root + L"\\game", root}) RemoveDirectoryW(d.c_str());
}

int main() {
    records();
    const auto m = stock();
    CHECK(m.gravel == Gravel && m.fine == Dirt);
    for (int id : {Gravel, Rock, Ore, Snow}) CHECK(m.kind(id) == Kind::Stays);
    for (int id : {Sand, Clay, Topsoil, Dirt, Custom}) CHECK(m.kind(id) == Kind::Fine);
    CHECK(m.kind(Moraine) == Kind::Mix);
    CHECK(m.soil[Sand].rate > m.soil[Topsoil].rate && m.soil[Topsoil].rate > m.soil[Dirt].rate && m.soil[Dirt].rate > m.soil[Clay].rate);
    CHECK(near(looseness(0), 1) && near(looseness(65535), .1f) && near(looseness(uint16_t(.75f * 65535)), .55f, .01f));

    // Sand travels as sand, clay as mud, and settled sand becomes the map's sand.
    CHECK(m.sand == Sand && near(m.soil[Sand].sandy, .9f) && near(m.soil[Clay].sandy, .05f) && near(m.soil[Dirt].sandy, .25f));
    CHECK(near(m.soil[Topsoil].sandy, .2f) && near(m.soil[Moraine].sandy, .5f) && near(m.soil[Custom].sandy, .25f));
    {
        Materials none;
        none.add(0, "dirt", false, false, 1, 1.2f);
        CHECK(none.sand < 0);
        none.add(1, "beach", false, false, 1, 0);
        none.add(2, "sand", false, false, 1, 0);
        CHECK(none.sand == 2);
    }
    // A native bed, settled mud, loose sand, and a player-placed hard
    // cover all have to be distinguishable using just this saved column.
    {
        Cell bed = column({{Ore, 1}, {Dirt, 1}});
        bed.packing = 65535;
        const auto read = [&](const Cell& c) { return surveySoil(c, m, 95, 102, false); };
        CHECK(near(read(bed).sandy, .25f));
        Cell bar = bed;
        CHECK(near(fill(bar, m, .0625f, Dirt, .25f), .0625f));
        CHECK(near(read(bar).room, .0625f) && near(read(bar).sandy, .25f));
        CHECK(near(cut(bar, m, 95, .03125f, 102), .03125f));
        CHECK(near(read(bar).room, .03125f) && near(read(bar).sandy, .25f));
        CHECK(near(total(bar, Ore), 1) && near(total(bar, Sand), .0078125f));
        CHECK(near(cut(bar, m, 95, .03125f, 102), .03125f));
        CHECK(near(read(bar).room, 1) && near(read(bar).sandy, .25f));
        // Merged dirt has no seam. Only the height actually added is mud.
        CHECK(near(fill(bed, m, .0625f, Dirt, 0), .0625f));
        CHECK(near(read(bed).room, .0625f) && read(bed).sandy == 0);
        CHECK(near(fill(bed, m, .0625f, Sand, 1), .0625f));
        CHECK(near(read(bed).sandy, .5f));
        Cell cover = column({{Ore, 1}, {Dirt, 1.1}, {Gravel, .1}});
        CHECK(read(cover).room == 0);
        // Dirt in a cut can settle well short of the original surface.
        Cell pit = column({{Rock, 1}});
        pit.packing = 65535;
        CHECK(near(fill(pit, m, .125f, Dirt, 0), .125f));
        CHECK(read(pit).sandy == 0 && near(read(pit).room, .125f));
        CHECK(near(cut(pit, m, 95, .0625f, 102), .0625f));
        CHECK(read(pit).sandy == 0 && near(read(pit).room, .0625f));
        // Valley: water cuts through the topsoil into loose native dirt, which still holds its sand.
        Cell valley = column({{Dirt, 1.5f}, {Topsoil, .5f}});
        valley.packing = uint16_t(.6f * 65535);
        CHECK(near(cut(valley, m, 95, .75f, 102), .75f));
        CHECK(near(read(valley).sandy, .25f) && near(read(valley).room, 1.25f));
        // A saturated column must refuse a muddy load it would have to
        // turn into sand. The caller can find another place to put it.
        Cell full = column({{Ore, 1}, {Rock, 1}, {Clay, .2}, {Sand, .5}});
        const auto before = full;
        CHECK(!fill(full, m, .04f, Dirt, 0) && !std::memcmp(&full, &before, sizeof full));
        CHECK(!fillRoom(full, m, .04f, 0) && fillRoom(full, m, .04f, 1) > 0);
    }
    // Native clay holds against 16 Pa. Clay dug up and dumped holds against 4.7, unless it is rolled.
    {
        Cell c = column({{Rock, 1}, {Clay, 1}});
        CHECK(near(look(c, m, 90, 102).threshold, 16) && near(look(c, m, 90, 102.5f).threshold, 16));
        CHECK(near(look(c, m, 90).threshold, 4.7f, .02f) && near(look(c, m, 90, 101).threshold, 4.7f, .02f));
        c.packing = 65535;
        CHECK(near(look(c, m, 90).threshold, 16));
        Cell d = column({{Rock, 1}, {Dirt, 1}});
        CHECK(near(look(d, m, 90, 102).threshold, 3.3f) && near(look(d, m, 90, 102).sandy, .25f));
    }
    // Packing slows water to a tenth, except on the bed of an original river. What stands over the bed keeps it.
    {
        Cell c = column({{Rock, 1}, {Dirt, 1}});
        c.packing = 65535;
        const float full = m.soil[Dirt].rate;
        CHECK(near(look(c, m, 90, 102).rate / full, .1f) && near(look(c, m, 90, 102, true).rate / full, 1));
        CHECK(near(look(c, m, 90, 103, true).rate / full, 1) && near(look(c, m, 90, 101.95f, true).rate / full, 1));
        CHECK(near(look(c, m, 90, 101.8f, true).rate / full, .1f));
        CHECK(near(look(c, m, 90, 102, true).threshold, look(c, m, 90, 102).threshold));
        for (int id : {Gravel, Rock, Ore}) CHECK(look(column({{Dirt, 2}, {id, .05f}}), m, 90, 103, true).rate == 0);
    }
    // In a time lapse, ground that nobody has moved is as tough as a natural streambed, packed or not. Soil on top of it is
    // as loose as before, and so is sand.
    {
        auto tough = m;
        tough.natural = true;
        Cell c = column({{Rock, 1}, {Dirt, 1}}), sand = column({{Rock, 1}, {Sand, 1}}), clay = column({{Rock, 1}, {Clay, 1}});
        for (bool river : {false, true}) {
            CHECK(near(look(c, tough, 90, 102, river).rate, 1e-7f / std::sqrt(3.3f), 1e-10f));
            CHECK(near(look(clay, tough, 90, 102, river).rate, 1e-7f / 4, 1e-10f));
            CHECK(look(sand, tough, 90, 102, river).rate == look(sand, m, 90, 102, river).rate);
        }
        CHECK(look(c, tough, 90, 101.5f).rate == look(c, m, 90, 101.5f).rate && look(c, tough, 90).rate == look(c, m, 90).rate);
    }
    // Water can't move a surface that stays, and the column is unchanged.
    for (int id : {Gravel, Rock, Ore, Snow}) {
        Cell c = column({{Dirt, 2}, {id, .05f}}), was = c;
        CHECK(look(c, m, 90).rate == 0 && cut(c, m, 90, .5f) == 0 && !std::memcmp(&c, &was, sizeof c));
    }
    // Even a seam thinner than a new deposit survives cuts and fills in the overlying soil.
    for (int id : {Gravel, Rock, Ore, Snow}) {
        const float seam = .0003f;
        Cell c = column({{Dirt, 2}, {id, seam}, {Topsoil, .25f}});
        CHECK(near(fill(c, m, .1f), .1f) && total(c, id) == seam);
        CHECK(near(cut(c, m, 90, .5f), .35f) && total(c, id) == seam && total(c, Dirt) == 2);
        const Cell exposed = c;
        CHECK(cut(c, m, 90, .5f) == 0 && !std::memcmp(&c, &exposed, sizeof c));
    }
    // A plain cut passes through soft layers, clears grass, and keeps the base and other fields.
    {
        Cell c = column({{Rock, 1}, {Clay, 1}, {Topsoil, .2f}});
        CHECK(near(look(c, m, 90).room, 1.2f) && near(look(c, m, 102).room, .2f));
        CHECK(near(cut(c, m, 90, .5f), .5f) && near(c.height(), 101.7f) && near(total(c, Clay), .7f) && !total(c, Topsoil));
        CHECK(c.base == 100 && c.data == 0 && c.moisture == 111 && (c.material[0] & 0xE0) == 0 && (c.material[3] & 0xE0) == 0x80);
        CHECK(!(c.material[1] & 0xE0) && !(c.material[2] & 0xE0));
        CHECK(near(cut(c, m, 90, 5), .7f) && near(c.height(), 101) && cut(c, m, 90, 1) == 0);
    }
    // The game's own table, read from build 27535554: ore and quartz stay. Even a loosened ore stays for its value.
    {
        struct Row {
            const char* name;
            bool hard, overlay;
            float rate, cohesion, value;
        };
        const Row rows[] = {{"sand", 0, 0, 1, 0, 30},          {"gravel", 0, 0, .8f, .01f, 40},      {"clay", 0, 0, 1, 1.2f, 10},
                            {"asphalt", 1, 0, 0, 10, 10},       {"ice", 1, 0, 0, 10, 0},              {"snow", 0, 1, 1, .05f, 0},
                            {"rock", 1, 0, 0, 100, 50},         {"concrete", 1, 0, 0, 10, 10},        {"duff", 0, 0, 1, .5f, 10},
                            {"topsoil", 0, 0, 1, .5f, 10},      {"moraine", 0, 0, .8f, .1f, 10},      {"dirt", 0, 0, 1, 1.2f, 10},
                            {"quartz", 1, 0, 0, 100, 550},      {"quartz_gravel", 0, 0, .8f, .01f, 550}, {"rusty_ore", 0, 0, .3f, .6f, 200},
                            {"blue_ore_2", 0, 0, .3f, .6f, 600}, {"rusty_ore_2", 0, 0, .3f, .6f, 200}};
        Materials game;
        for (int i = 0; i < 17; ++i) game.add(i, rows[i].name, rows[i].hard, rows[i].overlay, rows[i].rate, rows[i].cohesion, rows[i].value);
        CHECK(game.gravel == 1 && game.fine == 11 && game.kind(10) == Kind::Mix);
        for (int i : {0, 2, 8, 9, 11}) CHECK(game.kind(i) == Kind::Fine);
        for (int i : {1, 3, 4, 5, 6, 7, 12, 13, 14, 15, 16}) CHECK(game.kind(i) == Kind::Stays);
        Materials loose;
        loose.add(0, "rusty_ore", false, false, 1, 0, 200);
        loose.add(1, "blue_ore_2", false, false, .8f, .6f, 600);
        CHECK(loose.kind(0) == Kind::Stays && loose.kind(1) == Kind::Stays);
    }
    // Workshop material properties can disagree with the stock table.
    // Never cut a named mineral or road surface or use it as new soil.
    for (const char* name : {"rock", "quartz", "quartz_gravel", "rusty_ore", "blue_ore_2",
                             "ice", "snow", "asphalt", "concrete"}) {
        Materials custom;
        custom.add(0, name, false, false, 1, 0, 10);
        CHECK(custom.kind(0) == Kind::Stays && custom.sand < 0 && custom.fine < 0);
    }
    // A map can make gravel loose or valuable. Water never cuts it, and the
    // gravel bed cannot turn dirt into a valuable resource.
    {
        Materials loose;
        loose.add(0, "gravel", false, false, 1, 0, 40);
        CHECK(loose.gravel == 0 && loose.kind(0) == Kind::Stays && loose.fine < 0 && loose.sand < 0);
        Materials rich;
        rich.add(0, "gravel", false, false, .8f, .01f, 200);
        rich.add(1, "dirt", false, false, 1, 1, 10);
        Cell c = column({{1, 2}});
        CHECK(rich.gravel < 0 && near(cut(c, rich, 101, 2), 1) && !total(c, 0));
        rich.add(2, "unknown", false, false, 1, 0, NAN);
        rich.add(3, "unknown", false, false, INFINITY, 0, 10);
        rich.add(4, "unknown", false, false, 1, NAN, 10);
        for (int id : {2, 3, 4}) CHECK(rich.kind(id) == Kind::Stays);
    }
    // A cut never changes the ground under it, and never makes gravel. Ore under the limit keeps every centimeter.
    {
        Cell c = column({{Ore, 1}, {Dirt, .5f}});
        CHECK(near(cut(c, m, 100.5f, 5), .5f) && near(total(c, Ore), 1) && !total(c, Gravel) && !total(c, Dirt));
        Cell d = column({{Ore, 1}, {Dirt, .2f}});
        CHECK(near(cut(d, m, 101, 5), .2f) && near(total(d, Ore), 1) && !total(d, Gravel));
        Cell e = column({{Ore, 1}, {Dirt, .4f}});
        CHECK(near(cut(e, m, 101.1f, 5), .3f) && near(total(e, Ore), 1) && near(total(e, Dirt), .1f) && !total(e, Gravel));
        Cell f = column({{Ore, 1}, {Dirt, .8f}});
        CHECK(near(cut(f, m, 101.3f, 5), .5f) && near(total(f, Ore), 1) && near(total(f, Dirt), .3f) && !total(f, Gravel));
    }
    // The depth limit stops a cut and leaves the map's own soil there.
    {
        Cell c = column({{Dirt, 3}});
        CHECK(near(cut(c, m, 102, 5), 1) && near(c.height(), 102) && !total(c, Gravel) && near(total(c, Dirt), 2));
        CHECK(look(c, m, 102).room < 1e-3f && cut(c, m, 102, 1) == 0);
        Cell d = column({{Dirt, 3}});
        Materials bare = m;
        bare.gravel = -1;
        CHECK(near(cut(d, bare, 102, 5), 1) && near(total(d, Dirt), 2) && look(d, bare, 102).room < 1e-3f);
        // Already under the line: nothing to take.
        CHECK(cut(d, m, 103, 1) == 0);
    }
    // A thin soil remainder at the floor cannot lower the limit.
    for (const float extra : {0.f, lastSoil}) {
        Cell c = column({{Ore, 1}, {Dirt, 1}});
        const float line = 101 + extra + .0003f;
        CHECK(near(cut(c, m, line, 1), 102 - line, 1e-5f));
        CHECK(near(c.height(), line, 1e-5f) && total(c, Ore) == 1);
    }
    // A gravel bed at the line of an older version reads as the soil under it, and water can cut it down to today's limit.
    // Other gravel stays gravel: at another depth, thinner, thicker, or on ore.
    {
        const auto old = [&](int under, float gravel, float deep) {
            const Cell c = column({{under, 2}, {Gravel, gravel}}), t = thaw(c, m, c.height() + deep);
            CHECK(near(t.height(), c.height()));
            return near(total(t, under), 2 + gravel) && !total(t, Gravel);
        };
        CHECK(old(Dirt, .3f, .3f) && old(Dirt, .3f, 1) && old(Dirt, .2f, .3f) && old(Moraine, .3f, .3f));
        CHECK(!old(Dirt, .3f, 0) && !old(Dirt, .3f, .5f) && !old(Moraine, .15f, .3f) && !old(Dirt, .5f, .3f) && !old(Ore, .3f, .3f));
        Cell c = thaw(column({{Dirt, 2}, {Gravel, .3f}}), m, 102.6f);
        CHECK(near(cut(c, m, 100 + lastSoil, 5), 2) && near(total(c, Dirt), .3f) && !total(c, Gravel));
    }
    // With the depth limit off, a column's base goes down as water cuts, and the surface moves only by the cut. Rock and a
    // bare base stay.
    {
        Cell c = column({{Dirt, 9}, {Topsoil, 1}});
        const float top = c.height();
        for (int k = 0; k < 6; ++k) {
            const Cell was = deepen(c, m);
            CHECK(near(was.height(), c.height(), 1e-4f) && was.base <= c.height() - cutLimit + 1e-4f);
            c = was;
            CHECK(near(cut(c, m, c.base + lastSoil, 5), 5, 1e-4f) && near(c.height(), top - 5 * (k + 1), 1e-3f));
        }
        for (const Cell& stays : {column({{Ore, 1}, {Dirt, 1}}), column({})}) {
            const Cell same = deepen(stays, m);
            CHECK(!std::memcmp(&same, &stays, sizeof same));
        }
    }
    // Missing terrain data cannot authorize removing gravel or bypass the floor.
    {
        const Cell bed = column({{Dirt, 1}, {Gravel, .3}});
        CHECK(total(thaw(bed, m, NAN), Gravel) == total(bed, Gravel));
        Cell c = column({{Dirt, 1}}), was = c;
        CHECK(!look(c, m, NAN).room && !cut(c, m, NAN, .1f));
        CHECK(!fill(c, m, INFINITY) && !fill(c, m, .1f, Ore) && !fill(c, m, .1f, 32));
        CHECK(!std::memcmp(&c, &was, sizeof c));
    }
    // Up to a speed of 200, water carries what real rivers do. Faster settings carry more.
    CHECK(defaults(1).cmax == .05f && defaults(200).cmax == .05f && near(defaults(1000).cmax, .25f) && near(defaults(10000).cmax, 2.5f));
    // Stopping drops all the soil at speeds up to 200. Over that, it fills at most half the water's depth.
    for (const float speed : {200.f, 10000.f}) {
        World w(8, 8);
        const int i = w.at(3, 3), shallow = w.at(3, 5);
        w.f[H][i] = 1, w.f[S][i] = .5f, w.f[M][i] = 1.5f, w.f[H][shallow] = .01f, w.f[M][shallow] = 1;
        const double fell = drop(w, defaults(speed));
        CHECK(near(w.f[ACC][i], speed > 200 ? .5f : 2) && near(w.f[DEPS][i], w.f[ACC][i] / 4) && near(w.f[ACC][shallow], speed > 200 ? .02f : 1));
        CHECK(std::abs(fell + w.f[OUT_][i] + w.f[OUT_][shallow] - 3) < 1e-5 && w.f[S][i] == 0 && w.f[M][i] == 0);
    }
    // Full columns stop at the limit too.
    {
        Cell c = column({{Rock, 1}, {Ore, 1}, {Rock, 1}, {Dirt, 2}});
        CHECK(near(cut(c, m, 104, 5), 1) && near(c.height(), 104) && near(total(c, Dirt), 1) && !total(c, Gravel));
    }
    // A mix loses two-thirds and keeps a third as gravel, until 15 cm of gravel covers it.
    {
        Cell c = column({{Rock, 1}, {Moraine, 3}});
        auto l = look(c, m, 100);
        CHECK(l.mix && l.lag == 0 && near(l.room, .3f));
        CHECK(near(cut(c, m, 100, .1f), .1f) && near(total(c, Gravel), .05f) && near(total(c, Moraine), 2.85f));
        l = look(c, m, 100);
        CHECK(l.mix && near(l.lag, .05f) && near(l.room, .2f));
        CHECK(near(cut(c, m, 100, 2), .2f) && near(total(c, Gravel), .15f) && near(total(c, Moraine), 2.55f));
        CHECK(cut(c, m, 100, 1) == 0 && look(c, m, 100).rate == 0);
        Cell full = column({{Rock, 1}, {Clay, 1}, {Rock, 1}, {Moraine, 1}});
        CHECK(look(full, m, 90).rate == 0 && cut(full, m, 90, .1f) == 0);
    }
    // When a cut reaches the limit partway through a mix, only the mix's own gravel shows.
    {
        Cell c = column({{Ore, 1}, {Moraine, 1}});
        CHECK(near(cut(c, m, 101.9f, 1), .1f) && near(total(c, Gravel), .05f));
        CHECK(total(c, Ore) == 1 && near(total(c, Moraine), .85f));
        Cell d = column({{Ore, 1}, {Moraine, .2}});
        CHECK(near(cut(d, m, 101.1f, 1), .1f) && near(total(d, Gravel), .05f));
        CHECK(total(d, Ore) == 1 && near(total(d, Moraine), .05f));
    }
    // Settled soil becomes dirt, merges with dirt, and never hides in a full column of rock.
    {
        Cell c = column({{Rock, 1}, {Gravel, .5f}});
        c.packing = 60000;
        CHECK(near(fill(c, m, .05f), .05f) && near(total(c, Dirt), .05f) && c.packing < 47000);
        CHECK(near(fill(c, m, .05f), .05f) && near(total(c, Dirt), .1f) && c.thickness[3] == 0);
        Cell sand = column({{Rock, 1}, {Clay, 1}, {Rock, 1}, {Sand, 1}});
        CHECK(near(fill(sand, m, .1f), .1f) && near(total(sand, Sand), 1.1f));
        Cell rock = column({{Rock, 1}, {Clay, 1}, {Sand, 1}, {Rock, 1}});
        CHECK(fill(rock, m, .1f) == 0);
        CHECK(near(cut(c, m, 0, .1f), .1f) && near(total(c, Gravel), .5f));
        Cell bar = column({{Rock, 1}, {Dirt, 1}});
        CHECK(near(fill(bar, m, .05f, Sand), .05f) && near(total(bar, Sand), .05f) && near(total(bar, Dirt), 1));
        CHECK(near(fill(bar, m, .05f, Sand), .05f) && near(total(bar, Sand), .1f) && bar.thickness[3] == 0);
    }
    // Use the last slot for the second grain size. With both strata in
    // place, a change in which dominates shouldn't discard either fraction.
    for (int surface : {Dirt, Sand}) {
        const int other = surface == Dirt ? Sand : Dirt;
        Cell c = column({{Ore, 1}, {Rock, .5f}, {surface, .1f}});
        const float share = surface == Sand ? .75f : .25f;
        CHECK(near(fill(c, m, .08f, surface, share), .08f));
        CHECK(near(total(c, surface), .16f) && near(total(c, other), .02f));
        // The last free slot must not put the minority fraction on top of the bar.
        CHECK((c.material[3] & 31) == surface);
        CHECK(near(fill(c, m, .08f, surface, share), .08f));
        CHECK((c.material[3] & 31) == surface);
        CHECK(near(fill(c, m, .08f, other, 1 - share), .08f));
        CHECK(near(total(c, surface), .24f) && near(total(c, other), .10f));
        CHECK(total(c, Ore) == 1 && total(c, Rock) == .5f);
        // Adjacent bars can prefer either material on top. Keep a
        // single-class dose in its own stratum even with all slots full.
        for (int preferred : {Dirt, Sand}) {
            CHECK(near(fill(c, m, .02f, preferred, 1), .02f));
            CHECK(near(fill(c, m, .02f, preferred, 0), .02f));
        }
        CHECK(near(total(c, surface), .28f) && near(total(c, other), .14f));
    }
    // A group cuts the wet edge of a bank first and leaves a slope. It reports what it moved.
    {
        Patch p;
        for (auto& row : p.rise)
            for (int x = 0; x < 6; ++x) row[x] = x ? 0.f : -1.f;
        for (int i = 0; i < 16; ++i) p.column[i] = column({{Dirt, 2}}), p.line[i] = 101, p.open[i] = true;
        const float made = p.shape(m, -.1f);
        CHECK(near(made, -.1f, 2e-3f));
        CHECK(p.at(0) < p.at(1) - .05f && p.at(1) <= p.at(2) + 1e-4f && p.at(3) > -.1f);
        float sum = 0;
        for (int i = 0; i < 16; ++i) sum += p.column[i].height() - 102, CHECK(near(p.at(i), p.column[i].height() - 102));
        CHECK(near(sum / 16, made));
        CHECK(near(p.shape(m, .02f, Sand), .02f, 2e-3f) && near(p.at(3), p.column[3].height() - 102));
        sum = 0;
        for (const auto& c : p.column) sum += total(c, Sand);
        CHECK(near(sum / 16, .02f, 2e-3f));
        for (auto& o : p.open) o = false;
        CHECK(p.shape(m, -.1f) == 0 && p.shape(m, .1f) == 0);
    }
    // Consecutive layers of one material leave a slot for the correct
    // deposit or the gravel that moraine retains.
    {
        Cell c = column({{Ore, 1}, {Rock, .5}, {Rock, .25}, {Clay, .4}});
        CHECK(near(fill(c, m, .05f, Sand), .05f));
        CHECK(near(total(c, Clay), .4f) && near(total(c, Sand), .05f));
        CHECK(near(total(c, Ore), 1) && near(total(c, Rock), .75f));
        Cell d = column({{Rock, .5}, {Rock, .5}, {Ore, 1}, {Moraine, .4}});
        CHECK(look(d, m, 90).room > .1f);
        CHECK(near(cut(d, m, 90, .12f), .12f));
        CHECK(near(total(d, Moraine), .22f) && near(total(d, Gravel), .06f));
        CHECK(near(total(d, Ore), 1) && near(total(d, Rock), 1));
    }
    // A low, full column capped by ore cannot take a deposit. The next column can.
    {
        Patch p;
        p.column[0] = column({{Rock, .5}, {Dirt, .5}, {Gravel, .5}, {Ore, .5}});
        p.column[1] = column({{Dirt, 2}});
        p.at(0) = -1;
        p.depth[0] = p.depth[1] = .2f;
        p.open[0] = p.open[1] = true;
        p.level = 102.2f;
        CHECK(near(p.shape(m, .005f, Sand), .005f));
        CHECK(!p.changed[0] && p.changed[1] && near(total(p.column[1], Sand), .08f));
    }
    // A fill covers wet, low columns, stops at the surface and skips dry ground.
    {
        Patch p;
        for (int i = 0; i < 16; ++i) {
            p.column[i] = column({{Dirt, 2 + .1f * (i % 4)}}), p.line[i] = 101, p.open[i] = true;
            p.depth[i] = std::max(0.f, .15f - .1f * (i % 4));
        }
        p.level = 102.15f;
        CHECK(near(p.shape(m, .01f, Sand), .01f, 1e-3f));
        for (int i = 0; i < 16; ++i) CHECK(i % 4 < 2 || !p.changed[i]);
        CHECK(p.shape(m, .3f, Sand) < .08f);
        for (int i = 0; i < 16; ++i) CHECK(p.column[i].height() < std::max(102.151f, 102.001f + .1f * (i % 4)));
        CHECK(!p.changed[2] && !p.changed[3]);
    }
    // One cell's change spreads to its neighbors and nothing is lost. Cuts skip lower and hard ground, and fills skip
    // dry and higher ground.
    {
        World w(16, 16);
        Params p = defaults();
        for (int i = 0; i < int(w.size()); ++i) {
            w.f[Z][i] = 10, w.f[ZMIN][i] = 9, w.f[K][i] = 1, w.f[H][i] = .1f;
            w.f[TC][i] = 3.3f, w.f[TE][i] = 5;
        }
        refresh(w, false);
        w.f[HE][w.at(7, 7)] = .1f, refresh(w, false);
        const int c = w.at(7, 7), east = c + 1, west = c - 1, north = c - w.stride, south = c + w.stride;
        const auto spread = [&](float dz) {
            for (int k : {DZ, DDEP, DDS}) std::memset(w.f[k], 0, w.size() * 4);
            w.f[DZ][c] = dz, w.f[DDEP][c] = dz > 0 ? dz : 0, w.f[DDS][c] = dz > 0 ? dz : 0;
            soften(w, p);
            double sum = 0, loose = 0;
            for (size_t i = 0; i < w.size(); ++i) sum += w.f[DZ][i], loose += w.f[DDEP][i];
            CHECK(std::abs(sum - dz) < 1e-6 && std::abs(loose - (dz > 0 ? dz : 0)) < 1e-6);
        };
        spread(-.01f);
        CHECK(near(w.f[DZ][c], -.005f, 1e-6f) && near(w.f[DZ][east], -.001f, 1e-6f) && near(w.f[DZ][north - 1], -.00025f, 1e-6f));
        // Sharing a cut requires the same force as starting one. Gusts start one from 52% of the threshold.
        w.f[TE][east] = .5f * w.f[TC][east];
        spread(-.01f);
        CHECK(!w.f[DZ][east] && w.f[DZ][west] < 0);
        w.f[TE][east] = 5;
        w.f[Z][east] = 9.5f, w.f[K][west] = 0, w.f[SHUT][north] = 1;
        spread(-.01f);
        CHECK(!w.f[DZ][east] && !w.f[DZ][west] && !w.f[DZ][north] && w.f[DZ][south] < 0);
        w.f[SHUT][north] = 0, w.f[H][north] = 0, w.f[Z][south] = 10.5f;
        spread(.01f);
        CHECK(w.f[DZ][east] > 0 && w.f[DZ][west] > 0 && !w.f[DZ][north] && !w.f[DZ][south] && near(w.f[DDS][east], w.f[DZ][east], 1e-7f));
    }
    // Random edits never go under the line, never move hard layers, and balance.
    std::srand(4);
    const auto r = [](float a, float b) { return a + (b - a) * std::rand() / RAND_MAX; };
    for (int n = 0; n < 200000; ++n) {
        Cell c{100, 1, uint16_t(std::rand() * 2), 5, {}, {}};
        for (int i = 0; i < 4; ++i) {
            c.material[i] = uint8_t(std::rand() % 10 | (std::rand() % 8) << 5);
            c.thickness[i] = std::rand() % 4 ? r(0, 1) : 0;
        }
        const Cell was = c;
        const float line = r(99, 103), h = c.height();
        if (n % 3) {
            const float want = r(0, .6f), made = cut(c, m, line, want);
            CHECK(made >= 0 && near(h - c.height(), made) && made <= want + thin * 5);
            CHECK(made == 0 || c.height() >= line - 3e-3f);
            CHECK(made == 0 || made <= thin * 5 || look(was, m, line).room > 0);
        } else {
            const float want = r(0, .3f), made = fill(c, m, want);
            CHECK(made >= 0 && near(c.height() - h, made) && made <= want + 1e-3f);
        }
        for (int id : {Rock, Ore, Snow}) CHECK(near(total(c, id), total(was, id), 1e-6f));
        CHECK(total(c, Gravel) >= total(was, Gravel) - 1e-6f);
        const bool same = !std::memcmp(&c, &was, sizeof c);
        CHECK((c.material[0] & 0xE0) == (same ? was.material[0] & 0xE0 : 0) && (c.material[3] & 0xE0) == (was.material[3] & 0xE0));
        CHECK(c.base == was.base);
    }
    std::puts("soil: passed");
}
