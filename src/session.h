// One site's erosion. The simulation thread reads the ground and writes the changes. Builder threads rebuild the original
// map in the background under the game's shared lock, the way the game's own tile worker does, and the mod ends them
// before the game frees the site. One more thread runs the physics and another looks for the map's original rivers.
// Both of those work on copies, so the site can go away at any time.
#pragma once
#include "budget.h"
#include "ground.h"
#include "link.h"
#include "loan.h"
#include "soilfile.h"
#include "normal.h"
#include "transfer.h"
#ifdef RAK_EROSION_GPU
#include "gpu.h"
#endif
#include <bit>
#include <deque>
#include <atomic>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <numeric>
#include <string>
#include <thread>

namespace erosion {

// Functions in the game. The rebuild makes the map's original 32x32 block of columns from its recipe.
struct Engine {
    gt::earth::Engine ground{};
    void (*rebuild)(uintptr_t site, int blockX, int blockZ, Cell* out, void*, void*, void*){};
    int (*lock)(uintptr_t){};    // 0 once the shared lock is held.
    int (*unlock)(uintptr_t){};
};

struct Lock {
    SRWLOCK& gate;
    explicit Lock(SRWLOCK& g) : gate(g) { AcquireSRWLockExclusive(&gate); }
    ~Lock() { ReleaseSRWLockExclusive(&gate); }
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;
};

// Unloading: erosion is off, and the soil the water carried is being written. Done: everything that could be written is.
enum class Stage { Rebuilding, Scanning, Settling, Running, Unloading, Done, Failed };

struct Totals {
#ifdef RAK_EROSION_GPU
    cuda_flow::Profile gpu{};
    double gpuMs{}, gpuWaitMs{};
#endif
    double cut{}, fill{};            // Cubic meters that reached the game.
    double water{}, left{};          // Cubic meters of soil in the water, less the loan, and off the map, less what came back.
    double returned{}, held{};       // Cubic meters put back at the springs, and waiting for its turn.
    double pending{};                // Cubic meters planned and not written yet, as an absolute sum.
    double pendingCuts{}, pendingFills{};  // Terrain changes alone, excluding sediment corrections.
    double balance{}, dry{};         // Net unwritten fill, and the part of all fills stranded on dry land.
    double refused{};                // Forecast erosion canceled by a later ground survey.
    double dropped{}, carried{};     // Cubic meters the water dropped, and took away, when erosion was switched off.
    double raised{}, lowered{};      // Time lapse: cubic meters of ground that the game and players moved.
    double inflow{};                 // Time lapse: cubic meters of water a second from the springs, without the ones that hold a level.
    double columns{};                // Columns still to write while unloading, roughly.
    double queued{};                 // Cubic meters in those writes, excluding skipped changes.
    double flowMs{};                 // Physics time per game second.
    int64_t simulated{};             // Completed seconds of erosion, excluding startup and shutdown.
    int active{};                    // Blocks with water in or beside them.
    int late{};                      // Game seconds skipped because the physics fell behind.
};

class Session {
  public:
    const uintptr_t site;
    const int player;
    const bool solverOnly;  // Fixed for this session, including the GPU fallback.
    const bool lapse;       // `speed` is a time scale. See lapse.h.
    std::atomic<Stage> stage{Stage::Rebuilding};
    static constexpr int warmupSeconds = 120;
    std::atomic<int> warmed{};
    std::atomic<int> balancing{};  // Seconds of water so far while the mod looks for the river's balance, or 0.
    std::atomic<int> riverMinutes{};
    std::atomic<int> rebuilt{};    // Blocks of the original map rebuilt so far.
    int blockCount() const { return int(sampledBlock.size()); }
    int builderCount() const { return int(builders.size()); }
    // Read on the game thread only. A complete depth pass precedes the
    // terrain sweep. Detail inspections can interrupt that sweep.
    int scannedRows() const { return depthPasses ? frame.rows : int(depthRow); }
    int totalRows() const { return frame.rows; }
    int surveyed() const { return swept ? int(wet.size()) : int(sweep); }
    int surveySize() const { return int(wet.size()); }
    int checks() const { return int(probes.size()); }
    double rebuildMs{};            // Time until the original map was ready. Read it once `stage` leaves Rebuilding.
    std::atomic<bool> fromCopy{};  // The original map came from the saved copy.
    double tickMs{}, worst{};  // Total and longest time spent in `step`, for the log to read and clear.
    int ticks{};
    std::atomic<bool> riversDone{}, riversCached{};
    std::atomic<float> speed{20};
    std::atomic<bool> recycle{true};  // Return the soil that leaves the map to the springs.
    // 0 CPU, 1 CUDA, 2 DirectCompute, 3 CUDA time lapse, -1 retry with the next solver, -2 CPU after device failure.
    std::atomic<int> backend{};
    // Time lapse: days of real erosion so far, the speed that the river reached, and the speed of its bed.
    std::atomic<float> riverDays{}, pacedSpeed{}, bedSpeed{};
    std::atomic<bool> measuringSand{};
    std::atomic<int> gpuPercent{FrameBudget::initial};
    std::string deviceError;  // Read only after the worker publishes a negative backend.
    std::string takeNotice() { Lock lock(gate); return std::exchange(notice, {}); }  // A problem that the log should name.
    Link link;                 // Simulation thread only. The caller reads the game's queues into it.
    double stepMs{1000. / 60}; // Real time between steps, smoothed.
    // The game callbacks share a lock. Count only the running stage so map
    // preparation and final deposits don't distort the comparison.
    double lastFrame{}, frameTime{}, writeMs{};
    uint64_t frames{}, columnsWritten{}, writingTicks{}, tilesWritten{};
    void recordFrame(double nowMs) {
        if (stage != Stage::Running || unloadWanted) {
            lastFrame = 0;
            return;
        }
        if (lastFrame > 0 && nowMs > lastFrame) ++frames, frameTime += nowMs - lastFrame;
        lastFrame = nowMs;
    }

    // Call on the simulation thread. Throws if the ground can't be read.
    Session(uintptr_t s, int who, const Engine& e, const Recipe& map, std::wstring cacheFolder, VisitSoil& visit,
            bool native = false, int requested = 0, bool preview = false, bool timeLapse = false)
        : site(s), player(who), solverOnly(preview), lapse(timeLapse), engine(e), recipe(map), folder(std::move(cacheFolder)), waiting(visit) {
        link.limited = who > 0;
        ground.native = native;
        if (!ground.open(site, engine.ground) || !ground.materials.read(site)) throw 1;
        ground.materials.natural = lapse;
        const auto& g = ground.surface.grid;
        original.assign(size_t(g.w) * g.h, 0);
        const size_t columns = size_t(g.w) * g.h;
        if (native) {
            MEMORYSTATUSEX mem{};
            mem.dwLength = sizeof mem;
            if (g.size != .25f || !GlobalMemoryStatusEx(&mem) ||
                columns * 376ull > std::min(mem.ullAvailPhys, mem.ullAvailPageFile) / 2) {
                ground.native = false;
                if (!ground.open(site, engine.ground)) throw 1;
            }
        }
        ground.original = &original;
        wet.assign(ground.blocks(), 0);
        active.assign(ground.blocks(), 0);
        queued.assign(ground.blocks(), 0);
        look.assign(ground.blocks(), 0);
        sum.assign(ground.blocks(), 0);
        frame = ground.frame;
        width = g.w, height = g.h, blocksX = ground.blockCols(), blocksZ = ground.blockRows();
        originX = g.x0, originZ = g.z0;
        physicalX = g.blocks;
        sampledBlock.assign(size_t(physicalX) * ((height + 31) / 32), 0);
        if (!solverOnly) lastWrite.resize(sampledBlock.size());
        // Reserve CPU time for the game and run builders at reduced priority.
        const int threads = std::max(1, int(std::thread::hardware_concurrency()));
        const int count = std::clamp(requested ? requested : threads / 2 - 1, 1, std::min({8, threads, blockCount()}));
        builders.reserve(count);
        probes.resize(std::min(blockCount(), 16));
        sampled = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!sampled) throw 3;
        for (int i = 0; i < count; ++i)
            if (HANDLE h = CreateThread(nullptr, 0, [](void* p) -> DWORD {
                    auto& s = *static_cast<Session*>(p);
                    try {
                        s.build();
                    } catch (...) {
                        s.stop = true;
                        s.stage = Stage::Failed;
                        SetEvent(s.sampled);
                    }
                    return 0;
                }, this, CREATE_SUSPENDED, nullptr))
                builders.push_back(h);
        if (builders.empty()) {
            CloseHandle(sampled);
            throw 3;
        }
        probing = buildersLeft = int(builders.size());
        for (HANDLE h : builders) SetThreadPriority(h, THREAD_PRIORITY_BELOW_NORMAL), ResumeThread(h);
    }
    // Waits for the background threads. A builder stops after its current block, and the physics checks for a stop at
    // least every 2 seconds of simulated flow.
    ~Session() {
        stop = true;
        SetEvent(sampled);
        for (HANDLE h : builders) WaitForSingleObject(h, INFINITE), CloseHandle(h);
        // The worker creates the river finder. It may still be starting
        // when a player leaves during the survey. Join before reading finder.
        if (worker) WaitForSingleObject(worker, INFINITE), CloseHandle(worker);
        if (finder) WaitForSingleObject(finder, INFINITE), CloseHandle(finder);
        CloseHandle(sampled);
    }
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    // Same site, same map, same arrays.
    bool current() const {
        const auto& g = ground.surface.grid;
        return g.w == width && g.h == height && g.x0 == originX && g.z0 == originZ;
    }

    // Once per simulation step. Returns false when the ground can't be read.
    bool step(double seconds) {
        if (!ground.open(site, engine.ground) || !current()) return false;
        struct Count {
            Session& s;
            Timer timer{};
            ~Count() {
                const double ms = timer.ms();
                s.tickMs += ms, s.worst = std::max(s.worst, ms), ++s.ticks;
            }
        } count{*this};
        clock += seconds;
        clockMs = int64_t(clock * 1000);
        stepMs += (std::min(sinceStep.ms(), 250.) - stepMs) * .01;
        sinceStep = {};
        linked = link.limited;
        if (stage == Stage::Rebuilding) return finish(), true;
        if (stage == Stage::Failed) return true;
        if (riversDone && !ground.rivers) {
            ground.rivers = &rivers;
            for (int b = 0; b < int(active.size()); ++b)
                if (active[b]) queue(b);
        }
        if (clock >= nextOutlets) readOutlets(), nextOutlets = clock + 2;
        watchWater(seconds);
        watchGround();
        if (!solverOnly) {
            const Timer timer;
            write(seconds);
            if (stage == Stage::Running && !unloadWanted) writeMs += timer.ms();
        }
        return true;
    }

    // How far under the original ground cuts stop, or 0 for no limit. Call it from the thread that calls `step`.
    void limitDepth(float meters) {
        if (ground.limit != meters) ground.limit = meters, std::fill(look.begin(), look.end(), 0);  // Survey the ground again.
    }
    // Compare the rebuilt original ground with the live ground. Useful on an untouched map.
    void compare(double& same, double& median, double& largest) const {
        std::vector<float> d;
        size_t equal = 0, n = original.size();
        largest = 0;
        for (size_t i = 0; i < n; ++i) {
            const float e = std::abs(ground.column[i].height() - original[i]);
            equal += e < .002f;
            largest = std::max(largest, double(e));
            if (i % 16 == 0) d.push_back(e);
        }
        std::nth_element(d.begin(), d.begin() + d.size() / 2, d.end());
        median = d[d.size() / 2];
        same = double(equal) / double(n);
    }
    bool rebuild(int block, Cell* out) const {
        std::memset(out, 0, 1024 * sizeof(Cell));
        if (engine.lock(site)) return false;
        struct Unlock {
            const Session& s;
            ~Unlock() { s.engine.unlock(s.site); }
        } unlock{*this};
        engine.rebuild(site, originX / 32 + block % physicalX, originZ / 32 + block / physicalX, out, nullptr, nullptr, nullptr);
        return true;
    }
    const Ground& live() const { return ground; }
    Totals report() {
        Lock lock(gate);
        return totals;
    }
    // Stop cutting and write the remaining changes that fit. Resume if the key is pressed again before completion.
    void unload(bool yes) { unloadWanted = yes; }
    bool unloading() const { return unloadWanted; }
    // Columns the mod writes for each second of the simulation. In co-op it follows the queue, so this is an estimate:
    // ten sends of 222 columns, less a tenth for cells that don't fit in the last few.
    // At time-lapse speeds, large one-off cuts can leave a checkerboard of
    // queued blocks. Allow up to 1,000 columns a tick, subject to the time
    // limit in write(). The network still controls the pace in co-op.
    int columnsPerSecond() const {
        if (linked) return 2000;
        if (lapse && !unloadWanted) return 480000;  // The time limit in `write` comes first.
        return speed > 200 || unloadWanted ? 60000 : 15000;
    }

