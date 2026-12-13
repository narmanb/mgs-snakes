// Guest CPU state, and memory access as the runtime and the interpreter do it (the recompiled code
// has its own, gen.h).
//
// Memory model: one host reservation `g_base` covers the guest's 4 GiB effective address
// space; a guest address `a` lives at g_base + a, except:
//   0x7E000000-0x7FFFFFFF  VM region. The game pages its code and data in from ARAM with
//                          its own hashed page table; accesses are translated through a
//                          software TLB (vm.cpp) and page faults go to the game's DSI handler.
//                          With R2_FASTMEM its pages are mapped here too, for the recompiled code
//   0x80000000-0x817FFFFF  MEM1 (cached view)
//   0xC0000000-0xC17FFFFF  MEM1 again (uncached view, same pages)
//   0xC8000000-0xDFFFFFFF  EFB and hardware registers: routed to ioRead/ioWrite
//   0xE0000000-0xE0003FFF  locked cache (L1 scratchpad)
#pragma once
#include <cstdint>
#include <cstring>

#include "sjlj.h"

// Guest memory mapped directly where the recompiled code reads it, VM pages included (vm.cpp):
// Linux on x86-64, where a 4 KiB page of MEM1 can be mapped anywhere at any time. Windows maps
// sections in 64 KiB steps and macOS has 16 KiB pages: there the VM region keeps a software TLB.
// Android on AArch64 too where its pages are 4 KiB (R2_ANDROID_FASTMEM: the RP5 builds, CMake).
#if ((defined(__linux__) && defined(__x86_64__) && !defined(__ANDROID__)) ||                       \
     (defined(__ANDROID__) && defined(__aarch64__) && defined(R2_ANDROID_FASTMEM))) &&            \
    !defined(R2_NO_FASTMEM)
#define R2_FASTMEM 1
#else
#define R2_FASTMEM 0
#endif

