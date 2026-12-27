// Code generator: one C++ function per guest function. See docs/RECOMPILER.md.
#include "codegen.h"

#include <algorithm>
#include <bitset>
#include <cctype>
#include <cstdarg>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>
#include <vector>

namespace shsm {
using ppc::Insn;
using ppc::Op;

bool CodegenConfig::load_hle(const std::string& path, std::string* err) {
  std::ifstream in(path);
  if (!in) {
    *err = "cannot open " + path;
    return false;
  }
  std::string line;
  while (std::getline(in, line)) {
    auto h = line.find('#');
    if (h != std::string::npos) line.resize(h);
    std::istringstream ss(line);
    std::string a, name, kind;
    if (!(ss >> a >> name)) continue;
    const uint32_t addr = uint32_t(std::strtoul(a.c_str(), nullptr, 0));
    hle[addr] = name;
    if (ss >> kind) {
      if (kind == "wrap") wrap.insert(addr);
      else if (kind == "after") after.insert(addr);
    }
  }
  return true;
}

bool CodegenConfig::load_symbols(const std::string& path, std::string* err) {
  std::ifstream in(path);
  if (!in) {
    *err = "cannot open " + path;
    return false;
  }
  std::string line;
  while (std::getline(in, line)) {
    auto h = line.find('#');
    if (h != std::string::npos) line.resize(h);
    std::istringstream ss(line);
    std::string name, a;
    if (!(ss >> name >> a)) continue;
    symbols[name] = uint32_t(std::strtoul(a.c_str(), nullptr, 0));
  }
  return true;
}

namespace {
std::string fmt(const char* f, ...) {
  char buf[512];
  va_list ap;
  va_start(ap, f);
  vsnprintf(buf, sizeof buf, f, ap);
  va_end(ap);
  return buf;
}
std::string fn_name(uint32_t a) { return fmt("f_%08X", a); }
// Leaves an unchanged file untouched, so a config change does not rebuild 58 MB of generated code.
void write_if_changed(const std::string& path, const std::string& text) {
  std::ifstream in(path, std::ios::binary);
  if (in) {
    std::string old((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (old == text) return;
  }
  std::ofstream(path, std::ios::binary) << text;
}
// MASK(mb, me) with wrap-around when mb > me (PEM 4.2.1.4).
uint32_t mask(uint32_t mb, uint32_t me) {
  uint32_t a = 0xFFFFFFFFu >> mb, b = me == 31 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> (me + 1));
  return mb <= me ? (a & b) : (a | b);
}
std::string R(uint32_t n) { return fmt("c.r[%u]", n); }
std::string F0(uint32_t n) { return fmt("c.f[%u].ps0", n); }
std::string F1(uint32_t n) { return fmt("c.f[%u].ps1", n); }
// rA|0 + d
std::string ea_d(const Insn& in) {
  if (in.rA() == 0) return fmt("0x%08Xu", uint32_t(in.simm()));
  return fmt("(c.r[%u] + 0x%08Xu)", in.rA(), uint32_t(in.simm()));
}
std::string ea_x(const Insn& in) {
  if (in.rA() == 0) return R(in.rB());
  return fmt("(c.r[%u] + c.r[%u])", in.rA(), in.rB());
}

class FuncEmitter {
 public:
  FuncEmitter(const Analysis& an, const Function& f, std::string& out, CodegenStats& st, bool poll,
              std::string name = {})
      : an_(an), f_(f), out_(out), st_(st), poll_(poll), name_(std::move(name)) {}

  void emit() {
    collect_labels();
    const auto keep = [&](uint32_t pc, bool falls) {  // o_ holds one instruction
      code_.push_back({});
      code_.back().pc = pc;
      code_.back().falls = falls;
      code_.back().text.swap(o_);
      o_.clear();
    };
    for (uint32_t pc = f_.start; pc < f_.body_end; pc += 4) {
      Insn in = an_.insn(pc);
      ++st_.instructions;
      pc_ = pc;
      reloc_used_ = false;
      emit_insn(in, pc);
      if (reloc() && !reloc_used_) {  // a module relocation on an instruction form we do not rewrite
        ++st_.unsupported_relocs;
        o_ += fmt("#error relocation on an unsupported instruction form at 0x%08X\n", pc);
      }
      keep(pc, !terminates(in));
    }
    // Code running past the body (no terminator) continues in the next function.
    Insn last = f_.body_end > f_.start ? an_.insn(f_.body_end - 4) : Insn{};
    if (!terminates(last)) {
      ++st_.fallthroughs;
      auto next = an_.funcs.upper_bound(f_.start);
      if (next != an_.funcs.end() && next->first == f_.end)
        o_ += fmt("  \1%s(c); return;  // falls through\n", fn_name(next->first).c_str());
      else
        o_ += fmt("  invalid_insn(c, 0x%08Xu, 0);  // runs off the end of the function\n", f_.end);
      keep(f_.body_end, false);
    }
    write_out();
  }

 private:
  const Analysis& an_;
  const Function& f_;
  std::string& out_;
  std::string o_;  // the instruction being emitted
  CodegenStats& st_;
  bool poll_;
  std::string name_;  // emitted name (default f_<addr>)
  std::set<uint32_t> labels_;
  std::map<uint32_t, const JumpTable*> tables_;
  uint32_t pc_ = 0;          // instruction being emitted
  bool reloc_used_ = false;  // its module relocation (if any) was folded into the emitted code

  // ---- registers as local variables -----------------------------------------------------------
  // Instructions are emitted against the CPU `c`. write_out() turns the register names into those of the local copy `l`
  // (guest.h Regs) and decides, from what each instruction reads and writes, which registers are written back at a call
  // or return (mark \1: those changed since) and which are read again after a call (mark \2) or at the start: those used
  // before the next one. r1 is also written through at once: interrupts run on the game's stack. A helper that is not
  // known here works on the CPU: everything is written back before it and read again after it.
  using Set = std::bitset<80>;  // r0-31, f0-31, crf0-7, then:
  enum : uint32_t { kF = 32, kCr = 64, kCtr = 72, kSo, kOv, kCa, kBc };
  struct Item {
    uint32_t pc = 0;
    bool falls = true;     // can go on with the next one
    std::string text;
    Set use, def;          // def: certain to be written, whole
    Set maydef;
    bool flush = false, reload = false, sure = false;  // sure: no condition around the call
    std::vector<size_t> to;  // where its gotos lead
    Set dirty_in, live_in, live_out;
  };
  std::vector<Item> code_;

  static std::string reg_name(uint32_t i) {
    static const char* const x[] = {"ctr", "xer_so", "xer_ov", "xer_ca", "xer_bc"};
    if (i < kF) return fmt("r[%u]", i);
    if (i < kCr) return fmt("f[%u]", i - kF);
    if (i < kCtr) return fmt("crf[%u]", i - kCr);
    return x[i - kCtr];
  }
  static std::string flush_text(const Set& s) {
    std::string t;
    for (uint32_t i = 0; i < 80; ++i)
      if (s[i] && i != 1) t += "c." + reg_name(i) + " = l." + reg_name(i) + "; ";
    return t;
  }
  static std::string reload_text(const Set& s) {
    std::string t;
    for (uint32_t i = 0; i < 80; ++i)
      if (s[i]) t += " l." + reg_name(i) + " = c." + reg_name(i) + ";";
    return t;
  }

  // Rewrites one instruction for the local registers and notes what it uses. False: it holds something unknown.
  static bool localise(Item& it) {
    const std::string& t = it.text;
    std::string out;
    Set use, def, f0, f1;
    const auto ident = [](char ch) { return std::isalnum(uint8_t(ch)) || ch == '_'; };
    const auto starts = [&](size_t at, const char* w) { return t.compare(at, std::strlen(w), w) == 0; };
    // The n-th argument of the call whose "(" is at `at`: a plain number.
    const auto arg = [&](size_t at, int n) -> int {
      for (; n > 0; ++at)
        if (t[at] == ',') --n;
      while (t[at] == ' ') ++at;
      return std::isdigit(uint8_t(t[at])) ? std::atoi(t.c_str() + at) : -1;
    };
    static const std::set<std::string> on_cpu = {
        "fcmp", "fctiw", "fpscr_changed", "mftb", "mfspr", "mtspr", "mtmsr", "sc", "dcbz", "dcbz_l", "icbi", "trap",
        "SHSM_POLL", "SHSM_CALL", "SHSM_RET", "dispatch", "push_ret_if_dev", "invalid_insn", "unresolved_switch",
        "rso_unresolved_import", "invalid_target", "rfi"};
    static const std::set<std::string> memory = {"rd8", "rd16", "rd32", "rd64", "wr8", "wr16", "wr32", "wr64"};
    for (size_t i = 0; i < t.size();) {
      if (t[i] == '"') {  // a string literal
        const size_t e = t.find('"', i + 1);
        out += t.substr(i, e + 1 - i);
        i = e + 1;
        continue;
      }
      if (!ident(t[i])) {
        out += t[i++];
        continue;
      }
      size_t e = i;
      while (e < t.size() && ident(t[e])) ++e;
      const std::string w = t.substr(i, e - i);
      if (w == "c" && e < t.size() && t[e] == '.') {  // a register of the CPU
        size_t q = e + 1;
        while (q < t.size() && ident(t[q])) ++q;
        const std::string field = t.substr(e + 1, q - e - 1);
        int id = -1, half = -1;
        if (field == "r" || field == "f" || field == "crf") {
          if (t[q] != '[' || !std::isdigit(uint8_t(t[q + 1]))) return false;
          id = std::atoi(t.c_str() + q + 1) + (field == "f" ? kF : field == "crf" ? kCr : 0);
          q = t.find(']', q) + 1;
          if (field == "f") {
            if (starts(q, ".ps0")) half = 0;
            else if (starts(q, ".ps1")) half = 1;
            else return false;
            q += 4;
          }
        } else if (field == "ctr") id = kCtr;
        else if (field == "xer_so") id = kSo;
        else if (field == "xer_ov") id = kOv;
        else if (field == "xer_ca") id = kCa;
        else if (field == "xer_bc") id = kBc;
        if (id < 0) {  // lr, gqr, fpscr, msr ... stay where they are
          out += t.substr(i, q - i);
          i = q;
          continue;
        }
        const std::string name = "l" + t.substr(e, q - e);
        size_t z = q;
        while (z < t.size() && t[z] == ' ') ++z;
        const bool plain = t[z] == '=' && t[z + 1] != '=';
        const bool both = z + 1 < t.size() && t[z + 1] == '=' && std::strchr("+-|&", t[z]);
        if (plain || both) (half == 0 ? f0 : half == 1 ? f1 : def).set(size_t(id));
        if (!plain) use.set(size_t(id));
        out += name;
        if (id == 1 && plain) out += " = c.r[1]";
        else if (id == 1 && both) return false;
        i = q;
        continue;
      }
      // A helper called with the CPU?
      size_t q = e;
      if (q < t.size() && t[q] == '<') {
        const size_t g = t.find('>', q);
        if (g != std::string::npos && g + 1 < t.size() && t[g + 1] == '(') q = g + 1;
      }
      if (q + 2 < t.size() && t[q] == '(' && t[q + 1] == 'c' && (t[q + 2] == ',' || t[q + 2] == ')')) {
        const std::string call = t.substr(i, q - i);
        const char* first = nullptr;
        if (memory.count(w)) {
          first = "(c, m";
        } else if (w == "psq_load" || w == "psq_store") {
          const int f = arg(q, 1);
          if (f < 0) return false;
          (w == "psq_load" ? def : use).set(size_t(kF + f));
          first = "(c, l, m";
        } else if (w == "ps_arith" || w == "ps_mul" || w == "ps_madd") {
          for (int n = 1; n <= (w == "ps_madd" ? 4 : 3); ++n) {
            const int f = arg(q, n);
            if (f < 0) return false;
            (n == 1 ? def : use).set(size_t(kF + f));
          }
          first = "(l";
        } else if (w == "cmp_s" || w == "cmp_u") {
          def.set(size_t(kCr + arg(q, 1)));
          use.set(kSo);
          first = "(l";
        } else if (w == "rc0") {
          def.set(kCr);
          use.set(kSo);
          first = "(l";
        } else if (w == "crbit" || w == "set_crbit") {
          const size_t f = size_t(kCr + arg(q, 1) / 4);
          use.set(f);
          if (w == "set_crbit") def.set(f);
          first = "(l";
        } else if (w == "addc" || w == "sraw") {
          def.set(kCa);
          first = "(l";
        } else if (w == "set_ov" || w == "divw" || w == "divwu") {
          use.set(kSo), use.set(kOv);
          def.set(kSo), def.set(kOv);
          first = "(l";
        } else if (on_cpu.count(w) || (w.size() == 10 && w[0] == 'f' && w[1] == '_')) {
          first = "(c";
        } else {
          return false;
        }
        out += call + first;
        i = q + 2;
        continue;
      }
      out += w;
      i = e;
    }
    it.maydef = def | f0 | f1;
    it.def = def | (f0 & f1);
    it.use = use | (f0 ^ f1);  // half a register written: the other half stays
    it.text = std::move(out);
    return true;
  }

  void write_out() {
    std::map<uint32_t, size_t> at;
    for (size_t i = 0; i < code_.size(); ++i) at.emplace(code_[i].pc, i);
    for (Item& it : code_) {
      for (size_t p; (p = it.text.find("if (true) ")) != std::string::npos;) it.text.erase(p, 10);
      if (!localise(it)) {
        it.text = "  { \1" + it.text + "  \2 }\n";
        it.use.reset(), it.def.reset(), it.maydef.reset();
        it.sure = true;
      } else {
        it.sure = it.text.find("if (") == std::string::npos && it.text.find("switch (") == std::string::npos;
        if (!it.sure) it.use |= it.maydef, it.def.reset();
      }
      it.flush = it.text.find('\1') != std::string::npos;
      it.reload = it.text.find('\2') != std::string::npos;
      for (size_t p = 0; (p = it.text.find("goto L_", p)) != std::string::npos; p += 7)
        it.to.push_back(at.at(uint32_t(std::strtoul(it.text.c_str() + p + 7, nullptr, 16))));
    }
    // Changed since the last write-back, on some way here.
    for (bool again = true; again;) {
      again = false;
      for (size_t i = 0; i < code_.size(); ++i) {
        const Item& it = code_[i];
        Set d = it.reload && it.sure ? Set{} : it.dirty_in | it.maydef;
        d.reset(1);
        const auto into = [&](size_t j) {
          if ((d & ~code_[j].dirty_in).any()) {
            code_[j].dirty_in |= d;
            if (j <= i) again = true;
          }
        };
        if (it.falls && i + 1 < code_.size()) into(i + 1);
        for (size_t j : it.to) into(j);
      }
    }
    // Needed before the next read from the CPU; writing back needs what it writes.
    for (bool again = true; again;) {
      again = false;
      for (size_t i = code_.size(); i-- > 0;) {
        Item& it = code_[i];
        Set o;
        if (it.falls && i + 1 < code_.size()) o |= code_[i + 1].live_in;
        for (size_t j : it.to) o |= code_[j].live_in;
        Set in = it.reload && it.sure ? Set{} : o & ~it.def;
        in |= it.use;
        if (it.flush) in |= it.dirty_in;
        it.live_out = o;
        if (in != it.live_in) {
          it.live_in = in;
          again = true;
        }
      }
    }
    out_ += fmt("void %s(CPU& c) {\n  c.pc = 0x%08Xu;\n  SHSM_FN_ENTRY(c, 0x%08Xu);\n  SHSM_LOCALS;\n",
                (name_.empty() ? fn_name(f_.start) : name_).c_str(), f_.start, f_.start);
    if (!code_.empty() && code_[0].live_in.any()) out_ += " " + reload_text(code_[0].live_in) + "\n";
    for (const Item& it : code_) {
      if (labels_.count(it.pc)) out_ += fmt("L_%08X:\n", it.pc);
      // An instruction writes its registers before its own condition (bc with CTR) but never before its own write-back.
      for (char ch : it.text) {
        if (ch == '\1') out_ += flush_text(it.dirty_in | (it.sure ? Set{} : it.maydef));
        else if (ch == '\2') out_ += reload_text(it.live_out);
        else out_ += ch;
      }
    }
    out_ += "}\n\n";
  }

  bool inside(uint32_t t) const { return t >= f_.start && t < f_.body_end; }
  // A branch target outside a module's own sections is a DOL function (resolved by the .sel):
  // emitted by name, the link fails loudly if the DOL has no function there.
  bool external(uint32_t t) const { return an_.dol->is_module() && an_.dol->section_at(t) == nullptr; }
  bool is_start(uint32_t t) const { return an_.funcs.count(t) != 0 || external(t); }
  // A branch to an import selfile.sel does not export (rso.h): a loud stop with its name and site.
  const std::string* unresolved(uint32_t t) const {
    if (!an_.dol->is_module()) return nullptr;
    auto it = an_.dol->unresolved_imports.find(t);
    return it == an_.dol->unresolved_imports.end() ? nullptr : &it->second;
  }
  std::string unresolved_stop(const std::string& name) const {
    return fmt("rso_unresolved_import(c, \"%s\", 0x%08Xu, \"%s\");", an_.dol->module_name.c_str(), pc_, name.c_str());
  }

  // ---- module relocations (rso.h): immediates that depend on the module's real load address ----
  const CodeReloc* reloc() const {
    if (!an_.dol->is_module()) return nullptr;
    auto it = an_.dol->relocs.find(pc_);
    return it == an_.dol->relocs.end() ? nullptr : &it->second;
  }
  // The relocated target as a run-time expression: real base of the module section + addend.
  std::string tgt(const CodeReloc& r) const {
    return fmt("(g_rso_sec[%d][%u] + 0x%Xu)", an_.dol->module_id, r.sec, r.addend);
  }
  // Sign-extended 16-bit immediate as a 32-bit value (addi, D-form loads / stores).
  std::string simm(const Insn& in) {
    if (const CodeReloc* r = reloc()) {
      reloc_used_ = true;
      if (r->type == 4) return fmt("uint32_t(int32_t(int16_t(%s)))", tgt(*r).c_str());
      if (r->type == 6) return fmt("uint32_t(int32_t(int16_t((%s + 0x8000u) >> 16)))", tgt(*r).c_str());
      return fmt("uint32_t(int32_t(int16_t(%s >> 16)))", tgt(*r).c_str());
    }
    return fmt("0x%08Xu", uint32_t(in.simm()));
  }
  // Immediate shifted left 16 (addis / oris / xoris).
  std::string uimm_hi(const Insn& in) {
    if (const CodeReloc* r = reloc()) {
      reloc_used_ = true;
      if (r->type == 6) return fmt("((%s + 0x8000u) & 0xFFFF0000u)", tgt(*r).c_str());
      if (r->type == 5) return fmt("(%s & 0xFFFF0000u)", tgt(*r).c_str());
      return fmt("(%s << 16)", tgt(*r).c_str());  // LO in a shifted form: not expected
    }
    return fmt("0x%08Xu", in.uimm() << 16);
  }
  // Zero-extended 16-bit immediate (ori / xori / andi).
  std::string uimm_lo(const Insn& in) {
    if (const CodeReloc* r = reloc()) {
      reloc_used_ = true;
      if (r->type == 4) return fmt("(%s & 0xFFFFu)", tgt(*r).c_str());
      if (r->type == 6) return fmt("(((%s + 0x8000u) >> 16) & 0xFFFFu)", tgt(*r).c_str());
      return fmt("((%s >> 16) & 0xFFFFu)", tgt(*r).c_str());
    }
    return fmt("0x%Xu", in.uimm());
  }
  // rA|0 + d (member: relocation-aware; shadows the free function for the emitter).
  std::string ea_d(const Insn& in) {
    if (in.rA() == 0) return simm(in);
    return fmt("(c.r[%u] + %s)", in.rA(), simm(in).c_str());
  }

  static bool terminates(const Insn& in) {
    if (in.op == Op::b && !in.lk()) return true;
    if ((in.op == Op::bclr || in.op == Op::bcctr) && in.rD() == 20 && !in.lk()) return true;
    if (in.op == Op::rfi) return true;
    if (in.op == Op::tw && in.rD() == 31) return true;
    return false;
  }
  static uint32_t target(const Insn& in, uint32_t pc) {
    if (in.op == Op::b) return in.aa() ? uint32_t(in.li()) : pc + in.li();
    return in.aa() ? uint32_t(in.bd()) : pc + in.bd();
  }

  void collect_labels() {
    for (auto& t : an_.tables)
      if (t.bctr >= f_.start && t.bctr < f_.body_end) tables_[t.bctr] = &t;
    for (uint32_t pc = f_.start; pc < f_.body_end; pc += 4) {
      Insn in = an_.insn(pc);
      if ((in.op == Op::b || in.op == Op::bc) && !in.lk()) {
        uint32_t t = target(in, pc);
        if (inside(t) && !(t != f_.start && is_start(t))) labels_.insert(t);
      }
    }
    for (auto& [pc, t] : tables_)
      for (uint32_t x : t->targets)
        if (inside(x)) labels_.insert(x);
  }

  // Condition for bc / bclr / bcctr. Emits the CTR decrement (if any) before the test.
  std::string cond(const Insn& in) {
    uint32_t bo = in.rD(), bi = in.rA();
    std::string ctr_part, cr_part;
    if (!(bo & 4)) {
      o_ += "  c.ctr -= 1;\n";
      ctr_part = (bo & 2) ? "c.ctr == 0" : "c.ctr != 0";
    }
    if (!(bo & 16)) cr_part = fmt("%scrbit(c, %u)", (bo & 8) ? "" : "!", bi);
    if (ctr_part.empty() && cr_part.empty()) return "";
    if (ctr_part.empty()) return cr_part;
    if (cr_part.empty()) return ctr_part;
    return "(" + ctr_part + ") && " + cr_part;
  }

  // Jump to a guest address from this function: internal goto, or a tail call.
  std::string jump_to(uint32_t t, uint32_t from = 0) {
    if (const std::string* u = unresolved(t)) return "{ " + unresolved_stop(*u) + " }";
    if (inside(t) && !(t != f_.start && is_start(t))) {
      // Loop back-edge: interrupt safe point (one relaxed load + branch when nothing is pending).
      if (poll_ && from && t <= from) return fmt("{ SHSM_POLL(c); goto L_%08X; }", t);
      return fmt("goto L_%08X;", t);
    }
    if (is_start(t)) {
      ++st_.tail_calls;
      return fmt("{ \1%s(c); return; }", fn_name(t).c_str());
    }
    return fmt("{ \1dispatch(c, 0x%08Xu); return; }", t);  // not a known start: loud at run time
  }

  void emit_branch(const Insn& in, uint32_t pc) {
    switch (in.op) {
      case Op::b: {
        uint32_t t = target(in, pc);
        if (in.lk() && unresolved(t)) {
          o_ += "  " + unresolved_stop(*unresolved(t)) + "\n";
        } else if (in.lk()) {
          o_ += fmt("  c.lr = 0x%08Xu; \1SHSM_CALL(c, 0x%08Xu, %s);\2\n", pc + 4, pc + 4,
                    is_start(t) ? fn_name(t).c_str() : "/*not a start*/ invalid_target");
        } else {
          o_ += "  " + jump_to(t, pc) + "\n";
        }
        return;
      }
      case Op::bc: {
        uint32_t t = target(in, pc);
        std::string c = cond(in);
        if (in.lk() && unresolved(t)) {
          o_ += fmt("  if (%s) { %s }\n", c.empty() ? "true" : c.c_str(), unresolved_stop(*unresolved(t)).c_str());
        } else if (in.lk()) {
          o_ += fmt("  if (%s) { c.lr = 0x%08Xu; \1SHSM_CALL(c, 0x%08Xu, %s);\2 }\n", c.empty() ? "true" : c.c_str(),
                    pc + 4, pc + 4, fn_name(t).c_str());
        } else if (c.empty()) {
          o_ += "  " + jump_to(t, pc) + "\n";
        } else {
          o_ += fmt("  if (%s) %s\n", c.c_str(), jump_to(t, pc).c_str());
        }
        return;
      }
      case Op::bclr: {
        std::string c = cond(in);
        if (in.lk()) {
          ++st_.indirect_calls;
          o_ += fmt("  if (%s) { uint32_t t = c.lr; c.lr = 0x%08Xu; push_ret_if_dev(c, 0x%08Xu); \1dispatch(c, t);\2 }\n",
                    c.empty() ? "true" : c.c_str(), pc + 4, pc + 4);
        } else if (c.empty()) {
          o_ += fmt("  \1SHSM_RET(c, 0x%08Xu);\n", pc);
        } else {
          o_ += fmt("  if (%s) { \1SHSM_RET(c, 0x%08Xu); }\n", c.c_str(), pc);
        }
        return;
      }
      case Op::bcctr: {
        std::string c = cond(in);
        auto tb = tables_.find(pc);
        if (in.lk()) {
          ++st_.indirect_calls;
          o_ += fmt("  if (%s) { c.lr = 0x%08Xu; push_ret_if_dev(c, 0x%08Xu); \1dispatch(c, c.ctr);\2 }\n",
                    c.empty() ? "true" : c.c_str(), pc + 4, pc + 4);
        } else if (tb != tables_.end()) {
          ++st_.switch_tables;
          if (!c.empty()) o_ += fmt("  if (%s)\n", c.c_str());
          // A module's table holds real addresses at run time (the SDK linker relocated it in the
          // game's buffer); the case labels are nominal: shift CTR by the code section's delta.
          if (an_.dol->is_module())
            o_ += fmt("  switch (c.ctr - g_rso_sec[%d][1] + 0x%08Xu) {\n", an_.dol->module_id, an_.dol->section_nominal[1]);
          else
            o_ += "  switch (c.ctr) {\n";
          std::set<uint32_t> done;
          for (uint32_t t : tb->second->targets)
            if (done.insert(t).second) o_ += fmt("    case 0x%08Xu: %s\n", t, jump_to(t).c_str());
          o_ += fmt("    default: unresolved_switch(c, 0x%08Xu, c.ctr);\n  }\n", pc);
        } else {
          ++st_.indirect_jumps;
          o_ += fmt("  if (%s) { \1dispatch(c, c.ctr); return; }\n", c.empty() ? "true" : c.c_str());
        }
        return;
      }
      default: return;
    }
  }

  // NaN-aware expressions (see guest.h fixnan / fneg_result).
  static std::string nan2(const std::string& e, const std::string& a, const std::string& b) {
    return "fixnan(" + e + ", " + a + ", " + b + ", " + b + ")";
  }
  // a * c +/- b, fused; `single` rounds c to 25 bits; `neg` = fnm* forms (NaN sign kept).
  static std::string madd(const std::string& a, const std::string& c, const std::string& b, bool single, bool sub,
                          bool neg) {
    std::string cc = single ? "force25(" + c + ")" : c;
    // Single forms round once to single (fma_single); double forms use the host's fused fma.
    std::string e = std::string(single ? "fma_single(" : "std::fma(") + a + ", " + cc + ", " + (sub ? "-" : "") + b + ")";
    return std::string(neg ? "fneg_result(" : "fixnan(") + e + ", " + a + ", " + b + ", " + c + ")";
  }

  void rc(const Insn& in, const std::string& v) {
    if (in.rc()) o_ += "  rc0(c, " + v + ");\n";
  }

  // Single-precision scalar result: rounded, written to both slots (Broadway with HID2[PSE]).
  void fs_result(const Insn& in, const std::string& expr) {
    o_ += fmt("  { double t = round_single(%s); c.f[%u].ps0 = t; c.f[%u].ps1 = t; }\n", expr.c_str(), in.rD(), in.rD());
    if (in.rc()) o_ += "  c.crf[1] = uint8_t(c.fpscr >> 28);\n";
  }
  void fd_result(const Insn& in, const std::string& expr) {
    o_ += fmt("  c.f[%u].ps0 = %s;\n", in.rD(), expr.c_str());
    if (in.rc()) o_ += "  c.crf[1] = uint8_t(c.fpscr >> 28);\n";
  }
  // Paired-single result: both lanes computed from the inputs before either is written.
  void ps_result(const Insn& in, const std::string& e0, const std::string& e1, bool round = true) {
    if (round)
      o_ += fmt("  { double t0 = round_single(%s), t1 = round_single(%s); c.f[%u].ps0 = t0; c.f[%u].ps1 = t1; }\n",
                e0.c_str(), e1.c_str(), in.rD(), in.rD());
    else
      o_ += fmt("  { double t0 = %s, t1 = %s; c.f[%u].ps0 = t0; c.f[%u].ps1 = t1; }\n", e0.c_str(), e1.c_str(),
                in.rD(), in.rD());
    if (in.rc()) o_ += "  c.crf[1] = uint8_t(c.fpscr >> 28);\n";
  }

  void emit_insn(const Insn& in, uint32_t pc) {
    const uint32_t D = in.rD(), A = in.rA(), B = in.rB(), C = in.rC();
    auto line = [&](const std::string& s) { o_ += "  " + s + "\n"; };
    // Loads and stores: "@" marks where the kind of address goes. The stack (r1) and the small data areas (r2, r13) hold
    // no hardware registers, so those accesses need no test for one (guest.h kRam).
    const bool ram = A == 1 || A == 2 || A == 13;
    auto mem = [&](std::string s) {
      for (size_t at; (at = s.find('@')) != std::string::npos;) s.replace(at, 1, ram ? "<true>" : "");
      line(s);
    };
    switch (in.op) {
      case Op::Invalid: line(fmt("invalid_insn(c, 0x%08Xu, 0x%08Xu);", pc, in.w)); return;
      case Op::b: case Op::bc: case Op::bclr: case Op::bcctr: emit_branch(in, pc); return;

      // ---- integer arithmetic ----
      case Op::addi:
        line(A ? fmt("c.r[%u] = c.r[%u] + %s;", D, A, simm(in).c_str()) : fmt("c.r[%u] = %s;", D, simm(in).c_str()));
        return;
      case Op::addis:
        line(A ? fmt("c.r[%u] = c.r[%u] + %s;", D, A, uimm_hi(in).c_str()) : fmt("c.r[%u] = %s;", D, uimm_hi(in).c_str()));
        return;
      case Op::addic: case Op::addic_:
        line(fmt("c.r[%u] = addc(c, c.r[%u], 0x%08Xu, 0);", D, A, uint32_t(in.simm())));
        if (in.op == Op::addic_) line(fmt("rc0(c, c.r[%u]);", D));
        return;
      case Op::subfic: line(fmt("c.r[%u] = addc(c, ~c.r[%u], 0x%08Xu, 1);", D, A, uint32_t(in.simm()))); return;
      case Op::mulli: line(fmt("c.r[%u] = uint32_t(int32_t(c.r[%u]) * %d);", D, A, in.simm())); return;
      case Op::add: case Op::subf: case Op::addc: case Op::subfc: case Op::adde: case Op::subfe: case Op::addze:
      case Op::subfze: case Op::addme: case Op::subfme: case Op::neg: {
        std::string a, b, cin;
        bool carry = true;
        switch (in.op) {
          case Op::add: a = R(A); b = R(B); cin = "0"; carry = false; break;
          case Op::subf: a = "~" + R(A); b = R(B); cin = "1"; carry = false; break;
          case Op::addc: a = R(A); b = R(B); cin = "0"; break;
          case Op::subfc: a = "~" + R(A); b = R(B); cin = "1"; break;
          case Op::adde: a = R(A); b = R(B); cin = "c.xer_ca"; break;
          case Op::subfe: a = "~" + R(A); b = R(B); cin = "c.xer_ca"; break;
          case Op::addze: a = R(A); b = "0u"; cin = "c.xer_ca"; break;
          case Op::subfze: a = "~" + R(A); b = "0u"; cin = "c.xer_ca"; break;
          case Op::addme: a = R(A); b = "0xFFFFFFFFu"; cin = "c.xer_ca"; break;
          case Op::subfme: a = "~" + R(A); b = "0xFFFFFFFFu"; cin = "c.xer_ca"; break;
          default: a = "~" + R(A); b = "0u"; cin = "1"; carry = false; break;  // neg
        }
        o_ += fmt("  { uint32_t a = %s, b = %s, r;\n", a.c_str(), b.c_str());
        if (carry) o_ += fmt("    r = addc(c, a, b, %s);\n", cin.c_str());
        else o_ += fmt("    r = a + b + %s;\n", cin.c_str());
        // Signed overflow of a + b + cin: operands of equal sign, result of the other sign.
        if (in.oe()) o_ += "    set_ov(c, add_ov(a, b, r));\n";
        o_ += fmt("    c.r[%u] = r; }\n", D);
        rc(in, R(D));
        return;
      }
      case Op::mullw:
        if (in.oe()) line(fmt("{ int64_t p = int64_t(int32_t(c.r[%u])) * int32_t(c.r[%u]); set_ov(c, p != int32_t(p)); c.r[%u] = uint32_t(p); }", A, B, D));
        else line(fmt("c.r[%u] = c.r[%u] * c.r[%u];", D, A, B));
        rc(in, R(D));
        return;
      case Op::mulhw: line(fmt("c.r[%u] = uint32_t((int64_t(int32_t(c.r[%u])) * int32_t(c.r[%u])) >> 32);", D, A, B)); rc(in, R(D)); return;
      case Op::mulhwu: line(fmt("c.r[%u] = uint32_t((uint64_t(c.r[%u]) * c.r[%u]) >> 32);", D, A, B)); rc(in, R(D)); return;
      case Op::divw: line(fmt("c.r[%u] = divw(c, c.r[%u], c.r[%u], %s);", D, A, B, in.oe() ? "true" : "false")); rc(in, R(D)); return;
      case Op::divwu: line(fmt("c.r[%u] = divwu(c, c.r[%u], c.r[%u], %s);", D, A, B, in.oe() ? "true" : "false")); rc(in, R(D)); return;

      // ---- compare ----
      case Op::cmpi: line(fmt("cmp_s(c, %u, int32_t(c.r[%u]), %d);", in.crfD(), A, in.simm())); return;
      case Op::cmpli: line(fmt("cmp_u(c, %u, c.r[%u], 0x%Xu);", in.crfD(), A, in.uimm())); return;
      case Op::cmp: line(fmt("cmp_s(c, %u, int32_t(c.r[%u]), int32_t(c.r[%u]));", in.crfD(), A, B)); return;
      case Op::cmpl: line(fmt("cmp_u(c, %u, c.r[%u], c.r[%u]);", in.crfD(), A, B)); return;

      // ---- logical / rotate / shift (rA = f(rS)) ----
      case Op::ori: line(fmt("c.r[%u] = c.r[%u] | %s;", A, D, uimm_lo(in).c_str())); return;
      case Op::oris: line(fmt("c.r[%u] = c.r[%u] | %s;", A, D, uimm_hi(in).c_str())); return;
      case Op::xori: line(fmt("c.r[%u] = c.r[%u] ^ 0x%Xu;", A, D, in.uimm())); return;
      case Op::xoris: line(fmt("c.r[%u] = c.r[%u] ^ 0x%Xu;", A, D, in.uimm() << 16)); return;
      case Op::andi_: line(fmt("c.r[%u] = c.r[%u] & 0x%Xu;", A, D, in.uimm())); line(fmt("rc0(c, c.r[%u]);", A)); return;
      case Op::andis_: line(fmt("c.r[%u] = c.r[%u] & 0x%Xu;", A, D, in.uimm() << 16)); line(fmt("rc0(c, c.r[%u]);", A)); return;
      case Op::and_: line(fmt("c.r[%u] = c.r[%u] & c.r[%u];", A, D, B)); rc(in, R(A)); return;
      case Op::or_: line(fmt("c.r[%u] = c.r[%u] | c.r[%u];", A, D, B)); rc(in, R(A)); return;
      case Op::xor_: line(fmt("c.r[%u] = c.r[%u] ^ c.r[%u];", A, D, B)); rc(in, R(A)); return;
      case Op::nand: line(fmt("c.r[%u] = ~(c.r[%u] & c.r[%u]);", A, D, B)); rc(in, R(A)); return;
      case Op::nor: line(fmt("c.r[%u] = ~(c.r[%u] | c.r[%u]);", A, D, B)); rc(in, R(A)); return;
      case Op::eqv: line(fmt("c.r[%u] = ~(c.r[%u] ^ c.r[%u]);", A, D, B)); rc(in, R(A)); return;
      case Op::andc: line(fmt("c.r[%u] = c.r[%u] & ~c.r[%u];", A, D, B)); rc(in, R(A)); return;
      case Op::orc: line(fmt("c.r[%u] = c.r[%u] | ~c.r[%u];", A, D, B)); rc(in, R(A)); return;
      case Op::extsb: line(fmt("c.r[%u] = uint32_t(int32_t(int8_t(c.r[%u])));", A, D)); rc(in, R(A)); return;
      case Op::extsh: line(fmt("c.r[%u] = uint32_t(int32_t(int16_t(c.r[%u])));", A, D)); rc(in, R(A)); return;
      case Op::cntlzw: line(fmt("c.r[%u] = cntlzw(c.r[%u]);", A, D)); rc(in, R(A)); return;
      case Op::rlwinm:
        line(fmt("c.r[%u] = rotl(c.r[%u], %u) & 0x%08Xu;", A, D, B, mask(C, in.me())));
        rc(in, R(A));
        return;
      case Op::rlwnm:
        line(fmt("c.r[%u] = rotl(c.r[%u], c.r[%u]) & 0x%08Xu;", A, D, B, mask(C, in.me())));
        rc(in, R(A));
        return;
      case Op::rlwimi: {
        uint32_t m = mask(C, in.me());
        line(fmt("c.r[%u] = (rotl(c.r[%u], %u) & 0x%08Xu) | (c.r[%u] & 0x%08Xu);", A, D, B, m, A, ~m));
        rc(in, R(A));
        return;
      }
      case Op::slw: line(fmt("c.r[%u] = (c.r[%u] & 0x20) ? 0u : (c.r[%u] << (c.r[%u] & 31));", A, B, D, B)); rc(in, R(A)); return;
      case Op::srw: line(fmt("c.r[%u] = (c.r[%u] & 0x20) ? 0u : (c.r[%u] >> (c.r[%u] & 31));", A, B, D, B)); rc(in, R(A)); return;
      case Op::sraw: line(fmt("c.r[%u] = sraw(c, c.r[%u], c.r[%u] & 0x3F);", A, D, B)); rc(in, R(A)); return;
      case Op::srawi: line(fmt("c.r[%u] = sraw(c, c.r[%u], %u);", A, D, B)); rc(in, R(A)); return;

      // ---- loads / stores ----
      case Op::lwz: mem(fmt("c.r[%u] = rd32@(c, %s);", D, ea_d(in).c_str())); return;
      case Op::lhz: mem(fmt("c.r[%u] = rd16@(c, %s);", D, ea_d(in).c_str())); return;
      case Op::lha: mem(fmt("c.r[%u] = uint32_t(int32_t(int16_t(rd16@(c, %s))));", D, ea_d(in).c_str())); return;
      case Op::lbz: mem(fmt("c.r[%u] = rd8@(c, %s);", D, ea_d(in).c_str())); return;
      case Op::stw: mem(fmt("wr32@(c, %s, c.r[%u]);", ea_d(in).c_str(), D)); return;
      case Op::sth: mem(fmt("wr16@(c, %s, uint16_t(c.r[%u]));", ea_d(in).c_str(), D)); return;
      case Op::stb: mem(fmt("wr8@(c, %s, uint8_t(c.r[%u]));", ea_d(in).c_str(), D)); return;
      case Op::lwzu: case Op::lhzu: case Op::lhau: case Op::lbzu: {
        const char* ld = in.op == Op::lwzu ? "rd32@(c, ea)" : in.op == Op::lbzu ? "rd8@(c, ea)"
                       : in.op == Op::lhzu ? "rd16@(c, ea)" : "uint32_t(int32_t(int16_t(rd16@(c, ea))))";
        mem(fmt("{ uint32_t ea = c.r[%u] + %s; c.r[%u] = %s; c.r[%u] = ea; }", A, simm(in).c_str(), D, ld, A));
        return;
      }
      case Op::stwu: case Op::sthu: case Op::stbu: {
        const char* st = in.op == Op::stwu ? "wr32@(c, ea, v)" : in.op == Op::sthu ? "wr16@(c, ea, uint16_t(v))" : "wr8@(c, ea, uint8_t(v))";
        mem(fmt("{ uint32_t ea = c.r[%u] + %s, v = c.r[%u]; %s; c.r[%u] = ea; }", A, simm(in).c_str(), D, st, A));
        return;
      }
      case Op::lwzx: mem(fmt("c.r[%u] = rd32@(c, %s);", D, ea_x(in).c_str())); return;
      case Op::lhzx: mem(fmt("c.r[%u] = rd16@(c, %s);", D, ea_x(in).c_str())); return;
      case Op::lhax: mem(fmt("c.r[%u] = uint32_t(int32_t(int16_t(rd16@(c, %s))));", D, ea_x(in).c_str())); return;
      case Op::lbzx: mem(fmt("c.r[%u] = rd8@(c, %s);", D, ea_x(in).c_str())); return;
      case Op::lwbrx: mem(fmt("c.r[%u] = bswap32(rd32@(c, %s));", D, ea_x(in).c_str())); return;
      case Op::lhbrx: mem(fmt("c.r[%u] = bswap16(rd16@(c, %s));", D, ea_x(in).c_str())); return;
      case Op::stwx: mem(fmt("wr32@(c, %s, c.r[%u]);", ea_x(in).c_str(), D)); return;
      case Op::sthx: mem(fmt("wr16@(c, %s, uint16_t(c.r[%u]));", ea_x(in).c_str(), D)); return;
      case Op::stbx: mem(fmt("wr8@(c, %s, uint8_t(c.r[%u]));", ea_x(in).c_str(), D)); return;
      case Op::stwbrx: mem(fmt("wr32@(c, %s, bswap32(c.r[%u]));", ea_x(in).c_str(), D)); return;
      case Op::sthbrx: mem(fmt("wr16@(c, %s, bswap16(uint16_t(c.r[%u])));", ea_x(in).c_str(), D)); return;
      case Op::lwzux: case Op::lhzux: case Op::lhaux: case Op::lbzux: {
        const char* ld = in.op == Op::lwzux ? "rd32@(c, ea)" : in.op == Op::lbzux ? "rd8@(c, ea)"
                       : in.op == Op::lhzux ? "rd16@(c, ea)" : "uint32_t(int32_t(int16_t(rd16@(c, ea))))";
        mem(fmt("{ uint32_t ea = c.r[%u] + c.r[%u]; c.r[%u] = %s; c.r[%u] = ea; }", A, B, D, ld, A));
        return;
      }
      case Op::stwux: case Op::sthux: case Op::stbux: {
        const char* st = in.op == Op::stwux ? "wr32@(c, ea, v)" : in.op == Op::sthux ? "wr16@(c, ea, uint16_t(v))" : "wr8@(c, ea, uint8_t(v))";
        mem(fmt("{ uint32_t ea = c.r[%u] + c.r[%u], v = c.r[%u]; %s; c.r[%u] = ea; }", A, B, D, st, A));
        return;
      }
      case Op::lmw: case Op::stmw: {
        std::string t = fmt("{ uint32_t ea = %s;", ea_d(in).c_str());
        for (uint32_t i = D; i < 32; ++i)
          t += in.op == Op::lmw ? fmt(" c.r[%u] = rd32@(c, ea + %uu);", i, 4 * (i - D)) : fmt(" wr32@(c, ea + %uu, c.r[%u]);", 4 * (i - D), i);
        mem(t + " }");
        return;
      }
      case Op::lswi: mem(fmt("lswi(c, %u, %s, %u);", D, A ? R(A).c_str() : "0u", B ? B : 32)); return;
      case Op::stswi: mem(fmt("stswi(c, %u, %s, %u);", D, A ? R(A).c_str() : "0u", B ? B : 32)); return;
      case Op::lswx: mem(fmt("lswi(c, %u, %s, c.xer_bc);", D, ea_x(in).c_str())); return;
      case Op::stswx: mem(fmt("stswi(c, %u, %s, c.xer_bc);", D, ea_x(in).c_str())); return;
      case Op::lwarx: mem(fmt("{ uint32_t ea = %s; c.reserve = true; c.reserve_addr = ea; c.r[%u] = rd32@(c, ea); }", ea_x(in).c_str(), D)); return;
      case Op::stwcx_:
        mem(fmt("{ uint32_t ea = %s; if (c.reserve && c.reserve_addr == ea) { wr32@(c, ea, c.r[%u]); c.crf[0] = uint8_t(2 | c.xer_so); } else c.crf[0] = c.xer_so; c.reserve = false; }", ea_x(in).c_str(), D));
        return;

      // ---- floating-point loads / stores ----
      case Op::lfs: mem(fmt("{ double v = lfs_value(rd32@(c, %s)); c.f[%u].ps0 = v; c.f[%u].ps1 = v; }", ea_d(in).c_str(), D, D)); return;
      case Op::lfsx: mem(fmt("{ double v = lfs_value(rd32@(c, %s)); c.f[%u].ps0 = v; c.f[%u].ps1 = v; }", ea_x(in).c_str(), D, D)); return;
      case Op::lfsu: mem(fmt("{ uint32_t ea = c.r[%u] + %s; double v = lfs_value(rd32@(c, ea)); c.f[%u].ps0 = v; c.f[%u].ps1 = v; c.r[%u] = ea; }", A, simm(in).c_str(), D, D, A)); return;
      case Op::lfsux: mem(fmt("{ uint32_t ea = c.r[%u] + c.r[%u]; double v = lfs_value(rd32@(c, ea)); c.f[%u].ps0 = v; c.f[%u].ps1 = v; c.r[%u] = ea; }", A, B, D, D, A)); return;
      case Op::lfd: mem(fmt("c.f[%u].ps0 = bitsd(rd64@(c, %s));", D, ea_d(in).c_str())); return;
      case Op::lfdx: mem(fmt("c.f[%u].ps0 = bitsd(rd64@(c, %s));", D, ea_x(in).c_str())); return;
      case Op::lfdu: mem(fmt("{ uint32_t ea = c.r[%u] + %s; c.f[%u].ps0 = bitsd(rd64@(c, ea)); c.r[%u] = ea; }", A, simm(in).c_str(), D, A)); return;
      case Op::lfdux: mem(fmt("{ uint32_t ea = c.r[%u] + c.r[%u]; c.f[%u].ps0 = bitsd(rd64@(c, ea)); c.r[%u] = ea; }", A, B, D, A)); return;
      case Op::stfs: mem(fmt("wr32@(c, %s, stfs_value(c.f[%u].ps0));", ea_d(in).c_str(), D)); return;
      case Op::stfsx: mem(fmt("wr32@(c, %s, stfs_value(c.f[%u].ps0));", ea_x(in).c_str(), D)); return;
      case Op::stfsu: mem(fmt("{ uint32_t ea = c.r[%u] + %s; wr32@(c, ea, stfs_value(c.f[%u].ps0)); c.r[%u] = ea; }", A, simm(in).c_str(), D, A)); return;
      case Op::stfsux: mem(fmt("{ uint32_t ea = c.r[%u] + c.r[%u]; wr32@(c, ea, stfs_value(c.f[%u].ps0)); c.r[%u] = ea; }", A, B, D, A)); return;
      case Op::stfd: mem(fmt("wr64@(c, %s, dbits(c.f[%u].ps0));", ea_d(in).c_str(), D)); return;
      case Op::stfdx: mem(fmt("wr64@(c, %s, dbits(c.f[%u].ps0));", ea_x(in).c_str(), D)); return;
      case Op::stfdu: mem(fmt("{ uint32_t ea = c.r[%u] + %s; wr64@(c, ea, dbits(c.f[%u].ps0)); c.r[%u] = ea; }", A, simm(in).c_str(), D, A)); return;
      case Op::stfdux: mem(fmt("{ uint32_t ea = c.r[%u] + c.r[%u]; wr64@(c, ea, dbits(c.f[%u].ps0)); c.r[%u] = ea; }", A, B, D, A)); return;
      case Op::stfiwx: mem(fmt("wr32@(c, %s, uint32_t(dbits(c.f[%u].ps0)));", ea_x(in).c_str(), D)); return;

      // ---- paired-single loads / stores ----
      case Op::psq_l: mem(fmt("psq_load@(c, %u, %s, %u, %u);", D, A ? fmt("c.r[%u] + 0x%08Xu", A, uint32_t(in.ps_d())).c_str() : fmt("0x%08Xu", uint32_t(in.ps_d())).c_str(), in.ps_w(), in.ps_i())); return;
      case Op::psq_st: mem(fmt("psq_store@(c, %u, %s, %u, %u);", D, A ? fmt("c.r[%u] + 0x%08Xu", A, uint32_t(in.ps_d())).c_str() : fmt("0x%08Xu", uint32_t(in.ps_d())).c_str(), in.ps_w(), in.ps_i())); return;
      case Op::psq_lu: mem(fmt("{ uint32_t ea = c.r[%u] + 0x%08Xu; psq_load@(c, %u, ea, %u, %u); c.r[%u] = ea; }", A, uint32_t(in.ps_d()), D, in.ps_w(), in.ps_i(), A)); return;
      case Op::psq_stu: mem(fmt("{ uint32_t ea = c.r[%u] + 0x%08Xu; psq_store@(c, %u, ea, %u, %u); c.r[%u] = ea; }", A, uint32_t(in.ps_d()), D, in.ps_w(), in.ps_i(), A)); return;
      case Op::psq_lx: mem(fmt("psq_load@(c, %u, %s, %u, %u);", D, ea_x(in).c_str(), in.psx_w(), in.psx_i())); return;
      case Op::psq_stx: mem(fmt("psq_store@(c, %u, %s, %u, %u);", D, ea_x(in).c_str(), in.psx_w(), in.psx_i())); return;
      case Op::psq_lux: mem(fmt("{ uint32_t ea = c.r[%u] + c.r[%u]; psq_load@(c, %u, ea, %u, %u); c.r[%u] = ea; }", A, B, D, in.psx_w(), in.psx_i(), A)); return;
      case Op::psq_stux: mem(fmt("{ uint32_t ea = c.r[%u] + c.r[%u]; psq_store@(c, %u, ea, %u, %u); c.r[%u] = ea; }", A, B, D, in.psx_w(), in.psx_i(), A)); return;

      // ---- floating point arithmetic: single (both slots), double (ps0) ----
      // NaN results follow PowerPC rules (fixnan / fneg_result: operand priority frA, frB, frC).
      case Op::fadds: fs_result(in, nan2(F0(A) + " + " + F0(B), F0(A), F0(B))); return;
      case Op::fsubs: fs_result(in, nan2(F0(A) + " - " + F0(B), F0(A), F0(B))); return;
      case Op::fmuls: fs_result(in, nan2(F0(A) + " * force25(" + F0(C) + ")", F0(A), F0(C))); return;
      case Op::fdivs: fs_result(in, nan2(F0(A) + " / " + F0(B), F0(A), F0(B))); return;
      case Op::fmadds: fs_result(in, madd(F0(A), F0(C), F0(B), true, false, false)); return;
      case Op::fmsubs: fs_result(in, madd(F0(A), F0(C), F0(B), true, true, false)); return;
      case Op::fnmadds: fs_result(in, madd(F0(A), F0(C), F0(B), true, false, true)); return;
      case Op::fnmsubs: fs_result(in, madd(F0(A), F0(C), F0(B), true, true, true)); return;
      case Op::fres:
        o_ += fmt("  { double t = fres_estimate(c.f[%u].ps0); c.f[%u].ps0 = t; c.f[%u].ps1 = t; }\n", B, D, D);
        if (in.rc()) line("c.crf[1] = uint8_t(c.fpscr >> 28);");
        return;
      case Op::fadd: fd_result(in, nan2(F0(A) + " + " + F0(B), F0(A), F0(B))); return;
      case Op::fsub: fd_result(in, nan2(F0(A) + " - " + F0(B), F0(A), F0(B))); return;
      case Op::fmul: fd_result(in, nan2(F0(A) + " * " + F0(C), F0(A), F0(C))); return;
      case Op::fdiv: fd_result(in, nan2(F0(A) + " / " + F0(B), F0(A), F0(B))); return;
      case Op::fmadd: fd_result(in, madd(F0(A), F0(C), F0(B), false, false, false)); return;
      case Op::fmsub: fd_result(in, madd(F0(A), F0(C), F0(B), false, true, false)); return;
      case Op::fnmadd: fd_result(in, madd(F0(A), F0(C), F0(B), false, false, true)); return;
      case Op::fnmsub: fd_result(in, madd(F0(A), F0(C), F0(B), false, true, true)); return;
      case Op::frsqrte: fd_result(in, "frsqrte_estimate(" + F0(B) + ")"); return;
      case Op::fsel: fd_result(in, "(" + F0(A) + " >= 0.0 ? " + F0(C) + " : " + F0(B) + ")"); return;
      case Op::frsp: fs_result(in, F0(B)); return;
      case Op::fctiw: fd_result(in, fmt("bitsd(fctiw(c, c.f[%u].ps0, false))", B)); return;
      case Op::fctiwz: fd_result(in, fmt("bitsd(fctiw(c, c.f[%u].ps0, true))", B)); return;
      case Op::fmr: fd_result(in, F0(B)); return;
      case Op::fneg: fd_result(in, fmt("bitsd(dbits(c.f[%u].ps0) ^ 0x8000000000000000ull)", B)); return;
      case Op::fabs: fd_result(in, fmt("bitsd(dbits(c.f[%u].ps0) & 0x7FFFFFFFFFFFFFFFull)", B)); return;
      case Op::fnabs: fd_result(in, fmt("bitsd(dbits(c.f[%u].ps0) | 0x8000000000000000ull)", B)); return;
      case Op::fcmpu: line(fmt("c.crf[%u] = fcmp(c, c.f[%u].ps0, c.f[%u].ps0, false);", in.crfD(), A, B)); return;
      case Op::fcmpo: line(fmt("c.crf[%u] = fcmp(c, c.f[%u].ps0, c.f[%u].ps0, true);", in.crfD(), A, B)); return;
      case Op::mffs: fd_result(in, "bitsd(0xFFF8000000000000ull | c.fpscr)"); return;
      case Op::mtfsf: {
        uint32_t fm = in.bits(7, 14), m = 0;
        for (int i = 0; i < 8; ++i)
          if (fm & (0x80u >> i)) m |= 0xF0000000u >> (4 * i);
        line(fmt("c.fpscr = (c.fpscr & 0x%08Xu) | (uint32_t(dbits(c.f[%u].ps0)) & 0x%08Xu); fpscr_changed(c);", ~m, B, m));
        if (in.rc()) line("c.crf[1] = uint8_t(c.fpscr >> 28);");
        return;
      }
      case Op::mtfsfi: {
        uint32_t sh = 28 - 4 * in.crfD();
        line(fmt("c.fpscr = (c.fpscr & 0x%08Xu) | (0x%Xu << %u); fpscr_changed(c);", ~(0xFu << sh), in.bits(16, 19), sh));
        if (in.rc()) line("c.crf[1] = uint8_t(c.fpscr >> 28);");
        return;
      }
      case Op::mtfsb0: line(fmt("c.fpscr &= ~0x%08Xu; fpscr_changed(c);", 0x80000000u >> D)); if (in.rc()) line("c.crf[1] = uint8_t(c.fpscr >> 28);"); return;
      case Op::mtfsb1: line(fmt("c.fpscr |= 0x%08Xu; fpscr_changed(c);", 0x80000000u >> D)); if (in.rc()) line("c.crf[1] = uint8_t(c.fpscr >> 28);"); return;
      case Op::mcrfs: {
        uint32_t sh = 28 - 4 * in.crfS();
        // Exception bits of the copied field are cleared (FX, OX, UX, ZX, XX, VX*); FEX / VX are summaries.
        line(fmt("c.crf[%u] = uint8_t((c.fpscr >> %u) & 15); c.fpscr &= ~(0x%08Xu & 0x9FF80700u);", in.crfD(), sh, 0xFu << sh));
        return;
      }

      // ---- paired singles ----
      case Op::ps_add: line(fmt("ps_arith<0>(c, %u, %u, %u);", D, A, B)); if (in.rc()) line("c.crf[1] = uint8_t(c.fpscr >> 28);"); return;
      case Op::ps_sub: line(fmt("ps_arith<1>(c, %u, %u, %u);", D, A, B)); if (in.rc()) line("c.crf[1] = uint8_t(c.fpscr >> 28);"); return;
      case Op::ps_mul: line(fmt("ps_mul<0>(c, %u, %u, %u);", D, A, C)); if (in.rc()) line("c.crf[1] = uint8_t(c.fpscr >> 28);"); return;
      case Op::ps_div: line(fmt("ps_arith<2>(c, %u, %u, %u);", D, A, B)); if (in.rc()) line("c.crf[1] = uint8_t(c.fpscr >> 28);"); return;
      case Op::ps_madd: line(fmt("ps_madd<0, false, false>(c, %u, %u, %u, %u);", D, A, C, B)); if (in.rc()) line("c.crf[1] = uint8_t(c.fpscr >> 28);"); return;
      case Op::ps_msub: line(fmt("ps_madd<0, true, false>(c, %u, %u, %u, %u);", D, A, C, B)); if (in.rc()) line("c.crf[1] = uint8_t(c.fpscr >> 28);"); return;
      case Op::ps_nmadd: line(fmt("ps_madd<0, false, true>(c, %u, %u, %u, %u);", D, A, C, B)); if (in.rc()) line("c.crf[1] = uint8_t(c.fpscr >> 28);"); return;
      case Op::ps_nmsub: line(fmt("ps_madd<0, true, true>(c, %u, %u, %u, %u);", D, A, C, B)); if (in.rc()) line("c.crf[1] = uint8_t(c.fpscr >> 28);"); return;
      case Op::ps_muls0: line(fmt("ps_mul<1>(c, %u, %u, %u);", D, A, C)); if (in.rc()) line("c.crf[1] = uint8_t(c.fpscr >> 28);"); return;
      case Op::ps_muls1: line(fmt("ps_mul<2>(c, %u, %u, %u);", D, A, C)); if (in.rc()) line("c.crf[1] = uint8_t(c.fpscr >> 28);"); return;
      case Op::ps_madds0: line(fmt("ps_madd<1, false, false>(c, %u, %u, %u, %u);", D, A, C, B)); if (in.rc()) line("c.crf[1] = uint8_t(c.fpscr >> 28);"); return;
      case Op::ps_madds1: line(fmt("ps_madd<2, false, false>(c, %u, %u, %u, %u);", D, A, C, B)); if (in.rc()) line("c.crf[1] = uint8_t(c.fpscr >> 28);"); return;
      case Op::ps_sum0: ps_result(in, nan2(F0(A) + " + " + F1(B), F0(A), F1(B)), "round_single(" + F1(C) + ")"); return;
      case Op::ps_sum1: ps_result(in, "round_single(" + F0(C) + ")", nan2(F0(A) + " + " + F1(B), F0(A), F1(B))); return;
      case Op::ps_sel: ps_result(in, "(" + F0(A) + " >= 0.0 ? " + F0(C) + " : " + F0(B) + ")", "(" + F1(A) + " >= 0.0 ? " + F1(C) + " : " + F1(B) + ")", false); return;
      case Op::ps_res: ps_result(in, "fres_estimate(" + F0(B) + ")", "fres_estimate(" + F1(B) + ")", false); return;
      case Op::ps_rsqrte: ps_result(in, "round_single(frsqrte_estimate(" + F0(B) + "))", "round_single(frsqrte_estimate(" + F1(B) + "))", false); return;
      case Op::ps_mr: ps_result(in, F0(B), F1(B), false); return;
      case Op::ps_neg: ps_result(in, fmt("bitsd(dbits(c.f[%u].ps0) ^ 0x8000000000000000ull)", B), fmt("bitsd(dbits(c.f[%u].ps1) ^ 0x8000000000000000ull)", B), false); return;
      case Op::ps_abs: ps_result(in, fmt("bitsd(dbits(c.f[%u].ps0) & 0x7FFFFFFFFFFFFFFFull)", B), fmt("bitsd(dbits(c.f[%u].ps1) & 0x7FFFFFFFFFFFFFFFull)", B), false); return;
      case Op::ps_nabs: ps_result(in, fmt("bitsd(dbits(c.f[%u].ps0) | 0x8000000000000000ull)", B), fmt("bitsd(dbits(c.f[%u].ps1) | 0x8000000000000000ull)", B), false); return;
      case Op::ps_merge00: ps_result(in, F0(A), F0(B), false); return;
      case Op::ps_merge01: ps_result(in, F0(A), F1(B), false); return;
      case Op::ps_merge10: ps_result(in, F1(A), F0(B), false); return;
      case Op::ps_merge11: ps_result(in, F1(A), F1(B), false); return;
      case Op::ps_cmpu0: line(fmt("c.crf[%u] = fcmp(c, c.f[%u].ps0, c.f[%u].ps0, false);", in.crfD(), A, B)); return;
      case Op::ps_cmpo0: line(fmt("c.crf[%u] = fcmp(c, c.f[%u].ps0, c.f[%u].ps0, true);", in.crfD(), A, B)); return;
      case Op::ps_cmpu1: line(fmt("c.crf[%u] = fcmp(c, c.f[%u].ps1, c.f[%u].ps1, false);", in.crfD(), A, B)); return;
      case Op::ps_cmpo1: line(fmt("c.crf[%u] = fcmp(c, c.f[%u].ps1, c.f[%u].ps1, true);", in.crfD(), A, B)); return;

      // ---- condition register ----
      case Op::mcrf: line(fmt("c.crf[%u] = c.crf[%u];", in.crfD(), in.crfS())); return;
      case Op::crand: line(fmt("set_crbit(c, %u, crbit(c, %u) & crbit(c, %u));", D, A, B)); return;
      case Op::cror: line(fmt("set_crbit(c, %u, crbit(c, %u) | crbit(c, %u));", D, A, B)); return;
      case Op::crxor: line(fmt("set_crbit(c, %u, crbit(c, %u) ^ crbit(c, %u));", D, A, B)); return;
      case Op::crnand: line(fmt("set_crbit(c, %u, !(crbit(c, %u) & crbit(c, %u)));", D, A, B)); return;
      case Op::crnor: line(fmt("set_crbit(c, %u, !(crbit(c, %u) | crbit(c, %u)));", D, A, B)); return;
      case Op::creqv: line(fmt("set_crbit(c, %u, !(crbit(c, %u) ^ crbit(c, %u)));", D, A, B)); return;
      case Op::crandc: line(fmt("set_crbit(c, %u, crbit(c, %u) & !crbit(c, %u));", D, A, B)); return;
      case Op::crorc: line(fmt("set_crbit(c, %u, crbit(c, %u) | !crbit(c, %u));", D, A, B)); return;
      case Op::mfcr: line(fmt("c.r[%u] = get_cr(c);", D)); return;
      case Op::mtcrf: line(fmt("set_cr_masked(c, c.r[%u], 0x%02Xu);", D, in.bits(12, 19))); return;
      case Op::mcrxr: line(fmt("c.crf[%u] = uint8_t((c.xer_so << 3) | (c.xer_ov << 2) | (c.xer_ca << 1)); c.xer_so = c.xer_ov = c.xer_ca = 0;", in.crfD())); return;

      // ---- special registers / system ----
      case Op::mfspr:
        switch (in.spr()) {
          case 8: line(fmt("c.r[%u] = c.lr;", D)); return;
          case 9: line(fmt("c.r[%u] = c.ctr;", D)); return;
          case 1: line(fmt("c.r[%u] = get_xer(c);", D)); return;
          default:
            if (in.spr() >= 912 && in.spr() <= 919) line(fmt("c.r[%u] = c.gqr[%u];", D, in.spr() - 912));
            else line(fmt("c.r[%u] = mfspr(c, %u);", D, in.spr()));
            return;
        }
      case Op::mtspr:
        switch (in.spr()) {
          case 8: line(fmt("c.lr = c.r[%u];", D)); return;
          case 9: line(fmt("c.ctr = c.r[%u];", D)); return;
          case 1: line(fmt("set_xer(c, c.r[%u]);", D)); return;
          default:
            if (in.spr() >= 912 && in.spr() <= 919) line(fmt("c.gqr[%u] = c.r[%u];", in.spr() - 912, D));
            else line(fmt("mtspr(c, %u, c.r[%u]);", in.spr(), D));
            return;
        }
      case Op::mftb: line(fmt("c.r[%u] = mftb(c, %u);", D, in.spr())); return;
      case Op::mfmsr: line(fmt("c.r[%u] = c.msr;", D)); return;
      case Op::mtmsr: line(fmt("mtmsr(c, c.r[%u]);", D)); return;
      case Op::mfsr: line(fmt("c.r[%u] = mfspr(c, 0x10000u | %u);", D, in.bits(12, 15))); return;
      case Op::mtsr: line(fmt("mtspr(c, 0x10000u | %u, c.r[%u]);", in.bits(12, 15), D)); return;
      case Op::mfsrin: line(fmt("c.r[%u] = mfspr(c, 0x10000u | (c.r[%u] >> 28));", D, B)); return;
      case Op::mtsrin: line(fmt("mtspr(c, 0x10000u | (c.r[%u] >> 28), c.r[%u]);", B, D)); return;
      case Op::sc: line(fmt("sc(c, 0x%08Xu);", pc)); return;
      case Op::rfi: line(fmt("\1rfi(c, 0x%08Xu); SHSM_RET(c, 0x%08Xu);", pc, pc)); return;  // runtime checks SRR0 == LR
      case Op::twi: case Op::tw: {
        uint32_t to = D;
        std::string b = in.op == Op::twi ? fmt("0x%08Xu", uint32_t(in.simm())) : R(B);
        if (to == 31) {
          line(fmt("trap(c, 0x%08Xu);", pc));
          return;
        }
        std::string conds;
        auto add = [&](const std::string& s) { conds += (conds.empty() ? "" : " || ") + s; };
        if (to & 16) add(fmt("int32_t(c.r[%u]) < int32_t(%s)", A, b.c_str()));
        if (to & 8) add(fmt("int32_t(c.r[%u]) > int32_t(%s)", A, b.c_str()));
        if (to & 4) add(fmt("c.r[%u] == %s", A, b.c_str()));
        if (to & 2) add(fmt("c.r[%u] < %s", A, b.c_str()));
        if (to & 1) add(fmt("c.r[%u] > %s", A, b.c_str()));
        if (!conds.empty()) line(fmt("if (%s) trap(c, 0x%08Xu);", conds.c_str(), pc));
        return;
      }
      case Op::sync: case Op::isync: case Op::eieio: case Op::dcbst: case Op::dcbf: case Op::dcbi: case Op::dcbt:
      case Op::dcbtst: case Op::tlbie: case Op::tlbsync:
        return;  // no effect on a coherent host
      case Op::dcbz: line(fmt("dcbz(c, %s);", ea_x(in).c_str())); return;
      case Op::dcbz_l: line(fmt("dcbz_l(c, %s);", ea_x(in).c_str())); return;
      case Op::icbi: line(fmt("icbi(c, %s);", ea_x(in).c_str())); return;
      case Op::eciwx: case Op::ecowx: line(fmt("invalid_insn(c, 0x%08Xu, 0x%08Xu);", pc, in.w)); return;
      default: line(fmt("invalid_insn(c, 0x%08Xu, 0x%08Xu);  // no translation", pc, in.w)); return;
    }
  }
};

const char* kPrelude =
    "// Generated by shsm_recomp from your own main.dol. Do not edit, do not commit.\n"
    "#include \"cpu/guest.h\"\n"
    "#include \"funcs.h\"\n"
    "namespace shsm {\n"
    "void lswi(CPU& c, uint32_t rd, uint32_t ea, uint32_t n);\n"
    "void stswi(CPU& c, uint32_t rs, uint32_t ea, uint32_t n);\n"
    "#if SHSM_DEV_CHECKS\n"
    "#define push_ret_if_dev(c, r) ::shsm::push_ret(c, r)\n"
    "#else\n"
    "#define push_ret_if_dev(c, r) ((void)0)\n"
    "#endif\n"
    "[[noreturn]] void invalid_target(CPU& c);\n";
}  // namespace

bool generate(const Analysis& an, const CodegenConfig& cfg, CodegenStats* st, std::string* err) {
  namespace fs = std::filesystem;
  fs::create_directories(cfg.out_dir);
  // Declarations.
  {
    std::string h = "// Generated by shsm_recomp. Do not edit, do not commit.\n#pragma once\n#include \"cpu/guest.h\"\nnamespace shsm {\n";
    for (auto& [a, f] : an.funcs) {
      h += fmt("void %s(CPU& c);\n", fn_name(a).c_str());
      if ((cfg.wrap.count(a) || cfg.after.count(a)) && cfg.hle.count(a)) h += fmt("void %s_orig(CPU& c);\n", fn_name(a).c_str());
    }
    h += "namespace hle {\n";
    std::set<std::string> names;
    for (auto& [a, n] : cfg.hle)
      if (names.insert(n).second) {
        if (cfg.after.count(a)) h += fmt("void %s(CPU& c, uint32_t r3, uint32_t r4, uint32_t r5);\n", n.c_str());
        else h += fmt("%s %s(CPU& c);\n", cfg.wrap.count(a) ? "bool" : "void", n.c_str());
      }
    h += "}  // namespace hle\n}  // namespace shsm\n";
    write_if_changed(cfg.out_dir + "/funcs.h", h);
  }
  // Bodies, split into chunks of roughly equal instruction count.
  size_t total = 0;
  for (auto& [a, f] : an.funcs) total += (f.body_end - f.start) / 4;
  int nchunks = std::max(1, std::min(cfg.chunks, int(an.funcs.size() / 256) + 1));
  size_t per = total / size_t(nchunks) + 1, acc = 0;
  int chunk = 0;
  std::string out = kPrelude;
  auto flush = [&]() {
    out += "}  // namespace shsm\n";
    write_if_changed(cfg.out_dir + fmt("/code_%02d.cpp", chunk), out);
    out = kPrelude;
    ++chunk;
    acc = 0;
  };
  for (auto& [a, f] : an.funcs) {
    ++st->functions;
    auto h = cfg.hle.find(a);
    if (h != cfg.hle.end() && cfg.after.count(a)) {  // the original, then the observer
      ++st->hle;
      FuncEmitter(an, f, out, *st, cfg.poll_backedges, fn_name(a) + "_orig").emit();
      out += fmt("void %s(CPU& c) {\n  c.pc = 0x%08Xu;\n  uint32_t a3 = c.r[3], a4 = c.r[4], a5 = c.r[5];\n  %s_orig(c);\n  hle::%s(c, a3, a4, a5);\n}\n\n",
                 fn_name(a).c_str(), a, fn_name(a).c_str(), h->second.c_str());
    } else if (h != cfg.hle.end() && cfg.wrap.count(a)) {  // hook first, then the original unless handled
      ++st->hle;
      FuncEmitter(an, f, out, *st, cfg.poll_backedges, fn_name(a) + "_orig").emit();
      out += fmt("void %s(CPU& c) {\n  c.pc = 0x%08Xu;\n  if (hle::%s(c)) SHSM_RET(c, 0x%08Xu);\n  %s_orig(c);\n}\n\n",
                 fn_name(a).c_str(), a, h->second.c_str(), a, fn_name(a).c_str());
    } else if (h != cfg.hle.end()) {
      ++st->hle;
      out += fmt("void %s(CPU& c) { c.pc = 0x%08Xu; hle::%s(c); SHSM_RET(c, 0x%08Xu); }\n\n", fn_name(a).c_str(), a,
                 h->second.c_str(), a);
    } else {
      FuncEmitter(an, f, out, *st, cfg.poll_backedges).emit();
    }
    acc += (f.body_end - f.start) / 4;
    if (acc >= per && chunk < nchunks - 1) flush();
  }
  flush();
  // Dispatch table, sorted by address.
  {
    std::string d = "// Generated by shsm_recomp. Do not edit, do not commit.\n#include \"cpu/guest.h\"\n#include \"funcs.h\"\nnamespace shsm {\n";
    d += "struct DispatchEntry { uint32_t addr; GuestFn fn; };\n";
    d += fmt("extern const uint32_t g_dispatch_count = %zu;\n", an.funcs.size());
    d += "extern const DispatchEntry g_dispatch[] = {\n";
    for (auto& [a, f] : an.funcs) d += fmt("  {0x%08Xu, &%s},\n", a, fn_name(a).c_str());
    d += "};\n}  // namespace shsm\n";
    write_if_changed(cfg.out_dir + "/dispatch.cpp", d);
  }
  // Title symbols for the runtime (shsm::sym::<name>, see runtime/os/title_symbols.h).
  {
    std::string d = "// Generated by shsm_recomp from the title config. Do not edit, do not commit.\n#include <cstdint>\n";
    d += "namespace shsm::sym {\n";
    for (auto& [n, a] : cfg.symbols) d += fmt("extern const uint32_t %s = 0x%08Xu;\n", n.c_str(), a);
    d += "}  // namespace shsm::sym\n";
    write_if_changed(cfg.out_dir + "/title_symbols.cpp", d);
  }
  (void)err;
  return true;
}

// ---- RSO modules ----------------------------------------------------------------------------
namespace {
const char* kModulePrelude =
    "// Generated by shsm_recomp from your own RSO module. Do not edit, do not commit.\n"
    "#include \"cpu/guest.h\"\n"
    "#include \"funcs.h\"\n"
    "#include \"rso_funcs.h\"\n"
    "namespace shsm {\n"
    "void lswi(CPU& c, uint32_t rd, uint32_t ea, uint32_t n);\n"
    "void stswi(CPU& c, uint32_t rs, uint32_t ea, uint32_t n);\n"
    "#if SHSM_DEV_CHECKS\n"
    "#define push_ret_if_dev(c, r) ::shsm::push_ret(c, r)\n"
    "#else\n"
    "#define push_ret_if_dev(c, r) ((void)0)\n"
    "#endif\n"
    "[[noreturn]] void invalid_target(CPU& c);\n";
}  // namespace

bool generate_module(const Analysis& an, const CodegenConfig& cfg, CodegenStats* st, std::string* err) {
  namespace fs = std::filesystem;
  fs::create_directories(cfg.out_dir);
  if (!an.dol->is_module()) {
    *err = "generate_module: not a module";
    return false;
  }
  std::string out = kModulePrelude;
  out += fmt("// module %d: %s at nominal 0x%08X\n", an.dol->module_id, an.dol->module_name.c_str(), an.dol->nominal_base);
  size_t before = st->unsupported_relocs;
  for (auto& [a, f] : an.funcs) {
    ++st->functions;
    FuncEmitter(an, f, out, *st, cfg.poll_backedges).emit();
  }
  out += "}  // namespace shsm\n";
  if (st->unsupported_relocs != before) {
    *err = fmt("%s: %zu relocations on instruction forms the generator does not rewrite (see #error lines in rso_%s.cpp)",
               an.dol->module_name.c_str(), st->unsupported_relocs - before, an.dol->module_name.c_str());
    write_if_changed(cfg.out_dir + "/rso_" + an.dol->module_name + ".cpp", out);
    return false;
  }
  write_if_changed(cfg.out_dir + "/rso_" + an.dol->module_name + ".cpp", out);
  return true;
}

bool write_module_tables(const std::vector<const Analysis*>& modules, const CodegenConfig& cfg, std::string* err) {
  namespace fs = std::filesystem;
  fs::create_directories(cfg.out_dir);
  (void)err;
  std::string h = "// Generated by shsm_recomp. Do not edit, do not commit.\n#pragma once\n#include \"cpu/guest.h\"\nnamespace shsm {\n";
  std::string d = "// Generated by shsm_recomp. Do not edit, do not commit.\n#include \"cpu/guest.h\"\n#include \"rso_funcs.h\"\nnamespace shsm {\n";
  d += "struct DispatchEntry { uint32_t addr; GuestFn fn; };\n";
  d += fmt("extern const uint32_t g_rso_module_count = %zu;\n", modules.size());
  d += "extern const RsoModuleInfo g_rso_modules[] = {\n";
  size_t nfn = 0;
  for (const Analysis* an : modules) {
    for (auto& [a, f] : an->funcs) {
      h += fmt("void %s(CPU& c);\n", fn_name(a).c_str());
      ++nfn;
    }
    d += fmt("  {\"%s\", {", an->dol->module_name.c_str());
    for (int i = 0; i < 8; ++i) d += fmt("0x%08Xu%s", an->dol->section_nominal[i], i < 7 ? ", " : "");
    d += "}, {";
    for (int i = 0; i < 8; ++i) d += fmt("0x%Xu%s", an->dol->section_size[i], i < 7 ? ", " : "");
    d += "}},\n";
  }
  d += "  {nullptr, {}, {}},\n};\n";
  d += fmt("extern const uint32_t g_rso_dispatch_count = %zu;\n", nfn);
  d += "extern const DispatchEntry g_rso_dispatch[] = {\n";
  std::vector<std::pair<uint32_t, std::string>> entries;
  for (const Analysis* an : modules)
    for (auto& [a, f] : an->funcs) entries.push_back({a, fn_name(a)});
  std::sort(entries.begin(), entries.end());
  for (auto& [a, n] : entries) d += fmt("  {0x%08Xu, &%s},\n", a, n.c_str());
  d += "  {0u, nullptr},\n};\n}  // namespace shsm\n";
  h += "}  // namespace shsm\n";
  write_if_changed(cfg.out_dir + "/rso_funcs.h", h);
  write_if_changed(cfg.out_dir + "/rso_table.cpp", d);
  return true;
}

}  // namespace shsm
