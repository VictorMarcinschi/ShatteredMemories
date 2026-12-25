#include "analysis.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace shsm {
using ppc::Insn;
using ppc::Op;

std::string src_string(uint32_t s) {
  static const char* names[] = {"entry", "extab", "call", "ctor", "tail", "dataptr", "codeptr", "gap", "config"};
  std::string out;
  for (int i = 0; i < 9; ++i)
    if (s & (1u << i)) {
      if (!out.empty()) out += '+';
      out += names[i];
    }
  return out.empty() ? "-" : out;
}

bool AnalysisConfig::load(const std::string& path, std::string* err) {
  std::ifstream in(path);
  if (!in) {
    *err = "cannot open " + path;
    return false;
  }
  std::string line;
  int n = 0;
  while (std::getline(in, line)) {
    ++n;
    auto hash = line.find('#');
    if (hash != std::string::npos) line.resize(hash);
    std::istringstream ss(line);
    std::string kind, a, b, name;
    if (!(ss >> kind)) continue;
    ss >> a;
    auto num = [](const std::string& s) { return uint32_t(std::strtoul(s.c_str(), nullptr, 0)); };
    if (kind == "data") {
      ss >> b >> name;
      data.push_back({num(a), num(b), name});
    } else if (kind == "function") {
      functions.push_back(num(a));
    } else if (kind == "notfunction") {
      not_functions.insert(num(a));
    } else {
      *err = path + ":" + std::to_string(n) + ": unknown entry '" + kind + "'";
      return false;
    }
  }
  return true;
}

bool Analysis::is_code(uint32_t a) const {
  if (a & 3) return false;
  const DolSection* s = dol->section_at(a);
  return s && s->text;
}

uint32_t Analysis::word(uint32_t a) const {
  const DolSection* s = dol->section_at(a);
  return s ? s->word(a) : 0;
}

const Function* Analysis::func_containing(uint32_t a) const {
  auto it = funcs.upper_bound(a);
  if (it == funcs.begin()) return nullptr;
  --it;
  return a < it->second.end ? &it->second : nullptr;
}

