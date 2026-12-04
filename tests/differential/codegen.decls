# The contract declarations codegen's Zig backend and the old device backend
# (src/codegen/device) disagree on, across the corpus (`zig build
# diff-codegen`, tests/differential/codegen.zig `Decls`). One line per name:
# `<name> old-only|new-only|value <card or ruling>`; `value` is a name both
# sides declare with different values. A difference no line names is its
# fixture's disagreement; a line no fixture shows fails an unfiltered run.
checkRange old-only P13b: behaviour, an out-of-range card is accepted (bench.zig shapeCheck, osdi_dyn/setup.zig)
u_abstol old-only P13b: behaviour, the nature's abstol is lost (bench/solve.zig)
u_kinds old-only P13b: behaviour, the unknowns' kinds a host reads
q_lte old-only P13b: behaviour, a host's LTE step control
acceptQ old-only P13b: behaviour, the accepted charge a host reads
sim_reads old-only P13c: performance fact (contract default: the all-read superset)
limit_sim_reads old-only P13c: performance fact
field_use old-only P13c: performance fact (#134's field_use_check passes vacuously)
lane_masks old-only P13c: performance fact
jac_rows old-only P13c: performance fact
q_rows old-only P13c: performance fact
jac_const old-only P13c: performance fact
constant old-only P13c: performance fact
q_pattern old-only P13c: performance fact
batch_ok old-only P13c: performance fact
batch_inst old-only P13c: performance fact
batch_lead old-only P13c: performance fact
Setup old-only P13c: setup hoisting (switch.md Q4)
setup old-only P13c: setup hoisting (switch.md Q4)
setup_simparams old-only P13c: setup hoisting (switch.md Q4)
osdi_entries new-only ruling: P3 host tables, additive
osdi_param_fields new-only ruling: P3 host tables, additive
osdi_param_kinds new-only ruling: P3 host tables, additive
osdi_param_names new-only ruling: P3 host tables, additive
osdi_param_name_at new-only ruling: P3 host tables, additive
osdi_param_flags new-only ruling: P3 host tables, additive
q new-only P13b: declared only with a charge site (switch.md Q6)
evalQ new-only P13b: declared only with a charge site (switch.md Q6)
n_q new-only P13b: declared only with a charge site (switch.md Q6)
q_stamps new-only P13b: declared only with a charge site (switch.md Q6)
q_site_pattern new-only P13b: declared only with a charge site (switch.md Q6)
acStim new-only P13b: read one such fixture's old device and say why it declares none
ac_gens new-only P13b: read one such fixture's old device and say why it declares none
noise_tables new-only P13b: read one such fixture's old device and say why it declares none
