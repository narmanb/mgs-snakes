// Software MMU for the VM region (0x7E000000-0x7FFFFFFF).
//
// Games that page code and data in from ARAM build a PowerPC hashed page table (SDR1, segment
// registers), and their DSI handler pages 4 KiB frames in on demand: Factor 5's GSYS VM (Rogue
// Leader, Red Two's game) and the SDK's own VM library, which The Twin Snakes uses for its
// module (shared/mgso.rel at 0x7F008000). We walk that page table on a TLB miss, keep the
// referenced/changed bits the pager relies on, and deliver page faults to the game's own
// handler (exception 2) exactly where the access happens.
#include <unordered_map>

#include "runtime.h"

namespace rt {

u8* g_vmRead[kVmLen >> 12];
u8* g_vmWrite[kVmLen >> 12];

namespace {
// RT_VM_FASTMEM: what each page has at g_base + a (0 nothing, 1 read, 2 read and write)
u8 s_hostProt[kVmLen >> 12];
u32 s_sr[16];
u32 s_sdr1 = 0;
u64 s_faults = 0;
bool s_log = false;

inline u32 physRd32(u32 pa) {
    const u8* p = physPtr(pa, 4);
    if (!p) fatal("page table read outside MEM1 at %08X", pa);
    return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3];
}
inline void physWr32(u32 pa, u32 v) {
    u8* p = physPtr(pa, 4);
    p[0] = u8(v >> 24); p[1] = u8(v >> 16); p[2] = u8(v >> 8); p[3] = u8(v);
}

struct Walk {
    bool found = false;
    u32 pteAddr = 0;  // physical address of the PTE
    u32 w1 = 0;       // second PTE word (RPN, R, C, WIMG, PP)
};

Walk walk(u32 ea) {
    Walk r;
    const u32 sr = s_sr[ea >> 28];
    if (sr & 0x80000000u) return r;  // direct-store segment: not used
    const u32 vsid = sr & 0xFFFFFF;
    const u32 pageIndex = (ea >> 12) & 0xFFFF;
    const u32 api = pageIndex >> 10;
    const u32 htabOrg = s_sdr1 & 0xFFFF0000u, htabMask = s_sdr1 & 0x1FF;
    for (u32 h = 0; h < 2; h++) {
        u32 hash = (vsid & 0x7FFFF) ^ pageIndex;
        if (h) hash = ~hash;
        const u32 pteg = htabOrg | ((((hash >> 10) & htabMask) | ((htabOrg >> 16) & ~htabMask & 0x1FF)) << 16) |
                         ((hash & 0x3FF) << 6);
        for (u32 i = 0; i < 8; i++) {
            const u32 pa = pteg + i * 8;
            const u32 w0 = physRd32(pa);
            if (!(w0 >> 31)) continue;
            if (((w0 >> 7) & 0xFFFFFF) != vsid || ((w0 >> 6) & 1) != h || (w0 & 0x3F) != api) continue;
            r.found = true;
            r.pteAddr = pa;
            r.w1 = physRd32(pa + 4);
            return r;
        }
    }
    return r;
}

bool ppAllows(u32 sr, u32 pp, bool write) {
    const bool key = (sr >> 30) & 1;  // Ks: supervisor (the GameCube never runs in user mode)
    if (!key) return write ? pp != 3 : true;
    switch (pp) {
    case 0: return false;
    case 2: return true;
    default: return !write;
    }
}
// Factor 5's GSYS VM patches the hardware DSI vector (0x80000300) with a stub that sends faults
// on 0x7xxxxxxx to its own entry, which builds an OSContext-like frame on the current stack,
// calls the pager whose address it keeps in a word (VMDsiPagerPtr in symbols.txt; Rogue Leader
// 0x80095D00) as pager(2, frame), restores every register from the frame and returns with rfi.
// We do the same around the recompiled pager. Without VMDsiPagerPtr (the SDK's VM library) a
// fault goes through the OS exception table like any other exception (deliverException).
u32 pagerPtr() {
    static const u32 a = gameSym("VMDsiPagerPtr");
    return a;
}
constexpr u32 kFrameSize = 716;

// GSYS VM's swap state (Rogue Leader's layout): slot array (12-byte records: u16 next, prev,
// flags (state in the top 4 bits), u32 virtual page), the virtual page -> slot map (u16 per
// page from 0x7F000000, 0xFFFF = none). The words holding the array and the map are
// VMSlotArrayPtr / VMSlotMapPtr in symbols.txt (R2_VM_SLOTS does nothing without them).
constexpr u32 kSlots = 1536, kGsysVmBase = 0x7F000000;
u32 slotArrayPtr() {
    static const u32 a = gameSym("VMSlotArrayPtr");
    return a;
}
u32 slotMapPtr() {
    static const u32 a = gameSym("VMSlotMapPtr");
    return a;
}
int s_aramLog = -1;  // R2_VM_SLOTS: 1 new pages + slot counts every 2 s

void noteNewPage(Ctx& c) {
    if (!slotMapPtr()) return;
    const u32 a = c.dar, map = rd32(slotMapPtr());
    if (!map || a < kGsysVmBase) return;
    if (rd16(map + ((a - kGsysVmBase) >> 12) * 2) != 0xFFFF) return;  // has a slot: paged in again
    std::string chain = guestBacktrace();
    if (!chain.empty() && chain.back() == '\n') chain.pop_back();
    logf("vmslot", "new page %08X (%s %08X) in %s; %s", a & ~0xFFFu, c.dsisr & 0x02000000u ? "write" : "read", a,
         describeAddr(c.curFn).c_str(), chain.c_str());
}

// The SDK's VM library (The Twin Snakes) also patches the hardware DSI vector (0x80000300) with a
// branch to its stub (VMDsiVector in symbols.txt, run untranslated at its physical address). For
// a fault in 0x7E000000-0x7FFFFFFF with DSISR "no translation" the stub saves the registers into
// OSCurrentContext as the OS exception prologue does, turns translation on and calls its handler
// (VMDsiHandler: context r3, DAR r4), which runs the pager in a temporary context and resumes
// with OSLoadContext; anything else goes to the instruction the patch displaced (the OS's
// vector). We take the same branch: deliverExceptionTo the handler.
bool sdkVmStubInstalled() {
    static const u32 stub = gameSym("VMDsiVector");
    if (!stub) return false;
    const u32 w = rd32(0x80000300);
    if ((w >> 26) != 18 || (w & 3)) return false;  // b (not bl / absolute)
    u32 off = w & 0x03FFFFFCu;
    if (off & 0x02000000u) off |= 0xFC000000u;
    return 0x300 + off == (stub & 0x01FFFFFFu);
}

void pageFault(Ctx& c) {
    const u32 pager = pagerPtr() ? rd32(pagerPtr()) : 0;
    if (!pager) {
        static const u32 sdkHandler = gameSym("VMDsiHandler");
        if (sdkHandler && (c.dsisr & 0x40000000u) && sdkVmStubInstalled()) {
            deliverExceptionTo(c, 2, c.curFn, sdkHandler, c.dar);
            return;
        }
        deliverException(c, 2, c.curFn);  // not installed yet: the OS reports it
        return;
    }
    if (s_aramLog < 0) s_aramLog = getenv("R2_VM_SLOTS") ? atoi(getenv("R2_VM_SLOTS")) : 0;
    if (s_aramLog) noteNewPage(c);
    const Ctx saved = c;
    const u32 sp = c.r[1] - kFrameSize;
    const u32 frame = sp + 8;
    wr32(sp, c.r[1]);  // back chain
    for (int i = 0; i < 32; i++) wr32(frame + 4 * i, c.r[i]);
    wr32(frame + 0x80, c.getcr());
    wr32(frame + 0x84, c.lr);
    wr32(frame + 0x88, c.ctr);
    wr32(frame + 0x8C, c.getxer());
    wr32(frame + 0x198, c.curFn);  // SRR0 (the recompiled code has no exact PC)
    wr32(frame + 0x19C, c.msr);
    c.srr0 = c.curFn;
    c.srr1 = c.msr;
    c.msr = (c.msr & ~0x8000u) | 0x2032;  // exception: interrupts off; IR DR FP RI
    c.r[1] = sp;
    c.r[3] = 2;  // OS_EXCEPTION_DSI
    c.r[4] = frame;
    c.lr = 0;
    dispatch(c, pager);
    // the entry's epilogue reloads everything from the frame; the pager does not edit it
    const u32 curFn = c.curFn;
    c = saved;
    c.curFn = curFn;
}
}  // namespace

