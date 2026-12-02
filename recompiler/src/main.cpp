// nsmbw-recomp: statically recompiles a DOL's PowerPC code into C++.
//
//   nsmbw-recomp <main.dol> <output dir> [--symbols <file>] [--chunk <n>]
//
// Output (generated from the user's own game, never redistributed):
//   recomp.h            declarations of every recompiled function
//   funcs_NNN.cpp       function bodies
//   table.cpp           address -> function table for indirect calls
//   coverage.txt        which instructions are not translated yet, by count
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "dol.h"
#include "emit.h"
#include "rel.h"

namespace fs = std::filesystem;
using namespace recomp;

namespace {

struct Function {
    uint32_t start, end;
    std::string name;
};

// Symbol file: one "ADDRESS [name]" per line (hex, optional 0x). '#' starts a comment.
void load_symbols(const std::string& path, std::map<uint32_t, std::string>& out) {
    std::ifstream f(path);
    std::string line;
    while (std::getline(f, line)) {
        auto hash = line.find('#');
        if (hash != std::string::npos) line.resize(hash);
        std::istringstream ss(line);
        std::string addr, name;
        if (!(ss >> addr)) continue;
        ss >> name;
        out[uint32_t(std::stoul(addr, nullptr, 16))] = name;
    }
}

// Words in data sections that point into code: candidate jump-table targets.
std::set<uint32_t> code_pointers_in_data(const Dol& dol) {
    std::set<uint32_t> out;
    for (const auto& s : dol.sections) {
        if (s.is_text) continue;
        for (size_t off = 0; off + 4 <= s.data.size(); off += 4) {
            uint32_t v = (uint32_t(s.data[off]) << 24) | (uint32_t(s.data[off + 1]) << 16) |
                         (uint32_t(s.data[off + 2]) << 8) | s.data[off + 3];
            if (!(v & 3) && dol.text_section_for(v)) out.insert(v);
        }
    }
    return out;
}

std::string hexaddr(uint32_t a) {
    char b[16];
    std::snprintf(b, sizeof b, "0x%08Xu", a);
    return b;
}

// REL modules are linked at the top of MEM2, in the 12 MB IOS keeps for itself on a
// real Wii (0x93400000-0x94000000), so the game's own memory budget is untouched.
constexpr uint32_t kRelRegionEnd = 0x94000000;

// Conservative: true if the instruction may write GPR r.
bool writes_gpr(uint32_t raw, uint32_t r) {
    uint32_t op = raw >> 26, rt = (raw >> 21) & 31, ra = (raw >> 16) & 31;
    switch (op) {
    case 7: case 8: case 12: case 13: case 14: case 15: case 32: case 34: case 40: case 42: return rt == r;
    case 33: case 35: case 41: case 43: return rt == r || ra == r;           // load with update
    case 37: case 39: case 45: case 49: case 51: case 53: case 55: return ra == r;  // store with update
    case 46: return r >= rt;                                                 // lmw
    case 20: case 21: case 23: case 24: case 25: case 26: case 27: case 28: case 29: return ra == r;
    case 31: return rt == r || ra == r;
    default: return false;
    }
}

std::vector<Function> discover(const Dol& dol, const std::map<uint32_t, std::string>& symbols) {
    std::set<uint32_t> starts;
    starts.insert(dol.entry);
    for (auto& [a, n] : symbols)
        if (dol.text_section_for(a)) starts.insert(a);
    // Code addresses stored in data (callbacks, vtables, jump tables) can be reached
    // through bctr/bctrl, so each one starts a function. Splitting a function this way
    // is always safe: control that runs past a split continues with a tail call.
    for (uint32_t p : code_pointers_in_data(dol)) starts.insert(p);
    // Code addresses built in registers (lis rX,hi ; addi/ori rY,rX,lo), e.g. callbacks
    // passed to the printf core, also start functions.
    for (const auto& s : dol.sections) {
        if (!s.is_text) continue;
        for (uint32_t off = 0; off + 4 <= s.data.size(); off += 4) {
            uint32_t addr = s.address + off, raw;
            dol.text_word(addr, raw);
            if ((raw >> 26) != 15 || ((raw >> 16) & 31) != 0) continue;  // lis rX, hi
            uint32_t rx = (raw >> 21) & 31, hi = raw << 16;
            // Follow rX forward while it still holds the high half (compilers often
            // schedule the two halves far apart).
            for (uint32_t k = 1; k <= 64; ++k) {
                uint32_t nraw;
                if (!dol.text_word(addr + 4 * k, nraw)) break;
                uint32_t op = nraw >> 26, ra = (nraw >> 16) & 31, rt = (nraw >> 21) & 31;
                if (op == 14 && ra == rx && rt != rx) {  // addi rY,rX,lo (rX keeps its value)
                    uint32_t value = hi + uint32_t(int32_t(int16_t(nraw & 0xFFFF)));
                    if (!(value & 3) && dol.text_section_for(value)) starts.insert(value);
                    continue;
                }
                if ((op == 14 && ra == rx) || (op == 24 && rt == rx)) {  // addi rX,rX,lo / ori rY,rX,lo
                    uint32_t value = op == 14 ? hi + uint32_t(int32_t(int16_t(nraw & 0xFFFF))) : hi | (nraw & 0xFFFF);
                    if (!(value & 3) && dol.text_section_for(value)) starts.insert(value);
                    if (op == 14 || ra == rx) break;
                    continue;
                }
                if (writes_gpr(nraw, rx)) break;
                // Control flow: stop at unconditional transfers, and at calls if rX is volatile.
                if (op == 18 && !(nraw & 1)) break;
                if (op == 19 && (((nraw >> 1) & 0x3FF) == 16 || ((nraw >> 1) & 0x3FF) == 528) && ((nraw >> 21) & 0x14) == 0x14) break;
                if ((nraw & 1) && (op == 18 || op == 16 || op == 19) && (rx == 0 || (rx >= 3 && rx <= 12))) break;
            }
        }
    }
    // Code right after an unconditional blr / b / bctr that nothing in the program
    // branches to is the start of another function (reached through a pointer).
    {
        std::set<uint32_t> targets;
        for (const auto& s : dol.sections) {
            if (!s.is_text) continue;
            for (uint32_t off = 0; off + 4 <= s.data.size(); off += 4) {
                uint32_t addr = s.address + off, raw, t;
                dol.text_word(addr, raw);
                if (((raw >> 26) == 18 || (raw >> 26) == 16) && branch_target(addr, raw, t)) targets.insert(t);
            }
        }
        for (const auto& s : dol.sections) {
            if (!s.is_text) continue;
            for (uint32_t off = 0; off + 8 <= s.data.size(); off += 4) {
                uint32_t addr = s.address + off, raw, next;
                dol.text_word(addr, raw);
                dol.text_word(addr + 4, next);
                uint32_t op = raw >> 26;
                bool ends = raw == 0x4E800020 || raw == 0x4E800420 || (op == 18 && !(raw & 1));
                if (ends && next != 0 && !targets.count(addr + 4)) starts.insert(addr + 4);
            }
        }
    }
    for (const auto& s : dol.sections) {
        if (!s.is_text) continue;
        starts.insert(s.address);
        for (uint32_t off = 0; off + 4 <= s.data.size(); off += 4) {
            uint32_t addr = s.address + off, raw, t;
            dol.text_word(addr, raw);
            if ((raw >> 26) == 18 && (raw & 1) && branch_target(addr, raw, t) && dol.text_section_for(t) && !(t & 3))
                starts.insert(t);
        }
    }
    // Branches (not calls) that leave the function they sit in are tail calls into
    // another function: add their targets and repeat until nothing changes.
    for (bool changed = true; changed;) {
        changed = false;
        for (auto it = starts.begin(); it != starts.end(); ++it) {
            const Section* s = dol.text_section_for(*it);
            if (!s) continue;
            uint32_t sec_end = s->address + uint32_t(s->data.size());
            auto next = std::next(it);
            uint32_t end = (next != starts.end() && *next < sec_end) ? *next : sec_end;
            for (uint32_t a = *it; a < end; a += 4) {
                uint32_t raw, t;
                if (!dol.text_word(a, raw)) continue;
                uint32_t op = raw >> 26;
                bool is_branch = (op == 18 || op == 16) && !(raw & 1);
                if (is_branch && branch_target(a, raw, t) && (t < *it || t >= end) && !(t & 3) &&
                    dol.text_section_for(t) && starts.insert(t).second)
                    changed = true;
            }
        }
    }

    std::vector<Function> out;
    for (auto it = starts.begin(); it != starts.end(); ++it) {
        const Section* s = dol.text_section_for(*it);
        if (!s) continue;
        uint32_t sec_end = s->address + uint32_t(s->data.size());
        auto next = std::next(it);
        uint32_t end = (next != starts.end() && *next < sec_end) ? *next : sec_end;
        auto sym = symbols.find(*it);
        out.push_back({*it, end, sym != symbols.end() ? sym->second : ""});
    }
    return out;
}

std::string fn_name(uint32_t a) {
    char b[16];
    std::snprintf(b, sizeof b, "f_%08X", a);
    return b;
}

}  // namespace

