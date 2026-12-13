// The two hot loops of the game's zlib, native. The game module has zlib 1.1.3 built in and unpacks its
// stage files with it: its decoding loop (inflate_fast) was the most game code in every load (15-30% of the
// samples in players' freeze reports), its checksum (adler32) came next. Both are zlib's own, documented
// algorithms; here they run on the game's zlib state where it lies in guest memory, and leave it as the
// game's code does - the same bits taken, the same bytes written, the same return - so everything around
// them (the stream, the loader that drives it, save states) stays the game's.
//
// (Giving whole inflate() calls to the port's newer zlib was tried first: the game's loader hands over a
// chunk and counts on all of it being taken, which 1.1.3 does - up to 32 KB decoded ahead in its window -
// and later versions do not, once the output is full. The title never came up.)
//
// R2_ZLIB=game: the game's code (comparisons); R2_ZLIB=check: both, everything compared; R2_ZLIB_LOG=1: the
// time spent, once a second.
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <vector>

#include <zlib.h>  // adler32

#include "runtime.h"

namespace rt {

namespace {
// zlib 1.1.3's structures as the game has them
constexpr u32 kZNextIn = 0x00, kZAvailIn = 0x04, kZTotalIn = 0x08;                        // z_stream
constexpr u32 kSBitK = 0x1C, kSBitB = 0x20, kSWindow = 0x28, kSEnd = 0x2C, kSRead = 0x30, kSWrite = 0x34;  // inflate_blocks_state
// inflate_huft, 8 bytes: operation, bits, (2 unused), base (big-endian)
struct Huft {
    u8 op, bits;
    u8 pad[2];
    u8 base[4];
    u32 value() const { return u32(base[0]) << 24 | u32(base[1]) << 16 | u32(base[2]) << 8 | base[3]; }
};
static_assert(sizeof(Huft) == 8);

enum class Mode { Native, Game, Check };
Mode mode() {
    static const Mode m = [] {
        const char* v = getenv("R2_ZLIB");
        return v && !strcmp(v, "game") ? Mode::Game : v && !strcmp(v, "check") ? Mode::Check : Mode::Native;
    }();
    return m;
}

bool inMem1(u32 a, u32 len) { return a >= 0x80000000u && a <= 0x81800000u && len <= 0x81800000u - a; }

struct Totals {
    u64 fastTb = 0, adlerTb = 0, out = 0, calls = 0;
};
Totals s_totals;
void logTotals() {
    static const bool on = envFlag("R2_ZLIB_LOG");
    static u64 last = tbNow();
    if (!on || !s_totals.calls || tbNow() - last < kTbClock) return;
    last = tbNow();
    const auto ms = [](u64 tb) { return double(tb) * 1000.0 / double(kTbClock); };
    logf("zlib", "%llu KB checked: decoding %.2f ms, checksums %.2f ms", (unsigned long long)s_totals.out >> 10, ms(s_totals.fastTb),
         ms(s_totals.adlerTb));
    s_totals = {};
}

// The decoder's state, taken from and put back to the game's
struct Fast {
    u32 b, k;         // bits held, and how many
    u32 p, n;         // next input byte, how many are left
    u32 totalIn;
    u32 q;            // where the window is written next
    bool operator==(const Fast&) const = default;
};
enum class End { Ok, StreamEnd, Invalid };

// zlib's inflate_fast: decodes while at least 258 bytes fit in the window and 10 input bytes are left
End inflateFast(u32 bl, u32 bd, const Huft* tl, const Huft* td, u32 window, u32 end, u32 read, Fast& f) {
    const u8* const in0 = hp(f.p);
    const u8* in = in0;
    u8 *const win = hp(window), *const winEnd = hp(end);
    u8* q = hp(f.q);
    u32 b = f.b, k = f.k, n = f.n;
    u32 m = f.q < read ? read - f.q - 1 : end - f.q;
    const u32 ml = (1u << bl) - 1, md = (1u << bd) - 1;
    const auto need = [&](u32 bits) {
        while (k < bits) {
            b |= u32(*in++) << k;
            k += 8;
            n--;
        }
    };
    const auto drop = [&](u32 bits) {
        b >>= bits;
        k -= bits;
    };
    End r = End::Ok;
    do {
        need(20);  // a length code and its extra bits at most
        const Huft* t = tl + (b & ml);
        while (t->op && !(t->op & (16 | 32 | 64))) {  // a longer code: the next table
            drop(t->bits);
            t += t->value() + (b & ((1u << t->op) - 1));
        }
        const u32 op = t->op;
        if (!op) {  // a literal
            drop(t->bits);
            *q++ = u8(t->value());
            m--;
            continue;
        }
        if (!(op & 16)) {
            if (!(op & 32)) return End::Invalid;
            drop(t->bits);
            r = End::StreamEnd;  // (the block's)
            break;
        }
        drop(t->bits);
        u32 length = t->value() + (b & ((1u << (op & 15)) - 1));
        drop(op & 15);
        need(15);
        t = td + (b & md);
        while (!(t->op & (16 | 64))) {
            drop(t->bits);
            t += t->value() + (b & ((1u << t->op) - 1));
        }
        if (!(t->op & 16)) return End::Invalid;
        drop(t->bits);
        const u32 extra = t->op & 15;
        need(extra);
        const u32 dist = t->value() + (b & ((1u << extra) - 1));
        drop(extra);
        m -= length;
        // the copy, byte by byte: source and target may overlap (a run), and the source may wrap around
        // the window's end
        const u8* from;
        if (u32(q - win) >= dist) {
            from = q - dist;
        } else {
            u32 tail = dist - u32(q - win);
            from = winEnd - tail;
            if (length > tail) {
                length -= tail;
                do *q++ = *from++;
                while (--tail);
                from = win;
            }
        }
        if (dist >= 8 && from < q) {  // (no overlap within a step)
            while (length >= 8) {
                memcpy(q, from, 8);
                q += 8, from += 8, length -= 8;
            }
        }
        while (length) {
            *q++ = *from++;
            length--;
        }
    } while (m >= 258 && n >= 10);
    // whole bytes not used go back
    const u32 back = std::min(f.n - n, k >> 3);
    n += back;
    in -= back;
    k -= back << 3;
    f = {b, k, f.p + u32(in - in0), n, f.totalIn + u32(in - in0), u32(q - g_base)};
    return r;
}
}  // namespace

// int inflate_fast(uInt bl r3, uInt bd r4, inflate_huft* tl r5, inflate_huft* td r6, inflate_blocks_state* s r7,
// z_stream* z r8)
void hle_ZInflateFast(Ctx& c) {
    static const GuestFn orig = lookupOrig(gameSym("ZInflateFast"));
    if (!orig) fatal("hle_ZInflateFast: ZInflateFast is not hooked at its symbols.txt address");
    logTotals();
    const u32 bl = c.r[3], bd = c.r[4], tl = c.r[5], td = c.r[6], s = c.r[7], z = c.r[8];
    const u64 t0 = tbNow();
    const auto game = [&] {
        orig(c);
        s_totals.fastTb += tbNow() - t0;
    };
    if (mode() == Mode::Game || g_watch || !inMem1(s, 0x40) || !inMem1(z, 0x20) || !inMem1(tl, 8) || !inMem1(td, 8)) return game();
    const auto load = [&] {
        return Fast{rd32(s + kSBitB), rd32(s + kSBitK), rd32(z + kZNextIn), rd32(z + kZAvailIn), rd32(z + kZTotalIn), rd32(s + kSWrite)};
    };
    const u32 window = rd32(s + kSWindow), end = rd32(s + kSEnd), read = rd32(s + kSRead);
    Fast f = load();
    if (!inMem1(window, end - window) || !inMem1(f.p, f.n) || f.q < window || f.q > end || bl > 15 || bd > 15) return game();
    const Huft* const hl = reinterpret_cast<const Huft*>(hp(tl));
    const Huft* const hd = reinterpret_cast<const Huft*>(hp(td));
    if (mode() == Mode::Check) {
        const std::vector<u8> before(hp(window), hp(window) + (end - window));
        const End r = inflateFast(bl, bd, hl, hd, window, end, read, f);
        const std::vector<u8> after(hp(window), hp(window) + (end - window));
        memcpy(hp(window), before.data(), before.size());
        const u32 q0 = rd32(s + kSWrite);
        orig(c);
        static u64 calls = 0, bytes = 0, wrong = 0;
        const Fast g = load();
        const bool same = r == End::Invalid ? int(c.r[3]) < 0
                                            : f == g && int(c.r[3]) == (r == End::StreamEnd ? Z_STREAM_END : Z_OK) &&
                                                  !memcmp(after.data(), hp(window), after.size());
        calls++, bytes += g.q - q0, wrong += !same;
        if ((!same && wrong <= 10) || calls % 500 == 0)
            logf("zlib", "check: %llu calls, %llu bytes decoded, %llu calls different", (unsigned long long)calls,
                 (unsigned long long)bytes, (unsigned long long)wrong);
        return;
    }
    const End r = inflateFast(bl, bd, hl, hd, window, end, read, f);
    // bad data: the game's code does it again from the same state, for its message and its return
    if (r == End::Invalid) return game();
    wr32(s + kSBitB, f.b);
    wr32(s + kSBitK, f.k);
    wr32(z + kZNextIn, f.p);
    wr32(z + kZAvailIn, f.n);
    wr32(z + kZTotalIn, f.totalIn);
    wr32(s + kSWrite, f.q);
    c.r[3] = u32(r == End::StreamEnd ? Z_STREAM_END : Z_OK);
    s_totals.fastTb += tbNow() - t0;
}

// uLong adler32(uLong adler r3, const Byte* buf r4, uInt len r5)
void hle_ZAdler32(Ctx& c) {
    static const GuestFn orig = lookupOrig(gameSym("ZAdler32"));
    if (!orig) fatal("hle_ZAdler32: ZAdler32 is not hooked at its symbols.txt address");
    const u32 adler = c.r[3], buf = c.r[4], len = c.r[5];
    const u64 t0 = tbNow();
    s_totals.calls++, s_totals.out += len;
    if (mode() == Mode::Game || g_watch || !buf || !inMem1(buf, len)) {
        orig(c);
    } else {
        const u32 sum = u32(adler32(adler, hp(buf), len));
        if (mode() == Mode::Check) {
            orig(c);
            static u64 calls = 0, wrong = 0;
            calls++, wrong += sum != c.r[3];
            if (sum != c.r[3] && wrong <= 10) logf("zlib", "check: checksum %08X, the game %08X", sum, c.r[3]);
            if (calls % 500 == 0) logf("zlib", "check: %llu checksums, %llu different", (unsigned long long)calls, (unsigned long long)wrong);
        } else {
            c.r[3] = sum;
        }
    }
    s_totals.adlerTb += tbNow() - t0;
}

}  // namespace rt
