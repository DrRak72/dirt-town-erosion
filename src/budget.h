// The render callback owns the frame history. Only the requested duty cycle crosses to the worker.
#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>

namespace erosion {
struct FrameBudget {
    static constexpr int minimum = 10, initial = 40, defaultCap = 60;
    int cap = defaultCap, percent = initial;
    double baselineMs{}, frameMs{};
    double allowedMs{};  // Frames can always take this long before the share drops.
    double previous{}, elapsed{};
    int frames{};
    bool active{};

    void limit(int value) {
        cap = std::clamp(value, minimum, 100);
        percent = std::min(percent, cap);
    }

    void frame(double nowMs, bool solving) {
        const double dt = nowMs - previous;
        previous = nowMs;
        // Don't learn from menus, a long pause or the transition into a solve.
        if (active != solving || dt <= 0 || dt > 400) {
            active = solving;
            frames = 0;
            elapsed = 0;
            if (!active) percent = std::min(initial, cap);
            return;
        }
        elapsed += dt;
        ++frames;
        if (elapsed < 500) return;
        frameMs = elapsed / frames;
        elapsed = 0;
        frames = 0;
        if (!active) {
            baselineMs = baselineMs ? .75 * baselineMs + .25 * frameMs : frameMs;
            percent = std::min(initial, cap);
            return;
        }
        // Aim for the game's own cadence. Use 30 fps if erosion started immediately.
        const double target = std::max(allowedMs, baselineMs ? baselineMs : 1000. / 30);
        if (frameMs > target * 1.15) percent = std::max(minimum, percent * 3 / 4);
        else if (frameMs < target * 1.07) percent = std::min(cap, percent + 3);
    }
};

struct GpuPacing {
    const std::atomic<int>& percent;
    const std::atomic<bool>& stop;
    const std::atomic<bool>& unloading;
    double stepMs{}, debtMs{};

    // Aim for short synchronized bursts. One physical substep is indivisible.
    int burst(int remaining) const {
        const int steps = stepMs > 0 ? int(std::min(8., 4. / stepMs)) : 1;
        return std::clamp(steps, 1, remaining);
    }

    // DirectCompute can submit several bursts before one readback. Only
    // the final measurement settles the batch's timer overshoot.
    double batchDelay(double workMs, double elapsedMs, bool final) {
        const int limit = percent;
        if (limit == 100 || stop || unloading) {
            debtMs = 0;
            return 0;
        }
        const double due = debtMs + workMs * 100. / limit - elapsedMs;
        if (due >= 1) return std::min(5., due);
        if (final) debtMs = std::max(-16., due);
        return 0;
    }

    double pause(double workMs, int steps) {
        using namespace std::chrono;
        const double sample = workMs / steps;
        stepMs = std::max(sample, .8 * stepMs + .2 * sample);
        // Carry fractional waits and timer overshoot between bursts. Never spin or sleep on the render thread.
        const auto start = steady_clock::now();
        double waited = 0;
        while (!stop && !unloading) {
            const double due = debtMs + workMs * (100. / percent.load() - 1.) - waited;
            if (due < 1) {
                debtMs = std::max(-16., due);
                return waited;
            }
            std::this_thread::sleep_for(milliseconds(int(std::min(due, 8.))));
            waited = duration<double, std::milli>(steady_clock::now() - start).count();
        }
        debtMs = 0;
        return waited;
    }
};
}  // namespace erosion
