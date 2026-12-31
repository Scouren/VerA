// Small modules that between them use every part of the node kernels: test_math.cpp compares the
// CPU's kernels on them, test_gpu.cpp a GPU's.
#pragma once

// A diode; a MOSFET with charges; `%` and conditionals; and with control flow or unknowns of their own
// (a Newton loop, a loop of pow; a branch
// whose current is an unknown, integer `**` and `%`).
inline const char* const kKernelModels[][2] = {
    {"kdiode",
     "module kdiode(a, c); inout a, c; electrical a, c, i;\n"
     "  parameter real is = 1e-14 from (0:inf); parameter real rs = 10.0 from (0:inf); parameter real vj = 0.7 from "
     "(0:inf); parameter real mj = 0.45;\n"
     "  real vd, id, qd; analog begin vd = V(i, c);\n"
     "    id = is * pow($temperature / 300.15, 3.0) * (exp(vd / $vt) - 1.0) - is * exp(-(vd + 40.0) / $vt) + 1e-12 * "
     "vd;\n"
     "    if (vd < 0.5 * vj) qd = 1e-9 * id + 1e-12 * vj / (1.0 - mj) * (1.0 - pow(1.0 - vd / vj, 1.0 - mj)); else qd "
     "= 1e-9 * id + 1e-12 * vd;\n"
     "    I(i, c) <+ id + ddt(qd); I(a, i) <+ V(a, i) / rs; end endmodule\n"},
    {"kmos",
     "module kmos(d, g, s, b); inout d, g, s, b; electrical d, g, s, b;\n"
     "  parameter real kp = 2e-4 from (0:inf); parameter real vto = 0.4; parameter real mexp = 0.7;\n"
     "  real vp, nq, fw, rv, ids, qi; analog begin\n"
     "    vp = sqrt((V(g, b) - vto) * (V(g, b) - vto) + 1e-4) - 0.1; nq = 1.0 + 0.5 / (2.0 * sqrt(sqrt(vp * vp + 0.01) "
     "+ 0.8));\n"
     "    fw = pow(ln(1.0 + exp((vp - V(s, b)) / (2.0 * $vt))), 2.0); rv = pow(ln(1.0 + exp((vp - V(d, b)) / (2.0 * "
     "$vt))), 2.0);\n"
     "    ids = 2.0 * nq * kp * $vt * $vt * (fw - rv) * pow(1.0 + abs(vp), -mexp) / (1.0 + 0.1 * log(1.0 + fw + rv));\n"
     "    qi = -nq * 1e-15 * (sqrt(0.25 + fw) + sqrt(0.25 + rv)); I(d, s) <+ ids; I(g, b) <+ ddt(-qi); I(s, b) <+ "
     "ddt(0.5 * qi); I(d, b) <+ ddt(0.5 * qi); end endmodule\n"},
    {"kpoly",
     "module kpoly(a, b, c); inout a, b, c; electrical a, b, c; parameter real g = 1.3;\n"
     "  real x, y; analog begin x = V(a, b); y = V(b, c);\n"
     "    I(a, b) <+ g * x * x * x + (x * 7.7) % 0.3 + tanh(x) * sin(y) + atan(x * y) + ddt(1e-12 * x * (1.0 + y * "
     "y));\n"
     "    I(b, c) <+ (x > y ? x * y : cosh(y) - x) + max(x, y) * min(x * x, y) + hypot(x, y); end endmodule\n"},
    {"kloop",
     "module kloop(a, c); inout a, c; electrical a, c; parameter real r = 100 from (0:inf); real v, x, f, df, s; "
     "integer k;\n"
     "  analog begin v = V(a, c); x = v > 0.6 ? 0.6 : v; s = 0;\n"
     "    for (k = 0; k < 12; k = k + 1) begin f = x + r * 1e-12 * (exp(x / $vt) - 1.0) - v; df = 1.0 + r * 1e-12 / "
     "$vt * exp(x / $vt); x = x - f / df; end\n"
     "    for (k = 1; k <= 4; k = k + 1) if (k % 3 != 0) s = s + pow(abs(v) + 0.1, 0.5 * k);\n"
     "    I(a, c) <+ (v - x) / r + 1e-6 * s + ddt(1e-12 * x); end endmodule\n"},
    {"kflow",
     "module kflow(a, c); inout a, c; electrical a, c, i; parameter real r = 3.0 from (0:inf); integer k; real s;\n"
     "  analog begin k = V(a, c) * 3.0; s = 0; if (k > 0) s = (k + 2) ** 3 % 7; else s = k ** 2;\n"
     "    V(a, i) <+ r * I(a, i) + 1e-9 * ddt(I(a, i)); I(i, c) <+ 1e-3 * V(i, c) * (1.0 + s) + limexp(V(i, c)) * "
     "1e-6; end endmodule\n"},
    // exp, log and pow outside their ordinary range while the derivatives of `t` and `u` wait in registers.
    {"krare",
     "module krare(a, b, c, d, e); inout a, b, c, d, e; electrical a, b, c, d, e; parameter real far = 800.0; "
     "parameter integer how = 1; real t, u, x, l, p; integer k;\n"
     "  analog begin t = V(a, e) * V(b, e) + V(c, d) * V(a, d); u = V(d, e) * t + V(b, c);\n"
     "    x = exp(-far * (1.0 + V(a, e) * V(a, e))) + exp(-V(b, d)); l = ln(1e-310 * (1.0 + V(b, e) * V(b, e))) + "
     "ln(1.0 + V(c, e) * V(c, e));\n"
     "    for (k = 0; k < how; k = k + 1) t = t * (1.0 + 0.1 * V(c, e));\n"
     "    p = pow(1e-310 * (1.0 + V(c, d) * V(c, d)), 0.25) + pow(1.0 + V(a, c) * V(a, c), 1.5) + pow(1.0 + V(d, e) * "
     "V(d, e), far);\n"
     "    if (how > 1 && V(a, b) > 0.0) x = x + u * t; if (how < 2 || V(c, e) > 0.2) l = how > 1 ? l - u : l * u;\n"
     "    I(a, e) <+ t * (1.0 + x) + 1e-3 * l; I(b, d) <+ u * (1.0 + 1e-3 * l) + ddt(1e-12 * t * u); I(c, e) <+ t * u "
     "+ 1e-9 * p; I(d, e) <+ (t - u) * x; end endmodule\n"},
};

