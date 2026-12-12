// C++ emitter: one C++ function per guest entry point.
//
// Register caching: each function keeps the guest's GPRs and FPRs in locals (rN; fN and pN, a
// paired single's two lanes) instead of the Ctx (c.r[N], c.f[N], c.ps1[N]). The Ctx is memory: with -fno-strict-aliasing every guest store (and every helper
// call) made the compiler reload the registers it used, and every result was stored there.
// The Ctx's copy is brought up to date ("flush": the registers the function writes) wherever
// code outside the function can read it, and the locals reread ("reload") wherever it can have
// changed: calls and dispatch (callees, HLE), safepoints (interrupts run handlers and switch
// threads), idle waits, traps, sc, rfi, lswi/stswi (registers by number), mtmsr (it can take an
// interrupt) and returns. Between those points nothing reads the Ctx's registers, with one exception:
// a page fault in the VM region (vm.cpp pageFault, inside any load or store) builds the pager's
// exception frame below c.r[1] - so r1 is written through to the Ctx at every assignment. The
// fault saves and restores the whole Ctx around the pager, so the other registers' older values
// there do no harm. Functions that call a returns-twice function (OSSaveContext: setjmp) keep
// the Ctx throughout. --no-regcache (CMake R2_REGCACHE=OFF) turns caching off everywhere.
// The emitters below write "@F@" (flush) and "@R@" (reload) markers; function() expands them.
#include "emit.h"

#include <algorithm>
#include <bitset>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <fstream>

#include "ppc.h"

using namespace ppc;

namespace {

std::string fmt(const char* f, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, f);
    vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    return buf;
}

std::string R(u32 n) { return fmt("c.r[%u]", n); }
std::string F(u32 n) { return fmt("c.f[%u]", n); }
std::string P(u32 n) { return fmt("c.ps1[%u]", n); }
std::string hex(u32 v) { return fmt("0x%08Xu", v); }

// rA|0 + d
std::string eaD(u32 w) {
    const s32 d = simm(w);
    if (rA(w) == 0) return hex(u32(d));
    if (d == 0) return R(rA(w));
    return fmt("(c.r[%u] + %s)", rA(w), hex(u32(d)).c_str());
}
// rA|0 + rB
std::string eaX(u32 w) {
    if (rA(w) == 0) return R(rB(w));
    return fmt("(c.r[%u] + c.r[%u])", rA(w), rB(w));
}

// psq_l / psq_st: the register's lanes passed as values (psqLoadV / psqStoreV), so that they
// can be locals (register caching); upd: the update form's base register write
std::string psq(bool st, u32 d, const std::string& ea, u32 W, u32 I, const std::string& upd) {
    const char* w = W ? "true" : "false";
    if (st)
        return fmt("{ u32 ea = %s; psqStoreV(c, %u, ea, %s, c.gqr[%u], c.f[%u], c.ps1[%u]);%s }", ea.c_str(), d, w, I, d, d,
                   upd.c_str());
    return fmt("{ u32 ea = %s; double q0_, q1_; psqLoadV(c, %u, ea, %s, c.gqr[%u], q0_, q1_); c.f[%u] = q0_; c.ps1[%u] = q1_;%s }",
               ea.c_str(), d, w, I, d, d, upd.c_str());
}

}  // namespace

std::string Emitter::fn(u32 a) const { return fmt("f_%08X", a); }

// A call: the cached registers flushed before it and reloaded after it (see the top).
std::string Emitter::callTo(u32 t, u32 pc, bool needJb) const {
    (void)pc;
    if (!an_.funcs.count(t)) return fmt("@F@ dispatch(c, %s); @R@", hex(t).c_str());
    if (cfg_.saveCtx.count(t) && needJb) return fmt("@F@ RT_SAVECTX_CALL(c, %s, jb); @R@", fn(t).c_str());
    return "@F@ " + fn(t) + "(c); @R@";
}

// A function that put one of its own code addresses in LR (Function::lrTargets) and branched
// away gets back there through the callee's blr; a return goes to that label when LR holds it.
std::string Emitter::ret(const Function& f, bool flush) const {
    std::string s;
    for (u32 t : f.lrTargets)
        if (std::binary_search(f.insns.begin(), f.insns.end(), t)) s += fmt(" case %s: goto L_%08X;", hex(t).c_str(), t);
    const std::string r = flush ? "@F@ return;" : "return;";
    return s.empty() ? r : "switch (c.lr) {" + s + " } " + r;
}

namespace {
// The registers cached in locals: GPRs (rN), FPRs (fN) and the paired singles' second lanes (pN)
struct RegClass {
    const char* ctx;  // the Ctx's array, as the emitters write it ("c.r[")
    char local;       // the locals' prefix
    const char* type;
};
constexpr RegClass kRegClasses[] = {{"c.r[", 'r', "u32"}, {"c.f[", 'f', "double"}, {"c.ps1[", 'p', "double"}};
constexpr int kClasses = int(sizeof kRegClasses / sizeof kRegClasses[0]);
int regClass(char local) {
    for (int k = 0; k < kClasses; k++)
        if (kRegClasses[k].local == local) return k;
    return -1;
}
}  // namespace

// Expands a function body's @F@ / @R@ markers with its registers in locals (see the top):
// c.r[N] becomes rN (c.f[N] fN, c.ps1[N] pN), declared in decl and loaded from the Ctx at the
// function's entry.
std::string Emitter::cacheRegisters(const std::string& body, std::string& decl) {
    std::bitset<32> used[kClasses], written[kClasses];
    // c.r[N] -> rN, c.f[N] -> fN, c.ps1[N] -> pN
    std::string b;
    b.reserve(body.size());
    for (size_t i = 0; i < body.size();) {
        bool done = false;
        if (body[i] == 'c' && i + 2 < body.size() && body[i + 1] == '.')
            for (int k = 0; k < kClasses && !done; k++) {
                const size_t len = strlen(kRegClasses[k].ctx);
                if (body.compare(i, len, kRegClasses[k].ctx) != 0) continue;
                size_t j = i + len;
                u32 n = 0;
                while (j < body.size() && isdigit((unsigned char)(body[j]))) n = n * 10 + u32(body[j++] - '0');
                if (j > i + len && j < body.size() && body[j] == ']' && n < 32) {
                    b += fmt("%c%u", kRegClasses[k].local, n);
                    used[k].set(n);
                    i = j + 1;
                    done = true;
                }
            }
        if (!done) b += body[i++];
    }
    // assignments ("rN = ", never "rN == "): the registers to flush; r1's written through
    std::string w;
    w.reserve(b.size() + b.size() / 16);
    for (size_t i = 0; i < b.size();) {
        const int k = regClass(b[i]);
        const bool start = k >= 0 && (i == 0 || !(isalnum((unsigned char)(b[i - 1])) || b[i - 1] == '_' || b[i - 1] == '.'));
        if (start && i + 1 < b.size() && isdigit((unsigned char)(b[i + 1]))) {
            size_t j = i + 1;
            u32 n = 0;
            while (j < b.size() && isdigit((unsigned char)(b[j]))) n = n * 10 + u32(b[j++] - '0');
            if (n < 32 && b.compare(j, 3, " = ") == 0 && (j + 3 >= b.size() || b[j + 3] != '=')) {
                written[k].set(n);
                if (k == 0 && n == 1) {
                    const size_t semi = b.find(';', j);
                    if (semi != std::string::npos) {
                        w.append(b, i, semi + 1 - i);
                        w += " c.r[1] = r1;";
                        i = semi + 1;
                        continue;
                    }
                }
            }
            w.append(b, i, j - i);
            i = j;
            continue;
        }
        w += b[i++];
    }
    std::string flush, reload;
    decl.clear();
    for (int k = 0; k < kClasses; k++) {
        const RegClass& rc = kRegClasses[k];
        std::string d;
        for (u32 n = 0; n < 32; n++) {
            if (written[k][n] && !(k == 0 && n == 1)) flush += fmt("%s%u] = %c%u; ", rc.ctx, n, rc.local, n);
            if (used[k][n]) {
                reload += fmt("%c%u = %s%u]; ", rc.local, n, rc.ctx, n);
                d += fmt("%s%c%u = %s%u]", d.empty() ? "" : ", ", rc.local, n, rc.ctx, n);
            }
        }
        if (!d.empty()) decl += fmt("    %s %s;\n", rc.type, d.c_str());
    }
    // markers
    std::string o;
    o.reserve(w.size() + w.size() / 4);
    for (size_t i = 0; i < w.size();) {
        if (w[i] == '@' && (w.compare(i, 3, "@F@") == 0 || w.compare(i, 3, "@R@") == 0)) {
            o += w[i + 1] == 'F' ? flush : reload;
            i += 3;
            if (i < w.size() && w[i] == ' ') i++;
            continue;
        }
        o += w[i++];
    }
    return o;
}

