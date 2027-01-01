// Prints the descriptor of a model: what a host knows before it evaluates anything.
#include "device.h"

static const char* when(uint32_t time) {
  return (const char* const[]){"const", "card", "temperature", "bias"}[time];
}

int main(int argc, char** argv) {
  if (argc != 3) stop("usage", "describe LIBRARY SYMBOL");
  const vams_model* m = load(argv[1], argv[2]).m;
  printf("%s: %s\n", m->name, m->version);
  printf("unknowns (the first %u are ports)\n", m->num_terminals);
  for (uint32_t i = 0; i < m->num_nodes; ++i) {
    const uint8_t f = m->node_flags[i];
    printf("  %-8s %s, abstol %g\n", m->node_names[i],
           f & VAMS_NODE_FLOW ? "flow" : f & VAMS_NODE_IMPLICIT ? "derivative" : "potential", m->node_abstol[i]);
  }
  printf("parameters\n");
  for (uint32_t i = 0; i < m->num_params; ++i) {
    const vams_param_info* p = &m->param_info[i];
    printf("  %-8s %g", m->param_names[i], m->param_defaults[i]);
    if (p->flags & VAMS_PARAM_RANGE)
      printf(" from %c%g:%g%c", p->flags & VAMS_PARAM_LO_INCLUSIVE ? '[' : '(', p->lo, p->hi,
             p->flags & VAMS_PARAM_HI_INCLUSIVE ? ']' : ')');
    printf("\n");
  }
  printf("Jacobian\n");
  for (uint32_t k = 0; k < m->num_jac_entries; ++k) {
    const vams_jacobian_entry* e = &m->jac_entries[k];
    printf("  (%s, %s)", m->node_names[e->row], m->node_names[e->col]);
    if (e->flags & VAMS_JAC_RESIST) printf(" G by %s", when(VAMS_JAC_RESIST_TIME(e->flags)));
    if (e->flags & VAMS_JAC_REACT) printf(" C by %s", when(VAMS_JAC_REACT_TIME(e->flags)));
    printf("\n");
  }
  printf("charges %u, limits %u, collapsible %u, noise %u, ac sources %u, state cells %u, output variables %u\n",
         m->num_charge_sites, m->num_limits, m->num_collapsible, m->num_noise, m->num_ac, m->num_state, m->num_opvars);
  return 0;
}
