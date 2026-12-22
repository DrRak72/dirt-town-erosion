// Reads the map file's own water settings from a loaded site, build 27535554. Player changes to springs live in a
// separate list, so this is the map as its author made it, also on a guest and on an old save.
#pragma once
#include "rivers.h"
#include "soil.h"

namespace erosion {

inline bool readRecipe(uintptr_t site, Recipe& out) {
    out = {};
    out.openEdge = Peek<uint8_t>(site + 0x38E8) != 0;
    struct Row {
        float x, z, radius, level, rate, width, length, closedEdge;
    };
    const auto springs = Peek<GameList>(site + 0x25A8);
    if (!springs.valid() || springs.size > 100000) return false;
    for (size_t i = 0; i < springs.count(sizeof(Row)); ++i) {
        const auto r = Peek<Row>(springs.first + i * sizeof(Row));
        if (std::isfinite(r.x + r.z + r.radius + r.level + r.rate + r.closedEdge))
            out.springs.push_back({r.x, r.z, std::max(0.f, r.radius), r.level, r.rate, r.closedEdge});
    }
    // Two kinds of placed water: `water_level` brushes and `pond` shapes.
    constexpr size_t brushRow = 0x8A0, pondRow = 0x3F0, pointRow = 0x50;
    const auto brushes = Peek<GameList>(site + 0x29F8);
    if (brushes.valid() && brushes.size < 10000000)
        for (size_t i = 0; i < brushes.count(brushRow); ++i) {
            const auto r = brushes.first + i * brushRow;
            if (Peek<uint8_t>(r + 0x28) != 0x0A) continue;
            const Pond p{Peek<float>(r + 0x50), Peek<float>(r + 0x54), Peek<float>(r + 0x58), Peek<float>(r + 0x64), {}};
            if (std::isfinite(p.x + p.z + p.radius + p.level) && p.radius > 0) out.ponds.push_back(p);
        }
    const auto shapes = Peek<GameList>(site + 0x60D0);
    if (shapes.valid() && shapes.size < 1000000)
        for (size_t i = 0; i < shapes.count(pondRow); ++i) {
            const auto r = shapes.first + i * pondRow;
            const auto kind = Peek<const char*>(r);
            if (!kind || Peek<size_t>(r + 8) != 4 || std::memcmp(kind, "pond", 4)) continue;
            Pond p{Peek<float>(r + 0x40), Peek<float>(r + 0x44), Peek<float>(r + 0x48), Peek<float>(r + 0x25C), {}};
            if (!std::isfinite(p.x + p.z + p.level)) continue;
            const auto points = Peek<GameList>(r + 0x118);
            for (size_t j = 0; j < std::min<size_t>(points.count(pointRow), 100000); ++j)
                p.outline.push_back({Peek<float>(points.first + j * pointRow), Peek<float>(points.first + j * pointRow + 4)});
            if (p.outline.empty() && !Peek<uint8_t>(r + 0x2A0)) {
                const float w = Peek<float>(r + 0x50) / 2, h = Peek<float>(r + 0x54) / 2;
                p.outline = {{p.x - w, p.z - h}, {p.x + w, p.z - h}, {p.x + w, p.z + h}, {p.x - w, p.z + h}};
            }
            out.ponds.push_back(std::move(p));
        }
    return true;
}

}  // namespace erosion