namespace {
bool is_bctr(const Insn& in) { return in.op == Op::bcctr && in.rD() == 20 && !in.lk(); }
bool is_terminator(const Insn& in) {
  if (in.op == Op::b && !in.lk()) return true;
  if ((in.op == Op::bclr || in.op == Op::bcctr) && in.rD() == 20 && !in.lk()) return true;
  if (in.op == Op::rfi) return true;
  if (in.op == Op::tw && in.rD() == 31) return true;  // unconditional trap
  return false;
}
uint32_t branch_target(const Insn& in, uint32_t pc) {
  if (in.op == Op::b) return in.aa() ? uint32_t(in.li()) : pc + in.li();
  return in.aa() ? uint32_t(in.bd()) : pc + in.bd();
}
// GPR written by an instruction (only the forms the pattern matchers need), -1 if none tracked.
int gpr_written(const Insn& in) {
  switch (in.op) {
    case Op::addi: case Op::addis: case Op::lwz: case Op::lwzx: case Op::lwzu: case Op::lwzux:
    case Op::add: case Op::mfspr: case Op::lbz: case Op::lhz: case Op::subf: case Op::mulli:
    case Op::addic: case Op::lha: case Op::lbzx: case Op::lhzx: case Op::mullw: case Op::neg:
      return int(in.rD());
    case Op::rlwinm: case Op::ori: case Op::oris: case Op::or_: case Op::and_: case Op::andi_:
    case Op::xori: case Op::slw: case Op::srw: case Op::srawi: case Op::extsb: case Op::extsh:
    case Op::rlwimi: case Op::xor_: case Op::andc: case Op::nor:
      return int(in.rA());  // logical / rotate forms write rA
    default: return -1;
  }
}
// EABI volatile GPRs clobbered by a call: r0, r3-r12.
constexpr uint32_t kVolatileGprs = 0x00001FF9u;
// Mask of GPRs an instruction may write, for the lis tracker. Exact for the integer, load / store
// and move-from forms; instructions that write no GPR (stores without update, compares, branches,
// CR / FPR / paired-single / cache / sync ops) give 0; anything else (Invalid, string ops) is taken
// to clobber every register.
uint32_t gpr_writes(const Insn& in) {
  auto bit = [](uint32_t r) { return 1u << r; };
  switch (in.op) {
    // rD
    case Op::mulli: case Op::subfic: case Op::addic: case Op::addic_: case Op::addi: case Op::addis:
    case Op::lwarx: case Op::lwzx: case Op::mulhwu: case Op::mfcr: case Op::subfc: case Op::addc:
    case Op::subf: case Op::mulhw: case Op::mfmsr: case Op::lbzx: case Op::neg: case Op::subfe:
    case Op::adde: case Op::subfze: case Op::addze: case Op::subfme: case Op::addme: case Op::mullw:
    case Op::add: case Op::lhzx: case Op::mfspr: case Op::lhax: case Op::mftb: case Op::divwu:
    case Op::divw: case Op::mfsr: case Op::mfsrin: case Op::lwbrx: case Op::lhbrx: case Op::eciwx:
    case Op::lwz: case Op::lbz: case Op::lhz: case Op::lha:
      return bit(in.rD());
    // rD and rA (update-form loads)
    case Op::lwzux: case Op::lbzux: case Op::lhzux: case Op::lhaux: case Op::lwzu: case Op::lbzu:
    case Op::lhzu: case Op::lhau:
      return bit(in.rD()) | bit(in.rA());
    // rA (logical / rotate / shift / extend forms, update-form stores and FP / PS loads)
    case Op::rlwimi: case Op::rlwinm: case Op::rlwnm: case Op::ori: case Op::oris: case Op::xori:
    case Op::xoris: case Op::andi_: case Op::andis_: case Op::slw: case Op::cntlzw: case Op::and_:
    case Op::andc: case Op::nor: case Op::eqv: case Op::xor_: case Op::orc: case Op::or_: case Op::nand:
    case Op::srw: case Op::sraw: case Op::srawi: case Op::extsh: case Op::extsb:
    case Op::stwux: case Op::stbux: case Op::sthux: case Op::stwu: case Op::stbu: case Op::sthu:
    case Op::lfsux: case Op::lfdux: case Op::stfsux: case Op::stfdux: case Op::lfsu: case Op::lfdu:
    case Op::stfsu: case Op::stfdu: case Op::psq_lu: case Op::psq_stu: case Op::psq_lux: case Op::psq_stux:
      return bit(in.rA());
    case Op::lmw:
      return ~0u << in.rD();  // rD..r31
    // no GPR written
    case Op::twi: case Op::cmpli: case Op::cmpi: case Op::bc: case Op::b: case Op::mcrf: case Op::bclr:
    case Op::crnor: case Op::rfi: case Op::crandc: case Op::isync: case Op::crxor: case Op::crnand:
    case Op::crand: case Op::creqv: case Op::crorc: case Op::cror: case Op::bcctr: case Op::cmp: case Op::tw:
    case Op::dcbst: case Op::cmpl: case Op::dcbf: case Op::mtcrf: case Op::mtmsr: case Op::stwcx_:
    case Op::stwx: case Op::mtsr: case Op::stbx: case Op::dcbtst: case Op::dcbt: case Op::tlbie:
    case Op::ecowx: case Op::sthx: case Op::mtspr: case Op::dcbi: case Op::mcrxr: case Op::mtsrin:
    case Op::tlbsync: case Op::sync: case Op::stwbrx: case Op::stfsx: case Op::stfdx: case Op::lfsx:
    case Op::lfdx: case Op::eieio: case Op::sthbrx: case Op::icbi: case Op::stfiwx: case Op::dcbz:
    case Op::dcbz_l: case Op::stw: case Op::stb: case Op::sth: case Op::stmw: case Op::lfs: case Op::lfd:
    case Op::stfs: case Op::stfd: case Op::psq_l: case Op::psq_st: case Op::psq_lx: case Op::psq_stx:
    case Op::fdivs: case Op::fsubs: case Op::fadds: case Op::fres: case Op::fmuls: case Op::fmsubs:
    case Op::fmadds: case Op::fnmsubs: case Op::fnmadds: case Op::fcmpu: case Op::frsp: case Op::fctiw:
    case Op::fctiwz: case Op::fcmpo: case Op::mtfsb1: case Op::fneg: case Op::mcrfs: case Op::mtfsb0:
    case Op::fmr: case Op::mtfsfi: case Op::fnabs: case Op::fabs: case Op::mffs: case Op::mtfsf:
    case Op::fdiv: case Op::fsub: case Op::fadd: case Op::fsel: case Op::fmul: case Op::frsqrte:
    case Op::fmsub: case Op::fmadd: case Op::fnmsub: case Op::fnmadd: case Op::ps_cmpu0: case Op::ps_cmpo0:
    case Op::ps_neg: case Op::ps_cmpu1: case Op::ps_mr: case Op::ps_cmpo1: case Op::ps_nabs: case Op::ps_abs:
    case Op::ps_merge00: case Op::ps_merge01: case Op::ps_merge10: case Op::ps_merge11: case Op::ps_sum0:
    case Op::ps_sum1: case Op::ps_muls0: case Op::ps_muls1: case Op::ps_madds0: case Op::ps_madds1:
    case Op::ps_div: case Op::ps_sub: case Op::ps_add: case Op::ps_sel: case Op::ps_res: case Op::ps_mul:
    case Op::ps_rsqrte: case Op::ps_msub: case Op::ps_madd: case Op::ps_nmsub: case Op::ps_nmadd:
      return 0;
    // sc (the caller's view is a call), lswi / lswx / stswi / stswx, Invalid: everything.
    default:
      return ~0u;
  }
}
// Stack-frame prologues: stwu r1,-N(r1), or the aligned-stack form rlwinm r11,r1,0,27|28,31.
bool is_prologue(const Insn& in) {
  if (in.op == Op::stwu && in.rD() == 1 && in.rA() == 1 && in.simm() < 0) return true;
  if (in.op == Op::rlwinm && in.rA() == 11 && in.rD() == 1 && in.rB() == 0 && in.me() == 31 &&
      (in.rC() == 27 || in.rC() == 28))
    return true;
  return false;
}

class Discover {
 public:
  Discover(const Dol& dol, const AnalysisConfig& cfg) : cfg_(cfg) { a_.dol = &dol; }

