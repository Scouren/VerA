The circuit of host.c in ngspice
v1 in 0 dc 1
r1 in a 1k
n1 a 0 dut
.model dut ldiode rs=10
.control
pre_osdi ./ldiode.osdi
op
print v(a)
print i(v1)
quit
.endc
.end
