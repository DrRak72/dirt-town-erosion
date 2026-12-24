// Lend the water most of the soil that it takes to fill it, so the riverbed doesn't pay for it.
//
// Over speed 200, each grain in the water stands for up to 50 grains (see `realCarry`). A river then needs up to 50 times
// as much soil to fill its water. When all of that came out of the bed, it stayed in the water: after 30 minutes on
// Valley at speed 10,000, the river held 96% of what it had cut, and its bed was 2.3 m lower on average.
//
// The bed supplies the real share of the load, and the rest is lent. When the load grows, part of the soil that the
// water picks up leaves the bed as it is. When the load shrinks, that much of the settling soil doesn't build the bed.
// Borrowed soil that left the map comes out of the soil that waits for the springs.
// What the bed loses then matches what leaves the river plus the real load, as it does at speed 200 or less, where
// nothing is lent.
//
// Each river has its own account. Otherwise, a large river that fills up would stop the cuts of a small one, but not
// its deposits.
#pragma once
#include "recycle.h"
#include <numeric>

namespace erosion {
class Loan {
  public:
    // Soil on loan, as a depth summed over cells. Multiply by the cell area for the volume.
    double total() const {
        double sum = 0;
        for (double amount : lent) sum += amount;
        return sum;
    }

    // Take the loan out of the planned bed change. Call after `plan` and before `soften`.
    void settle(World& w, const Params& p, Recycler& rivers) {
        const double borrowed = 1 - std::min(1., double(realCarry) / p.cmax);
        if (borrowed == 0 && lent.empty()) return;
        std::vector<Account> all = open(w, rivers);
        bool idle = true;
        for (size_t k = 0; k < all.size(); ++k) {
            Account& a = all[k];
            if (int(k) != river(rivers, int(k))) continue;
            const double need = borrowed * a.load - a.lent;
            if (need > 0 && a.cut > 0) a.keepCut = float(std::max(0., 1 - need / a.cut));
            if (need < 0 && a.fill > 0) a.keepFill = float(std::max(0., 1 + need / a.fill));
            idle &= a.keepCut == 1 && a.keepFill == 1;
        }
        if (!idle)
            visit(w, [&](int i) {
                const float dz = w.f[DZ][i];
                if (dz == 0 || returning(w, i)) return;
                Account& a = all[river(rivers, account(w, rivers, i))];
                const float keep = dz < 0 ? a.keepCut : a.keepFill;
                if (keep == 1) return;
                for (int k : {DZ, DDEP, DDS, DLAG}) w.f[k][i] *= keep;
                a.lent += double(w.f[DZ][i]) - dz;
            });
        for (Account& a : all) a.debt = a.lent - a.load;  // Water can't owe more soil than it holds.
        collect(all, rivers);
        close(all, rivers);
    }

    // Erosion stops. Take the borrowed soil out of the water, so that only real soil settles.
    void forgive(World& w, Recycler& rivers) {
        if (lent.empty()) return;
        for (int k : {DS, DM, DZ}) std::memset(w.f[k], 0, w.size() * 4);
        std::vector<Account> all = open(w, rivers);
        for (Account& a : all) a.keepFill = a.load > 0 ? float(std::clamp(1 - a.lent / a.load, 0., 1.)) : 1;
        visit(w, [&](int i) {
            const double load = double(w.f[S][i]) + w.f[M][i];
            if (!(load > 0)) return;
            Account& a = all[river(rivers, account(w, rivers, i))];
            w.f[S][i] *= a.keepFill, w.f[M][i] *= a.keepFill;
            a.lent -= load - w.f[S][i] - w.f[M][i];
        });
        for (Account& a : all) a.debt = a.lent;
        collect(all, rivers);
        close(all, rivers);
    }

  private:
    struct Account {
        double load{}, cut{}, fill{}, lent{}, debt{};
        float keepCut = 1, keepFill = 1;  // Shares of the planned cuts and deposits that reach the bed.
    };
    std::vector<double> lent;  // By spring. The last entry is for water that no spring has reached.
    std::vector<int> cells;    // Where those springs are.

