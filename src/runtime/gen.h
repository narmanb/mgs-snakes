// What the recompiled code (src/recompiler/emit.cpp) is written in: guest memory access, float
// conversions, the FIFO, indirect calls. The rest of the runtime uses ctx.h's rd32 / wr32 ...
//
// The emitter knows what many addresses are made of and says so in the access it picks:
//   ldD / stD   MEM1 for certain (the guest's stack, small data, constants): no checks
//   ldV / stV   a constant address in the VM region
//   ldA / stA   unknown
//   ldC / stC   unknown, in the DOL's own code (SDK, OS, sound driver), which reaches hardware
//               registers through pointers
// ea is a 64-bit offset from the guest base m (a base register plus a displacement; guest
// addresses do not wrap around at 4 GiB in valid code).
//
// With direct-mapped guest memory (R2_FASTMEM, ctx.h) ldD, ldV and ldA are the same one
// instruction: the VM region's pages are mapped where the guest sees them (vm.cpp), and what
// is not mapped - a page the game's pager has to fetch, a hardware register after all - faults.
#pragma once
#include "ctx.h"

#define R2_AI [[clang::always_inline]] inline

namespace rt {

// --- addresses --------------------------------------------------------------------------------
#if R2_FASTMEM
R2_AI u64 EA(u32 r, s32 d) { return u64(r) + u64(s64(d)); }
#else
R2_AI u64 EA(u32 r, s32 d) { return u32(r + u32(d)); }
#endif
R2_AI u64 EX(u32 a, u32 b) { return u32(a + b); }

// --- memory -----------------------------------------------------------------------------------
template <class T> R2_AI T rawLd(const u8* p) {
    T v;
    memcpy(&v, p, sizeof v);
    return v;
}
template <class T> R2_AI void rawSt(u8* p, T v) { memcpy(p, &v, sizeof v); }

R2_AI u32 ldD8(const u8* m, u64 ea) { return m[ea]; }
R2_AI u32 ldD16(const u8* m, u64 ea) { return __builtin_bswap16(rawLd<u16>(m + ea)); }
R2_AI u32 ldD32(const u8* m, u64 ea) { return __builtin_bswap32(rawLd<u32>(m + ea)); }
R2_AI u64 ldD64(const u8* m, u64 ea) { return __builtin_bswap64(rawLd<u64>(m + ea)); }

#ifdef R2_STORE_WATCH  // R2_WATCH and R2_WATCH_VALUE see the game's stores (CMake R2_DEBUG_STORES)
R2_AI void watched(u64 ea, u32 v, int n) {
    if (g_watch) [[unlikely]] watchStore(u32(ea), v, n);
}
#else
R2_AI void watched(u64, u32, int) {}
#endif
R2_AI void stD8(u8* m, u64 ea, u32 v) {
    watched(ea, v, 1);
    m[ea] = u8(v);
}
R2_AI void stD16(u8* m, u64 ea, u32 v) {
    watched(ea, v, 2);
    rawSt<u16>(m + ea, __builtin_bswap16(u16(v)));
}
R2_AI void stD32(u8* m, u64 ea, u32 v) {
    watched(ea, v, 4);
    rawSt<u32>(m + ea, __builtin_bswap32(v));
}
R2_AI void stD64(u8* m, u64 ea, u64 v) {
    watched(ea, u32(v >> 32), 4);
    watched(ea + 4, u32(v), 4);
    rawSt<u64>(m + ea, __builtin_bswap64(v));
}

// everything that is neither MEM1 nor a mapped VM page (cpu.cpp): registers, page faults,
// accesses across a page
u64 ldSlow(u32 a, int size);
void stSlow(u32 a, u64 v, int size);

#if R2_FASTMEM
#define R2_MEM(n, T)                                                              \
    R2_AI T ldA##n(const u8* m, u64 ea) { return ldD##n(m, ea); }                 \
    R2_AI T ldV##n(const u8* m, u64 ea) { return ldD##n(m, ea); }                 \
    R2_AI void stA##n(u8* m, u64 ea, T v) { stD##n(m, ea, v); }                   \
    R2_AI void stV##n(u8* m, u64 ea, T v) { stD##n(m, ea, v); }                   \
    R2_AI T ldC##n(const u8* m, u64 ea) {                                         \
        if (isIo(u32(ea))) [[unlikely]] return T(ldSlow(u32(ea), n / 8));         \
        return ldD##n(m, ea);                                                     \
    }                                                                             \
    R2_AI void stC##n(u8* m, u64 ea, T v) {                                       \
        if (isIo(u32(ea))) [[unlikely]] return stSlow(u32(ea), v, n / 8);         \
        stD##n(m, ea, v);                                                         \
    }
