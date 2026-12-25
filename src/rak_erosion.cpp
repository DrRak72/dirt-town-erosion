// Flowing water wears away soft ground and settles it downstream. Rock and gravel stay.
#define NOMINMAX
#include "modloader.h"
#include "preferences.h"
#include "recipe.h"
#include "session.h"
#include <memory>
#include <utility>

namespace erosion {
constexpr char modId[] = "rak_erosion";
const MLApi* api{};
bool ready{};
Engine engine{};
std::unique_ptr<Session>& session = *new std::unique_ptr<Session>;  // Never destroyed at exit, when its threads are gone.
int on{};                // Survives a live update.
uintptr_t staying{};     // The site seen last, and for how many steps. The game loads small sites for its pictures.
int siteSteps{};
int stayingPlayer{-1};
VisitSoil& visitSoil = *new VisitSoil;  // Same lifetime as the session holder.
Stage told{};
FrameBudget renderBudget;
bool riverClock{true};  // Show the river days while a time lapse runs.
ULONGLONG nextRead{}, nextLog{}, nextProgress{};
double stepSeconds = 1. / 60;
SRWLOCK lock = SRWLOCK_INIT;

void say(const char* text) {
    api->Log(modId, "%s", text);
    api->Toast(text);
}

void readSettings() {
    if (!session) return;
    session->speed = float(prefs::number(api, modId, "speed", 100, 1, 10000));
    session->recycle = prefs::flag(api, modId, "recycle", true);
    session->limitDepth(float(prefs::number(api, modId, "depth limit", 3, 0, 10)));
    riverClock = prefs::flag(api, modId, "river clock", true);
    renderBudget.limit(int(prefs::number(api, modId, "gpu budget", FrameBudget::defaultCap, FrameBudget::minimum, 100)));
    session->gpuPercent = renderBudget.percent;
}

// Saved copies of each map's original ground and rivers.
std::wstring cacheFolder() {
    wchar_t path[MAX_PATH + 1]{};
    const DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (!n || n >= MAX_PATH) return {};
    std::wstring s(path, n);
    s.resize(s.find_last_of(L'\\') + 1);
    return s + L"mod_configs\\rak_erosion";
}
std::wstring (*savedFolder)() = cacheFolder;

// Play, joined, editor, and clip sites live on the main thread's stack, and the game frees them through the six calls
// hooked in `install`. The menu's picture sites live on the heap and end elsewhere, so erosion never runs on them.
bool onStack(uintptr_t site) {
    ULONG_PTR low = 0, high = 0;
    GetCurrentThreadStackLimits(&low, &high);
    return site >= low && site < high;
}
bool (*sessionSite)(uintptr_t) = onStack;

Totals ended{};  // The totals of the session that ended last.

void reportDeposits(const Ground& ground) {
    if (ground.filled > 0)
        api->Log(modId, "Terrain deposits %.3f m3 of sand (%.1f%%), %.3f m3 of other soil.",
                 ground.sandFilled, 100 * ground.sandFilled / ground.filled, ground.filled - ground.sandFilled);
}

const char* solverName(const Session& s) {
    if (s.lapse) return "CUDA time lapse";  // It has no other backend, and says so before the card's first update.
    const int backend = s.backend;
    return backend == 1 ? "CUDA" : backend == 2 ? "DirectCompute" : "CPU";
}

void performance(const Session& s, const Totals& t) {
    if (!s.frames) return;
    api->Log(modId, "Performance 0.9.0, %s, %s at %s. %.1f FPS (%.2f ms/frame, %.1f s sampled, baseline %.2f ms). "
             "%lld s simulated, %llu columns written, %.2f ms/frame in terrain writer. "
             "%llu tile updates across %llu writing ticks.",
             s.solverOnly ? "solver only" : "full erosion", solverName(s),
             s.live().native ? "25 cm" : "1 m", 1000. * s.frames / s.frameTime, s.frameTime / s.frames,
             s.frameTime / 1000, renderBudget.baselineMs, t.simulated, s.columnsWritten, s.writeMs / s.frames,
             s.tilesWritten, s.writingTicks);
    if (s.lapse)
        api->Log(modId, "River day %.2f. Speed %.0f of %.0f, bed %.0f times real time%s. Springs bring %.1f m3/s. The game and players raised %.0f m3 and lowered %.0f m3.",
                 s.riverDays.load(), s.pacedSpeed.load(), s.speed.load(), s.bedSpeed.load(),
                 s.measuringSand ? ", measuring the sand in the rivers" : "", t.inflow, t.raised, t.lowered);
}

void stop(const char* why) {
    if (session) {
        const auto t = ended = session->report();
        performance(*session, t);
        if (session->solverOnly)
            api->Log(modId, "Solver only stopped (%s). Discarded predictions. No terrain writes.", why);
        else
            api->Log(modId, "Stopped: %s. Cut %.1f m3, settled %.1f m3, off the map %.1f m3, still in the water %.1f m3, not written %.2f m3. Canceled %.2f m3 of forecast cuts.",
                     why, t.cut, t.fill, t.left, t.water, t.pending, t.refused);
        reportDeposits(session->live());
        if (session->stage == Stage::Done)
            api->Log(modId, "Net fill pending %.3f m3, dry deposits pending %.3f m3. Sediment balance error %.4f m3.",
                     t.balance, t.dry, t.cut - t.fill - t.left - t.water - t.balance);
        session.reset();
    }
    told = {};
    nextProgress = 0;
}

// The solvers, best first. A run starts with the first one that the build and the settings allow. If the graphics card
// can't run it, the next one takes over.
enum class Solver { FineTimeLapse, TimeLapse, Fine, Coarse };
Solver choose(Solver from) {
#ifdef RAK_EROSION_GPU
    if (from == Solver::Coarse || !prefs::flag(api, modId, "gpu", true)) return Solver::Coarse;
    const bool fine = prefs::flag(api, modId, "25 cm grid", true);
#ifdef RAK_EROSION_CUDA
    if (from <= Solver::TimeLapse && prefs::flag(api, modId, "time lapse", true))
        return from == Solver::FineTimeLapse && fine ? from : Solver::TimeLapse;
#endif
    return fine ? Solver::Fine : Solver::Coarse;
#else
    (void)from;
    return Solver::Coarse;
#endif
}

void start(uintptr_t site, int player, bool solverOnly, Solver from = Solver::FineTimeLapse) {
    Recipe recipe;
    if (!readRecipe(site, recipe)) {
        on = false;
        return say("Erosion can't read this map's water settings.");
    }
    api->Log(modId, "Reading the original map. %zu springs, %zu placed ponds, %s edges, player %d.", recipe.springs.size(),
             recipe.ponds.size(), recipe.openEdge ? "open" : "closed", player);
    try {
        const Solver solver = choose(from);
        session = std::make_unique<Session>(site, player, engine, recipe, savedFolder(), visitSoil,
                                            solver == Solver::Fine || solver == Solver::FineTimeLapse,
                                            int(prefs::number(api, modId, "builders", 0, 0, 8)), solverOnly, solver <= Solver::TimeLapse);
        api->Log(modId, "Original ground: %d builders, %d blocks.", session->builderCount(), session->blockCount());
    } catch (...) {
        session.reset();
        on = false;
        return say("Erosion can't read this ground.");
    }
    readSettings();
    nextProgress = 0;
    nextLog = 0;
    say(solverOnly ? "Solver only. Reading the map without terrain writes." : "Erosion on. Reading the original map.");
}

// Developer check, solo only: rebuild one block, dig it, rebuild it again, and restore it.
void selfTest() {
    static std::array<Cell, 1024> first, second;
    double same = 0, median = 0, largest = 0;
    session->compare(same, median, largest);
    api->Log(modId, "Self-test: %.2f%% of columns match the rebuilt original. Median difference %.4f m, largest %.2f m.", same * 100,
             median, largest);
    double at[3]{};
    const auto& g = session->live().surface.grid;
    if (!api->PlayerPos || !api->PlayerPos(session->site, at)) return api->Log(modId, "Self-test: no player position.");
    const int x = std::clamp((int(std::floor(at[0] / g.size)) - g.x0) / 32 + 3, 0, g.blocks - 1);
    const int z = std::clamp((int(std::floor(at[2] / g.size)) - g.z0) / 32, 0, (g.h + 31) / 32 - 1);
    const int block = z * g.blocks + x;
    const auto& ground = session->live();
    if (!session->rebuild(block, first.data())) return api->Log(modId, "Self-test: the site is busy.");
    int dug = 0;
    std::vector<std::pair<uint32_t, Cell>> saved;
    for (int i = 0; i < 64; ++i) {
        const uint32_t index = uint32_t((z * 32 + 8 + i / 8) * g.w + x * 32 + 8 + i % 8);
        const Cell was = ground.column[index];
        Cell deep = was;
        for (auto& t : deep.thickness) t = 0;
        deep.base = was.height() - 2;
        gt::earth::Address a{};
        ground.surface.engine.resolve(&a, ground.surface.ground, index, was.height());
        if (a.layer != -1 || a.index != index) continue;
        ground.surface.engine.set(ground.surface.ground, &a, &deep);
        dug += ground.surface.matches(index, deep);
        saved.push_back({index, was});
    }
    const bool again = session->rebuild(block, second.data());
    size_t differ = 0;
    for (size_t i = 0; i < first.size(); ++i) differ += std::memcmp(&first[i], &second[i], sizeof(Cell)) != 0;
    int restored = 0;
    for (const auto& [index, was] : saved) {
        gt::earth::Address a{};
        ground.surface.engine.resolve(&a, ground.surface.ground, index, was.height() - 2);
        ground.surface.engine.set(ground.surface.ground, &a, &was);
        restored += ground.surface.matches(index, was);
    }
    api->Log(modId, "Self-test: block %d. Dug %d columns by 2 m. Rebuilt again: %s, %zu of 1024 columns differ. Restored %d.", block,
             dug, again ? "yes" : "no", differ, restored);
}

// MLCard is copied by the loader and expires on its own after the last tick.
// All percentages describe a measured part of the current stage, not wall time.
void progress(Session& s, Stage stage) {
    if (!api->Card) return;
    char line[112]{}, hint[96]{};
    const auto show = [&](const char* label, int done, int total, const char* unit) {
        const int percent = int(100LL * done / std::max(total, 1));
        std::snprintf(line, sizeof line, "%s   %d%%", label, percent);
        std::snprintf(hint, sizeof hint, "%d / %d %s", done, total, unit);
    };
    if (stage == Stage::Done) {
        std::snprintf(line, sizeof line, "Off - sending final co-op changes");
        std::snprintf(hint, sizeof hint, "Stay on this site");
    } else if (stage == Stage::Unloading || (stage == Stage::Running && s.unloading())) {
        const auto t = s.report();
        const bool paused = s.link.limited && !s.link.connected;
        if (paused) std::snprintf(line, sizeof line, "Off - waiting for co-op connection");
        else if (stage == Stage::Running) std::snprintf(line, sizeof line, "Stopping - finishing current step");
        else std::snprintf(line, sizeof line, "Off - %s", t.columns > s.columnsPerSecond() * 5 ?
                           "settling soil" : "checking final changes");
        if (stage == Stage::Unloading && t.columns > 0 && t.queued >= .001)
            std::snprintf(hint, sizeof hint, "%.3f m3 queued   /   ~%.0f column writes   /   Stay on this site", t.queued, t.columns);
        else std::snprintf(hint, sizeof hint, "Stay on this site");
    } else if (stage == Stage::Rebuilding) {
        const int done = s.rebuilt.load();
        if (s.fromCopy) std::snprintf(line, sizeof line, "1/3   Loading cached terrain");
        else if (done <= s.checks()) show("1/3   Checking map", done, s.checks(), "samples");
        else if (done == s.blockCount()) std::snprintf(line, sizeof line, "1/3   Saving terrain cache");
        else show("1/3   Rebuilding terrain", done, s.blockCount(), "blocks");
    } else if (stage == Stage::Scanning) {
        if (s.scannedRows() < s.totalRows())
            show("2/3   Reading water", s.scannedRows(), s.totalRows(), "rows");
        else if (s.surveyed() < s.surveySize())
            show("2/3   Surveying terrain", s.surveyed(), s.surveySize(), "blocks");
        else std::snprintf(line, sizeof line, "2/3   Preparing solver");
    } else if (stage == Stage::Settling) {
        const int percent = std::min(100, s.warmed.load() * 100 / Session::warmupSeconds);
        if (s.balancing > 0) std::snprintf(line, sizeof line, "3/3   Finding the river's balance   %d min of flow", s.balancing.load() / 60);
        else std::snprintf(line, sizeof line, "3/3   Estimating currents   %d%%", percent);
        std::snprintf(hint, sizeof hint, "%s   /   %s", solverName(s), s.live().native ? "25 cm" : "1 m");
    } else if (stage == Stage::Running && s.lapse && riverClock) {
        std::snprintf(line, sizeof line, "River day %.*f", s.riverDays < 10 ? 2 : 1, s.riverDays.load());
        if (s.pacedSpeed > 0) std::snprintf(hint, sizeof hint, "%.0f times real time", s.pacedSpeed.load());
    } else return;
    MLCard card{};
    card.title = "RAK EROSION";
    card.state = line;
    card.hint = *hint ? hint : nullptr;
    api->Card(&card);
}

void report() {
    auto& s = *session;
    const auto now = GetTickCount64();
    const Stage stage = s.stage;
    if (stage == Stage::Failed) {
        on = false;
        stop("the physics thread failed");
        return say("Erosion stopped. Check modloader.log.");
    }
    if (stage != told) {
        told = stage;
        if (stage == Stage::Scanning && s.fromCopy)
            api->Log(modId, "Original ground ready from the saved copy in %.0f ms.", s.rebuildMs);
        else if (stage == Stage::Scanning)
            api->Log(modId, "Original ground ready. %d blocks in %.0f ms.", s.rebuilt.load(), s.rebuildMs);
        if (stage == Stage::Scanning && !s.solverOnly && !s.link.limited && prefs::flag(api, modId, "self test", false)) selfTest();
        if (stage == Stage::Running) {
            nextLog = now + 30000;
            say(s.solverOnly ? "Solver only. Terrain changes are disabled."
                : s.backend == 3 ? s.live().native ? "Erosion is running as a time lapse on CUDA at 25 cm." : "Erosion is running as a time lapse on CUDA at 1 m."
                : s.backend == 1 ? "Erosion is running on CUDA at 25 cm."
                : s.backend == 2 ? "Erosion is running on DirectCompute at 25 cm." : "Erosion is running on the CPU.");
        }
        nextProgress = stage == Stage::Settling ? now + 5000 : 0;
    }
    if (stage != Stage::Done) progress(s, stage);
    if (!api->Card && stage == Stage::Settling && now >= nextProgress) {
        char text[96];
        if (s.balancing > 0) std::snprintf(text, sizeof text, "Finding the river's balance. %d min of flow so far.", s.balancing.load() / 60);
        else std::snprintf(text, sizeof text, "Estimating currents for erosion. %d%% complete.", s.warmed * 100 / Session::warmupSeconds);
        say(text);
        nextProgress = now + 15000;
    }
    if (stage == Stage::Unloading && now >= nextProgress) {
        const auto t = s.report();
        if (s.link.limited && !s.link.connected) say("Erosion paused. Waiting for the co-op connection to finish settling soil.");
        else if (t.columns > 0) {
            const double seconds = std::max(2., t.columns / s.columnsPerSecond() * s.stepMs / 1000 / stepSeconds);
            char text[220];
            // The final passes depend on blocked writes, not column throughput.
            if (seconds <= 5 || t.queued < .05)
                std::snprintf(text, sizeof text, "Erosion off. Checking final terrain changes. Stay on this site.");
            else
                std::snprintf(text, sizeof text, "Erosion off. Settling %.1f m3 of soil. About %.0f %s plus retries. Stay on this site.",
                              t.queued, seconds < 90 ? seconds : seconds / 60, seconds < 90 ? "seconds" : "minutes");
            say(text);
        }
        if (!nextProgress) api->Log(modId, "Water dropped %.1f m3. Estimated export at stop %.1f m3. Still suspended %.1f m3.",
                                   t.dropped, t.carried, t.water);
        nextProgress = now + 30000;
    }
    if (const auto notice = s.takeNotice(); !notice.empty()) api->Log(modId, "%s", notice.c_str());
    if (now < nextLog) return;
    nextLog = now + 30000;
    const auto t = s.report();
    if (stage == Stage::Running) performance(s, t);
    if (stage == Stage::Rebuilding)
        api->Log(modId, "Original ground: %d blocks done.", s.rebuilt.load());
    else if (s.solverOnly)
        api->Log(modId, "Solver only. Predicted changes %.2f m3, suspended %.2f m3. Physics %.1f ms per second, %d blocks, %d s skipped.",
                 t.pending, t.water, t.flowMs, t.active, t.late);
    else
        api->Log(modId,
                 "Cut %.1f m3, settled %.1f, in the water %.1f, left the map %.1f, back at the springs %.1f, held for them %.1f, "
                 "waiting %.1f. Physics %.1f ms per second, %d blocks, %d s skipped. Original rivers: %s%d min of flow. "
                 "Each step %.2f ms, longest %.2f.",
                 t.cut, t.fill, t.water, t.left + t.returned, t.returned, t.held, t.pending, t.flowMs, t.active, t.late,
                 s.riversCached ? "saved, " : s.riversDone ? "found, " : "searching, ", s.riverMinutes.load(),
                 s.tickMs / std::max(1, s.ticks), s.worst);
    reportDeposits(s.live());
    if (s.backend == -2) api->Log(modId, "GPU stopped. %s", s.deviceError.c_str());
#ifdef RAK_EROSION_GPU
    if (s.backend > 0 && (stage == Stage::Settling || stage == Stage::Running))
        api->Log(modId, "Solver: %s at %s. GPU budget %d%% (cap %d%%). Frames %.1f ms, baseline %.1f ms. "
                 "Last GPU flow %.1f ms including %.1f ms of pacing.",
                 solverName(s), s.live().native ? "25 cm" : "1 m", s.gpuPercent.load(), renderBudget.cap,
                 renderBudget.frameMs, renderBudget.baselineMs, t.gpuMs, t.gpuWaitMs);
    if (s.backend == 2 && t.gpu.slices) {
        const auto& g = t.gpu;
        api->Log(modId, "DirectCompute %d steps. GPU timestamps for %d/%d bursts. Setup %.1f ms, compute %.1f ms, longest %.1f ms.",
                 g.steps, g.valid, g.slices, g.upload, g.compute, g.longest);
        api->Log(modId, "DirectCompute %d flag readbacks, %.2f MB already resident, %.1f%% dry tiles skipped at batch ends.",
                 g.reads, double(g.reused) / 1e6, g.sampledTiles ? 100. * g.dryTiles / g.sampledTiles : 0.);
        api->Log(modId, "Wall time in ms. Prepare %.1f, pack %.1f, submit and wait %.1f, pacing %.1f, download %.1f, stress %.1f, turbulence %.1f.",
                 g.prepare, g.pack, g.wait, g.sleep, g.download, g.stress, g.turbulence);
    }
#endif
    if (auto& l = s.link; l.limited) {
        api->Log(modId, "Co-op: sent %.0f columns a second. Longest queue %d blocks. The game dropped %lld blocks so far.",
                 l.sent / std::max(1., s.ticks * s.stepMs / 1000), l.longest, l.lost);
        l.sent = l.longest = 0;
    }
    s.tickMs = s.worst = s.ticks = 0;
}

void tick(uintptr_t site) {
    int player = 0;
    const int multiplayer = api->Session(&player);
    const bool toggled = api->KeyPressed(modId, "erosion") != 0;
    const bool playable = site && sessionSite(site) && !Peek<uint8_t>(site + 0x163BA) &&
                          (multiplayer == 0 ? player == 0 : multiplayer == 1 && player >= 0);
    if (session && (!playable || site != session->site || player != session->player)) {
        on = false;
        stop("the site changed");
    }
    // The menu's own site comes between two visits, even when the game builds the next site at the same address.
    if (site != std::exchange(staying, site)) siteSteps = 0;
    if (!playable || !siteSteps || stayingPlayer != player) {
        visitSoil = {};
        renderBudget = {};
    }
    stayingPlayer = player;
    if (!playable) return;
    // `self test = 1` in mod_configs/rak_erosion.ini starts erosion 10 seconds into a solo site and checks the map rebuild.
    if (++siteSteps == 600 && !on && !multiplayer && prefs::flag(api, modId, "self test", false) &&
        !prefs::flag(api, modId, "solver only", false)) on = true;
    if (toggled) {
        on = !on;
        if (session && session->solverOnly) {
            stop("switched off");
            return say("Solver only off. No terrain changes.");
        }
        // Off while erosion runs: the water drops what it carries, and the mod writes it before it ends. On again before
        // then: erosion carries on.
        if (session && (session->stage == Stage::Running || session->unloading())) {
            const bool was = session->unloading();
            session->unload(!on);
            if (on && was && session->stage != Stage::Unloading) say("Erosion on.");
        } else if (!on) {
            stop("switched off");
            return say("Erosion off.");
        }
    }
    if (session && !multiplayer) session->link.limited = false;
    if (session && session->stage == Stage::Done) {
        if (session->link.limited && session->link.pending()) {
            progress(*session, Stage::Done);
            if (GetTickCount64() >= nextProgress) {
                say("Waiting for the game to send the last co-op terrain changes. Stay on this site.");
                nextProgress = GetTickCount64() + 30000;
            }
            return;
        }
        char age[48]{};
        if (session->lapse) std::snprintf(age, sizeof age, " The rivers aged %.1f days.", session->riverDays.load());
        stop("switched off");
        if (!on) {
            if (ended.pendingCuts + ended.pendingFills >= .05 || ended.water >= .05) {
                char text[220];
                if (ended.water >= .05)
                    std::snprintf(text, sizeof text, "Erosion off.%s %.2f m3 stayed in the water. %.2f m3 of terrain changes remain unwritten.",
                                  age, ended.water, ended.pendingCuts + ended.pendingFills);
                else
                    std::snprintf(text, sizeof text, "Erosion off. Finished.%s Skipped %.2f m3 of cuts and %.2f m3 of fills.",
                                  age, ended.pendingCuts, ended.pendingFills);
                return say(text);
            }
            char text[120];
            std::snprintf(text, sizeof text, "Erosion off. Finished settling soil.%s", age);
            return say(text);
        }
    }
    if (!session) {
        if (on) start(site, player, prefs::flag(api, modId, "solver only", false));
        return;
    }
    const auto now = GetTickCount64();
    if (now >= nextRead) readSettings(), nextRead = now + 500;
    if (session->backend == -1) {
        const bool solverOnly = session->solverOnly, lapse = session->lapse, fine = lapse && session->live().native;
        api->Log(modId, "%s unavailable. %s", lapse ? "Time lapse" : "GPU", session->deviceError.c_str());
        stop("GPU unavailable");
        if (!on) return say("Erosion off. The GPU stopped before the mod finished writing.");
        start(site, player, solverOnly, fine ? Solver::TimeLapse : lapse ? Solver::Fine : Solver::Coarse);
        if (session) say(fine ? "The time lapse can't run at 25 cm here. Erosion will use 1 m."
                         : lapse ? "The time lapse can't run on this GPU. Erosion will use another solver."
                               : "GPU unavailable. Erosion will use the CPU at 1 m.");
        return;
    }
    if (!session->step(stepSeconds)) {
        on = false;
        stop("the ground changed");
        return;
    }
    report();
}

template <class Work> void guarded(Work work) {
    Lock hold(lock);
    if (!ready) return;
    try {
        work();
    } catch (...) {
        ready = false;
        try { session.reset(); } catch (...) {}
        api->Log(modId, "Stopped after a callback failure.");
        api->Toast("Erosion stopped. Check modloader.log.");
    }
}
void Tick(uintptr_t site) {
    guarded([&] { tick(site); });
}

// Simulation ticks can run several times per frame. Measure only rendered frames on this site.
void onFrame(uintptr_t site) {
    guarded([&] {
        if (!site || site != staying || !siteSteps) return;
        using namespace std::chrono;
        const auto stage = session ? session->stage.load() : Stage::Done;
        const double now = duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
        if (session) session->recordFrame(now);
        const bool solving = session && session->backend > 0 && (stage == Stage::Settling || stage == Stage::Running);
        // Keep the pre-erosion baseline through the CPU-heavy map rebuild and final terrain writes.
        if (session && !solving && renderBudget.baselineMs > 0) return;
        // A time lapse changes so much ground that the game's own work slows the frames, whatever the solver does. Its player
        // asked for speed, so back off only under 30 fps.
        renderBudget.allowedMs = session && session->lapse ? 1000. / 30 : 0;
        renderBudget.frame(now, solving);
        if (solving) session->gpuPercent = renderBudget.percent;
    });
}

// The game's co-op step. It runs on the main thread once per simulation step while a session is open, and queues and
// sends the ground that changed.
constexpr uint32_t netStepCall = 0xC177FF, netStepRva = 0xC0D4E0;
using Net = uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
Net netStep{};
uintptr_t NetStep(uintptr_t net, uintptr_t site, uintptr_t c, uintptr_t d) {
    const auto result = netStep(net, site, c, d);
    guarded([&] {
        if (session && session->site == site) session->link.read(net);
    });
    return result;
}

// The game frees a play, joined, editor, or clip site through one of these calls. Erosion's builder threads read the
// site, so they end here first.
constexpr uint32_t frees[] = {0x97BED4, 0x981A8C, 0x9DA082, 0x9E1DC2, 0x9F6364, 0x9FA3F4};
constexpr uint32_t freeSiteRva = 0xFE2FC0;
using Free = uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
Free freeSite[std::size(frees)]{};

void leaving(uintptr_t site) {
    Lock hold(lock);
    if (session && session->site == site) {
        on = false;
        stop("left the site");
    }
    // Teardown also runs when erosion is off. The next site can reuse this address.
    if (site == staying) {
        visitSoil = {};
        renderBudget = {};
        siteSteps = 0;
    }
}
template <size_t I> uintptr_t Teardown(uintptr_t site, uintptr_t b, uintptr_t c, uintptr_t d) {
    leaving(site);
    return freeSite[I](site, b, c, d);
}
template <size_t... I> constexpr auto teardowns(std::index_sequence<I...>) { return std::array<Free, sizeof...(I)>{&Teardown<I>...}; }
constexpr auto teardown = teardowns(std::make_index_sequence<std::size(frees)>());

// The background threads must end before this copy of the code can be unloaded.
void detach() {
    Lock hold(lock);
    stop("updating");
    visitSoil = {};
    ready = false;
}

void install(const MLApi* a) {
    api = a;
    if (!a || a->version < 5 || !a->engine || !a->game || !a->game_id || std::strcmp(a->game_id, "8bc760ee0dcf") || !a->Session)
        return;
    const auto exe = uintptr_t(a->game);
    const auto bind = [&](auto& f, size_t rva) { f = reinterpret_cast<std::remove_reference_t<decltype(f)>>(exe + rva); };
    bind(engine.ground.resolve, 0x90B730);
    bind(engine.ground.get, 0x8F9FB0);
    bind(engine.ground.set, 0x9149C0);
    bind(engine.rebuild, 0xDFA600);
    static int (*acquire)(uintptr_t);
    static int (*release)(uintptr_t);
    bind(acquire, 0x19D2740);
    bind(release, 0x19D2A10);
    engine.lock = [](uintptr_t site) { return acquire(site + 0x24D68); };
    engine.unlock = [](uintptr_t site) { return release(site + 0x24D68); };
    const auto step = Peek<float>(exe + 0x1D29710);
    if (step > .001f && step < .1f) stepSeconds = step;
    for (size_t i = 0; i < std::size(frees); ++i)
        if (!a->HookCall(modId, frees[i], freeSiteRva, reinterpret_cast<void*>(teardown[i]), reinterpret_cast<void**>(&freeSite[i])))
            return a->Log(modId, "Inactive. The game's site teardown can't be hooked.");
    if (!a->HookCall(modId, netStepCall, netStepRva, reinterpret_cast<void*>(&NetStep), reinterpret_cast<void**>(&netStep)))
        return a->Log(modId, "Inactive. The game's co-op step can't be hooked.");
    ready = a->Subscribe(modId, ML_TICK, reinterpret_cast<void*>(&Tick)) &&
            a->Subscribe(modId, ML_FRAME, reinterpret_cast<void*>(&onFrame));
    a->Log(modId, ready ? "Ready. Press the erosion key to start." : "Inactive. The tick or frame event is unavailable.");
}
}  // namespace erosion

BOOL WINAPI DllMain(HINSTANCE, DWORD why, LPVOID) {
    if (why == DLL_PROCESS_ATTACH) erosion::install(MLBind());
    return TRUE;
}
