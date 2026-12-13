#pragma once
#include <string>

#include "analysis.h"
#include "flow.h"

using flow::s32;
using flow::u32;
using s64 = int64_t;

// The C++ text of a node of a function's graph (what the node reads and writes is read off it)
struct NodeText : flow::TextGen {
    void text(const flow::FuncInfo& fi, flow::Node& n) const override;
};

class Emitter {
public:
    Emitter(const Image& img, const Analysis& an, const Config& cfg) : img_(img), an_(an), cfg_(cfg), prog_(img, an, cfg, text_) {
        prog_.run();
    }
    bool write(const std::string& outDir, int files);
    const flow::Program& program() const { return prog_; }

private:
    std::string fn(u32 a) const;
    void function(const Function& f, std::string& o, const std::string& name, size_t index) const;
    static bool writeFile(const std::string& path, const std::string& text);

    const Image& img_;
    const Analysis& an_;
    const Config& cfg_;
    NodeText text_;
    flow::Program prog_;
    std::map<u32, u32> index_;  // function -> its place in the table (g_fnFlags)
};
