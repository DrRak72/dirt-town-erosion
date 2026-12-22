// A stand-in for the game's co-op queues, as traced in build 27535554: 0xBEBF10 fills them and 0xC0B940 sends. It keeps
// a copy of the ground for every other player, so a test can check that each change arrives.
#pragma once
#include <array>
#include <cmath>
#include <cstring>
#include <deque>
#include <map>
#include <vector>

namespace coop {
using hover::Cell;
using Bits = std::array<uint32_t, 32>;

struct Player {
    int number{};
    bool host{}, loading{};
    uint64_t limit{};  // Blocks its queue holds. 0 means no limit.
    std::vector<Cell> ground;
    long long forgotten{}, received{};

    struct Entry {
        Bits bits{};
        int marked{}, cursor{};
    };
    struct Node {
        uint8_t bytes[0xB0];
    };
    std::map<int, Entry> queue;
    std::vector<int> sentAt;  // Step at which each column was last sent.
    int next{};               // The block to start with.
    std::deque<Node> nodes;
    std::vector<uint8_t> memory = std::vector<uint8_t>(0x1300);

    template <class T> void put(size_t at, T value) { std::memcpy(memory.data() + at, &value, sizeof value); }
    // Lay the queue out as the game's std::map does: a balanced tree with children at +0x10 and +0x18.
    void publish() {
        put(8, number), put(0xC, uint8_t(host)), put(0xD, uint8_t(0)), put(0x90, loading ? -1 : 100);
        put(0x338, limit), put(0x368, uint64_t(queue.size())), put(0x3A8, forgotten);
        nodes.assign(queue.size(), {});
        std::vector<uintptr_t> at;
        for (const auto& [block, entry] : queue) {
            auto* b = nodes[at.size()].bytes;
            std::memcpy(b + 0x20, &block, 4), std::memcpy(b + 0x24, entry.bits.data(), 128);
            at.push_back(uintptr_t(b));
        }
        const auto build = [&](auto& self, size_t from, size_t to) -> uintptr_t {
            if (from == to) return 0;
            const size_t mid = (from + to) / 2;
            const uintptr_t left = self(self, from, mid), right = self(self, mid + 1, to);
            std::memcpy(reinterpret_cast<void*>(at[mid] + 0x10), &left, 8), std::memcpy(reinterpret_cast<void*>(at[mid] + 0x18), &right, 8);
            return at[mid];
        };
        put(0x350, build(build, 0, at.size()));
    }
};

struct Net {
    bool host{}, down{};  // `down`: the connection is lost.
    int width{}, across{}, step{}, most{};
    std::vector<Bits> marks;        // Columns that changed since the last step.
    std::vector<uint8_t> dirty;
    std::deque<Player> players;
    std::vector<uint8_t> memory = std::vector<uint8_t>(0x1C00);
    std::vector<uintptr_t> links;

    void open(bool isHost, int w, int blocksAcross, int blocks) {
        host = isHost, width = w, across = blocksAcross, step = 0;
        marks.assign(blocks, {}), dirty.assign(blocks, 0), players.clear();
        publish();
    }
    Player& join(int number, bool isHost, uint64_t limit, const std::vector<Cell>& ground) {
        auto& p = players.emplace_back();
        p.number = number, p.host = isHost, p.limit = limit, p.ground = ground;
        p.sentAt.assign(ground.size(), -100000);
        publish();
        return p;
    }
    void mark(uint32_t index) {
        const int z = int(index) / width, x = int(index) % width, b = z / 32 * across + x / 32;
        marks[b][z % 32] |= 1u << x % 32;
        dirty[b] = 1;
    }
    uintptr_t address() const { return uintptr_t(memory.data()); }
    void publish() {
        links.clear();
        for (auto& p : players) p.publish(), links.push_back(uintptr_t(p.memory.data()));
        const uintptr_t list = uintptr_t(links.data());
        const uint64_t count = links.size();
        memory[0x1BBC] = host, memory[0x80] = down ? 0 : 0x80;
        std::memcpy(memory.data() + 0x1460, &list, 8), std::memcpy(memory.data() + 0x1468, &count, 8);
    }
    // One of the game's steps.
    void run(const std::vector<Cell>& ground) {
        ++step;
        for (int b = 0; b < int(marks.size()); ++b) {
            if (!std::exchange(dirty[b], uint8_t(0))) continue;
            for (auto& p : players) {
                if (p.loading && (host || !p.host)) continue;
                if (!p.queue.count(b) && p.limit && p.queue.size() >= p.limit) {
                    auto oldest = p.queue.begin();
                    for (auto it = p.queue.begin(); it != p.queue.end(); ++it)
                        if (it->second.marked < oldest->second.marked) oldest = it;
                    p.queue.erase(oldest), ++p.forgotten;
                }
                auto& e = p.queue[b];
                e.marked = step;
                for (int k = 0; k < 32; ++k) e.bits[k] |= marks[b][k];
            }
            marks[b] = {};
        }
        for (auto& p : players) {
            most = std::max(most, int(p.queue.size()));
            if (step % 6 == 0) send(p, ground);
        }
        publish();
    }

  private:
    // Up to 222 columns, block by block. A small change to a column that was sent within the last 36 steps waits.
    void send(Player& p, const std::vector<Cell>& ground) {
        int left = 222;
        std::vector<int> order;
        for (auto it = p.queue.lower_bound(p.next); it != p.queue.end(); ++it) order.push_back(it->first);
        for (auto it = p.queue.begin(); it != p.queue.end() && it->first < p.next; ++it) order.push_back(it->first);
        for (int b : order) {
            p.next = b;
            if (!left) return;
            auto& e = p.queue[b];
            const int from = e.cursor;
            for (int k = 0; k < 1024 && left; ++k) {
                const int i = (from + k) % 1024;
                e.cursor = (i + 1) % 1024;
                if (!(e.bits[i / 32] >> i % 32 & 1)) continue;
                const size_t at = size_t(b / across * 32 + i / 32) * width + b % across * 32 + i % 32;
                const Cell &now = ground[at], &was = p.ground[at];
                if (step - p.sentAt[at] < 36 && !std::memcmp(now.material, was.material, 4) && std::abs(now.height() - was.height()) < .005f) continue;
                p.ground[at] = now, p.sentAt[at] = step, ++p.received, --left;
                e.bits[i / 32] &= ~(1u << i % 32);
            }
            if (e.bits == Bits{}) p.queue.erase(b);
        }
    }
};
}  // namespace coop
