// Nintendo SDK RSO modules as
// recompiler input. A module is read into a Dol at a nominal load address, with every relocation
// applied for that address; the internal ADDR16_HA / ADDR16_LO ones stay annotated so the code
// generator emits them relative to the module's real load address at run time (the game loads a
// module anywhere in its heap; its data lives there, only the code is replaced by our translation).
// Format facts: the SDK's RSO format.
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "dol.h"

namespace shsm {

// The DOL's section bases, indexed by the ELF section number the .sel export table uses
// (for example 1 .init, 2 .text, 6 .data, 7 .bss, 8 .sdata, 9 .sdata2, 11 .sbss; 0xFFF1 = absolute).
struct SelFile {
  std::map<std::string, uint32_t> symbols;  // name -> absolute guest address
  bool load(const std::string& path, const std::map<int, uint32_t>& section_bases, std::string* err);
};

// Loads <path> as a Dol: section 1 (the code section) becomes a text section, the other file
// sections and the bss become data sections, all at nominal_base + file offset (bss after the
// file image, 32-byte aligned). External relocations are resolved through `sel` and applied as
// constants; internal ones are applied for the nominal addresses and recorded in dol->relocs.
// An import the .sel does not export gets a synthetic address (kUnresolvedImportBase + module id *
// 0x1000 + import index * 4; never mapped, within REL24 reach of the nominal bases) recorded in
// dol->unresolved_imports. On a console the SDK linker leaves such sites unpatched and the game's own
// "all imports resolved?" check refuses the module (as the console's own loader does), so these are never expected to run.
constexpr uint32_t kUnresolvedImportBase = 0x7EF00000u;
// The module id and name are kept for the generated tables.
bool load_rso(const std::string& path, const SelFile& sel, int module_id, uint32_t nominal_base, Dol* dol,
              std::string* err);

}  // namespace shsm