// What needs more of its caller than the numbers (vams_env on a CPU, vams_lane_env on a GPU):
// $limit, noise and AC sources, the instance's and the simulator's parameters, the analysis, tasks.
inline const char* const kEnvModels[][2] = {
    // $limit with a sign and a value to begin at; the sign differs from instance to instance (`how`: 1 or 2)
    {"ksigned",
     "module ksigned(d, g, s, b); inout d, g, s, b; electrical d, g, s, b; parameter real how = 1.5, vto = 0.7;\n"
     "  real ty, vgs, vgd, vds, vbs; analog begin ty = how > 1.5 ? -1.0 : 1.0;\n"
     "    vgs = $limit(V(g, s), \"fetlimds\", vto, ty, vto + 0.1); vgd = $limit(V(g, d), \"fetlimds\", vto, ty);\n"
     "    vds = $limit(V(d, s), \"limvds\", ty, 0.1); vbs = $limit(V(b, s), \"pnjlim\", $vt, 0.6, ty) + $limit(V(b, "
     "d), "
     "\"pnjlimds\", $vt, 0.6);\n"
     "    I(d, s) <+ 1e-3 * vgs * tanh(vds) + 1e-6 * vgd; I(b, s) <+ 1e-14 * (limexp(vbs / $vt) - 1.0); end "
     "endmodule\n"},
    {"kbjt",
     "module kbjt(c, b, e, t); inout c, b, e, t; electrical c, b, e, t, bi;\n"
     "  parameter real is = 1e-15 from (0:inf); parameter real bf = 80.0 from (0:inf); parameter real rb = 25.0; "
     "parameter real kf = 1e-12; parameter real cje = 1e-12;\n"
     "  real vt, vcrit, vbe, vbc, ibe, ibc, qbe, gm, r; analog begin\n"
     "    vt = $vt; vcrit = vt * ln(vt / (sqrt(2.0) * is)); gm = $simparam(\"gmin\", 1e-12) * $simparam(\"unknown\", "
     "2.0); r = $param_given(rb) ? rb : 2.0 * rb;\n"
     "    vbe = $limit(V(bi, e), \"pnjlim\", vt, vcrit); vbc = $limit(V(bi, c), \"pnjlim\", vt, vcrit);\n"
     "    ibe = is * (limexp(vbe / vt) - 1.0) + gm * vbe; ibc = is * (limexp(vbc / vt) - 1.0) + gm * vbc; qbe = 1e-11 "
     "* ibe + cje * vbe;\n"
     "    I(b, bi) <+ V(b, bi) / r + white_noise(4.0 * 1.38e-23 * $temperature / r, \"rb\");\n"
     "    I(bi, e) <+ ibe / bf + ddt(qbe) + flicker_noise(kf * abs(ibe), 1.1, \"fb\"); I(bi, c) <+ ibc; I(c, e) <+ ibe "
     "- ibc + white_noise(3.2e-19 * abs(ibe));\n"
     "    if ($port_connected(t)) I(t, e) <+ 1e-3 * V(t, e) / $mfactor; end endmodule\n"},
    {"kfet",
     "module kfet(d, g, s); inout d, g, s; electrical d, g, s, di; parameter real kp = 1e-3; parameter real vto = 0.5; "
     "parameter real rd = 5.0; parameter integer how = 0;\n"
     "  real vgs, vds, vx, id, k, start; analog begin start = 0.0; k = 0.0;\n"
     "    @(initial_step) start = 1.0; @(initial_step(\"tran\", \"ac\")) start = start + 2.0; @(final_step(\"dc\")) "
     "start = start + 4.0;\n"
     "    if (analysis(\"noise\", \"static\")) k = 1.0; if (analysis(\"tran\")) k = k + 2.0;\n"
     "    vgs = $limit(V(g, s), \"fetlim\", vto); vds = $limit(V(di, s), \"limvds\"); vx = $limit(V(g, di), "
     "\"limitlog\", 0.3) + $limit(V(d, g), \"mine\", 1.0) * 1e-3;\n"
     "    id = vgs > vto ? kp * (vgs - vto) * (vgs - vto) * tanh(vds) : 0.0;\n"
     "    V(d, di) <+ rd * I(d, di) + white_noise(1e-18, \"rd\"); I(di, s) <+ id * (1.0 + 1e-3 * start + 1e-4 * k) + "
     "ac_stim(\"ac\", 2.0 * vgs, 0.3); I(g, di) <+ ddt(1e-15 * vx) + 1e-9 * $simparam(\"iteration\");\n"
     "    k = ac_stim(\"ac\", 1.0 + vgs, 0.25); I(d, s) <+ k * k * 1e-6;\n"
     "    $bound_step(1e-9 * (2.0 + V(d, s))); if (V(g, s) > 0.3) $bound_step(1.5e-9);\n"
     "    if (V(d, s) > 0.9) $finish; if (V(d, s) < -0.9) $stop(0); if (V(g, s) > 0.95) $error(\"g = %g\", V(g, s)); "
     "if (V(g, s) < -0.95) $fatal(how, \"off\"); if (V(d) > 1.0) $discontinuity(-1);\n"
     "    if (V(d) < -1.0) $discontinuity(0); if (V(s) > 1.0) $strobe(\"%g\", id); if (V(s) < -1.0) $warning(\"low\"); "
     "end endmodule\n"},
    {"kprobe",
     "module kprobe(a, c); inout a, c; electrical a, c; parameter real r = 3.0 from (0:inf); real v, w;\n"
     "  analog begin v = $limit(V(a, c), \"pnjlim\", $vt, 0.6); w = I(a, c); I(a, c) <+ 1e-3 * v + 0.2 * w + "
     "$simparam(\"needed\") * 1e-6;\n"
     "    if (w > 1e-3) $info(\"w\"); if (w == 0.0) $error(\"only the first pass\"); if (v > 1.0) $finish(0); end "
     "endmodule\n"},
};
