// The instruction-semantics tests link the runtime's dispatcher but have no RSO modules: empty
// tables in place of generated/rso_table.cpp.
#include "cpu/guest.h"

namespace shsm {
struct DispatchEntry {
  uint32_t addr;
  GuestFn fn;
};
extern const uint32_t g_rso_module_count = 0;
extern const RsoModuleInfo g_rso_modules[] = {{nullptr, {}, {}}};
extern const uint32_t g_rso_dispatch_count = 0;
extern const DispatchEntry g_rso_dispatch[] = {{0u, nullptr}};
}  // namespace shsm