namespace {
// The markers left out: the Ctx throughout (--no-regcache, or a function with a jump buffer)
std::string stripMarkers(const std::string& body) {
    std::string o;
    o.reserve(body.size());
    for (size_t i = 0; i < body.size();) {
        if (body[i] == '@' && (body.compare(i, 3, "@F@") == 0 || body.compare(i, 3, "@R@") == 0)) {
            i += 3;
            if (i < body.size() && body[i] == ' ') i++;
            continue;
        }
        o += body[i++];
    }
    return o;
}
}  // namespace

// Branch condition for BO/BI (CTR decrement emitted separately).
static std::string cond(u32 bo, u32 bi) {
    std::string ctr, crs;
    if (!(bo & 4)) ctr = (bo & 2) ? "c.ctr == 0" : "c.ctr != 0";
    if (!(bo & 0x10)) {
        const u32 m = 1u << (3 - (bi & 3));
        crs = fmt((bo & 8) ? "(c.cr[%u] & %u)" : "!(c.cr[%u] & %u)", bi >> 2, m);
    }
    if (ctr.empty() && crs.empty()) return "true";
    if (ctr.empty()) return crs;
    if (crs.empty()) return ctr;
    return "(" + ctr + ") && " + crs;
}

static std::string trapCond(u32 to, const std::string& a, const std::string& b) {
    std::vector<std::string> t;
    if (to & 16) t.push_back(fmt("s32(%s) < s32(%s)", a.c_str(), b.c_str()));
    if (to & 8) t.push_back(fmt("s32(%s) > s32(%s)", a.c_str(), b.c_str()));
    if (to & 4) t.push_back(fmt("%s == %s", a.c_str(), b.c_str()));
    if (to & 2) t.push_back(fmt("u32(%s) < u32(%s)", a.c_str(), b.c_str()));
    if (to & 1) t.push_back(fmt("u32(%s) > u32(%s)", a.c_str(), b.c_str()));
    if (t.empty()) return "false";
    std::string s;
    for (size_t i = 0; i < t.size(); i++) s += (i ? " || " : "") + t[i];
    return s;
}