namespace rt {

using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;
using s8 = int8_t;
using s16 = int16_t;
using s32 = int32_t;
using s64 = int64_t;

// Android: the library's own globals that recompiled code reads all the time are not
// preemptible (ELF hidden visibility). In the shared library a default-visibility global is
// reached through the GOT, two dependent loads; a hidden one is one load. Every guest access
// reads g_base (a store also g_watch) and, with -fno-strict-aliasing, reloads them after every
// guest store. Desktop builds are executables: their globals are one load already.
#if defined(__ANDROID__)
#define RT_LOCAL __attribute__((visibility("hidden")))
#else
#define RT_LOCAL
#endif
extern RT_LOCAL u8* g_base;
extern RT_LOCAL volatile u32 g_irqPending;  // nonzero when an interrupt/event wants service
extern RT_LOCAL bool g_watch;               // R2_WATCH: report guest stores to an address range
void watchStore(u32 a, u32 v, int size);
void watchHost(u32 phys, u32 len, const char* who);  // DMA/HLE writes (call after writing)

// The write-gather pipe's buffer (hw/gx_fifo.cpp; gen.h gp32 ...)
extern RT_LOCAL u8 g_pipeBuf[];
extern RT_LOCAL u8* g_pipe;
extern RT_LOCAL u8* g_pipeEnd;
void pipeFull();
void pipeSync();  // what the hardware would have passed on by now

inline bool isIo(u32 a) { return a - 0xC8000000u < 0x18000000u; }
u32 ioRead(u32 a, int size);
void ioWrite(u32 a, u32 v, int size);

// --- VM region (vm.cpp) --------------------------------------------------------------------
constexpr u32 kVmStart = 0x7E000000u, kVmLen = 0x02000000u;
extern RT_LOCAL u8* g_vmRead[kVmLen >> 12];   // host page for reads (null: walk the page table)
extern RT_LOCAL u8* g_vmWrite[kVmLen >> 12];  // host page for writes (null: walk, set C, check PP)
u8* vmMiss(u32 a, bool write);       // may run the game's page fault handler
extern int g_vmFaults;               // page faults being handled (the game's pager runs)
#if R2_FASTMEM
void vmFault(u32 a, bool write);     // recompiled code touched a page that is not mapped (SIGSEGV)
#endif
inline bool isVm(u32 a) { return a - kVmStart < kVmLen; }
inline u8* vmr(u32 a) {
    u8* p = g_vmRead[(a - kVmStart) >> 12];
    if (!p) [[unlikely]] p = vmMiss(a, false);
    return p + (a & 0xFFF);
}
inline u8* vmw(u32 a) {
    u8* p = g_vmWrite[(a - kVmStart) >> 12];
    if (!p) [[unlikely]] p = vmMiss(a, true);
    return p + (a & 0xFFF);
}
// host pointer for an access of n bytes that does not cross a 4 KiB page
inline u8* hpr(u32 a) { return isVm(a) ? vmr(a) : g_base + a; }
inline u8* hpw(u32 a) { return isVm(a) ? vmw(a) : g_base + a; }
inline bool crossesPage(u32 a, u32 n) { return ((a & 0xFFF) + n) > 0x1000; }
u32 rdSplit(u32 a, int n);   // VM access crossing a page: byte by byte
void wrSplit(u32 a, u32 v, int n);

inline u8* hp(u32 a) { return g_base + a; }

inline u32 rd8(u32 a) {
    if (isIo(a)) [[unlikely]] return ioRead(a, 1);
    return *hpr(a);
}
inline u32 rd16(u32 a) {
    if (isIo(a)) [[unlikely]] return ioRead(a, 2);
    if (isVm(a) && crossesPage(a, 2)) [[unlikely]] return rdSplit(a, 2);
    u16 v;
    memcpy(&v, hpr(a), 2);
    return __builtin_bswap16(v);
}
inline u32 rd32(u32 a) {
    if (isIo(a)) [[unlikely]] return ioRead(a, 4);
    if (isVm(a) && crossesPage(a, 4)) [[unlikely]] return rdSplit(a, 4);
    u32 v;
    memcpy(&v, hpr(a), 4);
    return __builtin_bswap32(v);
}
inline u64 rd64(u32 a) { return (u64(rd32(a)) << 32) | rd32(a + 4); }
inline void wr8(u32 a, u32 v) {
    if (g_watch) [[unlikely]] watchStore(a, v, 1);
    if (isIo(a)) [[unlikely]] return ioWrite(a, v & 0xFF, 1);
    *hpw(a) = u8(v);
}
inline void wr16(u32 a, u32 v) {
    if (g_watch) [[unlikely]] watchStore(a, v, 2);
    if (isIo(a)) [[unlikely]] return ioWrite(a, v & 0xFFFF, 2);
    if (isVm(a) && crossesPage(a, 2)) [[unlikely]] return wrSplit(a, v, 2);
    u16 s = __builtin_bswap16(u16(v));
    memcpy(hpw(a), &s, 2);
}
inline void wr32(u32 a, u32 v) {
    if (g_watch) [[unlikely]] watchStore(a, v, 4);
    if (isIo(a)) [[unlikely]] return ioWrite(a, v, 4);
    if (isVm(a) && crossesPage(a, 4)) [[unlikely]] return wrSplit(a, v, 4);
    v = __builtin_bswap32(v);
    memcpy(hpw(a), &v, 4);
}
inline void wr64(u32 a, u64 v) {
    wr32(a, u32(v >> 32));
    wr32(a + 4, u32(v));
}
// Byte-reversed forms (lwbrx & co): little-endian in guest memory.
inline u32 rd16r(u32 a) { return __builtin_bswap16(u16(rd16(a))); }
inline u32 rd32r(u32 a) { return __builtin_bswap32(rd32(a)); }
inline void wr16r(u32 a, u32 v) { wr16(a, __builtin_bswap16(u16(v))); }
inline void wr32r(u32 a, u32 v) { wr32(a, __builtin_bswap32(v)); }

inline u64 dbits(double d) { return __builtin_bit_cast(u64, d); }
inline double bdbl(u64 v) { return __builtin_bit_cast(double, v); }
inline u32 fbits(float f) { return __builtin_bit_cast(u32, f); }
inline float bflt(u32 v) { return __builtin_bit_cast(float, v); }

// Exact single->double conversion as the PowerPC load path does it (keeps SNaN payloads:
// compilers copy integer data through lfs/stfs).
inline double s2d(u32 x) {
    // Normal numbers and zeros: the hardware conversion is exact and gives the same bits (the
    // careful path below was ~20% of the game code's time on a Steam Deck: every lfs / psq_l).
    // NaNs (payloads kept, signaling ones not quieted), infinities and denormals take that path.
    const u32 e = x & 0x7F800000u;
    if (e != 0x7F800000u && (e != 0 || (x & 0x7FFFFFu) == 0)) [[likely]]
        return double(bflt(x));
    const u64 v = x;
    const u32 exp = (x >> 23) & 0xFF;
    const u32 frac = x & 0x7FFFFF;
    if (exp == 0 && frac != 0) {  // denormal single -> normal double
        u64 e = 1023 - 126;
        u64 f = frac;
        do {
            f <<= 1;
            e -= 1;
        } while ((f & 0x800000) == 0);
        return bdbl(((v & 0x80000000u) << 32) | (e << 52) | ((f & 0x7FFFFF) << 29));
    }
    const u64 y = (exp > 0 && exp < 255) ? u64(!(exp >> 7)) : u64(exp >> 7);
    const u64 z = (y << 61) | (y << 60) | (y << 59);
    return bdbl(((v & 0xC0000000u) << 32) | z | ((v & 0x3FFFFFFFu) << 29));
}
// Double->single as stfs stores it (no rounding; operands are already single-rounded).
inline u32 d2s(double d) {
    const u64 x = dbits(d);
    const u32 exp = u32(x >> 52) & 0x7FF;
    if (exp > 896 || (x & 0x7FFFFFFFFFFFFFFFull) == 0)
        return u32(((x >> 32) & 0xC0000000u) | ((x >> 29) & 0x3FFFFFFFu));
    if (exp >= 874) {
        u32 t = u32(0x80000000u | ((x & 0x000FFFFFFFFFFFFFull) >> 21));
        t >>= (905 - exp);
        t |= u32(x >> 32) & 0x80000000u;
        return t;
    }
    return u32(((x >> 32) & 0xC0000000u) | ((x >> 29) & 0x3FFFFFFFu));
}
inline double rsingle(double v) { return double(float(v)); }



// The register file. Recompiled functions keep registers in locals and pass them through this one:
// at any moment it holds what calls and returns need, not every register's current value
// (src/recompiler/flow.h).
struct Ctx {
    u32 r[32];
    double f[32];
    double ps1[32];
    u8 cr[8];  // each field: LT=8 GT=4 EQ=2 SO=1
    u32 lr, ctr;
    u32 so, ov, ca;  // XER bits
    u32 xerBytes;    // XER[25:31] (lswx/stswx byte count)
    u32 fpscr;
    u32 gqr[8];
    u32 msr;
    u32 srr0, srr1;
    u32 sprg[4];
    u32 dar, dsisr, hid0, hid1, hid2, wpar, dmaU, dmaL, l2cr, sdr1, ear;
    u32 resvAddr;  // lwarx reservation
    u32 curFn;     // guest function being entered (tracing)
    void* fiber;        // host fiber running this context (threads.cpp)
    u32 resumeCtxAddr;  // context being resumed by ctxResumed
    void* pendingJmp;  // jump buffer of the caller of an OSSaveContext call in flight