// R2_VM_SLOTS: the pager's slots by state and, for slots holding a page, by 1 MiB of the VM
// (0x7F0..0x7FF), with the 64 KiB regions that changed since the last report.
void vmAramReport() {
    if (s_aramLog <= 0 || !slotArrayPtr()) return;
    const u32 arr = rd32(slotArrayPtr());
    if (!arr) return;
    u32 byState[16] = {}, byMiB[16] = {};
    static u32 last64[256], cur64[256];
    memset(cur64, 0, sizeof cur64);
    for (u32 i = 0; i < kSlots; i++) {
        const u32 st = rd16(arr + i * 12 + 4) >> 12, va = rd32(arr + i * 12 + 8);
        byState[st]++;
        if (st && va >= kGsysVmBase) byMiB[(va - kGsysVmBase) >> 20]++, cur64[(va - kGsysVmBase) >> 16]++;
    }
    std::string mib, diff;
    char b[48];
    for (u32 i = 0; i < 16; i++)
        if (byMiB[i]) snprintf(b, sizeof b, " %X:%u", 0x7F0 + i, byMiB[i]), mib += b;
    for (u32 i = 0; i < 256; i++)
        if (cur64[i] != last64[i])
            snprintf(b, sizeof b, " %04X:%+d", 0x7F00 + i, int(cur64[i]) - int(last64[i])), diff += b;
    memcpy(last64, cur64, sizeof last64);
    logf("vmslot", "slots: free %u, reclaimable %u/%u, held %u, written %u | by MiB:%s | changed:%s", byState[0],
         byState[0xC], byState[0x8], byState[0xF], byState[0x4], mib.c_str(), diff.empty() ? " none" : diff.c_str());
}

