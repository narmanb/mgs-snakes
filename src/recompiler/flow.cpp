#include "flow.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "ppc.h"

using namespace ppc;

namespace flow {

namespace {

constexpr u32 kMaxInline = 14;  // instructions of a leaf function expanded at its calls

u32 crFieldBits(u32 f) { return 0xFu << (4 * f); }
// CR bit n of the architecture (0 = cr0's LT) is bit n of RegSet::c

const RegSet kAbiArgs{0x000037FEu & ~(1u << 11), 0x000001FEu, 0, 1u << 6, 0};  // r1-r10, r12, r13; f1-f8; cr1 EQ (varargs)
const RegSet kAbiRets{(1u << 3) | (1u << 4), 1u << 1, 0, 0, 0};                // r3, r4, f1

// The arguments a function takes besides the ones it reads: r3 and what lies below the highest one
// (an unused "this", a parameter the body ignores). The game's own code never needs them in the Ctx;
// a mod's version of the function, run by the interpreter (code_patch.cpp), may.
RegSet argsBelow(const RegSet& in) {
    RegSet a;
    u32 top = 3;
    for (u32 i = 3; i <= 10; i++)
        if (in.g >> i & 1) top = i;
    for (u32 i = 3; i <= top; i++) a.g |= 1u << i;
    top = 0;
    for (u32 i = 1; i <= 8; i++)
        if (in.f >> i & 1) top = i;
    for (u32 i = 1; i <= top; i++) a.f |= 1u << i;
    return a;
}

// --- abstract values ------------------------------------------------------------------------
enum class V : u8 {
    Top,      // unknown
    Entry,    // what register v held at entry
    Sp,       // r1 at entry + v
    Fr,       // the function's aligned frame + v (see State::frame)
    SpLow,    // r1 at entry & 15
    FrStep,   // v - (r1 at entry & 15), v negative: what the aligned frame is made with
    Const,    // v
    Direct,   // an address in MEM1 (small data)
    EntryCr,  // an mfcr taken while cr2-cr4 held the caller's values
};
struct AV {
    V k = V::Top;
    u32 v = 0;
    bool operator==(const AV& o) const { return k == o.k && v == o.v; }
};
enum class FV : u8 { Any, Single, Entry };
struct FR {
    FV k = FV::Any;
    u8 r = 0;
    bool operator==(const FR& o) const { return k == o.k && r == o.r; }
};
struct Slot {  // a stack word or double word whose content is known
    s32 off = 0;
    enum K : u8 { Gpr, FprEntry, PsEntry } k = Gpr;
    AV av;
    u8 r = 0;
    bool fr = false;  // off counts from the aligned frame, not from r1 at entry
    s32 size() const { return k == Gpr ? 4 : 8; }
    bool operator==(const Slot& o) const { return off == o.off && k == o.k && av == o.av && r == o.r && fr == o.fr; }
};
struct State {
    AV g[32];
    FR f[32], p[32];
    u32 raw = 0;
    u8 cr = 0xFF;  // fields with the caller's values
    // Functions with 16-byte aligned locals (matrices) round their frame down: r1 = r1 + frame -
    // (r1 & 15), the old r1 stored at the new one and in a register that the callee-saved ones are
    // saved relative to. The aligned frame is a second base then, 0 to 15 bytes below entry r1 + frame.
    s32 frame = 0;
    std::vector<Slot> slots;

