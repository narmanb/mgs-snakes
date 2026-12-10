#pragma once

#include <cstdint>

namespace rt::androidperf {
void init();
void startGameThread();
void pauseHints();
void reportWork(int64_t workNs, int64_t targetNs);
int windowSeconds();
uint64_t threadCpuNs();
void resetSamples();
void sampleFrame();
void logWindow(double cpuMs, unsigned frames);
}  // namespace rt::androidperf
