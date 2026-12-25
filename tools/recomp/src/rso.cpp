#include "rso.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace shsm {
namespace {

bool read_file(const std::string& path, std::vector<uint8_t>* out, std::string* err) {
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) {
    *err = "cannot open " + path;
    return false;
  }
  std::fseek(f, 0, SEEK_END);
  out->resize(size_t(std::ftell(f)));
  std::fseek(f, 0, SEEK_SET);
  size_t got = std::fread(out->data(), 1, out->size(), f);
  std::fclose(f);
  if (got != out->size() || out->size() < 0x58) {
    *err = "short read / not an RSO: " + path;
    return false;
  }
  return true;
}

uint32_t be32(const std::vector<uint8_t>& b, size_t o) {
  return (uint32_t(b[o]) << 24) | (uint32_t(b[o + 1]) << 16) | (uint32_t(b[o + 2]) << 8) | b[o + 3];
}
void put32(std::vector<uint8_t>& b, size_t o, uint32_t v) {
  b[o] = uint8_t(v >> 24), b[o + 1] = uint8_t(v >> 16), b[o + 2] = uint8_t(v >> 8), b[o + 3] = uint8_t(v);
}
void put16(std::vector<uint8_t>& b, size_t o, uint32_t v) { b[o] = uint8_t(v >> 8), b[o + 1] = uint8_t(v); }
std::string cstr(const std::vector<uint8_t>& b, size_t o) {
  std::string s;
  while (o < b.size() && b[o]) s += char(b[o++]);
  return s;
}

// Header of an RSO / SEL file (0x58 bytes; the same layout for both).
struct RsoHeader {
  uint32_t num_sections, section_info, name_off, name_size, version, bss_size;
  uint8_t prolog_sec, epilog_sec, unresolved_sec, bss_sec;
  uint32_t prolog, epilog, unresolved, int_rel, int_rel_size, ext_rel, ext_rel_size, exp, exp_size, exp_names,
      imp, imp_size, imp_names;
  bool read(const std::vector<uint8_t>& b, std::string* err) {
    num_sections = be32(b, 8), section_info = be32(b, 0xC), name_off = be32(b, 0x10), name_size = be32(b, 0x14);
    version = be32(b, 0x18), bss_size = be32(b, 0x1C);
    prolog_sec = b[0x20], epilog_sec = b[0x21], unresolved_sec = b[0x22], bss_sec = b[0x23];
    prolog = be32(b, 0x24), epilog = be32(b, 0x28), unresolved = be32(b, 0x2C);
    int_rel = be32(b, 0x30), int_rel_size = be32(b, 0x34), ext_rel = be32(b, 0x38), ext_rel_size = be32(b, 0x3C);
    exp = be32(b, 0x40), exp_size = be32(b, 0x44), exp_names = be32(b, 0x48);
    imp = be32(b, 0x4C), imp_size = be32(b, 0x50), imp_names = be32(b, 0x54);
    if (version != 1 || num_sections > 32 || section_info + 8 * num_sections > b.size()) {
      *err = "unexpected RSO header (version " + std::to_string(version) + ")";
      return false;
    }
    return true;
  }
};

enum RelType { kAddr32 = 1, kAddr16 = 3, kAddr16Lo = 4, kAddr16Hi = 5, kAddr16Ha = 6, kRel24 = 10 };

}  // namespace

bool SelFile::load(const std::string& path, const std::map<int, uint32_t>& bases, std::string* err) {
  std::vector<uint8_t> b;
  if (!read_file(path, &b, err)) return false;
  RsoHeader h;
  if (!h.read(b, err)) return false;
  for (uint32_t o = h.exp; o + 16 <= h.exp + h.exp_size; o += 16) {
    uint32_t name = be32(b, o), value = be32(b, o + 4), sec = be32(b, o + 8);
    std::string n = cstr(b, h.exp_names + name);
    if (sec == 0xFFF1) {
      symbols[n] = value;  // absolute (_SDA_BASE_, _SDA2_BASE_)
      continue;
    }
    auto it = bases.find(int(sec));
    if (it == bases.end()) {
      *err = path + ": export " + n + " in unmapped section " + std::to_string(sec);
      return false;
    }
    symbols[n] = it->second + value;
  }
  return true;
}