#else
// (an access that crosses a page goes the slow way: its halves may be in different frames)
#define R2_MEM(n, T)                                                              \
    R2_AI T ldV##n(const u8*, u64 ea) {                                           \
        const u8* p = g_vmRead[u32(ea - kVmStart) >> 12];                         \
        if (!p || (ea & 0xFFF) > 0x1000 - n / 8) [[unlikely]] return T(ldSlow(u32(ea), n / 8)); \
        return ldD##n(p, ea & 0xFFF);                                             \
    }                                                                             \
    R2_AI T ldA##n(const u8* m, u64 ea) {                                         \
        if ((u32(ea) >> 28) == 8) [[likely]] return ldD##n(m, ea);                \
        if (isVm(u32(ea))) return ldV##n(m, ea);                                  \
        return T(ldSlow(u32(ea), n / 8));                                         \
    }                                                                             \
    R2_AI void stV##n(u8*, u64 ea, T v) {                                         \
        u8* p = g_vmWrite[u32(ea - kVmStart) >> 12];                              \
        if (!p || (ea & 0xFFF) > 0x1000 - n / 8) [[unlikely]] return stSlow(u32(ea), v, n / 8); \
        watched(ea, u32(v), n / 8);                                               \
        stP##n(p + (ea & 0xFFF), v);                                              \
    }                                                                             \
    R2_AI void stA##n(u8* m, u64 ea, T v) {                                       \
        if ((u32(ea) >> 28) == 8) [[likely]] return stD##n(m, ea, v);             \
        if (isVm(u32(ea))) return stV##n(m, ea, v);                               \
        stSlow(u32(ea), v, n / 8);                                                \
    }                                                                             \
    R2_AI T ldC##n(const u8* m, u64 ea) { return ldA##n(m, ea); }                 \
    R2_AI void stC##n(u8* m, u64 ea, T v) { stA##n(m, ea, v); }
R2_AI void stP8(u8* p, u32 v) { *p = u8(v); }
R2_AI void stP16(u8* p, u32 v) { rawSt<u16>(p, __builtin_bswap16(u16(v))); }
R2_AI void stP32(u8* p, u32 v) { rawSt<u32>(p, __builtin_bswap32(v)); }
R2_AI void stP64(u8* p, u64 v) { rawSt<u64>(p, __builtin_bswap64(v)); }
#endif
R2_MEM(8, u32)
R2_MEM(16, u32)
R2_MEM(32, u32)
R2_MEM(64, u64)
#undef R2_MEM

// dcbz: the 32-byte block cleared
R2_AI void zero32D(u8* m, u32 a) { memset(m + (a & ~31u), 0, 32); }
R2_AI void zero32A(u8* m, u32 a) {
#if R2_FASTMEM
    zero32D(m, a);
#else
    (void)m;
    dcbz(curCtx(), a);
#endif
}

