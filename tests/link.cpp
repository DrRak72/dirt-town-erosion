// Co-op regressions on the game's simulated queues. Each strip of 32 rows is one block.
#include <cstdio>
#include <utility>
#include "../src/link.h"
#include "coop.h"

namespace {
using erosion::Link;
int failures{};
#define CHECK(x) do { if (!(x)) { std::printf("%s:%d: %s\n", __FILE__, __LINE__, #x); ++failures; } } while (false)

struct Site {
    static constexpr int blocks = 40;
    coop::Net net;
    Link link;
    std::vector<hover::Cell> ground = std::vector<hover::Cell>(blocks * 1024);

    Site() { net.open(false, 32, 1, blocks); }
    void step() {
        net.run(ground);
        link.read(net.address());
        CHECK(link.room >= 0 && link.pending() >= 0 && link.room + link.pending() <= 222);
    }
    void dig(int block, int column = 0) {
        const int i = block * 1024 + column;
        ground[i].thickness[0] += .01f;
        net.mark(i);
    }
    bool erode(int block, int column = 0) {
        if (link.room <= 0 || !link.fits(block)) return false;
        dig(block, column);
        link.add(block, column);
        return true;
    }
};

void splitQueues(int busy) {
    Site s;
    // The host's first packet is full of digging. A second guest joins in time to get blocks 1 and 2 a packet earlier.
    auto& host = s.net.join(0, true, 0, s.ground);
    for (int i = 0; i < 222; ++i) s.dig(0, i);
    s.step();
    auto& guest = s.net.join(2, false, 32, s.ground);
    CHECK(s.erode(1) && s.erode(2));
    while (s.net.step < 6) s.step();
    CHECK(host.queue.size() == 2 && guest.queue.empty());
    CHECK(s.link.room == 220 && s.link.pending() == 2);

    // A player fills the guest's queue. Revisiting block 1 takes a new slot for the guest alone.
    for (int b = 0; b < busy; ++b) s.dig(3 + b);
    s.step();
    CHECK(s.erode(1, 1) == (busy < 24));
    CHECK(s.erode(1, 2) == (busy < 24));
    CHECK(s.erode(2, 1) == (busy < 23));
    CHECK(!s.erode(36));
    s.step();
    // At the limit, writes can still finish a block that both players have queued.
    CHECK(s.erode(1, 3) == (busy < 24));
    CHECK(!s.erode(36));
    while (s.net.step < 48) s.step();
    CHECK(guest.forgotten == 0);
    CHECK(std::memcmp(guest.ground.data(), s.ground.data(), s.ground.size() * sizeof(hover::Cell)) == 0);
    CHECK(std::memcmp(host.ground.data(), s.ground.data(), s.ground.size() * sizeof(hover::Cell)) == 0);
    CHECK(s.link.room == 222 && s.link.pending() == 0);
    CHECK(s.erode(36));
}

void stalledHost() {
    Site s;
    s.net.join(0, true, 0, s.ground);
    s.step();
    for (int i = 0; i < 222; ++i) CHECK(s.erode(1, i));
    CHECK(s.link.pending() == 222);
    s.step();
    CHECK(s.link.connected && s.link.room == 0 && !s.erode(2));

    // The host drops out of the list for one step. Nothing was sent, so the packet is still full on return.
    auto away = std::move(s.net.players);
    s.net.players.clear();
    s.step();
    CHECK(s.link.limited && !s.erode(2) && s.link.sent == 0);
    CHECK(!s.link.connected && s.link.pending() == 222);
    s.net.players = std::move(away);
    s.step();
    CHECK(s.link.room == 0 && !s.erode(2));
    while (s.net.step < 6) s.step();
    CHECK(s.link.sent == 222 && s.link.room == 222);

    // With the host still present, the game can turn off ground transmission.
    s.net.memory[0x80] = 0;
    s.link.read(s.net.address());
    CHECK(!s.link.connected && !s.erode(2));
    s.step();
    CHECK(s.link.connected && s.erode(2) && s.erode(2));
    CHECK(s.link.pending() == 1);
    s.step();
    CHECK(s.link.pending() == 1 && s.link.room == 221);
    while (s.net.step < 12) s.step();
    CHECK(s.link.pending() == 0 && s.link.sent == 223);
}

void playerChanges() {
    Site s;
    s.net.open(true, 32, 1, Site::blocks);
    auto& one = s.net.join(1, false, 32, s.ground);
    for (int b = 0; b < 37; ++b) s.dig(b);
    s.step();
    CHECK(s.link.lost == 5);

    // A reloading player keeps the same counter. The second player's drops still count while the first is away.
    s.net.join(2, false, 32, s.ground);
    one.loading = true;
    for (int b = 0; b < 34; ++b) s.dig(b);
    s.step();
    CHECK(s.link.lost == 7);
    one.loading = false;
    s.step();
    CHECK(s.link.lost == 7);
    s.net.players.pop_front();
    s.dig(36);
    s.step();
    CHECK(s.link.lost == 8);
}

void incompleteRoster() {
    coop::Net net;
    net.open(true, 32, 1, 1);
    Link link;
    link.read(net.address());
    CHECK(!link.limited);
    // The reader can track 64 player slots. It must pause if it can't account for every queue.
    uintptr_t entries[65]{};
    for (uint64_t count : {1, 65}) {
        const auto list = count == 1 ? uintptr_t{} : uintptr_t(entries);
        std::memcpy(net.memory.data() + 0x1460, &list, sizeof list);
        std::memcpy(net.memory.data() + 0x1468, &count, sizeof count);
        link.read(net.address());
        CHECK(link.limited && !link.connected && !link.room);
    }
    net.publish();
    link.read(net.address());
    CHECK(!link.limited);
}

// A guest digs 2,000 columns while the river could fill every packet to the host. Damp ground also keeps
// marking 400 columns. Erosion may already have queued a packet when the player starts digging.
int digging(int start, bool active) {
    Site s;
    auto& host = s.net.join(0, true, 0, s.ground);
    int elapsed = 0, written = 0, before = 0;
    for (int t = 0; t < start + 180; ++t) {
        if (t == start) before = written;
        if (active)
            while (s.erode(0, written % 1024)) ++written;
        for (int b = 1; b <= 4; ++b)
            for (int i = 0; i < 100; ++i) s.net.mark(b * 1024 + i);
        if (t == start)
            for (int b = 5; b <= 8; ++b)
                for (int i = 0; i < 500; ++i) s.dig(b, i);
        s.step();
        if (t >= start && !elapsed && host.queue.lower_bound(5) == host.queue.end()) elapsed = t - start + 1;
    }
    CHECK(elapsed > 0);
    if (active) CHECK(before > 0 && written > before);
    return elapsed;
}

void priority() {
    // Try each starting point in the 36-step cycle of damp ground. Limit the average extra wait to two sends.
    int extra = 0;
    for (int t = 120; t < 156; ++t) extra += digging(t, true) - digging(t, false);
    std::printf("Extra delay for 2,000 columns of digging averaged %.1f steps.\n", extra / 36.);
    CHECK(extra <= 36 * 12);
}
// Every block of a river has a change waiting, and the link takes 4 of 40 a turn. Two deep pools always have the largest.
// They must not get more turns than the rest, or they turn into craters.
void turns() {
    constexpr int blocks = 40, each = 4, rounds = 5;
    erosion::Turns turns;
    std::vector<int> count(blocks);
    for (int pass = 0; pass < rounds * blocks / each; ++pass) {
        std::vector<std::pair<float, int>> score;
        for (int b = 0; b < blocks; ++b) score.push_back({b == 7 || b == 23 ? -1.f : -.25f, b * 8});
        std::sort(score.begin(), score.end());
        turns.order(score, [](int corner) { return corner / 8; });
        if (pass == 0) CHECK(score[0].second == 7 * 8 && score[1].second == 23 * 8);  // The largest first among equals.
        for (int k = 0; k < each; ++k) ++count[score[k].second / 8], turns.took(score[k].second / 8);
    }
    const auto [least, most] = std::minmax_element(count.begin(), count.end());
    std::printf("Each block had %d to %d of %d turns.\n", *least, *most, rounds);
    CHECK(*least == rounds && *most == rounds);
}
}  // namespace

int main() {
    for (int busy : {22, 23, 24, 32}) splitQueues(busy);
    stalledHost();
    playerChanges();
    incompleteRoster();
    priority();
    turns();
    if (!failures) std::puts("Co-op queue checks passed.");
    return failures != 0;
}
