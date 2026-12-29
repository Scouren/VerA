#!/usr/bin/env python3
"""Sources made to break the compiler: deep nesting, endless recursion, loops and macros without an
end, sizes no machine has. Each one is refused with the message given here, or runs and prints what
the standard says: never a crash, more than 1.2 GB of memory, or more time than --seconds.

  python3 tools/hostile.py --vamsc build/vamsc [--filter part of a name] [--programs]

--programs: those that run also as compiled programs, with the same output.
"""
import argparse, os, re, subprocess, sys, tempfile, time

def main(body, decl=""):
    return f"module t; {decl} initial begin {body} end endmodule\n"

def lines_of(n, make):
    return "".join(make(i) for i in range(n))

N = 20000
CALL = "function automatic integer f(input integer n); f = {}; endfunction "
def nested_call(n):
    return CALL.format("n+(" * n + "f(n+1)" + ")" * n)

def loops(n, more=""):
    return ('//! analysis static\n`include "disciplines.vams"\nmodule t(p); inout p; electrical p; parameter integer W = 8;\n'
            "integer j; real x; analog begin x = 0;\n" +
            lines_of(n, lambda i: f"for (j = 0; j < W; j = j + 1) if (V(p) < j) x = x + j * {i + 1};\n") + more +
            '$strobe("%g", x); I(p) <+ V(p); end endmodule\n')

