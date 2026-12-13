#include <mutex>
#include <vector>
#include "android_performance.h"

#include <android/performance_hint.h>
#include <android/thermal.h>
#include <dlfcn.h>
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

#include "build_info.h"
#include "runtime.h"

namespace rt::androidperf {
namespace {
int s_tid = 0;
std::vector<int32_t> s_extraTids;  // addThread: in the performance hint session with the game thread
std::mutex s_extraMu;
int s_windowSeconds = 30;
std::array<unsigned, CPU_SETSIZE> s_samples{};
int s_cpu = -1;
unsigned s_sampleEvery = 0;
uint64_t s_startRunqueueNs = 0;
AThermalManager* s_thermal = nullptr;
using ThermalStatus = AThermalStatus (*)(AThermalManager*);
ThermalStatus s_thermalStatus = nullptr;
void* s_android = nullptr;  // libandroid stays loaded for the process
struct HintApi {
    APerformanceHintManager* (*manager)() = nullptr;
    APerformanceHintSession* (*create)(APerformanceHintManager*, const int32_t*, size_t, int64_t) = nullptr;
    int (*target)(APerformanceHintSession*, int64_t) = nullptr;
    int (*report)(APerformanceHintSession*, int64_t) = nullptr;
    void (*close)(APerformanceHintSession*) = nullptr;

    bool load() {
        if (!s_android) return false;
        manager = reinterpret_cast<decltype(manager)>(dlsym(s_android, "APerformanceHint_getManager"));
        create = reinterpret_cast<decltype(create)>(dlsym(s_android, "APerformanceHint_createSession"));
        target = reinterpret_cast<decltype(target)>(dlsym(s_android, "APerformanceHint_updateTargetWorkDuration"));
        report = reinterpret_cast<decltype(report)>(dlsym(s_android, "APerformanceHint_reportActualWorkDuration"));
        close = reinterpret_cast<decltype(close)>(dlsym(s_android, "APerformanceHint_closeSession"));
        return manager && create && target && report && close;
    }
};
HintApi s_hints;
APerformanceHintManager* s_hintManager = nullptr;
APerformanceHintSession* s_hintSession = nullptr;
int64_t s_hintTarget = 0;
const char* s_hintStatus = "off";

bool enabled(const char* name) {
    return getenv(name) ? envFlag(name) : R2_ANDROID_RP5;
}

std::string cpuPath(int cpu, const char* file) {
    return "/sys/devices/system/cpu/cpu" + std::to_string(cpu) + "/" + file;
}

int readCpuField(int cpu, const char* file) {
    if (cpu < 0) return 0;
    int value = 0;
    if (FILE* f = fopen(cpuPath(cpu, file).c_str(), "r")) {
        if (fscanf(f, "%d", &value) != 1) value = 0;
        fclose(f);
    }
    return value;
}

struct CpuInfo {
    int capacity = 0;
    int maxKhz = 0;
    const char* kind = "unknown";
};
std::array<CpuInfo, CPU_SETSIZE> s_topology{};

std::string maskText(const cpu_set_t& mask) {
    std::string cpus;
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (!CPU_ISSET(cpu, &mask)) continue;
        if (!cpus.empty()) cpus += ",";
        cpus += std::to_string(cpu);
    }
    return cpus.empty() ? "unknown" : cpus;
}

std::string allowedCpus() {
    cpu_set_t mask{};
    return sched_getaffinity(0, sizeof(mask), &mask) == 0 ? maskText(mask) : "unknown";
}

void configureAffinity() {
    cpu_set_t allowed{}, big{}, prime{};
    if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0) {
        logf("rp5", "cannot read game thread affinity (errno=%d)", errno);
        return;
    }
    bool haveCapacities = true, haveFrequencies = true;
    int minCap = INT32_MAX, maxCap = 0, minKhz = INT32_MAX, maxKhz = 0;
    std::string topology;
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (!CPU_ISSET(cpu, &allowed)) continue;
        auto& info = s_topology[cpu];
        info.capacity = readCpuField(cpu, "cpu_capacity");
        info.maxKhz = readCpuField(cpu, "cpufreq/cpuinfo_max_freq");
        if (!info.maxKhz) info.maxKhz = readCpuField(cpu, "cpufreq/scaling_max_freq");
        haveCapacities &= info.capacity > 0;
        haveFrequencies &= info.maxKhz > 0;
        minCap = std::min(minCap, info.capacity);
        maxCap = std::max(maxCap, info.capacity);
        minKhz = std::min(minKhz, info.maxKhz);
        maxKhz = std::max(maxKhz, info.maxKhz);
        if (!topology.empty()) topology += " ";
        topology += std::to_string(cpu) + ":" + std::to_string(info.capacity) + "/" + std::to_string(info.maxKhz / 1000);
    }
    // Prefer scheduler capacity. The frequency fallback is a heuristic for the RP5's
    // heterogeneous CPU. Require complete data and a clear split before restricting a mask.
    const bool useCapacity = haveCapacities && minCap * 5LL < maxCap * 4LL;
    const bool useFrequency = haveFrequencies && minKhz * 5LL < maxKhz * 4LL;
    const int top = useCapacity ? maxCap : useFrequency ? maxKhz : 0;
    for (int cpu = 0; cpu < CPU_SETSIZE && top > 0; ++cpu) {
        if (!CPU_ISSET(cpu, &allowed)) continue;
        auto& info = s_topology[cpu];
        const int score = useCapacity ? info.capacity : info.maxKhz;
        const bool isBig = score * 5LL >= top * 4LL;
        const bool isFastest = isBig && (haveFrequencies ? info.maxKhz == maxKhz : score == top);
        info.kind = isFastest ? "fastest" : isBig ? "big" : "little";
        if (isBig) CPU_SET(cpu, &big);
        if (isFastest) CPU_SET(cpu, &prime);
    }
    logf("rp5", "CPU topology (cpu:capacity/max MHz, 0=unknown) %s, class source=%s, big=%s, fastest=%s",
         topology.c_str(), useCapacity ? "capacity" : useFrequency ? "frequency" : "unavailable",
         maskText(big).c_str(), maskText(prime).c_str());

    const char* env = getenv("R2_ANDROID_AFFINITY");
    const std::string_view policy = env ? env : "off";
    const cpu_set_t* mask = policy == "1" || policy == "big" ? &big : policy == "prime" ? &prime : nullptr;
    if (mask && !CPU_COUNT(mask)) {
        logf("rp5", "affinity %s skipped: no reliably classified eligible CPU", env);
    } else if (mask && sched_setaffinity(0, sizeof(*mask), mask) != 0) {
        logf("rp5", "affinity %s rejected (errno=%d)", env, errno);
    } else if (!mask && policy != "off" && policy != "0") {
        logf("rp5", "ignored unknown affinity policy %s", env);
    }
    logf("rp5", "affinity policy=%s, effective CPUs=%s", env ? env : "off", allowedCpus().c_str());
}