  Analysis run() {
    const Dol& dol = *a_.dol;
    for (auto& d : cfg_.data) a_.data_bytes += d.end - d.start;
    add(dol.entry, kSrcEntry);
    for (uint32_t s : cfg_.functions) add(s, kSrcConfig);
    read_extab();
    // .ctors / .dtors: CodeWarrior places them right after .text (for example data2 0x8052E360 /
    // data3 0x8052E680). Both zero-terminated.
    {
      uint32_t text_end = 0;
      for (auto& s : dol.sections)
        if (s.text) text_end = std::max(text_end, s.addr + s.size);
      for (size_t i = 0; i < dol.sections.size(); ++i) {
        const auto& s = dol.sections[i];
        if (s.text || s.addr != text_end) continue;
        read_ctor_table(s.addr);
        if (i + 1 < dol.sections.size() && !dol.sections[i + 1].text) read_ctor_table(dol.sections[i + 1].addr);
        break;
      }
    }
    scan_calls();
    find_jump_tables();
    // Phase A: strong seeds only, to a fixed point; records every reachable instruction.
    fixpoint();
    // Phase B: pointer seeds, rejected when they land on code another function already reaches
    // (coincidental data values, addresses of patch slots inside code templates).
    weak_phase_ = true;
    scan_data_pointers();
    scan_code_pointers();
    fixpoint();
    check_bodies();
    return std::move(a_);
  }

 private:
  const AnalysisConfig& cfg_;
  Analysis a_;
  std::map<uint32_t, uint32_t> starts_;      // start -> src flags
  std::map<uint32_t, uint32_t> extab_size_;  // start -> size
  std::set<uint32_t> table_words_;           // addresses of jump-table entries (not data pointers)
  std::map<uint32_t, const JumpTable*> table_at_bctr_;
  std::set<uint32_t> reachable_;  // instructions reached by some function's flow (last pass)
  bool weak_phase_ = false;

  void fixpoint() {
    for (int pass = 0; pass < 64; ++pass) {
      build_extents();
      size_t before = starts_.size();
      flow_all();
      if (starts_.size() == before) break;
    }
    build_extents();
  }

