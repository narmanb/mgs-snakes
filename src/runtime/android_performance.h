#pragma once

#include <cstdint>

namespace rt::androidperf {
void init();
void startGameThread();
void addThread(int tid, const char* what);  // another thread on the game's critical path (the GX bridge)
void pauseHints();
void reportWork(int64_t workNs, int64_t targetNs);
int windowSeconds();
uint64_t threadCpuNs();
void resetSamples();
void sampleFrame();
void logWindow(double cpuMs, unsigned frames);
}  // namespace rt::androidperf
