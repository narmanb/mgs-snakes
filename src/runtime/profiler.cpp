// Sampling profiler (R2_PROFILE=<seconds>): samples the instruction pointer of the guest's
// host thread (all guest threads are fibers on it) about once a millisecond and, every
// <seconds>, logs the hottest host functions - generated f_XXXXXXXX and runtime code alike -
// resolved from the PDB through DbgHelp.
//
// Always on, for the session log (main.cpp): every 30 s a "perf" line (frame rate, slow frames,
// draws, how busy the game thread was), and stall reports - when no frame is presented for
// 250 ms, a watchdog samples the game thread's call stack every 5 ms until frames come again
// (or every 10 s while they do not) and logs where it was.
#ifdef _WIN32
#include <windows.h>
#include <dbghelp.h>
#endif
#if defined(__linux__) && !defined(__ANDROID__)
#include <cerrno>
#include <csignal>
#include <cstring>
#include <cxxabi.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <pthread.h>
#include <ucontext.h>
#define R2_STALL_SAMPLES_SIGNAL 1  // (stall reports with the game thread's stack: see stallWatchdog)
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <SDL3/SDL_power.h>
#include <aurora/gfx.h>

#include "hw/gx_fifo.h"  // (padState)
#include "hw/musyx_dsp.h"
#include "runtime.h"
#ifdef __ANDROID__
#include "android_performance.h"
#include "android_profiler.h"
#include "gfx/gx_bridge.h"
#include "settings.h"
#endif

namespace rt {

namespace {
// The game's stage number for perf and stall lines (LevelByte in symbols.txt), 0 while not identified.
unsigned levelByte() {
    static const u32 a = gameSym("LevelByte");
    return a ? (peekGuest32(a & ~3u) >> (24 - 8 * (a & 3))) & 0xFF : 0;
}

#ifdef _WIN32
struct Sym {
    std::string name;
    u64 start = 0;
};

// DbgHelp is single-threaded: the profiler and the stall watchdog take this around lookups.
std::mutex s_symMu;

void symInit() {
    static std::once_flag once;
    std::call_once(once, [] {
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
        SymInitialize(GetCurrentProcess(), nullptr, TRUE);
    });
}

// Resolves an address to its function; caches whole functions by start address. s_symMu held.
const Sym& resolve(u64 rip) {
    static std::unordered_map<u64, Sym> byRip;
    auto it = byRip.find(rip);
    if (it != byRip.end()) return it->second;
    alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
    auto* si = reinterpret_cast<SYMBOL_INFO*>(buf);
    si->SizeOfStruct = sizeof(SYMBOL_INFO);
    si->MaxNameLen = 255;
    DWORD64 disp = 0;
    Sym s;
    if (SymFromAddr(GetCurrentProcess(), rip, &disp, si)) {
        s.name = si->Name;
        s.start = rip - disp;
    } else {
        // no symbols (a system or driver DLL): its module and offset
        char b[MAX_PATH + 32];
        HMODULE mod = nullptr;
        char path[MAX_PATH] = "";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCSTR>(rip), &mod) &&
            GetModuleFileNameA(mod, path, sizeof path)) {
            const char* base = strrchr(path, '\\');
            snprintf(b, sizeof b, "%s+%llx", base ? base + 1 : path, (unsigned long long)(rip - u64(mod)));
        } else {
            snprintf(b, sizeof b, "?%llx", (unsigned long long)rip);
        }
        s.name = b;
    }
    return byRip.emplace(rip, std::move(s)).first->second;
}

// Library leaf functions are attributed to their caller too (the return address on the stack
// at the sample), e.g. "memmove <- rt::aramDma".
bool isLeafHelper(const std::string& n) {
    return n == "memmove" || n == "memcpy" || n == "memset" || n == "memcmp" || n.rfind("XXH", 0) == 0 ||
           n.rfind("NtWait", 0) == 0 || n.rfind("ZwWait", 0) == 0 || n.rfind("WaitFor", 0) == 0 ||
           n.rfind("SleepConditionVariable", 0) == 0 || n.rfind("RtlSleepConditionVariable", 0) == 0 ||
           n.find("SRWLock") != std::string::npos || n.rfind("_NLG", 0) == 0 || n.rfind("std::_Atomic", 0) == 0 ||
           n == "strchr" || n == "RtlRaiseStatus" || n.rfind("NtAlert", 0) == 0 ||
           // system calls (device I/O, registry, files): who made them
           n.rfind("Nt", 0) == 0 || n.rfind("Zw", 0) == 0 || n == "DeviceIoControl";
}

std::unordered_map<u64, std::unordered_map<u64, u32>> s_callers;  // rip -> return address -> hits
struct Chain {
    u64 f[6];
};
std::unordered_map<u64, std::vector<Chain>> s_chains;  // rip -> caller chains (helpers only)

