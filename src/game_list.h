#pragma once
#include <cstddef>
#include <cstdint>

// Dirt Town 27535554 stores its lists as a pointer and two element counts.
// Earlier builds stored end pointers. The stride passed here must be the
// size of the element the game declares. The game keeps some tables as flat
// lists of numbers. Use rows() for those.
struct GameList {
    uintptr_t first;
    size_t size, capacity;

    // Reject values that cannot be a list before multiplying by a stride.
    bool valid() const {
        return size <= capacity && capacity <= (size_t(1) << 32) && (first || !size);
    }
    bool empty() const { return valid() && !size; }
    size_t count(size_t) const { return first && valid() ? size : 0; }
    size_t rows(size_t perRow) const { return size % perRow ? 0 : count(0) / perRow; }
    uintptr_t end(size_t stride) const { return first + count(stride) * stride; }
};
static_assert(sizeof(GameList) == 24);
