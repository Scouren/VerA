timer stop
* #136's d.sp, verbatim but for {pdk} and {osdi}: the sky130 PDK (open_pdks
* 8afc834) under `tools/external_analog.py --pdk-root DIR`, which no pinned
* shell has, so the deck runs by hand at release time and is in no CI list.
* Oracle: the transient reaches its stop time, 10 ns, instead of ending at
* 1.245 ns with "Timestep too small" (the issue's table).
*! expect last 1e-8 1e-3
.lib "{pdk}/sky130A/libs.tech/ngspice/sky130.lib.spice" tt
XP o a vdd vdd sky130_fd_pr__pfet_01v8 w=2 l=0.15
XN o a 0 0 sky130_fd_pr__nfet_01v8 w=1 l=0.15
Va a 0 pulse(0 1.8 1n 100p 100p 0.9n 2n)
Vdd vdd 0 1.8
.model dm t
N1 a q dm
Rq q 0 1e6
.control
pre_osdi {osdi}
tran 10p 10n
let last = time[length(time)-1]
print last
quit
.endc
.end
