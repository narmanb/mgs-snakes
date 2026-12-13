// GX FIFOs: write-gather pipe -> PI FIFO in memory -> command processor.
//
// As on the console, everything the CPU writes to the gather pipe (0xCC008000) lands in the
// CPU FIFO in main memory at the PI write pointer. The command processor reads its own FIFO
// (CP base/end/read/write pointers) when reading is enabled; while the two are linked (CP_CR
// GP link, the normal immediate mode) its write pointer follows the PI's. Display lists are
// recorded by pointing the PI FIFO at a buffer with the link off, and executed later through
// CALL_DL. The GPU is infinitely fast here: commands run as soon as they are complete.
//
// The gather pipe collects up to kPipe bytes before they go on (the recompiled code stores into it
// directly, gen.h gp32): everything that could tell the difference - hardware register accesses,
// interrupts, waits, PPCSync - first moves the complete 32-byte bursts along (pipeSync).
#include "gx_fifo.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "../runtime.h"

namespace rt {
namespace {

GxStats s_stats;
GxSink s_sink = nullptr;
void (*s_syncHook)(int) = nullptr;  // the renderer catches up (gx_fifo.h GxSyncCause)
// The renderer reports the GP's progress (gx_fifo.h gxSetGpEventHook): draw done, tokens and the
// breakpoint reach the game when its thread gets to them
void (*s_gpEventHook)(int what, u32 arg) = nullptr;
bool s_log = false;
bool s_wrapLog = false;  // R2_FIFO_WRAP_LOG: CPU FIFO wraps, the FIFO switch's waits

// --- PI (CPU side) FIFO ---
u32 s_piBase = 0, s_piEnd = 0, s_piWp = 0;  // physical; wp bit 26 = wrap flag
// The write pointer's wrap flag: bit 26 (0x04000000), the bit the SDK strips when it reads the
// pointer (GXGetFifoPtrs, GXSaveCPUFifo: & 0xFBFFFFFF) and tests in GXEndDisplayList (overflow).
// It was bit 29 here: the SDK kept it, so after an odd number of wraps the CPU FIFO's write
// pointer read back as 0xA0xxxxxx. The game's FIFO switch (8004DBCC, twice in every codec call)
// waits until the GP's read pointer equals that write pointer: with the flag set it never did,
// and unless another thread drew enough to wrap the FIFO again, the game hung there (issues #10,
// #32: in a codec call, the game thread spinning in 8004DBCC).
constexpr u32 s_piWrap = 0x04000000u;
bool s_wrapTest = false;  // R2_FIFO_WRAP_TEST: the flag set when the FIFO switch starts waiting
// --- CP (GPU side) FIFO ---
u16 s_cpReg[0x40] = {};  // raw 16-bit registers 0x00..0x7E
u32 s_cpBase = 0, s_cpEnd = 0, s_cpWp = 0, s_cpRp = 0, s_cpHi = 0, s_cpLo = 0, s_cpBp = 0;
u16 s_cpCr = 0;
std::vector<u8> s_cmd;  // bytes of an incomplete command read from the CP FIFO

GxSizer s_sizer;  // command lengths

void runDisplayList(u32 addr, u32 size);

int s_cmdLog = 0;     // R2_FIFO_LOG=2: every command (first 16 bytes) once the GP FIFO has moved
int s_gpFifoSets = 0;  // GP FIFO base writes (GXSetGPFifo)

std::string hexBytes(const u8* p, size_t n) {
    std::string s;
    char b[4];
    for (size_t i = 0; i < n; i++) snprintf(b, sizeof b, "%02X ", p[i]), s += b;
    return s;
}

void unknownCommand(const u8* p, size_t pos, size_t size, bool dl) {
    if (s_stats.unknown++ >= 16) return;
    const size_t from = pos > 64 ? pos - 64 : 0;
    logf("gx", "unknown FIFO opcode %02X (%s); VCD %08X/%08X; before it: %s| then: %s", p[pos], dl ? "display list" : "FIFO", s_sizer.vcdLo,
         s_sizer.vcdHi, hexBytes(p + from, pos - from).c_str(), hexBytes(p + pos, size - pos < 16 ? size - pos : 16).c_str());
}

// The complete commands in [p, p + size); returns how many bytes they take. The renderer gets
// them in runs as they lie in memory, display list contents inline (not the CALL_DL), the ones
// the CPU waits on alone (gxSyncReg).
size_t runCommands(const u8* p, size_t size, bool dl) {
    size_t pos = 0, run = 0;  // [run, pos): not handed over yet
    const auto handOver = [&](size_t end) {
        if (end > run && s_sink) s_sink(p + run, u32(end - run));
        run = end;
    };
    while (pos < size) {
        const u8 op = p[pos];
        const size_t len = s_sizer.length(p + pos, size - pos);
        if (!len || pos + len > size) break;
        if (s_cmdLog >= 2 && s_gpFifoSets >= 2 && op) [[unlikely]]
            logf("cmd", "%s%s(len %zu)", dl ? "DL " : "", hexBytes(p + pos, len < 16 ? len : 16).c_str(), len);
        if (op >= 0x80) {
            if (op >= 0xC0) [[unlikely]] {
                handOver(pos);
                unknownCommand(p, pos, size, dl);
                run = pos + len;
            }
            s_stats.draws++;
            s_stats.vertices += gxBe16(p + pos + 1);
        } else {
            switch (op) {
            case 0x00: case 0x48: break;
            case 0x08:
                s_stats.cp++;
                s_sizer.cp(p[pos + 1], gxBe32(p + pos + 2));
                break;
            case 0x10: case 0x20: case 0x28: case 0x30: case 0x38: s_stats.xf++; break;
            case 0x40: {
                s_stats.dl++;
                const u32 a = gxBe32(p + pos + 1), n = gxBe32(p + pos + 5);
                if (s_cmdLog >= 2 && s_gpFifoSets >= 2) logf("gx", "call display list %08X size %X", a, n);
                handOver(pos);
                run = pos + len;
                if (!dl) runDisplayList(a, n);
                break;
            }
            case 0x61: {
                s_stats.bp++;
                const u8 reg = p[pos + 1];
                if (!gxSyncReg(reg)) break;
                const u32 v = gxBe32(p + pos + 1);
                handOver(pos);
                if (s_log) logf("gx", "BP %02X = %06X%s", reg, v & 0xFFFFFF, dl ? " (display list)" : "");
                const int event = reg == 0x45 && (v & 2) ? kGpFinish : reg == 0x47 ? kGpTokenIrq : reg == 0x48 ? kGpToken : -1;
                if (!s_gpEventHook) {
                    if (event == kGpFinish) peFinish();
                    else if (event >= 0) peToken(u16(v), event == kGpTokenIrq);
                    handOver(pos + len);
                } else {
                    handOver(pos + len);
                    if (event >= 0) {
                        s_gpEventHook(event, u16(v));  // (after the command: the renderer reaches it there)
                        // (the game sees the draw done or token at its next interrupt check: the
                        // renderer has the commands before it by then)
                        if (s_syncHook) s_syncHook(kGxToken);
                    }
                }
                break;
            }
            default:
                handOver(pos);
                unknownCommand(p, pos, size, dl);
                run = pos + len;
                break;
            }
        }
        pos += len;
    }
    handOver(pos);
    return pos;
}

// Commands in a display list run with the current CP state.
void runDisplayList(u32 addr, u32 size) {
    const u8* base = physPtr(addr, size);
    if (!base) {
        logf("gx", "display list outside memory: %08X size %X", addr, size);
        return;
    }
    runCommands(base, size, true);
}

// CP_CR bits
constexpr u16 CR_READ = 1 << 0, CR_BP = 1 << 1, CR_OVFINT = 1 << 2, CR_UNFINT = 1 << 3, CR_LINK = 1 << 4,
              CR_BPINT = 1 << 5;
bool s_bpHit = false;  // CP_SR breakpoint: the GP stopped at the breakpoint
// ...and the renderer got there too (the interrupt and CP_SR's flag; s_gpEventHook: later)
bool s_bpReached = false;
u32 s_bpGen = 0;  // breakpoint hits: a late report of an earlier one is ignored
void bpRelease() {
    s_bpHit = false;
    s_bpReached = false;
    ++s_bpGen;
}

// Bytes written but not yet read by the GP (it only lags behind a breakpoint).
u32 cpDistance() {
    const u32 size = s_cpEnd + 32 - s_cpBase;
    if (!s_cpEnd || s_cpEnd <= s_cpBase) return 0;
    return s_cpWp >= s_cpRp ? s_cpWp - s_cpRp : s_cpWp + size - s_cpRp;
}
// The watermark flags are live, as the hardware evaluates them: the SDK suspends the writing
// thread on overflow and resumes it on underflow.
bool cpOverflow() { return cpDistance() > s_cpHi; }
bool cpUnderflow() { return cpDistance() < s_cpLo; }

void cpUpdateIrq() {
    const bool on = (s_bpReached && (s_cpCr & CR_BPINT)) || ((s_cpCr & CR_OVFINT) && cpOverflow()) ||
                    ((s_cpCr & CR_UNFINT) && cpUnderflow());
    piSetIrq(PI_CP, on);
}

// Feed the bytes between the CP read and write pointers to the command splitter. With the
// breakpoint enabled the GP stops when its read pointer reaches it (the game keeps one trailing
// its own write pointer and moves it from the breakpoint interrupt).
void cpRunNow();
void cpRun() {
#ifdef __ANDROID__
    // R2_ANDROID_PERF_VERBOSE: wall time of the outermost run (profiler.cpp splits the game thread's
    // CPU). It runs for every 32-byte burst, tens of thousands of times a frame, and reading the
    // clock costs ~150 ns on a Snapdragon 865: every 32nd run is timed, counted 32 times.
    static int depth = 0;
    static u32 n = 0;
    if (g_splitTiming && depth == 0) {
        ++g_gxRuns;
        ++depth;
        if ((++n & 31) == 0) {
            g_gxCmdStart = tbNow();
            cpRunNow();
            // (the menu's pause runs in here: a window after it starts later; one run counts at
            // most 50 ms, 32 times)
            g_gxCmdTb += std::min<u64>(tbNow() - g_gxCmdStart, kTbClock / 20) * 32;
            g_gxCmdStart = 0;
        } else {
            cpRunNow();
        }
        --depth;
        return;
    }
#endif
    cpRunNow();
}
void cpRunNow() {
    if (!(s_cpCr & CR_READ)) return;  // GP FIFO reading disabled
    bool bpNow = false;  // the breakpoint is reached in this run
    if (!s_cpEnd || s_cpEnd <= s_cpBase) return;
    int guard = 0;
    while (s_cpRp != s_cpWp && guard++ < 1000000) {
        if ((s_cpCr & CR_BP) && s_cpRp == s_cpBp) {
            if (!s_bpHit) {
                s_bpHit = true;
                bpNow = true;
                if (!s_gpEventHook) {
                    s_bpReached = true;
                    cpUpdateIrq();
                }
            }
            break;
        }
        // contiguous run up to the write pointer or the end of the buffer
        u32 stop = s_cpWp > s_cpRp ? s_cpWp : s_cpEnd + 32;
        if ((s_cpCr & CR_BP) && s_cpBp > s_cpRp && s_cpBp < stop) stop = s_cpBp;
        const u32 n = stop - s_cpRp;
        const u8* src = physPtr(s_cpRp, n);
        if (!src) {
            logf("gx", "CP FIFO outside memory: rp %08X wp %08X", s_cpRp, s_cpWp);
            s_cpRp = s_cpWp;
            break;
        }
        s_cmd.insert(s_cmd.end(), src, src + n);
        s_cpRp += n;
        if (s_cpRp >= s_cpEnd + 32) s_cpRp = s_cpBase;
    }
    const size_t used = runCommands(s_cmd.data(), s_cmd.size(), false);
    s_cmd.erase(s_cmd.begin(), s_cmd.begin() + ptrdiff_t(used));
    if (bpNow && s_gpEventHook) s_gpEventHook(kGpBreakpoint, s_bpGen);  // (after the commands before it)
    if (s_syncHook) s_syncHook(s_bpHit ? kGxBreakpoint : kGxRunEnd);
    cpUpdateIrq();
}

u32 regPair(u32 lo, u32 hi) { return (u32(s_cpReg[hi / 2] & 0x3FF) << 16) | s_cpReg[lo / 2]; }

}  // namespace

GxStats& gxStats() { return s_stats; }
void gxSetSink(GxSink sink) { s_sink = sink; }
void gxSetSyncHook(void (*hook)(int)) { s_syncHook = hook; }
void gxSetGpEventHook(void (*hook)(int what, u32 arg)) { s_gpEventHook = hook; }
void gxGpReached(int what, u32 arg) {
    if (what == kGpFinish) peFinish();
    else if (what == kGpTokenIrq || what == kGpToken) peToken(u16(arg), what == kGpTokenIrq);
    else if (what == kGpBreakpoint && s_bpHit && !s_bpReached && arg == s_bpGen) {
        s_bpReached = true;
        cpUpdateIrq();
    }
}
void gxInit() {
    s_log = envFlag("R2_GX_LOG");
    s_wrapLog = envFlag("R2_FIFO_WRAP_LOG");
    s_wrapTest = envFlag("R2_FIFO_WRAP_TEST");
    if (const char* v = getenv("R2_FIFO_LOG")) s_cmdLog = atoi(v);
}

// --- gather pipe ------------------------------------------------------------------------
// The CPU's write-gather buffer: memory sees 32-byte bursts (the SDK pads with NOPs to flush).
constexpr u32 kPipe = 2048;
alignas(64) u8 g_pipeBuf[kPipe + 64];
u8* g_pipe = g_pipeBuf;
u8* g_pipeEnd = g_pipeBuf + kPipe;

// The complete bursts in the buffer go to the CPU FIFO; what is left of the last one stays.
void pipeSync() {
    const u32 have = u32(g_pipe - g_pipeBuf), n = have & ~31u;
    if (!n) return;
    s_stats.bytes += n;
    const bool link = s_cpCr & CR_LINK;
    for (u32 done = 0; done < n;) {
        const u32 wp = s_piWp & 0x03FFFFE0, end = s_piEnd + 32;
        u32 k = n - done;
        if (wp < end) k = k < end - wp ? k : end - wp;
        else k = 32;
        u8* dst = s_piEnd ? physPtr(wp, k) : nullptr;
        if (!dst) {
            static int lost = 0;
            if (lost++ < 8) logf("gx", "gather pipe: %u bytes lost, no CPU FIFO (base %08X end %08X wp %08X)", n - done, s_piBase, s_piEnd, s_piWp);
            break;
        }
        memcpy(dst, g_pipeBuf + done, k);
        done += k;
        u32 nwp = wp + k;
        u32 wrap = s_piWp & s_piWrap;
        if (nwp >= end) {  // past the end of the buffer: wrap
            nwp = s_piBase;
            wrap ^= s_piWrap;
            static int c = 0, d = 0;
            if (s_wrapLog && link && c++ < 400) logf("fifo", "CPU FIFO wrapped (base %08X end %08X): wrap flag %d", s_piBase, s_piEnd, wrap ? 1 : 0);
            // unlinked with a buffer of more than one block: a display list being recorded overflowed
            // (GXEndDisplayList sees the flag and returns 0)
            if (s_wrapLog && !link && s_piEnd > s_piBase && d++ < 50)
                logf("fifo", "display list buffer wrapped (base %08X end %08X): wrap flag %d", s_piBase, s_piEnd, wrap ? 1 : 0);
        }
        s_piWp = nwp | wrap;
        if (link) {  // linked: what the CPU writes also advances the GP's write pointer
            s_cpWp += k;
            if (s_cpWp >= s_cpEnd + 32) s_cpWp = s_cpBase + (s_cpWp - (s_cpEnd + 32));
        }
    }
    if (have > n) memmove(g_pipeBuf, g_pipeBuf + n, have - n);
    g_pipe = g_pipeBuf + (have - n);
    if (link) {
        cpRun();
        cpUpdateIrq();  // watermarks (cpRun returns early while reading is off)
    }
}
void pipeFull() { pipeSync(); }

void gxFifoWrite(u32 v, int size) {
    u8* d = g_pipe;
    if (size == 4) {
        const u32 b = __builtin_bswap32(v);
        memcpy(d, &b, 4);
    } else if (size == 2) {
        const u16 b = __builtin_bswap16(u16(v));
        memcpy(d, &b, 2);
    } else {
        *d = u8(v);
    }
    g_pipe = d + size;
    if (g_pipe >= g_pipeEnd) pipeFull();
}

void gxFlushGatherPipe() {
    pipeSync();
    const u32 have = u32(g_pipe - g_pipeBuf);
    if (!have) return;
    memset(g_pipe, 0, 32 - have);  // NOPs
    g_pipe = g_pipeBuf + 32;
    pipeSync();
}

void gxResetGatherPipe() {
    pipeSync();
    static int n = 0;
    const u32 have = u32(g_pipe - g_pipeBuf);
    if (have && n++ < 16) logf("gx", "gather pipe reset with %u bytes pending: %s", have, hexBytes(g_pipeBuf, have).c_str());
    g_pipe = g_pipeBuf;
}

// --- PI FIFO registers (0xCC00300C..0x14) ---------------------------------------------------
u32 gxPiRead(u32 off) {
    switch (off) {
    case 0x0C: return s_piBase;
    case 0x10: return s_piEnd;
    case 0x14:
        if (s_wrapLog || s_wrapTest) {
            const Ctx& c = curCtx();
            // (GXGetFifoPtrs from the FIFO switch 8004DBCC: the USA release's addresses - a debug switch)
            const bool fifoSwitchWait = c.curFn == 0x800410FC && c.lr == 0x8004DC04;
            static bool forced = false;
            if (s_wrapTest && fifoSwitchWait && !forced && !(s_piWp & s_piWrap)) {
                forced = true;
                s_piWp |= s_piWrap;
                logf("fifo", "test: the CPU FIFO's wrap flag set as the FIFO switch starts waiting");
            }
            static int n = 0;
            if (s_wrapLog && fifoSwitchWait && n++ < 300)
                logf("fifo", "the FIFO switch reads the PI write pointer %08X (CP rp %08X wp %08X)", s_piWp, s_cpRp,
                     s_cpWp);
        }
        return s_piWp;
    default: return 0;
    }
}
bool fifoLog() {
    static const bool on = envFlag("R2_FIFO_LOG");
    return on;
}

void gxPiWrite(u32 off, u32 v) {
    if (fifoLog()) logf("fifo", "PI %02X = %08X (gp pending %u)", off, v, u32(g_pipe - g_pipeBuf));
    switch (off) {
    case 0x0C: s_piBase = v & 0x03FFFFE0; break;
    // Battle of Hoth records display lists with base 0, end 0x04000000 (past all memory: no wrap)
    // and the write pointer at the list; masked to 26 bits that end read as 0, "no FIFO", and
    // every burst of the list was dropped. (Dolphin keeps all bits of these registers.)
    case 0x10: s_piEnd = v & 0x07FFFFE0; break;
    case 0x14: s_piWp = v & (0x03FFFFE0 | s_piWrap); break;
    case 0x18:  // FIFO reset: the write pointer goes back to the base
        if (v & 1) s_piWp = s_piBase;
        break;
    }
}

// --- CP registers (0xCC000000) ------------------------------------------------------------
u16 gxCpRead(u32 off) {
    off &= 0x7E;
    if (s_syncHook) s_syncHook(kGxCpRead);
    switch (off) {
    case 0x00: {  // status: overflow, underflow, read idle, command idle, breakpoint
        // A GP halted at a breakpoint with commands still behind it is not idle: before moving
        // the GP FIFO the game spins on GXGetGPStatus until read+command idle, while its
        // interrupt callback releases the queued frames one breakpoint at a time. Reporting
        // idle at the breakpoint made it switch FIFOs with two frames (and their draw-dones)
        // still unread, so its frames-in-flight counter never drained.
        const bool readIdle = s_cpRp == s_cpWp;
        const bool cmdIdle = readIdle || !(s_cpCr & CR_READ);
        return u16((cpOverflow() ? 1 : 0) | (cpUnderflow() ? 2 : 0) | (readIdle ? 4 : 0) | (cmdIdle ? 8 : 0) |
                   (s_bpReached ? 0x10 : 0));
    }
    case 0x02: return s_cpCr;
    case 0x30: case 0x32: {  // read-write distance: what is still unread (behind a breakpoint)
        const u32 size = s_cpEnd + 32 - s_cpBase;
        const u32 d = s_cpWp >= s_cpRp ? s_cpWp - s_cpRp : s_cpWp + size - s_cpRp;
        return off == 0x30 ? u16(d) : u16(d >> 16);
    }
    case 0x34: return u16(s_cpWp);
    case 0x36: return u16(s_cpWp >> 16);
    case 0x38: return u16(s_cpRp);
    case 0x3A: return u16(s_cpRp >> 16);
    default: return s_cpReg[off / 2];
    }
}
void gxCpWrite(u32 off, u16 v) {
    off &= 0x7E;
    if (fifoLog() && off >= 0x02) {
        logf("fifo", "CP %02X = %04X (rp %08X wp %08X pi wp %08X)", off, v, s_cpRp, s_cpWp, s_piWp);
        if (s_cmdLog >= 3 && (off == 0x02 || off == 0x20 || off == 0x3C)) logf("fifo", "  from %s", traceRing(10).c_str());
    }
    s_cpReg[off / 2] = v;
    switch (off) {
    case 0x02: {
        const u16 old = s_cpCr;
        s_cpCr = v;
        if (s_log && (old ^ v)) logf("gx", "CP_CR %04X (read %d, link %d)", v, v & 1, (v >> 4) & 1);
        if (!(v & CR_BP)) bpRelease();  // disabling the breakpoint releases the GP
        cpUpdateIrq();
        cpRun();
        break;
    }
    case 0x04:  // CP_CLEAR: the watermark flags are live; re-evaluate
        cpUpdateIrq();
        break;
    case 0x20: case 0x22: s_cpBase = regPair(0x20, 0x22) & 0x03FFFFE0; if (off == 0x20) s_gpFifoSets++; break;
    case 0x24: case 0x26: s_cpEnd = regPair(0x24, 0x26) & 0x03FFFFE0; break;
    case 0x28: case 0x2A: s_cpHi = regPair(0x28, 0x2A); break;
    case 0x2C: case 0x2E: s_cpLo = regPair(0x2C, 0x2E); break;
    case 0x30: case 0x32: break;  // read-write distance: derived from the pointers
    case 0x34: case 0x36:
        s_cpWp = regPair(0x34, 0x36) & 0x03FFFFE0;
        if (off == 0x36) cpRun();
        break;
    case 0x38: case 0x3A:
        s_cpRp = regPair(0x38, 0x3A) & 0x03FFFFE0;
        s_cmd.clear();
        break;
    case 0x3C: case 0x3E:
        s_cpBp = regPair(0x3C, 0x3E) & 0x03FFFFE0;
        if (s_bpHit && s_cpRp != s_cpBp) {  // moved: the GP may go on
            bpRelease();
            cpUpdateIrq();
        }
        if (off == 0x3E) cpRun();
        break;
    }
}

}  // namespace rt

