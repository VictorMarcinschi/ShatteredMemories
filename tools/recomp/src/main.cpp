// shsm_recomp: Broadway (PowerPC 750CL + paired singles) -> C++ static recompiler.
//   shsm_recomp disasm <main.dol> <out.txt>   every .text word in objdump -M broadway,raw syntax
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <vector>

#include "analysis.h"
#include "codegen.h"
#include "dol.h"
#include "hdtex.h"
#include "icon.h"
#include "ppc.h"
#include "rso.h"

namespace {
// raw_addr != 0: a raw code blob (a module's relocated code section from generate-rso's dump dir).
int cmd_disasm(const char* dol_path, const char* out_path, uint32_t raw_addr = 0) {
  shsm::Dol dol;
  std::string err;
  if (raw_addr ? !dol.load_raw(dol_path, raw_addr, &err) : !dol.load(dol_path, &err)) {
    std::fprintf(stderr, "shsm_recomp: %s\n", err.c_str());
    return 1;
  }
  FILE* out = std::fopen(out_path, "w");
  if (!out) {
    std::fprintf(stderr, "shsm_recomp: cannot write %s\n", out_path);
    return 1;
  }
  size_t words = 0, invalid = 0;
  for (const auto& s : dol.sections) {
    if (!s.text) continue;
    for (uint32_t a = s.addr; a < s.addr + s.size; a += 4) {
      auto in = shsm::ppc::decode(s.word(a));
      if (in.op == shsm::ppc::Op::Invalid) ++invalid;
      std::fprintf(out, "%08x:\t%s\n", a, shsm::ppc::disasm(in, a).c_str());
      ++words;
    }
  }
  std::fclose(out);
  std::fprintf(stderr, "shsm_recomp disasm: %zu words, %zu invalid\n", words, invalid);
  return 0;
}
}  // namespace

int cmd_functions(const char* dol_path, const char* out_path, const char* cfg_path) {
  shsm::Dol dol;
  std::string err;
  if (!dol.load(dol_path, &err)) {
    std::fprintf(stderr, "shsm_recomp: %s\n", err.c_str());
    return 1;
  }
  shsm::AnalysisConfig cfg;
  if (cfg_path && !cfg.load(cfg_path, &err)) {
    std::fprintf(stderr, "shsm_recomp: %s\n", err.c_str());
    return 1;
  }
  shsm::Analysis an = shsm::analyze(dol, cfg);
  FILE* out = std::fopen(out_path, "w");
  if (!out) return 1;
  std::map<uint32_t, size_t> by_src;
  uint64_t covered = 0, text = 0;
  for (auto& s : dol.sections)
    if (s.text) text += s.size;
  for (auto& [st, f] : an.funcs) {
    std::fprintf(out, "func %08x %08x %08x %s\n", f.start, f.end, f.body_end, shsm::src_string(f.src).c_str());
    covered += f.end - f.start;
    for (int i = 0; i < 9; ++i)
      if (f.src & (1u << i)) by_src[1u << i]++;
  }
  size_t bounded = 0, entries = 0;
  for (auto& t : an.tables) {
    bounded += t.bounded;
    entries += t.count;
    std::fprintf(out, "jumptable %08x table %08x count %u %s\n", t.bctr, t.table, t.count, t.bounded ? "bounded" : "scanned");
  }
  for (uint32_t a : an.unresolved_bctr) std::fprintf(out, "unresolved_bctr %08x\n", a);
  for (uint32_t a : an.fallthrough) std::fprintf(out, "fallthrough %08x\n", a);
  for (uint32_t a : an.invalid_in_body) std::fprintf(out, "invalid_in_body %08x\n", a);
  for (uint32_t a : an.branch_into_body) std::fprintf(out, "branch_into_body %08x\n", a);
  for (uint32_t a : an.gap_after_bctr) std::fprintf(out, "gap_after_bctr %08x\n", a);
  for (uint32_t a : an.rejected_weak) std::fprintf(out, "rejected_weak %08x\n", a);
  for (auto& [pc, a] : an.text_data_refs) std::fprintf(out, "text_data_ref %08x %08x\n", pc, a);
  for (auto& d : cfg.data) std::fprintf(out, "data %08x %08x %s\n", d.start, d.end, d.name.c_str());
  std::fclose(out);
  std::fprintf(stderr, "functions %zu  text covered 0x%llx / 0x%llx (from first start)\n", an.funcs.size(),
               (unsigned long long)covered, (unsigned long long)text);
  std::fprintf(stderr, "eti code 0x%08x size 0x%x\n", an.eti_code_start, an.eti_code_size);
  for (auto& [bit, n] : by_src) std::fprintf(stderr, "  src %-8s %zu\n", shsm::src_string(bit).c_str(), n);
  std::fprintf(stderr, "jump tables %zu (%zu bounded, %zu entries, %zu labels)  unresolved bctr %zu\n",
               an.tables.size(), bounded, entries, an.labels.size(), an.unresolved_bctr.size());
  std::fprintf(stderr,
               "fallthrough %zu  invalid_in_body %zu  branch_into_body %zu  gap_after_bctr %zu  rejected_weak %zu  "
               "rejected_tail %zu  data bytes 0x%x\n",
               an.fallthrough.size(), an.invalid_in_body.size(), an.branch_into_body.size(), an.gap_after_bctr.size(),
               an.rejected_weak.size(), an.rejected_tail.size(), an.data_bytes);
  std::fprintf(stderr, "code pointers with a hoisted lis %zu  lis+d(rX) data refs into text %zu\n", an.hoisted_codeptr,
               an.text_data_refs.size());
  return 0;
}

