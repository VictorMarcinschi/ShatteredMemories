// Guest functions -> C++ source.
#pragma once
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "analysis.h"

namespace shsm {

struct CodegenConfig {
  std::string out_dir;
  int chunks = 64;  // generated translation units (parallel compile)
  // Functions replaced by native runtime code: address -> C++ function name in namespace shsm::hle.
  std::map<uint32_t, std::string> hle;
  // HLE entries marked "wrap" (third word): the original is still generated as f_<addr>_orig and
  // f_<addr> first calls `bool hle::<name>(CPU&)`; true = handled (returns to the caller), false =
  // the original runs (with whatever the hook changed in the registers).
  std::set<uint32_t> wrap;
  // HLE entries marked "after": the original runs first (f_<addr>_orig), then
  // `void hle::<name>(CPU&, uint32_t r3, uint32_t r4, uint32_t r5)` sees the result with the
  // arguments the guest passed in. For observing SDK calls (module links) without replacing them.
  std::set<uint32_t> after;
  bool load_hle(const std::string& path, std::string* err);
  // Title addresses for the runtime (symbols.txt next to hle.txt): emitted as shsm::sym::<name>.
  std::map<std::string, uint32_t> symbols;
  bool load_symbols(const std::string& path, std::string* err);
  bool poll_backedges = true;  // interrupt safe points at loop back-edges
};

struct CodegenStats {
  size_t functions = 0, instructions = 0, hle = 0, tail_calls = 0, fallthroughs = 0, switch_tables = 0,
         indirect_jumps = 0, indirect_calls = 0, unsupported_relocs = 0;
};

bool generate(const Analysis& an, const CodegenConfig& cfg, CodegenStats* stats, std::string* err);

// RSO modules (rso.h): one translation unit per module (rso_<name>.cpp) whose code is emitted
// relative to the module's real load address (g_rso_sec[module][section], filled by the runtime
// when the game links the module), then the shared declarations (rso_funcs.h) and the tables the
// dispatcher maps real addresses through (rso_table.cpp: g_rso_modules, g_rso_dispatch).
bool generate_module(const Analysis& an, const CodegenConfig& cfg, CodegenStats* stats, std::string* err);
bool write_module_tables(const std::vector<const Analysis*>& modules, const CodegenConfig& cfg, std::string* err);

}  // namespace shsm
