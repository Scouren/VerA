#include "osdi_iterate.h"

#include <dlfcn.h>

#include <array>
#include <cstdint>
#include <vector>

#include "../../runtime/osdi_0_4.h"

bool vams::bench::osdiIterates(const std::string& library, int count,
                               const std::function<void(const char*, const std::function<void()>&)>& section,
                               std::string& error) {
  void* lib = dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!lib) return error = dlerror(), false;
  const auto* d = static_cast<const OsdiDescriptor*>(dlsym(lib, "OSDI_DESCRIPTORS"));
  const size_t n = d->num_nodes;
  // what a simulator publishes at every call
  std::array<char*, 5> names{const_cast<char*>("gmin"), const_cast<char*>("tnom"), const_cast<char*>("reltol"),
                             const_cast<char*>("iteration"), nullptr};
  std::array<double, 4> values{1e-12, 27.0, 1e-3, 1.0};
  char* none = nullptr;
  OsdiSimParas paras{names.data(), values.data(), &none, &none};
  OsdiInitInfo init{};
  std::vector<double> model(d->model_size / 8 + 2), inst(d->instance_size / 8 + 2), x(n + 1), rhs(n + 1),
      matrix((n + 1) * (n + 1)), charges((n + 1) * (n + 1)), prev(d->num_states + 1), next(d->num_states + 1);
  auto at = [&](size_t offset) {
    return reinterpret_cast<char*>(inst.data()) + offset;
  };
  d->setup_model(nullptr, model.data(), &paras, &init);
  if (!init.flags) d->setup_instance(nullptr, inst.data(), model.data(), 300.15, d->num_terminals, &paras, &init);
  if (init.flags) return error = "the device's set-up failed", false;
  auto* map = reinterpret_cast<uint32_t*>(at(d->node_mapping_offset));
  for (uint32_t k = 0; k < n; ++k) map[k] = k + 1, x[k + 1] = 0.9 * (k % 4) / 4.0 - 0.2;
  for (uint32_t k = 0; k < d->num_jacobian_entries; ++k) {
    const OsdiJacobianEntry& e = d->jacobian_entries[k];
    const size_t slot = size_t(e.nodes.node_1 + 1) * (n + 1) + e.nodes.node_2 + 1;
    reinterpret_cast<double**>(at(d->jacobian_ptr_resist_offset))[k] = &matrix[slot];
    if (e.react_ptr_off != OSDI_NO_OFFSET) *reinterpret_cast<double**>(at(e.react_ptr_off)) = &charges[slot];
  }
  for (uint32_t k = 0; k < d->num_states; ++k) reinterpret_cast<uint32_t*>(at(d->state_idx_off))[k] = k;
  OsdiSimInfo info{};
  info.paras = paras, info.prev_solve = x.data(), info.prev_state = prev.data(), info.next_state = next.data();
  auto iterate = [&](bool tran, int k) {
    const uint32_t resist = CALC_RESIST_RESIDUAL | CALC_RESIST_JACOBIAN | CALC_RESIST_LIM_RHS;
    info.flags = ENABLE_LIM | resist |
                 (tran ? ANALYSIS_TRAN | CALC_REACT_RESIDUAL | CALC_REACT_JACOBIAN | CALC_REACT_LIM_RHS
                       : ANALYSIS_DC | ANALYSIS_STATIC);
    info.abstime = tran ? 1e-9 * (1 + k / 4) : 0.0;
    values[3] = 1 + k % 4;
    d->eval(nullptr, inst.data(), model.data(), &info);
    d->load_residual_resist(inst.data(), model.data(), rhs.data());
    if (tran) {
      d->load_residual_react(inst.data(), model.data(), rhs.data());
      d->load_jacobian_tran(inst.data(), model.data(), 1e9);
      d->load_spice_rhs_tran(inst.data(), model.data(), rhs.data(), x.data(), 1e9);
    } else {
      d->load_jacobian_resist(inst.data(), model.data());
      d->load_spice_rhs_dc(inst.data(), model.data(), rhs.data(), x.data());
    }
  };
  for (bool tran : {false, true}) {
    iterate(tran, 0);  // the first one is another
    section(tran ? "tran" : "dc", [&] {
      for (int k = 1; k <= count; ++k) iterate(tran, k);
    });
  }
  return true;  // (the library stays loaded)
}
