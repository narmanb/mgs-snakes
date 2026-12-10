#pragma once

#include <cstdint>

namespace rt::androidperf {
void init();
int windowSeconds();
uint64_t threadCpuNs();
void resetSamples();
void sampleFrame();
void logWindow(double cpuMs, unsigned frames);
}  // namespace rt::androidperf
