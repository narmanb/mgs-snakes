// Whole-program register analysis for the emitter (emit.cpp).
//
// The emitter keeps the guest's registers in locals of the C++ function, so that the compiler
// sees values instead of memory. The register file in Ctx is only how functions hand registers to
// each other, and this analysis decides what has to be in it when:
//
//   * a call:   the registers the callee may read (use), as far as this function changed them
//   * after it: the registers read again here that the callee may have changed (clob)
//   * a return: the registers some caller reads after it (ret)
//
// Callee-saved registers (r14-r31, f14-f31, cr2-cr4) are not read back after a call: that each
// function restores them is proven, not assumed (an abstract interpretation that follows the
// saved values through the stack slots); the few that do not (hand-written OS code) are treated
// as changing them.
//
// The same interpretation tells the emitter what an address is made of (the stack, small data, a
// constant: hardware register, FIFO, ...) and which floating-point registers hold single values.
#pragma once
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "analysis.h"

namespace flow {

using u8 = uint8_t;
using u32 = uint32_t;
using s32 = int32_t;

constexpr u32 kXCtr = 1, kXCa = 2;

// Sets of registers: GPRs, FPRs (first lane), paired singles' second lanes, CR bits (bit 0 = LT of
// cr0, as PowerPC numbers them), CTR and CA.
struct RegSet {
    u32 g = 0, f = 0, p = 0, c = 0, x = 0;
    RegSet operator|(const RegSet& o) const { return {g | o.g, f | o.f, p | o.p, c | o.c, x | o.x}; }
    RegSet operator&(const RegSet& o) const { return {g & o.g, f & o.f, p & o.p, c & o.c, x & o.x}; }
    RegSet operator-(const RegSet& o) const { return {g & ~o.g, f & ~o.f, p & ~o.p, c & ~o.c, x & ~o.x}; }
    RegSet& operator|=(const RegSet& o) { return *this = *this | o; }
    bool operator==(const RegSet& o) const { return g == o.g && f == o.f && p == o.p && c == o.c && x == o.x; }
    bool operator!=(const RegSet& o) const { return !(*this == o); }
    bool any() const { return g || f || p || c || x; }
};

// What may be read later. Compiled code sets a call's arguments after the call before it (or hands
// on its own): a volatile register not set since then holds leftovers, whatever the callee reads
// (a printf saves every argument register, a call through a pointer may take any). So what callees
// read (weak) does not keep a register alive across an earlier call; what this function's own
// instructions read (strong) does. In the SDK's code, some of it hand-written, callees count as strong.
struct Live {
    RegSet s, w;
    RegSet all() const { return s | w; }
    Live& operator|=(const Live& o) {
        s |= o.s;
        w |= o.w;
        return *this;
    }
    Live operator-(const RegSet& r) const { return {s - r, w - r}; }
    bool operator!=(const Live& o) const { return s != o.s || w != o.w; }
};

// cr2-cr4 as bits of RegSet::c
constexpr u32 kCrSaved = 0x000FFF00u;
// The EABI's registers: callee-saved (with r1, r2 and r13, which nothing changes for good) and
// the rest
const RegSet kSaved{0xFFFFC000u | (1u << 1) | (1u << 2) | (1u << 13), 0xFFFFC000u, 0xFFFFC000u, kCrSaved, 0};
const RegSet kVolatile{0x00001FF9u, 0x00003FFFu, 0x00003FFFu, ~kCrSaved, kXCtr | kXCa};

enum class NK : u8 {
    Op,        // falls through
    Call,      // a known function
    Dispatch,  // through a pointer (expr)
    Jump,      // to another node
    Ret,
    Tail,      // into another function, then return
    DispTail,  // through a pointer, then return
    Switch,    // a jump table
    End,       // does not come back (rfi, an illegal instruction)
};

// How an address is known (Node::cls)
enum class Addr : u8 {
    Any,      // unknown
    Direct,   // MEM1 for certain: the stack, small data, a constant
    Vm,       // a constant in the VM region
    Io,       // a constant hardware register (Node::caddr)
    Pipe,     // the write-gather pipe
};

struct Node {
    u32 pc = 0, w = 0;
    NK k = NK::Op;
    bool conditional = false;   // only if cond holds; else on to next
    bool poll = false, idle = false;  // Jump backwards: interrupts are taken first / wait for one
    bool barrier = false;       // reads and changes the whole Ctx by number or not at all predictably
    bool saveCtx = false;       // Call of a function that returns twice
    u32 target = 0;             // Call, Tail: the function
    int to = -1;                // Jump: the node
    int next = -1;              // the node after this one (-1: none)
    std::vector<std::pair<u32, int>> cases;  // Switch
    u32 inlined = 0;            // the function this came from when it was expanded here
    // In front of an expanded function, a Jump taken when that function's flag is set (traced, or its
    // code changed by a mod), to the Call that stands for the expansion then (cold: it leaves the Ctx's
    // callee-saved registers as they were, so that the function around it need not keep them there)
    u32 guard = 0;
    bool cold = false;
    // what the interpretation found (attr), for the emitter
    Addr cls = Addr::Any;
    u32 caddr = 0;
    bool sA = false, sB = false, sC = false, sD = false;  // FPR operands that hold single values
    bool rawD = false;          // rD / rS's FPR still holds what an lfs loaded (its bits in a local)
    u8 crEntry = 0;             // CR fields (bit n = crn) that still hold the caller's values
    RegSet saves;               // callee-saved registers this only puts on the stack
    u32 table = 0;              // lwzx: the constant one of its registers holds
    // from the emitted text
    std::string pre, cond, expr;
    RegSet use, def;
};

struct FuncInfo {
    const Function* f = nullptr;
    std::vector<Node> nodes;
    int entry = 0;
    bool hooked = false;
    bool full = false;       // has a barrier: every register it touches goes through the Ctx there
    bool careful = false;    // SDK / OS code: unknown addresses may be hardware registers
    RegSet touched;          // registers read or written here
    RegSet written;
    RegSet savedUse;         // callee-saved registers whose value at entry is read (not just saved)
    RegSet savedClob;        // callee-saved registers not put back
    RegSet savedFlush;       // callee-saved registers whose Ctx copy this function changes itself
    RegSet clob;             // volatile registers that may change
    RegSet in;               // volatile registers read before written
    RegSet inWeak;           // the same, but only by a call through a pointer for all that is known
    RegSet ret;              // registers callers read after it returns
    RegSet entryLive;        // loaded into locals at entry
    RegSet clobbers() const { return clob | savedClob; }
    RegSet exitLive() const { return ret | savedFlush; }
};

// Supplies the text of a node (emit.cpp), from which its registers are read off.
struct TextGen {
    virtual ~TextGen() = default;
    virtual void text(const FuncInfo& fi, Node& n) const = 0;
};

class Program {
public:
    Program(const Image& img, const Analysis& an, const Config& cfg, const TextGen& gen)
        : img_(img), an_(an), cfg_(cfg), gen_(gen) {}
    // Entries that are no functions (code inside one: it uses its caller's frame), and the jump
    // tables whose base only this analysis sees: for Analysis::refine, before run().
    void check(std::set<u32>& inside, std::map<u32, u32>& bases);
    void run();

