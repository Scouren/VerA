// The digital file of --emit=core (docs/core-mixed.md), in the hands of a C program: tests/host/turn_host.c has the circuits.
#include "helpers.h"

#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <unistd.h>

#include "../runtime/vams_core.h"
#include "vams/backend/codegen.h"

using namespace vams;

TEST(a_c_host_drives_digital_files) {
  namespace fs = std::filesystem;
  const fs::path library = fs::path(VAMS_CONTRACT_HOST).parent_path() / "libvamscore.a",
                 host = "tests/host/turn_host.c";
  if (!fs::exists(library) || !fs::exists(host)) {
    std::fprintf(stderr, "    skipped: no %s or no %s\n", library.c_str(), host.c_str());
    return;
  }
  const std::pair<const char*, const char*> designs[] = {
      {"adder", "module add(input a, input b, input cin, output [1:0] s); assign s = a + b + cin; endmodule\n"},
      {"toggle",
       "`timescale 1ns/1ps\nmodule tff(input clk, output reg q); initial q = 1'b0; always @(posedge clk) q <= ~q; "
       "endmodule\n"},
      {"pulse",
       "`timescale 1ns/1ps\nmodule once(output reg y); initial begin y = 1'b0; #10 y = 1'b1; #50 y = 1'b0; end "
       "endmodule\n"},
      {"count",
       "`timescale 1ns/1ps\nmodule count(input clk, input [7:0] d, output reg q, output reg [7:0] sum);\n"
       "  initial begin q = 0; sum = 0; end\n"
       "  always @(posedge clk) begin q <= ~q; sum <= sum + d; $display(\"%m %0t %b %d\", $time, q, sum); end\n"
       "  always @(negedge q) #3 sum <= sum ^ 8'h55;\nendmodule\n"},
      {"big",
       "module big(input clk, output reg q); reg [63:0] m [0:999999];\n"
       "  initial begin q = 0; m[5] = 1; end always @(posedge clk) q <= ~q ^ m[5][1]; endmodule\n"},
      {"memory", R"(`timescale 1ns/1ps
module memory(input clk, input [7:0] d, output reg q, output reg [7:0] sum);
  reg [199:0] big; wire [199:0] b; reg [7:0] m [0:63]; integer i, n; event e;
  assign b = big * 3 ^ {25{sum}};
  function automatic integer fib(input integer k); fib = k < 2 ? k : fib(k - 1) + fib(k - 2); endfunction
  task automatic say(input [199:0] v, input integer k); begin #1 $display("%m %0t %h %0d %s", $time, v, k, v[63:0]); end
  endtask
  initial begin q = 0; sum = 0; big = 200'hdeadbeef; n = 0; end
  always @(posedge clk) begin
    q <= ~q; sum <= sum + d; n = n + 1; big <= {big[190:0], big[199:191]} + b;
    for (i = 0; i < 64; i = i + 1) m[i] <= #(i) sum + i;
    fork say(big, fib(n + 5)); say(b, n); join
    -> e; $strobe("strobe %b", big);
  end
  always @(e) $sformat(big[63:0], "%0d", m[n % 64]);
  initial $monitor("monitor %0t %d", $time, sum);
endmodule
)"}};
  const fs::path dir = fs::temp_directory_path() / ("vera_turn_" + std::to_string(getpid()));
  fs::create_directories(dir);
  std::string objects;
  for (const auto& [name, source] : designs) {
    const std::string in = (dir / name).string() + ".v", text = (dir / name).string() + ".ll";
    std::ofstream(in) << source;
    std::string out, err;
    CHECK_EQ(runCompiler(parseArgs(std::vector<std::string>{"--emit=core", "--digital", "--name=" + std::string(name),
                                                            "-o", text, in})
                             .value(),
                         out, err),
             0);
    CHECK_EQ(err, std::string());
    std::ifstream ir(text);
    std::string error;
    const std::string object =
        coreObject(std::string((std::istreambuf_iterator<char>(ir)), std::istreambuf_iterator<char>()),
                   *resolveTarget(CodegenOptions{}), 2, error);
    CHECK_EQ(error, std::string());
    std::ofstream(dir / (std::string(name) + ".o"), std::ios::binary) << object;
    objects += " '" + (dir / name).string() + ".o'";
  }
  const std::string program = (dir / "host").string(), said = (dir / "said").string();
  const auto run = [&](const std::string& command, std::string& text) {
    const int status = std::system((command + " > '" + said + "' 2>&1").c_str());
    std::ifstream lines(said);
    text.assign(std::istreambuf_iterator<char>(lines), std::istreambuf_iterator<char>());
    return status;
  };
  std::string linker, text;
  CHECK_EQ(run("cc -std=c11 -O1 -Iruntime -o '" + program + "' " + host.string() + objects + " '" + library.string() +
                   "' -lm -lpthread",
               linker),
           0);
  CHECK_EQ(linker, std::string());  // (a linker that finds the unwinder's tables damaged says so, and links)
  const int status = run("'" + program + "'", text);
  if (status) std::fputs(text.c_str(), stderr);
  CHECK_EQ(status, 0);
  CHECK(text.contains("2000 instances on 8 threads: as one by one"));

  // A simulator in C++, with a C++ library of its own in it: the one of libvamscore.a is not to be seen.
  std::vector<std::string> linkers{""};
  if (std::system("command -v ld.lld > /dev/null") == 0) linkers.push_back("-fuse-ld=lld ");
  for (const std::string& with : linkers)
    for (const std::string flags : {"", "-static-libstdc++ -static-libgcc "}) {
      CHECK_EQ(run("c++ -std=c++17 -O1 -Iruntime " + with + flags + "-o '" + program + "' tests/host/turn_cxx.cpp '" +
                       (dir / "big.o").string() + "' '" + library.string() + "' -lm",
                   linker),
               0);
      CHECK_EQ(linker, std::string());
      CHECK_EQ(run("'" + program + "'", text), 0);
      CHECK_EQ(text, std::string("2.5 1 an exception of the host: and the library's, beside it\n"));
    }

  // Where memory ends, `open` says null and `turn` FAILED, whichever allocation it is, and `close` gives everything back.
  CHECK_EQ(run("cc -std=c11 -O1 -Iruntime -o '" + program + "' tests/host/turn_memory.c '" +
                   (dir / "memory.o").string() + "' '" + library.string() +
                   "' -lm -Wl,--wrap=malloc,--wrap=realloc,--wrap=free,--wrap=posix_memalign,--wrap=aligned_alloc",
               linker),
           0);
  CHECK_EQ(linker, std::string());
  CHECK_EQ(run("'" + program + "' 100", text), 0);
  CHECK(text.contains("open answered null, turn FAILED: both; whole 0, wrong 0, something left 0\n"));

  CHECK_EQ(run("nm --defined-only -g '" + library.string() +
                   "' | grep -vE '^$|:$| [TR] (vd_|vams_turn|_ZN4vams3dig10ProgramAbi)'",
               text),
           256);  // grep has found none
  CHECK_EQ(text, std::string());

  // A library of it that lld makes alone, as a simulator without a compiler does: when it is closed it is gone, and nothing
  // of it is left for exit().
  if (!findLld().empty()) {
    std::ifstream in(dir / "count.o", std::ios::binary);
    const std::string object{std::istreambuf_iterator<char>(in), {}}, file = (dir / "count.so").string();
    std::vector<std::string> flags{"-shared", "--eh-frame-hdr", "-z", "defs", library.string()};
    for (const char* name : {"exit", "fmod", "__tls_get_addr"}) {  // libc, libm and the loader
      Dl_info at{};
      CHECK(dladdr(dlsym(RTLD_DEFAULT, name), &at) != 0);
      flags.push_back(at.dli_fname);
    }
    const auto linked = linkWithLld({&object, 1}, flags);
    if (!linked) return ut::fail(__FILE__, __LINE__, linked.error());
    std::ofstream(file, std::ios::binary) << *linked;
    void* const loaded = dlopen(file.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!loaded) return ut::fail(__FILE__, __LINE__, dlerror());
    const auto open = reinterpret_cast<vams_core_open*>(dlsym(loaded, "vera_v16_count__open"));
    const auto close = reinterpret_cast<vams_core_close*>(dlsym(loaded, "vera_v16_count__close"));
    void* const instance = open ? open(nullptr) : nullptr;
    CHECK(instance && close);
    if (instance && close) close(instance);
    dlclose(loaded);
    CHECK(!dlopen(file.c_str(), RTLD_NOW | RTLD_NOLOAD));
  }
  fs::remove_all(dir);
}

// What an instance in a simulator cannot have, and what is no digital file at all.
TEST(a_digital_file_refuses_by_name) {
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() / ("vera_turn_no_" + std::to_string(getpid()));
  fs::create_directories(dir);
  const auto make = [&](const std::string& file, const std::string& source, std::vector<std::string> args,
                        std::string& out) {
    std::ofstream(dir / file) << source;
    std::string err;
    args.push_back((dir / file).string());
    const auto options = parseArgs(args);
    if (!options) return options.error();
    runCompiler(*options, out, err);
    return err;
  };
  const std::pair<const char*, const char*> refused[] = {
      {"inout p", "the inout port `p`"},
      {"output reg p); integer f; initial f = $fopen(\"x\"", "a file that the design opens or reads"},
      {"output reg p); initial $dumpvars(0", "a value change dump"},
      {"output reg p); initial $reset(1", "$reset"},
      {"output reg p); initial $save(\"x\"", "$save or $restart"}};
  std::string out;
  for (const auto& [body, said] : refused)
    CHECK(make("m.v", "module m(" + std::string(body) + "); endmodule\n", {"--emit=core", "--digital"}, out)
              .contains(said));
  CHECK_EQ(out, std::string());
  CHECK(make("m.v", "module m(input a); endmodule\n", {"--emit=core"}, out).contains("--emit=core --digital"));
  CHECK(make("m.va",
             "`include \"disciplines.vams\"\nmodule m(a); inout a; electrical a; analog I(a) <+ V(a); endmodule\n",
             {"-I", "stdlib", "--emit=core", "--digital"}, out)
            .contains("it has no digital half"));
  CHECK(make("m.v", "module m(input a); endmodule\n", {"--emit=core", "--digital", "--values"}, out)
            .contains("make an object each"));

  const std::string rule = (dir / "m.d").string(), text = (dir / "m.ll").string();
  std::ofstream(dir / "width.vh") << "`define W 4\n";
  CHECK_EQ(make("m.v", "`include \"width.vh\"\nmodule m(output [`W-1:0] q); assign q = 1; endmodule\n",
                {"--emit=core", "--digital", "--depfile=" + rule, "-o", text}, out),
           std::string());
  std::ifstream d(rule);
  const std::string files((std::istreambuf_iterator<char>(d)), std::istreambuf_iterator<char>());
  CHECK(files.contains("m.v") && files.contains("width.vh") && files.starts_with(text + ":"));
  fs::remove_all(dir);
}

// What the halves of a mixed design are for a simulator: fields, states, and the lists that say which of them stand where.
TEST(a_mixed_design_has_a_device_and_a_digital_file) {
  namespace fs = std::filesystem;
  const fs::path library = fs::path(VAMS_CONTRACT_HOST).parent_path() / "libvamscore.a",
                 host = "tests/host/mixed_host.c";
  const fs::path dir = fs::temp_directory_path() / ("vera_mixed_" + std::to_string(getpid()));
  fs::create_directories(dir);
  const auto text = [&](const std::string& source, std::vector<std::string> args, std::string& err) {
    std::ofstream(dir / "m.vams") << "`timescale 1ns/1ps\n`include \"disciplines.vams\"\n" << source;
    std::string out;
    args.insert(args.end(), {"-w", "-I", "stdlib", "--emit=core", "--name=dut", (dir / "m.vams").string()});
    runCompiler(parseArgs(args).value(), out, err);
    return out;
  };
  std::string err;
  // An x in a solution is an error of the run, if nobody has looked whether it is one (LRM 7.3.2).
  const std::string asks =
      "module m; electrical a; reg [3:0] d; real c; analog begin V(a) <+ d; c = 1; V(a) <+ c * ddt(V(a)); end\n"
      "  initial #1 d = 4'b01x0; initial #2 d = 4; endmodule\n";
  const std::string device = text(asks, {}, err), digital = text(asks, {"--digital"}, err),
                    messages = text(asks, {"--messages"}, err);
  CHECK_EQ(err, std::string());
  CHECK(device.contains("@vera_v16_dut__layout = constant %core.layout { i32 16,"));
  CHECK(digital.contains("@vera_v16_dut__digital = constant"));
  CHECK(digital.contains("m.d[3:0]"));
  if (fs::exists(library) && fs::exists(host)) {
    std::string objects, error;
    for (const auto& [name, ir] : {std::pair{"a", &device}, {"d", &digital}, {"s", &messages}}) {
      std::ofstream(dir / (std::string(name) + ".o"), std::ios::binary)
          << coreObject(*ir, *resolveTarget(CodegenOptions{}), 1, error);
      objects += " '" + (dir / name).string() + ".o'";
    }
    CHECK_EQ(error, std::string());
    CHECK_EQ(std::system(("cc -std=c11 -O1 -Iruntime -o '" + (dir / "host").string() + "' " + host.string() + objects +
                          " '" + library.string() + "' -lm")
                             .c_str()),
             0);
    CHECK(std::system(("'" + (dir / "host").string() + "' 3e-9 1e-9 > '" + (dir / "said").string() + "'").c_str()) !=
          0);
    std::ifstream said(dir / "said");
    const std::string line((std::istreambuf_iterator<char>(said)), std::istreambuf_iterator<char>());
    CHECK_EQ(line, "host: an x or z is used at 0\n");
  }
  // Without a digital half a device is what it was, and a design without an analog half has pins.
  CHECK(text("module m(p); inout p; electrical p; analog I(p) <+ V(p); endmodule\n", {}, err)
            .contains("@vera_v15_dut__layout"));
  CHECK(text("module m(input a, output b); assign b = !a; endmodule\n", {"--digital"}, err)
            .contains("@vera_v16_dut__digital"));
  CHECK_EQ(err, std::string());
  text("module m; electrical a; string s; analog begin V(a) <+ s == \"on\"; end initial s = \"on\"; endmodule\n", {},
       err);
  CHECK(err.contains("error[VA0908]") && err.contains("a string goes from one half of it to the other"));
  fs::remove_all(dir);
}
