// Android sampling profiler (R2_ANDROID_PROFILE=1, or with R2_ANDROID_PERF_VERBOSE): where the
// game thread's time goes, by function, in the session log.
//
// A sampler thread signals the game thread about once a millisecond while the game is in play
// (not in the menu or the background). The handler records the interrupted pc, the link
// register and the return addresses of up to six frames found through the frame pointers
// (x29: the Android AArch64 code keeps them), only within the game thread's own stack and the
// guest fibers' stacks; it allocates nothing and takes no lock. The sampler thread names them
// with dladdr - the library is linked -rdynamic, so the recompiled f_XXXXXXXX and the runtime
// have names - and logs, when the game pauses and every 20 s of play:
//   * a breakdown: game code, guest memory helpers, graphics bridge, Aurora and the driver,
//     audio, the C library and system calls, other;
//   * the top functions by self time (library helpers such as memcpy with their first two callers);
//   * the top functions by inclusive time (anywhere in the sampled frames).
// Addresses outside named functions are logged as library+offset, for the unstripped libmain.so.
#include "android_profiler.h"

#include <cxxabi.h>
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "runtime.h"
#include "savestate.h"

namespace rt::androidprof {
namespace {

constexpr int kDepth = 8;  // pc, lr, then up to 6 frame records
struct Sample {
    uint64_t f[kDepth];
};
constexpr uint32_t kRing = 1u << 14;  // 16 s at 1 kHz before the reader must have caught up
Sample s_ring[kRing];
std::atomic<uint32_t> s_head{0}, s_tail{0};

pid_t s_tid = 0;
int s_sig = 0;
std::atomic<bool> s_paused{true};
volatile uintptr_t s_lo[2] = {}, s_hi[2] = {};  // the game thread's stack, the fiber stacks

bool onStack(uint64_t a) {
    for (int i = 0; i < 2; i++)
        if (a >= s_lo[i] && a + 16 <= s_hi[i]) return true;
    return false;
}

void handler(int, siginfo_t*, void* ucv) {
    const int savedErrno = errno;
    const uint32_t h = s_head.load(std::memory_order_relaxed);
    if (h - s_tail.load(std::memory_order_acquire) < kRing) {
        const auto* uc = static_cast<const ucontext_t*>(ucv);
        Sample& s = s_ring[h & (kRing - 1)];
        int n = 0;
        s.f[n++] = uc->uc_mcontext.pc;
        s.f[n++] = uc->uc_mcontext.regs[30];  // lr: the caller of a leaf (repeats the first record's otherwise)
        uint64_t fp = uc->uc_mcontext.regs[29];
        while (n < kDepth && (fp & 15) == 0 && onStack(fp)) {
            const uint64_t* rec = reinterpret_cast<const uint64_t*>(fp);
            const uint64_t next = rec[0], ret = rec[1];
            if (!ret) break;
            s.f[n++] = ret;
            if (next <= fp) break;  // callers' frames are higher up (a switch to another stack ends it)
            fp = next;
        }
        while (n < kDepth) s.f[n++] = 0;
        s_head.store(h + 1, std::memory_order_release);
    }
    errno = savedErrno;
}

// --- names ---------------------------------------------------------------------------------
struct Fn {
    std::string name;
    std::string lib;
};
std::unordered_map<uint64_t, uint64_t> s_pcToFn;  // pc -> function start (or the pc, unnamed)
std::unordered_map<uint64_t, Fn> s_fns;

uint64_t fnOf(uint64_t pc) {
    if (auto it = s_pcToFn.find(pc); it != s_pcToFn.end()) return it->second;
    Dl_info di{};
    uint64_t key = pc;
    Fn fn;
    if (dladdr(reinterpret_cast<void*>(pc), &di) && di.dli_fname) {
        const char* slash = strrchr(di.dli_fname, '/');
        fn.lib = slash ? slash + 1 : di.dli_fname;
        if (di.dli_sname && di.dli_saddr) {
            key = uint64_t(di.dli_saddr);
            int status = 0;
            char* dm = abi::__cxa_demangle(di.dli_sname, nullptr, nullptr, &status);
            fn.name = status == 0 && dm ? dm : di.dli_sname;
            free(dm);
        } else {
            char b[256];
            snprintf(b, sizeof b, "%s+%llx", fn.lib.c_str(), (unsigned long long)(pc - uint64_t(di.dli_fbase)));
            fn.name = b;
            key = pc & ~uint64_t(0xFF);  // (unnamed: group nearby addresses)
        }
    } else {
        char b[64];
        snprintf(b, sizeof b, "?%llx", (unsigned long long)pc);
        fn.name = b;
    }
    s_pcToFn.emplace(pc, key);
    s_fns.emplace(key, std::move(fn));
    return key;
}

bool isLibHelper(const Fn& f) {
    // the C library's and the system's leaf code: charged to the first callers in the game's
    // library; so is tbNow (reading the clock costs ~150 ns on a Snapdragon 865: who asks?)
    return f.lib != "libmain.so" || f.name == "rt::tbNow()";
}

// rough categories for the breakdown line
int category(const Fn& f) {
    const std::string& n = f.name;
    const auto has = [&n](const char* p) { return n.find(p) != std::string::npos; };
    if (f.lib == "libc.so" || f.lib == "libc++.so" || f.lib == "libm.so" || f.lib == "linker64" || f.lib == "[vdso]") return 5;
    if (f.lib != "libmain.so") return 3;  // the GPU driver, Vulkan, other system libraries
    if (has("::f_")) return 0;
    if (n.rfind("rt::rd", 0) == 0 || n.rfind("rt::wr", 0) == 0 || has("vmMiss") || has("rdSplit") || has("wrSplit") ||
        has("psq") || has("rt::lookup") || has("rt::dispatch") || has("ioRead") || has("ioWrite") || has("safepoint") ||
        has("runDueEvents"))
        return 1;
    if (has("rt::gfx::") || has("cpRun") || has("rt::(anonymous namespace)::execute") || has("gxCp") || has("XXH") ||
        has("cmdLength") || has("fifo"))
        return 2;
    if (has("aurora::") || has("dawn") || has("wgpu") || has("tint::") || has("Vk") || has("vk")) return 3;
    if (has("dsp") || has("Dsp") || has("ax") || has("musyx") || has("audio") || has("Audio") || has("aram") || has("Aram"))
        return 4;
    return 6;
}
const char* const kCatNames[] = {"game code", "guest memory/CPU helpers", "graphics bridge", "Aurora/driver",
                                 "audio", "C library/system (callers below)", "other"};

// --- aggregation and report ----------------------------------------------------------------
struct Window {
    uint64_t samples = 0, idle = 0, rendererWait = 0;  // samples: in play; idle: waiting for the next guest event
    std::unordered_map<uint64_t, uint32_t> self;        // fn -> samples
    std::unordered_map<std::string, uint32_t> helpers;  // "memcpy <- caller" -> samples
    std::unordered_map<uint64_t, uint32_t> incl;        // fn -> samples it appears in
    uint64_t startNs = 0;
} s_w;

uint64_t nowNs() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return uint64_t(t.tv_sec) * 1000000000ull + uint64_t(t.tv_nsec);
}

void add(const Sample& s) {
    // the guest waiting for its next event (idleWait) is not work: counted apart; a wait for the
    // renderer (the bridge's GX drain) is work's dependency: counted apart too, and in the lists
    bool renderer = false;
    for (int i = 0; i < kDepth && s.f[i]; i++) {
        const std::string& n = s_fns[fnOf(s.f[i])].name;
        if (n.find("idleWait") != std::string::npos || n.find("waitGuest") != std::string::npos) {
            s_w.idle++;
            return;
        }
        renderer |= n.find("gpSync") != std::string::npos || n.find("fifo::drain") != std::string::npos;
    }
    s_w.samples++;
    s_w.rendererWait += renderer;
    const uint64_t leaf = fnOf(s.f[0]);
    const Fn& lf = s_fns[leaf];
    if (isLibHelper(lf)) {
        // with the first two callers in the game's library (the first is often a thin wrapper,
        // such as tbNow around clock_gettime)
        std::string label = lf.name;
        uint64_t prev = 0;
        for (int i = 1, callers = 0; i < kDepth && s.f[i] && callers < 2; i++) {
            const uint64_t c = fnOf(s.f[i]);
            if (isLibHelper(s_fns[c]) || c == prev) continue;  // (lr and the first record can repeat)
            label += " <- " + s_fns[c].name;
            prev = c;
            callers++;
        }
        s_w.helpers[label]++;
    } else {
        s_w.self[leaf]++;
    }
    uint64_t seen[kDepth];
    int ns = 0;
    for (int i = 0; i < kDepth && s.f[i]; i++) {
        const uint64_t f = fnOf(s.f[i]);
        bool dup = false;
        for (int j = 0; j < ns; j++) dup |= seen[j] == f;
        if (dup) continue;
        seen[ns++] = f;
        s_w.incl[f]++;
    }
}

void report(const char* why) {
    const uint64_t total = s_w.samples;
    if (total < 500) {  // (under half a second of play: nothing to say)
        s_w = Window{};
        return;
    }
    const double secs = double(nowNs() - s_w.startNs) / 1e9;
    const double pct = 100.0 / double(total);
    uint64_t cat[7] = {};
    for (auto& [f, n] : s_w.self) cat[category(s_fns[f])] += n;
    for (auto& [label, n] : s_w.helpers) cat[5] += n;
    const uint64_t all = total + s_w.idle;
    logf("prof", "--- %llu samples of the game thread over about %.0f s of play (%s): busy %.0f%%, waiting for the next guest event %.0f%%; "
                 "of the busy samples, waiting for the renderer %.1f%% ---",
         (unsigned long long)all, secs, why, 100.0 * double(total) / double(all), 100.0 * double(s_w.idle) / double(all),
         double(s_w.rendererWait) * pct);
    char line[512];
    int at = 0;
    for (int c = 0; c < 7; c++)
        at += snprintf(line + at, sizeof line - at, "%s%s %.1f%%", c ? ", " : "", kCatNames[c], double(cat[c]) * pct);
    logf("prof", "%s", line);

    std::vector<std::pair<std::string, uint32_t>> self;
    for (auto& [f, n] : s_w.self) self.emplace_back(s_fns[f].name, n);
    for (auto& [label, n] : s_w.helpers) self.emplace_back(label, n);
    std::sort(self.begin(), self.end(), [](auto& a, auto& b) { return a.second > b.second; });
    logf("prof", "self time, %% of busy samples (C library and system code with its first two callers in the game's library):");
    for (size_t i = 0; i < self.size() && i < 40; i++) logf("prof", "%5.1f%%  %s", double(self[i].second) * pct, self[i].first.c_str());

    std::vector<std::pair<uint64_t, uint32_t>> incl(s_w.incl.begin(), s_w.incl.end());
    std::sort(incl.begin(), incl.end(), [](auto& a, auto& b) { return a.second > b.second; });
    logf("prof", "inclusive time, %% of busy samples (in the function or what it called, up to %d frames up):", kDepth - 2);
    for (size_t i = 0, shown = 0; i < incl.size() && shown < 30; i++) {
        const Fn& f = s_fns[incl[i].first];
        if (f.lib != "libmain.so") continue;
        logf("prof", "%5.1f%%  %s", double(incl[i].second) * pct, f.name.c_str());
        shown++;
    }
    s_w = Window{};
    s_w.startNs = nowNs();
}

std::atomic<int> s_reportReq{0};  // 1: the game paused

void samplerThread() {
    const pid_t pid = getpid();
    uint64_t lastReport = nowNs();
    s_w.startNs = lastReport;
    for (;;) {
        timespec d{0, 1000000};
        nanosleep(&d, nullptr);
        if (!s_paused.load(std::memory_order_relaxed)) syscall(SYS_tgkill, pid, s_tid, s_sig);
        // drain what the handler wrote
        uint32_t t = s_tail.load(std::memory_order_relaxed);
        const uint32_t h = s_head.load(std::memory_order_acquire);
        while (t != h) {
            add(s_ring[t & (kRing - 1)]);
            ++t;
        }
        s_tail.store(t, std::memory_order_release);
        const uint64_t now = nowNs();
        if (s_reportReq.exchange(0)) {
            report("to the pause");
            lastReport = now;
        } else if (!s_paused.load(std::memory_order_relaxed) && now - lastReport >= 20000000000ull) {
            report("20 s");
            lastReport = now;
        } else if (s_paused.load(std::memory_order_relaxed) && s_w.samples == 0) {
            s_w.startNs = now;  // (the next window starts when play does)
            lastReport = now;
        }
    }
}

}  // namespace