  bool code_ok(uint32_t s) const { return a_.valid_code(s) && !cfg_.is_data(s); }
  void add(uint32_t s, uint32_t src) {
    if (!code_ok(s)) return;
    // Config rejections hold for every inferred source; only calls and config itself override.
    if (cfg_.not_functions.count(s) && !(src & (kSrcConfig | kSrcCall))) return;
    starts_[s] |= src;
  }
  // Weak seeds (pointers) must look like a function start: after a terminator or padding, or
  // a frame prologue themselves. Jump-table labels and config rejections are never starts.
  void add_weak(uint32_t s, uint32_t src) {
    if (!code_ok(s) || a_.labels.count(s) || cfg_.not_functions.count(s) || inside_extab_function(s)) return;
    if (starts_.count(s)) {
      starts_[s] |= src;
      return;
    }
    if (reachable_.count(s)) {
      a_.rejected_weak.push_back(s);
      return;
    }
    Insn prev = a_.insn(s - 4);
    bool after_end = !a_.is_code(s - 4) || a_.word(s - 4) == 0 || is_terminator(prev) || cfg_.is_data(s - 4);
    if (after_end || is_prologue(a_.insn(s))) {
      starts_[s] |= src;
    } else {
      a_.rejected_weak.push_back(s);
    }
  }

  uint32_t rd(uint32_t a) const { return a_.word(a); }
  bool in_data(uint32_t a) const {
    const DolSection* s = a_.dol->section_at(a);
    return s && !s->text;
  }

  void read_extab() {
    // extabindex (DOL data1): entries {function, size, extab entry}, then _eti_init_info
    // {eti start, eti end, code start, code size}.
    const DolSection* idx = nullptr;
    for (auto& s : a_.dol->sections)
      if (s.index == 8) idx = &s;
    if (!idx) return;
    for (uint32_t p = idx->addr; p + 12 <= idx->addr + idx->size; p += 12) {
      uint32_t fn = idx->word(p), size = idx->word(p + 4), ex = idx->word(p + 8);
      if (fn == idx->addr) {
        a_.eti_code_start = ex;
        if (p + 16 <= idx->addr + idx->size) a_.eti_code_size = idx->word(p + 12);
        break;
      }
      if (!a_.is_code(fn) || size == 0 || !in_data(ex)) break;
      add(fn, kSrcExtab);
      extab_size_[fn] = size;
    }
  }

  void read_ctor_table(uint32_t at) {
    const DolSection* s = a_.dol->section_at(at);
    if (!s || s->text) return;
    for (uint32_t p = at; p < s->addr + s->size; p += 4) {
      uint32_t v = s->word(p);
      if (!v) break;
      add(v, kSrcCtor);
    }
  }

  template <class F>
  void for_each_code(F f) {
    for (auto& s : a_.dol->sections) {
      if (!s.text) continue;
      for (uint32_t pc = s.addr; pc < s.addr + s.size; pc += 4)
        if (!cfg_.is_data(pc)) f(pc, ppc::decode(s.word(pc)), s);
    }
  }

  void scan_calls() {
    for_each_code([&](uint32_t pc, const Insn& in, const DolSection&) {
      if ((in.op == Op::b || in.op == Op::bc) && in.lk()) add(branch_target(in, pc), kSrcCall);
    });
  }

  // CodeWarrior switch: cmplwi crN,rIdx,K ; bgt default ; lis rH,tbl@ha ; rlwinm rI,rIdx,2,0,29 ;
  // addi rT,rH,tbl@l ; lwzx rZ,rT,rI ; mtctr rZ ; bctr   (order varies with scheduling)
  void find_jump_tables() {
    for_each_code([&](uint32_t pc, const Insn& in, const DolSection&) {
      if (!is_bctr(in)) return;
      JumpTable jt;
      if (match_table(pc, &jt)) {
        for (uint32_t i = 0; i < jt.count; ++i) {
          uint32_t t = rd(jt.table + 4 * i);
          jt.targets.push_back(t);
          a_.labels.insert(t);
          table_words_.insert(jt.table + 4 * i);
        }
        a_.tables.push_back(std::move(jt));
      } else {
        a_.unresolved_bctr.push_back(pc);
      }
    });
    for (auto& t : a_.tables) table_at_bctr_[t.bctr] = &t;
  }

  bool find_def(uint32_t pc, int reg, int limit, uint32_t* at, Insn* out) const {
    for (int k = 1; k <= limit; ++k) {
      uint32_t p = pc - 4 * k;
      if (!a_.is_code(p)) return false;
      Insn in = a_.insn(p);
      if (is_terminator(in)) return false;
      if (gpr_written(in) == reg) {
        *at = p;
        *out = in;
        return true;
      }
    }
    return false;
  }