    const Slot* slot(const AV& at, Slot::K k, s32 more = 0) const {
        for (auto& s : slots)
            if (s.off == s32(at.v) + more && s.fr == (at.k == V::Fr) && s.k == k) return &s;
        return nullptr;
    }
    void kill(bool fr, s32 off, s32 size) {
        slots.erase(std::remove_if(slots.begin(), slots.end(),
                                   [&](const Slot& s) {
                                       s32 lo = off, hi = off + size, a = s.off, b = s.off + s.size();
                                       if (fr != s.fr) {  // in entry r1's terms, as far as that is known
                                           if (fr) lo += frame - 15, hi += frame;
                                           else a += frame - 15, b += frame;
                                       }
                                       return a < hi && lo < b;
                                   }),
                    slots.end());
    }
    // Something may have written to the stack through a pointer (a call that was handed a local
    // variable's address, a store to who knows where): what is known of local variables is gone.
    // The places the function saves its caller's registers in are its own: no pointer to them exists.
    void forgetLocals() {
        slots.erase(std::remove_if(slots.begin(), slots.end(),
                                   [](const Slot& s) {
                                       if (s.k != Slot::Gpr) return false;
                                       if (s.fr && s.off == 0 && s.av.k == V::Sp) return false;  // the aligned frame's back chain
                                       return !(s.av.k == V::EntryCr || (s.av.k == V::Entry && s.av.v >= 13));
                                   }),
                    slots.end());
    }
    void put(const Slot& s) {
        kill(s.fr, s.off, s.size());
        slots.push_back(s);
    }
    bool meet(const State& o) {  // true: changed
        bool ch = false;
        if (frame != o.frame && frame) {  // (aligned on one way only: nothing is known of that frame)
            for (AV& a : g)
                if (a.k == V::Fr) a = AV{};
            slots.erase(std::remove_if(slots.begin(), slots.end(), [](const Slot& s) { return s.fr; }), slots.end());
            frame = 0;
            ch = true;
        }
        for (int i = 0; i < 32; i++) {
            if (!(g[i] == o.g[i]) && g[i].k != V::Top) g[i] = AV{}, ch = true;
            if (!(f[i] == o.f[i]) && f[i].k != FV::Any) f[i] = FR{}, ch = true;
            if (!(p[i] == o.p[i]) && p[i].k != FV::Single) p[i] = FR{FV::Single, 0}, ch = true;
        }
        if (raw & ~o.raw) raw &= o.raw, ch = true;
        if (cr & ~o.cr) cr &= o.cr, ch = true;
        const size_t n = slots.size();
        slots.erase(std::remove_if(slots.begin(), slots.end(),
                                   [&](const Slot& s) {
                                       for (auto& t : o.slots)
                                           if (t == s) return false;
                                       return true;
                                   }),
                    slots.end());
        return ch || slots.size() != n;
    }
};

bool onStack(const AV& a) { return a.k == V::Sp || a.k == V::Fr; }

bool holdsEntry(const State& s, u32 r) {
    if (r == 1) return s.g[1].k == V::Sp && s.g[1].v == 0;
    return s.g[r].k == V::Entry && s.g[r].v == r;
}

AV addImm(const State& s, u32 ra, u32 imm) {
    if (ra == 0) return {V::Const, imm};
    const AV a = s.g[ra];
    switch (a.k) {
    case V::Sp: case V::Fr: return {a.k, a.v + imm};
    case V::Const: return {V::Const, a.v + imm};
    case V::Direct: return {V::Direct, 0};
    case V::Entry:
        if (a.v == 2 || a.v == 13) return {V::Direct, 0};
        if (imm == 0) return a;
        return {};
    default: return {};
    }
}

struct MemOp {
    bool is = false, store = false, indexed = false, update = false;
    int size = 0;
};
MemOp memOp(u32 w) {
    MemOp m;
    auto set = [&](int size, bool store, bool upd, bool idx = false) {
        m.is = true, m.size = size, m.store = store, m.update = upd, m.indexed = idx;
    };
    switch (op(w)) {
    case 32: set(4, false, false); break;
    case 33: set(4, false, true); break;
    case 34: set(1, false, false); break;
    case 35: set(1, false, true); break;
    case 36: set(4, true, false); break;
    case 37: set(4, true, true); break;
    case 38: set(1, true, false); break;
    case 39: set(1, true, true); break;
    case 40: case 42: set(2, false, false); break;
    case 41: case 43: set(2, false, true); break;
    case 44: set(2, true, false); break;
    case 45: set(2, true, true); break;
    case 46: set(int(32 - rD(w)) * 4, false, false); break;
    case 47: set(int(32 - rD(w)) * 4, true, false); break;
    case 48: set(4, false, false); break;
    case 49: set(4, false, true); break;
    case 50: set(8, false, false); break;
    case 51: set(8, false, true); break;
    case 52: set(4, true, false); break;
    case 53: set(4, true, true); break;
    case 54: set(8, true, false); break;
    case 55: set(8, true, true); break;
    case 56: set(8, false, false); break;
    case 57: set(8, false, true); break;
    case 60: set(8, true, false); break;
    case 61: set(8, true, true); break;
    case 4: {
        if (xo10(w) == 1014) return m;
        const u32 x6 = (w >> 1) & 0x3F;
        if (xo10(w) == 0 || xo10(w) == 32 || xo10(w) == 64 || xo10(w) == 96) return m;
        if (x6 == 6 || x6 == 7 || x6 == 38 || x6 == 39) set(8, x6 & 1, x6 >= 38, true);
        break;
    }
    case 31:
        switch (xo10(w)) {
        case 20: case 23: case 534: case 535: set(4, false, false, true); break;
        case 55: case 567: set(4, false, true, true); break;
        case 87: set(1, false, false, true); break;
        case 119: set(1, false, true, true); break;
        case 279: case 343: case 790: set(2, false, false, true); break;
        case 311: case 375: set(2, false, true, true); break;
        case 599: set(8, false, false, true); break;
        case 631: set(8, false, true, true); break;
        case 150: case 151: case 662: case 663: case 983: set(4, true, false, true); break;
        case 183: case 695: set(4, true, true, true); break;
        case 215: set(1, true, false, true); break;
        case 247: set(1, true, true, true); break;
        case 407: case 918: set(2, true, false, true); break;
        case 439: set(2, true, true, true); break;
        case 727: set(8, true, false, true); break;
        case 759: set(8, true, true, true); break;
        }
        break;
    }
    return m;
}

s32 memDisp(u32 w) {
    if (op(w) == 56 || op(w) == 57 || op(w) == 60 || op(w) == 61) {
        s32 d = s32(w & 0xFFF);
        return d & 0x800 ? d - 0x1000 : d;
    }
    return simm(w);
}

// The address of a load or store as far as it is known
AV memAddr(const State& s, u32 w, const MemOp& m) {
    if (!m.indexed) {
        if (rA(w) == 0 && !m.update) return {V::Const, u32(memDisp(w))};
        const AV a = s.g[rA(w)];
        if (a.k == V::Entry && a.v != 2 && a.v != 13) return {};
        return addImm(s, rA(w), u32(memDisp(w)));
    }
    const AV b = s.g[rB(w)];
    if (rA(w) == 0) return b.k == V::Entry && b.v != 2 && b.v != 13 ? AV{} : b;
    const AV a = s.g[rA(w)];
    if (a.k == V::Const && b.k == V::Const) return {V::Const, a.v + b.v};
    if (onStack(a) && b.k == V::Const) return {a.k, a.v + b.v};
    if (onStack(b) && a.k == V::Const) return {b.k, a.v + b.v};
    if (a.k == V::Sp && a.v == 0 && b.k == V::FrStep) return {V::Fr, 0};  // the aligned frame made
    // the stack or small data plus an index; a hardware register's base plus one stays unknown
    if (onStack(a) || onStack(b)) return {V::Direct, 1};
    return {};
}

}  // namespace

// ------------------------------------------------------------------------------------------
// Registers named in a node's text
// ------------------------------------------------------------------------------------------
RegSet Program::scanUses(const std::string& s, RegSet& defs) {
    RegSet use, stmtUse, stmtDef;
    auto flush = [&] {
        use |= stmtUse - defs;
        defs |= stmtDef;
        stmtUse = stmtDef = RegSet{};
    };
    auto isId = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || (c >= '0' && c <= '9'); };
    for (size_t i = 0; i < s.size();) {
        const char c = s[i];
        if (c == ';' || c == '{' || c == '}') {
            flush();
            i++;
            continue;
        }
        if (!isId(c)) {
            i++;
            continue;
        }
        size_t j = i;
        while (j < s.size() && isId(s[j])) j++;
        const bool member = i > 0 && (s[i - 1] == '.' || s[i - 1] == ':');
        const size_t len = j - i;
        if (!member && !(c >= '0' && c <= '9')) {
            RegSet r;
            auto num = [&](size_t from) {
                u32 n = 0;
                if (from >= j) return 99u;
                for (size_t k = from; k < j; k++) {
                    if (s[k] < '0' || s[k] > '9') return 99u;
                    n = n * 10 + u32(s[k] - '0');
                }
                return n;
            };
            if (c == 'r' && num(i + 1) < 32) r.g = 1u << num(i + 1);
            else if (c == 'f' && num(i + 1) < 32) r.f = 1u << num(i + 1);
            else if (c == 'p' && num(i + 1) < 32) r.p = 1u << num(i + 1);
            else if (len == 3 && s.compare(i, 3, "ctr") == 0) r.x = kXCtr;
            else if (len == 2 && s.compare(i, 2, "ca") == 0) r.x = kXCa;
            else if (len == 3 && num(i + 2) < 8) {
                const int bit = s.compare(i, 2, "lt") == 0 ? 0 : s.compare(i, 2, "gt") == 0 ? 1 : s.compare(i, 2, "eq") == 0 ? 2 : s.compare(i, 2, "so") == 0 ? 3 : -1;
                if (bit >= 0) r.c = 1u << (4 * num(i + 2) + u32(bit));
            }
            if (r.any()) {
                size_t k = j;
                while (k < s.size() && s[k] == ' ') k++;
                const bool def = k < s.size() && s[k] == '=' && !(k + 1 < s.size() && s[k + 1] == '=');
                (def ? stmtDef : stmtUse) |= r;
            }
        }
        i = j;
    }
    flush();
    return use;
}

void Program::readText(FuncInfo& fi) {
    RegSet touched, written;  // (the text of an mfcr looks at what was written the last time)
    for (Node& n : fi.nodes) {
        gen_.text(fi, n);
        RegSet defs;
        n.use = scanUses(n.pre, defs);
        n.def = defs;
        n.use |= scanUses(n.cond + ";" + n.expr, defs) - n.def;
        touched |= n.use | n.def;
        written |= n.def;
    }
    fi.touched = touched;
    fi.written = written;
}

