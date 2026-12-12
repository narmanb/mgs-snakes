// Android sampling profiler (android_profiler.cpp): R2_ANDROID_PROFILE=1 or R2_ANDROID_PERF_VERBOSE=1.
#pragma once

namespace rt::androidprof {
void start();                // on the game thread, before the game runs
void setPaused(bool paused); // menu or background: no samples; a pause logs the report so far
}  // namespace rt::androidprof