// The runtime replaces the SDK's thread context switch. Its two functions are found by
// what they do with an OSContext (pointer in r3), so no per-game addresses are needed:
//   OSSaveContext: stmw r13,0x34(r3) and no rfi.
//   OSLoadContext: lhz rX,0x1A2(r3) (context state) and rfi.
template <typename Funcs>
void find_sdk_functions(const Dol& dol, const Funcs& funcs, std::map<uint32_t, std::string>& hle) {
    std::map<std::string, std::vector<uint32_t>> found;
    for (const auto& fn : funcs) {
        bool stmw13 = false, state_load = false, rfi = false;
        for (uint32_t a = fn.start; a < fn.end; a += 4) {
            uint32_t raw = 0;
            dol.text_word(a, raw);
            uint32_t op = raw >> 26, rs = (raw >> 21) & 31, ra = (raw >> 16) & 31, d = raw & 0xFFFF;
            if (op == 47 && rs == 13 && ra == 3 && d == 0x34) stmw13 = true;
            if (op == 40 && ra == 3 && d == 0x1A2) state_load = true;
            if (raw == 0x4C000064) rfi = true;
        }
        if (stmw13 && !rfi) found["OSSaveContext"].push_back(fn.start);
        if (state_load && rfi) found["OSLoadContext"].push_back(fn.start);
    }
    for (const char* name : {"OSSaveContext", "OSLoadContext"}) {
        bool listed = false;
        for (auto& [a, n] : hle) listed |= n == name;
        auto& at = found[name];
        if (listed) continue;
        if (at.size() == 1) {
            hle[at[0]] = name;
            std::printf("found %s at %08X\n", name, at[0]);
        } else {
            std::printf("could not pin down %s (%zu candidates); list it in the --hle file\n", name, at.size());
        }
    }
}

