#include "android_performance.h"

#include <android/thermal.h>
#include <dlfcn.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdio>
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
    logf("rp5", "game CPU %.2f ms/frame, tid=%d, last cpu=%d, most sampled cpu=%d (%u/%u), freq=%d/%d MHz, thermal=%d, frames=%u",
         cpuMs, s_tid, s_cpu, cpu, *most, samples, currentKhz / 1000, maxKhz / 1000, thermal, frames);
}
}  // namespace rt::androidperf