void report(const std::unordered_map<u64, u32>& hits, u64 total, int secs) {
    std::lock_guard lock(s_symMu);
    std::unordered_map<std::string, u32> byName;
    for (auto& [rip, n] : hits) {
        const std::string& name = resolve(rip).name;
        if (isLeafHelper(name)) {
            if (auto it = s_chains.find(rip); it != s_chains.end()) {
                for (const Chain& ch : it->second) {
                    std::string label = name;
                    int shown = 0;
                    for (u64 f : ch.f) {
                        if (!f) break;
                        const std::string& fn = resolve(f).name;
                        if (isLeafHelper(fn)) continue;
                        label += " <- " + fn;
                        if (++shown == 4) break;
                    }
                    byName[label]++;
                }
                continue;
            }
        }
        byName[name] += n;
    }
    s_callers.clear();
    s_chains.clear();
    // where the time goes, roughly: guest code, guest memory/FP helpers, graphics, waiting
    {
        u32 cat[6] = {};  // game, memory, graphics (bridge), wait, other, graphics (Aurora)
        for (auto& [name, n] : byName) {
            const auto has = [&name](const char* p) { return name.find(p) != std::string::npos; };
            int c = 4;
            if (name.rfind("NtWait", 0) == 0 || name.rfind("ZwWait", 0) == 0 || name.rfind("WaitFor", 0) == 0 || has("idleWait")) c = 3;
            else if (name.rfind("rt::f_", 0) == 0) c = 0;
            else if (has("aurora::") || has("dawn") || has("wgpu")) c = 5;
            else if (has("gfx::") || has("gxFifo") || has("rt::gx") || name.rfind("XXH", 0) == 0 || has("cmdLength") || has("cpRun"))
                c = 2;
            else if (name.rfind("rt::rd", 0) == 0 || name.rfind("rt::wr", 0) == 0 || name.rfind("rt::psq", 0) == 0 || has("noteAccess") ||
                     has("tlb") || has("Tlb") || has("vm"))
                c = 1;
            cat[c] += n;
        }
        const double t = double(total ? total : 1) / 100.0;
        logf("prof", "game code %.1f%%, memory/psq %.1f%%, graphics bridge %.1f%% + Aurora %.1f%%, waiting %.1f%%, other %.1f%%",
             cat[0] / t, cat[1] / t, cat[2] / t, cat[5] / t, cat[3] / t, cat[4] / t);
    }
    std::vector<std::pair<std::string, u32>> v(byName.begin(), byName.end());
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
    logf("prof", "--- %llu samples over %d s (top functions, self time) ---", (unsigned long long)total, secs);
    for (size_t i = 0; i < v.size() && i < 40; i++)
        logf("prof", "%5.1f%%  %s", 100.0 * v[i].second / double(total ? total : 1), v[i].first.c_str());
}