DEEP = "VA0206.*nesting is deeper than 16000 levels"
RANGE = "VA0807.*outside what this simulator supports"
# name, source, exit status, what is in the output (a regular expression), and further options or files
CASES = [
    # nesting: just under the limit it works, over it an error
    ("paren", main("a = " + "(" * N + "1" + ")" * N + ";", "integer a;"), 1, DEEP),
    ("binary", main("a = " + "+".join(["b"] * 100000) + ";", "integer a, b;"), 1, DEEP),
    ("unary", main("a = " + "~(" * N + "1" + ")" * N + ";", "integer a;"), 1, DEEP),
    ("unary_bare", main("a = " + "~ " * N + "1;", "integer a;"), 1, "VA0202.*expected an expression"),
    ("cond", main("a = " + "b?1:" * 30000 + "7;", "integer a, b;"), 1, DEEP),
    ("concat", main("a = " + "{" * N + "b" + "}" * N + ";", "reg b, a;"), 1, DEEP),
    ("begin", "module t; initial " + "begin " * N + "$display(1); " + "end " * N + "endmodule\n", 1, DEEP),
    ("else_if", main("if (b==0) $display(0); " + lines_of(N, lambda i: f"else if (b=={i+10}) $display({i}); "), "integer b;"), 1, DEEP),
    ("binary_ok", main("b = 1; a = " + "+".join(["b"] * 15000) + '; $display("%0d", a);', "integer a, b;"), 0, r"^15000$"),
    ("if_ok", main("b = 1; " + "if (b) " * 2000 + "$display(1);", "reg b;"), 0, r"^ +1$"),
    ("generate_ok", "module t; generate " + "if (1) begin " * 3000 + "initial $display(1);" + " end" * 3000 + " endgenerate endmodule\n", 0, r"^ +1$"),
    ("analog_paren.va", "module t(a); inout a; electrical a; analog V(a) <+ " + "(" * N + "1" + ")" * N + "; endmodule\n", 1, DEEP),
    ("ifdef_ok", "`ifndef X\n" * 100000 + main("$display(1);") + "`endif\n" * 100000, 0, r"^ +1$"),
    # recursion
    ("function", "module t; " + CALL.format("f(n+1)") + "initial $display(f(0)); endmodule\n", 3, "VA1200.*function `f` recursed more than 50000 levels deep"),
    ("function_80", "module t; " + nested_call(80) + "initial $display(f(0)); endmodule\n", 3, "VA1200.*function `f` recursed until its calls took all the stack"),
    ("function_3000", "module t; " + nested_call(3000) + "initial $display(f(0)); endmodule\n", 3, "VA1200.*function `f` recursed until its calls took all the stack"),
    ("constant", "module t; " + CALL.format("f(n+1)") + "localparam P = f(0); initial $display(P); endmodule\n", 1, "VA0806.*recursed more than 1000 levels deep"),
    ("constant_3000", "module t; " + nested_call(3000) + "localparam P = f(0); initial $display(P); endmodule\n", 1, "VA0806.*recursed until its calls took all the stack"),
    ("task", "module t; task automatic f(input integer n); f(n+1); endtask initial f(0); endmodule\n", 3, "VA1200.*task `f` recursed more than 5000 levels deep"),
    ("instance", "module a #(parameter N=1); generate if (N>0) a #(N+1) x(); endgenerate endmodule\nmodule t; a x(); endmodule\n", 1, "VA0502.*instantiates itself"),
    ("include", '`include "include.v"\nmodule t; endmodule\n', 1, "VA0106.*nested more than 1024 levels deep"),
    ("macro", "`define a(x) `b(x)\n`define b(x) `a(x)\n" + main("$display(`a(1));"), 1, "VA0107.*expands to itself"),
    # what grows without an end
    ("macro_doubles", "`define a0 1+1\n" + lines_of(39, lambda i: f"`define a{i+1} `a{i}+`a{i}\n") + main("$display(`a39);"), 1, "VA0115.*macros make more than"),
    ("macro_argument_doubles", "`define a0(x) x\n" + lines_of(39, lambda i: f"`define a{i+1}(x) `a{i}(x+x)\n") + main("$display(`a39(1));"), 1, "VA0115.*macros make more than"),
    ("macro_chain_ok", lines_of(4000, lambda i: f"`define m{i} `m{i+1}\n") + "`define m4000 1\n" + main("$display(`m0);"), 0, r"^ +1$"),
    ("generate_endless", "module t; genvar i; generate for (i=0; i>=0; i=i+1) begin : g end endgenerate endmodule\n", 1, "VA0811.*does not end after 1000000 iterations"),
    ("generate_stays", "module t; genvar i; generate for (i=0; i<1; i=i) begin : g end endgenerate endmodule\n", 1, "VA0811.*the value 0 twice"),
    ("comb_loop", "module t; wire a; assign a = a===1'b1 ? 1'b0 : 1'b1; initial #1 $display(a); endmodule\n", 3, "VA1202.*no progress in simulated time"),
    # LLVM took twice as long for every loop more: loops with a bound it cannot count, one after the other
    ("loops_12_ok.va", loops(12), 0, r"^2184$"),
    ("loops_40_ok.va", loops(40), 0, r"^22960$"),
    # ... and an endless one after them ends at the limit of an evaluation, which counts them all
    ("loops_endless.va", loops(12, "for (j = 0; j < W; j = j) if (V(p) < 1) x = x + 1;\n"), None, "evaluation did not finish within 200000000 instructions"),
    # sizes
    ("vector", main("a = 0;", "reg [2147483647:0] a;"), 1, RANGE),
    ("vector_both", main("a = 0;", "reg [2147483647:-2147483648] a;"), 1, RANGE),
    ("memory", main("a[5] = 3;", "reg [7:0] a[0:2147483647];"), 1, RANGE),
    ("memory_4d", main("a[5][5][5][5] = 3;", "reg [7:0] a[0:65535][0:65535][0:65535][0:65535];"), 1, r"VA0807.*more than 2\*\*26 elements"),
    ("instances", "module a(input x); endmodule\nmodule t; a x[2147483647:0](1'b0); endmodule\n", 1, RANGE),
    ("number", main("a = 4294967295'h5;", "reg a;"), 1, "VA0804.*the size is too large"),
    ("replication", main("a = {32'hffffffff{1'b1}};", "reg a;"), 1, "VA0805.*replication count is too large"),
    ("replication_negative", main("a = {-1{1'b1}};", "reg a;"), 1, "VA0805.*cannot be negative"),
    ("replication_nested", main("a = {65536{{65536{1'b1}}}};", "reg a;"), 1, "VA0805.*the result is too wide"),
    ("field", main('$display("%2147483647d|", 5);'), 1, "VA0806.*a field is at most 1048576 characters wide"),
    ("field_wraps", main('$display("%4294967301d|", 5);'), 1, "VA0806.*a field is at most 1048576 characters wide"),
    ("precision", main('$display("%.2147483647g", 1.5);'), 1, "VA0806.*a field is at most 1048576 characters wide"),
    ("field_analog.va", 'module t; analog initial $strobe("%2147483647d", 5); endmodule\n', 1, "VA0604.*a field is at most 1048576 characters wide"),
    ("field_at_run_time", main('f = "%4294967301d"; $sformat(s, f, 5); $display("%0d %c", s[7:0], s[7:0]);', "reg [8*13:1] f; reg [8*40:0] s;").replace("[8*40:0]", "[8*40-1:0]"), 0, r"^53 5$"),
    ("fread_start", main('fd = $fopen("fread_start.v", "rb"); n = $fread(m, fd, -2147483647); $display("%0d %c%c", n, m[0], m[3]);', "integer fd, n; reg [7:0] m[0:3];"), 0, r"^4 mu$"),
    ("table_nan.va", 'module t; real y; analog initial begin y = $table_model(0.5, "nan.tbl", "1C"); $strobe("%g", y); end endmodule\n', None, "`nan` is not a finite number", {"nan.tbl": "0 1\n0.5 nan\n1 2\n"}),
    # values at the ends of their ranges
    ("shifts", main('s = 64\'hffffffffffffffff; a = 5; w = 5; i = -1; $display("%0d %0d %0d %0d %0d %0d %0d %0d", a<<s, a>>s, w<<s, w>>s, a<<64, w<<128, a<<i, a<<4294967296);',
                    "reg [63:0] a, s; reg [127:0] w; integer i;"), 0, r"^0 0 0 0 0 0 0 0$"),
    ("divisions", main('a = 32\'h80000000; b = -1; $display("%0d %0d", a/b, a%b); c = 64\'h8000000000000000; d = -1; $display("%0d %0d", c/d, c%d); b = 0; $display("%0d %0d", a/b, a%b);',
                       "integer a, b; reg signed [63:0] c, d;"), 0, r"^-2147483648 0\n-9223372036854775808 0\nx x$"),
    ("selects", main('v = 8\'ha5; for (i=0; i<8; i=i+1) m[i+3] = i; i = -1; x = 4\'bx; $display("%b %b %b", v[i], v[100], v[x]); $display("%b %b %b", v[i+:4], v[6+:4], v[1-:4]);'
                     ' $display("%b %b %b", m[0], m[11], m[x]); v[i] = 1; v[100] = 0; v[x] = 0; v[6+:4] = 0; v[1-:4] = 4\'hf; m[0] = 255; m[x] = 255; $display("%b", v);'
                     ' i = 32\'h7fffffff; $display("%b", v[i+:8]); v[i+:8] = 0; i = 32\'h80000000; v[i-:8] = 0; $display("%b", v);',
                     "reg [7:0] v; reg [7:0] m[3:10]; reg [3:0] x; integer i;"), 0,
     r"^x x x\n101x xx10 01xx\nxxxxxxxx xxxxxxxx xxxxxxxx\n00100111\nxxxxxxxx\n00100111$"),
    # text that ends early
    ("comment", "module t; /*", 1, "VA0003.*unterminated block comment"),
    ("string", 'module t; initial $display("abc', 1, "VA0002.*unterminated string"),
    ("zero_byte", 'module t; initial $display("a\0b"); endmodule\n', 1, "VA0002"),
    ("identifier_ok", main("$display(1);", "reg " + "a" * 3000000 + ";"), 0, r"^ +1$"),
    ("long_line_ok", "module t; wire [0:0] " + ",".join(f"w{i}" for i in range(20001)) + "; assign w0 = 1; " + lines_of(20000, lambda i: f"assign w{i+1} = ~w{i}; ") + ' initial #1 $display("%b", w20000); endmodule\n', 0, r"^1$"),
]