// ------------------------------------------------------------------------------------------
// The function's graph, small leaf functions expanded at their calls
// ------------------------------------------------------------------------------------------
bool Program::inlineBody(u32 entry, std::vector<u32>& pcs, bool& helper) const {
    if (!an_.funcs.count(entry) || cfg_.hooks.count(entry) || cfg_.saveCtx.count(entry) || cfg_.noInline.count(entry)) return false;
    std::set<u32> seen;
    std::vector<u32> stack{entry};
    bool helpers = true;  // a register save / restore helper (_savegpr_N ...): any length
    while (!stack.empty()) {
        const u32 pc = stack.back();
        stack.pop_back();
        if (!seen.insert(pc).second) continue;
        if (seen.size() > 24) return false;
        if (pc != entry && (cfg_.hooks.count(pc) || cfg_.saveCtx.count(pc))) return false;
        if (cfg_.idleLoops.count(pc) || cfg_.noPollLoops.count(pc)) return false;
        if (!img_.isText(pc)) return false;
        const u32 w = img_.word(pc);
        const Flow fl = flowOf(w);
        const MemOp m = memOp(w);
        if (fl == Flow::Normal && !(m.is && !m.indexed && rA(w) == 11) && op(w) != 14) helpers = false;
        switch (fl) {
        case Flow::Normal:
            // (system registers, interrupts, the link register: left as calls)
            if (op(w) == 17) return false;
            if (op(w) == 31) {
                const u32 x = xo10(w);
                if (x == 146 || x == 210 || x == 242 || x == 306 || x == 371) return false;
                if ((x == 339 || x == 467) && spr(w) != 9 && spr(w) != 1) return false;
            }
            stack.push_back(pc + 4);
            break;
        case Flow::CondBranch:
            helpers = false;
            stack.push_back(pc + 4);
            stack.push_back(bcTarget(w, pc));
            break;
        case Flow::Branch: {
            helpers = false;
            const u32 t = op(w) == 18 ? bTarget(w, pc) : bcTarget(w, pc);
            if (op(w) == 16 && !(BO(w) & 4)) return false;
            stack.push_back(t);
            break;
        }
        case Flow::CondReturn: helpers = false; stack.push_back(pc + 4); break;
        case Flow::Return: break;
        default: return false;
        }
    }
    if (!helpers && seen.size() > kMaxInline) return false;
    pcs.assign(seen.begin(), seen.end());
    helper = helpers;
    return true;
}

void Program::build(FuncInfo& fi, const Function& f) {
    fi.f = &f;
    fi.nodes.clear();
    struct Scope {
        std::unordered_map<u32, int> at;
        int after = -1;
        u32 fn = 0;
    };
    std::vector<Scope> scopes(1);
    struct Link {
        int node;
        int which;  // 0 next, 1 to, 2+i case i
        int scope;
        u32 pc;
    };
    std::vector<Link> links;
    std::vector<std::pair<int, int>> toAfter;  // node whose 'to' is its scope's end
    std::vector<std::pair<int, int>> guards;   // the test in front of an expansion, its scope

    auto has = [&](u32 t) { return std::binary_search(f.insns.begin(), f.insns.end(), t); };

    // one instruction as a node (its links as guest addresses)
    auto add = [&](u32 pc, int sc) -> int {
        const u32 w = img_.word(pc);
        const bool in = sc != 0;
        Node n;
        n.pc = pc;
        n.w = w;
        n.inlined = in ? scopes[size_t(sc)].fn : 0;
        const int id = int(fi.nodes.size());
        auto inside = [&](u32 t) { return in ? true : f.labels.count(t) != 0 && has(t); };
        const Flow fl = flowOf(w);
        auto next = [&] { links.push_back({id, 0, sc, pc + 4}); };
        auto jumpTo = [&](u32 t) {
            n.k = NK::Jump;
            if (t <= pc) {
                if (cfg_.idleLoops.count(t)) n.idle = true;
                else if (!cfg_.noPollLoops.count(t)) n.poll = true;
            }
            links.push_back({id, 1, sc, t});
        };
        switch (fl) {
        case Flow::Normal: next(); break;
        case Flow::Branch:
        case Flow::CondBranch: {
            const u32 t = op(w) == 18 ? bTarget(w, pc) : bcTarget(w, pc);
            n.conditional = fl == Flow::CondBranch;
            if (inside(t)) jumpTo(t);
            else n.k = NK::Tail, n.target = t;
            if (n.conditional) next();
            break;
        }
        case Flow::Call: {
            const u32 t = op(w) == 18 ? bTarget(w, pc) : bcTarget(w, pc);
            if (op(w) == 16 && t == pc + 4) {  // bcl $+4: reads the PC
                next();
                break;
            }
            n.k = NK::Call;
            n.target = t;
            n.conditional = op(w) == 16 && (BO(w) & 0x14) != 0x14;
            if (cfg_.saveCtx.count(t)) n.saveCtx = n.barrier = true;
            next();
            break;
        }
        case Flow::Return:
        case Flow::CondReturn:
            n.conditional = fl == Flow::CondReturn;
            if (in) {
                n.k = NK::Jump;
                toAfter.push_back({id, sc});
            } else {
                n.k = NK::Ret;
            }
            if (n.conditional) next();
            break;
        case Flow::IndirectCall:
            n.k = NK::Dispatch;
            n.conditional = (BO(w) & 0x14) != 0x14;
            next();
            break;
        case Flow::IndirectJump: {
            auto it = f.tables.find(pc);
            if (it != f.tables.end()) {
                n.k = NK::Switch;
                std::set<u32> done;
                for (u32 t : it->second.targets)
                    if (done.insert(t).second) n.cases.push_back({t, -1});
                for (size_t i = 0; i < n.cases.size(); i++) links.push_back({id, 2 + int(i), sc, n.cases[i].first});
            } else {
                n.k = NK::DispTail;
            }
            break;
        }
        case Flow::CondIndirect:
            n.k = NK::DispTail;
            n.conditional = true;
            next();
            break;
        case Flow::Rfi:
        case Flow::Illegal:
            n.k = NK::End;
            n.barrier = true;
            break;
        }
        if (!scopes[size_t(sc)].at.count(pc)) scopes[size_t(sc)].at[pc] = id;
        fi.nodes.push_back(std::move(n));
        return id;
    };
    auto expand = [&](u32 entry, const std::vector<u32>& pcs, bool helper, u32 pc0) {
        // the expansion takes the calling instruction's place
        scopes[0].at[pc0] = int(fi.nodes.size());
        const int sc = int(scopes.size());
        scopes.push_back({});
        scopes.back().fn = entry;
        if (!helper) {  // (no mod changes the compiler's register helpers)
            Node g;
            g.pc = pc0;
            g.w = img_.word(pc0);
            g.k = NK::Jump;
            g.conditional = true;
            g.guard = entry;
            const int id = int(fi.nodes.size());
            g.next = id + 1;
            guards.push_back({id, sc});
            fi.nodes.push_back(std::move(g));
        }
        const int first = int(fi.nodes.size());
        if (pcs.front() != entry) {
            Node j;
            j.pc = pc0;
            j.w = img_.word(pc0);
            j.inlined = entry;
            j.k = NK::Jump;
            links.push_back({first, 1, sc, entry});
            fi.nodes.push_back(std::move(j));
        }
        for (u32 p : pcs) add(p, sc);
        scopes[size_t(sc)].after = int(fi.nodes.size());
        inlinedCalls++;
    };

    for (size_t i = 0; i < f.insns.size(); i++) {
        const u32 pc = f.insns[i];
        const u32 w = img_.word(pc);
        const Flow fl = flowOf(w);
        std::vector<u32> body;
        bool done = false, helper = false;
        if (op(w) == 18) {
            const u32 t = bTarget(w, pc);
            if (fl == Flow::Call && t != f.entry && inlineBody(t, body, helper)) {
                expand(t, body, helper, pc);
                done = true;
                // (what follows the call: the next instruction, or another entry)
                if (f.tailEntries.count(pc) || !has(pc + 4)) {
                    Node n;
                    n.pc = pc;
                    n.w = 0x60000000u;
                    n.k = NK::Tail;
                    n.target = pc + 4;
                    fi.nodes.push_back(std::move(n));
                }
            } else if (fl == Flow::Branch && !(f.labels.count(t) && has(t)) && t != f.entry && inlineBody(t, body, helper)) {
                expand(t, body, helper, pc);
                Node n;  // the tail call's return
                n.pc = pc;
                n.w = w;
                n.k = NK::Ret;
                fi.nodes.push_back(std::move(n));
                done = true;
            }
        }
        if (!done) {
            add(pc, 0);
            if (f.tailEntries.count(pc)) {  // falls into another entry: a tail call
                const int prev = int(fi.nodes.size()) - 1;
                Node n;
                n.pc = pc;
                n.w = 0x60000000u;
                n.k = NK::Tail;
                n.target = pc + 4;
                const int id = int(fi.nodes.size());
                fi.nodes.push_back(std::move(n));
                for (auto& l : links)
                    if (l.node == prev && l.which == 0) l.node = -1, fi.nodes[size_t(prev)].next = id;
            }
        }
    }
    for (auto& [id, sc] : toAfter) {
        int after = scopes[size_t(sc)].after;
        if (after >= int(fi.nodes.size())) {  // (nothing follows the call)
            Node n;
            n.pc = f.entry;
            n.w = 0x4E800020u;
            n.k = NK::Ret;
            after = int(fi.nodes.size());
            fi.nodes.push_back(std::move(n));
            scopes[size_t(sc)].after = after;
        }
        fi.nodes[size_t(id)].to = after;
    }
    for (auto& [id, sc] : guards) {  // (every expansion returns somewhere: its end is known now)
        const Scope& s = scopes[size_t(sc)];
        Node n;
        n.pc = fi.nodes[size_t(id)].pc;
        n.w = 0x48000001u;
        n.k = NK::Call;
        n.cold = true;
        n.target = s.fn;
        n.next = s.after;
        fi.nodes[size_t(id)].to = int(fi.nodes.size());
        fi.nodes.push_back(std::move(n));
    }
    for (const Link& l : links) {
        if (l.node < 0) continue;
        const Scope& s = scopes[size_t(l.scope)];
        auto it = s.at.find(l.pc);
        const int to = it == s.at.end() ? -1 : it->second;
        Node& n = fi.nodes[size_t(l.node)];
        if (to < 0 && n.k != NK::End) {
            // fell off the function (a call that does not return, data after it)
            if (l.which >= 2) {
                n.cases[size_t(l.which - 2)].second = -1;
                continue;
            }
        }
        if (l.which == 0) n.next = to;
        else if (l.which == 1) n.to = to;
        else n.cases[size_t(l.which - 2)].second = to;
    }
    fi.entry = scopes[0].at.at(f.entry);
    // a link that leads nowhere: return, as falling off the end did
    int ret = -1;
    auto retNode = [&] {
        if (ret < 0) {
            Node n;
            n.pc = f.entry;
            n.w = 0x4E800020u;
            n.k = NK::Ret;
            ret = int(fi.nodes.size());
            fi.nodes.push_back(std::move(n));
        }
        return ret;
    };
    const size_t count = fi.nodes.size();
    for (size_t i = 0; i < count; i++) {
        const NK k = fi.nodes[i].k;
        const bool falls = k == NK::Op || k == NK::Call || k == NK::Dispatch || fi.nodes[i].conditional;
        if (falls && fi.nodes[i].next < 0) {
            const int r = retNode();
            fi.nodes[i].next = r;
        }
        if (k == NK::Jump && fi.nodes[i].to < 0) {
            const int r = retNode();
            fi.nodes[i].to = r;
        }
    }
    fi.full = false;
    for (const Node& n : fi.nodes) fi.full |= n.barrier;
}

