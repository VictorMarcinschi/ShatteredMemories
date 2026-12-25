// DOL image loader (YAGCD "DOL": 7 text + 11 data sections, BSS, entry; big-endian header).
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace shsm {

struct DolSection {
  uint32_t addr = 0;
  uint32_t size = 0;
  bool text = false;
  int index = 0;
  std::vector<uint8_t> bytes;
  uint32_t word(uint32_t a) const {
    const uint8_t* p = &bytes[a - addr];
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
  }
  bool contains(uint32_t a) const { return a >= addr && a < addr + size; }
};

// A relocation left symbolic in a module's code (rso.h): the 16-bit field of the instruction at
// this address is `target = <module section sec> + addend`, high-adjusted (ADDR16_HA) or low
// (ADDR16_LO). The code generator computes it from the section's real load address at run time.
struct CodeReloc {
  uint8_t type = 0;   // 4 = ADDR16_LO, 5 = ADDR16_HI, 6 = ADDR16_HA
  uint8_t sec = 0;    // module section index (1 = code)
  uint32_t addend = 0;
};

struct Dol {
  std::vector<DolSection> sections;
  uint32_t bss_addr = 0, bss_size = 0, entry = 0;
  // RSO modules only (rso.h): identity, nominal placement and the symbolic relocations.
  int module_id = -1;
  std::string module_name;             // "RSO_AtomicAlpha" (file name without extension)
  uint32_t nominal_base = 0;
  uint32_t section_nominal[16] = {};   // nominal address of each module section (0 = none)
  uint32_t section_size[16] = {};
  std::map<uint32_t, CodeReloc> relocs;  // instruction address -> symbolic relocation
  std::vector<std::pair<std::string, uint32_t>> exports;  // _prolog, _epilog, ... at nominal addresses
  // Imports selfile.sel does not export (rso.h): synthetic address -> import name. Branches to them
  // become a loud stop naming the import; data relocations to them point at unmapped memory.
  std::map<uint32_t, std::string> unresolved_imports;
  bool is_module() const { return module_id >= 0; }
  bool load(const std::string& path, std::string* err);
  // Raw code blob as a single text section at `addr` (test programs assembled with GNU as).
  bool load_raw(const std::string& path, uint32_t addr, std::string* err);
  const DolSection* section_at(uint32_t a) const {
    for (auto& s : sections)
      if (s.contains(a)) return &s;
    return nullptr;
  }
};

}  // namespace shsm