uint64_t runqueueNs() {
    unsigned long long running = 0, waiting = 0;
    if (FILE* f = fopen("/proc/thread-self/schedstat", "r")) {
        if (fscanf(f, "%llu %llu", &running, &waiting) != 2) waiting = 0;
        fclose(f);
    }
    return waiting;
}
}  // namespace

void init() {
    s_tid = gettid();
    s_windowSeconds = envFlag("R2_ANDROID_PERF_VERBOSE") ? 3 : 30;
    g_splitTiming = s_windowSeconds == 3;  // (profiler.cpp: the game thread's CPU split, per-frame CPU)
    char model[PROP_VALUE_MAX]{}, device[PROP_VALUE_MAX]{}, sdk[PROP_VALUE_MAX]{};
    __system_property_get("ro.product.model", model);
    __system_property_get("ro.product.device", device);
    __system_property_get("ro.build.version.sdk", sdk);
    s_android = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
    if (s_android) {
        const auto acquire = reinterpret_cast<AThermalManager* (*)()>(dlsym(s_android, "AThermal_acquireManager"));
        s_thermalStatus = reinterpret_cast<ThermalStatus>(dlsym(s_android, "AThermal_getCurrentThermalStatus"));
        if (acquire && s_thermalStatus) s_thermal = acquire();
    }
    logf("rp5", "Android build %s, RP5=%s, compiler=%s (%s), model %s (%s), API %s, game tid=%d, allowed CPUs=%s, window=%ds, thermal=%s",
         R2_GIT_COMMIT, R2_ANDROID_RP5 ? "on" : "off", R2_ANDROID_TUNING, R2_BUILD_CONFIG, model, device, sdk,
         s_tid, allowedCpus().c_str(), s_windowSeconds, s_thermal ? "available" : "unavailable");
}

void startGameThread() {
    // SDL's Java entry point already requests display priority (-4). Only try a modest
    // additional boost after creating the render, GX, input and audio threads.
    pthread_setname_np(pthread_self(), "TwinSnakes game");
    errno = 0;
    const int before = getpriority(PRIO_PROCESS, s_tid);
    const bool boost = enabled("R2_ANDROID_PRIORITY");
    if (boost && errno == 0 && before > -6 && setpriority(PRIO_PROCESS, s_tid, -6) != 0)
        logf("rp5", "game priority request -6 rejected (errno=%d)", errno);
    errno = 0;
    const int after = getpriority(PRIO_PROCESS, s_tid);
    logf("rp5", "game thread tid=%d, priority boost=%s, nice=%d -> %d (read errno=%d)",
         s_tid, boost ? "requested" : "off", before, after, errno);
    configureAffinity();

    if (enabled("R2_ANDROID_PERF_HINT")) {
        s_hintManager = s_hints.load() ? s_hints.manager() : nullptr;
        s_hintStatus = s_hintManager ? "ready" : "unavailable";
    }
    logf("rp5", "Android performance hints %s", s_hintStatus);
}

