// Link-only Android check for the renderer and its diagnostics. No guest code or disc input.
#include <aurora/aurora.h>
#include <aurora/gfx.h>

extern "C" AuroraFrameTiming r2_android_renderer_check(int argc, char** argv) {
    AuroraConfig config{};
    aurora_initialize(argc, argv, &config);
    if (aurora_begin_frame()) aurora_end_frame();
    return aurora_get_frame_timing();
}