// Up to n return addresses from a stopped thread's context. A bad frame (code without unwind
// data, a stack that does not look like one) ends the walk instead of crashing.
__declspec(noinline) void unwind(const CONTEXT& start, u64* chain, int n) {
    CONTEXT uc = start;
    __try {
        for (int d = 0; d < n; d++) {
            DWORD64 imageBase = 0;
            PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(uc.Rip, &imageBase, nullptr);
            if (!fe) {  // leaf: the return address is on top of the stack
                uc.Rip = *reinterpret_cast<const DWORD64*>(uc.Rsp);
                uc.Rsp += 8;
            } else {
                void* handlerData = nullptr;
                DWORD64 establisher = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, uc.Rip, fe, &uc, &handlerData, &establisher, nullptr);
            }
            if (!uc.Rip) break;
            chain[d] = uc.Rip;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// The game thread's current function and up to n - 1 callers (nothing allocated while it is
// stopped: it may hold the heap's lock).
bool sampleStack(HANDLE thread, u64* chain, int n) {
    if (SuspendThread(thread) == DWORD(-1)) return false;
    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_CONTROL;
    const bool ok = GetThreadContext(thread, &ctx);
    if (ok) {
        chain[0] = ctx.Rip;
        unwind(ctx, chain + 1, n - 1);
    }
    ResumeThread(thread);
    return ok;
}

HANDLE gameThreadHandle() {
    static HANDLE h = [] {
        HANDLE t = nullptr;
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &t, 0, FALSE, DUPLICATE_SAME_ACCESS);
        return t;
    }();
    return h;
}

// --- stall reports ------------------------------------------------------------------------
std::atomic<u64> s_lastPresent{0};  // time base of the last presented frame (0: none yet)
constexpr int kStallDepth = 14;
struct StallSample {
    u64 f[kStallDepth];
};

void stallReport(const std::vector<StallSample>& samples, double ms, bool ongoing) {
    std::lock_guard lock(s_symMu);
    symInit();
    std::unordered_map<std::string, u32> byChain;
    for (const StallSample& s : samples) {
        std::string label;
        int shown = 0;
        for (int i = 0; i < kStallDepth && s.f[i]; i++) {
            const std::string& name = resolve(s.f[i]).name;
            if (i > 0 && isLeafHelper(name)) continue;
            if (!label.empty()) label += " <- ";
            label += name;
            if (++shown == 8) break;
        }
        byChain[label]++;
    }
    std::vector<std::pair<std::string, u32>> v(byChain.begin(), byChain.end());
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
    logf("stall", "%s %.0f ms without a new frame (level %u); the game thread in %zu samples:",
         ongoing ? "still waiting:" : "frames again after", ms, levelByte(), samples.size());
    for (size_t i = 0; i < v.size() && i < 4; i++)
        logf("stall", "  %3.0f%%  %s", 100.0 * v[i].second / double(samples.size()), v[i].first.c_str());
}

#else
std::atomic<u64> s_lastPresent{0};
#ifdef R2_STALL_SAMPLES_SIGNAL
// Linux (issue #61: stalls of 1-4 s that the log could not explain): the watchdog sends the game thread
// a signal; its handler records the interrupted function and its callers (backtrace: libgcc's unwinder,
// loaded at diagStart, so the handler allocates nothing) and the watchdog names them afterwards -
// dladdr: the program is linked -rdynamic, so its functions have names; elsewhere library + offset.
constexpr int kStallDepth = 14;
struct StallSample {
    u64 f[kStallDepth];
};
pthread_t s_gameThread{};
int s_sampleSig = 0;
StallSample s_sigSample{};
std::atomic<int> s_sigDone{0};

void sampleHandler(int, siginfo_t*, void* ucv) {
    const int saved = errno;
    void* frames[kStallDepth + 8];
    const int n = backtrace(frames, kStallDepth + 8);
    u64 pc = 0;
    const auto* uc = static_cast<const ucontext_t*>(ucv);
#if defined(__x86_64__)
    pc = u64(uc->uc_mcontext.gregs[REG_RIP]);
#elif defined(__aarch64__)
    pc = u64(uc->uc_mcontext.pc);
#endif
    StallSample smp{};
    int at = 0;
    if (pc) smp.f[at++] = pc;
    // the interrupted frame comes after the signal's own (this handler, the kernel's return path):
    // its callers follow it
    for (int i = 0; i < n; i++)
        if (u64(frames[i]) == pc) {
            for (int j = i + 1; j < n && at < kStallDepth; j++) smp.f[at++] = u64(frames[j]);
            break;
        }
    s_sigSample = smp;
    s_sigDone.store(1, std::memory_order_release);
    errno = saved;
}

bool sampleStack(StallSample& out) {
    s_sigDone.store(0, std::memory_order_relaxed);
    if (!s_sampleSig || pthread_kill(s_gameThread, s_sampleSig) != 0) return false;
    for (int i = 0; i < 100; i++) {  // (10 ms at most)
        if (s_sigDone.load(std::memory_order_acquire)) {
            out = s_sigSample;
            return true;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    return false;
}

const std::string& frameName(u64 a) {
    static std::unordered_map<u64, std::string> names;
    if (auto it = names.find(a); it != names.end()) return it->second;
    Dl_info di{};
    char b[512];
    if (!dladdr(reinterpret_cast<void*>(a), &di) || !di.dli_fname) {
        snprintf(b, sizeof b, "?%llx", (unsigned long long)a);
    } else if (di.dli_sname) {
        int status = 0;
        char* dm = abi::__cxa_demangle(di.dli_sname, nullptr, nullptr, &status);
        snprintf(b, sizeof b, "%s", status == 0 && dm ? dm : di.dli_sname);
        free(dm);
    } else {
        const char* lib = strrchr(di.dli_fname, '/');
        snprintf(b, sizeof b, "%s+%llx", lib ? lib + 1 : di.dli_fname, (unsigned long long)(a - u64(di.dli_fbase)));
    }
    return names.emplace(a, b).first->second;
}

void stallReport(const std::vector<StallSample>& samples, double ms, bool ongoing) {
    std::unordered_map<std::string, u32> byChain;
    for (const StallSample& smp : samples) {
        std::string label;
        int shown = 0;
        for (int i = 0; i < kStallDepth && smp.f[i]; i++) {
            const std::string& name = frameName(smp.f[i]);
            if (i > 0 && (name == "memcpy" || name == "memmove" || name == "memset")) continue;
            if (!label.empty()) label += " <- ";
            label += name;
            if (++shown == 8) break;
        }
        byChain[label]++;
    }
    std::vector<std::pair<std::string, u32>> v(byChain.begin(), byChain.end());
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
    logf("stall", "%s %.0f ms without a new frame (level %u); the game thread in %zu samples:",
         ongoing ? "still waiting:" : "frames again after", ms, levelByte(), samples.size());
    for (size_t i = 0; i < v.size() && i < 4; i++)
        logf("stall", "  %3.0f%%  %s", 100.0 * v[i].second / double(samples.size()), v[i].first.c_str());
}
#endif
#endif

// How long without a frame counts as a stall: 250 ms; R2_STALL_MS=<ms> (tests) for shorter hitches, sampled
// every millisecond then
int stallTestMs() {
    static const int ms = getenv("R2_STALL_MS") ? std::clamp(atoi(getenv("R2_STALL_MS")), 10, 1000) : 0;
    return ms;
}

#ifdef _WIN32
void stallWatchdog(HANDLE thread) {
    const u64 kStall = stallTestMs() ? kTbClock * u64(stallTestMs()) / 1000 : kTbClock / 4;  // 250 ms without a frame
    constexpr u64 kInterim = 10 * kTbClock;     // a longer one is reported every 10 s meanwhile
    for (;;) {
        Sleep(stallTestMs() ? 2 : 20);
        const u64 last = s_lastPresent.load(std::memory_order_relaxed);
        if (!last || tbNow() - last < kStall) continue;
        std::vector<StallSample> samples;
        u64 reported = last;
        while (s_lastPresent.load(std::memory_order_relaxed) == last) {
            StallSample s{};
            if (sampleStack(thread, s.f, kStallDepth)) samples.push_back(s);
            Sleep(stallTestMs() ? 1 : 5);
            const u64 now = tbNow();
            if (now - reported >= kInterim && s_lastPresent.load(std::memory_order_relaxed) == last) {
                stallReport(samples, double(now - last) * 1000.0 / double(kTbClock), true);
                samples.clear();
                reported = now;
            }
        }
        const u64 next = s_lastPresent.load(std::memory_order_relaxed);
        if (!next) {  // (the menu paused the game: diagPause stored 0 - no frame came, nothing to measure)
            logf("stall", "the game paused (the menu) after %.0f ms without a new frame", double(tbNow() - last) * 1000.0 / double(kTbClock));
            continue;
        }
        if (!samples.empty()) stallReport(samples, double(next - last) * 1000.0 / double(kTbClock), false);
    }
}
#else
void stallWatchdog() {
    const u64 kStall = stallTestMs() ? kTbClock * u64(stallTestMs()) / 1000 : kTbClock / 4;
    constexpr u64 kInterim = 10 * kTbClock;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(stallTestMs() ? 2 : 20));
        const u64 last = s_lastPresent.load(std::memory_order_relaxed);
        if (!last || tbNow() - last < kStall) continue;
        u64 reported = last;
#ifdef R2_STALL_SAMPLES_SIGNAL
        std::vector<StallSample> samples;
#endif
        while (s_lastPresent.load(std::memory_order_relaxed) == last) {
#ifdef R2_STALL_SAMPLES_SIGNAL
            StallSample smp{};
            if (sampleStack(smp)) samples.push_back(smp);
#endif
            std::this_thread::sleep_for(std::chrono::milliseconds(stallTestMs() ? 1 : 5));
            const u64 now = tbNow();
            if (now - reported >= kInterim && s_lastPresent.load(std::memory_order_relaxed) == last) {
#ifdef R2_STALL_SAMPLES_SIGNAL
                stallReport(samples, double(now - last) * 1000.0 / double(kTbClock), true);
                samples.clear();
#else
                logf("stall", "still waiting: %.0f ms without a new frame (level %u)", double(now - last) * 1000.0 / double(kTbClock),
                     levelByte());
#endif
                reported = now;
            }
        }
        const u64 next = s_lastPresent.load(std::memory_order_relaxed);
        if (!next) {  // (the menu paused the game: diagPause stored 0; before, next - last wrapped around)
            logf("stall", "the game paused (the menu) after %.0f ms without a new frame", double(tbNow() - last) * 1000.0 / double(kTbClock));
            continue;
        }
#ifdef R2_STALL_SAMPLES_SIGNAL
        if (!samples.empty()) {
            stallReport(samples, double(next - last) * 1000.0 / double(kTbClock), false);
            continue;
        }
#endif
        logf("stall", "frames again after %.0f ms without a new frame (level %u)", double(next - last) * 1000.0 / double(kTbClock),
             levelByte());
    }
}
#endif

// --- the 30-second perf line ---------------------------------------------------------------
struct PerfWindow {
    u64 start = 0, last = 0, frames = 0, slow = 0, longest = 0, draws = 0, idleAtStart = 0, present = 0;
    u64 auroraWaitAtStart = 0, presentsAtStart = 0, acquireAtStart = 0, presentAtStart = 0;
    u64 clockAt = 0, slowClockAt = 0;              // when the processor's clock was last measured
    double clockSum = 0, slowClock = 0;            // GHz: over the window's measurements, the lowest at a slow frame
    u32 clocks = 0;
#ifdef __ANDROID__
    static constexpr u64 kBinTicks = kTbClock / 2000;  // 0.5 ms; final bucket is open-ended
    std::array<unsigned, 501> histogram{};
    std::array<unsigned, 4> over{};
    u64 cpuStart = 0, cpuEnd = 0, idleAtLastFrame = 0, auroraWaitAtLastFrame = 0;
    // R2_ANDROID_PERF_VERBOSE: GX command processing and event polling at the start, and each
    // frame's game-thread CPU (0.5 ms bins; frames counted from the window's second one)
    u64 gxCmdAtStart = 0, pollAtStart = 0, gxRunsAtStart = 0, gxBytesAtStart = 0;
    std::array<unsigned, 101> cpuHistogram{};
    unsigned cpuFrames = 0, cpuOver = 0;
    gfx::PerfCounters gfxStart{};
    AuroraFrameTiming rendererStart{};

    void recordFrame(u64 interval) {
        ++histogram[std::min<u64>(interval / kBinTicks, histogram.size() - 1)];
        constexpr u64 limits[] = {kTbClock / 60, kTbClock / 40, kTbClock / 30, kTbClock / 20};
        for (size_t i = 0; i < over.size(); ++i) over[i] += interval > limits[i];
    }

    double percentile(unsigned p) const {
        const u64 rank = (frames * p + 99) / 100;
        u64 seen = 0;
        for (size_t i = 0; i + 1 < histogram.size(); ++i) {
            seen += histogram[i];
            if (seen >= rank) return (i + 0.5) * 0.5;
        }
        return 250.0;
    }
#endif
};
PerfWindow s_perf;
#ifdef __ANDROID__
bool s_menuPaused = false, s_appBackground = false;
#endif

// The clock the game thread's core runs at right now, in GHz: a chain of additions and exclusive ors, each
// needing the one before and taking one cycle, timed. Laptops on battery, power limits and Linux's governors
// run a core at half its speed or less, and no log said so (issues #45, #47, #54, #61: the game needing two or
// three times as long for the same frame). The best of three short runs (~0.1 ms in all): an interrupt in one
// of them does not count.
double coreGhz() {
    constexpr u32 kSteps = 48000;  // (96,000 cycles)
    static volatile u64 s_seed = 0x9E3779B97F4A7C15ull, s_sink = 0;
    double best = 0;
    for (int run = 0; run < 3; run++) {
        u64 x = s_seed;
        const u64 y = s_seed | 1;
        const u64 t0 = tbNow();
        for (u32 i = 0; i < kSteps; i++) {
            x = (x ^ i) + y;
#if defined(__clang__) || defined(__GNUC__)
            asm volatile("" : "+r"(x));  // (one step at a time: the loop is not rewritten)
#endif
        }
        const u64 tb = tbNow() - t0;
        s_sink = x;
        if (tb) best = std::max(best, 2.0 * kSteps * double(kTbClock) / double(tb) / 1e9);
    }
    return best;
}

// Every 5 s, and at slow frames (twice a second at most): what the core did when a frame came late
void clockTick(PerfWindow& w, u64 now, bool slowFrame) {
    if (now - w.clockAt >= 5 * kTbClock) {
        w.clockAt = now;
        w.clockSum += coreGhz();
        w.clocks++;
    } else if (slowFrame && now - w.slowClockAt >= kTbClock / 2) {
        w.slowClockAt = now;
        const double ghz = coreGhz();
        if (w.slowClock == 0 || ghz < w.slowClock) w.slowClock = ghz;
    }
}

std::string clockText(const PerfWindow& w) {
    if (!w.clocks) return {};
    char b[96];
    snprintf(b, sizeof b, ", its core at %.1f GHz", w.clockSum / w.clocks);
    std::string s = b;
    if (w.slowClock > 0) {
        snprintf(b, sizeof b, " (%.1f at the slowest after a slow frame)", w.slowClock);
        s += b;
    }
    int percent = -1;
    SDL_PowerState power = SDL_POWERSTATE_UNKNOWN;
    // (Android: a Java call; this runs on a guest fiber, whose stack ART takes for an overflow)
    onHostStack([&] { power = SDL_GetPowerInfo(nullptr, &percent); });
    if (power == SDL_POWERSTATE_ON_BATTERY) {
        snprintf(b, sizeof b, ", on battery (%d%%)", percent);
        s += b;
    }
    return s;
}

void perfWindowStart(PerfWindow& w, u64 now) {
    w = PerfWindow{};
    w.start = w.last = now;
    w.idleAtStart = g_idleTb;
    w.auroraWaitAtStart = g_auroraWaitTb;
    aurora_get_present_timing(&w.presentsAtStart, &w.acquireAtStart, &w.presentAtStart);
#ifdef __ANDROID__
    w.cpuStart = w.cpuEnd = androidperf::threadCpuNs();
    if (g_gxCmdStart) g_gxCmdStart = now;  // (in GX processing now: only what follows is this window's)
    w.gxCmdAtStart = g_gxCmdTb;
    w.pollAtStart = g_pollTb;
    w.gxRunsAtStart = g_gxRuns;
    w.gxBytesAtStart = gxStats().bytes;
    w.idleAtLastFrame = g_idleTb;
    w.auroraWaitAtLastFrame = g_auroraWaitTb;
    w.gfxStart = gfx::perfCounters();
    w.rendererStart = aurora_get_frame_timing();
    androidperf::resetSamples();
#endif
}

const char* presentModeName(u32 mode) {  // (WGPUPresentMode)
    switch (mode) {
    case 1: return "Fifo";
    case 2: return "FifoRelaxed";
    case 3: return "Immediate";
    case 4: return "Mailbox";
    default: return "?";
    }
}

}  // namespace