  private:
    const Engine engine;
    const Recipe recipe;         // The map file's own springs and ponds.
    const std::wstring folder;   // Holds one small file per map with its original rivers.
    VisitSoil& waiting;            // Only the worker accesses this while the session exists.
    Ground ground;               // Simulation thread only, after construction.
    Frame frame;
    int physicalX{}, width{}, height{}, blocksX{}, blocksZ{}, originX{}, originZ{};
    HANDLE worker{}, finder{};
    std::vector<HANDLE> builders;
    HANDLE sampled{};                    // Set once the last probe worker has looked for a saved copy.
    std::atomic<int> nextProbe{}, probing{}, nextBlock{}, buildersLeft{};
    std::vector<std::array<float, 1024>> probes;
    std::atomic<bool> restored{};        // The original map is complete. Set by the last builder.
    std::vector<uint8_t> sampledBlock;   // Blocks already rebuilt by the probe workers. Written before `sampled`.
    uint64_t groundKey{};                // Names the saved copy. Written before `sampled`.
    Timer rebuildTimer;
    std::atomic<bool> stop{}, scanned{}, unloadWanted{}, linked{};
    std::atomic<int64_t> clockMs{};
    std::vector<float> original;     // Filled while Rebuilding, then constant.
    std::vector<float> strength;     // Pascals that the map's own riverbed holds against, by cell. Physics thread only.
    std::vector<uint8_t> rivers;     // Written by the finder before riversDone, then constant.
    // Swap complete depth surveys. The game and the solver never access the same buffer at once.
    WaterSurvey seen, nextWater, reading;
    bool waterReady{};               // Guarded by `gate` with nextWater.
    SRWLOCK gate = SRWLOCK_INIT;
    Totals totals{};                 // Guarded by `gate`.
    std::string notice;              // Guarded by `gate`.
    double dug = 0, wrote = 0;       // Soil that players and the mod moved, in cubic meters. Physics thread only.
    double raised = 0, lowered = 0;  // The same for every change that the mod didn't write.
    SedimentBudget sediment;         // Physics thread only.
    Recycler recycler;               // Physics thread only.
    Loan loan;                       // Physics thread only.
    Turns turns;                     // Physics thread only.
    double lapseOwed{};             // Time lapse, physics thread only: soil that waits to come back, as a depth of bed summed over cells.
    double brought{}, broughtBefore{};  // Time lapse, physics thread only: soil from the springs, as a depth of bed summed over cells.
    std::deque<Sample> inbox;       // Guarded by `gate`: simulation thread to worker.
    std::vector<Job> jobs;           // Guarded by `gate`: worker to simulation thread.
    std::vector<Outlet> outlets;     // Guarded by `gate`: the springs and drains that run now.
    std::atomic<int> outletVersion{};
    std::vector<uint8_t> flowing;    // Guarded by `gate`: blocks with the solver's own water in a time lapse.

    // ---- Simulation thread.
    double clock{}, credit{}, depthRow{}, nextOutlets{};
    Timer sinceStep;
    std::vector<uint8_t> wet, active, queued;
    std::vector<uint32_t> look;      // Second at which each active block was last read in full.
    std::vector<double> sum;         // Sum of heights at the last look, to notice changes.
    std::vector<int> details;
    size_t detailHead{}, sweep{}, activeSweep{}, jobHead{};
    int depthPasses{};
    bool swept{};
    std::vector<int> activeList;
    std::vector<Job> doing;
    std::vector<uint64_t> lastWrite;  // Last writing tick for each 32x32 game tile.
    Sample answer{}, overview{}, detail{};  // Only the game thread reads the live columns.

    void queue(int b) {
        if (!queued[b]) queued[b] = 1, details.push_back(b);
    }
    void post(Sample& s) {
        Lock lock(gate);
        inbox.push_back(std::move(s));
    }
    // Springs that players switch off, move, or tune with Grade Tools change this list and not the recipe.
    void readOutlets() {
        const auto list = Peek<GameList>(site + 0x244C0);
        const size_t n = std::min<size_t>(list.count(sizeof(Outlet)), original.size());
        std::vector<Outlet> now(n);
        if (n) std::memcpy(now.data(), reinterpret_cast<const void*>(list.first), n * sizeof(Outlet));
        Lock lock(gate);
        if (outletVersion && now.size() == outlets.size() && (!n || !std::memcmp(now.data(), outlets.data(), n * sizeof(Outlet)))) return;
        outlets = std::move(now);
        ++outletVersion;
        std::vector<Outlet> springs;
        for (const auto& o : outlets) if (o.rate > 0 || o.level > drainLevel) springs.push_back(o);
        ground.keep(springs), std::fill(look.begin(), look.end(), 0);
    }
    // Cover the whole depth map every two seconds.
    void watchWater(double seconds) {
        const int from = int(depthRow);
        depthRow += frame.rows * seconds / 2;
        const int to = std::min(frame.rows, int(depthRow));
        ground.depths(from, to, seen, wet);
        if (to < frame.rows) return;
        {
            Lock lock(gate);
            std::swap(nextWater, seen);
            waterReady = true;
        }
        depthRow = 0;
        ++depthPasses;
        activeList.clear();
        // A time lapse can reach ground that the game's water hasn't reached yet.
        std::vector<uint8_t> also;
        if (lapse) {
            Lock lock(gate);
            also = flowing;
        }
        // Grow one halo only around wet blocks. A full native survey has
        // sixteen times as many blocks as the coarse grid.
        if (ground.native) {
            for (int b = 0; b < int(wet.size()); ++b) {
                if (!wet[b]) continue;
                --wet[b];
                const int z = b / blocksX, x = b % blocksX;
                for (int dz = std::max(0, z - 1); dz <= std::min(blocksZ - 1, z + 1); ++dz)
                    for (int dx = std::max(0, x - 1); dx <= std::min(blocksX - 1, x + 1); ++dx)
                        active[size_t(dz) * blocksX + dx] |= 2;
            }
            for (int b = 0; b < int(active.size()); ++b) {
                if (!also.empty() && also[b]) active[b] |= 2;
                if (active[b] == 2) queue(b);
                active[b] >>= 1;
                if (active[b]) activeList.push_back(b);
            }
            return;
        }
        for (int b = 0; b < int(wet.size()); ++b) {
            const int z = b / blocksX, x = b % blocksX;
            bool on = !also.empty() && also[b];
            for (int dz = std::max(0, z - 1); dz <= std::min(blocksZ - 1, z + 1); ++dz)
                for (int dx = std::max(0, x - 1); dx <= std::min(blocksX - 1, x + 1); ++dx) on |= wet[size_t(dz) * blocksX + dx] != 0;
            if (on && !active[b]) queue(b);
            active[b] = on;
            if (on) activeList.push_back(b);
        }
        for (auto& w : wet)
            if (w) --w;
    }
    void glance(int b) {
        ground.glance(b, overview);
        double total = 0;
        for (const auto& spot : overview.spot) total += spot.z;
        const bool moved = std::abs(total - sum[b]) > 1e-3;
        sum[b] = total;
        if (!active[b]) {
            if (moved) lapse ? queue(b) : post(overview);
        } else if (moved || uint32_t(clock) > look[b] + 30)
            queue(b);
    }
    void watchGround() {
        if (!depthPasses) return;
        const Timer timer;
        const double limit = scanned ? .3 : 1.5;
        for (int turn = 0; timer.ms() < limit; ++turn) {
            if (detailHead < details.size()) {
                const int b = details[detailHead++];
                queued[b] = 0;
                look[b] = uint32_t(clock);
                ground.inspect(b, uint32_t(clock), detail);
                post(detail);
                if (detailHead == details.size()) details.clear(), detailHead = 0;
            } else if (!swept) {
                glance(int(sweep++));
                if (sweep == wet.size()) sweep = 0, swept = true;
            } else {
                scanned = true;
                // Look at land near water about four times as often as at dry land.
                if (turn > (ground.native ? 640 : 40)) break;
                if (turn % 4 && !activeList.empty()) {
                    if (activeSweep >= activeList.size()) activeSweep = 0;
                    glance(activeList[activeSweep++]);
                } else {
                    glance(int(sweep++));
                    if (sweep == wet.size()) sweep = 0;
                }
            }
        }
    }
    friend void testNativeWrites();
    friend void testQueuedDeposits(bool native);
    void write(double seconds) {
        if (jobHead == doing.size()) {
            doing.clear();
            jobHead = 0;
            Lock lock(gate);
            doing.swap(jobs);
        }
        if (doing.empty()) {
            credit = 0;
            return;
        }
        const double grant = columnsPerSecond() * seconds;
        credit = std::min(credit + grant, 2 * grant);
        // The game folds changed columns into the ground a little later. Wait for it before the ground refuses more.
        if (ground.surface.pending() + 4096 > gt::earth::Surface::capacity / 2) return;
        const int unit = ground.native ? 1 : 16;
        const auto room = [&] { return link.limited ? link.room >= unit && link.fits(ground.physical(doing[jobHead].block)) : credit >= unit; };
        if (!room()) return;
        const auto& g = ground.surface.grid;
        if (!hover::ReadPipes(ground.surface.pipes, site, g, {1, 0}, g.size, g.size)) return;
        const Timer timer;
        // A fast time lapse has the most to write. Its player asked for that, so give it more of each step.
        const double most = lapse && speed > 1000 ? 2.5 : 1.25;
        const auto may = [&] { return room() && (link.limited || timer.ms() < most); };
        bool firstWrite = true;
        // Only this thread advances the two totals. Keep the original order of additions
        // and publish them with each answer, including a partial job at the end of a tick.
        double cut, fill;
        {
            Lock lock(gate);
            cut = totals.cut;
            fill = totals.fill;
        }
        while (jobHead < doing.size() && may()) {
            Job& job = doing[jobHead];
            const int tile = ground.physical(job.block);
            const int row = job.block / blocksX * 8, col = job.block % blocksX * 8;
            while (job.changed && may()) {
                const int cellHead = std::countr_zero(job.changed);
                job.changed &= job.changed - 1;
                float want = job.change[cellHead];
                auto& shape = job.shape[cellHead];
                // A stop can arrive halfway through a running job. Limit each remaining
                // deposit here so the worker can schedule the balance from the reply.
                if (want > 0 && (unloadWanted || stage == Stage::Unloading)) {
                    want = std::min(want, Relief::lift);
                    shape.limit = std::min(shape.limit, Relief::maxRise);
                }
                answer.asked |= uint64_t(1) << cellHead;
                const int r = row + cellHead / 8, c = col + cellHead % 8;
                int written = 0;
                uint32_t column[16];
                bool lostContact = false;
                const float made = ground.change(r, c, want, shape, column, written, &lostContact);
                if (written && stage == Stage::Running && !unloadWanted) {
                    columnsWritten += written;
                    if (firstWrite) ++writingTicks, firstWrite = false;
                    if (lastWrite[tile] != writingTicks) lastWrite[tile] = writingTicks, ++tilesWritten;
                }
                answer.made[cellHead] = made;
                credit -= std::max(written, 1);
                if (link.limited) {
                    for (int i = 0; i < written; ++i) link.add(tile, int(column[i] / width % 32 * 32 + column[i] % width % 32));
                    if (!written) --link.room;
                }
                ground.shutUntil[size_t(r) * frame.cols + c].record(uint32_t(clock), want, made, lostContact && stage == Stage::Running,
                                                                    stage == Stage::Unloading ? refusalWait : lapse ? 10 : 60);
                const double volume = double(made) * frame.dx * frame.dx;
                (made < 0 ? cut : fill) += std::abs(volume);
            }
            if (!job.changed) {
                ground.inspect(job.block, uint32_t(clock), answer);
                answer.wrote = true;
                look[job.block] = uint32_t(clock);
            }
            {
                Lock lock(gate);
                totals.cut = cut;
                totals.fill = fill;
                if (job.changed) return;
                inbox.push_back(std::move(answer));
            }
            // inspect() replaces the survey. Clear just the per-job response.
            answer.asked = 0;
            std::fill_n(answer.made, 64, 0.f);
            ++jobHead;
        }
    }

