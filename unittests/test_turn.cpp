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
       "  always @(negedge q) #3 sum <= sum ^ 8'h55;\nendmodule\n"}};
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
  const std::string user = (dir / "user.cpp").string();
  std::ofstream(user) << "#include <cstdio>\n#include <memory>\n#include <regex>\n#include <sstream>\n"
                         "static const auto said = [] {\n"
                         "  std::ostringstream s; s << *std::make_shared<double>(2.5) << std::regex_match(\"a1\", "
                         "std::regex(\"[a-z]\\\\d\"));\n"
                         "  return std::puts(s.str().c_str());\n}();\n";
  for (const std::string flags : {"", "-static-libstdc++ -static-libgcc "}) {
    CHECK_EQ(run("cc -std=c11 -O1 -Iruntime -c -o '" + program + ".o' " + host.string() + " && c++ " + flags + "-o '" +
                     program + "' '" + user + "' '" + program + ".o'" + objects + " '" + library.string() +
                     "' -lm -lpthread",
                 linker),
             0);
    CHECK_EQ(linker, std::string());
    CHECK_EQ(run("'" + program + "'", text), 0);
    CHECK(text.starts_with("2.51\n") && text.contains("2000 instances on 8 threads: as one by one"));
  }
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
  CHECK(make("m.vams", "module m; wire a; assign a = 1; endmodule\n", {"--emit=core", "--digital"}, out)
            .contains("error[VA0902]"));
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