  // A table base kept in a callee-saved register is often loaded once near the function start
  // (lis hoisted out of the switch). Search back to the closest frame prologue for "lis reg,hi";
  // any other write to reg in between rejects the match (the table entries are validated after).
  bool find_hoisted_lis(uint32_t from, int reg, Insn* out) const {
    for (int k = 1; k <= 4096; ++k) {
      uint32_t p = from - 4 * k;
      if (!a_.is_code(p) || cfg_.is_data(p)) return false;
      Insn in = a_.insn(p);
      if (in.op == Op::addis && in.rA() == 0 && int(in.rD()) == reg) {
        *out = in;
        return true;
      }
      if (gpr_written(in) == reg) return false;
      if (is_prologue(in)) return false;
    }
    return false;
  }

  bool match_table(uint32_t bctr, JumpTable* jt) {
    int rz = -1;
    uint32_t p = bctr;
    for (int k = 1; k <= 8; ++k) {
      Insn in = a_.insn(bctr - 4 * k);
      if (in.op == Op::mtspr && in.spr() == 9) {
        rz = int(in.rD());
        p = bctr - 4 * k;
        break;
      }
      if (is_terminator(in)) return false;
    }
    if (rz < 0) return false;
    uint32_t at;
    Insn ld;
    if (!find_def(p, rz, 16, &at, &ld) || ld.op != Op::lwzx) return false;
    for (int side = 0; side < 2; ++side) {
      int base = int(side == 0 ? ld.rA() : ld.rB());
      int index = int(side == 0 ? ld.rB() : ld.rA());
      uint32_t at2;
      Insn lo;
      if (!find_def(at, base, 24, &at2, &lo)) continue;
      if (lo.op != Op::addi || lo.rA() == 0) continue;
      uint32_t at3;
      Insn hi;
      bool found_hi = find_def(at2, int(lo.rA()), 24, &at3, &hi) && hi.op == Op::addis && hi.rA() == 0;
      if (!found_hi) found_hi = find_hoisted_lis(at2, int(lo.rA()), &hi);
      if (!found_hi) continue;
      uint32_t table = (hi.uimm() << 16) + uint32_t(lo.simm());
      if (!in_data(table) || (table & 3)) continue;
      jt->bctr = bctr;
      jt->table = table;
      uint32_t at4;
      Insn sl;
      if (find_def(at, index, 32, &at4, &sl) && sl.op == Op::rlwinm && sl.rB() == 2 && sl.rC() == 0 &&
          sl.me() == 29) {
        int ridx = int(sl.rD());
        for (int k = 1; k <= 40; ++k) {
          uint32_t q = at4 - 4 * k;
          if (!a_.is_code(q)) break;
          Insn c = a_.insn(q);
          if (c.op == Op::cmpli && int(c.rA()) == ridx) {
            jt->count = c.uimm() + 1;
            jt->bounded = true;
            break;
          }
          if (is_terminator(c) || gpr_written(c) == ridx) break;
        }
      }
      if (!jt->bounded) {
        uint32_t n = 0;
        while (n < 1024) {
          uint32_t t = rd(table + 4 * n);
          if (!in_data(table + 4 * n) || !code_ok(t) || t + 0x20000 < bctr || t > bctr + 0x20000) break;
          ++n;
        }
        jt->count = n;
      }
      for (uint32_t i = 0; i < jt->count; ++i) {  // every entry must be code near the bctr
        uint32_t t = rd(table + 4 * i);
        if (!in_data(table + 4 * i) || !code_ok(t) || t + 0x20000 < bctr || t > bctr + 0x20000) return false;
      }
      return jt->count > 0;
    }
    return false;
  }

  void scan_data_pointers() {
    for (auto& s : a_.dol->sections) {
      if (s.text) continue;
      for (uint32_t p = s.addr; p + 4 <= s.addr + s.size; p += 4) {
        if (table_words_.count(p)) continue;
        add_weak(s.word(p), kSrcDataPtr);
      }
    }
  }