// --- the write-gather pipe (hw/gx_fifo.cpp) -------------------------------------------------------
// Writes to 0xCC008000 collect here and go on in blocks: when the buffer is full, and before
// anything that can tell (hardware register accesses, interrupts, waits).
R2_AI void gp8(u32 v) {
    u8* p = g_pipe;
    *p = u8(v);
    g_pipe = p + 1;
    if (p + 1 >= g_pipeEnd) [[unlikely]] pipeFull();
}
R2_AI void gp16(u32 v) {
    u8* p = g_pipe;
    rawSt<u16>(p, __builtin_bswap16(u16(v)));
    g_pipe = p + 2;
    if (p + 2 >= g_pipeEnd) [[unlikely]] pipeFull();
}
R2_AI void gp32(u32 v) {
    u8* p = g_pipe;
    rawSt<u32>(p, __builtin_bswap32(v));
    g_pipe = p + 4;
    if (p + 4 >= g_pipeEnd) [[unlikely]] pipeFull();
}
R2_AI void gp64(u64 v) {
    u8* p = g_pipe;
    rawSt<u64>(p, __builtin_bswap64(v));
    g_pipe = p + 8;
    if (p + 8 >= g_pipeEnd) [[unlikely]] pipeFull();
}

// --- integer ---------------------------------------------------------------------------------------
R2_AI bool srawCa(u32 s, u32 n) { return (s >> 31) && (n >= 32 || (s & ((1ull << n) - 1))); }
R2_AI u32 srawV(u32 s, u32 n) { return u32(s32(s) >> (n > 31 ? 31 : n)); }

// --- floating point -----------------------------------------------------------------------------------
// A loaded single as the double the register holds. (A signaling NaN would come out quiet:
// integers that code copies through a float register are stored from the bits as loaded, see
// emit.cpp, not from this.)
R2_AI double s2dq(u32 w) { return double(bflt(w)); }
// fctiwz
R2_AI double ctiwz(double v) {
    if (v > -2147483649.0 && v < 2147483648.0) [[likely]] return ctiwBits(u32(s32(v)));
    return ctiwBits(v > 0 ? 0x7FFFFFFFu : 0x80000000u);
}