    // Start the physics once the builders are done.
    void finish() {
        if (!restored) return;
        for (HANDLE h : builders) WaitForSingleObject(h, INFINITE), CloseHandle(h);
        builders.clear();
        stage = Stage::Scanning;
        worker = CreateThread(nullptr, 0, [](void* p) -> DWORD { static_cast<Session*>(p)->guarded(&Session::physics); return 0; }, this, 0, nullptr);
        if (!worker) throw 2;
        SetThreadPriority(worker, THREAD_PRIORITY_BELOW_NORMAL);
    }

    // ---- Builder threads. They call the game only while they hold its shared lock, and the mod ends them before the
    // game frees the site.
    static void fnv(uint64_t& key, const void* p, size_t n) {
        for (size_t i = 0; i < n; ++i) key = (key ^ static_cast<const uint8_t*>(p)[i]) * 1099511628211ull;
    }
    bool make(int block, Cell* cells) const {
        while (!stop) {
            if (rebuild(block, cells)) return true;
            Sleep(1);
        }
        return false;
    }
    // The slope between the map's two outer rows of columns tells how fast water leaves, so those need exact heights.
    bool outer(int z, int x) const { return z < 2 || x < 2 || z >= height - 2 || x >= width - 2; }
    bool outer(int block) const {
        const int z = block / physicalX * 32, x = block % physicalX * 32;
        return outer(z, x) || outer(z + 31, x + 31);
    }
    // Whole millimeters, as in the saved copy, so that the map's rivers have the same name on every visit.
    void put(int block, const Cell* cells) {
        for (int i = 0; i < 1024; ++i) {
            const int z = block / physicalX * 32 + i / 32, x = block % physicalX * 32 + i % 32;
            const float h = cells[i].height();
            if (z < height && x < width) original[size_t(z) * width + x] = std::abs(h) < 1e6f && !outer(z, x) ? float(double(std::llround(double(h) * 1000)) / 1000) : h;
        }
    }
    // Build the cache probes concurrently. Hash the raw heights in the old
    // order, before rounding, so existing GROUND01 files remain valid.
    void build() {
        static thread_local std::array<Cell, 1024> cells;
        const int last = blockCount(), samples = int(probes.size());
        for (int k; !stop && (k = nextProbe++) < samples;) {
            const int b = int(int64_t(k) * last / samples);
            if (!make(b, cells.data())) return;
            put(b, cells.data());
            for (int i = 0; i < 1024; ++i) probes[k][i] = cells[i].height();
            sampledBlock[b] = 1;
            ++rebuilt;
        }
        // All workers publish their separate slots before the last one
        // looks up the cache. Cancellation also signals the manual-reset event.
        if (--probing == 0) {
            if (stop) return;
            uint64_t key = 14695981039346656037ull;
            for (int v : {width, height, originX, originZ}) fnv(key, &v, sizeof v);
            for (const auto& heights : probes) fnv(key, heights.data(), heights.size() * sizeof(float));
            groundKey = key;
            fromCopy = loadGround();
            SetEvent(sampled);
        } else if (WaitForSingleObject(sampled, INFINITE) != WAIT_OBJECT_0) {
            throw 3;
        }
        if (stop) return;
        for (int b; !stop && (b = nextBlock++) < last;)
            if ((fromCopy ? outer(b) : !sampledBlock[b]) && make(b, cells.data())) put(b, cells.data()), ++rebuilt;
        if (--buildersLeft || stop) return;
        if (!fromCopy) saveGround();
        // Allocate the full depth surveys off the game thread before publishing the map.
        const size_t countCells = size_t(frame.rows) * frame.cols;
        seen.resize(countCells, ground.native);
        nextWater.resize(countCells, ground.native);
        reading.resize(countCells, ground.native);
        ground.shutUntil.resize(countCells);
        if (ground.native) ground.nativeShore.assign(countCells, -INFINITY);
        else {
            ground.moved.resize(wet.size());
            ground.shore.resize(countCells);
        }
        rebuildMs = rebuildTimer.ms();
        restored = true;
    }

    // ---- Saved copies of each map's original ground, in mod_configs\rak_erosion. Heights are whole millimeters, stored
    // as zigzag varints of the change from the column to the west: about 1 byte a column.
    struct GroundHeader {
        char tag[8]{'G', 'R', 'O', 'U', 'N', 'D', '0', '1'};
        uint64_t key{};
        int w{}, h{};
    };
    std::wstring groundPath() const {
        wchar_t name[40];
        swprintf_s(name, L"\\%016llx.ground", groundKey);
        return folder + name;
    }
    static std::vector<uint8_t> readFile(const std::wstring& path) {
        std::vector<uint8_t> bytes;
        if (FILE* f = _wfsopen(path.c_str(), L"rb", _SH_DENYWR)) {
            if (_fseeki64(f, 0, SEEK_END) == 0) {
                const int64_t n = _ftelli64(f);
                if (n > 0 && n < int64_t(1) << 30 && _fseeki64(f, 0, SEEK_SET) == 0) {
                    bytes.resize(size_t(n));
                    if (fread(bytes.data(), 1, bytes.size(), f) != bytes.size()) bytes.clear();
                }
            }
            fclose(f);
        }
        return bytes;
    }
    bool loadGround() {
        if (folder.empty()) return false;
        const auto bytes = readFile(groundPath());
        GroundHeader want, was;
        want.key = groundKey, want.w = width, want.h = height;
        if (bytes.size() < sizeof was) return false;
        std::memcpy(&was, bytes.data(), sizeof was);
        if (std::memcmp(&was, &want, sizeof want)) return false;
        std::vector<float> heights(original.size());
        size_t at = sizeof was;
        int64_t mm = 0;
        for (size_t i = 0; i < heights.size(); ++i) {
            if (i % width == 0) mm = 0;
            uint64_t v = 0;
            for (int shift = 0;; shift += 7) {
                if (at >= bytes.size() || shift > 63) return false;
                const uint8_t b = bytes[at++];
                v |= uint64_t(b & 127) << shift;
                if (!(b & 128)) break;
            }
            mm += int64_t(v >> 1) ^ -int64_t(v & 1);
            heights[i] = float(double(mm) / 1000);
        }
        if (at != bytes.size()) return false;
        original.swap(heights);
        return true;
    }
    void saveGround() const {
        GroundHeader head;
        head.key = groundKey, head.w = width, head.h = height;
        std::vector<uint8_t> bytes(reinterpret_cast<const uint8_t*>(&head), reinterpret_cast<const uint8_t*>(&head + 1));
        bytes.reserve(original.size() * 2);
        int64_t mm = 0;
        for (size_t i = 0; i < original.size(); ++i) {
            if (!std::isfinite(original[i]) || std::abs(original[i]) > 1e6f) return;
            if (i % width == 0) mm = 0;
            const int64_t now = std::llround(double(original[i]) * 1000), d = now - mm;
            mm = now;
            for (uint64_t v = (uint64_t(d) << 1) ^ uint64_t(d >> 63);; v >>= 7) {
                if (v < 128) {
                    bytes.push_back(uint8_t(v));
                    break;
                }
                bytes.push_back(uint8_t(v | 128));
            }
        }
        keep(folder, groundPath(), bytes);
    }

    // ---- Background threads.
    void guarded(void (Session::*run)()) {
        try {
            (this->*run)();
        } catch (...) {
            stage = Stage::Failed;
        }
    }
    std::vector<float> originalCells(const Frame& grid) const {
        std::vector<float> z(size_t(grid.rows) * grid.cols);
        for (int r = 0; r < grid.rows; ++r)
            for (int c = 0; c < grid.cols; ++c) {
                float total = 0;
                int n = 0;
                for (int i = 0; i < 16; ++i) {
                    const int y = r * 4 + i / 4, x = c * 4 + i % 4;
                    if (y < height && x < width) total += original[size_t(y) * width + x], ++n;
                }
                z[size_t(r) * grid.cols + c] = total / n;
            }
        return z;
    }
    // The slope at which water leaves each cell of the original map.
    std::vector<float> originalExits(const Frame& grid) const {
        const float size = ground.surface.grid.size;
        const int per = int(std::lround(grid.dx / size));
        std::vector<float> out(size_t(grid.rows) * grid.cols);
        for (int r = 0; r < grid.rows; ++r)
            for (int c = 0; c < grid.cols; ++c)
                out[size_t(r) * grid.cols + c] = exitSlope(height, width, size, per, r, c, [&](int z, int x) { return original[size_t(z) * width + x]; });
        return out;
    }
    // Names the original ground and its water on one grid.
    uint64_t mapKey(const Frame& grid, const std::vector<float>& z) const {
        uint64_t key = 14695981039346656037ull;
        const auto mix = [&](const void* p, size_t n) { fnv(key, p, n); };
        const float transform[] = {grid.dx, grid.x0, grid.z0};
        mix(transform, sizeof transform);
        for (float v : z) {
            const int cm = int(std::lround(v * 100));
            mix(&cm, sizeof cm);
        }
        for (const auto& s : recipe.springs) mix(&s, sizeof s);
        for (const auto& p : recipe.ponds) mix(&p.x, 16), mix(p.outline.data(), p.outline.size() * sizeof p.outline[0]);
        mix(&recipe.openEdge, 1);
        return key;
    }
    void find() {
        // The original river mask and cache always use four columns per side.
        const Frame grid{(height + 3) / 4, (width + 3) / 4, ground.native ? frame.dx * 4 : frame.dx, frame.x0, frame.z0};
        const auto z = originalCells(grid);
        const uint64_t key = mapKey(grid, z);
        struct Header {
            char tag[8]{'R', 'I', 'V', 'E', 'R', 'S', '0', '4'};
            uint64_t key{};
            int rows{}, cols{};
        } head;
        head.key = key, head.rows = grid.rows, head.cols = grid.cols;
        wchar_t name[40];
        swprintf_s(name, L"\\%016llx.rivers", key);
        const auto path = folder + name;
        std::vector<uint8_t> mask(z.size());
        if (FILE* f = folder.empty() ? nullptr : _wfsopen(path.c_str(), L"rb", _SH_DENYWR)) {
            Header was{};
            const bool good = fread(&was, sizeof was, 1, f) == 1 && !std::memcmp(&was, &head, sizeof head) &&
                              fread(mask.data(), 1, mask.size(), f) == mask.size();
            fclose(f);
            if (good) {
                rivers = std::move(mask);
                riversCached = riversDone = true;
                return;
            }
        }
        if (!findRivers(grid, recipe, z, originalExits(grid), stop, mask, &riverMinutes)) return;
        rivers = std::move(mask);
        riversDone = true;
        std::vector<uint8_t> bytes(reinterpret_cast<const uint8_t*>(&head), reinterpret_cast<const uint8_t*>(&head + 1));
        bytes.insert(bytes.end(), rivers.begin(), rivers.end());
        keep(folder, path, bytes);
    }

