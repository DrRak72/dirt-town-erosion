// The files that the mod keeps, and the soil that waits to come back.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <share.h>
#include <string>
#include <utility>
#include <vector>

namespace erosion {

struct SoilEntry {
    int x, z;  // Under 0: soil that no spring's water has reached.
    double sand, mud;
};

// Replace a file in one step, so that a crash can't leave half of it.
inline void keep(const std::wstring& folder, const std::wstring& path, const std::vector<uint8_t>& bytes) {
    if (folder.empty()) return;
    CreateDirectoryW(folder.substr(0, folder.find_last_of(L'\\')).c_str(), nullptr);
    CreateDirectoryW(folder.c_str(), nullptr);
    const auto temp = path + L".tmp";
    if (FILE* f = _wfsopen(temp.c_str(), L"wb", _SH_DENYRW)) {
        const bool good = fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
        if (fclose(f) == 0 && good) MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
        else DeleteFileW(temp.c_str());
    }
}

struct VisitSoil {
    uint64_t key{};
    std::vector<SoilEntry> entries;  // Cubic meters at each spring.
    std::vector<uint32_t> worn{};    // Time lapse: millimeters that water has cut into the map's own ground, by 1 m cell.
};

// ---- Waiting soil across visits. The game has no ID for a save, and players copy saves and go back to old ones. So each
// record holds the ground of its moment. A site takes the record with the closest riverbed, and then the ground itself
// tells how much more or less its river has lost. So a river gets back what its own ground lost, whichever record it takes.
struct SoilRecord {
    int64_t time{};  // File time.
    bool running{};  // The river was still moving the ground.
    std::vector<SoilEntry> entries;
    std::vector<uint32_t> ground;  // By 1 m cell, see `pack`.
    std::vector<uint32_t> worn{};  // As in `VisitSoil`. Empty: nothing.