void vmFlushAll() {
    memset(g_vmRead, 0, sizeof g_vmRead);
    memset(g_vmWrite, 0, sizeof g_vmWrite);
#if RT_VM_FASTMEM
    vmHostUnmapAll();
    memset(s_hostProt, 0, sizeof s_hostProt);
#endif
}

void vmSetSdr1(u32 v) {
    s_sdr1 = v;
    vmFlushAll();
    s_log = envFlag("R2_VM_LOG");
    if (s_log) logf("vm", "SDR1 = %08X", v);
}

void mtsr(Ctx&, u32 n, u32 v) {
    s_sr[n & 15] = v;
    vmFlushAll();
}
u32 mfsr(Ctx&, u32 n) { return s_sr[n & 15]; }

// tlbie as the Gekko does it: its TLB is indexed by EA bits 12-17 (a congruence class of 64), and
// tlbie drops the entries of that class whatever the rest of the address - every segment. The
// SDK's VM library relies on that: its invalidate (0x800492CC) keeps only those bits
// (rlwinm 14,19) and its flush-all walks 0x0000-0x3F000. So every VM page whose EA bits 12-17
// match leaves our TLB (128 of the region's 8,192 pages); a full address (Factor 5's GSYS VM)
// drops its own page with them.
void tlbie(Ctx&, u32 ea) {
    const u32 cls = (ea >> 12) & 0x3F;
    for (u32 i = (cls - (kVmStart >> 12)) & 0x3F; i < (kVmLen >> 12); i += 64) {
        g_vmRead[i] = nullptr;
        g_vmWrite[i] = nullptr;
#if RT_VM_FASTMEM
        if (s_hostProt[i]) {
            vmHostMap(kVmStart + (i << 12), 0, 0);
            s_hostProt[i] = 0;
        }
#endif
    }
}

// R2_RWATCH=<addr>,<len> (hex, VM region): log guest reads of that range, by function (with
// tracing on) and LR. Its pages stay out of the read TLB so every read comes through here.
// Each reader (function, LR, address) is logged at most once a second, with its read count.
static u32 s_rwLo = 0, s_rwHi = 0;
static bool rwatchPage(u32 a) { return s_rwHi && (a & ~0xFFFu) < s_rwHi && (a | 0xFFFu) >= s_rwLo; }
static void rwatchNote(u32 a) {
    if (a < s_rwLo || a >= s_rwHi) return;
    struct Seen { u64 logged; u64 count; };
    static std::unordered_map<u64, Seen> seen;
    const Ctx& c = curCtx();
    const u64 key = (u64(c.curFn) << 32) ^ (u64(c.lr) << 12) ^ a, now = tbNow();
    auto [it, fresh] = seen.try_emplace(key, Seen{now, 0});
    it->second.count++;
    if (fresh || now - it->second.logged > kTbClock) {
        logf("rwatch", "read %08X in %s (lr %08X), %llu reads", a, describeAddr(c.curFn).c_str(), c.lr,
             (unsigned long long)it->second.count);
        it->second.logged = now;
    }
}