void start() {
    if (!envFlag("R2_ANDROID_PROFILE") && !envFlag("R2_ANDROID_PERF_VERBOSE")) return;
    s_tid = pid_t(syscall(SYS_gettid));
    pthread_attr_t a;
    if (pthread_getattr_np(pthread_self(), &a) == 0) {
        void* lo = nullptr;
        size_t size = 0;
        pthread_attr_getstack(&a, &lo, &size);
        pthread_attr_destroy(&a);
        s_lo[0] = uintptr_t(lo);
        s_hi[0] = uintptr_t(lo) + size;
    }
    // (the fiber stacks: at the first frame of play, setPaused - memory is not reserved yet here)
    struct sigaction sa{};
    sa.sa_sigaction = handler;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    const int sig = SIGRTMIN + 6;  // (the stall samples use +7 on desktop Linux)
    if (sig > SIGRTMAX || sigaction(sig, &sa, nullptr) != 0) {
        logf("prof", "Android profiler: no signal for the samples");
        return;
    }
    s_sig = sig;
    std::thread(samplerThread).detach();
    logf("prof", "Android profiler: the game thread (tid %d) sampled about once a millisecond in play; a report every 20 s "
                 "and at each pause", int(s_tid));
}

void setPaused(bool paused) {
    if (!s_sig) return;
    if (!s_hi[1] && fiberStackRegion()) {  // (on the game thread: the handler sees lo before hi)
        s_lo[1] = uintptr_t(fiberStackRegion());
        s_hi[1] = s_lo[1] + uint64_t(kMaxFibers) * kFiberStackSize;
    }
    const bool was = s_paused.exchange(paused);
    if (paused && !was) s_reportReq.store(1);
}

}  // namespace rt::androidprof