int cmd_generate(const char* dol_path, const char* cfg_path, const char* hle_path, const char* out_dir,
                 uint32_t raw_addr = 0) {
  shsm::Dol dol;
  std::string err;
  if (raw_addr ? !dol.load_raw(dol_path, raw_addr, &err) : !dol.load(dol_path, &err)) {
    std::fprintf(stderr, "shsm_recomp: %s\n", err.c_str());
    return 1;
  }
  shsm::AnalysisConfig acfg;
  if (!acfg.load(cfg_path, &err)) {
    std::fprintf(stderr, "shsm_recomp: %s\n", err.c_str());
    return 1;
  }
  shsm::CodegenConfig gcfg;
  gcfg.out_dir = out_dir;
  if (!gcfg.load_hle(hle_path, &err)) {
    std::fprintf(stderr, "shsm_recomp: %s\n", err.c_str());
    return 1;
  }
  {  // symbols.txt beside hle.txt (title addresses for the runtime), optional
    std::string sym = hle_path;
    auto slash = sym.find_last_of("/\\");
    sym = (slash == std::string::npos ? std::string() : sym.substr(0, slash + 1)) + "symbols.txt";
    if (FILE* f = std::fopen(sym.c_str(), "r")) {
      std::fclose(f);
      if (!gcfg.load_symbols(sym, &err)) {
        std::fprintf(stderr, "shsm_recomp: %s\n", err.c_str());
        return 1;
      }
    }
  }
  shsm::Analysis an = shsm::analyze(dol, acfg);
  if (!an.invalid_in_body.empty() || !an.branch_into_body.empty()) {
    std::fprintf(stderr, "shsm_recomp: analysis not clean (invalid_in_body %zu, branch_into_body %zu)\n",
                 an.invalid_in_body.size(), an.branch_into_body.size());
    return 1;
  }
  shsm::CodegenStats st;
  if (!shsm::generate(an, gcfg, &st, &err)) {
    std::fprintf(stderr, "shsm_recomp: %s\n", err.c_str());
    return 1;
  }
  // A DOL without modules still links: empty module tables until `generate-rso` writes the real ones
  // (not for test blobs: ppc_semantics has its own stub).
  if (!raw_addr && !std::filesystem::exists(std::string(out_dir) + "/rso_table.cpp")) shsm::write_module_tables({}, gcfg, &err);
  std::fprintf(stderr,
               "generated %zu functions (%zu HLE), %zu instructions, %zu tail calls, %zu fall-throughs, "
               "%zu switch tables, %zu indirect jumps, %zu indirect calls -> %s\n",
               st.functions, st.hle, st.instructions, st.tail_calls, st.fallthroughs, st.switch_tables,
               st.indirect_jumps, st.indirect_calls, out_dir);
  return 0;
}