  // Code pointers built in code: `lis rH,hi` ... `addi rD,rH,lo` / `ori rD,rH,lo` / `addic rD,rH,lo`.
  // CodeWarrior hoists the lis out of loops and conditionals (for example lis r28,0x802E at 0x802E0AF8,
  // addi r4,r28,0x688 sixteen instructions and one conditional branch later, then bctrl), so the
  // pair is not found by a fixed window. Every function is walked as a control-flow graph within
  // its Phase A extent: the lis value of each register flows along fall-through and branch edges
  // (jump-table edges included), merges at joins (a register stays tracked only when every
  // predecessor agrees), and is dropped by any other write to the register (conservatively: any
  // instruction not known to leave GPRs alone), by a call for the EABI volatile set r0, r3-r12, and
  // at the function's end. Candidates go through the same weak-start rules as data pointers
  // (add_weak: text, not reached by another function's flow, after a terminator / padding or a
  // prologue). A tracked register used as the base of a D-form load / store is a data address
  // (lis + d(rX)); it is never a start and is only recorded when it lands in a text section.
  struct HiState {
    uint32_t hi[32];
  };
  static constexpr uint32_t kNoHi = 0xFFFFFFFFu;  // never a lis result (low half is zero)

  void scan_code_pointers() {
    for (auto& [st, f] : a_.funcs) track_lis(f);
  }

  void track_lis(const Function& f) {
    const uint32_t start = f.start, end = f.end;
    std::set<uint32_t> leaders{start};
    for (uint32_t pc = start; pc < end; pc += 4) {
      if (cfg_.is_data(pc)) continue;
      Insn in = a_.insn(pc);
      if ((in.op == Op::b || in.op == Op::bc) && !in.lk()) {
        uint32_t t = branch_target(in, pc);
        if (t >= start && t < end) leaders.insert(t);
        leaders.insert(pc + 4);
      } else if (is_terminator(in)) {
        leaders.insert(pc + 4);
        auto jt = table_at_bctr_.find(pc);
        if (jt != table_at_bctr_.end())
          for (uint32_t t : jt->second->targets)
            if (t >= start && t < end) leaders.insert(t);
      }
    }
    std::map<uint32_t, HiState> in_state;
    std::vector<uint32_t> work;
    auto merge = [&](uint32_t t, const HiState& s) {
      auto it = in_state.find(t);
      if (it == in_state.end()) {
        in_state[t] = s;
        work.push_back(t);
        return;
      }
      bool changed = false;
      for (int r = 0; r < 32; ++r)
        if (it->second.hi[r] != kNoHi && it->second.hi[r] != s.hi[r]) {
          it->second.hi[r] = kNoHi;
          changed = true;
        }
      if (changed) work.push_back(t);
    };
    HiState none;
    for (auto& h : none.hi) h = kNoHi;
    merge(start, none);
    while (!work.empty()) {
      uint32_t pc = work.back();
      work.pop_back();
      HiState s = in_state[pc];
      for (;;) {
        if (pc >= end || cfg_.is_data(pc)) break;
        Insn in = a_.insn(pc);
        if (in.op == Op::Invalid) break;
        step_lis(pc, in, &s);
        if ((in.op == Op::b || in.op == Op::bc) && !in.lk()) {
          uint32_t t = branch_target(in, pc);
          // Same edge rules as flow_one: a branch to another start, or a `b` into a prologue, is a
          // tail call; branches leaving the extent are tail calls.
          bool internal = t >= start && t < end && !(starts_.count(t) && t != start) &&
                          !(in.op == Op::b && t != start && is_prologue(a_.insn(t)));
          if (internal) merge(t, s);
          if (in.op == Op::b) break;
        } else if (is_bctr(in)) {
          auto jt = table_at_bctr_.find(pc);
          if (jt != table_at_bctr_.end())
            for (uint32_t t : jt->second->targets)
              if (t >= start && t < end) merge(t, s);
          break;
        } else if (is_terminator(in)) {
          break;
        }
        pc += 4;
        if (leaders.count(pc)) {
          merge(pc, s);
          break;
        }
      }
    }
  }