    // Make the ground in cell `i`, `z` high, as strong as the map's own riverbed there. Where a player dug or a bank slid,
    // the ground is lower than the water alone would have cut it, and the soil there is fresh.
    void strengthen(const World& w, int i, float z, float& threshold, float& rate) const {
        if (strength.empty() || !(strength[i] > threshold)) return;
        const float top = z + w.f[ACC][i] - w.f[DEP][i] - w.f[FIRST][i], cut = w.f[MIX][i] > 0 ? 0 : w.f[LAG][i];
        if (top > .02f || top < -cut - disturbed) return;
        threshold = strength[i], rate = strength[i] > spareStrength * boulders ? 0 : std::min(rate, naturalRate(threshold));
    }
    // Bring the physics up to date with the game.
    void take(World& w, std::deque<Sample>& batch, std::vector<int>& busy, float fast) {
        batch.clear();
        {
            Lock lock(gate);
            batch.swap(inbox);
        }
        bool answered = false;
        float largest = 0;
        // A useful pass places at least one sixteenth of a 12 cm lift in one column.
        // A 1 m cell reports the mean height across 16 columns.
        const float useful = Relief::lift / (Relief::lastPasses * (ground.native ? 1 : 16));
        const double area = double(frame.dx) * frame.dx;
        for (auto& s : batch) {
            // Until a block's answer arrives, other readings of it can show half of the change.
            if (s.wrote) busy[s.block] = 0, answered = true;
            else if (busy[s.block]) continue;
            const int by = s.block / blocksX * 8, bx = s.block % blocksX * 8;
            for (int k = 0; k < 64; ++k) {
                const int i = w.at(by + k / 8, bx + k % 8);
                Spot& p = s.spot[k];
                if (p.z < offMap && w.f[Z][i] < offMap) {
                    const float other = p.z - w.f[Z][i] - s.made[k];
                    (other > 0 ? raised : lowered) += std::abs(other) * area;
                    if (lapse && other < -disturbed && !(w.f[MIX][i] > 0)) w.f[LAG][i] = 0;
                    if (std::abs(other) > .3f) dug += std::abs(other) * area;  // Loose soil that settles by itself mostly moves less.
                    wrote += std::abs(s.made[k]) * area;
                }
                w.f[Z][i] = p.z;
                if (s.detail && !p.portions.empty()) w.portions[i] = std::move(p.portions);
                else if (!w.portions.empty()) w.portions.erase(i);
                if (!s.detail || p.z >= offMap) {
                    w.f[K][i] = 0;
                    continue;
                }
                if (float& e = w.f[EDGE][i]; e >= 0) e = std::max(p.edge, std::min(e, spill));  // Under 0: the map closes this edge.
                float& acc = w.f[ACC][i];
                if ((s.asked >> k & 1) && stage == Stage::Unloading) {
                    // A shallow column can accept millimeters even when several lifts remain.
                    // Count those attempts separately so another busy block can't hide them.
                    auto& tried = tries[size_t(by + k / 8) * frame.cols + bx + k % 8];
                    largest = std::max(largest, std::abs(s.made[k]));
                    if (!s.made[k]) tried += Relief::lastPasses / 2;
                    else if (acc <= Relief::lift || s.made[k] < useful) ++tried;
                }
                acc -= s.made[k];
                if (acc >= -1e-5f) {
                    w.f[PEAK][i] = 0;
                    if (!w.failurePath.empty()) w.failurePath[i] = 0;
                }
                w.f[MOVED][i] += s.made[k];
                const bool gravel = !lapse || w.f[MIX][i] > 0 || p.mix;  // Else LAG holds what the water has cut.
                w.f[MIX][i] = p.mix;
                if (gravel) w.f[LAG][i] = p.lag;
                if (lapse) strengthen(w, i, p.z, p.threshold, p.rate);
                w.f[K][i] = p.rate * fast;
                // The rest of a cut that was planned for looser soil must not go into the firmer soil now on top.
                const bool firmer = p.threshold > w.f[TC][i] && w.f[PEAK][i] <= p.threshold;
                w.f[TC][i] = p.threshold;
                // A tracked deposit can span the original grade. Its measured
                // depth takes precedence over the estimate from saved layers,
                // but never over a hard floor or a player's excavation.
                if (w.f[DEP][i] > 0 && p.available > p.room)
                    p.room = std::max(p.room, std::min(p.available, w.f[DEP][i] - acc));
                w.f[ZMIN][i] = p.z - p.room;
                w.f[SHUT][i] = p.shut;
                w.f[SAND][i] = p.sandy;
                sediment.limit(w, i, firmer ? 0 : p.room);
                // A shallower bed survey trims the whole loose layer, including its sand fraction.
                const float depth = std::max(0.f, p.room + acc);
                if (float& loose = w.f[DEP][i]; loose > depth) {
                    w.f[DEPS][i] *= depth / loose;
                    loose = depth;
                }
            }
        }
        // A slow link can deliver many surveys before the first reply. Only count completed writes.
        if (answered && stage == Stage::Unloading) {
            if (largest >= useful) slowReplies = 0;
            else slowReplies += largest > 0 ? 1 : Relief::lastPasses / 2;
        }
        sediment.reconcile(w);
    }
    bool copyWater(World& w) {
        {
            Lock lock(gate);
            if (!waterReady) return false;
            std::swap(reading, nextWater);
            waterReady = false;
        }
        for (int r = 0; r < frame.rows; ++r)
            w.observe(w.at(r, 0), reading, size_t(r) * frame.cols, frame.cols);
        return true;
    }
    // The time lapse runs far ahead of the game's own water, so when a spring opens wider, its flood would dig where players
    // don't see it yet. This tells in which blocks the game's water still has to catch up.
    struct Flood {
        std::vector<float> ours, shown;  // The mean depth of the water in each block before the flood, in the river and in the game.
        std::vector<float> bed, sunk;    // The game's bed, and how much deeper its water got because the bed fell.
        std::vector<int> cut;            // The survey after which the bed last fell.
        std::vector<uint8_t> late;       // Empty when there's no flood to wait for.
        std::vector<uint8_t> risen;      // Where the river's flood has been.
        double water = 0, calm = 0;      // Seconds in the river since the spring opened, and since the flood last reached another block.
        double play = 0;                 // Seconds in the game since the spring opened.
        int surveys = 0;
    };
    static float mean(const World& w, int plane, int b) {
        float sum = 0;
        for (int r = 0, i = w.at(b / w.bc * 8, b % w.bc * 8); r < 8; ++r, i += w.stride)
            for (int c = 0; c < 8; ++c)
                if (w.f[Z][i + c] < offMap) sum += w.f[plane][i + c];
        return sum / 64;
    }
    // Visit a block and the ones at most `span` blocks away.
    template <class Visit> static void beside(const World& w, int b, int span, Visit visit) {
        for (int y = std::max(0, b / w.bc - span); y <= std::min(w.br - 1, b / w.bc + span); ++y)
            for (int x = std::max(0, b % w.bc - span); x <= std::min(w.bc - 1, b % w.bc + span); ++x) visit(y * w.bc + x);
    }
    void startFlood(const World& w, Flood& flood) const {
        const size_t n = w.live.size();
        flood.ours.resize(n), flood.shown.resize(n), flood.bed.resize(n), flood.sunk.resize(n), flood.cut.resize(n);
        for (size_t b = 0; b < n; ++b) {  // Where an earlier flood is still on its way, compare with the water before that one.
            if (!flood.late.empty() && flood.late[b]) continue;
            flood.ours[b] = mean(w, H, int(b)), flood.shown[b] = mean(w, SEEN, int(b)), flood.bed[b] = mean(w, Z, int(b));
            flood.sunk[b] = 0, flood.cut[b] = flood.surveys;
        }
        flood.late.assign(n, 1), flood.risen.assign(n, 0), flood.water = flood.calm = flood.play = 0;
    }
    // Call this after the game's changes to the bed are in, and before the next survey of its water.
    void followFlood(const World& w, Flood& flood) const {
        if (flood.late.empty()) return;
        const int n = int(w.live.size());
        std::vector<float> rise(n, 0.f);
        for (int b = 0; b < n; ++b) {
            if (!w.live[b]) continue;
            rise[b] = mean(w, H, b) - flood.ours[b];
            if (!flood.risen[b] && rise[b] > std::max(.02f, .1f * flood.ours[b])) flood.risen[b] = 1, flood.calm = 0;
        }
        // While the flood spreads in the river, any block can still get deeper. It can run far between two calls. Most floods
        // cross the map at more than 1 m/s. Where the game's water never gets as deep as the river's, don't wait forever.
        const double crossing = double(std::max(frame.rows, frame.cols)) * frame.dx;
        const bool spreads = flood.water < crossing || (flood.calm < crossing / 4 && flood.water < 4 * crossing);
        std::vector<uint8_t> came(n, 0);
        bool waits = false;
        for (int b = 0; b < n; ++b) {
            flood.late[b] = 0;
            if (flood.play > 2 * crossing) continue;
            if (w.live[b]) {
                // Water also gets deeper where the bed falls under it, until it has run off. That isn't the flood.
                const float bed = mean(w, Z, b), deeper = mean(w, SEEN, b) - flood.shown[b];
                if (bed < flood.bed[b] - 1e-4f) flood.sunk[b] += flood.bed[b] - bed, flood.cut[b] = flood.surveys;
                flood.bed[b] = bed;
                if (flood.surveys >= flood.cut[b] + 2) flood.sunk[b] = std::clamp(deeper, 0.f, flood.sunk[b]);
                came[b] = deeper - flood.sunk[b] >= std::max({.002f, .05f * flood.shown[b], .5f * rise[b]});
            }
            flood.late[b] = !came[b] && (spreads || rise[b] > std::max(.002f, .1f * flood.ours[b]));
        }
        if (ground.native)  // These blocks are 2 m wide, and the two waters can part by that much.
            for (int b = 0; b < n; ++b)
                if (came[b]) beside(w, b, 1, [&](int k) { flood.late[k] = 0; });
        for (uint8_t late : flood.late) waits |= late != 0;
        if (!waits) flood = {};
    }
    // Mark the blocks where the river can change the ground: within 8 m of the game's water, and not where a flood is still
    // on its way there.
    void reach(const World& w, const Flood& flood, std::vector<uint8_t>& reached) const {
        reached.resize(w.live.size());
        if (!flood.late.empty()) std::fill(reached.begin(), reached.end(), uint8_t(0));
        for (int b = 0; b < int(reached.size()); ++b) {
            bool water = false;
            for (int k = 0, i = w.at(b / w.bc * 8, b % w.bc * 8); k < 64 && !water; ++k) water = w.f[SEEN][i + k / 8 * w.stride + k % 8] > .002f;
            if (water) beside(w, b, ground.native ? 4 : 1, [&](int k) { reached[k] = 1; });
        }
        if (!flood.late.empty())
            for (size_t b = 0; b < reached.size(); ++b) reached[b] &= uint8_t(!flood.late[b]);
    }
    void connect(World& w) {
        std::memset(w.f[SRC], 0, w.size() * 4);
        std::fill(w.f[LEVEL], w.f[LEVEL] + w.size(), -1e9f);
        {
            Lock lock(gate);
            for (const auto& o : outlets) {
                const int c = o.x - originX, r = o.z - originZ;
                if (c < 0 || c >= width || r < 0 || r >= height || !std::isfinite(o.rate) || !std::isfinite(o.level)) continue;
                const int i = ground.native ? w.at(r, c) : w.at(r / 4, c / 4);
                if (o.rate > 0) w.f[SRC][i] += o.rate / (frame.dx * frame.dx);
                else w.f[LEVEL][i] = std::max(o.level, -1e7f);
            }
        }
        w.mark();
        if (!lapse) recycler.connect(w);
    }