    template <class Visit> static void visit(const World& w, Visit each) {
        for (int by = 0; by < w.br; ++by)
            for (int u = w.rowStart[by]; u < w.rowStart[by + 1]; ++u)
                for (int y = 0; y < 8; ++y)
                    for (int i = w.at(by * 8 + y, w.use[u] * 8), e = i + 8; i < e; ++i) each(i);
    }
    // The game refused a deposit here, and it goes back to the water. No soil leaves the bed.
    static bool returning(const World& w, int i) { return w.f[ACC][i] > 0 && !w.accepts(i, 1); }
    // The spring whose water is here, or beside a dry bank.
    static int account(const World& w, const Recycler& rivers, int i) {
        for (int j : {i, i - 1, i + 1, i - w.stride, i + w.stride})
            if (const int k = rivers.spring(j); k >= 0) return k;
        return int(rivers.sources.size());
    }
    static int river(Recycler& rivers, int spring) {
        return spring < int(rivers.sources.size()) ? rivers.river(spring) : spring;
    }
    // Add up each river's soil under one of its springs.
    std::vector<Account> open(const World& w, Recycler& rivers) {
        const size_t count = rivers.sources.size();
        std::vector<Account> all(count + 1);
        loads.assign(count + 1, 0);
        visit(w, [&](int i) {
            const double load = double(w.f[S][i]) + w.f[M][i] + w.f[DS][i] + w.f[DM][i];
            const float dz = w.f[DZ][i];
            if (load == 0 && dz == 0) return;
            const int k = account(w, rivers, i);
            Account& a = all[river(rivers, k)];
            loads[k] += load, a.load += load;
            if (returning(w, i)) return;
            a.cut += std::max(-dz, 0.f), a.fill += std::max(dz, 0.f);
        });
        const auto same = [&] {
            if (lent.size() != count + 1) return false;
            for (size_t k = 0; k < count; ++k)
                if (cells[k] != rivers.sources[k].cell) return false;
            return true;
        };
        if (!same()) {
            // The springs changed. Share the loan by load.
            const double owed = total(), load = std::accumulate(loads.begin(), loads.end(), 0.);
            lent.assign(count + 1, 0), cells.resize(count);
            for (size_t k = 0; k < count; ++k) cells[k] = rivers.sources[k].cell;
            for (size_t k = 0; k <= count; ++k) lent[k] = load > 0 ? owed * loads[k] / load : k == count ? owed : 0;
        }
        for (size_t k = 0; k <= count; ++k) all[river(rivers, int(k))].lent += lent[k];
        return all;
    }
    // Repay each river's debt from its soil that waits off the map.
    static void collect(std::vector<Account>& all, Recycler& rivers) {
        const auto pay = [&](Account& a, Recycler::Source& from) {
            if (!(a.debt > 0)) return;
            const double paid = rivers.withdraw(from, a.debt);
            a.debt -= paid, a.lent -= paid;
        };
        pay(all.back(), rivers.strayed);
        // Water that no spring had reached can join a river later, and a river can run dry. The others owe their debt.
        double moved = 0, load = 0;
        const auto gone = [&](const Account& a) { return &a == &all.back() || a.load == 0; };
        for (const Account& a : all)
            if (!gone(a)) load += a.load;
        if (load > 0) {
            for (Account& a : all)
                if (gone(a) && a.debt > 0) moved += a.debt, a.lent -= a.debt, a.debt = 0;
            for (Account& a : all)
                if (!gone(a)) a.lent += moved * a.load / load, a.debt += moved * a.load / load;
        }
        for (auto& s : rivers.sources) pay(all[rivers.river(int(&s - rivers.sources.data()))], s);
    }
    // Give each spring its share by load, so that a river can split later.
    void close(const std::vector<Account>& all, Recycler& rivers) {
        bool any = false;
        for (size_t k = 0; k < all.size(); ++k) {
            const int root = river(rivers, int(k));
            const Account& a = all[root];
            lent[k] = a.load > 0 ? a.lent * loads[k] / a.load : root == int(k) ? a.lent : 0;
            any |= std::abs(lent[k]) > 1e-6;
        }
        if (!any) lent.clear();
    }
    std::vector<double> loads;  // Soil in the water by spring, from `open` to `close`.
};
}  // namespace erosion