// ------------------------------------------------------------------------------------------
// The interpretation: what registers and stack slots hold
// ------------------------------------------------------------------------------------------
namespace {

void killRegs(State& s, const RegSet& d) {
    for (u32 i = 0; i < 32; i++) {
        if (d.g >> i & 1) s.g[i] = AV{};
        if (d.f >> i & 1) s.f[i] = FR{}, s.raw &= ~(1u << i);
        if (d.p >> i & 1) s.p[i] = FR{FV::Single, 0};
    }
    for (u32 i = 0; i < 8; i++)
        if (d.c & crFieldBits(i)) s.cr &= u8(~(1u << i));
}

bool single(const State& s, u32 r) { return s.f[r].k == FV::Single; }

}  // namespace

bool Program::interpret(FuncInfo& fi) {
    const size_t N = fi.nodes.size();
    std::vector<u8> leader(N, 0);
    leader[size_t(fi.entry)] = 1;
    for (const Node& n : fi.nodes) {
        if (n.to >= 0) leader[size_t(n.to)] = 1;
        for (auto& c : n.cases)
            if (c.second >= 0) leader[size_t(c.second)] = 1;
        if (n.conditional && n.next >= 0) leader[size_t(n.next)] = 1;
    }
    for (size_t i = 0; i < N; i++) {  // next that is not the following node
        const int nx = fi.nodes[i].next;
        if (nx >= 0 && nx != int(i) + 1) leader[size_t(nx)] = 1;
    }
    std::unordered_map<int, State> at;
    State init;
    for (u32 i = 0; i < 32; i++) {
        init.g[i] = {V::Entry, i};
        init.f[i] = {i >= 14 ? FV::Entry : FV::Any, u8(i)};
        init.p[i] = {i >= 14 ? FV::Entry : FV::Single, u8(i >= 14 ? i : 0)};
    }
    init.g[1] = {V::Sp, 0};
    at[fi.entry] = init;
    std::set<int> work{fi.entry};
    RegSet clob;

    auto exitCheck = [&](const State& s) {
        for (u32 i = 14; i < 32; i++) {
            if (!holdsEntry(s, i)) clob.g |= 1u << i;
            if (!(s.f[i].k == FV::Entry && s.f[i].r == i)) clob.f |= 1u << i;
            if (!(s.p[i].k == FV::Entry && s.p[i].r == i)) clob.p |= 1u << i;
        }
        for (u32 i : {2u, 13u})
            if (!holdsEntry(s, i)) clob.g |= 1u << i;
        if (!holdsEntry(s, 1)) clob.g |= 2;
        for (u32 i = 2; i < 5; i++)
            if (!(s.cr >> i & 1)) clob.c |= crFieldBits(i);
    };
    auto step = [&](Node& n, State& s) {
        const u32 w = n.w, D = rD(w), A = rA(w), B = rB(w), C = rC(w);
        if (n.k == NK::Call || n.k == NK::Dispatch || n.k == NK::Tail || n.k == NK::DispTail || n.k == NK::Switch ||
            n.k == NK::Ret || n.k == NK::Jump || n.k == NK::End) {
            n.crEntry = s.cr;
            killRegs(s, n.def);
            if (n.k == NK::Ret) exitCheck(s);
            if (n.k == NK::Call || n.k == NK::Dispatch || n.k == NK::Tail || n.k == NK::DispTail) {
                if (n.k != NK::Call && n.k != NK::Dispatch) {
                    State e = s;
                    killRegs(e, callClob(n) & kSaved);
                    exitCheck(e);
                } else {
                    const RegSet cl = callClob(n) & kSaved;
                    // (an expanded function makes no calls: only what it names itself is read back after it)
                    killRegs(s, n.cold ? funcs_.at(n.target).written & kVolatile : kVolatile);
                    if (!trustLocals_) s.forgetLocals();
                    if (cl.any()) {
                        const AV sp = s.g[1];
                        killRegs(s, cl);
                        if (!(cl.g & 2)) s.g[1] = sp;
                    }
                }
            }
            return;
        }
        // --- an ordinary instruction ---
        const MemOp m = memOp(w);
        AV ea;
        if (m.is) ea = memAddr(s, w, m);
        const u32 o = op(w);
        if (ea.k == V::Fr && m.indexed && s.g[B].k == V::FrStep) {  // stwux r1, r1, rB
            if (s.frame || !m.store || A != 1) ea = {V::Direct, 1};  // (no function makes two)
            else s.frame = s32(s.g[B].v);
        }
        {
            n.crEntry = s.cr;
            n.sA = single(s, A), n.sB = single(s, B), n.sC = single(s, C), n.sD = single(s, D);
            n.rawD = s.raw >> D & 1;
            n.cls = Addr::Any;
            n.caddr = 0;
            AV a = ea;
            const bool dcb = o == 31 && xo10(w) == 1014;
            if (dcb) {
                MemOp x;
                x.is = x.indexed = true;
                a = memAddr(s, w, x);
            }
            if (m.is || dcb) {
                if (onStack(a) || a.k == V::Direct) n.cls = Addr::Direct;
                // (the stack pointer itself: always, also where its offset is not known)
                else if (!m.indexed && A == 1) n.cls = Addr::Direct;
                else if (a.k == V::Const) {
                    n.caddr = a.v;
                    if ((a.v & 0xFFFFFFF8u) == 0xCC008000u) n.cls = Addr::Pipe;
                    else if (a.v - 0xC8000000u < 0x18000000u) n.cls = Addr::Io;
                    else if (a.v - 0x7E000000u < 0x02000000u) n.cls = Addr::Vm;
                    else if ((a.v >> 28) == 8 || (a.v >> 28) == 0xE || (a.v >> 26) == 0x30) n.cls = Addr::Direct;
                    else n.caddr = 0;
                }
            }
        }
        // saves of callee-saved registers are not uses of their values
        n.saves = RegSet{};
        if (m.is && m.store && onStack(ea)) {
            if (o == 36 || o == 37) {
                if (D >= 14 && holdsEntry(s, D)) n.saves.g |= 1u << D;
            } else if (o == 47) {
                for (u32 r = D; r < 32; r++)
                    if (r >= 14 && holdsEntry(s, r)) n.saves.g |= 1u << r;
            } else if (o == 54 || o == 60 || o == 4) {
                if (D >= 14) {
                    if (s.f[D].k == FV::Entry && s.f[D].r == D) n.saves.f |= 1u << D;
                    if (s.p[D].k == FV::Entry && s.p[D].r == D) n.saves.p |= 1u << D;
                }
            }
        }
        n.table = 0;
        if (o == 31 && xo10(w) == 23) {
            if (A && s.g[A].k == V::Const) n.table = s.g[A].v;
            else if (s.g[B].k == V::Const) n.table = s.g[B].v;
        }
        if (o == 31 && xo10(w) == 19) n.saves.c = ~0u;  // mfcr (its text leaves the caller's fields out)

        if (m.is && m.store && (ea.k == V::Top || (ea.k == V::Direct && ea.v == 1)) && !trustLocals_) s.forgetLocals();

        // results that are known
        AV rd, ra;  // new values of rD / rA
        bool setD = false, setA = false;
        FR fd, pd;
        bool setF = false, setP = false, setRaw = false;
        std::vector<Slot> puts;
        std::vector<std::pair<u32, AV>> many;
        u8 crKeep = 0;
        switch (o) {
        case 8:  // subfic: an aligned frame's size less what rounds r1 down
            if (s.g[A].k == V::SpLow && simm(w) < 0) rd = {V::FrStep, u32(simm(w))}, setD = true;
            break;
        case 21:  // rlwinm rA, r1, 0, 28, 31
            if (s.g[D].k == V::Sp && s.g[D].v == 0 && B == 0 && C == 28 && ((w >> 1) & 31) == 31) ra = {V::SpLow, 0}, setA = true;
            break;
        case 14: rd = addImm(s, A, u32(simm(w))), setD = true; break;
        case 15: rd = addImm(s, A, uimm(w) << 16), setD = true; break;
        case 24:
            if (s.g[D].k == V::Const) ra = {V::Const, s.g[D].v | uimm(w)}, setA = true;
            else if (uimm(w) == 0) ra = s.g[D], setA = true;
            break;
        case 25:
            if (s.g[D].k == V::Const) ra = {V::Const, s.g[D].v | (uimm(w) << 16)}, setA = true;
            break;
        case 31:
            switch (xo10(w)) {
            case 444:
                if (D == B) ra = s.g[D], setA = true;
                break;
            case 266: case 778: {  // add
                const AV a = s.g[A], b = s.g[B];
                if (a.k == V::Const && b.k == V::Const) rd = {V::Const, a.v + b.v}, setD = true;
                else if (onStack(a) && b.k == V::Const) rd = {a.k, a.v + b.v}, setD = true;
                else if (onStack(b) && a.k == V::Const) rd = {b.k, a.v + b.v}, setD = true;
                break;
            }
            case 19:  // mfcr
                if ((s.cr & 0x1C) == 0x1C) rd = {V::EntryCr, 0}, setD = true;
                break;
            case 144:  // mtcrf
                if (s.g[D].k == V::EntryCr) {
                    const u32 mask = (w >> 12) & 0xFF;
                    for (u32 i = 2; i < 5; i++)
                        if (mask >> (7 - i) & 1) crKeep |= u8(1u << i);
                }
                break;
            }
            break;
        case 59: fd = pd = {FV::Single, 0}, setF = setP = true; break;
        case 63:
            switch (xo5(w)) {
            case 18: case 20: case 21: case 22: case 25: case 26: case 28: case 29: case 30: case 31: break;
            case 23:
                if (single(s, C) && single(s, B)) fd = {FV::Single, 0}, setF = true;
                break;
            default:
                switch (xo10(w)) {
                case 12: fd = pd = {FV::Single, 0}, setF = setP = true; break;
                case 72: fd = s.f[B], setF = true, setRaw = s.raw >> B & 1; break;
                case 40: case 136: case 264:
                    if (single(s, B)) fd = {FV::Single, 0}, setF = true;
                    break;
                }
            }
            break;
        case 4:
            if (!m.is) {
                const u32 x = xo10(w);
                if (x != 0 && x != 32 && x != 64 && x != 96 && x != 1014) {
                    fd = pd = {FV::Single, 0}, setF = setP = true;
                    // (a first lane that is only moved may hold a double)
                    const FR any{};
                    if (x == 72) fd = s.f[B], pd = s.p[B];
                    else if (x == 40 || x == 136 || x == 264) fd = single(s, B) ? fd : any;
                    else if (x == 528 || x == 560) fd = single(s, A) ? fd : any;
                    else if (x != 592 && x != 624) {
                        if (xo5(w) == 11) fd = single(s, C) ? fd : any;
                        else if (xo5(w) == 23) fd = single(s, C) && single(s, B) ? fd : any;
                    }
                }
            }
            break;
        }
        if (m.is) {
            if (!m.store) {
                const bool sp = onStack(ea);
                if (o == 32 && sp) {
                    if (const Slot* t = s.slot(ea, Slot::Gpr)) rd = t->av, setD = true;
                } else if (o == 46 && sp) {
                    for (u32 r = D; r < 32; r++)
                        if (const Slot* t = s.slot(ea, Slot::Gpr, s32(r - D) * 4)) many.push_back({r, t->av});
                } else if (o == 48 || o == 49 || (o == 31 && (xo10(w) == 535 || xo10(w) == 567))) {
                    fd = pd = {FV::Single, 0}, setF = setP = setRaw = true;
                } else if (o == 50 && sp) {
                    if (const Slot* t = s.slot(ea, Slot::FprEntry)) fd = {FV::Entry, t->r}, setF = true;
                } else if (o == 56 || o == 57 || o == 4) {
                    fd = pd = {FV::Single, 0}, setF = setP = true;
                    const bool whole = o == 4 ? !((w >> 10) & 1) : !((w >> 15) & 1);
                    if (whole && sp)
                        if (const Slot* t = s.slot(ea, Slot::PsEntry)) pd = {FV::Entry, t->r};
                }
            } else if (onStack(ea)) {
                const bool fr = ea.k == V::Fr;
                s.kill(fr, s32(ea.v), m.size);
                if (o == 36 || o == 37 || (o == 31 && (xo10(w) == 151 || xo10(w) == 183))) puts.push_back({s32(ea.v), Slot::Gpr, s.g[D], 0, fr});
                else if (o == 47)
                    for (u32 r = D; r < 32; r++) puts.push_back({s32(ea.v + (r - D) * 4), Slot::Gpr, s.g[r], 0, fr});
                else if (o == 54 && s.f[D].k == FV::Entry) puts.push_back({s32(ea.v), Slot::FprEntry, AV{}, s.f[D].r, fr});
                else if ((o == 60 && !((w >> 15) & 1)) || (o == 4 && !((w >> 10) & 1))) {
                    if (s.p[D].k == FV::Entry) puts.push_back({s32(ea.v), Slot::PsEntry, AV{}, s.p[D].r, fr});
                }
            }
            if (m.update) ra = ea, setA = true;
        }
        killRegs(s, n.def);
        if (setD) s.g[D] = rd;
        if (setA) s.g[A] = ra;
        for (auto& [r, v] : many) s.g[r] = v;
        if (setF) {
            s.f[D] = fd;
            if (setRaw) s.raw |= 1u << D;
        }
        if (setP) s.p[D] = pd;
        s.cr |= crKeep;
        for (const Slot& p : puts) s.put(p);
    };

    auto flowTo = [&](int to, const State& s) {
        if (to < 0) return;
        auto it = at.find(to);
        if (it == at.end()) {
            at.emplace(to, s);
            work.insert(to);
        } else if (it->second.meet(s)) {
            work.insert(to);
        }
    };
    while (!work.empty()) {
        int i = *work.begin();
        work.erase(work.begin());
        State s = at.at(i);
        while (i >= 0) {
            Node& n = fi.nodes[size_t(i)];
            step(n, s);
            if (n.k == NK::Jump) flowTo(n.to, s);
            for (auto& c : n.cases) flowTo(c.second, s);
            const bool falls = n.k == NK::Op || n.k == NK::Call || n.k == NK::Dispatch || n.conditional;
            if (!falls || n.next < 0) break;
            if (leader[size_t(n.next)]) {
                flowTo(n.next, s);
                break;
            }
            i = n.next;
        }
    }
    // the attributes once more from the final states (a node may have been stepped earlier with a better one)
    clob = RegSet{};
    for (auto& [i0, st] : at) {
        State s = st;
        int i = i0;
        while (i >= 0) {
            Node& n = fi.nodes[size_t(i)];
            step(n, s);
            const bool falls = n.k == NK::Op || n.k == NK::Call || n.k == NK::Dispatch || n.conditional;
            if (!falls || n.next < 0 || leader[size_t(n.next)]) break;
            i = n.next;
        }
    }
    // callee-saved registers read (other than to save them) before they are written, here or by a
    // function called (what calls only save on the stack does not count)
    RegSet use;
    const auto calleeUse = [&](const Node& n) {
        auto it = n.k == NK::Call || n.k == NK::Tail ? funcs_.find(n.target) : funcs_.end();
        return it == funcs_.end() ? RegSet{} : it->second.savedUse & kSaved;
    };
    {
        std::vector<RegSet> live(N);
        for (bool changed = true; changed;) {
            changed = false;
            for (size_t k = N; k-- > 0;) {
                const Node& n = fi.nodes[k];
                const RegSet after = n.next >= 0 ? live[size_t(n.next)] : RegSet{};
                RegSet l;
                if (n.k == NK::Op || n.conditional) l = after;
                if (n.k == NK::Jump) l |= live[size_t(n.to)];
                for (auto& c : n.cases)
                    if (c.second >= 0) l |= live[size_t(c.second)];
                if (n.k == NK::Call || n.k == NK::Dispatch) l |= (after - (callClob(n) & kSaved)) | calleeUse(n);
                if (n.k == NK::Tail || n.k == NK::DispTail) l |= calleeUse(n);
                l = (l - n.def) | ((n.use - n.saves) & kSaved);
                if (l != live[k]) live[k] = l, changed = true;
            }
        }
        use = live[size_t(fi.entry)];
    }
    if (cfg_.restores.count(fi.f->entry)) clob = RegSet{};
    // (both only grow over the rounds: while a callee is still unknown it counts as harmless)
    const RegSet uc = fi.savedUse | use, cc = fi.savedClob | clob;
    const bool changed = uc != fi.savedUse || cc != fi.savedClob;
    fi.savedUse = uc;
    fi.savedClob = cc;
    return changed;
}