  // One instruction: emit candidates from tracked registers, then apply its writes to the state.
  void step_lis(uint32_t pc, const Insn& in, HiState* s) {
    if (in.op == Op::addis && in.rA() == 0) {  // lis
      s->hi[in.rD()] = in.uimm() << 16;
      return;
    }
    uint32_t base = kNoHi;
    switch (in.op) {
      case Op::addi: case Op::addic: case Op::addic_:
        if (in.rA() != 0 && s->hi[in.rA()] != kNoHi) code_candidate(pc, s->hi[in.rA()] + uint32_t(in.simm()));
        break;
      case Op::ori:
        if (s->hi[in.rD()] != kNoHi) code_candidate(pc, s->hi[in.rD()] | in.uimm());
        break;
      case Op::lwz: case Op::lwzu: case Op::lbz: case Op::lbzu: case Op::lhz: case Op::lhzu: case Op::lha:
      case Op::lhau: case Op::lmw: case Op::lfs: case Op::lfsu: case Op::lfd: case Op::lfdu:
      case Op::stw: case Op::stwu: case Op::stb: case Op::stbu: case Op::sth: case Op::sthu: case Op::stmw:
      case Op::stfs: case Op::stfsu: case Op::stfd: case Op::stfdu:
        if (in.rA() != 0 && s->hi[in.rA()] != kNoHi) base = s->hi[in.rA()] + uint32_t(in.simm());
        break;
      case Op::psq_l: case Op::psq_lu: case Op::psq_st: case Op::psq_stu:
        if (in.rA() != 0 && s->hi[in.rA()] != kNoHi) base = s->hi[in.rA()] + uint32_t(in.ps_d());
        break;
      default: break;
    }
    if (base != kNoHi && a_.is_code(base) && !cfg_.is_data(base)) a_.text_data_refs.push_back({pc, base});
    uint32_t w = gpr_writes(in);
    if (in.lk() && (in.op == Op::b || in.op == Op::bc || in.op == Op::bclr || in.op == Op::bcctr)) w |= kVolatileGprs;
    if (in.op == Op::sc) w |= kVolatileGprs;
    for (int r = 0; r < 32 && w; ++r, w >>= 1)
      if (w & 1) s->hi[r] = kNoHi;
  }

  void code_candidate(uint32_t pc, uint32_t v) {
    if (!a_.is_code(v)) return;
    // Statistics: a lis farther back than the old adjacent window (12 instructions, same block).
    bool adjacent = false;
    for (int k = 1; k <= 12 && !adjacent; ++k) {
      uint32_t q = pc - 4 * k;
      if (!a_.is_code(q)) break;
      Insn h = a_.insn(q);
      if (h.op == Op::addis && h.rA() == 0 && (h.uimm() << 16) == (v & 0xFFFF0000u)) adjacent = true;
      if (is_terminator(h)) break;
    }
    if (!adjacent) ++a_.hoisted_codeptr;
    add_weak(v, kSrcCodePtr);
  }

  bool inside_extab_function(uint32_t v) const {
    auto it = extab_size_.upper_bound(v);
    if (it == extab_size_.begin()) return false;
    --it;
    return v > it->first && v < it->first + it->second;
  }

  void build_extents() {
    a_.funcs.clear();
    for (auto it = starts_.begin(); it != starts_.end(); ++it) {
      Function f;
      f.start = it->first;
      f.src = it->second;
      const DolSection* s = a_.dol->section_at(f.start);
      auto next = std::next(it);
      uint32_t lim = s->addr + s->size;
      for (auto& d : cfg_.data)  // a data range ends the function
        if (d.start > f.start && d.start < lim) lim = d.start;
      f.end = (next != starts_.end() && next->first < lim) ? next->first : lim;
      auto ex = extab_size_.find(f.start);
      if (ex != extab_size_.end()) f.extab_size = ex->second;
      uint32_t be = f.end;
      while (be > f.start && rd(be - 4) == 0) be -= 4;
      f.body_end = be;
      a_.funcs[f.start] = f;
    }
  }

  // Control flow inside each function's extent. Branches leaving the extent are tail calls;
  // b into a frame prologue is a tail call even inside the extent; code after the last
  // reachable instruction (past padding) is another function.
  // A real function start follows a terminator or padding (CodeWarrior lays functions out back
  // to back), or is a frame prologue itself.
  bool looks_like_start(uint32_t s) const {
    if (!a_.is_code(s - 4) || a_.word(s - 4) == 0 || cfg_.is_data(s - 4)) return true;
    return is_terminator(a_.insn(s - 4)) || is_prologue(a_.insn(s));
  }