bool Emitter::insn(const Function& f, u32 pc, u32 w, std::string& o, bool& usesJb) const {
    const u32 D = rD(w), A = rA(w), B = rB(w), C = rC(w);
    auto line = [&](const std::string& s) { o += "    " + s + "\n"; };
    auto recIf = [&](const std::string& reg) {
        if (rc(w)) line("c.rec(" + reg + ");");
    };
    auto fpRec = [&]() {
        if (rc(w)) line("c.setcr1();");
    };
    auto branchTo = [&](u32 t, const std::string& c) {
        // intra-function goto or tail call into another entry
        const bool intra = f.labels.count(t) && std::binary_search(f.insns.begin(), f.insns.end(), t);
        std::string body;
        if (intra && t <= pc && cfg_.idleLoops.count(t)) body = fmt("@F@ idleWait(c, %s); @R@ goto L_%08X;", hex(t).c_str(), t);
        else if (intra)  // (a back-edge polls for interrupts: poll() with the registers synced around it)
            body = (t <= pc ? fmt("if (g_irqPending) [[unlikely]] { @F@ safepoint(c, %s); @R@ } ", hex(t).c_str()) : std::string()) +
                   fmt("goto L_%08X;", t);
        else body = callTo(t, pc, false) + " " + ret(f, false);
        if (c == "true") line(body);
        else line("if (" + c + ") { " + body + " }");
    };

    switch (op(w)) {
    case 3:  // twi
        line(fmt("if (%s) { @F@ trap(c, %s); @R@ }", trapCond(D, R(A), hex(u32(simm(w)))).c_str(), hex(pc).c_str()));
        return true;
    case 4:
        return ps(f, pc, w, o);
    case 7:
        line(fmt("%s = u32(s32(%s) * %d);", R(D).c_str(), R(A).c_str(), simm(w)));
        return true;
    case 8:
        line(fmt("{ u64 t = u64(~%s) + %s + 1; %s = u32(t); c.ca = u32(t >> 32); }", R(A).c_str(),
                 hex(u32(simm(w))).c_str(), R(D).c_str()));
        return true;
    case 10:
        line(fmt("c.cmpu(%u, %s, %s);", crfD(w), R(A).c_str(), hex(uimm(w)).c_str()));
        return true;
    case 11:
        line(fmt("c.cmps(%u, s32(%s), %d);", crfD(w), R(A).c_str(), simm(w)));
        return true;
    case 12:
    case 13:
        line(fmt("%s = addCarry(c, %s, %s);", R(D).c_str(), R(A).c_str(), hex(u32(simm(w))).c_str()));
        if (op(w) == 13) line("c.rec(" + R(D) + ");");
        return true;
    case 14:
        if (A == 0) line(fmt("%s = %s;", R(D).c_str(), hex(u32(simm(w))).c_str()));
        else line(fmt("%s = %s + %s;", R(D).c_str(), R(A).c_str(), hex(u32(simm(w))).c_str()));
        return true;
    case 15:
        if (A == 0) line(fmt("%s = %s;", R(D).c_str(), hex(uimm(w) << 16).c_str()));
        else line(fmt("%s = %s + %s;", R(D).c_str(), R(A).c_str(), hex(uimm(w) << 16).c_str()));
        return true;
    case 16: {
        const u32 t = bcTarget(w, pc);
        const u32 bo = BO(w), bi = BI(w);
        if (!(bo & 4)) line("c.ctr--;");
        const std::string cnd = cond(bo, bi);
        if (LK(w)) {
            line(fmt("c.lr = %s;", hex(pc + 4).c_str()));
            if (t == pc + 4) return true;  // bcl $+4: reads the PC
            if (cnd == "true") line(callTo(t, pc, true));
            else line("if (" + cnd + ") { " + callTo(t, pc, false) + " }");
            if (cfg_.saveCtx.count(t)) usesJb = true;
            return true;
        }
        branchTo(t, cnd);
        return true;
    }
    case 17:
        line(fmt("@F@ sc(c, %s); @R@", hex(pc).c_str()));
        return true;
    case 18: {
        const u32 t = bTarget(w, pc);
        if (LK(w)) {
            line(fmt("c.lr = %s;", hex(pc + 4).c_str()));
            line(callTo(t, pc, true));
            if (cfg_.saveCtx.count(t)) usesJb = true;
            return true;
        }
        branchTo(t, "true");
        return true;
    }
    case 19:
        switch (xo10(w)) {
        case 0:  // mcrf
            line(fmt("c.cr[%u] = c.cr[%u];", crfD(w), crfS(w)));
            return true;
        case 16: {  // bclr
            const u32 bo = BO(w), bi = BI(w);
            if (!(bo & 4)) line("c.ctr--;");
            const std::string cnd = cond(bo, bi);
            if (LK(w)) {
                line(fmt("{ u32 t = c.lr; c.lr = %s; if (%s) { @F@ dispatch(c, t); @R@ } }", hex(pc + 4).c_str(), cnd.c_str()));
                return true;
            }
            if (cnd == "true") line(ret(f));
            else line("if (" + cnd + ") { " + ret(f) + " }");
            return true;
        }
        case 528: {  // bcctr
            const u32 bo = BO(w), bi = BI(w);
            const std::string cnd = cond(bo | 4, bi);
            if (LK(w)) {
                line(fmt("c.lr = %s;", hex(pc + 4).c_str()));
                if (cnd == "true") line("@F@ dispatch(c, c.ctr); @R@");
                else line("if (" + cnd + ") { @F@ dispatch(c, c.ctr); @R@ }");
                return true;
            }
            auto it = f.tables.find(pc);
            if (it != f.tables.end() && cnd == "true") {
                std::string s = "switch (c.ctr) {";
                std::set<u32> done;
                for (u32 t : it->second.targets) {
                    if (!done.insert(t).second) continue;
                    s += fmt(" case %s: goto L_%08X;", hex(t).c_str(), t);
                }
                s += " default: @F@ dispatch(c, c.ctr); @R@ " + ret(f, false) + " }";
                line(s);
                return true;
            }
            if (cnd == "true") line("@F@ dispatch(c, c.ctr); @R@ " + ret(f, false));
            else line("if (" + cnd + ") { @F@ dispatch(c, c.ctr); @R@ " + ret(f, false) + " }");
            return true;
        }
        case 50:
            line(fmt("@F@ rfi(c, %s);", hex(pc).c_str()));
            return true;
        case 150:  // isync
            return true;
        case 33: line(fmt("c.setcrbit(%u, !(c.crbit(%u) | c.crbit(%u)));", D, A, B)); return true;
        case 129: line(fmt("c.setcrbit(%u, c.crbit(%u) & !c.crbit(%u));", D, A, B)); return true;
        case 193: line(fmt("c.setcrbit(%u, c.crbit(%u) ^ c.crbit(%u));", D, A, B)); return true;
        case 225: line(fmt("c.setcrbit(%u, !(c.crbit(%u) & c.crbit(%u)));", D, A, B)); return true;
        case 257: line(fmt("c.setcrbit(%u, c.crbit(%u) & c.crbit(%u));", D, A, B)); return true;
        case 289: line(fmt("c.setcrbit(%u, c.crbit(%u) == c.crbit(%u));", D, A, B)); return true;
        case 417: line(fmt("c.setcrbit(%u, c.crbit(%u) | !c.crbit(%u));", D, A, B)); return true;
        case 449: line(fmt("c.setcrbit(%u, c.crbit(%u) | c.crbit(%u));", D, A, B)); return true;
        }
        return false;
    case 20: {
        const u32 m = rotMask(C, (w >> 1) & 31);
        line(fmt("%s = (rotl(%s, %u) & %s) | (%s & %s);", R(A).c_str(), R(D).c_str(), B, hex(m).c_str(), R(A).c_str(),
                 hex(~m).c_str()));
        recIf(R(A));
        return true;
    }
    case 21: {
        const u32 m = rotMask(C, (w >> 1) & 31);
        if (B == 0) line(fmt("%s = %s & %s;", R(A).c_str(), R(D).c_str(), hex(m).c_str()));
        else line(fmt("%s = rotl(%s, %u) & %s;", R(A).c_str(), R(D).c_str(), B, hex(m).c_str()));
        recIf(R(A));
        return true;
    }
    case 23: {
        const u32 m = rotMask(C, (w >> 1) & 31);
        line(fmt("%s = rotl(%s, %s) & %s;", R(A).c_str(), R(D).c_str(), R(B).c_str(), hex(m).c_str()));
        recIf(R(A));
        return true;
    }
    case 24:
        if (A == 0 && D == 0 && uimm(w) == 0) return true;  // nop
        line(fmt("%s = %s | %s;", R(A).c_str(), R(D).c_str(), hex(uimm(w)).c_str()));
        return true;
    case 25: line(fmt("%s = %s | %s;", R(A).c_str(), R(D).c_str(), hex(uimm(w) << 16).c_str())); return true;
    case 26: line(fmt("%s = %s ^ %s;", R(A).c_str(), R(D).c_str(), hex(uimm(w)).c_str())); return true;
    case 27: line(fmt("%s = %s ^ %s;", R(A).c_str(), R(D).c_str(), hex(uimm(w) << 16).c_str())); return true;
    case 28:
        line(fmt("%s = %s & %s;", R(A).c_str(), R(D).c_str(), hex(uimm(w)).c_str()));
        line("c.rec(" + R(A) + ");");
        return true;
    case 29:
        line(fmt("%s = %s & %s;", R(A).c_str(), R(D).c_str(), hex(uimm(w) << 16).c_str()));
        line("c.rec(" + R(A) + ");");
        return true;
    case 31:
        return op31(pc, w, o);
    // --- integer loads/stores (D-form) ---
    case 32: line(fmt("%s = rd32(%s);", R(D).c_str(), eaD(w).c_str())); return true;
    case 34: line(fmt("%s = rd8(%s);", R(D).c_str(), eaD(w).c_str())); return true;
    case 40: line(fmt("%s = rd16(%s);", R(D).c_str(), eaD(w).c_str())); return true;
    case 42: line(fmt("%s = u32(s32(s16(rd16(%s))));", R(D).c_str(), eaD(w).c_str())); return true;
    case 33: case 35: case 41: case 43: {
        const char* ld = op(w) == 33 ? "rd32(ea)" : op(w) == 35 ? "rd8(ea)" : op(w) == 41 ? "rd16(ea)" : "u32(s32(s16(rd16(ea))))";
        line(fmt("{ u32 ea = %s + %s; %s = %s; %s = ea; }", R(A).c_str(), hex(u32(simm(w))).c_str(), R(D).c_str(), ld,
                 R(A).c_str()));
        return true;
    }
    case 36: line(fmt("wr32(%s, %s);", eaD(w).c_str(), R(D).c_str())); return true;
    case 38: line(fmt("wr8(%s, %s);", eaD(w).c_str(), R(D).c_str())); return true;
    case 44: line(fmt("wr16(%s, %s);", eaD(w).c_str(), R(D).c_str())); return true;
    case 37: case 39: case 45: {
        const char* st = op(w) == 37 ? "wr32" : op(w) == 39 ? "wr8" : "wr16";
        line(fmt("{ u32 ea = %s + %s; %s(ea, %s); %s = ea; }", R(A).c_str(), hex(u32(simm(w))).c_str(), st, R(D).c_str(),
                 R(A).c_str()));
        return true;
    }
    case 46: {  // lmw
        std::string s = fmt("{ u32 ea = %s;", eaD(w).c_str());
        for (u32 r = D; r < 32; r++) s += fmt(" c.r[%u] = rd32(ea + %u);", r, (r - D) * 4);
        line(s + " }");
        return true;
    }
    case 47: {  // stmw
        std::string s = fmt("{ u32 ea = %s;", eaD(w).c_str());
        for (u32 r = D; r < 32; r++) s += fmt(" wr32(ea + %u, c.r[%u]);", (r - D) * 4, r);
        line(s + " }");
        return true;
    }
    // --- FP loads/stores ---
    case 48: line(fmt("%s = %s = s2d(rd32(%s));", F(D).c_str(), P(D).c_str(), eaD(w).c_str())); return true;
    case 49:
        line(fmt("{ u32 ea = %s + %s; %s = %s = s2d(rd32(ea)); %s = ea; }", R(A).c_str(), hex(u32(simm(w))).c_str(),
                 F(D).c_str(), P(D).c_str(), R(A).c_str()));
        return true;
    case 50: line(fmt("%s = bdbl(rd64(%s));", F(D).c_str(), eaD(w).c_str())); return true;
    case 51:
        line(fmt("{ u32 ea = %s + %s; %s = bdbl(rd64(ea)); %s = ea; }", R(A).c_str(), hex(u32(simm(w))).c_str(),
                 F(D).c_str(), R(A).c_str()));
        return true;
    case 52: line(fmt("wr32(%s, d2s(%s));", eaD(w).c_str(), F(D).c_str())); return true;
    case 53:
        line(fmt("{ u32 ea = %s + %s; wr32(ea, d2s(%s)); %s = ea; }", R(A).c_str(), hex(u32(simm(w))).c_str(),
                 F(D).c_str(), R(A).c_str()));
        return true;
    case 54: line(fmt("wr64(%s, dbits(%s));", eaD(w).c_str(), F(D).c_str())); return true;
    case 55:
        line(fmt("{ u32 ea = %s + %s; wr64(ea, dbits(%s)); %s = ea; }", R(A).c_str(), hex(u32(simm(w))).c_str(),
                 F(D).c_str(), R(A).c_str()));
        return true;
    case 56: case 57: case 60: case 61: {  // psq_l / psq_lu / psq_st / psq_stu
        s32 d = s32(w & 0xFFF);
        if (d & 0x800) d -= 0x1000;
        const u32 W = (w >> 15) & 1, I = (w >> 12) & 7;
        const bool upd = op(w) == 57 || op(w) == 61;
        const bool st = op(w) >= 60;
        std::string ea = A == 0 && !upd ? hex(u32(d)) : fmt("%s + %s", R(A).c_str(), hex(u32(d)).c_str());
        line(psq(st, D, ea, W, I, upd ? " " + R(A) + " = ea;" : ""));
        return true;
    }
    case 59:
        return fp59(w, o);
    case 63:
        return fp63(w, o);
    }
    return false;
}