// ------------------------------------------------------------------------------------------
// Calls, liveness
// ------------------------------------------------------------------------------------------
Live Program::callUse(const FuncInfo& fi, const Node& n) const {
    // The callee-saved registers are in the Ctx before every call: a compiled callee only saves them on
    // its stack, so its results do not depend on them - but code that reads uninitialized stack memory
    // (the game has some) then finds the leftovers it finds on the console. (~2% of the speed.)
    Live l{n.cold ? RegSet{2, 0, 0, 0, 0} : kSaved, {}};
    if ((n.k == NK::Call || n.k == NK::Tail) && !n.saveCtx) {
        auto it = funcs_.find(n.target);
        if (it != funcs_.end()) {
            const FuncInfo& t = it->second;
            (fi.careful ? l.s : l.w) |= t.in;
            l.w |= t.inWeak | argsBelow(t.in | t.inWeak);
            return l;
        }
    }
    // through a pointer; or OSSaveContext, which stores every register there is (what a compiled
    // caller left in the volatile ones is of no interest)
    l.w = kAbiArgs & kVolatile;
    return l;
}

RegSet Program::callClob(const Node& n) const {
    if (n.k == NK::Call || n.k == NK::Tail) {
        auto it = funcs_.find(n.target);
        if (it != funcs_.end()) return it->second.clobbers();
    }
    return kVolatile;
}