void addThread(int tid, const char* what) {
    {
        std::lock_guard lock(s_extraMu);
        s_extraTids.push_back(tid);
    }
    errno = 0;
    const int before = getpriority(PRIO_PROCESS, tid);
    if (enabled("R2_ANDROID_PRIORITY") && errno == 0 && before > -6 && setpriority(PRIO_PROCESS, tid, -6) != 0)
        logf("rp5", "%s priority request -6 rejected (errno=%d)", what, errno);
    logf("rp5", "%s thread tid=%d, nice %d -> %d, in the performance hint session", what, tid, before,
         getpriority(PRIO_PROCESS, tid));
}

void pauseHints() {
    if (!s_hintSession) return;
    s_hints.close(s_hintSession);
    s_hintSession = nullptr;
    s_hintStatus = "paused";
}

void reportWork(int64_t workNs, int64_t targetNs) {
    if (!s_hintManager || workNs <= 0 || targetNs <= 0) return;
    if (!s_hintSession) {
        std::vector<int32_t> tids{s_tid};
        {
            std::lock_guard lock(s_extraMu);
            tids.insert(tids.end(), s_extraTids.begin(), s_extraTids.end());
        }
        s_hintSession = s_hints.create(s_hintManager, tids.data(), tids.size(), targetNs);
        if (!s_hintSession && tids.size() > 1) {
            // (Android 13 on the RP5 refused a session with the GX bridge thread in it: the game
            // thread alone, as before)
            logf("rp5", "Android performance hint session with %zu threads rejected; the game thread alone", tids.size());
            s_hintSession = s_hints.create(s_hintManager, &s_tid, 1, targetNs);
        }
        if (!s_hintSession) {
            s_hintStatus = "session rejected";
            s_hintManager = nullptr;
            logf("rp5", "Android performance hint session rejected for tid=%d", s_tid);
            return;
        }
        s_hintStatus = "active";
        s_hintTarget = targetNs;
        logf("rp5", "Android performance hints active for tid=%d, target %.2f ms", s_tid, double(targetNs) / 1e6);
    }
    int rc = 0;
    if (targetNs != s_hintTarget) {
        rc = s_hints.target(s_hintSession, targetNs);
        s_hintTarget = targetNs;
    }
    if (!rc) rc = s_hints.report(s_hintSession, workNs);
    if (rc) {
        logf("rp5", "Android performance hint update failed (%d)", rc);
        pauseHints();
        s_hintManager = nullptr;
        s_hintStatus = "update failed";
    }
}

int windowSeconds() { return s_windowSeconds; }

uint64_t threadCpuNs() {
    timespec now{};
    return clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now) == 0
               ? uint64_t(now.tv_sec) * 1'000'000'000 + now.tv_nsec
               : 0;
}

void resetSamples() {
    s_samples.fill(0);
    s_cpu = -1;
    s_sampleEvery = 0;
    s_startRunqueueNs = runqueueNs();
}

void sampleFrame() {
    // Sample at frame boundaries. A sample estimates placement and cannot see migrations within the frame.
    if (s_sampleEvery++ % 8 != 0) return;
    s_cpu = sched_getcpu();
    if (s_cpu >= 0 && s_cpu < CPU_SETSIZE) ++s_samples[s_cpu];
}

void logWindow(double cpuMs, unsigned frames) {
    const auto most = std::max_element(s_samples.begin(), s_samples.end());
    const int cpu = *most ? int(most - s_samples.begin()) : -1;
    const int currentKhz = readCpuField(cpu, "cpufreq/scaling_cur_freq");
    const CpuInfo info = cpu >= 0 ? s_topology[cpu] : CpuInfo{};
    const int thermal = s_thermal ? int(s_thermalStatus(s_thermal)) : -1;
    const uint64_t runqueueEnd = runqueueNs();
    const double runqueueMs = runqueueEnd && runqueueEnd >= s_startRunqueueNs
                                  ? double(runqueueEnd - s_startRunqueueNs) / 1e6 / frames : -1.0;
    unsigned samples = 0;
    for (unsigned n : s_samples) samples += n;
    logf("rp5", "game CPU %.2f ms/frame, runqueue %.2f ms/frame, tid=%d, last cpu=%d, most sampled cpu=%d (%s, %u/%u), "
                 "freq=%d/%d MHz, thermal=%d, hints=%s, frames=%u",
         cpuMs, runqueueMs, s_tid, s_cpu, cpu, info.kind, *most, samples, currentKhz / 1000, info.maxKhz / 1000,
         thermal, s_hintStatus, frames);
}
}  // namespace rt::androidperf