bool Emitter::op31(u32 pc, u32 w, std::string& o) const {
    const u32 D = rD(w), A = rA(w), B = rB(w);
    auto line = [&](const std::string& s) { o += "    " + s + "\n"; };
    auto rec = [&](const std::string& r) {
        if (rc(w)) line("c.rec(" + r + ");");
    };
    const std::string rd = R(D), ra = R(A), rb = R(B);
    // XO-form arithmetic (OE in bit 10)
    const u32 x9 = xo9(w);
    const bool ovf = oe(w);
    auto arith = [&](const std::string& expr, bool ovAdd, const std::string& oa, const std::string& ob) {
        if (ovf && ovAdd) {
            line(fmt("{ u32 a_ = %s, b_ = %s; u32 r_ = %s; addOv(c, a_, b_, r_); %s = r_; }", oa.c_str(), ob.c_str(),
                     expr.c_str(), rd.c_str()));
        } else {
            line(rd + " = " + expr + ";");
        }
        rec(rd);
    };
    switch (x9) {
    case 266: arith(ovf ? "a_ + b_" : ra + " + " + rb, true, ra, rb); return true;           // add
    case 10:  line(fmt("%s = addCarry(c, %s, %s);", rd.c_str(), ra.c_str(), rb.c_str())); rec(rd); return true;  // addc
    case 138: line(fmt("%s = addeCarry(c, %s, %s);", rd.c_str(), ra.c_str(), rb.c_str())); rec(rd); return true; // adde
    case 234: line(fmt("%s = addeCarry(c, %s, 0xFFFFFFFFu);", rd.c_str(), ra.c_str())); rec(rd); return true;   // addme
    case 202: line(fmt("%s = addeCarry(c, %s, 0);", rd.c_str(), ra.c_str())); rec(rd); return true;             // addze
    case 40:  arith(ovf ? "a_ + b_ + 1u" : rb + " - " + ra, true, "~" + ra, rb); return true;  // subf
    case 8:   line(fmt("{ u64 t = u64(~%s) + %s + 1; %s = u32(t); c.ca = u32(t >> 32); }", ra.c_str(), rb.c_str(), rd.c_str())); rec(rd); return true;  // subfc
    case 136: line(fmt("%s = addeCarry(c, ~%s, %s);", rd.c_str(), ra.c_str(), rb.c_str())); rec(rd); return true;  // subfe
    case 232: line(fmt("%s = addeCarry(c, ~%s, 0xFFFFFFFFu);", rd.c_str(), ra.c_str())); rec(rd); return true;    // subfme
    case 200: line(fmt("%s = addeCarry(c, ~%s, 0);", rd.c_str(), ra.c_str())); rec(rd); return true;              // subfze
    case 104:  // neg
        if (ovf) line(fmt("c.ov = %s == 0x80000000u; c.so |= c.ov;", ra.c_str()));
        line(fmt("%s = 0u - %s;", rd.c_str(), ra.c_str()));
        rec(rd);
        return true;
    case 235:  // mullw
        if (ovf) line(fmt("{ s64 p = s64(s32(%s)) * s32(%s); c.ov = p != s32(p); c.so |= c.ov; }", ra.c_str(), rb.c_str()));
        line(fmt("%s = u32(s32(%s) * s32(%s));", rd.c_str(), ra.c_str(), rb.c_str()));
        rec(rd);
        return true;
    case 75: line(fmt("%s = u32((s64(s32(%s)) * s32(%s)) >> 32);", rd.c_str(), ra.c_str(), rb.c_str())); rec(rd); return true;
    case 11: line(fmt("%s = u32((u64(%s) * %s) >> 32);", rd.c_str(), ra.c_str(), rb.c_str())); rec(rd); return true;
    case 491:
        if (ovf) line(fmt("c.ov = %s == 0 || (%s == 0x80000000u && %s == 0xFFFFFFFFu); c.so |= c.ov;", rb.c_str(), ra.c_str(), rb.c_str()));
        line(fmt("%s = divw(s32(%s), s32(%s));", rd.c_str(), ra.c_str(), rb.c_str()));
        rec(rd);
        return true;
    case 459:
        if (ovf) line(fmt("c.ov = %s == 0; c.so |= c.ov;", rb.c_str()));
        line(fmt("%s = divwu(%s, %s);", rd.c_str(), ra.c_str(), rb.c_str()));
        rec(rd);
        return true;
    }
    // X-form: rS = bits 21-25, rA = destination for logical ops
    const std::string rs = R(D);
    switch (xo10(w)) {
    case 0: line(fmt("c.cmps(%u, s32(%s), s32(%s));", crfD(w), ra.c_str(), rb.c_str())); return true;
    case 32: line(fmt("c.cmpu(%u, %s, %s);", crfD(w), ra.c_str(), rb.c_str())); return true;
    case 4:
        if (D == 31) line(fmt("@F@ trap(c, %s); @R@", hex(pc).c_str()));
        else line(fmt("if (%s) { @F@ trap(c, %s); @R@ }", trapCond(D, ra, rb).c_str(), hex(pc).c_str()));
        return true;
    case 19: line(rd + " = c.getcr();"); return true;
    case 144: line(fmt("c.mtcrf(0x%02X, %s);", (w >> 12) & 0xFF, rs.c_str())); return true;
    case 512: line(fmt("c.cr[%u] = u8((c.getxer() >> 28) & 15); c.so = c.ov = c.ca = 0;", crfD(w))); return true;
    case 20: line(fmt("{ u32 ea = %s; c.resvAddr = ea; %s = rd32(ea); }", eaX(w).c_str(), rd.c_str())); return true;
    case 150: line(fmt("{ u32 ea = %s; wr32(ea, %s); c.cr[0] = u8(2 | c.so); }", eaX(w).c_str(), rs.c_str())); return true;
    // indexed loads/stores
    case 23: line(fmt("%s = rd32(%s);", rd.c_str(), eaX(w).c_str())); return true;
    case 87: line(fmt("%s = rd8(%s);", rd.c_str(), eaX(w).c_str())); return true;
    case 279: line(fmt("%s = rd16(%s);", rd.c_str(), eaX(w).c_str())); return true;
    case 343: line(fmt("%s = u32(s32(s16(rd16(%s))));", rd.c_str(), eaX(w).c_str())); return true;
    case 534: line(fmt("%s = rd32r(%s);", rd.c_str(), eaX(w).c_str())); return true;
    case 790: line(fmt("%s = rd16r(%s);", rd.c_str(), eaX(w).c_str())); return true;
    case 55: case 119: case 311: case 375: {
        const char* ld = xo10(w) == 55 ? "rd32(ea)" : xo10(w) == 119 ? "rd8(ea)" : xo10(w) == 311 ? "rd16(ea)" : "u32(s32(s16(rd16(ea))))";
        line(fmt("{ u32 ea = %s + %s; %s = %s; %s = ea; }", ra.c_str(), rb.c_str(), rd.c_str(), ld, ra.c_str()));
        return true;
    }
    case 151: line(fmt("wr32(%s, %s);", eaX(w).c_str(), rs.c_str())); return true;
    case 215: line(fmt("wr8(%s, %s);", eaX(w).c_str(), rs.c_str())); return true;
    case 407: line(fmt("wr16(%s, %s);", eaX(w).c_str(), rs.c_str())); return true;
    case 662: line(fmt("wr32r(%s, %s);", eaX(w).c_str(), rs.c_str())); return true;
    case 918: line(fmt("wr16r(%s, %s);", eaX(w).c_str(), rs.c_str())); return true;
    case 183: case 247: case 439: {
        const char* st = xo10(w) == 183 ? "wr32" : xo10(w) == 247 ? "wr8" : "wr16";
        line(fmt("{ u32 ea = %s + %s; %s(ea, %s); %s = ea; }", ra.c_str(), rb.c_str(), st, rs.c_str(), ra.c_str()));
        return true;
    }
    case 535: line(fmt("%s = %s = s2d(rd32(%s));", F(D).c_str(), P(D).c_str(), eaX(w).c_str())); return true;
    case 567: line(fmt("{ u32 ea = %s + %s; %s = %s = s2d(rd32(ea)); %s = ea; }", ra.c_str(), rb.c_str(), F(D).c_str(), P(D).c_str(), ra.c_str())); return true;
    case 599: line(fmt("%s = bdbl(rd64(%s));", F(D).c_str(), eaX(w).c_str())); return true;
    case 631: line(fmt("{ u32 ea = %s + %s; %s = bdbl(rd64(ea)); %s = ea; }", ra.c_str(), rb.c_str(), F(D).c_str(), ra.c_str())); return true;
    case 663: line(fmt("wr32(%s, d2s(%s));", eaX(w).c_str(), F(D).c_str())); return true;
    case 695: line(fmt("{ u32 ea = %s + %s; wr32(ea, d2s(%s)); %s = ea; }", ra.c_str(), rb.c_str(), F(D).c_str(), ra.c_str())); return true;
    case 727: line(fmt("wr64(%s, dbits(%s));", eaX(w).c_str(), F(D).c_str())); return true;
    case 759: line(fmt("{ u32 ea = %s + %s; wr64(ea, dbits(%s)); %s = ea; }", ra.c_str(), rb.c_str(), F(D).c_str(), ra.c_str())); return true;
    case 983: line(fmt("wr32(%s, u32(dbits(%s)));", eaX(w).c_str(), F(D).c_str())); return true;
    // (string loads and stores address registers by number: through the Ctx)
    case 597: line(fmt("@F@ lswi(c, %u, %s, %u); @R@", D, A ? R(A).c_str() : "0u", B ? B : 32)); return true;
    case 725: line(fmt("@F@ stswi(c, %u, %s, %u); @R@", D, A ? R(A).c_str() : "0u", B ? B : 32)); return true;
    case 533: line(fmt("@F@ lswi(c, %u, %s, c.xerBytes); @R@", D, eaX(w).c_str())); return true;
    case 661: line(fmt("@F@ stswi(c, %u, %s, c.xerBytes); @R@", D, eaX(w).c_str())); return true;
    // logical / shifts (dest rA)
    case 28: line(fmt("%s = %s & %s;", ra.c_str(), rs.c_str(), rb.c_str())); rec(ra); return true;
    case 60: line(fmt("%s = %s & ~%s;", ra.c_str(), rs.c_str(), rb.c_str())); rec(ra); return true;
    case 444:
        if (D == B) line(fmt("%s = %s;", ra.c_str(), rs.c_str()));
        else line(fmt("%s = %s | %s;", ra.c_str(), rs.c_str(), rb.c_str()));
        rec(ra);
        return true;
    case 412: line(fmt("%s = %s | ~%s;", ra.c_str(), rs.c_str(), rb.c_str())); rec(ra); return true;
    case 316: line(fmt("%s = %s ^ %s;", ra.c_str(), rs.c_str(), rb.c_str())); rec(ra); return true;
    case 476: line(fmt("%s = ~(%s & %s);", ra.c_str(), rs.c_str(), rb.c_str())); rec(ra); return true;
    case 124: line(fmt("%s = ~(%s | %s);", ra.c_str(), rs.c_str(), rb.c_str())); rec(ra); return true;
    case 284: line(fmt("%s = ~(%s ^ %s);", ra.c_str(), rs.c_str(), rb.c_str())); rec(ra); return true;
    case 24: line(fmt("%s = slw(%s, %s);", ra.c_str(), rs.c_str(), rb.c_str())); rec(ra); return true;
    case 536: line(fmt("%s = srw(%s, %s);", ra.c_str(), rs.c_str(), rb.c_str())); rec(ra); return true;
    case 792: line(fmt("%s = sraw(c, %s, %s);", ra.c_str(), rs.c_str(), rb.c_str())); rec(ra); return true;
    case 824: line(fmt("%s = srawi(c, %s, %u);", ra.c_str(), rs.c_str(), B)); rec(ra); return true;
    case 26: line(fmt("%s = cntlzw(%s);", ra.c_str(), rs.c_str())); rec(ra); return true;
    case 954: line(fmt("%s = u32(s32(s8(%s)));", ra.c_str(), rs.c_str())); rec(ra); return true;
    case 922: line(fmt("%s = u32(s32(s16(%s)));", ra.c_str(), rs.c_str())); rec(ra); return true;
    // system
    case 83: line(rd + " = c.msr;"); return true;
    case 146: line(fmt("@F@ mtmsr(c, %s, %s); @R@", rs.c_str(), hex(pc).c_str())); return true;  // (may take an interrupt)
    case 210: line(fmt("mtsr(c, %u, %s);", A & 15, rs.c_str())); return true;
    case 242: line(fmt("mtsr(c, %s >> 28, %s);", rb.c_str(), rs.c_str())); return true;
    case 595: line(fmt("%s = mfsr(c, %u);", rd.c_str(), A & 15)); return true;
    case 659: line(fmt("%s = mfsr(c, %s >> 28);", rd.c_str(), rb.c_str())); return true;
    case 339: {
        const u32 s = spr(w);
        if (s == 8) line(rd + " = c.lr;");
        else if (s == 9) line(rd + " = c.ctr;");
        else if (s == 1) line(rd + " = c.getxer();");
        else if (s >= 912 && s <= 919) line(fmt("%s = c.gqr[%u];", rd.c_str(), s - 912));
        else line(fmt("%s = mfspr(c, %u);", rd.c_str(), s));
        return true;
    }
    case 467: {
        const u32 s = spr(w);
        if (s == 8) line("c.lr = " + rs + ";");
        else if (s == 9) line("c.ctr = " + rs + ";");
        else if (s == 1) line("c.setxer(" + rs + ");");
        else if (s >= 912 && s <= 919) line(fmt("c.gqr[%u] = %s;", s - 912, rs.c_str()));
        else line(fmt("mtspr(c, %u, %s);", s, rs.c_str()));
        return true;
    }
    case 371: line(fmt("%s = mftb(c, %u);", rd.c_str(), spr(w))); return true;
    case 54: case 86: case 278: case 246: case 566: case 598: case 854:
        return true;  // dcbst dcbf dcbt dcbtst tlbsync sync eieio
    case 306: line(fmt("tlbie(c, %s);", rb.c_str())); return true;
    case 470: line(fmt("dcbi(c, %s);", eaX(w).c_str())); return true;
    case 982: line(fmt("icbi(c, %s);", eaX(w).c_str())); return true;
    case 1014: line(fmt("dcbz(c, %s);", eaX(w).c_str())); return true;
    }
    return false;
}