// A VM address's host byte without a page fault: null when the page is not in memory (not in
// the game's page table). For the codes engine and the code check (code_patch.cpp), which must
// never run the game's pager. store: a write by the port as a store would do it - the PTE's R
// and C bits set, so the game's pager keeps (writes back) the page - whatever its protection.
u8* vmPeek(u32 a, bool store) {
    if (!isVm(a) || !s_sdr1) return nullptr;
    const u32 idx = (a - kVmStart) >> 12;
    if (u8* p = (store ? g_vmWrite : g_vmRead)[idx]) return p + (a & 0xFFF);
    const Walk w = walk(a);
    if (!w.found) return nullptr;
    if (store && (w.w1 & 0x180) != 0x180) physWr32(w.pteAddr + 4, w.w1 | 0x180);
    u8* host = physPtr(w.w1 & 0xFFFFF000u, 0x1000);
    return host ? host + (a & 0xFFF) : nullptr;
}

u8* vmMiss(u32 a, bool write) {
    const u32 idx = (a - kVmStart) >> 12;
    static const bool rwInit = [] {
        if (const char* s = getenv("R2_RWATCH")) {
            char* end;
            s_rwLo = u32(strtoul(s, &end, 16));
            s_rwHi = s_rwLo + (*end == ',' ? u32(strtoul(end + 1, nullptr, 16)) : 4);
            logf("rwatch", "watching reads of %08X-%08X", s_rwLo, s_rwHi);
        }
        return true;
    }();
    (void)rwInit;
    if (!write && rwatchPage(a)) rwatchNote(a);
    for (int attempt = 0; attempt < 8; attempt++) {
        const Walk w = walk(a);
        u32 dsisr;
        if (w.found) {
            const u32 pp = w.w1 & 3;
            if (!write || ppAllows(s_sr[a >> 28], pp, true)) {
                u32 w1 = w.w1 | 0x100;  // R
                if (write) w1 |= 0x80;   // C
                if (w1 != w.w1) physWr32(w.pteAddr + 4, w1);
                const u32 frame = w1 & 0xFFFFF000u;
                u8* host = physPtr(frame, 0x1000);
                if (!host) fatal("VM page %08X maps to frame %08X outside MEM1", a & ~0xFFFu, frame);
                g_vmRead[idx] = rwatchPage(a) ? nullptr : host;
                // writes go straight through once C is set and the page is writable
                g_vmWrite[idx] = ((w1 & 0x80) && ppAllows(s_sr[a >> 28], pp, true)) ? host : nullptr;
#if RT_VM_FASTMEM
                // (R2_RWATCH sees only the first read of a page here: it is mapped for the rest)
                const u8 prot = g_vmWrite[idx] ? 2 : 1;
                if (s_hostProt[idx] != prot) {
                    vmHostMap(a, frame, prot);
                    s_hostProt[idx] = prot;
                }
#endif
                return host;
            }
            dsisr = 0x08000000u | 0x02000000u;  // protection violation on a store
        } else {
            dsisr = 0x40000000u | (write ? 0x02000000u : 0);  // no translation
        }
        // Page fault: the game's DSI handler pages the frame in (or maps it writable).
        Ctx& c = curCtx();
        c.dar = a;
        c.dsisr = dsisr;
        s_faults++;
        if (s_log) logf("vm", "DSI %s %08X (dsisr %08X), fault #%llu", write ? "write" : "read", a, dsisr, (unsigned long long)s_faults);
        pageFault(c);
    }
    fatal("the page fault handler did not map %08X (%s)", a, write ? "write" : "read");
}

#if RT_VM_FASTMEM
// memory.cpp's SIGSEGV handler: an access at g_base + a in the VM region faulted. A fault on a
// page mapped for reading is a write whatever the platform said (no loop if it could not tell).
void vmFault(u32 a, bool write) {
    if (s_hostProt[(a - kVmStart) >> 12]) write = true;
    vmMiss(a, write);
}
#endif

u32 rdSplit(u32 a, int n) {
    u32 v = 0;
    for (int i = 0; i < n; i++) v = (v << 8) | *vmr(a + u32(i));
    return v;
}
void wrSplit(u32 a, u32 v, int n) {
    for (int i = 0; i < n; i++) *vmw(a + u32(i)) = u8(v >> (8 * (n - 1 - i)));
}

}  // namespace rt

// --- save states ----------------------------------------------------------------------------
#include "savestate.h"
namespace rt {
void vmSaveState(state::Writer& w) {
    w.pod(s_sr);
    w.pod(s_sdr1);
}
void vmLoadState(state::Reader& r) {
    r.pod(s_sr);
    r.pod(s_sdr1);
    vmFlushAll();  // the page table in guest memory changed: walk it again
}
}  // namespace rt