u64 g_idleTb = 0;  // events.cpp idleWait: time the game thread spent waiting for the next event
u64 g_auroraWaitTb = 0;
#ifdef __ANDROID__
bool g_splitTiming = false;
u64 g_gxCmdTb = 0, g_pollTb = 0, g_gxCmdStart = 0, g_gxRuns = 0;
#endif

#ifdef _WIN32
// R2_READ_TRAP=<guest address>,<seconds> (debugging): from that many seconds on, the host page holding
// the address is made unreadable; the first access logs the call stack that made it (and the page is
// readable again). Finds the code that reads some data, e.g. the game's text drawing.
namespace {
u8* s_trapPage = nullptr;
DWORD s_trapOld = 0;
LONG CALLBACK readTrapHandler(EXCEPTION_POINTERS* e) {
    const EXCEPTION_RECORD* r = e->ExceptionRecord;
    if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || !s_trapPage || r->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    const auto* a = reinterpret_cast<const u8*>(r->ExceptionInformation[1]);
    if (a < s_trapPage || a >= s_trapPage + 4096) return EXCEPTION_CONTINUE_SEARCH;
    DWORD old = 0;
    VirtualProtect(s_trapPage, 4096, s_trapOld, &old);
    u64 chain[12] = {};
    chain[0] = e->ContextRecord->Rip;
    unwind(*e->ContextRecord, chain + 1, 11);
    std::lock_guard lock(s_symMu);
    symInit();
    std::string line;
    for (u64 f : chain)
        if (f) line += (line.empty() ? "" : " <- ") + resolve(f).name;
    logf("trap", "read of the trapped page at +%llX: %s", (unsigned long long)(a - s_trapPage), line.c_str());
    s_trapPage = nullptr;
    return EXCEPTION_CONTINUE_EXECUTION;
}
}  // namespace