    // A cell's change from the map's own ground in millimeters, and whether it's under water.
    static uint32_t pack(int mm, bool wet) { return ((uint32_t(mm) << 1) ^ uint32_t(mm >> 31)) << 1 | uint32_t(wet); }
    static int change(uint32_t cell) { return int(cell >> 2) ^ -int(cell >> 1 & 1); }
    static bool wet(uint32_t cell) { return cell & 1; }
};

struct SoilHeader {
    char tag[8]{'A', 'C', 'C', 'O', 'U', 'N', 'T', '2'};
    uint64_t key{};
    int64_t time{};
    int rows{}, cols{}, running{}, entries{};
};

inline std::vector<uint8_t> encode(const SoilRecord& r, uint64_t key, int rows, int cols) {
    SoilHeader head;
    head.key = key, head.time = r.time, head.rows = rows, head.cols = cols, head.running = r.running, head.entries = int(r.entries.size());
    std::vector<uint8_t> out(sizeof head + r.entries.size() * sizeof(SoilEntry));
    std::memcpy(out.data(), &head, sizeof head);
    if (!r.entries.empty()) std::memcpy(out.data() + sizeof head, r.entries.data(), r.entries.size() * sizeof(SoilEntry));
    const auto put = [&](uint32_t v) {
        for (; v >= 128; v >>= 7) out.push_back(uint8_t(v | 128));
        out.push_back(uint8_t(v));
    };
    const auto pack = [&](const std::vector<uint32_t>& cells) {
        for (size_t i = 0; i < cells.size();) {
            put(cells[i]);
            if (cells[i]) {
                ++i;
                continue;
            }
            const size_t from = i;  // Most of a map is dry and unchanged: a 0 and the number of such cells.
            while (i < cells.size() && !cells[i]) ++i;
            put(uint32_t(i - from));
        }
    };
    pack(r.ground), pack(r.worn.empty() ? std::vector<uint32_t>(r.ground.size()) : r.worn);
    return out;
}
inline bool decode(const std::vector<uint8_t>& in, uint64_t key, int rows, int cols, SoilRecord& r) {
    SoilHeader head;
    const SoilHeader want;
    if (in.size() < sizeof head) return false;
    std::memcpy(&head, in.data(), sizeof head);
    const bool older = head.tag[7] == '1';  // A record without `worn`.
    if (std::memcmp(head.tag, want.tag, 7) || (!older && head.tag[7] != want.tag[7]) || head.key != key || head.rows != rows || head.cols != cols || head.entries < 0 ||
        size_t(head.entries) > (in.size() - sizeof head) / sizeof(SoilEntry)) return false;
    r.time = head.time, r.running = head.running != 0;
    r.entries.resize(head.entries);
    if (head.entries) std::memcpy(r.entries.data(), in.data() + sizeof head, r.entries.size() * sizeof(SoilEntry));
    for (const auto& e : r.entries)
        if (!std::isfinite(e.sand) || !std::isfinite(e.mud)) return false;
    size_t at = sizeof head + r.entries.size() * sizeof(SoilEntry);
    const auto take = [&](uint32_t& v) {
        v = 0;
        for (int shift = 0; shift < 35; shift += 7) {
            if (at >= in.size()) return false;
            const uint8_t b = in[at++];
            v |= uint32_t(b & 127) << shift;
            if (!(b & 128)) return true;
        }
        return false;
    };
    const size_t cells = size_t(rows) * cols;
    const auto unpack = [&](std::vector<uint32_t>& out) {
        out.clear(), out.reserve(cells);
        while (out.size() < cells) {
            uint32_t v = 0, n = 1;
            if (!take(v) || (!v && !take(n)) || !n || n > cells - out.size()) return false;
            out.insert(out.end(), n, v);
        }
        return true;
    };
    r.worn.clear();
    return unpack(r.ground) && (older || unpack(r.worn)) && at == in.size();
}

struct SoilMatch {
    double apart = 1;  // How far the riverbed is from the record: 0 is the same, and 1 is a map that no river has worn.
    double alike{};    // The share of the riverbed that is the same to a centimeter.
};
// Only the worn riverbed counts. Roads and pits stay while a river moves on, so they'd make two moments look the same.
inline SoilMatch match(const SoilRecord& r, const std::vector<uint32_t>& now) {
    constexpr int worn = 20, same = 10;  // Millimeters.
    int64_t bed = 0, equal = 0, moved = 0, wear = 0;
    for (size_t i = 0; i < r.ground.size(); ++i) {
        const int then = SoilRecord::change(r.ground[i]);
        if (!SoilRecord::wet(r.ground[i]) || std::abs(then) < worn) continue;
        const int by = std::abs(then - SoilRecord::change(now[i]));
        ++bed, equal += by <= same, moved += by, wear += std::abs(then);
    }
    return bed ? SoilMatch{double(moved) / double(wear), double(equal) / double(bed)} : SoilMatch{};
}
// The soil that the river took since the record, in cubic meters: the change in the water and within 3 cells of it, where
// the banks slide in. Skip changes of `dug` millimeters or more.
inline double takenSince(const SoilRecord& r, const std::vector<uint32_t>& now, int rows, int cols, double area, int dug) {
    constexpr int bank = 3;
    int64_t lower = 0;
    for (int y = 0; y < rows; ++y)
        for (int x = 0; x < cols; ++x) {
            const size_t i = size_t(y) * cols + x;
            const int more = SoilRecord::change(r.ground[i]) - SoilRecord::change(now[i]);
            if (!more || std::abs(more) >= dug) continue;
            bool beside = false;
            for (int v = std::max(0, y - bank); v <= std::min(rows - 1, y + bank) && !beside; ++v)
                for (int u = std::max(0, x - bank); u <= std::min(cols - 1, x + bank) && !beside; ++u)
                    beside = SoilRecord::wet(r.ground[size_t(v) * cols + u]);
            if (beside) lower += more;
        }
    return double(lower) / 1000 * area;
}

// ---- The game's own folder: %APPDATA%\Dirt Town\ACCOUNT\saves, with copies of older saves in `backup`.
inline std::wstring gameFolder() {
    wchar_t path[MAX_PATH];
    const DWORD n = GetEnvironmentVariableW(L"APPDATA", path, MAX_PATH);
    return n && n < MAX_PATH ? std::wstring(path, n) + L"\\Dirt Town" : std::wstring{};
}
inline std::wstring (*savesRoot)() = gameFolder;  // The tests use their own.
template <class Visit> void eachFile(const std::wstring& pattern, Visit visit) {
    WIN32_FIND_DATAW found;
    const HANDLE h = FindFirstFileW(pattern.c_str(), &found);
    if (h == INVALID_HANDLE_VALUE) return;
    do visit(found);
    while (FindNextFileW(h, &found));
    FindClose(h);
}
template <class Visit> void eachPlayer(const std::wstring& game, Visit visit) {
    if (game.empty()) return;
    eachFile(game + L"\\*", [&](const WIN32_FIND_DATAW& f) {
        if ((f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && f.cFileName[0] != L'.') visit(game + L"\\" + f.cFileName);
    });
}

// Tells when the game writes a save.
class SaveWatch {
  public:
    explicit SaveWatch(const std::wstring& game) {
        eachPlayer(game, [&](const std::wstring& player) {
            const HANDLE h = FindFirstChangeNotificationW((player + L"\\saves").c_str(), FALSE,
                                                          FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE);
            if (h != INVALID_HANDLE_VALUE) folders.push_back(h);
        });
    }
    ~SaveWatch() {
        for (const HANDLE h : folders) FindCloseChangeNotification(h);
    }
    SaveWatch(const SaveWatch&) = delete;
    SaveWatch& operator=(const SaveWatch&) = delete;
    bool found() const { return !folders.empty(); }
    // One save can change the folder several times within a moment. Only the first change counts.
    bool saved() {
        bool any = false;
        for (const HANDLE h : folders)
            if (WaitForSingleObject(h, 0) == WAIT_OBJECT_0) any = true, FindNextChangeNotification(h);
        const auto now = GetTickCount64();
        if (!any || now < quiet) return false;
        quiet = now + 2000;
        return true;
    }

  private:
    std::vector<HANDLE> folders;
    ULONGLONG quiet{};
};

// The records of one map, oldest first. A name is the map's key and the time.
inline std::vector<std::pair<int64_t, std::wstring>> soilRecords(const std::wstring& folder, uint64_t key) {
    std::vector<std::pair<int64_t, std::wstring>> all;
    if (folder.empty()) return all;
    wchar_t pattern[48];
    swprintf_s(pattern, L"\\%016llx-*.account", key);
    eachFile(folder + pattern, [&](const WIN32_FIND_DATAW& f) {
        if (std::wcslen(f.cFileName) > 17) all.push_back({int64_t(std::wcstoull(f.cFileName + 17, nullptr, 16)), folder + L"\\" + f.cFileName});
    });
    std::sort(all.begin(), all.end());
    return all;
}
inline int64_t fileTime(const FILETIME& t) { return int64_t(uint64_t(t.dwHighDateTime) << 32 | t.dwLowDateTime); }
// Drop the oldest records past `most`, except the ones that a save still needs: for each save, the last one before it.
inline void pruneSoil(const std::wstring& folder, uint64_t key, const std::wstring& game, size_t most = 100) {
    const auto all = soilRecords(folder, key);
    if (all.size() <= most) return;
    std::vector<uint8_t> needed(all.size());
    eachPlayer(game, [&](const std::wstring& player) {
        for (const wchar_t* sub : {L"\\saves\\*.save", L"\\backup\\*.save", L"\\backup\\kept\\*.save"})
            eachFile(player + sub, [&](const WIN32_FIND_DATAW& f) {
                const int64_t written = fileTime(f.ftLastWriteTime) + 10 * 10'000'000ll;  // The record can come a moment later.
                const auto after = std::upper_bound(all.begin(), all.end(), written, [](int64_t t, const auto& r) { return t < r.first; });
                if (after != all.begin()) needed[after - all.begin() - 1] = 1;
            });
    });
    for (size_t i = 0; i + most < all.size(); ++i)
        if (!needed[i]) DeleteFileW(all[i].second.c_str());
}

}  // namespace erosion