RegSet Program::afterCall(const Node& n, const std::vector<Live>& live) const {
    if (n.next < 0) return {};
    const Live& l = live[size_t(n.next)];
    return l.s | (l.w & kAbiRets);
}

void Program::liveness(const FuncInfo& fi, std::vector<Live>& live) const {
    const size_t N = fi.nodes.size();
    live.assign(N, Live{});
    const RegSet exit = fi.exitLive();
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t k = N; k-- > 0;) {
            const Node& n = fi.nodes[k];
            Live l;
            if ((n.k == NK::Op || n.conditional) && n.next >= 0) l = live[size_t(n.next)];
            switch (n.k) {
            case NK::Op:
            case NK::End: break;
            case NK::Jump: l |= live[size_t(n.to)]; break;
            case NK::Call:
            case NK::Dispatch: {
                const RegSet after = afterCall(n, live);
                l |= callUse(fi, n);
                l.s |= n.barrier ? after : after - callClob(n);
                break;
            }
            case NK::Ret: l.s |= exit; break;
            case NK::Tail:
            case NK::DispTail:
                l |= callUse(fi, n);
                l.s |= exit - callClob(n);
                break;
            case NK::Switch:
                for (auto& c : n.cases)
                    if (c.second >= 0) l |= live[size_t(c.second)];
                break;
            }
            l = l - n.def;
            l.s |= n.use;
            if (l != live[k]) live[k] = l, changed = true;
        }
    }
}