    // ---- Soil off the map, on the physics thread.
    // The ground as a `SoilRecord` keeps it.
    std::vector<uint32_t> groundState(const World& w) const {
        const int per = ground.native ? 4 : 1;
        const Frame grid{(height + 3) / 4, (width + 3) / 4, frame.dx * per, frame.x0, frame.z0};
        const auto was = originalCells(grid);
        std::vector<uint32_t> out(was.size());
        for (int r = 0; r < grid.rows; ++r)
            for (int c = 0; c < grid.cols; ++c) {
                double z = 0;
                float water = 0;
                int n = 0;
                for (int y = r * per; y < std::min(frame.rows, (r + 1) * per); ++y)
                    for (int x = c * per; x < std::min(frame.cols, (c + 1) * per); ++x) {
                        const int i = w.at(y, x);
                        z += w.f[Z][i], ++n, water = std::max({water, w.f[H][i], w.f[SEEN][i]});
                    }
                const size_t k = size_t(r) * grid.cols + c;
                const double change = n ? z / n - was[k] : 0;
                if (std::abs(was[k]) < 1e5f && std::abs(change) < 1e4) out[k] = SoilRecord::pack(int(std::lround(change * 1000)), water > .002f);
            }
        return out;
    }
    // The millimeters that water has cut into the map's own ground, by 1 m cell.
    std::vector<uint32_t> wornState(const World& w) const {
        const int per = ground.native ? 4 : 1, rows = (height + 3) / 4, cols = (width + 3) / 4;
        std::vector<float> all(size_t(rows) * cols), cells(all.size());
        for (int y = 0; y < frame.rows; ++y)
            for (int x = 0; x < frame.cols; ++x) {
                const size_t k = size_t(y / per) * cols + x / per;
                const int i = w.at(y, x);
                all[k] += w.f[MIX][i] > 0 ? 0 : w.f[LAG][i], ++cells[k];
            }
        std::vector<uint32_t> out(all.size());
        for (size_t k = 0; k < out.size(); ++k)
            if (all[k] > 0) out[k] = uint32_t(std::lround(std::min(all[k] / cells[k], 1000.f) * 1000));
        return out;
    }
    void loadWorn(World& w) {
        if (waiting.key != groundKey) recall(w);
        const int per = ground.native ? 4 : 1, cols = (width + 3) / 4;
        if (waiting.key != groundKey || waiting.worn.size() != size_t((height + 3) / 4) * cols) return;
        for (int y = 0; y < frame.rows; ++y)
            for (int x = 0; x < frame.cols; ++x) {
                const int i = w.at(y, x);
                if (!(w.f[MIX][i] > 0)) w.f[LAG][i] = waiting.worn[size_t(y / per) * cols + x / per] / 1000.f;
            }
    }
    // Keep what `saveSoil` found, for the next time that a player loads this ground.
    void record(const World& w, bool running) const {
        double total = 0;
        for (const auto& e : waiting.entries) total += std::abs(e.sand + e.mud);
        const bool worn = std::any_of(waiting.worn.begin(), waiting.worn.end(), [](uint32_t mm) { return mm >= 10; });
        if (folder.empty() || waiting.key != groundKey || (total < 1 && !worn)) return;
        FILETIME now;
        GetSystemTimeAsFileTime(&now);
        const SoilRecord r{fileTime(now), running, waiting.entries, groundState(w), waiting.worn};
        wchar_t name[56];
        swprintf_s(name, L"\\%016llx-%016llx.account", groundKey, uint64_t(r.time));
        keep(folder, folder + name, encode(r, groundKey, (height + 3) / 4, (width + 3) / 4));
        pruneSoil(folder, groundKey, savesRoot());
    }
    // Find the soil that this ground lost on an earlier visit.
    void recall(const World& w) {
        const auto files = soilRecords(folder, groundKey);
        if (files.empty()) return;
        const auto now = groundState(w);
        const int rows = (height + 3) / 4, cols = (width + 3) / 4;
        const double cell = double(frame.dx) * (ground.native ? 4 : 1);
        SoilRecord best;
        SoilMatch fit;
        for (auto file = files.rbegin(); file != files.rend() && !stop && fit.apart > 0; ++file) {
            SoilRecord r;
            if (!decode(readFile(file->second), groundKey, rows, cols, r)) continue;
            if (const auto m = match(r, now); m.apart < fit.apart) fit = m, best = std::move(r);
        }
        char text[200];
        if (fit.apart > .75) {  // Another world, where this river hasn't run.
            std::snprintf(text, sizeof text, "This riverbed is unlike all %zu records of waiting soil for this map, so none comes back.", files.size());
            return tell(text);
        }
        // A river that runs on after a save soon changes most of its bed. If the bed is still the same, then a large change
        // is a player's, and after a stop, all of them are.
        const bool same = fit.alike >= .8;
        const double taken = same && !best.running ? 0 : takenSince(best, now, rows, cols, cell * cell, same ? 500 : INT_MAX);
        double total = 0;
        for (const auto& e : best.entries) total += e.sand + e.mud;
        if (total > 1 && total + taken > 0) {
            for (auto& e : best.entries) e.sand *= 1 + taken / total, e.mud *= 1 + taken / total;
        } else if (taken != 0) best.entries.push_back({-1, -1, .25 * taken, .75 * taken});
        waiting = {groundKey, std::move(best.entries), std::move(best.worn)};
        std::snprintf(text, sizeof text, "%.1f m3 of soil from earlier visits waits to come back. The riverbed is %.1f%% apart from its record, and took %.1f m3 since.",
                      total + taken, fit.apart * 100, taken);
        tell(text);
    }
    void tell(const char* text) {
        Lock lock(gate);
        if (!notice.empty()) notice += ' ';
        notice += text;
    }
    void loadSoil(const World& w) {
        if (waiting.key != groundKey) recall(w);
        if (waiting.key != groundKey) return;
        const double area = double(frame.dx) * frame.dx;
        const int per = ground.native ? 1 : 4;
        for (const auto& e : waiting.entries) {
            const bool placed = e.x >= 0 && e.z >= 0 && e.x < width && e.z < height;
            recycler.add(w, placed ? w.at(e.z / per, e.x / per) : -1, e.sand / area, e.mud / area);
        }
    }
    // Include the soil still in the water, less the changes that never reached the ground.
    void saveSoil(const World& w) {
        recycler.collect(w, true);
        count(w);
        const auto t = report();
        double sand = 0, load = 0;
        for (int r = 0; r < frame.rows; ++r)
            for (int i = w.at(r, 0), e = i + frame.cols; i < e; ++i) {
                sand += w.f[S][i];
                load += double(w.f[S][i]) + w.f[M][i];
                // Settling can empty the water while a mixed deposit still awaits a terrain write.
                if (const double pending = w.f[ACC][i]; pending > 0) {
                    const float loose = w.f[DEP][i];
                    if (loose > 1e-6f) sand += pending * std::clamp(w.f[DEPS][i] / loose, 0.f, 1.f);
                    load += pending;
                }
            }
        const double area = double(frame.dx) * frame.dx, extra = t.water + t.balance, mix = load > 0 ? sand / load : 0;
        const int per = ground.native ? 1 : 4;
        std::vector<SoilEntry> entries{{-1, -1, recycler.strayed.sand * area + extra * mix, recycler.strayed.mud * area + extra * (1 - mix)}};
        for (const auto& s : recycler.sources)
            if (s.sand || s.mud)
                entries.push_back({(s.cell % w.stride - 8) * per, (s.cell / w.stride - 1) * per, s.sand * area, s.mud * area});
        waiting = {groundKey, std::move(entries), std::move(waiting.worn)};
    }
#ifdef RAK_EROSION_CUDA
    // ---- Time lapse, on the physics thread. See lapse.h.