    const FuncInfo& info(u32 entry) const { return funcs_.at(entry); }
    // what a call of the function reads and changes
    Live callUse(const FuncInfo& fi, const Node& n) const;
    RegSet callClob(const Node& n) const;

    // per node: live before it, and changed here but not in the Ctx yet before it
    void liveness(const FuncInfo& fi, std::vector<Live>& live) const;
    void dirtiness(const FuncInfo& fi, const std::vector<Live>& live, std::vector<RegSet>& dirty) const;
    // what is read after a call returns, as far as a callee can have left it there
    RegSet afterCall(const Node& n, const std::vector<Live>& live) const;
    // registers written back to the Ctx by a node that leaves the function (or calls)
    RegSet flushSet(const FuncInfo& fi, const Node& n, const RegSet& dirtyNow) const;
    // registers read back from the Ctx after a call
    RegSet reloadSet(const FuncInfo& fi, const Node& n, const std::vector<Live>& live) const;

    std::vector<std::string> notes;
    size_t inlinedCalls = 0;

    static RegSet scanUses(const std::string& s, RegSet& defs);

private:
    void build(FuncInfo& fi, const Function& f);
    void addBody(FuncInfo& fi, const Function& f);
    // helper: the function saves or restores the caller's registers (_savegpr_N ...)
    bool inlineBody(u32 entry, std::vector<u32>& pcs, bool& helper) const;
    bool interpret(FuncInfo& fi);
    void readText(FuncInfo& fi);
    void prepare();
    RegSet ownFailures(FuncInfo& fi, RegSet& reads);

    const Image& img_;
    const Analysis& an_;
    const Config& cfg_;
    const TextGen& gen_;
    std::map<u32, FuncInfo> funcs_;
    bool trustLocals_ = false;  // the interpretation keeps what local variables hold over calls (check)
    std::set<u32> called_, taken_;  // by bl; address in data or code constants, or not called at all
};

}  // namespace flow