RegSet Program::flushSet(const FuncInfo& fi, const Node& n, const RegSet& dirtyNow) const {
    if (n.barrier) return dirtyNow & fi.touched;
    switch (n.k) {
    case NK::Call:
    case NK::Dispatch: return dirtyNow & (n.cold ? callUse(fi, n).all() | kSaved : callUse(fi, n).all());
    case NK::Ret: return dirtyNow & fi.exitLive();
    case NK::Tail:
    case NK::DispTail: return dirtyNow & (callUse(fi, n).all() | fi.exitLive());
    case NK::Switch: return dirtyNow & fi.touched;  // (a target outside the table: the interpreter goes on from there)
    default: return {};
    }
}

RegSet Program::reloadSet(const FuncInfo& fi, const Node& n, const std::vector<Live>& live) const {
    if (n.k != NK::Call && n.k != NK::Dispatch) return {};
    if (n.barrier) return fi.touched;
    // (registers this function never names stay in the Ctx for whoever reads them)
    return afterCall(n, live) & callClob(n) & fi.touched;
}

void Program::dirtiness(const FuncInfo& fi, const std::vector<Live>& live, std::vector<RegSet>& dirty) const {
    const size_t N = fi.nodes.size();
    dirty.assign(N, RegSet{});
    std::vector<u8> seen(N, 0);
    std::set<int> work{fi.entry};
    seen[size_t(fi.entry)] = 1;
    auto flowTo = [&](int to, const RegSet& d) {
        if (to < 0) return;
        const RegSet nd = dirty[size_t(to)] | d;
        if (!seen[size_t(to)] || nd != dirty[size_t(to)]) {
            seen[size_t(to)] = 1;
            dirty[size_t(to)] = nd;
            work.insert(to);
        }
    };
    while (!work.empty()) {
        const int i = *work.begin();
        work.erase(work.begin());
        const Node& n = fi.nodes[size_t(i)];
        const RegSet now = dirty[size_t(i)] | n.def;
        RegSet after = now;
        if (n.k == NK::Call || n.k == NK::Dispatch) {
            // (a volatile register nothing names again after the call is done with)
            if (!n.conditional) after = ((now - flushSet(fi, n, now)) - reloadSet(fi, n, live)) - (kVolatile - afterCall(n, live));
            if (n.barrier) after = RegSet{};
            if (n.cold) after |= now & kSaved;  // (the Ctx has their old values again)
        }
        if (n.k == NK::Jump) flowTo(n.to, now);
        for (auto& c : n.cases) flowTo(c.second, now);
        const bool falls = n.k == NK::Op || n.k == NK::Call || n.k == NK::Dispatch || n.conditional;
        if (falls) flowTo(n.next, after);
    }
}

// ------------------------------------------------------------------------------------------

void Program::prepare() {
    funcs_.clear();
    inlinedCalls = 0;
    called_ = an_.calledEntries();
    taken_.clear();
    for (auto& s : img_.sections) {
        u32 hi[32] = {};
        bool hasHi[32] = {};
        auto lim = an_.codeLimit.find(s.addr);
        for (u32 a = s.addr; a + 4 <= s.end(); a += 4) {
            const u32 w = img_.word(a);
            const bool code = s.text && (lim == an_.codeLimit.end() || a < lim->second);
            if (!code) {
                if (an_.funcs.count(w)) taken_.insert(w);
                continue;
            }
            if (op(w) == 15 && rA(w) == 0) hi[rD(w)] = uimm(w) << 16, hasHi[rD(w)] = true;
            else if ((op(w) == 14 || op(w) == 24) && rA(w) != 0) {
                const u32 b = op(w) == 14 ? rA(w) : rD(w);
                if (hasHi[b]) {
                    const u32 v = op(w) == 14 ? hi[b] + u32(simm(w)) : hi[b] | uimm(w);
                    if (an_.funcs.count(v)) taken_.insert(v);
                }
            }
        }
    }
    for (auto& [e, f] : an_.funcs) {
        if (!called_.count(e)) taken_.insert(e);
        FuncInfo& fi = funcs_[e];
        fi.hooked = cfg_.hooks.count(e) != 0;
        // the DOL's own code (SDK, OS, sound driver) reaches hardware registers through pointers
        fi.careful = e >= 0x80000000u;
        build(fi, f);
        readText(fi);
    }
}

// A function by itself (as if its callees restored everything): the callee-saved registers it
// does not put back, and the ones it reads from its caller. Compiled functions have neither.
RegSet Program::ownFailures(FuncInfo& fi, RegSet& reads) {
    const RegSet hook = fi.savedUse;
    interpret(fi);
    RegSet own = fi.savedClob;
    reads = fi.savedUse - RegSet{0x3FFFu, 0, 0, 0, 0} - hook;
    own.p = 0;  // (the second lanes of f14-f31 are only saved where paired singles are in use)
    fi.savedUse = hook;
    fi.savedClob = RegSet{};
    return own;
}