    // The sand that each spring brings depends on the map and on the speed of the bed. Measure it once for each, and keep
    // it in a small file.
    struct SupplyHeader {
        char tag[8]{'S', 'U', 'P', 'P', 'L', 'Y', '0', '6'};
        uint64_t key{};
        int springs{};
        float bed{};
    };
    SupplyHeader supplyHeader(const World& map, float bed) const {
        SupplyHeader head;
        uint64_t key = groundKey;
        for (int k : {SRC, LEVEL})
            for (int r = 0; r < frame.rows; ++r) fnv(key, &map.f[k][map.at(r, 0)], frame.cols * sizeof(float));
        fnv(key, &ground.limit, sizeof ground.limit);
        head.key = key, head.bed = bed;
        return head;
    }
    std::wstring supplyPath(const SupplyHeader& head) const {
        wchar_t name[48];
        swprintf_s(name, L"\\%016llx-%d.supply", head.key, int(head.bed));
        return folder + name;
    }
    std::vector<Inlet> loadSupply(const World& map, float bed) const {
        const auto want = supplyHeader(map, bed);
        std::vector<Inlet> springs;
        if (FILE* f = folder.empty() ? nullptr : _wfsopen(supplyPath(want).c_str(), L"rb", _SH_DENYWR)) {
            SupplyHeader was{};
            if (fread(&was, sizeof was, 1, f) == 1 && !std::memcmp(was.tag, want.tag, sizeof was.tag) && was.key == want.key && was.bed == want.bed &&
                was.springs > 0 && was.springs <= lapse::Device::maxSprings) {
                springs.resize(was.springs);
                if (fread(springs.data(), sizeof(Inlet), springs.size(), f) != springs.size()) springs.clear();
            }
            fclose(f);
        }
        for (const auto& s : springs)
            if (!(s.share >= 0 && s.share <= .15 && s.rate > 0)) return {};
        return springs;
    }
    void saveSupply(const World& map, float bed, const std::vector<Inlet>& springs) const {
        auto head = supplyHeader(map, bed);
        head.springs = int(springs.size());
        if (folder.empty() || springs.empty()) return;
        std::vector<uint8_t> bytes(reinterpret_cast<const uint8_t*>(&head), reinterpret_cast<const uint8_t*>(&head + 1));
        bytes.insert(bytes.end(), reinterpret_cast<const uint8_t*>(springs.data()), reinterpret_cast<const uint8_t*>(springs.data() + springs.size()));
        keep(folder, supplyPath(head), bytes);
    }
    // How much force each cell of the map's own riverbed holds against. See normal.h.
    struct NormalHeader {
        char tag[8]{'N', 'O', 'R', 'M', 'A', 'L', '0', '2'};
        uint64_t key{}, cells{};
    };
    struct Force {
        uint32_t cell;
        float pascals;
    };
    template <class Run> void findStrength(const World& w, Run run) {
        const bool flows = std::any_of(recipe.springs.begin(), recipe.springs.end(), [](const Spring& s) { return s.rate > 0 || s.level > drainLevel; });
        if (!flows) return;  // Only water that players add runs here.
        const auto z = ground.native ? original : originalCells(frame);
        NormalHeader head;
        head.key = mapKey(frame, z);
        wchar_t name[40];
        swprintf_s(name, L"\\%016llx.normal", head.key);
        const auto path = folder + name;
        std::vector<Force> forces;
        bool found = false;
        if (FILE* f = folder.empty() ? nullptr : _wfsopen(path.c_str(), L"rb", _SH_DENYWR)) {
            NormalHeader was{};
            if (fread(&was, sizeof was, 1, f) == 1 && !std::memcmp(was.tag, head.tag, sizeof was.tag) && was.key == head.key && was.cells <= z.size()) {
                forces.resize(size_t(was.cells));
                found = fread(forces.data(), sizeof(Force), forces.size(), f) == forces.size();
                for (const auto& v : forces) found &= v.cell < z.size() && v.pascals >= 0 && v.pascals < 1e6f;
            }
            fclose(f);
        }
        if (!found) {
            NormalFlow flow;
            balancing = 1;
            if (ground.native) {  // Water takes minutes to settle at 25 cm. So let it settle at 1 m, and then only find its currents.
                const Frame grid{(height + 3) / 4, (width + 3) / 4, frame.dx * 4, frame.x0, frame.z0};
                const auto meters = originalCells(grid);
                flow = normalFlow(grid, recipe, meters, originalExits(grid), standing(grid, recipe, meters), 900, 3600, 600, run);
                if (flow.depth.empty()) return;
                std::vector<float> filled(z.size()), pull(z.size());
                for (int y = 0; y < frame.rows; ++y)
                    for (int x = 0; x < frame.cols; ++x) {
                        const size_t k = size_t(y) * frame.cols + x, c = size_t(y / 4) * grid.cols + x / 4;
                        if (flow.depth[c] > .02f) filled[k] = std::max(0.f, meters[c] + flow.depth[c] - z[k]);
                        pull[k] = flow.force[c];
                    }
                flow = normalFlow(frame, recipe, z, originalExits(frame), filled, 120, 120, 120, run);
                for (size_t k = 0; k < flow.force.size(); ++k) flow.force[k] = std::max(flow.force[k], pull[k]);
            } else {
                flow = normalFlow(frame, recipe, z, originalExits(frame), standing(frame, recipe, z), 900, 3600, 600, run);
            }
            if (flow.force.empty()) return;
            forces.clear();
            for (size_t k = 0; k < z.size(); ++k)
                if (flow.force[k] > .1f) forces.push_back({uint32_t(k), flow.force[k]});
            if (!folder.empty()) {
                head.cells = forces.size();
                std::vector<uint8_t> bytes(reinterpret_cast<const uint8_t*>(&head), reinterpret_cast<const uint8_t*>(&head + 1));
                bytes.insert(bytes.end(), reinterpret_cast<const uint8_t*>(forces.data()), reinterpret_cast<const uint8_t*>(forces.data() + forces.size()));
                keep(folder, path, bytes);
            }
        }
        strength.assign(w.size(), 0);
        for (const auto& v : forces) {  // The water in a cell also pulls at the banks beside it.
            const int i = w.at(int(v.cell / frame.cols), int(v.cell % frame.cols));
            for (int j : {i, i - 1, i + 1, i - w.stride, i + w.stride}) strength[j] = std::max(strength[j], spareStrength * v.pascals);
        }
    }
    // `loadSoil` and `saveSoil` for a time lapse. Its water carries one kind of soil, so the mixture doesn't matter there.
    void loadSoil(const World& w, Lapse& river) {
        if (waiting.key != groundKey) recall(w);
        if (waiting.key != groundKey) return;
        const double area = double(frame.dx) * frame.dx;
        const int per = ground.native ? 1 : 4;
        for (const auto& e : waiting.entries) {
            const bool placed = e.x >= 0 && e.z >= 0 && e.x < width && e.z < height;
            river.owe((e.sand + e.mud) / area, placed ? w.at(e.z / per, e.x / per) : -1);
        }
    }
    void saveSoil(const World& w, const Lapse& river) {
        count(w);
        const auto t = report();
        const double area = double(frame.dx) * frame.dx, extra = t.water + t.balance;
        const int per = ground.native ? 1 : 4;
        std::vector<SoilEntry> entries;
        river.eachAccount([&](int cell, double soil) {
            const double all = soil * area + (cell < 0 ? extra : 0), sand = .25 * all;
            entries.push_back({cell < 0 ? -1 : (cell % w.stride - 8) * per, cell < 0 ? -1 : (cell / w.stride - 1) * per, sand, all - sand});
        });
        waiting = {groundKey, std::move(entries), wornState(w)};
    }
    // Put the map's own ground back into a copy of the world. Returns how far the wet ground has moved from it on average.
    double restore(World& map) const {
        const auto means = ground.native ? std::vector<float>{} : originalCells(frame);
        const auto& was = ground.native ? original : means;
        double moved = 0;
        size_t cells = 0;
        for (int r = 0; r < frame.rows; ++r)
            for (int c = 0; c < frame.cols; ++c) {
                const int i = map.at(r, c);
                const float z = was[size_t(r) * frame.cols + c], change = map.f[Z][i] - z;
                if (map.f[Z][i] >= 1e5f || !(std::abs(z) < 1e5f)) continue;
                if (map.f[H][i] > .02f) moved += std::abs(change), ++cells;
                if (std::abs(change) < .02f) continue;
                map.f[H][i] = std::max(0.f, map.f[H][i] + change);
                map.f[Z][i] = z, map.f[ZMIN][i] = std::min(map.f[ZMIN][i], z);
                map.f[DEP][i] = map.f[DEPS][i] = map.f[LAG][i] = 0;
                if (ground.materials.natural && map.f[K][i] > 0 && map.f[SAND][i] < .5f) map.f[K][i] = std::min(map.f[K][i], naturalRate(map.f[TC][i]));
                strengthen(map, i, z, map.f[TC][i], map.f[K][i]);
            }
        map.prime();
        return cells ? moved / cells : 0;
    }
    // List every block with something to write, most urgent first. The bed can move where no water is left.
    void rank(const World& w, const Params& p, std::vector<std::pair<float, int>>& score) const {
        score.clear();
        for (int by = 0; by < blocksZ; ++by)
            for (int bx = 0; bx < blocksX; ++bx) {
                const int corner = w.at(by * 8, bx * 8);
                float most = 0;
                for (int y = 0; y < 8; ++y)
                    for (int i = corner + y * w.stride, e = i + 8; i < e; ++i)
                        if (const float size = std::abs(w.f[ACC][i]); size > most && w.accepts(i, w.f[ACC][i])) most = size;
                if (most >= p.step) score.push_back({-most, corner});
            }
        std::sort(score.begin(), score.end());
    }
    // One round of writing the rest of the bed. Returns true when nothing is left.
    bool writeRest(World& w, const Params& p, std::vector<int>& busy, std::vector<int>& ending) {
        const bool fresh = copyWater(w);
        if (stage != Stage::Unloading) begin(w, p, busy, ending);
        else if (fresh) prioritize(w, busy, ending);
        return flush(w, p, busy, ending);
    }
    int untilNext(const std::vector<int>& busy) const {  // Game time between two rounds.
        return std::accumulate(busy.begin(), busy.end(), 0) < columnsPerSecond() ? 125 : 1000;
    }
    void timeLapse() {
        World w(frame.rows, frame.cols);
        std::vector<int> busy(size_t(blocksX) * blocksZ, 0);  // Columns on their way to each block, roughly.
        Params p = defaults(1);
        try {
            return runLapse(w, busy, p);
        } catch (const std::exception& e) {
            deviceError = e.what();
        }
        lapseOwed = 0;  // The next solver reads what `saveSoil` kept.
        // The card failed. The next solver starts from the game's ground, so write the rest of the bed first.
        if (stage == Stage::Running) {
            std::deque<Sample> batch;
            std::vector<int> ending;
            for (int64_t next = clockMs;;) {
                while (clockMs < next && !stop) Sleep(5);
                if (stop) return;
                take(w, batch, busy, float(sediment.times));
                if (writeRest(w, p, busy, ending)) break;
                next = clockMs + untilNext(busy);
            }
            if (unloadWanted) {
                stage = Stage::Done;
                return;
            }
        }
        backend = -1;
    }
    void runLapse(World& w, std::vector<int>& busy, Params& p) {
        GpuPacing pace{gpuPercent, stop, unloadWanted};
        const auto paced = [&](auto work) {
            const Timer timer;
            work();
            pace.pause(timer.ms(), 1);
        };
        closeEdges(w, frame, recipe);
        std::deque<Sample> batch;
        while (!scanned) {
            if (stop) return;
            take(w, batch, busy, 1);
            Sleep(10);
        }
        take(w, batch, busy, 1);
        copyWater(w);
        std::memcpy(w.f[H], w.f[SEEN], w.size() * 4);
        int plumbed = outletVersion;
        connect(w);
        w.prime();

        {
            const auto means = ground.native ? std::vector<float>{} : originalCells(frame);
            const auto& was = ground.native ? original : means;
            for (int r = 0; r < frame.rows; ++r) std::memcpy(&w.f[FIRST][w.at(r, 0)], &was[size_t(r) * frame.cols], frame.cols * sizeof(float));
        }
        stage = Stage::Settling;
        if (!solverOnly) loadWorn(w);
        double flowed = 1;
        findStrength(w, [&](auto work, double seconds) {
            if (!stop) paced(work);
            balancing = int(flowed += seconds);
            return !stop;
        });
        balancing = 0;
        if (stop) return;
        for (int i = 0; i < int(w.size()); ++i)
            if (w.f[K][i] > 0 && w.f[Z][i] < offMap) strengthen(w, i, w.f[Z][i], w.f[TC][i], w.f[K][i]);
        // An untouched map can measure its springs as it goes. On a worn one, or once a player digs, measure on the map as it was.
        const auto before = copyMap(w);
        std::unique_ptr<World> young;  // The river on an untouched map when it began to measure, with soil that erodes at real speed.
        std::vector<Inlet> then;       // What the springs brought at that time.
        double age = 0;                // River days until then.
        const bool worn = restore(*before) > .1;
        dug = wrote = raised = lowered = 0;
        bool follows = !worn;  // The river started on the original map with these springs, so its own sand counts.
        Split split = Split::of(speed, frame.dx);
        // A river that the map came with starts in balance. Any other one digs its course first, so its bed starts slowly.
        const bool ramps = !worn && strength.empty();
        float bed = ramps ? split.early(0) : split.bed();
        const auto soil = [&](float ratio) {
            for (size_t i = 0; i < w.size(); ++i) w.f[K][i] *= ratio;
        };
        const auto parameters = [&](float times) {
            Params now = defaults(times);
            now.dx = frame.dx, now.sorting = stones;
            return now;
        };
        soil(bed);
        sediment.times = bed;
        p = parameters(bed);
        w.leads = true;
        Lapse river(w, p, bed, false);
        river.ahead(solverOnly ? 1e9f : 1.5f);
        river.payback = paybackDays * 86400;
        backend = 3;

        // Let the currents develop before they can move soil. The water starts as deep as the game's, so at 25 cm, where each
        // second of water takes long, a few minutes do.
        const int calm = int((ground.native ? 240 : settling) / river.beat());
        for (int k = 0; k < calm; ++k) {
            if (stop) return;
            if (k % 50 == 0) take(w, batch, busy, bed), river.load();
            paced([&] { river.update(false); });
            warmed = (k + 1) * warmupSeconds / calm;
        }
        river.store();

        struct Supply {
            bool ready = false;          // Don't measure again.
            std::vector<Inlet> springs;  // Empty: the springs follow the river's own water.
        };
        std::map<int, Supply> supplies;  // By speed of the bed.
        const auto known = [&](float times) -> const Supply& {
            const auto [at, fresh] = supplies.try_emplace(int(times));
            if (fresh) {
                at->second.springs = loadSupply(*before, times);
                at->second.ready = !at->second.springs.empty() || river.springs.empty();
            }
            return at->second;
        };
        std::unique_ptr<Trial> trial;
        double learned = 0;     // River days for which the springs have followed the river's own water.
        bool sampling = false;  // Those days count toward the average.
        const auto supply = [&] {
            const auto& found = known(bed).springs;
            river.measuring = found.empty();
            if (!river.measuring) river.adopt(found);
            learned = 0, sampling = false;
        };
        // Do a part of the measurement for one speed. `work` returns true when it's complete. If the card has no room for a
        // second river, the first one runs on without it.
        const auto measure = [&](float times, auto work) {
            try {
                if (!work()) return;
                const auto springs = ground.native ? refined(river.springs, w, trial->springs(), trial->world()) : trial->springs();
                supplies[int(times)] = {true, springs};
                saveSupply(*before, times, springs);
            } catch (const std::exception& e) {
                supplies[int(times)] = {true, {}};
                tell((std::string("Can't measure the springs' sand beside the river. ") + e.what()).c_str());
            }
            trial.reset();
            if (times == bed) supply();
        };
        if (worn) supply();
        else river.measuring = true;
        if (!solverOnly) loadSoil(w, river);
        lapseOwed = river.owed();
        struct Keep {  // However this visit ends.
            Session& s;
            const World& w;
            const Lapse& river;
            ~Keep() {
                if (s.solverOnly) return;
                try { s.saveSoil(w, river), s.record(w, s.stage != Stage::Done); } catch (...) {}
            }
        } keepSoil{*this, w, river};
        SaveWatch game(savesRoot());
        if (!solverOnly && !game.found()) tell("Can't find the game's saves, so waiting soil is only stored when erosion stops.");
        stage = Stage::Running;
        std::vector<std::pair<float, int>> score;
        std::vector<Job> out;
        std::vector<int> ending;             // Blocks to write while unloading.
        int64_t last = clockMs, next = last, report = last + 10000;
        double owed = 0, skipped = 0;        // Seconds of water still to run, and seconds of play that the river missed.
        double days = 0, reported = 0;       // River days so far, and at the last report.
        double workMs = 0;
        int crowded = 0;     // Rises while the co-op link can't keep up with the water.
        bool rough = false;  // Schedule a block at 10 cm of change instead of 2 cm.
        const float step = p.step;
        Flood flood;
        for (;;) {
            while (clockMs < next && !(unloadWanted && stage != Stage::Unloading)) {
                if (stop) return;
                if (trial && stage == Stage::Running) {
                    measure(trial->bed(), [&] {
                        bool ready = false;
                        paced([&] { ready = trial->step(); });
                        return ready;
                    });
                } else Sleep(5);
            }
            if (stop) return;
            const int64_t now = clockMs;
            const double passed = (now - last) / 1000.;
            last = now, next = now + 250;
            take(w, batch, busy, bed);
            if (!solverOnly && game.saved()) saveSoil(w, river), record(w, true);
            if (unloadWanted) {
                trial.reset();
                const bool done = writeRest(w, p, busy, ending);
                river.settle(), lapseOwed = river.owed();
                if (done) {
                    stage = Stage::Done;
                    return;
                }
                next = now + untilNext(busy);
                owed = 0;
                continue;
            }
            if (stage == Stage::Unloading) stage = Stage::Running;  // Switched on again before the soil was all written.
            const auto from = std::chrono::steady_clock::now();
            const int plumbing = outletVersion;
            if (plumbing != plumbed) {
                river.reached.clear();  // The water changes course or level, and what it left behind can wait.
                plumbed = plumbing, connect(w), river.connect();
                bool more = false;
                for (size_t i = 0; i < w.size() && !more; ++i) more = w.f[SRC][i] > before->f[SRC][i] || w.f[LEVEL][i] > before->f[LEVEL][i];
                if (more && !solverOnly) startFlood(w, flood);
                // Other springs bring other sand. Until a new measurement is ready, each one keeps its share.
                for (int k : {SRC, LEVEL}) std::memcpy(before->f[k], w.f[k], w.size() * 4);
                trial.reset(), young.reset(), then.clear(), supplies.clear();
                follows = false, learned = 0, sampling = false;
                if (!known(bed).springs.empty()) supply();
            }
            flood.play += passed;
            const bool held = !flood.late.empty();
            followFlood(w, flood);
            const bool news = copyWater(w);
            flood.surveys += news;
            if (news || held || river.reached.empty()) reach(w, flood, river.reached);

            // The first truckloads that a player moves can turn the river. Banks that fall in after a cut belong to the river.
            if (follows && dug > 20 + .05 * wrote) follows = false, learned = 0, sampling = false;

            // Change the speed of the bed once the springs' sand at that speed is known.
            split = Split::of(speed, frame.dx);
            const bool early = ramps && days < Split::days;
            const float want = early ? split.early(days) : split.bed();
            if (want != bed && (early || known(want).ready || !recycle)) {
                // The soil in the water now stands for more or less of the bed.
                double load = 0;
                for (size_t i = 0; i < w.size(); ++i) {
                    load += double(w.f[S][i]) + w.f[M][i];
                    const double left = w.exported(int(i)) * bed / want;
                    w.f[OUT_][i] = float(left), w.f[OUT_REM][i] = float(left - w.f[OUT_][i]);
                }
                brought += load * (double(want) - bed), river.owe(-load * (double(want) - bed));
                soil(want / bed);
                bed = want;
                sediment.owed *= sediment.times / bed, sediment.times = bed;
                p = parameters(bed);
                river.bed(bed);
                // The river's own sand counts if all of it was measured at one speed.
                follows &= early && !sampling;
                if (!follows) supply();
            }
            // Measure beside the river for the next speed of the bed. A worn river also needs the original map's sand. An
            // untouched one goes through its first hours only once, and the measurement goes on from there.
            const float need = want != bed ? want : early || known(bed).ready ? split.bed() : bed;
            if (recycle && !known(need).ready && !(follows && (need == (ramps ? split.early(sampleFrom) : split.bed()) || (!young && !ground.native)))) {
                if (!trial || trial->bed() != need) {
                    trial.reset();
                    measure(need, [&] {
                        if (ground.native) {  // At 25 cm, two river days can take an hour. 1 m cells give the average in a minute.
                            Params meters = parameters(need);
                            meters.dx = frame.dx * 4;
                            trial = std::make_unique<Trial>(coarser(*before), meters, need);
                        } else trial = std::make_unique<Trial>(copyMap(young ? *young : *before), parameters(need), need, young ? age : 0, then);
                        return false;
                    });
                }
            } else trial.reset();

            const double water = speed / double(bed), day = river.beat() * bed / 86400;
            owed += passed * water;
            // The card is too slow for this speed, or the game can't take the changes. Skip the time instead of the erosion.
            if (const double most = std::max(water, river.beat()); owed > most) skipped += (owed - most) / water, owed = most;
            const int updates = int(owed / river.beat());
            bool waited = false;
            if (updates) {
                river.load();
                river.clean(!recycle);
                if (!recycle) follows = false, learned = 0, sampling = false;
                const Timer spent;
                for (int k = 0; k < updates && !stop && !unloadWanted; ++k) {
                    // The river waits when the game's ground falls behind, so that it keeps its course.
                    if (k % 16 == 0 && !solverOnly && (waited = river.waiting() > 8 + river.tiles() / 8)) break;
                    if (spent.ms() > (trial ? 125 : 225)) break;
                    if (river.measuring && (follows || known(bed).ready) && !sampling && learned >= sampleFrom) {
                        sampling = true, river.startMeasuring();
                        if (follows && !ground.native) river.store(), young = copyMap(w, 1 / bed), then = river.springs, age = learned;
                    }
                    paced([&] { river.update(); });
                    owed -= river.beat(), days += day, learned += day;
                    flood.water += river.beat(), flood.calm += river.beat();
                }
                river.store();
                brought += (river.brought() - broughtBefore) * bed, broughtBefore = river.brought(), lapseOwed = river.owed();
                if (sampling && learned >= Split::days) {
                    river.hold(), sampling = false;
                    if (known(bed).springs.empty()) {
                        supplies[int(bed)] = {true, river.springs};
                        if (follows) saveSupply(*before, bed, river.springs);
                    } else supply();
                }
            }
            rank(w, p, score);
            const bool all = solverOnly || choose(w, p, score, busy, out);
            crowded = std::clamp(crowded + (linked && !all ? 1 : -1), 0, 240);
            if (crowded == 0 || crowded == 240) rough = crowded > 0;
            p.step = rough || waited ? .10f : step;  // Fewer and larger changes when the game can't keep up.
            workMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
            riverDays = float(days), bedSpeed = bed, measuringSand = trial || (river.measuring && !river.springs.empty());
            {
                Lock lock(gate);
                flowing.assign(w.live.begin(), w.live.end());
            }
            if (now < report) continue;
            const double seconds = (now - report) / 1000. + 10;
            report = now + 10000;
            pacedSpeed = float((days - reported) * 86400 / seconds), reported = days;
            count(w);
            Lock lock(gate);
            totals.simulated = int64_t(days * 86400);
            totals.flowMs = workMs / seconds, workMs = 0;
            totals.active = river.tiles(), totals.late = int(skipped);
            totals.raised = raised, totals.lowered = lowered;
            totals.inflow = 0;
            for (const auto& spring : river.springs) totals.inflow += w.f[SRC][spring.cell];
        }
    }
#endif
    void physics() {
        finder = CreateThread(nullptr, 0, [](void* p) -> DWORD {
            try { static_cast<Session*>(p)->find(); } catch (...) {}  // Without it, packed riverbeds wear slowly.
            return 0;
        }, this, 0, nullptr);
        if (finder) SetThreadPriority(finder, THREAD_PRIORITY_LOWEST);
#ifdef RAK_EROSION_CUDA
        if (lapse) return timeLapse();
#endif

#ifdef RAK_EROSION_GPU
        Gpu gpu;
        GpuPacing pace{gpuPercent, stop, unloadWanted};
        if (ground.native) {
            if (!gpu.open()) {
                deviceError = gpu.error();
                backend = -1;
                return;
            }
            backend = gpu.backend();
        }
#endif
        World w(frame.rows, frame.cols);
        closeEdges(w, frame, recipe);
        std::deque<Sample> batch;
        std::vector<int> busy(size_t(blocksX) * blocksZ, 0);  // Columns on their way to each block, roughly.
        float fast = speed;
        while (!scanned) {
            if (stop) return;
            take(w, batch, busy, fast);
            Sleep(10);
        }
        take(w, batch, busy, fast);
        copyWater(w);
        std::memcpy(w.f[H], w.f[SEEN], w.size() * 4);
        int plumbed = outletVersion;
        connect(w);
        w.prime();
        Params p = defaults(fast);
        p.dx = frame.dx;
        const float hold = p.hold, step = p.step;
        int crowded = 0;     // Rises while the co-op link can't keep up with the water.
        bool rough = false;  // Increase the threshold for scheduling a block from 2 to 10 cm.
        const auto simulate = [&] {
#ifdef RAK_EROSION_GPU
            if (backend > 0) {
                if (gpu.advance(w, p, true, &pace)) {
                    Lock lock(gate);
                    totals.gpu = gpu.profile();
                    totals.gpuMs = gpu.lastMs;
                    totals.gpuWaitMs = gpu.waitMs;
                    return true;
                }
                if (stop) return false;
                // Keep the sediment inventory and pending writes if the GPU fails midstream.
                deviceError = gpu.error();
                backend = -2;
            }
#endif
            advance(w, p, true);
            return true;
        };
        // Let the currents develop before they can move soil.
        stage = Stage::Settling;
        for (int s = 0; s < (ground.native ? 20 : warmupSeconds); s += p.tick) {
            if (stop) return;
            take(w, batch, busy, fast);
            copyWater(w);
            if (!simulate()) return;
            warmed = (s + p.tick) * (ground.native ? warmupSeconds / 20 : 1);
        }
        {
            const auto means = ground.native ? std::vector<float>{} : originalCells(frame);
            const auto& was = ground.native ? original : means;
            recycler.original.assign(w.size(), 0);
            for (int r = 0; r < frame.rows; ++r)
                std::memcpy(&recycler.original[w.at(r, 0)], &was[size_t(r) * frame.cols], frame.cols * sizeof(float));
        }
        if (!solverOnly) loadSoil(w);
        struct Keep {  // However this visit ends.
            Session& s;
            const World& w;
            ~Keep() {
                if (s.solverOnly) return;
                try { s.saveSoil(w), s.record(w, s.stage != Stage::Done); } catch (...) {}
            }
        } keepSoil{*this, w};
        SaveWatch game(savesRoot());
        if (!solverOnly && !game.found()) tell("Can't find the game's saves, so waiting soil is only stored when erosion stops.");
        stage = Stage::Running;
        std::vector<std::pair<float, int>> score;
        std::vector<Job> out;
        std::vector<int> ending;      // Blocks to write while unloading.
        int64_t next = clockMs + p.tick * 1000, report = next;
        w.flowMs = w.tickMs = 0;
        int steps = 0, late = 0, traced = 0;
        for (;;) {
            while (clockMs < next && !(unloadWanted && stage != Stage::Unloading)) {
                if (stop) return;
                Sleep(5);
            }
            if (stop) return;
            if (const int64_t behind = clockMs - next; behind > 10000) late += int(behind / 1000), next = clockMs;
            next += p.tick * 1000;
            if (const float want = speed; want != fast) {
                for (size_t i = 0; i < w.size(); ++i) w.f[K][i] *= want / fast;
                fast = want;
                const Params now = defaults(fast);
                p.kdep = now.kdep, p.cmax = now.cmax;
            }
            take(w, batch, busy, fast);
            if (!solverOnly && game.saved()) saveSoil(w), record(w, true);
            if (unloadWanted) {
                const bool fresh = copyWater(w);
                if (stage != Stage::Unloading) begin(w, p, busy, ending);
                else if (fresh) prioritize(w, busy, ending);
                if (flush(w, p, busy, ending)) {
                    stage = Stage::Done;
                    return;
                }
                // With no flow calculation left, check small final writes more often.
                next = clockMs + (std::accumulate(busy.begin(), busy.end(), 0) < columnsPerSecond() ? 125 : 1000);
                continue;
            }
            if (stage == Stage::Unloading) stage = Stage::Running;  // Switched on again before the soil was all written.
            copyWater(w);
            if (const int v = outletVersion; v != plumbed) plumbed = v, connect(w);
            if (!simulate()) return;
            const auto from = std::chrono::steady_clock::now();
            if (traced++ % 5 == 0) recycler.survey(w);
            recycler.collect(w);
            if (recycle) recycler.feed(w, p);
            plan(w, p);
            loan.settle(w, p, recycler);
            soften(w, p);
            settle(w, p, score);
            // Keep the normal flow and sediment work. Predictions stay in ACC,
            // subject to the same backlog limits, and never reach the game.
            const bool all = solverOnly || choose(w, p, score, busy, out);
            crowded = std::clamp(crowded + (linked && !all ? 1 : -1), 0, 30);
            if (crowded == 0 || crowded == 30) rough = crowded > 0;
            p.hold = rough ? .25f : hold, p.step = rough ? .10f : step;
            w.tickMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
            {
                Lock lock(gate);
                totals.simulated += p.tick;
            }
            ++steps;
            if (clockMs < report) continue;
            report = clockMs + 10000;
            count(w);
            Lock lock(gate);
            totals.flowMs = (w.flowMs + w.tickMs) / (steps * p.tick);
            totals.active = int(w.use.size()), totals.late = late;
            w.flowMs = w.tickMs = 0;
            steps = 0;
        }
    }
    // Soil in the water, soil off the map, and changes still planned, for the log.
    void count(const World& w) {
        double water = 0, left = 0, cuts = 0, fills = 0, dry = 0;
        for (int r = 0; r < frame.rows; ++r)
            for (int i = w.at(r, 0), e = i + frame.cols; i < e; ++i) {
                water += double(w.f[S][i]) + w.f[M][i], left += w.exported(i);
                const float acc = w.f[ACC][i];
                cuts += std::max(0.f, -acc);
                fills += std::max(0.f, acc);
                if (acc > 0 && w.f[SEEN][i] <= .002f) dry += acc;
            }
        const double area = double(frame.dx) * frame.dx, times = sediment.times, debt = sediment.owed * times;
        Lock lock(gate);
        totals.water = (water * times - loan.total()) * area, totals.left = (left * times - brought - recycler.returned - recycler.repaid) * area;
        totals.returned = (brought + recycler.returned) * area, totals.held = (lapseOwed + recycler.waiting()) * area;
        totals.pending = (cuts + fills + std::abs(debt)) * area;
        totals.pendingCuts = cuts * area, totals.pendingFills = fills * area;
        totals.balance = (fills - cuts - debt) * area;
        totals.dry = dry * area;
        totals.refused = sediment.refused * area;
    }

