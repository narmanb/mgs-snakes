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

#include "build_info.h"
#include "runtime.h"

namespace rt::androidperf {
namespace {
int s_tid = 0;
int s_windowSeconds = 30;
std::array<unsigned, CPU_SETSIZE> s_samples{};
int s_cpu = -1;
unsigned s_sampleEvery = 0;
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
}  // namespace

void init() {
    s_tid = gettid();
    s_windowSeconds = envFlag("R2_ANDROID_PERF_VERBOSE") ? 3 : 30;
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
    logf("rp5", "Android build %s, model %s (%s), API %s, game tid=%d, allowed CPUs=%s, window=%ds, thermal=%s",
         R2_GIT_COMMIT, model, device, sdk, s_tid, allowedCpus().c_str(), s_windowSeconds, s_thermal ? "available" : "unavailable");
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

    if (enabled("R2_ANDROID_PERF_HINT")) {
        s_hintManager = s_hints.load() ? s_hints.manager() : nullptr;
        s_hintStatus = s_hintManager ? "ready" : "unavailable";
    }
    logf("rp5", "Android performance hints %s", s_hintStatus);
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
        const int32_t tid = s_tid;
        s_hintSession = s_hints.create(s_hintManager, &tid, 1, targetNs);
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
    const int maxKhz = readCpuField(cpu, "cpufreq/cpuinfo_max_freq");
    const int thermal = s_thermal ? int(s_thermalStatus(s_thermal)) : -1;
    unsigned samples = 0;
    for (unsigned n : s_samples) samples += n;
    logf("rp5", "game CPU %.2f ms/frame, tid=%d, last cpu=%d, most sampled cpu=%d (%u/%u), freq=%d/%d MHz, thermal=%d, hints=%s, frames=%u",
         cpuMs, s_tid, s_cpu, cpu, *most, samples, currentKhz / 1000, maxKhz / 1000, thermal, s_hintStatus, frames);
}
}  // namespace rt::androidperf