bool Emitter::fp59(u32 w, std::string& o) const {
    const u32 D = rD(w), A = rA(w), B = rB(w), C = rC(w);
    auto line = [&](const std::string& s) { o += "    " + s + "\n"; };
    std::string e;
    switch (xo5(w)) {
    case 18: e = fmt("%s / %s", F(A).c_str(), F(B).c_str()); break;
    case 20: e = fmt("%s - %s", F(A).c_str(), F(B).c_str()); break;
    case 21: e = fmt("%s + %s", F(A).c_str(), F(B).c_str()); break;
    case 22: e = fmt("__builtin_sqrt(%s)", F(B).c_str()); break;
    case 24: line(fmt("%s = %s = fres(%s);", F(D).c_str(), P(D).c_str(), F(B).c_str())); goto done;
    case 25: e = fmt("%s * %s", F(A).c_str(), F(C).c_str()); break;
    case 28: e = fmt("fma_(%s, %s, -%s)", F(A).c_str(), F(C).c_str(), F(B).c_str()); break;
    case 29: e = fmt("fma_(%s, %s, %s)", F(A).c_str(), F(C).c_str(), F(B).c_str()); break;
    case 30: e = fmt("-fma_(%s, %s, -%s)", F(A).c_str(), F(C).c_str(), F(B).c_str()); break;
    case 31: e = fmt("-fma_(%s, %s, %s)", F(A).c_str(), F(C).c_str(), F(B).c_str()); break;
    default: return false;
    }
    line(fmt("%s = %s = rsingle(%s);", F(D).c_str(), P(D).c_str(), e.c_str()));
done:
    if (rc(w)) line("c.setcr1();");
    return true;
}

