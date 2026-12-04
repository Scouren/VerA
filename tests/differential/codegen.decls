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
derive old-only P13b: behaviour, the SPICE primitives' model derivation a host calls (128 fixtures, spice/)
derive new-only P13b: read and rule: the new side derives on ranged parameters where the old does not (7)
checkShape old-only P13b: behaviour, a card that moves a shape parameter is accepted
checkCard old-only P13b: behaviour, a card the old device refuses is accepted
delays old-only P13b: behaviour, the absdelay delays a host bounds its step by
setupInstance old-only P13c: per-instance setup hoisting (switch.md Q4)
mutable_eval old-only P13b: behaviour, a host may replay an eval that writes Instance
opVars old-only P13b: behaviour, the §3.4.4 output variables a host reports
op_vars old-only P13b: behaviour, the §3.4.4 output variables a host reports
ac_dyn_slots old-only diag-text D4
acDyn old-only diag-text D4
u_nodeset old-only diag-text D2
decl_meta old-only diag-text D2
State old-only digital DG-D
initState old-only digital DG-D
updateState old-only digital DG-D
stateCtl old-only digital DG-D
state_class old-only digital DG-D
State new-only digital DG-D: state the old device keeps elsewhere (disable, $dist in a paramset)
initState new-only digital DG-D
updateState new-only digital DG-D
stateCtl new-only digital DG-D
state_class new-only digital DG-D
noisePsd new-only keep: declared by the new device on ac_stim fixtures where the old declares none (10)
noise_gens new-only keep: as noisePsd
systf_calls new-only keep: §12.32 the systf table a host binds; the old device declares none (3)
nextBreakpoint new-only P13b: read and rule (event_timer_enable)
*__sec old-only P13b: a §4.5.11/§4.5.12 filter's cascade coefficients a small-signal host reads (per-module names)
deriv_reads value P13c: old over-declares (24, 9 of them the spice/ stubs) or new declares more (191); no lane the new core reads is undeclared: the Jacobians agree bit for bit (crossed: annex_d electrical_definitions)
jac_pattern value P13c: old over-declares structurally zero partials (14, ch04 comparisons); new declares more on idt_no_ic_dc_feedback
q_site_pattern value P13b: digital_value_has_zero_derivative, 1 site old, 2 new