void Program::check(std::set<u32>& inside, std::map<u32, u32>& bases) {
    // (a table's address kept in a local variable over calls: taken for unchanged here, since the
    // table's entries then have to be code of the function anyway)
    trustLocals_ = true;
    prepare();
    std::set<u32> flowedInto;
    for (auto& [e, fi] : funcs_)
        for (const Node& n : fi.nodes)
            if (n.k == NK::Tail && n.target != e) flowedInto.insert(n.target);
    for (auto& [e, fi] : funcs_) {
        RegSet reads;
        const RegSet own = ownFailures(fi, reads);
        if ((own.any() || reads.any()) && flowedInto.count(e) && !called_.count(e)) inside.insert(e);
        for (size_t i = 0; i < fi.nodes.size(); i++) {
            if (fi.nodes[i].k != NK::DispTail || fi.nodes[i].conditional) continue;
            for (size_t k = i; k-- > 0 && i - k < 12;) {  // the load of the target before it
                const Node& n = fi.nodes[k];
                if (op(n.w) == 31 && xo10(n.w) == 23) {
                    if (n.table) bases[n.pc] = n.table;
                    break;
                }
            }
        }
    }
}

void Program::run() {
    prepare();

    // who calls whom
    std::unordered_map<u32, std::vector<u32>> callers;
    for (auto& [e, fi] : funcs_)
        for (const Node& n : fi.nodes)
            if ((n.k == NK::Call || n.k == NK::Tail) && funcs_.count(n.target)) callers[n.target].push_back(e);

    // Callee-saved registers: the functions that do not restore them by themselves, or read their
    // caller's (listed; hand-written code)
    for (auto& [e, fi] : funcs_) {
        RegSet reads;
        const RegSet own = ownFailures(fi, reads);
        if (!own.any() && !reads.any()) continue;
        auto nm = cfg_.names.find(e);
        char b[240];
        snprintf(b, sizeof b, "%08X %s%s%s: callee-saved registers not put back g=%08X f=%08X cr=%08X, read g=%08X f=%08X p=%08X cr=%08X", e,
                 nm == cfg_.names.end() ? "" : nm->second.c_str(), called_.count(e) ? " (called)" : "", taken_.count(e) ? " (address taken)" : "",
                 own.g, own.f, own.c, reads.g, reads.f, reads.p, reads.c);
        notes.push_back(b);
    }
    // then with what their callees do, until nothing changes
    {
        std::set<u32> work;
        for (auto& [e, fi] : funcs_) work.insert(e);
        while (!work.empty()) {
            const u32 e = *work.begin();
            work.erase(work.begin());
            if (interpret(funcs_[e]))
                for (u32 c : callers[e]) work.insert(c);
        }
    }
    for (auto& [e, fi] : funcs_) {
        interpret(fi);
        readText(fi);
    }
    {   // how far that spreads: callers of a function that loses the stack pointer lose everything
        size_t some = 0, sp = 0;
        std::string list;
        for (auto& [e, fi] : funcs_) {
            if (!fi.savedClob.any()) continue;
            some++;
            if (!(fi.savedClob.g & 2)) continue;
            sp++;
            if (list.size() < 400) {
                char b[16];
                snprintf(b, sizeof b, " %08X", e);
                list += b;
            }
        }
        char b[560];
        snprintf(b, sizeof b, "%zu functions may change callee-saved registers, %zu of them r1:%s", some, sp, list.c_str());
        notes.push_back(b);
    }
    for (auto& [e, fi] : funcs_) {
        for (const Node& n : fi.nodes) {
            if ((n.k == NK::Call && !n.cold) || n.k == NK::Dispatch || n.k == NK::Tail || n.k == NK::DispTail)
                fi.savedFlush |= callUse(fi, n).s & kSaved & fi.written;
            if ((n.poll || n.idle) && fi.written.g & 2) fi.savedFlush.g |= 2;
        }
        if (fi.full) fi.savedFlush |= kSaved & fi.written;
        // (mtmsr's text stores r1 itself)
        for (const Node& n : fi.nodes)
            if (n.k == NK::Op && op(n.w) == 31 && xo10(n.w) == 146 && fi.written.g & 2) fi.savedFlush.g |= 2;
    }

    // what calls may change
    for (auto& [e, fi] : funcs_) {
        fi.clob = fi.written & kVolatile;
        if (fi.hooked) fi.clob = kVolatile;
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (auto& [e, fi] : funcs_) {
            RegSet c = fi.clob;
            for (const Node& n : fi.nodes)
                if (n.k == NK::Call || n.k == NK::Dispatch || n.k == NK::Tail || n.k == NK::DispTail)
                    c |= callClob(n) & kVolatile;
            if (c != fi.clob) fi.clob = c, changed = true;
        }
    }

    // what calls read, and what is read after them
    for (auto& [e, fi] : funcs_) {
        fi.ret = kAbiRets & fi.clobbers();
        if (fi.hooked) fi.inWeak |= kAbiArgs & kVolatile;
    }
    std::vector<Live> live;
    int rounds = 0;
    for (bool changed = true; changed; rounds++) {
        changed = false;
        for (auto it = funcs_.rbegin(); it != funcs_.rend(); ++it) {
            const u32 e = it->first;
            FuncInfo& fi = it->second;
            liveness(fi, live);
            const Live& l = live[size_t(fi.entry)];
            const RegSet in = fi.in | (l.s & kVolatile), weak = fi.inWeak | (l.w & kVolatile);
            if (in != fi.in || weak != fi.inWeak) fi.in = in, fi.inWeak = weak, changed = true;
            for (const Node& n : fi.nodes) {
                RegSet after;
                if (n.k == NK::Call || n.k == NK::Dispatch) after = afterCall(n, live);
                else if (n.k == NK::Tail || n.k == NK::DispTail) after = fi.exitLive();
                else continue;
                after = after & callClob(n);
                auto t = (n.k == NK::Call || n.k == NK::Tail) ? funcs_.find(n.target) : funcs_.end();
                if (t != funcs_.end()) {
                    const RegSet r = t->second.ret | after;
                    if (r != t->second.ret) t->second.ret = r, changed = true;
                }
            }
        }
        if (rounds > 200) {
            notes.push_back("register analysis did not settle");
            break;
        }
    }
    // Calls through pointers follow the ABI (kAbiArgs in, kAbiRets out). What does not fit is listed:
    // functions whose address is taken that read more, and code that reads more after such a call.
    char b[300];
    for (auto& [e, fi] : funcs_) {
        liveness(fi, live);
        fi.entryLive = fi.full ? fi.touched : live[size_t(fi.entry)].all();
        const RegSet odd = fi.in - kAbiArgs;
        if (taken_.count(e) && odd.any()) {
            snprintf(b, sizeof b, "%08X (address taken) reads g=%08X f=%08X p=%08X cr=%08X x=%X", e, odd.g, odd.f, odd.p, odd.c, odd.x);
            notes.push_back(b);
        }
        for (const Node& n : fi.nodes) {
            if (n.k != NK::Dispatch || n.next < 0) continue;
            const RegSet after = (live[size_t(n.next)].s & kVolatile) - kAbiRets;
            if (!after.any()) continue;
            snprintf(b, sizeof b, "%08X: after the call through a pointer at %08X g=%08X f=%08X p=%08X cr=%08X x=%X is read", e, n.pc, after.g,
                     after.f, after.p, after.c, after.x);
            notes.push_back(b);
        }
    }
    snprintf(b, sizeof b, "registers: %d rounds, %zu calls expanded", rounds, inlinedCalls);
    notes.push_back(b);
}

}  // namespace flow