void readTrapTick() {
    static const char* spec = getenv("R2_READ_TRAP");
    static bool armed = false;
    if (!spec || armed) return;
    char* end = nullptr;
    const u32 addr = u32(strtoul(spec, &end, 16));
    const double at = *end == ',' ? atof(end + 1) : 0.0;
    static const u64 t0 = tbNow();
    if (double(tbNow() - t0) / double(kTbClock) < at) return;
    armed = true;
    u8* host = physPtr(addr & 0x1FFFFFFF, 1);
    if (!host) return;
    AddVectoredExceptionHandler(1, readTrapHandler);
    s_trapPage = reinterpret_cast<u8*>(uintptr_t(host) & ~uintptr_t(4095));
    VirtualProtect(s_trapPage, 4096, PAGE_NOACCESS, &s_trapOld);
    logf("trap", "page of %08X unreadable now", addr);
}
#else
void readTrapTick() {}
#endif

void diagStart() {
#ifdef __ANDROID__
    androidperf::init();
#endif
#ifdef _WIN32
    std::thread(stallWatchdog, gameThreadHandle()).detach();
#else
#ifdef R2_STALL_SAMPLES_SIGNAL
    // (called on the game thread) the stall samples' signal: one of the real-time ones, not used elsewhere
    {
        void* warm[4];
        backtrace(warm, 4);  // (loads libgcc's unwinder now: the signal handler must not)
        s_gameThread = pthread_self();
        struct sigaction sa{};
        sa.sa_sigaction = sampleHandler;
        sa.sa_flags = SA_SIGINFO | SA_RESTART;
        sigemptyset(&sa.sa_mask);
        const int sig = SIGRTMIN + 7;
        if (sig <= SIGRTMAX && sigaction(sig, &sa, nullptr) == 0) s_sampleSig = sig;
    }
#endif
    std::thread(stallWatchdog).detach();
#endif
}