    // --- condition register ---
    inline bool crbit(u32 b) const { return (cr[b >> 2] >> (3 - (b & 3))) & 1; }
    inline void setcrbit(u32 b, bool v) {
        const u8 m = u8(1u << (3 - (b & 3)));
        cr[b >> 2] = v ? u8(cr[b >> 2] | m) : u8(cr[b >> 2] & ~m);
    }
    inline void cmps(u32 f, s32 a, s32 b) { cr[f] = u8((a < b ? 8 : a > b ? 4 : 2) | so); }
    inline void cmpu(u32 f, u32 a, u32 b) { cr[f] = u8((a < b ? 8 : a > b ? 4 : 2) | so); }
    inline void rec(u32 v) { cmps(0, s32(v), 0); }
    inline u32 getcr() const {
        u32 v = 0;
        for (int i = 0; i < 8; i++) v |= u32(cr[i] & 15) << (28 - 4 * i);
        return v;
    }
    inline void mtcrf(u32 mask, u32 v) {
        for (int i = 0; i < 8; i++)
            if (mask & (0x80u >> i)) cr[i] = u8((v >> (28 - 4 * i)) & 15);
    }
    inline u32 getxer() const { return (so << 31) | (ov << 30) | (ca << 29) | xerBytes; }
    inline void setxer(u32 v) {
        so = v >> 31;
        ov = (v >> 30) & 1;
        ca = (v >> 29) & 1;
        xerBytes = v & 0x7F;
    }
    // floating compare: sets CR field f and FPSCR[FPCC]
    inline void fcmp(u32 f, double a, double b) {
        u8 v = (a != a || b != b) ? 1 : a < b ? 8 : a > b ? 4 : 2;
        cr[f] = v;
        fpscr = (fpscr & ~0xF000u) | (u32(v) << 12);
    }
    inline void setcr1() { cr[1] = u8(fpscr >> 28); }
};

// --- integer helpers --------------------------------------------------------------------
inline u32 rotl(u32 v, u32 n) { return __builtin_rotateleft32(v, n & 31); }
inline u32 addCarry(Ctx& c, u32 a, u32 b) {
    const u32 r = a + b;
    c.ca = r < a;
    return r;
}
inline u32 addeCarry(Ctx& c, u32 a, u32 b) {
    const u64 r = u64(a) + b + c.ca;
    c.ca = u32(r >> 32);
    return u32(r);
}
inline u32 divw(s32 a, s32 b) {
    if (b == 0 || (u32(a) == 0x80000000u && b == -1)) return a < 0 ? 0xFFFFFFFFu : 0;
    return u32(a / b);
}
inline u32 divwu(u32 a, u32 b) { return b ? a / b : 0; }
inline u32 sraw(Ctx& c, u32 s, u32 n) {
    n &= 0x3F;
    if (n >= 32) {
        c.ca = s >> 31;
        return s32(s) >> 31;
    }
    c.ca = (s >> 31) && n && (s & ((1u << n) - 1));
    return u32(s32(s) >> n);
}
inline u32 srawi(Ctx& c, u32 s, u32 n) {
    c.ca = (s >> 31) && n && (s & ((1u << n) - 1));
    return u32(s32(s) >> n);
}
inline u32 slw(u32 s, u32 n) { return (n & 0x20) ? 0 : s << (n & 31); }
inline u32 srw(u32 s, u32 n) { return (n & 0x20) ? 0 : s >> (n & 31); }
inline u32 cntlzw(u32 v) { return v ? __builtin_clz(v) : 32; }

// --- floating point helpers -------------------------------------------------------------
inline double fsel(double a, double c, double b) { return a >= 0.0 ? c : b; }
inline double fabs_(double v) { return bdbl(dbits(v) & ~0x8000000000000000ull); }
inline double fnabs_(double v) { return bdbl(dbits(v) | 0x8000000000000000ull); }
inline double fneg_(double v) { return bdbl(dbits(v) ^ 0x8000000000000000ull); }
inline double fma_(double a, double b, double c) { return __builtin_fma(a, b, c); }
double fres(double v);
double frsqrte(double v);
u32 fctiw(Ctx& c, double v, bool truncate);
inline double ctiwBits(u32 v) { return bdbl(0xFFF8000000000000ull | v); }

// Paired-single quantized load/store (GQR-driven). The float case (most of the game's vector
// code) is inline; quantized types go through cpu.cpp.
void psqLoadQ(Ctx& c, u32 fd, u32 addr, bool w, u32 gqr);
void psqStoreQ(Ctx& c, u32 fs, u32 addr, bool w, u32 gqr);
[[clang::always_inline]] inline void psqLoad(Ctx& c, u32 fd, u32 addr, bool w, u32 gqr) {
    if (((gqr >> 16) & 7) < 4) [[likely]] {
        const double p0 = s2d(rd32(addr));
        const double p1 = w ? 1.0 : s2d(rd32(addr + 4));
        c.f[fd] = p0;
        c.ps1[fd] = p1;
        return;
    }
    psqLoadQ(c, fd, addr, w, gqr);
}
[[clang::always_inline]] inline void psqStore(Ctx& c, u32 fs, u32 addr, bool w, u32 gqr) {
    if ((gqr & 7) < 4) [[likely]] {
        wr32(addr, d2s(c.f[fs]));
        if (!w) wr32(addr + 4, d2s(c.ps1[fs]));
        return;
    }
    psqStoreQ(c, fs, addr, w, gqr);
}

// --- system ---------------------------------------------------------------------------
using GuestFn = void (*)(Ctx&);
void dispatch(Ctx& c, u32 addr);  // indirect call through the function table
void safepoint(Ctx& c, u32 pc);   // deliver pending interrupts (loop back-edges, mtmsr)
inline void poll(Ctx& c, u32 pc) {
    if (g_irqPending) [[unlikely]] safepoint(c, pc);
}
// Back-edge of a spin-wait loop that only an interrupt can end (hooks.txt "idle"): sleep
// until the event timer raises g_irqPending instead of burning a host core.
void idleWait(Ctx& c, u32 pc);
u32 mfspr(Ctx& c, u32 spr);
void mtspr(Ctx& c, u32 spr, u32 v);
u32 mftb(Ctx& c, u32 which);
void mtmsr(Ctx& c, u32 v, u32 pc);
void dcbz(Ctx& c, u32 addr);
void tlbie(Ctx& c, u32 addr);
void mtsr(Ctx& c, u32 n, u32 v);
u32 mfsr(Ctx& c, u32 n);
void dcbzl(Ctx& c, u32 addr);
void dcbi(Ctx& c, u32 addr);
void icbi(Ctx& c, u32 addr);
void sc(Ctx& c, u32 pc);
void trap(Ctx& c, u32 pc);
void lswi(Ctx& c, u32 rd, u32 ea, u32 n);
void stswi(Ctx& c, u32 rs, u32 ea, u32 n);
[[noreturn]] void illegal(Ctx& c, u32 pc, u32 word);
[[noreturn]] void rfi(Ctx& c, u32 pc);
void traceEnter(Ctx& c, u32 addr);
extern bool g_trace;

// Each recompiled function checks its flag first (gen/<release>/table.cpp, in table order: the
// release's own array, rt::<release>::g_fnFlags): traced, or its code changed by a mod or on the
// disc (code_patch.cpp). fnEntry returns true when it ran the function itself (in the
// interpreter); the recompiled body is skipped then. g_fnFlags here: the running release's array.
enum : u8 { kFnTraced = 1, kFnChanged = 2 };
extern u8* g_fnFlags;
bool fnEntry(Ctx& c, u32 addr, u32 index);
void traceFlagsApply();  // after g_trace was set: every function traced

// OSSaveContext returns twice: its caller keeps a jump buffer that a later OSLoadContext
// of the same context jumps back to (see threads.cpp).
void ctxResumed(Ctx& c);
Ctx& curCtx();

}  // namespace rt

#define RT_SAVECTX_CALL(c, fn, jb)                      do {                                                    if (rt_setjmp(&(jb))) {                                 rt::ctxResumed(rt::curCtx());                   } else {                                                (c).pendingJmp = &(jb);                             fn(c);                                          }                                               } while (0)