    // ---- Unloading, on the physics thread.
    friend void testNativeShutdown();
    static constexpr float tiny = 1e-4f;  // Changes under 0.1 mm a cell aren't worth a write.
    // A 1 m cell can pool a thin deposit on one of 16 columns. A native cell has only one.
    float minimumFill() const { return ground.native ? thin : tiny; }
    bool worthWriting(float change) const { return change < -tiny || change > minimumFill(); }
    static constexpr uint32_t refusalWait = 10;  // Seconds until the second and last try of a change that the game refused.
    int64_t nextInventory{};
    unsigned slowReplies{};
    std::vector<uint8_t> tries;  // Final writes tried on each cell. A refused one counts as half of the limit.
    std::vector<int> layers;  // Keep adjacent blocks near the same pass, even through a slow link.
    // A cut can span all 16 columns. Fills need at least half a millimeter per column.
    int cost(float change) const {
        if (ground.native) return 1;
        return change < 0 ? 16 : int(std::ceil(std::min(16.f, change * 16 / thin)));
    }
    // Count both values on the same pass. The full inventory also includes
    // subthreshold changes and refusals that have exhausted their retries.
    struct WriteEstimate { double columns{}, volume{}; };
    void estimate(WriteEstimate& writes, float change) const {
        writes.columns += cost(change) * (change > Relief::lift ? std::ceil(change / Relief::lift) : 1.);
        writes.volume += std::abs(double(change)) * frame.dx * frame.dx;
    }
    // Visit the flow cells of block `b` that lie on the map: k is 0 to 63, i is the index in the world, and `cell` the
    // index in a plain row-by-row array.
    template <class Visit> void each(const World& w, int b, Visit visit) const {
        const int by = b / blocksX * 8, bx = b % blocksX * 8;
        for (int k = 0; k < 64; ++k) {
            const int r = by + k / 8, c = bx + k % 8;
            if (r < frame.rows && c < frame.cols) visit(k, w.at(r, c), size_t(r) * frame.cols + c);
        }
    }
    // Write the largest changes first. A survey can reveal a new channel while the
    // queue drains, so refresh the set of wet blocks before redirecting any fills.
    WriteEstimate prioritize(const World& w, const std::vector<int>& busy, std::vector<int>& ending) const {
        std::vector<std::pair<float, int>> work;
        WriteEstimate writes;
        for (int b = 0; b < blocksX * blocksZ; ++b) {
            float total = 0;
            bool wetBlock = false;
            each(w, b, [&](int, int i, size_t) {
                const float acc = w.f[ACC][i];
                wetBlock |= w.f[SEEN][i] > .002f;
                if (worthWriting(acc)) total += std::abs(acc), estimate(writes, acc);
            });
            // Pending replies and redirected deposits can reach initially empty blocks.
            if (total > 0 || busy[b] || wetBlock) work.push_back({-total, b});
        }
        std::sort(work.begin(), work.end());
        ending.clear();
        for (const auto& item : work) ending.push_back(item.second);
        return writes;
    }
    void begin(World& w, const Params& p, const std::vector<int>& busy, std::vector<int>& ending) {
        if (!lapse) loan.forgive(w, recycler);
        count(w);
        const double held = report().water;
        if (lapse) {  // The water takes its soil along, as it did all the time.
            for (size_t i = 0; i < w.size(); ++i)
                w.carryOut(int(i), double(w.f[S][i]) + w.f[M][i]), w.f[S][i] = w.f[M][i] = 0;
        }
        const double dropped = drop(w, p, true) * frame.dx * frame.dx;
        if (!lapse) recycler.collect(w, true);
        const auto writes = prioritize(w, busy, ending);
        slowReplies = 0;
        tries.assign(size_t(frame.rows) * frame.cols, 0);
        layers.assign(busy.size(), 0);
        count(w);
        {
            Lock lock(gate);
            totals.dropped = dropped, totals.carried = std::max(0., held - dropped - totals.water);
            totals.columns = writes.columns, totals.queued = writes.volume;
        }
        nextInventory = clockMs + 1000;
        stage = Stage::Unloading;
    }
    // Cancel refused cuts against pending deposits. Spread refused fills across wet
    // neighbors before scheduling any writes, even across block boundaries.
    bool flush(World& w, const Params& p, std::vector<int>& busy, std::vector<int>& ending) {
        int budget = ahead(p, busy);
        bool work = std::any_of(busy.begin(), busy.end(), [](int n) { return n > 0; });
        WriteEstimate writes;
        std::vector<Job> out;
        const auto open = [&](int i, size_t cell) {
            return w.accepts(i, w.f[ACC][i]) && w.f[Z][i] < offMap && tries[cell] < Relief::lastPasses;
        };
        for (int b : ending) {
            if (busy[b]) continue;
            each(w, b, [&](int, int i, size_t cell) {
                float& cut = w.f[ACC][i];
                if (!(cut < -tiny) || open(i, cell)) return;
                each(w, b, [&](int, int j, size_t other) {
                    const float fill = w.f[ACC][j];
                    if (!(cut < 0 && fill > 0) || !open(j, other)) return;
                    const float amount = std::min(fill, -cut);
                    withdraw(w, j, amount);
                    cut += amount;
                });
            });
            // Moving a deposit to a fresh neighbor mustn't reset the retry limit.
            if (slowReplies >= Relief::lastPasses) continue;
            each(w, b, [&](int, int i, size_t cell) {
                if (!(w.f[ACC][i] > minimumFill()) || open(i, cell)) return;
                redirect(w, i, [&](int j) {
                    const int r = j / w.stride - 1, c = j % w.stride - 8;
                    return !busy[r / 8 * blocksX + c / 8] && open(j, size_t(r) * frame.cols + c);
                });
            });
        }
        std::stable_sort(ending.begin(), ending.end(), [&](int a, int b) { return layers[a] < layers[b]; });
        for (int b : ending) {
            if (busy[b]) {
                // Count every remaining layer of the block in the time estimate.
                each(w, b, [&](int, int i, size_t) {
                    const float acc = w.f[ACC][i];
                    if (worthWriting(acc)) estimate(writes, acc);
                });
                continue;
            }
            Job job;
            job.block = b;
            int n = 0, need = 0;
            each(w, b, [&](int k, int i, size_t cell) {
                const float acc = w.f[ACC][i];
                if (!worthWriting(acc) || !open(i, cell)) return;
                job.changed |= uint64_t(1) << k;
                job.change[k] = std::min(acc, Relief::lift);
                if (budget > 0) job.shape[k].sample(w, i, true, ground.native);
                estimate(writes, acc);
                ++n, need += cost(acc);
            });
            if (!n) continue;
            work = true;
            if (budget <= 0) continue;
            ++layers[b];
            busy[b] = need, budget -= need;
            out.push_back(job);
        }
        // Only the HUD needs an interim sum. Always count the final balance.
        if (!work || clockMs >= nextInventory) {
            count(w);
            nextInventory = clockMs + 1000;
        }
        Lock lock(gate);
        dispatch(out);
        totals.columns = writes.columns, totals.queued = writes.volume;
        return !work;
    }

