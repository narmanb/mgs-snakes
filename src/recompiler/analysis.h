// Function discovery for a DOL without symbols.
#pragma once
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "image.h"

struct JumpTable {
    uint32_t table = 0;
    std::vector<uint32_t> targets;
    bool guessed = false;  // no bounds check found: size inferred from the entries
};

struct Function {
    uint32_t entry = 0;
    std::vector<uint32_t> insns;            // sorted
    std::set<uint32_t> labels;              // branch targets inside the body
    std::map<uint32_t, JumpTable> tables;   // bctr address -> table
    std::set<uint32_t> tailEntries;         // fallthrough/branch into another entry: call + return
    // Code addresses the function loads into LR itself (lis/addi + mtlr) before branching away:
    // the blr that ends the branch target "returns" into this function (hand-written assembly).
    // Labels in the body. No release of this game has any; the register analysis (flow.cpp) does not
    // know them, and main.cpp stops when one turns up.
    std::set<uint32_t> lrTargets;
};

struct Config {
    std::map<uint32_t, std::string> names;   // symbols.txt: addr -> name
    std::map<uint32_t, std::string> hooks;   // hooks.txt: replaced by hle_<name>
    std::set<uint32_t> saveCtx;              // functions that return twice (OSSaveContext)
    std::set<uint32_t> extraEntries;         // entries the analysis cannot see
    std::set<uint32_t> notEntries;           // false positives to drop
    std::set<uint32_t> idleLoops;            // spin-wait loop heads: block until an event is due
    std::set<uint32_t> noPollLoops;          // loop heads whose back-edges take no interrupts
    std::set<uint32_t> restores;             // leave their callers' callee-saved registers alone, whatever it looks like
    std::set<uint32_t> noInline;             // never expanded at their calls (the runtime flags them)
    std::vector<std::string> notes;
    std::vector<uint32_t> embedded;          // layout.txt "embedded <addr>": DOL images inside the DOL
    // layout.txt "rel <disc path> <module addr> <bss addr>": a module linked ahead of time
    struct Rel {
        std::string path;
        uint32_t addr, bss;
    };
    std::vector<Rel> rels;
    // the release (its game ID): the code goes into namespace rt::<region>, with a RegionCode table
    std::string region = "GGSEA4";
    // hooks.txt: the config dir's own, else hooksPath (the hooks are by name: the USA list serves
    // every release whose symbols.txt names the same functions)
    bool load(const std::string& dir, const std::string& hooksPath = {});
};

class Analysis {
public:
    Analysis(const Image& img, const Config& cfg) : img_(img), cfg_(cfg) {}
    void run();
    // What the register analysis (flow.cpp) found out about the first result: the tables whose
    // base a register or a stack slot held (the lwzx that reads one -> its address), and entries
    // that are no functions but places inside one. Bodies are built again. False: nothing new.
    bool refine(const std::map<uint32_t, uint32_t>& bases, const std::set<uint32_t>& drop);
    std::set<uint32_t> calledEntries() const;  // targets of bl, and the entries known from outside

    std::set<uint32_t> entries;
    std::map<uint32_t, Function> funcs;
    std::map<uint32_t, uint32_t> codeLimit;  // section start -> end of code (data follows)
    std::vector<std::string> notes;

private:
    bool inText(uint32_t a) const;
    bool inCode(uint32_t a) const;
    bool walk(uint32_t entry, Function* out, std::vector<uint32_t>* calls, bool limitToCode);
    bool findJumpTable(uint32_t bctr, JumpTable& jt) const;
    void scanConstants(std::set<uint32_t>& cands) const;
    void scanData(std::set<uint32_t>& cands, const std::set<uint32_t>& tableWords) const;
    void scanGaps(std::set<uint32_t>& cands) const;

    const Image& img_;
    const Config& cfg_;
    std::map<uint32_t, uint32_t> tableBases_;
};