bool load_rso(const std::string& path, const SelFile& sel, int module_id, uint32_t nominal_base, Dol* dol,
              std::string* err) {
  std::vector<uint8_t> b;
  if (!read_file(path, &b, err)) return false;
  RsoHeader h;
  if (!h.read(b, err)) return false;
  dol->module_id = module_id;
  dol->nominal_base = nominal_base;
  {
    std::string n = path;
    auto slash = n.find_last_of("/\\");
    if (slash != std::string::npos) n = n.substr(slash + 1);
    auto dot = n.rfind('.');
    if (dot != std::string::npos) n.resize(dot);
    dol->module_name = n;
  }
  // Sections: file sections at nominal_base + offset; bss after the file image.
  uint32_t file_end = 0;
  struct Sec {
    uint32_t off, size;
  };
  std::vector<Sec> secs(h.num_sections);
  for (uint32_t i = 0; i < h.num_sections; ++i) {
    secs[i] = {be32(b, h.section_info + 8 * i) & ~1u, be32(b, h.section_info + 8 * i + 4)};
    if (secs[i].off && secs[i].size) file_end = std::max(file_end, secs[i].off + secs[i].size);
  }
  uint32_t bss_nominal = (nominal_base + file_end + 31) & ~31u;
  for (uint32_t i = 0; i < h.num_sections && i < 16; ++i) {
    if (!secs[i].size) continue;
    DolSection s;
    s.index = int(i);
    s.size = secs[i].size;
    s.text = (i == h.prolog_sec);
    if (secs[i].off) {
      s.addr = nominal_base + secs[i].off;
      s.bytes.assign(b.begin() + secs[i].off, b.begin() + secs[i].off + secs[i].size);
    } else {  // bss
      s.addr = bss_nominal;
      s.bytes.assign(secs[i].size, 0);
      dol->bss_addr = s.addr;
      dol->bss_size = s.size;
    }
    dol->section_nominal[i] = s.addr;
    dol->section_size[i] = s.size;
    dol->sections.push_back(std::move(s));
  }
  auto sec_nominal = [&](uint32_t i) -> uint32_t { return i < 16 ? dol->section_nominal[i] : 0; };
  auto at = [&](uint32_t file_off) -> std::pair<DolSection*, uint32_t> {  // section + byte index
    for (auto& s : dol->sections)
      if (s.index >= 0 && secs[size_t(s.index)].off && file_off >= secs[size_t(s.index)].off &&
          file_off < secs[size_t(s.index)].off + s.size)
        return {&s, file_off - secs[size_t(s.index)].off};
    return {nullptr, 0};
  };
  // Imports: name -> absolute address through the .sel.
  std::vector<uint32_t> import_addr;
  for (uint32_t o = h.imp; o + 12 <= h.imp + h.imp_size; o += 12) {
    std::string n = cstr(b, h.imp_names + be32(b, o));
    auto it = sel.symbols.find(n);
    if (it == sel.symbols.end()) {
      uint32_t idx = uint32_t(import_addr.size());
      if (module_id < 0 || module_id >= 0x100 || idx >= 0x400) {
        *err = path + ": import " + n + " not in selfile.sel, and no room for a synthetic address";
        return false;
      }
      uint32_t a = kUnresolvedImportBase + uint32_t(module_id) * 0x1000u + idx * 4u;
      dol->unresolved_imports[a] = n;
      import_addr.push_back(a);
      continue;
    }
    import_addr.push_back(it->second);
  }
  // Apply a relocation at file offset `off` of the given type to `target`; P = nominal address.
  auto apply = [&](uint32_t off, uint32_t type, uint32_t target, bool internal, uint32_t sec, uint32_t addend) -> bool {
    uint32_t p = nominal_base + off;
    auto [s, idx] = at(type == kRel24 || type == kAddr32 ? off : off & ~3u);
    if (!s) {
      *err = path + ": relocation outside the file sections at 0x" + std::to_string(off);
      return false;
    }
    auto& bytes = s->bytes;
    switch (type) {
      case kAddr32:
        put32(bytes, idx, target);
        break;
      case kAddr16:
      case kAddr16Lo:
        put16(bytes, idx + (off & 3), target & 0xFFFF);
        break;
      case kAddr16Hi:
        put16(bytes, idx + (off & 3), target >> 16);
        break;
      case kAddr16Ha:
        put16(bytes, idx + (off & 3), (target + 0x8000) >> 16);
        break;
      case kRel24: {
        int64_t d = int64_t(target) - int64_t(p);
        if (d < -0x2000000 || d > 0x1FFFFFC) {
          *err = path + ": REL24 out of range (nominal base too far from the target)";
          return false;
        }
        uint32_t w = be32(bytes, idx);
        put32(bytes, idx, (w & 0xFC000003u) | (uint32_t(d) & 0x03FFFFFCu));
        break;
      }
      default:
        *err = path + ": unsupported relocation type " + std::to_string(type);
        return false;
    }
    // Symbolic record for the code generator: internal 16-bit relocations inside the code section.
    if (internal && s->text && (type == kAddr16Lo || type == kAddr16Hi || type == kAddr16Ha || type == kAddr16))
      dol->relocs[p & ~3u] = CodeReloc{uint8_t(type == kAddr16 ? kAddr16Lo : type), uint8_t(sec), addend};
    if (internal && s->text && type == kAddr32) {
      *err = path + ": ADDR32 relocation inside the code section (not position-independent)";
      return false;
    }
    return true;
  };
  for (uint32_t o = h.int_rel; o + 12 <= h.int_rel + h.int_rel_size; o += 12) {
    uint32_t off = be32(b, o), info = be32(b, o + 4), addend = be32(b, o + 8);
    uint32_t sec = info >> 8, type = info & 0xFF;
    if (!sec_nominal(sec) && sec != 0) {
      *err = path + ": internal relocation to empty section " + std::to_string(sec);
      return false;
    }
    if (!apply(off, type, sec_nominal(sec) + addend, true, sec, addend)) return false;
  }
  for (uint32_t o = h.ext_rel; o + 12 <= h.ext_rel + h.ext_rel_size; o += 12) {
    uint32_t off = be32(b, o), info = be32(b, o + 4), addend = be32(b, o + 8);
    uint32_t sym = info >> 8, type = info & 0xFF;
    if (sym >= import_addr.size()) {
      *err = path + ": external relocation to import " + std::to_string(sym) + " out of range";
      return false;
    }
    if (!apply(off, type, import_addr[sym] + addend, false, 0, 0)) return false;
  }
  // Exports and the entry.
  for (uint32_t o = h.exp; o + 16 <= h.exp + h.exp_size; o += 16) {
    uint32_t name = be32(b, o), value = be32(b, o + 4), sec = be32(b, o + 8);
    if (sec < 16 && sec_nominal(sec)) dol->exports.push_back({cstr(b, h.exp_names + name), sec_nominal(sec) + value});
  }
  dol->entry = sec_nominal(h.prolog_sec) + h.prolog;
  return true;
}

}  // namespace shsm