bool Emitter::fp63(u32 w, std::string& o) const {
    const u32 D = rD(w), A = rA(w), B = rB(w), C = rC(w);
    auto line = [&](const std::string& s) { o += "    " + s + "\n"; };
    auto fin = [&]() {
        if (rc(w)) line("c.setcr1();");
        return true;
    };
    switch (xo5(w)) {
    case 18: line(fmt("%s = %s / %s;", F(D).c_str(), F(A).c_str(), F(B).c_str())); return fin();
    case 20: line(fmt("%s = %s - %s;", F(D).c_str(), F(A).c_str(), F(B).c_str())); return fin();
    case 21: line(fmt("%s = %s + %s;", F(D).c_str(), F(A).c_str(), F(B).c_str())); return fin();
    case 22: line(fmt("%s = __builtin_sqrt(%s);", F(D).c_str(), F(B).c_str())); return fin();
    case 23: line(fmt("%s = fsel(%s, %s, %s);", F(D).c_str(), F(A).c_str(), F(C).c_str(), F(B).c_str())); return fin();
    case 25: line(fmt("%s = %s * %s;", F(D).c_str(), F(A).c_str(), F(C).c_str())); return fin();
    case 26: line(fmt("%s = frsqrte(%s);", F(D).c_str(), F(B).c_str())); return fin();
    case 28: line(fmt("%s = fma_(%s, %s, -%s);", F(D).c_str(), F(A).c_str(), F(C).c_str(), F(B).c_str())); return fin();
    case 29: line(fmt("%s = fma_(%s, %s, %s);", F(D).c_str(), F(A).c_str(), F(C).c_str(), F(B).c_str())); return fin();
    case 30: line(fmt("%s = -fma_(%s, %s, -%s);", F(D).c_str(), F(A).c_str(), F(C).c_str(), F(B).c_str())); return fin();
    case 31: line(fmt("%s = -fma_(%s, %s, %s);", F(D).c_str(), F(A).c_str(), F(C).c_str(), F(B).c_str())); return fin();
    }
    switch (xo10(w)) {
    case 0: case 32: line(fmt("c.fcmp(%u, %s, %s);", crfD(w), F(A).c_str(), F(B).c_str())); return true;
    case 12: line(fmt("%s = %s = rsingle(%s);", F(D).c_str(), P(D).c_str(), F(B).c_str())); return fin();
    case 14: line(fmt("%s = ctiwBits(fctiw(c, %s, false));", F(D).c_str(), F(B).c_str())); return fin();
    case 15: line(fmt("%s = ctiwBits(fctiw(c, %s, true));", F(D).c_str(), F(B).c_str())); return fin();
    case 38: line(fmt("c.fpscr |= 0x%08Xu;", 0x80000000u >> D)); return fin();
    case 70: line(fmt("c.fpscr &= ~0x%08Xu;", 0x80000000u >> D)); return fin();
    case 134: {
        const u32 sh = 28 - 4 * crfD(w);
        line(fmt("c.fpscr = (c.fpscr & ~0x%08Xu) | 0x%08Xu;", 0xFu << sh, ((w >> 12) & 0xF) << sh));
        return fin();
    }
    case 711: {
        const u32 fm = (w >> 17) & 0xFF;
        u32 m = 0;
        for (int i = 0; i < 8; i++)
            if (fm & (0x80u >> i)) m |= 0xF0000000u >> (4 * i);
        line(fmt("c.fpscr = (c.fpscr & ~0x%08Xu) | (u32(dbits(%s)) & 0x%08Xu);", m, F(B).c_str(), m));
        return fin();
    }
    case 583: line(fmt("%s = bdbl(0xFFF8000000000000ull | c.fpscr);", F(D).c_str())); return fin();
    case 64: line(fmt("c.cr[%u] = u8((c.fpscr >> %u) & 15);", crfD(w), 28 - 4 * crfS(w))); return true;
    case 40: line(fmt("%s = fneg_(%s);", F(D).c_str(), F(B).c_str())); return fin();
    case 72: line(fmt("%s = %s;", F(D).c_str(), F(B).c_str())); return fin();
    case 136: line(fmt("%s = fnabs_(%s);", F(D).c_str(), F(B).c_str())); return fin();
    case 264: line(fmt("%s = fabs_(%s);", F(D).c_str(), F(B).c_str())); return fin();
    }
    return false;
}

