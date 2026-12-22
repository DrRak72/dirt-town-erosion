// Watches the game's co-op queue, so that the mod changes ground only as fast as the game can send it.
#pragma once
#include "soil.h"
#include <algorithm>
#include <array>
#include <bit>
#include <vector>

namespace erosion {

// How the game shares ground: it marks every column that changes, and each step it adds the marks to one queue per
// player it sends to. Every sixth step it sends each player up to 222 columns, 8,192 bytes at 37 bytes a column.
//
// The queue toward the host has no limit. A queue toward any other player holds 32 blocks. When another block comes, the
// game forgets the oldest one, and that player misses those changes.
//
// Only the mod's own columns count against the limit. Wet ground marks itself again and again, and the game holds such
// small changes back for up to 36 steps, so the whole queue is hardly ever empty.
class Link {
  public:
    static constexpr int perSend = 222, blockLimit = 24;

    bool limited{};      // Other players receive this game's changes, or should. Write no more than `room` columns.
    bool connected{};    // The host is reachable and the game allows ground updates, even if the queue is full.
    int room{};          // Columns that can still be written before the next network step.
    int longest{};       // Most blocks seen in one queue, for the log to read and clear.
    long long sent{};    // Columns of the mod that have left the queue, for the log to read and clear.
    long long lost{};    // Blocks the game forgot, from any cause.

    int pending() const { return outstanding; }  // Distinct columns still waiting for at least one player.

    // Whether a change in this block fits in every player's queue.
    bool fits(int block) const {
        if (!full) return true;
        const auto* w = find(block);
        return w && (w->queued & full) == full;
    }
    // The mod changed a column. `column` counts row by row within the block, 0 to 1,023.
    void add(int block, int column) {
        Wait* w = const_cast<Wait*>(find(block));
        if (!w) waiting.push_back({block}), w = &waiting.back();
        // Players can finish the same block at different times. Reserve one slot per recipient that needs it.
        for (auto missing = bounded & ~w->queued; missing; missing &= missing - 1) {
            const int i = std::countr_zero(missing);
            if (--spare[i] == 0) full |= uint64_t(1) << i;
        }
        w->queued = bounded;
        auto& marks = w->mask[column / 32];
        const auto bit = 1u << column % 32;
        if (!(marks & bit)) ++outstanding;
        marks |= bit;
        --room;
    }
    // Read the queues. Call after each of the game's network steps, on its thread.
    void read(uintptr_t net) {
        const bool host = Peek<uint8_t>(net + 0x1BBC) != 0;
        const auto list = Peek<uintptr_t>(net + 0x1460);
        const auto count = Peek<uint64_t>(net + 0x1468);
        // Never approve writes from a partial view of the recipients.
        if (count > spare.size() || (count && !list)) {
            limited = true, connected = false, room = 0;
            return;
        }
        bool anyone = false, reachesHost = host;
        int other = 0;
        for (auto& counter : drops) counter.present = false;
        bounded = full = 0;
        for (auto& w : waiting) w.queued = 0, w.left = {};
        for (uint64_t i = 0; i < count; ++i) {
            const auto link = Peek<uintptr_t>(list + i * 8);
            if (!link) continue;
            const int player = Peek<int>(link + 8);
            if (player < 0) continue;
            const auto counter = std::find_if(drops.begin(), drops.end(), [&](const Drop& d) { return d.player == player; });
            if (counter != drops.end()) counter->present = true;
            // The same rule as the game's: a player who is still loading gets the whole map later.
            const bool toHost = Peek<uint8_t>(link + 0xC) != 0;
            if (Peek<int>(link + 0x90) < 0 && (host || (!toHost && Peek<uint8_t>(link + 0xD)))) continue;
            anyone = true;
            reachesHost |= toHost;
            const int blocks = int(Peek<uint64_t>(link + 0x368));
            longest = std::max(longest, blocks);
            const uint64_t bit = uint64_t(1) << i;
            if (const auto limit = Peek<uint64_t>(link + 0x338)) {
                bounded |= bit;
                spare[i] = int(std::min<uint64_t>(blockLimit, limit)) - blocks;
                if (spare[i] <= 0) full |= bit;
            }
            // Each player's count is cumulative. A player leaving or reloading mustn't hide another player's drops.
            const auto forgotten = Peek<long long>(link + 0x3A8);
            if (counter != drops.end()) {
                lost += forgotten >= counter->total ? forgotten - counter->total : forgotten;
                counter->total = forgotten;
            } else if (forgotten > 0) {
                lost += forgotten;
                drops.push_back({player, forgotten, true});
            }
            int outside = blocks;
            for (auto& w : waiting)
                if (const auto at = node(link, w.block)) {
                    --outside;
                    w.queued |= bit;
                    for (int k = 0; k < 32; ++k) w.left[k] |= w.mask[k] & Peek<uint32_t>(at + 0x24 + k * 4);
                }
            other = std::max(other, outside);
        }
        std::erase_if(drops, [](const Drop& d) { return !d.present; });
        limited = !host || anyone;
        connected = reachesHost && (Peek<uint8_t>(net + 0x80) & 0x80);
        // Losing the connection doesn't send a packet. Keep its marks until the queues are visible again.
        if (limited && !connected) {
            room = 0;
            return;
        }
        int unsent = 0;
        for (auto& w : waiting) {
            for (uint32_t m : w.left) unsent += std::popcount(m);
            w.mask = w.left;
        }
        std::erase_if(waiting, [](const Wait& w) { return w.mask == Mask{}; });
        if (anyone) sent += outstanding - unsent;
        outstanding = unsent;
        room = std::max(0, perSend - unsent);
        if (anyone && busy(other)) room = 0;
    }