void perfLog(const PerfWindow& w, u64 now, const char* note);

static void updateDiagPause(bool paused) {
#ifdef __ANDROID__
    androidprof::setPaused(paused);
#endif
    if (paused) {
        // the window so far, up to its last frame (a window restarts when the game goes on: before,
        // the seconds before the pause were never logged - issue #47's log lost 30 s of play to F1)
#ifdef __ANDROID__
        const u64 minWindow = std::min(5, androidperf::windowSeconds()) * kTbClock;
#else
        const u64 minWindow = 5 * kTbClock;
#endif
        if (s_perf.start && s_perf.frames && s_perf.last - s_perf.start >= minWindow) perfLog(s_perf, s_perf.last, " (to the pause)");
#ifdef __ANDROID__
        androidperf::pauseHints();
#endif
        s_perf.start = 0;
        s_lastPresent.store(0, std::memory_order_relaxed);  // (the watchdog waits for the next frame)
    } else {
        const u64 now = tbNow();
        s_lastPresent.store(now, std::memory_order_relaxed);
        perfWindowStart(s_perf, now);
    }
}

void diagPause(bool paused) {
#ifdef __ANDROID__
    s_menuPaused = paused;
    if (s_appBackground) return;
#endif
    updateDiagPause(paused);
}

#ifdef __ANDROID__
void diagAppBackground(bool background) {
    if (s_appBackground == background) return;
    s_appBackground = background;
    if (!s_menuPaused) updateDiagPause(background);
}
#endif

// R2_STALL_TEST=<seconds> (tests): the game thread stops for 1.5 s once, that long after its first
// frame, here - a stall report should name this function
__attribute__((noinline)) void stallTestPause() {
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
}

// R2_FRAME_TIMES=<file> (tests): a line per presented frame, buffered - seconds, the time since the last one, the game
// thread's work in it (not idle: what must fit in a retrace), its waits on the renderer and the end of the
// frame, draws, whether a trigger was held (an item / weapon key), the shaders waiting to compile and compiled so far,
// and the core's clock in GHz (measured every frame: ~0.1 ms more)
void frameTimes(u64 now, u32 draws, u64 presentTb) {
    static FILE* const f = getenv("R2_FRAME_TIMES") ? fopen(getenv("R2_FRAME_TIMES"), "w") : nullptr;
    if (!f) return;
    static u64 first = now, last = now, idle = g_idleTb, aurora = g_auroraWaitTb;
    const auto ms = [](u64 tb) { return double(tb) * 1000.0 / double(kTbClock); };
    const AuroraStats* st = aurora_get_stats();
    fprintf(f, "%.4f %.2f %.2f %.2f %.2f %u %d %u %u %.2f\n", double(now - first) / double(kTbClock), ms(now - last),
            ms(now - last - std::min(now - last, g_idleTb - idle)), ms(g_auroraWaitTb - aurora), ms(presentTb), draws,
            int(padState(0).triggerL > 30) - int(padState(0).triggerR > 30), st ? st->queuedPipelines : 0,
            st ? st->createdPipelines : 0, coreGhz());
    last = now, idle = g_idleTb, aurora = g_auroraWaitTb;
    static int n = 0;
    if (++n % 300 == 0) fflush(f);
}

