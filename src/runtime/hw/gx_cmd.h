// Lengths of GX commands in a byte stream: the CP state they depend on (vertex descriptors and
// formats) and each vertex format's size, worked out again only when that state changes. The CP
// model (gx_fifo.cpp) and the renderer's bridge (gfx/gx_bridge.cpp, on its own thread) each keep one.
#pragma once
#include <cstddef>
#include <cstring>

#include "../ctx.h"

namespace rt {

inline u32 gxBe32(const u8* p) {
    u32 v;
    memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}
inline u32 gxBe16(const u8* p) {
    u16 v;
    memcpy(&v, p, 2);
    return __builtin_bswap16(v);
}

struct GxSizer {
    u32 vcdLo = 0, vcdHi = 0;
    u32 vatA[8] = {}, vatB[8] = {}, vatC[8] = {};
    u32 size[8] = {};
    u8 known = 0;  // formats whose size is right

    void changed() { known = 0; }
    // a CP register load (0x08)
    void cp(u8 reg, u32 v) {
        switch (reg >> 4) {
        case 5:
            if (reg == 0x50 && v != vcdLo) vcdLo = v, known = 0;
            break;
        case 6:
            if (reg == 0x60 && v != vcdHi) vcdHi = v, known = 0;
            break;
        case 7:
            if (reg < 0x78) vatA[reg & 7] = v, known &= u8(~(1u << (reg & 7)));
            break;
        case 8:
            if (reg < 0x88) vatB[reg & 7] = v, known &= u8(~(1u << (reg & 7)));
            break;
        case 9:
            if (reg < 0x98) vatC[reg & 7] = v, known &= u8(~(1u << (reg & 7)));
            break;
        }
    }
    u32 vertex(u32 fmt) {
        if (!(known >> fmt & 1)) {
            size[fmt] = compute(fmt);
            known |= u8(1u << fmt);
        }
        return size[fmt];
    }
    // Length of the command at p, or 0 if more bytes are needed.
    size_t length(const u8* p, size_t avail) {
        const u8 op = p[0];
        if (op >= 0x80) {
            if (op >= 0xC0) return 1;  // unknown: skip a byte and resynchronize
            if (avail < 3) return 0;
            return 3 + size_t(gxBe16(p + 1)) * vertex(op & 7);
        }
        switch (op) {
        case 0x08: return 6;
        case 0x10:
            if (avail < 5) return 0;
            return 5 + 4 * (size_t(gxBe16(p + 1)) + 1);
        case 0x20: case 0x28: case 0x30: case 0x38: case 0x61: return 5;
        case 0x40: return 9;
        default: return 1;  // NOP, invalidate vertex cache, unknown
        }
    }

private:
    static u32 compSize(u32 f) { return f <= 1 ? 1 : f <= 3 ? 2 : f == 4 ? 4 : 0; }
    static u32 colSize(u32 f) { return f == 0 || f == 3 ? 2 : f == 1 || f == 4 ? 3 : f == 2 || f == 5 ? 4 : 0; }
    static u32 idxSize(u32 type) { return type == 2 ? 1 : type == 3 ? 2 : 0; }
    u32 compute(u32 fmt) const {
        const u32 lo = vcdLo, hi = vcdHi, A = vatA[fmt], B = vatB[fmt], C = vatC[fmt];
        u32 n = 0;
        for (int i = 0; i < 9; i++)
            if (lo & (1u << i)) n += 1;  // PNMTXIDX, TEX0..7MTXIDX
        const u32 pos = (lo >> 9) & 3;
        if (pos == 1) n += compSize((A >> 1) & 7) * ((A & 1) ? 3 : 2);
        else n += idxSize(pos);
        const u32 nrm = (lo >> 11) & 3;
        const bool nbt = (A >> 9) & 1;
        if (nrm == 1) n += compSize((A >> 10) & 7) * (nbt ? 9 : 3);
        else if (nrm) n += idxSize(nrm) * ((nbt && (A >> 31)) ? 3 : 1);
        const u32 c0 = (lo >> 13) & 3, c1 = (lo >> 15) & 3;
        if (c0 == 1) n += colSize((A >> 14) & 7);
        else n += idxSize(c0);
        if (c1 == 1) n += colSize((A >> 18) & 7);
        else n += idxSize(c1);
        const struct {
            u32 cnt, fmt;
        } tex[8] = {
            {(A >> 21) & 1, (A >> 22) & 7}, {B & 1, (B >> 1) & 7},         {(B >> 9) & 1, (B >> 10) & 7},
            {(B >> 18) & 1, (B >> 19) & 7}, {(B >> 27) & 1, (B >> 28) & 7}, {(C >> 5) & 1, (C >> 6) & 7},
            {(C >> 14) & 1, (C >> 15) & 7}, {(C >> 23) & 1, (C >> 24) & 7},
        };
        for (int i = 0; i < 8; i++) {
            const u32 t = (hi >> (2 * i)) & 3;
            if (t == 1) n += compSize(tex[i].fmt) * (tex[i].cnt ? 2 : 1);
            else n += idxSize(t);
        }
        return n;
    }
};

// BP registers the CPU waits on or that reach outside the renderer: draw done, draw sync tokens,
// EFB copies. Commands that write them come to the sink on their own.
inline bool gxSyncReg(u8 reg) { return reg == 0x45 || reg == 0x47 || reg == 0x48 || reg == 0x52; }

}  // namespace rt
