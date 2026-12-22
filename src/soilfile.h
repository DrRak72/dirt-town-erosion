// Waiting sediment belongs to one visit. Only the original ground and river mask use the map cache.
#pragma once
#include <windows.h>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <share.h>
#include <string>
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
};

}  // namespace erosion
