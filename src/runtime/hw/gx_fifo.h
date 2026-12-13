#pragma once
#include "../ctx.h"
#include "gx_cmd.h"

namespace rt {

struct PadState {
    bool connected = false;
    u16 buttons = 0x0080;  // PAD_USE_ORIGIN is always set by the controller
    u8 stickX = 0x80, stickY = 0x80, substickX = 0x80, substickY = 0x80, triggerL = 0, triggerR = 0;
};
PadState& padState(int port);

// Gather pipe (0xCC008000) -> GX command stream
void gxFifoWrite(u32 v, int size);
struct GxStats {
    u64 bytes = 0, draws = 0, vertices = 0, bp = 0, xf = 0, cp = 0, dl = 0, unknown = 0;
};
GxStats& gxStats();
// Receives the complete GX commands (raw bytes, big-endian) for a renderer, one or more at a time;
// the ones the CPU waits on (gxSyncReg) alone.
using GxSink = void (*)(const u8* cmds, u32 len);
void gxSetSink(GxSink sink);
// Points where the renderer must have caught up with the commands sent so far (gx_bridge.cpp
// translates them on a thread of its own): cause 0 the end of a run of commands (only hands them
// over), 1 the CPU reads the GP's status or pointers, 2 a draw done or draw sync token went by,
// 3 the GP reached its breakpoint (the game's interrupt releases what was queued before it).
enum GxSyncCause { kGxRunEnd = 0, kGxCpRead = 1, kGxToken = 2, kGxBreakpoint = 3 };
void gxSetSyncHook(void (*hook)(int cause));
// The GP's progress as the renderer reaches it: with a hook set, draw done, draw sync tokens and
// the breakpoint interrupt wait for gxGpReached (on the game thread), as on the console, where the
// GP runs behind the CPU. Without one they happen as the commands are parsed.
enum GpEvent { kGpFinish = 0, kGpTokenIrq = 1, kGpToken = 2, kGpBreakpoint = 3 };
void gxSetGpEventHook(void (*hook)(int what, u32 arg));
void gxGpReached(int what, u32 arg);

// FIFO registers: CP (0xCC000000) and the PI's CPU FIFO (0xCC00300C-0x14)
void gxInit();
u16 gxCpRead(u32 off);
void gxCpWrite(u32 off, u16 v);
u32 gxPiRead(u32 off);
void gxPiWrite(u32 off, u32 v);
void gxResetGatherPipe();  // WPAR write
void gxFlushGatherPipe();  // PPCSync: drain a partly filled gather buffer

// PE events raised by the stream
void peToken(u16 token, bool irq);
void peFinish();

}  // namespace rt
