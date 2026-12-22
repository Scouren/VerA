// Small modules that between them use every part of the node kernels: test_math.cpp compares the
// CPU's kernels on them, test_gpu.cpp a GPU's.
#pragma once

// Planned kernels (a diode; a MOSFET with charges; `%`, conditionals and packs) and CFG kernels
// (a Newton loop, a loop of pow; a branch
// whose current is an unknown, integer `**` and `%`).
inline const char* const kKernelModels[][2] = {
    {"kdiode",
     "module kdiode(a, c); inout a, c; electrical a, c, i;\n"
     "  parameter real is = 1e-14 from (0:inf); parameter real rs = 10.0 from (0:inf); parameter real vj = 0.7 from (0:inf); parameter real mj = 0.45;\n"
     "  real vd, id, qd; analog begin vd = V(i, c);\n"
     "    id = is * pow($temperature / 300.15, 3.0) * (exp(vd / $vt) - 1.0) - is * exp(-(vd + 40.0) / $vt) + 1e-12 * vd;\n"
     "    if (vd < 0.5 * vj) qd = 1e-9 * id + 1e-12 * vj / (1.0 - mj) * (1.0 - pow(1.0 - vd / vj, 1.0 - mj)); else qd = 1e-9 * id + 1e-12 * vd;\n"
     "    I(i, c) <+ id + ddt(qd); I(a, i) <+ V(a, i) / rs; end endmodule\n"},
    {"kmos",
     "module kmos(d, g, s, b); inout d, g, s, b; electrical d, g, s, b;\n"
     "  parameter real kp = 2e-4 from (0:inf); parameter real vto = 0.4; parameter real mexp = 0.7;\n"
     "  real vp, nq, fw, rv, ids, qi; analog begin\n"
     "    vp = sqrt((V(g, b) - vto) * (V(g, b) - vto) + 1e-4) - 0.1; nq = 1.0 + 0.5 / (2.0 * sqrt(sqrt(vp * vp + 0.01) + 0.8));\n"
     "    fw = pow(ln(1.0 + exp((vp - V(s, b)) / (2.0 * $vt))), 2.0); rv = pow(ln(1.0 + exp((vp - V(d, b)) / (2.0 * $vt))), 2.0);\n"
     "    ids = 2.0 * nq * kp * $vt * $vt * (fw - rv) * pow(1.0 + abs(vp), -mexp) / (1.0 + 0.1 * log(1.0 + fw + rv));\n"
     "    qi = -nq * 1e-15 * (sqrt(0.25 + fw) + sqrt(0.25 + rv)); I(d, s) <+ ids; I(g, b) <+ ddt(-qi); I(s, b) <+ ddt(0.5 * qi); I(d, b) <+ ddt(0.5 * qi); end endmodule\n"},
    {"kpoly",
     "module kpoly(a, b, c); inout a, b, c; electrical a, b, c; parameter real g = 1.3;\n"
     "  real x, y; analog begin x = V(a, b); y = V(b, c);\n"
     "    I(a, b) <+ g * x * x * x + (x * 7.7) % 0.3 + tanh(x) * sin(y) + atan(x * y) + ddt(1e-12 * x * (1.0 + y * y));\n"
     "    I(b, c) <+ (x > y ? x * y : cosh(y) - x) + max(x, y) * min(x * x, y) + hypot(x, y); end endmodule\n"},
    {"kloop",
     "module kloop(a, c); inout a, c; electrical a, c; parameter real r = 100 from (0:inf); real v, x, f, df, s; integer k;\n"
     "  analog begin v = V(a, c); x = v > 0.6 ? 0.6 : v; s = 0;\n"
     "    for (k = 0; k < 12; k = k + 1) begin f = x + r * 1e-12 * (exp(x / $vt) - 1.0) - v; df = 1.0 + r * 1e-12 / $vt * exp(x / $vt); x = x - f / df; end\n"
     "    for (k = 1; k <= 4; k = k + 1) if (k % 3 != 0) s = s + pow(abs(v) + 0.1, 0.5 * k);\n"
     "    I(a, c) <+ (v - x) / r + 1e-6 * s + ddt(1e-12 * x); end endmodule\n"},
    {"kflow",
     "module kflow(a, c); inout a, c; electrical a, c, i; parameter real r = 3.0 from (0:inf); integer k; real s;\n"
     "  analog begin k = V(a, c) * 3.0; s = 0; if (k > 0) s = (k + 2) ** 3 % 7; else s = k ** 2;\n"
     "    V(a, i) <+ r * I(a, i) + 1e-9 * ddt(I(a, i)); I(i, c) <+ 1e-3 * V(i, c) * (1.0 + s) + limexp(V(i, c)) * 1e-6; end endmodule\n"},
};