void diagFramePresented(u32 draws, u64 presentTb) {
#ifdef __ANDROID__
    if (s_appBackground) return;
    if (!s_menuPaused) androidprof::setPaused(false);  // (the profiler samples from the first frame of play)
#endif
    const u64 now = tbNow();
    frameTimes(now, draws, presentTb);
    s_lastPresent.store(now, std::memory_order_relaxed);
    static const double stallTestAt = getenv("R2_STALL_TEST") ? atof(getenv("R2_STALL_TEST")) : 0.0;
    static u64 firstTb = 0;
    if (!firstTb) firstTb = now;
    if (stallTestAt > 0 && double(now - firstTb) >= stallTestAt * double(kTbClock)) {
        static bool done = false;
        if (!done) {
            done = true;
            logf("stall", "test: the game thread stops for 1.5 s (R2_STALL_TEST)");
            stallTestPause();
        }
    }
    PerfWindow& w = s_perf;
    if (!w.start) {
        perfWindowStart(w, now);
        return;
    }
    const u64 interval = now - w.last, period = u64(double(kTbClock) / viRate());
    w.last = now;
    w.frames++;
    const bool slowFrame = interval > period + period / 2;
    if (slowFrame) w.slow++;
    w.longest = std::max(w.longest, interval);
    w.draws += draws;
    w.present += presentTb;
    clockTick(w, now, slowFrame);
#ifdef __ANDROID__
    w.recordFrame(interval);
    const u64 cpuPrev = w.cpuEnd;
    w.cpuEnd = androidperf::threadCpuNs();
    if (g_splitTiming && w.cpuEnd >= cpuPrev) {
        const u64 ns = w.cpuEnd - cpuPrev;
        ++w.cpuHistogram[std::min<u64>(ns / 500000, w.cpuHistogram.size() - 1)];
        ++w.cpuFrames;
        w.cpuOver += ns > 16666667;
    }
    androidperf::sampleFrame();
    // Use elapsed gameplay work, including scheduler delays. Discount measured guest event
    // waits and bridge synchronization. Long discontinuities are still counted in the log.
    const u64 waits = (g_idleTb - w.idleAtLastFrame) + (g_auroraWaitTb - w.auroraWaitAtLastFrame);
    w.idleAtLastFrame = g_idleTb;
    w.auroraWaitAtLastFrame = g_auroraWaitTb;
    if (interval > waits && interval < kTbClock / 4) {
        const auto ns = [](u64 ticks) { return int64_t(double(ticks) * 1e9 / double(kTbClock)); };
        androidperf::reportWork(ns(interval - waits), ns(period));
    }
    const u64 windowTicks = androidperf::windowSeconds() * kTbClock;
#else
    const u64 windowTicks = 30 * kTbClock;
#endif
    if (now - w.start < windowTicks) return;
    perfLog(w, now, "");
    perfWindowStart(w, now);
}

