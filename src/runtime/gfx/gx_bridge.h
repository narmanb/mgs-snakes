// The game's GX command stream rendered with Aurora (gx_bridge.cpp).
#pragma once
#include <string>

#include "../ctx.h"

namespace rt::gfx {
// window + renderer; registers the GX command sink. disc: the image the game starts with (""
// if none was found); without a usable one the launcher asks for it and disc is its choice.
// discNote: why there is none (shown on the launcher's disc page).
bool init(int argc, char** argv, std::string& disc, const std::string& discNote);
// The game thread touching the bridge's or Aurora's state outside the command stream: under the
// bridge thread's lock (nothing while commands are translated on the game thread itself)
struct BridgeLock {
    BridgeLock();
    ~BridgeLock();
    bool held = false;
};
void vblank();                     // once per emulated retrace (keeps the window responsive)
u64 frames();                      // frames presented
std::string stats();               // Aurora's per-frame statistics
#ifdef __ANDROID__
struct PerfCounters {
    u64 gxSyncs = 0, gxSyncTb = 0, beginTb = 0;
    u64 cpSyncs = 0, cpSyncTb = 0, tokenSyncs = 0, tokenSyncTb = 0;  // the syncs that waited, by cause
    u64 efbCopies = 0, xfbCopies = 0, xfbReads = 0, xfbReadTb = 0;
    u32 gxWakes = 0, pipelines = 0, queued = 0, skipped = 0, uber = 0;
    u64 bridgeCpuNs = 0;  // the bridge thread's CPU time (0: commands translated on the game thread)
    u64 gpuDraws = 0;     // draws Aurora sent the GPU (after merging and batching), all frames
};
PerfCounters perfCounters();
void logPerfWindow(const PerfCounters& start, double frames);
void setGpuTest(int mode);  // the menu's GPU load test (Aurora skips some draws); 0 off
void setDrawBatching(bool on);  // the menu's draw batching test (Aurora's batches of draws; on by default)
#endif

// menu.cpp: the settings menu (F1 or the controller's Back/Select button)
void menuEvent(const void* sdlEvent);  // every SDL event (opens/closes the menu)
void menuDraw();                       // inside a frame, before it ends (ImGui)
// menu.cpp: the startup screen while shaders compile and textures prefetch (inside a frame)
void drawShaderProgress(u32 done, u32 total, u64 texDone, u64 texTotal, u64 texBytes);
void applyDisplaySettings();           // resolution, aspect, fullscreen, frame rate -> Aurora/VI
void pausedCard();                     // menu.cpp: the PAUSED card over the paused game (inside a frame)
void applyLetterboxFill();             // menu.cpp: Aurora's letterbox fill for the aspect and XFB height
u32 xfbLines();                        // gx_bridge.cpp: lines in the XFB the VI shows (0: none yet)
void hudFrameEnd(bool world);          // menu.cpp: a frame was shown; world: it drew the 3D scene
int uberShaderMode();                  // AuroraSetUberShaders' mode: 0 off, 1 hybrid (R2_UBER overrides)
void menuImGuiInit(const void* windowSize);  // Aurora's ImGui init callback: fonts and style
// menu.cpp: the launcher - the settings menu before the game boots (gx_bridge.cpp runLauncher)
void launcherOpen();
void msaaCheckCleanExit();  // the program ends cleanly: the 4x MSAA start check found nothing wrong
bool launcherFrame();  // one frame, inside an ImGui frame; true: the player started the game
void launcherSetDisc(const std::string& path, const std::string& note);  // the disc found at start (also in game)
std::string launcherDisc();  // the disc chosen (the launcher only starts the game with a usable one)
}  // namespace rt::gfx