// RSO modules: every <rso dir>/*.rso is translated against <rso dir>/selfile.sel, whose section
// numbers map to DOL addresses through sel_sections.txt ("<elf section> <base> [name]").
// Nominal load addresses are packed from 0x7F000000 in file-name order (never valid guest
// addresses; the generated code is relative to the real load address, docs/RECOMPILER.md).
int cmd_generate_rso(const char* rso_dir, const char* sel_sections_path, const char* out_dir, const char* dump_dir) {
  namespace fs = std::filesystem;
  std::string err;
  if (dump_dir) fs::create_directories(dump_dir);
  std::map<int, uint32_t> bases;
  {
    std::ifstream in(sel_sections_path);
    if (!in) {
      std::fprintf(stderr, "shsm_recomp: cannot open %s\n", sel_sections_path);
      return 1;
    }
    std::string line;
    while (std::getline(in, line)) {
      auto hash = line.find('#');
      if (hash != std::string::npos) line.resize(hash);
      std::istringstream ss(line);
      int sec;
      std::string base;
      if (ss >> sec >> base) bases[sec] = uint32_t(std::strtoul(base.c_str(), nullptr, 0));
    }
  }
  shsm::SelFile sel;
  if (!sel.load((fs::path(rso_dir) / "selfile.sel").string(), bases, &err)) {
    std::fprintf(stderr, "shsm_recomp: %s\n", err.c_str());
    return 1;
  }
  std::vector<std::string> files;
  for (auto& e : fs::directory_iterator(rso_dir))
    if (e.is_regular_file() && e.path().extension() == ".rso") files.push_back(e.path().string());
  std::sort(files.begin(), files.end());
  std::vector<std::unique_ptr<shsm::Dol>> dols;
  std::vector<std::unique_ptr<shsm::Analysis>> analyses;
  std::vector<const shsm::Analysis*> ptrs;
  shsm::CodegenConfig gcfg;
  gcfg.out_dir = out_dir;
  shsm::CodegenStats total;
  uint32_t nominal = 0x7F000000u;
  size_t module_bytes = 0;
  size_t total_unresolved_imports = 0;
  for (size_t i = 0; i < files.size(); ++i) {
    auto dol = std::make_unique<shsm::Dol>();
    if (!shsm::load_rso(files[i], sel, int(i), nominal, dol.get(), &err)) {
      std::fprintf(stderr, "shsm_recomp: %s\n", err.c_str());
      return 1;
    }
    uint32_t end = nominal;
    for (auto& s : dol->sections) end = std::max(end, s.addr + s.size);
    nominal = (end + 0xFFFu) & ~0xFFFu;
    shsm::AnalysisConfig acfg;
    for (auto& [name, addr] : dol->exports) acfg.functions.push_back(addr);
    auto an = std::make_unique<shsm::Analysis>(shsm::analyze(*dol, acfg));
    uint32_t code = 0, covered = 0;
    for (auto& s : dol->sections)
      if (s.text) code += s.size;
    for (auto& [a, f] : an->funcs) covered += f.end - f.start;
    if (dump_dir) {  // the relocated code section (for the objdump decoder check) and the function list
      for (auto& s : dol->sections)
        if (s.text) {
          std::ofstream((fs::path(dump_dir) / (dol->module_name + ".bin")).string(), std::ios::binary)
              .write(reinterpret_cast<const char*>(s.bytes.data()), std::streamsize(s.bytes.size()));
          std::ofstream info((fs::path(dump_dir) / (dol->module_name + ".txt")).string());
          info << "code 0x" << std::hex << s.addr << " size 0x" << s.size << " nominal_base 0x" << dol->nominal_base << "\n";
          for (auto& [a, f] : an->funcs)
            info << "func " << std::hex << f.start << " " << f.end << " " << f.body_end << " " << shsm::src_string(f.src) << "\n";
          for (uint32_t a : an->branch_into_body) info << "branch_into_body " << std::hex << a << "\n";
          for (uint32_t a : an->invalid_in_body) info << "invalid_in_body " << std::hex << a << "\n";
          for (uint32_t a : an->unresolved_bctr) info << "unresolved_bctr " << std::hex << a << "\n";
          for (auto& [n, a] : dol->exports) info << "export " << n << " " << std::hex << a << "\n";
        }
    }
    if (!an->invalid_in_body.empty() || !an->branch_into_body.empty() || covered != code) {
      std::fprintf(stderr,
                   "shsm_recomp: %s: analysis not clean (invalid_in_body %zu, branch_into_body %zu, covered 0x%X of 0x%X)\n",
                   dol->module_name.c_str(), an->invalid_in_body.size(), an->branch_into_body.size(), covered, code);
      for (uint32_t a : an->branch_into_body) std::fprintf(stderr, "   branch_into_body 0x%08X\n", a);
      for (uint32_t a : an->invalid_in_body) std::fprintf(stderr, "   invalid_in_body 0x%08X\n", a);
      return 1;
    }
    shsm::CodegenStats st;
    if (!shsm::generate_module(*an, gcfg, &st, &err)) {
      std::fprintf(stderr, "shsm_recomp: %s\n", err.c_str());
      return 1;
    }
    std::fprintf(stderr, "  %-32s nominal 0x%08X code 0x%06X: %5zu functions, %6zu instructions, %3zu switch tables, %4zu indirect jumps, %4zu calls, %zu relocs\n",
                 dol->module_name.c_str(), dol->nominal_base, code, st.functions, st.instructions, st.switch_tables,
                 st.indirect_jumps, st.indirect_calls, dol->relocs.size());
    if (!dol->unresolved_imports.empty()) {
      // rso.h: never linked on a console (the game's own check refuses the module); every call site
      // stops loudly with the name, data references point at unmapped memory.
      std::fprintf(stderr, "    %zu imports not in selfile.sel -> loud stops (rso_unresolved_import), synthetic 0x%08X..0x%08X\n",
                   dol->unresolved_imports.size(), dol->unresolved_imports.begin()->first,
                   dol->unresolved_imports.rbegin()->first);
      total_unresolved_imports += dol->unresolved_imports.size();
    }
    total.functions += st.functions, total.instructions += st.instructions, total.switch_tables += st.switch_tables;
    total.indirect_jumps += st.indirect_jumps, total.indirect_calls += st.indirect_calls, total.tail_calls += st.tail_calls;
    module_bytes += code;
    ptrs.push_back(an.get());
    dols.push_back(std::move(dol));
    analyses.push_back(std::move(an));
  }
  if (!shsm::write_module_tables(ptrs, gcfg, &err)) {
    std::fprintf(stderr, "shsm_recomp: %s\n", err.c_str());
    return 1;
  }
  std::fprintf(stderr, "generated %zu modules: %zu functions, %zu instructions (0x%zX bytes of code), %zu switch tables, %zu indirect jumps, %zu indirect calls, nominal 0x7F000000..0x%08X -> %s\n",
               files.size(), total.functions, total.instructions, module_bytes, total.switch_tables, total.indirect_jumps,
               total.indirect_calls, nominal, out_dir);
  if (total_unresolved_imports)
    std::fprintf(stderr, "%zu imports not in selfile.sel stubbed loudly (listed above per module)\n", total_unresolved_imports);
  return 0;
}