// Paired-single loads and stores of quantized values: type and scale come from a GQR at run time
extern const struct QuantScales {
    float load[64], store[64];
    QuantScales();
} g_quant;
R2_AI s32 quantClamp(float f, float lo, float hi) {
    if (!(f >= lo)) f = lo;  // also NaN
    if (f > hi) f = hi;
    return s32(f);
}
// (the integers both lanes of a load hold, the first in the upper half as in memory)
R2_AI void quantLd(u32 gqr, u32 raw16, u32 raw32, bool w, double& a, double& b) {
    const float s = g_quant.load[(gqr >> 24) & 0x3F];
    float x, y;
    switch ((gqr >> 16) & 7) {
    case 4: x = float(s32(raw16 >> 8)), y = float(s32(raw16 & 0xFF)); break;
    case 5: x = float(s32(raw32 >> 16)), y = float(s32(raw32 & 0xFFFF)); break;
    case 6: x = float(s32(s8(raw16 >> 8))), y = float(s32(s8(raw16))); break;
    default: x = float(s32(s16(raw32 >> 16))), y = float(s32(s16(raw32))); break;
    }
    a = double(x * s);
    b = w ? 1.0 : double(y * s);
}
R2_AI u32 quantSt(u32 gqr, float v) {
    const float f = v * g_quant.store[(gqr >> 8) & 0x3F];
    switch (gqr & 7) {
    case 4: return u32(quantClamp(f, 0.0f, 255.0f));
    case 5: return u32(quantClamp(f, 0.0f, 65535.0f));
    case 6: return u32(quantClamp(f, -128.0f, 127.0f)) & 0xFF;
    default: return u32(quantClamp(f, -32768.0f, 32767.0f)) & 0xFFFF;
    }
}
#define R2_PSQ(K)                                                                                  \
    R2_AI void psqL##K(const u8* m, u64 ea, bool w, double& a, double& b) {                        \
        if (w) {                                                                                   \
            a = s2dq(ld##K##32(m, ea));                                                            \
            b = 1.0;                                                                               \
            return;                                                                                \
        }                                                                                          \
        const u64 v = ld##K##64(m, ea);                                                            \
        a = s2dq(u32(v >> 32));                                                                    \
        b = s2dq(u32(v));                                                                          \
    }                                                                                              \
    R2_AI void psqLq##K(const u8* m, u64 ea, bool w, u32 gqr, double& a, double& b) {              \
        const u32 t = (gqr >> 16) & 7;                                                             \
        if (t < 4) return psqL##K(m, ea, w, a, b);                                                 \
        const bool bytes = !(t & 1);                                                               \
        u32 r16 = 0, r32 = 0;                                                                      \
        if (bytes) r16 = w ? ld##K##8(m, ea) << 8 : ld##K##16(m, ea);                              \
        else r32 = w ? ld##K##16(m, ea) << 16 : ld##K##32(m, ea);                                  \
        quantLd(gqr, r16, r32, w, a, b);                                                           \
    }                                                                                              \
    R2_AI void psqS##K(u8* m, u64 ea, bool w, float a, float b) {                                  \
        if (w) return st##K##32(m, ea, fbits(a));                                                  \
        st##K##64(m, ea, (u64(fbits(a)) << 32) | fbits(b));                                        \
    }                                                                                              \
    R2_AI void psqSq##K(u8* m, u64 ea, bool w, u32 gqr, float a, float b) {                        \
        const u32 t = gqr & 7;                                                                     \
        if (t < 4) return psqS##K(m, ea, w, a, b);                                                 \
        const u32 x = quantSt(gqr, a), y = w ? 0 : quantSt(gqr, b);                                \
        if (!(t & 1)) {                                                                            \
            if (w) st##K##8(m, ea, x);                                                             \
            else st##K##16(m, ea, (x << 8) | y);                                                   \
        } else {                                                                                   \
            if (w) st##K##16(m, ea, x);                                                            \
            else st##K##32(m, ea, (x << 16) | y);                                                  \
        }                                                                                          \
    }
R2_PSQ(D)
R2_PSQ(A)
R2_PSQ(V)
R2_PSQ(C)
#undef R2_PSQ
// GQR0 is the plain float format in every compiled function: psq_l / psq_st through it do not
// look (a write of anything else to it stops the program)
[[noreturn]] void gqr0Changed(u32 v);
R2_AI void setGqr0(Ctx& c, u32 v) {
    if ((v & 7) >= 4 || ((v >> 16) & 7) >= 4) [[unlikely]] gqr0Changed(v);
    c.gqr[0] = v;
}

// --- calls through pointers ----------------------------------------------------------------------------
// the game's own code (the module's functions, in the VM region) by address; the rest through dispatch()
extern GuestFn* g_callTab;
extern u32 g_callBase, g_callBytes;
R2_AI void callPtr(Ctx& c, u32 a) {
    const u32 off = a - g_callBase;
    if (off < g_callBytes) [[likely]]
        if (GuestFn f = g_callTab[off >> 2]) [[likely]] return f(c);
    dispatch(c, a);
}

// Around the call that stands for an expanded function whose flag is set (g_fnFlags): the register
// file as the functions further out left it (flow.h Node::guard)
struct SavedRegs {
    u32 r1, r[18];
    double f[18], p[18];
    u8 cr[3];
};
[[gnu::cold]] void coldSave(const Ctx& c, SavedRegs& s);
[[gnu::cold]] void coldBack(Ctx& c, const SavedRegs& s);

// a jump table's index outside the table the recompiler found (cpu.cpp): logged, interpreted from there
void strayJump(Ctx& c, u32 target, u32 pc);

R2_AI u8 crPack(bool lt, bool gt, bool eq, bool so) { return u8(u32(lt) << 3 | u32(gt) << 2 | u32(eq) << 1 | u32(so)); }

}  // namespace rt