// The perf line for window w ending at now (for a pause: its last frame); note: what ended it early
void perfLog(const PerfWindow& w, u64 now, const char* note) {
    const double secs = double(now - w.start) / double(kTbClock);
    const double busy = 100.0 * (1.0 - double(g_idleTb - w.idleAtStart) / double(now - w.start));
    const double frames = double(std::max<u64>(w.frames, 1));
    // The game thread waiting for the renderer (the GPU work it sent, a free frame slot), and the
    // renderer waiting for the display (a swap chain image, Present: V-Sync, or a driver forcing it)
    u64 presents = 0, acquire = 0, present = 0;
    aurora_get_present_timing(&presents, &acquire, &present);
    const u64 shown = presents - w.presentsAtStart;
    const double acquireMs = shown ? double(acquire - w.acquireAtStart) / 1e6 / double(shown) : 0.0;
    const double presentMs = shown ? double(present - w.presentAtStart) / 1e6 / double(shown) : 0.0;
    logf("perf", "%.0f s%s: %.1f fps at %.0f Hz, %llu frames over %.1f ms, longest %.0f ms, %llu draws/frame, game thread "
                 "busy %.0f%%%s (presenting %.1f ms/frame, waiting for the renderer %.1f ms/frame), renderer waiting for "
                 "the display %.1f ms/present (%s), level %u, %s",
         secs, note, double(w.frames) / secs, viRate(), (unsigned long long)w.slow, 1500.0 / viRate(),
         double(w.longest) * 1000.0 / double(kTbClock), (unsigned long long)(w.draws / std::max<u64>(w.frames, 1)),
         std::clamp(busy, 0.0, 100.0), clockText(w).c_str(), double(w.present) * 1000.0 / double(kTbClock) / frames,
         double(g_auroraWaitTb - w.auroraWaitAtStart) * 1000.0 / double(kTbClock) / frames, acquireMs + presentMs,
         presentModeName(aurora_get_present_mode()), levelByte(), audio::perfText().c_str());
#ifdef __ANDROID__
    const double cpuMs = w.cpuStart && w.cpuEnd >= w.cpuStart ? double(w.cpuEnd - w.cpuStart) / 1e6 / frames : -1.0;
    androidperf::logWindow(cpuMs, unsigned(w.frames));
    logf("rp5", "new frame ms p50/p90/p95/p99/max %.1f/%.1f/%.1f/%.1f/%.1f, over 16.67/25/33.33/50 ms %u/%u/%u/%u, "
                 "surface acquire/present %.2f/%.2f ms per present (%llu presents)",
         w.percentile(50), w.percentile(90), w.percentile(95), w.percentile(99),
         double(w.longest) * 1000.0 / double(kTbClock), w.over[0], w.over[1], w.over[2], w.over[3],
         acquireMs, presentMs, (unsigned long long)shown);
    const auto renderer = aurora_get_frame_timing();
    const auto& start = w.rendererStart;
    const u64 submits = renderer.submissions - start.submissions;
    logf("rp5", "Aurora frame slot/staging/end GX drain %.2f/%.2f/%.2f ms/frame, scene queue submit %.2f ms/submit (%llu submits)",
         double(renderer.frameSlotNs - start.frameSlotNs) / 1e6 / frames,
         double(renderer.stagingNs - start.stagingNs) / 1e6 / frames,
         double(renderer.endDrainNs - start.endDrainNs) / 1e6 / frames,
         submits ? double(renderer.submitNs - start.submitNs) / 1e6 / double(submits) : 0.0,
         (unsigned long long)submits);
    gfx::logPerfWindow(w.gfxStart, frames);
    if (g_splitTiming && cpuMs >= 0) {
        // The game thread's CPU split (all ms/frame). GX command processing is wall time in the
        // outermost cpRun: the bridge translating the game's commands, plus what it calls -
        // presenting, the renderer waits counted above and event polling. Renderer waits are
        // blocked time, not CPU, so CPU in GX processing ~ its wall time minus them; the rest of
        // the CPU is outside it: the guest's own code, its HLE (audio, timers), input.
        const auto ms = [&](u64 ticks) { return double(ticks) * 1000.0 / double(kTbClock) / frames; };
        const double gx = ms(g_gxCmdTb - w.gxCmdAtStart), waits = ms(g_auroraWaitTb - w.auroraWaitAtStart);
        const double presenting = ms(w.present), polling = ms(g_pollTb - w.pollAtStart);
        const double gxCpu = std::max(0.0, gx - waits);
        const double translate = std::max(0.0, gx - waits - presenting - polling);
        const auto cpuPct = [&](unsigned p) {
            const unsigned rank = (w.cpuFrames * p + 99) / 100;
            unsigned seen = 0;
            for (size_t i = 0; i + 1 < w.cpuHistogram.size(); ++i)
                if ((seen += w.cpuHistogram[i]) >= rank) return (double(i) + 0.5) * 0.5;
            return 50.0;
        };
        logf("rp5", "game thread split: CPU %.2f = in GX command processing ~%.2f + outside it (guest code, HLE) ~%.2f ms/frame; "
                     "GX processing %.2f wall = translation ~%.2f + presenting %.2f + event polling %.2f + renderer waits %.2f; "
                     "%.0f GX runs and %.0f KB of commands per frame",
             cpuMs, gxCpu, std::max(0.0, cpuMs - gxCpu), gx, translate, presenting, polling, waits,
             double(g_gxRuns - w.gxRunsAtStart) / frames, double(gxStats().bytes - w.gxBytesAtStart) / 1024.0 / frames);
        logf("rp5", "game thread CPU per frame p50/p90/p99 %.1f/%.1f/%.1f ms, over 16.67 ms %u of %u frames",
             cpuPct(50), cpuPct(90), cpuPct(99), w.cpuOver, w.cpuFrames);
    }
#endif
}

void profilerStart() {
#ifdef __ANDROID__
    androidprof::start();
#endif
    const char* env = getenv("R2_PROFILE");
    if (!env || !*env) return;
#ifndef _WIN32
    logf("prof", "R2_PROFILE: the sampling profiler is Windows-only");
    return;
#else
    const int secs = atoi(env) > 0 ? atoi(env) : 5;
    HANDLE target = gameThreadHandle();
    std::thread([target, secs] {
        {
            std::lock_guard lock(s_symMu);
            symInit();
        }
        std::unordered_map<u64, u32> hits;
        u64 total = 0;
        ULONGLONG next = GetTickCount64() + ULONGLONG(secs) * 1000;
        for (;;) {
            Sleep(1);
            // Caller chain while the thread is stopped: RtlVirtualUnwind needs no allocation.
            u64 chain[7] = {};
            const bool ok = sampleStack(target, chain, 7);
            if (ok) {  // resolve only after resuming (sampleStack did): symbol lookup allocates
                hits[chain[0]]++;
                // the first caller outside the helper (memmove's own frames are skipped in report)
                s_callers[chain[0]][chain[1]]++;
                s_chains[chain[0]].push_back({chain[1], chain[2], chain[3], chain[4], chain[5], chain[6]});
                total++;
            }
            if (GetTickCount64() >= next) {
                report(hits, total, secs);
                hits.clear();
                total = 0;
                next += ULONGLONG(secs) * 1000;
            }
        }
    }).detach();
    logf("prof", "sampling every 1 ms, report every %d s", secs);
#endif
}

}  // namespace rt