bool Emitter::ps(const Function&, u32 pc, u32 w, std::string& o) const {
    (void)pc;
    const u32 D = rD(w), A = rA(w), B = rB(w), C = rC(w);
    auto line = [&](const std::string& s) { o += "    " + s + "\n"; };
    auto fin = [&]() {
        if (rc(w)) line("c.setcr1();");
        return true;
    };
    // two lanes computed from temporaries (operands may alias the destination)
    auto lanes = [&](const std::string& e0, const std::string& e1, bool round) {
        const char* rs = round ? "rsingle" : "";
        line(fmt("{ double a0 = %s, a1 = %s, b0 = %s, b1 = %s, c0 = %s, c1 = %s; (void)a0; (void)a1; (void)b0; (void)b1; (void)c0; (void)c1; "
                 "%s = %s(%s); %s = %s(%s); }",
                 F(A).c_str(), P(A).c_str(), F(B).c_str(), P(B).c_str(), F(C).c_str(), P(C).c_str(), F(D).c_str(), rs,
                 e0.c_str(), P(D).c_str(), rs, e1.c_str()));
        return fin();
    };
    switch (xo10(w)) {
    case 0: case 32: line(fmt("c.fcmp(%u, %s, %s);", crfD(w), F(A).c_str(), F(B).c_str())); return true;
    case 64: case 96: line(fmt("c.fcmp(%u, %s, %s);", crfD(w), P(A).c_str(), P(B).c_str())); return true;
    case 40: return lanes("fneg_(b0)", "fneg_(b1)", false);
    case 72: return lanes("b0", "b1", false);
    case 136: return lanes("fnabs_(b0)", "fnabs_(b1)", false);
    case 264: return lanes("fabs_(b0)", "fabs_(b1)", false);
    case 528: return lanes("a0", "b0", false);
    case 560: return lanes("a0", "b1", false);
    case 592: return lanes("a1", "b0", false);
    case 624: return lanes("a1", "b1", false);
    case 1014: line(fmt("dcbzl(c, %s);", eaX(w).c_str())); return true;
    }
    switch (xo5(w)) {
    case 10: return lanes("rsingle(a0 + b1)", "c1", false);
    case 11: return lanes("c0", "rsingle(a0 + b1)", false);
    case 12: return lanes("a0 * c0", "a1 * c0", true);
    case 13: return lanes("a0 * c1", "a1 * c1", true);
    case 14: return lanes("fma_(a0, c0, b0)", "fma_(a1, c0, b1)", true);
    case 15: return lanes("fma_(a0, c1, b0)", "fma_(a1, c1, b1)", true);
    case 18: return lanes("a0 / b0", "a1 / b1", true);
    case 20: return lanes("a0 - b0", "a1 - b1", true);
    case 21: return lanes("a0 + b0", "a1 + b1", true);
    case 23: return lanes("fsel(a0, c0, b0)", "fsel(a1, c1, b1)", false);
    case 24: return lanes("fres(b0)", "fres(b1)", false);
    case 25: return lanes("a0 * c0", "a1 * c1", true);
    case 26: return lanes("frsqrte(b0)", "frsqrte(b1)", true);
    case 28: return lanes("fma_(a0, c0, -b0)", "fma_(a1, c1, -b1)", true);
    case 29: return lanes("fma_(a0, c0, b0)", "fma_(a1, c1, b1)", true);
    case 30: return lanes("-fma_(a0, c0, -b0)", "-fma_(a1, c1, -b1)", true);
    case 31: return lanes("-fma_(a0, c0, b0)", "-fma_(a1, c1, b1)", true);
    }
    const u32 x6 = (w >> 1) & 0x3F;
    if (x6 == 6 || x6 == 7 || x6 == 38 || x6 == 39) {
        const bool st = x6 & 1, upd = x6 >= 38;
        const u32 W = (w >> 10) & 1, I = (w >> 7) & 7;
        std::string ea = upd ? fmt("%s + %s", R(A).c_str(), R(B).c_str()) : eaX(w);
        line(psq(st, D, ea, W, I, upd ? " " + R(A) + " = ea;" : ""));
        return true;
    }
    return false;
}

void Emitter::function(const Function& f, std::string& o, const std::string& name, size_t index) const {
    std::string body;
    bool usesJb = false;
    const bool needEntryGoto = !f.insns.empty() && f.insns.front() != f.entry;
    for (size_t i = 0; i < f.insns.size(); i++) {
        const u32 pc = f.insns[i];
        const u32 w = img_.word(pc);
        if (f.labels.count(pc) || (needEntryGoto && pc == f.entry)) body += fmt("L_%08X:\n", pc);
        body += fmt("    // %08X: %08X\n", pc, w);
        if (!insn(f, pc, w, body, usesJb)) body += fmt("    @F@ illegal(c, %s, %s);\n", hex(pc).c_str(), hex(w).c_str());
        if (f.tailEntries.count(pc)) body += fmt("    %s %s\n", callTo(pc + 4, pc, false).c_str(), ret(f, false).c_str());
    }
    body += "    @F@\n";  // (falling off the end: a return)
    std::string decl;
    // A jump buffer (OSSaveContext's caller) keeps the Ctx: locals would not survive its second return.
    body = regCache_ && !usesJb ? cacheRegisters(body, decl) : stripMarkers(body);
    o += "void " + name + "(Ctx& c) {\n";
    // the function's flag (g_fnFlags, its index in the table): traced (R2_TRACE, R2_LOGFN, the
    // watchdog) or its code changed by a mod or on the disc (code_patch.cpp) - then the runtime
    // may run it in the interpreter instead, from the code in guest memory
    o += fmt("    if (g_fnFlags[%zu]) [[unlikely]] {\n        if (fnEntry(c, %s, %zu)) return;\n    }\n", index,
             hex(f.entry).c_str(), index);
    if (usesJb) o += "    JmpBuf jb;\n";
    o += decl;
    if (needEntryGoto) o += fmt("    goto L_%08X;\n", f.entry);
    o += body;
    o += "}\n\n";
}