def limit(seconds, megabytes):
    """In the child, so that no source can take the machine's memory. A sanitized program reserves
    terabytes of addresses: megabytes is 0 for it, and its own limit holds (ASAN_OPTIONS)."""
    import resource
    resource.setrlimit(resource.RLIMIT_CPU, (seconds, seconds + 5))
    if megabytes:
        resource.setrlimit(resource.RLIMIT_AS, (megabytes << 20, megabytes << 20))

def run(command, where, seconds, megabytes):
    began = time.time()
    with open(os.path.join(where, "out"), "w+b") as out:
        p = subprocess.Popen(command, cwd=where, stdin=subprocess.DEVNULL, stdout=out, stderr=subprocess.STDOUT, preexec_fn=lambda: limit(seconds, megabytes))
        _, status, used = os.wait4(p.pid, 0)
        p.returncode = os.waitstatus_to_exitcode(status)
        size = out.tell()
        out.seek(0)
        return p.returncode, out.read(1 << 22).decode(errors="replace"), size, used.ru_maxrss / 1024, time.time() - began

def cli():
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument("--vamsc", required=True)
    a.add_argument("--filter", default="")
    a.add_argument("--skip", default="$.", help="a regular expression: these names are left out")
    a.add_argument("--programs", action="store_true")
    a.add_argument("--seconds", type=int, default=60, help="of processor time, for one source")
    a.add_argument("--megabytes", type=int, default=1200, help="of memory, for one source")
    a.add_argument("--sanitized", action="store_true", help="vamsc is a sanitizer build")
    o = a.parse_args()
    os.environ["ASAN_OPTIONS"] = os.environ.get("ASAN_OPTIONS", "") + f":hard_rss_limit_mb={2 * o.megabytes}"
    addresses = 0 if o.sanitized else o.megabytes + 1500   # 512 MB of stack, and the libraries
    vamsc, bad, done = os.path.abspath(o.vamsc), 0, 0
    for name, source, status, expected, *more in CASES:
        if o.filter not in name or re.search(o.skip, name):
            continue
        file = name if "." in name else name + ".v"
        with tempfile.TemporaryDirectory(prefix="vamsc-hostile-") as where:
            with open(os.path.join(where, file), "w", newline="") as f:
                f.write(source)
            for other, text in (more[0] if more else {}).items():
                with open(os.path.join(where, other), "w") as f:
                    f.write(text)
            base = [vamsc, "-w", "--no-cache", "--color=never"]
            runs = [("--run", [base + ["--run", file]])]
            if o.programs and status in (0, 3) and file.endswith((".v", ".va")):
                level = ["-O0"] if file.endswith(".v") else []
                runs.append(("program", [base + ["--emit=exe", *level, "-o", "program", file], ["./program"]]))
            for route, commands in runs:
                for command in commands:
                    code, text, size, memory, seconds = run(command, where, o.seconds, addresses)
                    last = command is commands[-1]
                    why = []
                    if last and (code != status if status is not None else code <= 0 or code > 3):
                        why.append(f"exit status {code}, not {status}")
                    elif not last and code != 0:
                        why.append(f"the program does not compile (status {code})")
                    if last and not re.search(expected, text, re.M):
                        why.append(f"no `{expected}`")
                    if size > 1 << 20:
                        why.append(f"{size >> 20} MB of output")
                    if memory > o.megabytes * (2 if o.sanitized else 1):
                        why.append(f"{memory:.0f} MB of memory")
                    done += 1
                    if why:
                        bad += 1
                        print(f"FAIL {name} ({route}): {'; '.join(why)}\n     " + "\n     ".join(l[:200] for l in text.splitlines()[:6]))
                        break
                    if os.environ.get("VERBOSE"):
                        print(f"  {name:24} {route:8} {seconds:5.1f} s {memory:6.0f} MB")
    print(f"hostile sources: {done} runs, {bad} bad")
    return 1 if bad else 0

if __name__ == "__main__":
    sys.exit(cli())
