// The process's end: named steps with their times and limits.
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "producer_common.h"

namespace hvp {
namespace {

using Clock = std::chrono::steady_clock;

struct ShutdownState {
    std::mutex m;
    std::condition_variable changed;
    ShutdownLimits limits;
    bool begun = false, watched = false, failed = false;  // failed: a step threw
    Clock::time_point request, since;  // the start of the shutdown and of the present step
    std::string step;
    uint32_t limitMs = 0;  // of the present step; 0: none
};

// Never destroyed: the limits' thread may read it while the process exits.
ShutdownState& State()
{
    static ShutdownState& s = *new ShutdownState;
    return s;
}

double MsSince(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

double MsSinceRequest()
{
    ShutdownState& s = State();
    std::lock_guard<std::mutex> lk(s.m);
    return s.begun ? MsSince(s.request) : 0;
}

// Ends the process once a step takes longer than its limit.
void EndAtLimit()
{
    ShutdownState& s = State();
    std::unique_lock<std::mutex> lk(s.m);
    const auto end = [&s] { return s.since + std::chrono::milliseconds(s.limitMs); };
    while (!s.limitMs || Clock::now() < end()) {
        if (s.limitMs) s.changed.wait_until(lk, end());
        else s.changed.wait(lk);
    }
    const std::string step = s.step;
    const uint32_t limitMs = s.limitMs;
    lk.unlock();
    // The output may be a pipe that nobody reads any more: the line gets one second.
    auto written = std::make_shared<std::promise<void>>();
    std::future<void> done = written->get_future();
    std::thread([limitMs, step, written] {
        std::fprintf(stderr, "[shutdown] still at \"%s\" after %u ms: the process ends itself\n", step.c_str(), limitMs);
        std::fflush(stderr);
        written->set_value();
    }).detach();
    done.wait_for(std::chrono::seconds(1));
    detail::ExitNow(kExitShutdownLimit);
}

// The caller holds the lock.
void Enter(ShutdownState& s, const char* step, uint32_t limitMs)
{
    s.step = step;
    s.since = Clock::now();
    s.limitMs = limitMs;
    if (limitMs && !s.watched) {
        s.watched = true;
        std::thread(EndAtLimit).detach();
    }
    s.changed.notify_all();
}

}  // namespace

void detail::LimitConnect(uint32_t limitMs)
{
    ShutdownState& s = State();
    std::lock_guard<std::mutex> lk(s.m);
    // The request can come before the caller has the surface.
    if (!s.begun) Enter(s, "connect to the main process", limitMs);
}

void BeginShutdown(const ShutdownLimits& limits)
{
    ShutdownState& s = State();
    std::lock_guard<std::mutex> lk(s.m);
    if (s.begun) return;
    s.begun = true;
    s.request = Clock::now();
    s.limits = limits;
    Enter(s, "finish the work in progress", limits.answerMs);
}

void ShutdownStep(const char* name, const std::function<void()>& run, uint32_t ShutdownLimits::*limit)
{
    {
        ShutdownState& s = State();
        std::lock_guard<std::mutex> lk(s.m);
        Enter(s, name, s.limits.*limit);
    }
    const Clock::time_point t = Clock::now();
    std::string failed;
    try { run(); }
    catch (std::exception const& e) { failed = std::string(", failed: ") + e.what(); }
    catch (...) { failed = ", failed"; }
    if (!failed.empty()) {
        ShutdownState& s = State();
        std::lock_guard<std::mutex> lk(s.m);
        s.failed = true;
    }
    std::fprintf(stderr, "[shutdown] %s: %.0f ms%s, %.0f ms after the request\n", name, MsSince(t), failed.c_str(), MsSinceRequest());
    std::fflush(stderr);
}

void EndProcess(int code)
{
    {
        ShutdownState& s = State();
        std::lock_guard<std::mutex> lk(s.m);
        Enter(s, "exit", s.limits.exitMs);
        if (s.failed && (code == kExitQuit || code == kExitConnectionLost)) code = kExitDeviceLost;
    }
    std::fprintf(stderr, "[shutdown] exit with code %d, %.0f ms after the request\n", code, MsSinceRequest());
    std::fflush(nullptr);
#ifdef _WIN32
    // Not ExitProcess: it ends the limit's thread first, and a graphics driver's DLL detach can hang.
    detail::ExitNow(code);
#else
    std::exit(code);
#endif
}

}  // namespace hvp