  void flow_all() {
    std::vector<uint32_t> new_tail;
    std::set<uint32_t> new_gap;
    reachable_.clear();
    a_.gap_after_bctr.clear();
    for (auto& [st, f] : a_.funcs) {
      // Follow flow from the start; code after the last reachable instruction is the next
      // function, followed at once within the same extent (runs of pointer-only functions).
      uint32_t cur = f.start;
      while (cur < f.end) {
        uint32_t max_pc = flow_one(cur, f.end, &new_tail);
        uint32_t p = max_pc + 4;
        while (p < f.end && rd(p) == 0) p += 4;
        if (p >= f.end) break;
        // CodeWarrior emits a dead "blr" after a function's final tail branch (b / bctr). An
        // unreferenced lone blr right after such a terminator belongs to that function. After a blr
        // (or any other return) a lone blr is an empty function of its own (dtk splits it there too).
        Insn last_insn = a_.insn(max_pc);
        bool tail_branch = (last_insn.op == Op::b && !last_insn.lk()) || is_bctr(last_insn);
        if (p == max_pc + 4 && tail_branch && a_.word(p) == 0x4E800020 && !starts_.count(p)) {
          // Not marked reachable: a vtable pointer to it (empty virtual method) still makes it a
          // function in the pointer phase.
          p += 4;
          while (p < f.end && rd(p) == 0) p += 4;
          if (p >= f.end) break;
        }
        if (!starts_.count(p)) {
          new_gap.insert(p);
          Insn last = a_.insn(max_pc);
          if (is_bctr(last) && !table_at_bctr_.count(max_pc)) a_.gap_after_bctr.push_back(p);
        }
        cur = p;
      }
    }
    for (uint32_t t : new_tail) {
      if (looks_like_start(t)) add(t, kSrcTail);
      else a_.rejected_tail.insert(t);
    }
    for (uint32_t g : new_gap) add(g, kSrcGap);
  }

  // Flow from `start` inside [start, end); returns the highest reached instruction address.
  uint32_t flow_one(uint32_t start, uint32_t end, std::vector<uint32_t>* new_tail) {
    std::vector<uint32_t> work{start};
    std::set<uint32_t> seen;
    uint32_t max_pc = start;
    while (!work.empty()) {
      uint32_t pc = work.back();
      work.pop_back();
      while (pc >= start && pc < end && seen.insert(pc).second) {
        max_pc = std::max(max_pc, pc);
        reachable_.insert(pc);
        Insn in = a_.insn(pc);
        if (in.op == Op::Invalid) break;
        if ((in.op == Op::b || in.op == Op::bc) && !in.lk()) {
          uint32_t t = branch_target(in, pc);
          if (t < start || t >= end) {
            if (in.op == Op::b && !starts_.count(t)) new_tail->push_back(t);
          } else if (in.op == Op::b && t != start && is_prologue(a_.insn(t)) && !starts_.count(t)) {
            new_tail->push_back(t);
          } else if (starts_.count(t) && t != start) {
            // branch to another known start inside this extent: a tail call, not internal flow
          } else {
            work.push_back(t);
          }
          if (in.op == Op::b) break;
        } else if (is_bctr(in)) {
          auto jt = table_at_bctr_.find(pc);
          if (jt != table_at_bctr_.end())
            for (uint32_t t : jt->second->targets) work.push_back(t);
          break;
        } else if (is_terminator(in)) {
          break;
        }
        pc += 4;
      }
    }
    return max_pc;
  }

  void check_bodies() {
    for (auto& [st, f] : a_.funcs) {
      bool bad = false;
      for (uint32_t pc = f.start; pc < f.body_end; pc += 4) {
        Insn in = a_.insn(pc);
        if (in.op == Op::Invalid && !bad) {
          a_.invalid_in_body.push_back(pc);
          bad = true;
        }
        if ((in.op == Op::bc || in.op == Op::b) && !in.lk()) {
          uint32_t t = branch_target(in, pc);
          if (t < f.start || t >= f.end) {
            const Function* g = a_.func_containing(t);
            // A module's branch to an address outside its own sections is a tail call into the
            // DOL (resolved by the .sel); the code generator emits it by name.
            bool external = a_.dol->is_module() && a_.dol->section_at(t) == nullptr;
            if ((!g || g->start != t) && !external) a_.branch_into_body.push_back(pc);
          }
        }
      }
      if (f.body_end > f.start && !is_terminator(a_.insn(f.body_end - 4))) a_.fallthrough.push_back(f.start);
    }
  }
};
}  // namespace

Analysis analyze(const Dol& dol, const AnalysisConfig& cfg) { return Discover(dol, cfg).run(); }

}  // namespace shsm