// --- save states ----------------------------------------------------------------------------
#include "../savestate.h"
namespace rt {
void gxFifoSaveState(state::Writer& w) {
    pipeSync();
    w.section("GXFF");
    w.pod(s_piBase);
    w.pod(s_piEnd);
    w.pod(s_piWp);
    w.pod(s_cpReg);
    w.pod(s_cpBase);
    w.pod(s_cpEnd);
    w.pod(s_cpWp);
    w.pod(s_cpRp);
    w.pod(s_cpHi);
    w.pod(s_cpLo);
    w.pod(s_cpBp);
    w.pod(s_cpCr);
    w.vec(s_cmd);
    w.pod(s_sizer);
    w.pod(s_bpHit);
    w.pod(u32(g_pipe - g_pipeBuf));
    w.bytes(g_pipeBuf, 32);
    w.pod(s_gpFifoSets);
}

void gxFifoLoadState(state::Reader& r) {
    r.section("GXFF");
    r.pod(s_piBase);
    r.pod(s_piEnd);
    r.pod(s_piWp);
    r.pod(s_cpReg);
    r.pod(s_cpBase);
    r.pod(s_cpEnd);
    r.pod(s_cpWp);
    r.pod(s_cpRp);
    r.pod(s_cpHi);
    r.pod(s_cpLo);
    r.pod(s_cpBp);
    r.pod(s_cpCr);
    r.vec(s_cmd);
    r.pod(s_sizer);
    r.pod(s_bpHit);
    s_bpReached = s_bpHit;
    g_pipe = g_pipeBuf + (r.get<u32>() & 31);
    r.bytes(g_pipeBuf, 32);
    r.pod(s_gpFifoSets);
    cpUpdateIrq();
}
}  // namespace rt