int main(int argc, char** argv) {
    std::vector<std::string> pos;
    std::string symbols_path, hle_path, rels_path;
    size_t chunk = 2000;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--symbols" && i + 1 < argc) symbols_path = argv[++i];
        else if (a == "--hle" && i + 1 < argc) hle_path = argv[++i];
        else if (a == "--rels" && i + 1 < argc) rels_path = argv[++i];
        else if (a == "--chunk" && i + 1 < argc) chunk = std::max<size_t>(1, std::stoul(argv[++i]));
        else pos.push_back(a);
    }
    if (pos.size() != 2) {
        std::fprintf(stderr, "usage: nsmbw-recomp <main.dol> <output dir> [--symbols <file>] [--hle <file>] [--rels <folder>] [--chunk <n>]\n");
        return 2;
    }
    Dol dol;
    std::string err;
    if (!dol.load(pos[0], err)) {
        std::fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    std::map<uint32_t, std::string> symbols;
    if (!symbols_path.empty()) load_symbols(symbols_path, symbols);
    // Functions with a high-level (host) replacement in the runtime. Same file format.
    std::map<uint32_t, std::string> hle;
    if (!hle_path.empty()) load_symbols(hle_path, hle);
    for (auto it = hle.begin(); it != hle.end();)  // idle loops are places inside functions, not functions
        if (it->second == "IdleLoop") g_idle_points.insert(it->first), it = hle.erase(it);
        else ++it;
    for (auto& [a, n] : hle) symbols.emplace(a, n);

    // REL modules (files/rels): linked at fixed addresses below the IPC buffer in MEM2
    // and translated together with main.dol.
    std::vector<rel::Module> modules;
    uint32_t rel_region = 0;
    if (!rels_path.empty()) {
        modules = rel::load_folder(rels_path, err);
        if (err.empty() && !modules.empty()) rel_region = rel::link_all(modules, kRelRegionEnd, err);
        if (!err.empty()) {
            std::fprintf(stderr, "error: %s\n", err.c_str());
            return 1;
        }
        for (const auto& m : modules)
            for (auto [site, target] : m.branch_targets) g_branch_override[site] = target;
        for (const auto& m : modules) {
            for (const auto& sec : rel::sections(m)) {
                if (sec.address < m.address || sec.address - m.address + uint64_t(sec.size) > m.image.size()) continue;  // bss
                Section s;
                s.address = sec.address;
                s.is_text = sec.exec;
                s.data.assign(m.image.begin() + (sec.address - m.address), m.image.begin() + (sec.address - m.address + sec.size));
                dol.sections.push_back(std::move(s));
            }
            const char* kinds[] = {"prolog", "epilog", "unresolved"};
            for (int k = 0; k < 3; ++k) {
                uint32_t a = uint32_t(m.image[0x34 + 4 * k]) << 24 | uint32_t(m.image[0x35 + 4 * k]) << 16 |
                             uint32_t(m.image[0x36 + 4 * k]) << 8 | m.image[0x37 + 4 * k];
                if (a) symbols.emplace(a, m.name + "_" + kinds[k]);
            }
            std::printf("module %s (id %u): %08X, %zu bytes, bss %08X +%X\n", m.name.c_str(), m.id, m.address,
                        m.image.size(), m.bss_address, m.bss_size);
        }
    }

    auto funcs = discover(dol, symbols);
    std::set<uint32_t> func_starts;
    for (auto& f : funcs) func_starts.insert(f.start);
    auto data_ptrs = code_pointers_in_data(dol);
    find_sdk_functions(dol, funcs, hle);

    fs::path out = pos[1];
    std::error_code ec;
    fs::create_directories(out, ec);
    {
        std::ofstream h(out / "recomp.h");
        h << "// Generated by nsmbw-recomp from your own game. Do not redistribute.\n#pragma once\n"
             "#include \"ppc_context.h\"\n\n";
        for (auto& f : funcs) h << "void " << fn_name(f.start) << "(ppc::Context& ctx);\n";
    }

    std::map<std::string, uint64_t> missing;
    uint64_t total = 0, handled = 0, padding = 0;
    EmitEnv env;
    env.is_function = [&](uint32_t a) { return func_starts.count(a) > 0; };

    for (size_t c = 0; c * chunk < funcs.size(); ++c) {
        char name[32];
        std::snprintf(name, sizeof name, "funcs_%03zu.cpp", c);
        std::ofstream o(out / name);
        o << "// Generated by nsmbw-recomp from your own game. Do not redistribute.\n"
             "#include \"recomp.h\"\n#include <cmath>\n#include <cstring>\n#include <climits>\n\n"
             "#if defined(__GNUC__)\n#pragma GCC diagnostic ignored \"-Wunused-label\"\n#endif\n\n";
        for (size_t i = c * chunk; i < std::min(funcs.size(), (c + 1) * chunk); ++i) {
            const auto& fn = funcs[i];
            env.func_start = fn.start;
            env.func_end = fn.end;
            // Labels: direct branch targets and jump-table entries inside this function.
            std::set<uint32_t> labels;
            for (uint32_t a = fn.start; a < fn.end; a += 4) {
                uint32_t raw, t;
                if (dol.text_word(a, raw) && ((raw >> 26) == 16 || ((raw >> 26) == 18 && !(raw & 1))) &&
                    branch_target(a, raw, t) && t >= fn.start && t < fn.end)
                    labels.insert(t);
            }
            std::vector<uint32_t> table_targets;
            for (auto it = data_ptrs.lower_bound(fn.start); it != data_ptrs.end() && *it < fn.end; ++it) {
                labels.insert(*it);
                table_targets.push_back(*it);
            }

            std::ostringstream body;
            bool uses_dispatch = false;
            uint32_t last_raw = 0;
            for (uint32_t a = fn.start; a < fn.end; a += 4) {
                uint32_t raw = 0;
                dol.text_word(a, raw);
                char lbl[24];
                std::snprintf(lbl, sizeof lbl, "L_%08X:\n", a);
                if (labels.count(a)) body << lbl;
                if (raw == 0) {  // alignment padding between functions
                    ++padding;
                    continue;
                }
                last_raw = raw;
                EmitResult r = emit_instruction(a, raw, env);
                ++total;
                if (r.handled) ++handled;
                else ++missing[r.mnemonic];
                if (r.code.find("bctr_dispatch_") != std::string::npos) uses_dispatch = true;
                char addr[16];
                std::snprintf(addr, sizeof addr, "%08X", a);
                body << "    " << r.code << " // " << addr << "\n";
            }
            // Falling off the end continues into the next function, unless the last
            // instruction was an unconditional blr / b / bctr.
            uint32_t lop = last_raw >> 26;
            bool ends_flow = last_raw == 0x4E800020 || last_raw == 0x4E800420 || (lop == 18 && !(last_raw & 1)) ||
                             (lop == 16 && ((last_raw >> 21) & 0x14) == 0x14 && !(last_raw & 1));
            if (!ends_flow) {
                if (func_starts.count(fn.end)) body << "    PPC_TAILCALL(" << fn_name(fn.end) << ");\n";
                else body << "    return;\n";
            }
            if (uses_dispatch) {
                body << "bctr_dispatch_:\n    switch (ctx.ctr) {\n";
                for (uint32_t t : table_targets)
                {
                    char cs[64];
                    std::snprintf(cs, sizeof cs, "    case 0x%08Xu: goto L_%08X;\n", t, t);
                    body << cs;
                }
                body << "    default: PPC_TAILCALL_INDIRECT(ctx.ctr);\n    }\n";
            }

            if (!fn.name.empty()) o << "// " << fn.name << "\n";
            o << "void " << fn_name(fn.start)
              << "(ppc::Context& ctx) {\n    auto& r = ctx.gpr;\n    auto& f = ctx.fpr;\n    (void)r; (void)f;\n    PPC_TRACE(" << hexaddr(fn.start) << ");\n"
              << (hle.count(fn.start) ? "    if (ppc::hle_dispatch(ctx, " + hexaddr(fn.start) + ")) return;\n" : std::string())
              << body.str() << "}\n\n";
        }
    }

    {
        std::ofstream t(out / "table.cpp");
        t << "// Generated by nsmbw-recomp. Do not redistribute.\n#include \"recomp.h\"\n\n"
             "namespace ppc {\nconst FunctionEntry kFunctionTable[] = {\n";
        for (auto& f : funcs) t << "    {0x" << std::hex << std::uppercase << f.start << std::dec << "u, " << fn_name(f.start) << "},\n";
        t << "};\nconst uint32_t kFunctionCount = " << funcs.size() << ";\n";
        t << "const HleEntry kHleTable[] = {\n";
        for (auto& [a, n] : hle) t << "    {" << hexaddr(a) << ", \"" << n << "\"},\n";
        t << "    {0, nullptr}\n};\n";
        // REL modules: where each was linked, so the runtime places it there too.
        t << "const RelModuleEntry kRelModules[] = {\n";
        for (auto& m : modules)
            t << "    {" << m.id << "u, " << hexaddr(m.address) << ", " << hexaddr(m.bss_address) << ", " << m.bss_size << "u, "
              << m.image.size() << "u, \"" << m.name << "\"},\n";
        t << "    {0, 0, 0, 0, 0, nullptr}\n};\nconst uint32_t kRelRegionStart = " << hexaddr(rel_region) << ";\n";
        t << "}  // namespace ppc\n";
    }

    std::vector<std::pair<uint64_t, std::string>> sorted;
    for (auto& [k, v] : missing) sorted.push_back({v, k});
    std::sort(sorted.rbegin(), sorted.rend());
    std::ofstream cov(out / "coverage.txt");
    char line[256];
    std::snprintf(line, sizeof line, "functions: %zu\ninstructions: %llu (plus %llu padding words)\ntranslated: %llu (%.2f%%)\n\nnot yet translated:\n",
                  funcs.size(), (unsigned long long)total, (unsigned long long)padding, (unsigned long long)handled,
                  total ? 100.0 * double(handled) / double(total) : 0.0);
    cov << line;
    std::printf("%s", line);
    for (size_t i = 0; i < sorted.size(); ++i) {
        std::snprintf(line, sizeof line, "  %-14s %llu\n", sorted[i].second.c_str(), (unsigned long long)sorted[i].first);
        cov << line;
        if (i < 15) std::printf("%s", line);
    }
    return 0;
}