  private:
    using Mask = std::array<uint32_t, 32>;
    struct Wait {
        int block;
        uint64_t queued{};  // One bit per player who still has this block or has a slot reserved for it.
        Mask mask{}, left{};
    };
    std::vector<Wait> waiting;    // The mod's columns that are still in a queue. At most 222, so at most a few blocks.
    int outstanding{};
    std::array<int, 64> spare{};  // Free slots in each limited queue, with room left for digging.
    uint64_t bounded{}, full{};   // Queue masks rebuilt each step, so player order can change.
    struct Drop {
        int player;
        long long total;
        bool present;
    };
    std::vector<Drop> drops;

    // Give a burst of digging priority. Compare blocks outside the mod's queue with a full cycle of the game's
    // 36-step hold on damp ground. A single new block is common as the water spreads. A jump of two or more
    // gets up to two cycles to clear. Never wait for a damp queue to empty.
    int peak{}, previous{-1}, age{}, pause{}, baseline{}, last{};
    bool busy(int other) {
        constexpr int cycle = 36;
        const int normal = std::max(peak, previous);
        if (!pause && previous >= 0 && other >= normal + 2) pause = 2 * cycle, baseline = normal;
        peak = std::max(peak, other);
        if (++age == cycle) previous = peak, peak = age = 0;
        // A send can remove damp ground for a single step before the game marks it again.
        if (other <= baseline && last <= baseline) pause = 0;
        last = other;
        if (!pause) return false;
        --pause;
        return true;
    }

    const Wait* find(int block) const {
        for (const auto& w : waiting)
            if (w.block == block) return &w;
        return nullptr;
    }
    // A queue is a std::map from block number to marked columns: children at +0x10 and +0x18, the number at +0x20.
    static uintptr_t node(uintptr_t link, int block) {
        auto at = Peek<uintptr_t>(link + 0x350);
        for (int depth = 0; at && depth < 64; ++depth) {
            const int here = Peek<int>(at + 0x20);
            if (here == block) return at;
            at = Peek<uintptr_t>(at + (here < block ? 0x18 : 0x10));
        }
        return 0;
    }
};

// Shares a slow link among the blocks that have changes to write. The limit on a single change grows with the depth of the
// water, so sending the largest changes first would give the deepest spots every turn. They would become craters while the
// rest of the river waits. Start with the blocks that have waited the longest instead.
class Turns {
  public:
    // Put the blocks in `score` in order. Blocks that last had the same turn keep their order, largest change first.
    // `block` finds the number of a block from its first cell.
    template <class Block> void order(std::vector<std::pair<float, int>>& score, Block block) {
        ++turn;
        const auto last = [&](int corner) {
            const size_t b = size_t(block(corner));
            return b < served.size() ? served[b] : 0;
        };
        std::stable_sort(score.begin(), score.end(), [&](const auto& a, const auto& b) { return last(a.second) < last(b.second); });
    }
    void took(int block) {
        if (size_t(block) >= served.size()) served.resize(size_t(block) + 1);
        served[block] = turn;
    }

  private:
    std::vector<int> served;  // The turn that each block last had. 0 for none.
    int turn{};
};

}  // namespace erosion
