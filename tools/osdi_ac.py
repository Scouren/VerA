#!/usr/bin/env python3
"""The Laplace filters, delays and integrals of an OSDI library in ngspice against their closed forms.

    python3 tools/osdi_ac.py --vera build/vera --ngspice DIR/bin/ngspice

Compiles one model with a filter per `kind`, runs `ac` (1 kHz to 100 MHz) and, for the second-order low
pass, a transient step, and compares with the transfer function. Exit status 1: something is off; 0 also
when there is no ngspice. The same without a simulator: unittests/test_osdi.cpp."""
import argparse
import cmath
import math
import os
import shutil
import subprocess
import sys
import tempfile

W0, TD = 6.283185307179586e6, 1e-7
MODEL = """`include "disciplines.vams"
module flt(in, out);
  inout in, out;
  electrical in, out;
  parameter integer kind = 0 from [0:12];
  parameter real w0 = 6.283185307179586e6, td = 0.1u;
  real y;
  analog begin
    case (kind)
      0: y = laplace_nd(V(in), '{1.0}, '{1.0, 1.0 / (0.7 * w0), 1.0 / (w0 * w0)});
      1: y = laplace_zp(V(in), '{-w0 / 10, 0}, '{-w0, w0, -w0, -w0, -3 * w0, 0});
      2: y = laplace_np(V(in), '{w0}, '{0, 0, -10 * w0, 0});
      3: y = laplace_nd(V(in), '{1.0, 2.0 / w0, 1.0 / (w0 * w0)}, '{1.0, 0.1 / w0});
      4: y = laplace_zd(V(in), '{0, 0, -w0, 0}, '{1.0, 2.0 / w0, 3.0 / (w0 * w0), 1.0 / (w0 * w0 * w0)});
      5: y = laplace_nd(V(in), '{0.0, 2.0 / w0}, '{0.0, 1.0 / w0, 1.0 / (w0 * w0)});
      6: y = w0 * idt(V(in), 0.0);
      7: y = absdelay(V(in), td);
      8: y = w0 * idt(V(in), 0.5);
      9: y = w0 * idt(V(in), 0.5, 0);
      10: y = idt(V(in), 2.0 * V(in), 1);
      11: y = idt(1e6 * V(in), 0.25, $abstime > 0.5u && $abstime < 0.7u);
      default: y = 0.0;
    endcase
    I(out) <+ (V(out) - y) / 50.0;
  end
endmodule
"""


def pade(n, x):
    up = down = 0.0
    c = 1.0
    for k in range(n + 1):
        up, down = up + c * (-x) ** k, down + c * x**k
        c *= (n - k) / ((2 * n - k) * (k + 1))
    return up / down


def transfer(kind, s, order):
    p, r = s / W0, lambda root: 1 - s / root
    return [
        lambda: 1 / (1 + p / 0.7 + p * p),
        lambda: r(-W0 / 10) / (r(complex(-W0, W0)) * r(complex(-W0, -W0)) * r(-3 * W0)),
        lambda: 1 / (p * (1 + p / 10)),
        lambda: (1 + p) ** 2 / (1 + 0.1 * p),
        lambda: s * (1 + p) / (1 + 2 * p + 3 * p**2 + p**3),
        lambda: 2 / (1 + p),
        lambda: 1 / p,
        lambda: pade(order, s * TD) if order else 1.0,   # without the option: the input without its delay (VA0907)
        lambda: 1 / p,   # an integral with an initial condition
        lambda: 1 / p,   # ... and a reset that does not hold
        lambda: 2.0,     # ... that holds: the initial condition
    ][kind]()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--vera", default="build/vera")
    ap.add_argument("--ngspice", default="ngspice")
    a = ap.parse_args()
    a.ngspice = shutil.which(a.ngspice)
    if not a.ngspice:
        print("no ngspice: nothing checked")
        return 0
    bad = 0
    with tempfile.TemporaryDirectory() as dir:
        source = os.path.join(dir, "flt.va")
        open(source, "w").write(MODEL)

        def curve(lib, kind, vin, analysis, what):
            deck, out = os.path.join(dir, "deck.cir"), os.path.join(dir, "curve")
            open(deck, "w").write(
                f"* filter {kind}\nv1 in 0 {vin}\nN1 in out m\nr1 out 0 1e9\n.model m flt kind={kind}\n.control\npre_osdi {lib}\n"
                f"{analysis}\nset numdgt=15\nwrdata {out} {what}\nquit\n.endc\n.end\n")
            if os.path.exists(out):
                os.remove(out)
            r = subprocess.run([a.ngspice, "-b", deck], capture_output=True, text=True, cwd=dir, timeout=120)
            if not os.path.exists(out):
                raise SystemExit("ngspice wrote no curve:\n" + (r.stdout + r.stderr)[-2000:])
            return [[float(x) for x in line.split()] for line in open(out)]

        for order in (0, 4, 8):
            lib = os.path.join(dir, f"flt{order}.osdi")
            subprocess.run([os.path.abspath(a.vera), "-w", "--emit=osdi", "-o", lib, source] + ([f"--osdi-absdelay=pade:{order}"] if order else []), check=True)
            for kind in range(11) if order == 0 else [7]:
                worst = 0.0
                for f, re, _, im in curve(lib, kind, "dc 0 ac 1", "ac dec 5 1e3 1e8", "real(v(out)) imag(v(out))"):
                    want = transfer(kind, 2j * math.pi * f, order) / (1 + 50 / 1e9)
                    worst = max(worst, abs(complex(re, im) - want) / abs(want))
                bad |= worst > 1e-9
                print(f"ac    kind {kind}{f' pade {order}' if order else '':8} largest relative error {worst:.1e}{'  WRONG' if worst > 1e-9 else ''}")
        # A step through the low pass: y = 1 - e^(-a t) (cos b t + a/b sin b t), a = w0 / 1.4, b = w0 sqrt(1 - 1/1.96)
        damp, turn, worst = W0 / 1.4, W0 * math.sqrt(1 - 1 / 1.96), 0.0
        for t, v in curve(os.path.join(dir, "flt0.osdi"), 0, "pwl(0 0 1n 0 1.001n 1)", "option reltol=1e-6 vntol=1e-9\ntran 1n 1.5u 0 1n", "v(out)"):
            x = t - 1.0005e-9
            want = 0.0 if x < 0 else 1 - math.exp(-damp * x) * (math.cos(turn * x) + damp / turn * math.sin(turn * x))
            worst = max(worst, abs(v - want))
        bad |= worst > 1e-4
        # An integral of 1e6 / s that begins at 0.25, is held there from 0.5 us to 0.7 us and counts on from there.
        for method in ("trap", "gear"):
            held = 0.0
            for t, v in curve(os.path.join(dir, "flt0.osdi"), 11, "1", f"option method={method}\ntran 1n 0.95u 0 1n", "v(out)"):
                want = 0.25 + (0.0 if 0.5e-6 < t < 0.7e-6 else 1e6 * (t if t <= 0.5e-6 else t - 0.7e-6))
                held = max(held, abs(v - want) if min(abs(t - 0.5e-6), abs(t - 0.7e-6)) > 1.5e-9 else 0.0)
            bad |= held > 2e-3  # (two steps of 1 ns)
            print(f"tran  kind 11 {method}   largest error of an integral that is reset {held:.1e}{'  WRONG' if held > 2e-3 else ''}")
        print(f"tran  kind 0         largest error of a unit step {worst:.1e}{'  WRONG' if worst > 1e-4 else ''}")
    return int(bad)


if __name__ == "__main__":
    sys.exit(main())