    // Called with the gate held. Avoid copying all the column profiles
    // while the game thread waits for the next batch.
    void dispatch(std::vector<Job>& out) {
        if (jobs.empty()) jobs.swap(out);
        else jobs.insert(jobs.end(), out.begin(), out.end());
    }

    // Columns to hand to the simulation thread now. Two passes' worth stay on the way, so that it never runs dry.
    int ahead(const Params& p, const std::vector<int>& busy) const {
        const int most = lapse ? columnsPerSecond() / 2 : columnsPerSecond() * p.tick * 2;
        return std::accumulate(busy.begin(), busy.end(), most, std::minus<>{});
    }
    // Send the most urgent blocks, within what the game can take. On a co-op link, they take turns. Returns false when some
    // had to wait.
    bool choose(const World& w, const Params& p, std::vector<std::pair<float, int>>& score, std::vector<int>& busy, std::vector<Job>& out) {
        out.clear();
        int left = ahead(p, busy);
        const auto block = [&](int corner) { return (corner / w.stride - 1) / 8 * blocksX + (corner % w.stride - 8) / 8; };
        if (linked) turns.order(score, block);
        for (const auto& [urgency, corner] : score) {
            if (left <= 0) break;
            Job job;
            job.block = block(corner);
            if (busy[job.block]) continue;
            int n = 0;
            for (int k = 0; k < 64; ++k) {
                const int i = corner + k / 8 * w.stride + k % 8;
                const float acc = w.f[ACC][i];
                // Also finish a cut that is too small for a normal step but reaches the depth limit.
                const bool last = acc < -.003f && w.bed(i) - w.f[ZMIN][i] < .003f;
                if ((std::abs(acc) < p.step / 2 && !last) || !w.accepts(i, acc)) continue;
                if (!acc) continue;
                job.changed |= uint64_t(1) << k;
                job.change[k] = acc;
                job.shape[k].sample(w, i, false, ground.native);
                ++n;
            }
            if (!n) continue;
            busy[job.block] = n * (ground.native ? 1 : 16);
            left -= busy[job.block];
            turns.took(job.block);
            out.push_back(job);
        }
        if (!out.empty()) {
            Lock lock(gate);
            dispatch(out);
        }
        return left > 0;
    }
};

}  // namespace erosion