int main(int argc, char** argv) {
  if (argc >= 6 && std::strcmp(argv[1], "generate") == 0) return cmd_generate(argv[2], argv[3], argv[4], argv[5]);
  if (argc >= 5 && std::strcmp(argv[1], "generate-rso") == 0)
    return cmd_generate_rso(argv[2], argv[3], argv[4], argc >= 6 ? argv[5] : nullptr);
  // Test programs: raw blob at an address, function starts from an analysis config file.
  if (argc >= 7 && std::strcmp(argv[1], "generate-blob") == 0)
    return cmd_generate(argv[2], argv[4], argv[5], argv[6], uint32_t(std::strtoul(argv[3], nullptr, 0)));
  if (argc >= 4 && std::strcmp(argv[1], "disasm") == 0)
    return cmd_disasm(argv[2], argv[3], argc >= 5 ? uint32_t(std::strtoul(argv[4], nullptr, 0)) : 0);
  if (argc >= 4 && std::strcmp(argv[1], "functions") == 0)
    return cmd_functions(argv[2], argv[3], argc >= 5 ? argv[4] : nullptr);
  if (argc >= 4 && std::strcmp(argv[1], "icon") == 0) return shsm::cmd_icon(argv[2], argv[3]);
  if (argc >= 4 && std::strcmp(argv[1], "textures") == 0) return shsm::cmd_textures(argv[2], argv[3]);
  std::puts(
      "usage:\n"
      "  shsm_recomp textures <pack folder> <out file>\n"
      "  shsm_recomp icon <opening.bnr> <out.ico>\n"
      "  shsm_recomp disasm <main.dol> <out.txt>          (or: disasm <code.bin> <out.txt> <load addr>)\n"
      "  shsm_recomp functions <main.dol> <out.txt> [analysis.txt]\n"
      "  shsm_recomp generate <main.dol> <analysis.txt> <hle.txt> <out dir>\n"
      "  shsm_recomp generate-rso <dir with *.rso + selfile.sel> <sel_sections.txt> <out dir> [dump dir]\n"
      "  shsm_recomp generate-blob <code.bin> <load addr> <analysis.txt> <hle.txt> <out dir>");
  return argc < 2 ? 1 : 0;
}
