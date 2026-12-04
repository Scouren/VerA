# The contract declarations codegen's Zig backend and the old device backend
# (src/codegen/device) disagree on, across the corpus (`zig build
# diff-codegen`, tests/differential/codegen.zig `Decls`). One line per name:
# `<name> old-only|new-only|value <card or ruling>`; `value` is a name both
# sides declare with different values. A difference no line names is its
# fixture's disagreement; a line no fixture shows fails an unfiltered run.
checkRange old-only P13b: behaviour, an out-of-range card is accepted (bench.zig shapeCheck, osdi_dyn/setup.zig)
q_lte old-only P13b: behaviour, a host's LTE step control
acceptQ old-only P13b: behaviour, the accepted charge a host reads
field_use old-only P13c: performance fact (#134's field_use_check passes vacuously)
lane_masks old-only P13c: performance fact
jac_const old-only P13c: performance fact
constant old-only P13c: performance fact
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
derive old-only ruling: the old derive re-writes each folded localparam and child instance parameter (§3.4.5, not on the card) to the constant its Model default already holds; the new device has nothing to derive there (primitive_diode: x1.area = 1.0 on both sides)
derive new-only ruling: §3.4.1 the new Model keeps a ranged integer parameter in the i64 carrier and derive takes its low 32 bits, where the old narrows the field by the range (u8); and it derives a `$simparam` fallback default (simparam_minr_hicum_l2_default) the old folds into Model. Equal values after derive, which the contract calls first
setupInstance old-only ruling: it drops the old vera_timepoint cache, which the new device does not keep (as mutable_eval)
mutable_eval old-only ruling: the new device recomputes a vera_timepoint statement every evaluation (§2.9: it reads the time, the card and held history, E0531, none of which an iteration moves), so eval writes no Instance; the old cache is speed (F9)
u_nodeset old-only diag-text D2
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
*__sec old-only P13b: a §4.5.11/§4.5.12 filter's cascade coefficients a small-signal host reads (per-module names)
# One fixture's value difference (`<fixture> <name> value <card>`): a deriv_reads or
# jac_pattern where the old side declares a lane the new does not (new ⊇ old passes by itself).
spice/primitive_bjt_substrate_omitted.va deriv_reads value P13b: the spice primitive is a stub on the new side
spice/primitive_bjt.va deriv_reads value P13b: the spice primitive is a stub on the new side
spice/primitive_diode.va deriv_reads value P13b: the spice primitive is a stub on the new side
spice/primitive_jfet.va deriv_reads value P13b: the spice primitive is a stub on the new side
spice/primitive_mesfet.va deriv_reads value P13b: the spice primitive is a stub on the new side
spice/primitive_named_ports.va deriv_reads value P13b: the spice primitive is a stub on the new side
spice/primitive_tline.va deriv_reads value P13b: the spice primitive is a stub on the new side
spice/spice_binning.va deriv_reads value P13b: the spice primitive is a stub on the new side
spice/spice_semiconductor_primitives.va deriv_reads value P13b: the spice primitive is a stub on the new side
verilog-a/annex_d_standard_definitions/electrical_definitions.va deriv_reads value P13c: crossed (old 0x3, new 0x5), Jacobians agree
verilog-a/annex_d_standard_definitions/literal_electrical_disciplines.va deriv_reads value P13c: old over-declares, Jacobians agree
verilog-a/annex_d_standard_definitions/nature_attribute_defaults.va deriv_reads value P13c: old over-declares, Jacobians agree
verilog-a/annex_g_change_history/generate_replaced_by_analog_for.va jac_pattern value P13c: old counts a structurally zero partial
verilog-a/ch01_intro/kpl_loop.va deriv_reads value P13c: old over-declares, Jacobians agree
verilog-a/ch03_data_types/analog_primitive_port_discipline.va deriv_reads value P13c: old over-declares, Jacobians agree
verilog-a/ch03_data_types/compatible_flow_units.va deriv_reads value P13c: old over-declares, Jacobians agree
verilog-a/ch04_expressions/custom_discipline_access.va deriv_reads value P13c: old over-declares, Jacobians agree
verilog-a/ch04_expressions/greater_equal.va jac_pattern value P13c: old counts a structurally zero partial
verilog-a/ch04_expressions/greater_than.va jac_pattern value P13c: old counts a structurally zero partial
verilog-a/ch04_expressions/less_equal.va jac_pattern value P13c: old counts a structurally zero partial
verilog-a/ch04_expressions/less_than.va jac_pattern value P13c: old counts a structurally zero partial
verilog-a/ch04_expressions/logical_and.va jac_pattern value P13c: old counts a structurally zero partial
verilog-a/ch04_expressions/logical_equal.va jac_pattern value P13c: old counts a structurally zero partial
verilog-a/ch04_expressions/logical_not.va jac_pattern value P13c: old counts a structurally zero partial
verilog-a/ch04_expressions/logical_or.va jac_pattern value P13c: old counts a structurally zero partial
verilog-a/ch04_expressions/logical_unequal.va jac_pattern value P13c: old counts a structurally zero partial
verilog-a/ch04_expressions/modulo_integer_dynamic_nonzero.va jac_pattern value P13c: old counts a structurally zero partial
verilog-a/ch04_expressions/modulo_integer_dynamic_zero.va jac_pattern value P13c: old counts a structurally zero partial
verilog-a/ch04_expressions/port_access.va deriv_reads value P13c: old over-declares, Jacobians agree
verilog-a/ch04_expressions/relational_logical.va jac_pattern value P13c: old counts a structurally zero partial
verilog-a/ch04_expressions/transition.va jac_pattern value P13c: old counts a structurally zero partial
verilog-a/ch05_analog_behavior/two_named_branches.va deriv_reads value P13c: old over-declares, Jacobians agree
verilog-a/ch06_hierarchy/compatible_port_disciplines_share_potential.va deriv_reads value P13c: old over-declares, Jacobians agree
verilog-a/ch06_hierarchy/ordered_port_binding.va deriv_reads value P13c: old over-declares, Jacobians agree
verilog-a/ch06_hierarchy/vector_ports_range_equal.va deriv_reads value P13c: old over-declares, Jacobians agree
verilog-a/ch10_directives/warning_macro_statement_use.va deriv_reads value P13c: old over-declares, Jacobians agree
verilog-ams/ch05_analog_behavior/absdelta_samples_analog_changes.va deriv_reads value P13c: old over-declares, Jacobians agree
verilog-ams/ch07_mixed_signal/absdelta_samples_an_analog_signal.va deriv_reads value P13c: old over-declares, Jacobians agree
verilog-ams/ch11_vpi/port_node_objects.va deriv_reads value P13c: old over-declares, Jacobians agree
verilog-a/ch03_data_types/vector_branch_on_part_select.va deriv_reads value P13c: old over-declares (the lanes only its say reads), Jacobians agree
verilog-a/ch05_analog_behavior/one_unnamed_branch_under_every_spelling.va deriv_reads value P13c: old over-declares, core reads x[0] and x[2] only, Jacobians agree
verilog-ams/ch03_data_types/digital_primitive_on_mixed_net_with_default_discipline.va deriv_reads value P13c: old over-declares, core reads no unknown, Jacobians agree
verilog-ams/ch08_scheduling/switch_primitive_accepted.va deriv_reads value P13c: old over-declares, core reads no unknown, Jacobians agree
verilog-a/ch05_analog_behavior/vera_timepoint_cache.va sim_reads value ruling: the old reads what keys its vera_timepoint cache, which the new device does not keep (mutable_eval)
verilog-a/ch05_analog_behavior/vera_timepoint_held_history.va sim_reads value ruling: as vera_timepoint_cache
verilog-a/ch05_analog_behavior/indirect_under_parameter_condition.va checkShape old-only ruling: the new device reads `use_eq` at run time (its if is a cond_br over model.use_eq), so a card that moves it is honoured, not a shape
verilog-a/ch04_expressions/noise_table_parameter_part_select.va acDyn new-only ruling: the laplace_nd feeds only a display, but its input shares rows p and n, so the new device lists them; acDyn evaluates those slots exactly at every omega (a superset, as the contract allows)
verilog-a/ch04_expressions/noise_table_parameter_part_select.va ac_dyn_slots new-only ruling: as its acDyn
verilog-a/ch06_hierarchy/instance_array_range_over_parameter.va checkShape new-only ruling: N sizes the instance array `u[N-1:0]` (§6.7.1), so the new device refuses a card that moves it where the old would keep three instances against the card's N: the safe direction
verilog-a/ch03_data_types/string_comparison_in_a_constant_expression.va checkShape old-only ruling: `mode` is a localparam with a constant default (§3.4.5), so no card can move it; the old compares a string shape before its localparam skip
verilog-a/ch09_system_tasks/simparam_dt_is_the_host_step.va sim_reads value ruling: as vera_timepoint_cache: the old cache's key reads `iteration`; the new device reads `t` and `dt` only
verilog-ams/ch07_mixed_signal/continuous_net_resolution_modes_agree.va deriv_reads value P13c: old over-declares (0x1, new 0x0): new core reads no unknown, the only probes are display arguments; Jacobians agree
verilog-ams/ch07_mixed_signal/figure_7_2_resolveto_two_levels.va deriv_reads value P13c: old over-declares (0x1, new 0x0): `I(NetA) <+ 0.0`, V(NetA) is read only in a $strobe; new core reads no unknown; Jacobians agree