bool Emitter::write(const std::string& outDir, int files) {
    std::vector<const Function*> list;
    for (auto& [e, f] : an_.funcs) list.push_back(&f);

    // header: the hooks (hle_<name>, src/runtime) are shared by every release; the release's own
    // code and its functions' flags live in namespace rt::<release> (one program holds several)
    const std::string& region = cfg_.region;
    {
        std::string h = "// Generated by mgsrecomp. Do not edit.\n#pragma once\n#include \"ctx.h\"\n\nnamespace rt {\n";
        for (auto& [a, n] : cfg_.hooks) h += "void hle_" + n + "(Ctx& c);\n";
        h += "namespace " + region + " {\nextern RT_LOCAL u8 g_fnFlags[];\n";  // (ctx.h: one load on Android)
        for (auto* f : list) {
            h += "void " + fn(f->entry) + "(Ctx& c);";
            if (auto it = cfg_.names.find(f->entry); it != cfg_.names.end()) h += "  // " + it->second;
            h += "\n";
            if (cfg_.hooks.count(f->entry)) h += "void " + fn(f->entry) + "_orig(Ctx& c);\n";
        }
        h += "}  // namespace " + region + "\n}  // namespace rt\n";
        if (!writeFile(outDir + "/funcs.h", h)) return false;
    }
    // bodies, split by instruction count
    size_t total = 0;
    for (auto* f : list) total += f->insns.size();
    const size_t per = total / size_t(files) + 1;
    int file = 0;
    size_t acc = 0;
    std::string o;
    auto flush = [&]() -> bool {
        if (o.empty()) return true;
        std::string full = "// Generated by mgsrecomp. Do not edit.\n#include \"funcs.h\"\n\nnamespace rt::" + region + " {\n\n" + o +
                           "}  // namespace rt::" + region + "\n";
        o.clear();
        return writeFile(outDir + fmt("/code_%03d.cpp", file++), full);
    };
    for (size_t index = 0; index < list.size(); index++) {
        const Function* f = list[index];
        if (auto it = cfg_.hooks.find(f->entry); it != cfg_.hooks.end()) {
            o += "void " + fn(f->entry) + "(Ctx& c) { hle_" + it->second + "(c); }\n";
            function(*f, o, fn(f->entry) + "_orig", index);
        } else {
            function(*f, o, fn(f->entry), index);
        }
        acc += f->insns.size();
        if (acc >= per) {
            if (!flush()) return false;
            acc = 0;
        }
    }
    if (!flush()) return false;
    for (; file < files; file++)  // keep the file set stable for the build system
        if (!writeFile(outDir + fmt("/code_%03d.cpp", file), "// empty\n")) return false;

    // function table + names
    {
        std::string t = "// Generated by mgsrecomp. Do not edit.\n#include \"funcs.h\"\n#include \"table.h\"\n\nnamespace rt {\nnamespace " +
                        region + " {\n";
        t += "static const FuncEntry g_funcTable[] = {\n";
        for (auto* f : list) t += fmt("    {%s, %s},\n", hex(f->entry).c_str(), fn(f->entry).c_str());
        t += "};\n";
        t += fmt("u8 g_fnFlags[%zu] = {};\n", list.size());
        // each function's code as this build translated it: the words from its first to its last
        // instruction (FNV-1a 64 of their bytes, big-endian), in table order. The runtime compares
        // the code the game loads, and what mods write into it, with this.
        t += "static const FuncRange g_funcRange[] = {\n";
        for (auto* f : list) {
            u32 lo = f->entry, hi = f->entry + 4;
            for (u32 pc : f->insns) lo = std::min(lo, pc), hi = std::max(hi, pc + 4);
            unsigned long long h = 0xCBF29CE484222325ull;
            for (u32 a = lo; a < hi; a += 4) {
                const u32 w = img_.word(a);
                for (int k = 3; k >= 0; k--) h = (h ^ ((w >> (8 * k)) & 0xFF)) * 0x100000001B3ull;
            }
            t += fmt("    {%s, %s, 0x%016llXull},\n", hex(lo).c_str(), hex(hi).c_str(), h);
        }
        t += "};\n";
        t += "static const SymName g_symNames[] = {\n";
        for (auto& [a, n] : cfg_.names) t += fmt("    {%s, \"%s\"},\n", hex(a).c_str(), n.c_str());
        t += "    {0, nullptr},\n};\n";
        t += "static const FuncEntry g_origTable[] = {\n";
        for (auto& [a, n] : cfg_.hooks)
            if (an_.funcs.count(a)) t += fmt("    {%s, %s_orig},\n", hex(a).c_str(), fn(a).c_str());
        t += "    {0, nullptr},\n};\n";
        // modules linked ahead of time (layout.txt rel): the runtime checks the game links them
        // at these addresses (hle_OSLink)
        t += "static const RelModule g_relModules[] = {\n";
        for (size_t i = 0; i < cfg_.rels.size(); i++) {
            const auto& r = cfg_.rels[i];
            const unsigned long long h = i < img_.relHashes.size() ? img_.relHashes[i] : 0;
            t += fmt("    {%s, %s, \"%s\", 0x%016llXull},\n", hex(r.addr).c_str(), hex(r.bss).c_str(), r.path.c_str(), h);
        }
        t += "    {0, 0, nullptr, 0},\n};\n";
        t += "}  // namespace " + region + "\n\n";
        // the release's tables (table.h); main.dol's hash: the runtime compares the disc's with it
        t += "extern const RegionCode g_region_" + region + ";\n";
        t += "const RegionCode g_region_" + region + " = {\"" + region + "\", " + region + "::g_funcTable, u32(sizeof(" + region +
             "::g_funcTable) / sizeof(" + region + "::g_funcTable[0])), " + region + "::g_fnFlags, " + region + "::g_funcRange, " +
             region + "::g_symNames, " + region + "::g_origTable, " + region + "::g_relModules, " +
             fmt("0x%016llXull};\n", (unsigned long long)img_.dolHash);
        t += "}  // namespace rt\n";
        if (!writeFile(outDir + "/table.cpp", t)) return false;
    }
    return true;
}

bool Emitter::writeFile(const std::string& path, const std::string& text) {
    // Only rewrite when the content changes (keeps incremental builds fast).
    {
        std::ifstream in(path, std::ios::binary);
        if (in) {
            std::string old((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            if (old == text) return true;
        }
    }
    std::ofstream out(path, std::ios::binary);
    if (!out) {
        fprintf(stderr, "cannot write %s\n", path.c_str());
        return false;
    }
    out << text;
    return bool(out);
}
