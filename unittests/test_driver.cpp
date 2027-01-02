// driver/: option parsing, language selection, exit codes, threads, incremental sessions.
#include "helpers.h"

#include <dlfcn.h>
#include <sys/resource.h>

#include <atomic>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <thread>
#include <unistd.h>

using namespace vams;
namespace fs = std::filesystem;

static Options parse(std::vector<std::string> args, std::string_view argv0 = "vera") {
  auto o = parseArgs(args, argv0);
  CHECK(o.has_value());
  return o ? *o : Options{};
}

TEST(language_comes_from_extension_x_flag_or_alias) {
  CHECK(languageFor(parse({"a.v"}), "a.v") == Language::Verilog);
  CHECK(languageFor(parse({"a.va"}), "a.va") == Language::VerilogA);
  CHECK(languageFor(parse({"a.vams"}), "a.vams") == Language::VerilogAMS);
  CHECK(languageFor(parse({"a.txt"}), "a.txt") == Language::VerilogAMS);                  // unknown: the superset
  CHECK(languageFor(parse({"-x", "verilog", "a.vams"}), "a.vams") == Language::Verilog);  // -x wins
  CHECK(languageFor(parse({"-xverilog-a", "a.v"}), "a.v") == Language::VerilogA);
  CHECK(languageFor(parse({"a.vams"}, "/usr/bin/vlogc"), "a.vams") == Language::Verilog);  // gcc/g++-style alias
  CHECK(languageFor(parse({"a.vams"}, "vac"), "a.vams") == Language::VerilogA);
  CHECK(!parseArgs(std::vector<std::string>{"-x", "vhdl", "a.v"}).has_value());
}

TEST(options_parse_in_every_spelling) {
  Options o = parse({"-Iinc", "-I", "inc2", "-DA=1", "-D", "B", "--dump=ast", "--error-format", "json", "-j4",
                     "--passes=simplify,dce", "f.va"});
  CHECK_EQ(o.includeDirs.size(), size_t(2));
  CHECK_EQ(o.defines[0], std::string("A=1"));
  CHECK(o.stopAfter == Stage::Parse);  // --dump implies the stage
  CHECK(o.errorFormat == ErrorFormat::Json);
  CHECK_EQ(o.jobs, 4u);
  CHECK_EQ(o.passes.passes.size(), size_t(2));
  for (const char* bad : {"--dump=nope", "--stop-after=nope", "--passes=nope", "--color=pink", "--frobnicate", "-I"})
    CHECK(!parseArgs(std::vector<std::string>{bad}).has_value());
}

static int run(std::vector<std::string> args, const std::string& text, std::string* out = nullptr,
               std::string* err = nullptr) {
  Options o = parse(std::move(args));
  o.hasSourceText = true;
  o.sourceText = text;
  std::string so, se;
  int code = runCompiler(o, so, se);
  if (out) *out = so;
  if (err) *err = se;
  return code;
}

TEST(exit_codes) {
  CHECK_EQ(run({"ok.v"}, "module m; endmodule\n"), 0);
  CHECK_EQ(run({"bad.v"}, "module m; real x endmodule\n"), 1);
  std::string out, err;
  Options none;
  CHECK_EQ(runCompiler(none, out, err), 2);  // no input
  Options missing = parse({"/no/such/file.va"});
  CHECK_EQ(runCompiler(missing, out, err), 1);
  CHECK(err.find("VA1001") != std::string::npos);
}

TEST(an_output_that_cannot_be_written_is_an_error) {
  const std::string kWire = "module m(a, y); input a; output y; wire a, y; assign y = a; endmodule\n";
  std::string err;
  for (const char* output : {"/no/such/directory/m", "/"})
    for (const char* kind : {"--emit=rtlil", "--emit=shared", "--dump=ast"}) {
      CHECK_EQ(run({kind, "-o", output, "m.v"}, kWire, nullptr, &err), 2);
      CHECK(err.find("cannot write") != std::string::npos);
    }
  if (std::filesystem::exists("/dev/full"))  // opens, and refuses what is written to it
    CHECK_EQ(run({"--emit=rtlil", "-o", "/dev/full", "m.v"}, kWire), 2);
}

// --depfile names every file that an output is made of, the shape of a kernel too, by a rule that make reads.
TEST(a_depfile_names_what_an_output_is_made_of) {
  const fs::path dir = fs::temp_directory_path() / ("vera-ut-dep-" + std::to_string(getpid()));
  fs::create_directories(dir / "with space");
  const std::string source = dir / "m.va", inner = dir / "with space" / "inner.va", deep = dir / "deep.va",
                    shape = dir / "s.shape", out_ = dir / "m.ll", rule = dir / "m.d";
  std::ofstream(source) << "`include \"inner.va\"\nmodule m(a, c); inout a, c; electrical a, c; parameter real g = `G; "
                           "analog I(a, c) <+ g * V(a, c); endmodule\n";
  std::ofstream(inner) << "nature V access = V; units = \"V\"; abstol = 1e-6; endnature\nnature I access = I; units = "
                          "\"A\"; abstol = 1e-12; endnature\n"
                          "discipline electrical potential V; flow I; enddiscipline\n`include \"deep.va\"\n";
  std::ofstream(deep) << "`define G 1e-3\n";
  std::ofstream(shape) << "model m\nkernel k\nflags\ncard\ntemperature 300\n";
  std::string out, err;
  auto made = [&](std::vector<std::string> args) {
    for (const std::string& more :
         {std::string("--emit=core"), "--depfile=" + rule, "-I" + (dir / "with space").string(),
          std::string("-I") + dir.string(), std::string("-o"), out_, source})
      args.push_back(more);
    CHECK_EQ(runCompiler(*parseArgs(args), out, err), 0);
    std::ifstream file(rule);
    return std::string(std::istreambuf_iterator<char>(file), {});
  };
  const std::string plain = made({}), kernel = made({"--shape=" + shape});
  CHECK(plain.starts_with(out_ + ": "));
  for (const std::string& path : {source, (dir / "with\\ space").string() + "/inner.va", deep}) {
    CHECK(plain.contains(path) && kernel.contains(path));
  }
  CHECK(!plain.contains(shape) && kernel.contains(shape));
  CHECK(!parseArgs(std::vector<std::string>{"--emit=core", "--depfile=x.d", "m.va"}));
  fs::remove_all(dir);
}

TEST(an_input_is_never_overwritten) {
  const std::filesystem::path source =
      std::filesystem::temp_directory_path() / ("vera_input_" + std::to_string(getpid()) + ".v");
  std::ofstream(source) << "module m; endmodule\n";
  std::string out, err;
  CHECK_EQ(runCompiler(parse({"--emit=rtlil", "-o", source.string(), source.string()}), out, err), 2);
  std::ifstream after(source);
  std::string line;
  CHECK(std::getline(after, line) && line == "module m; endmodule");
  std::filesystem::remove(source);
}

TEST(an_output_is_whole_at_any_time) {
  const fs::path dir = fs::temp_directory_path() / ("vera \u00fc out " + std::to_string(getpid()));
  fs::create_directories(dir);
  const std::string path = (dir / "x y.so").string();
  auto text = [&] {
    std::ifstream file(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(file), {});
  };
  // Two that write the same file at once: who reads it finds the one or the other.
  const std::string one(300000, 'a'), two(200000, 'b');
  CHECK(writeOutput(path, one, true).has_value());
  std::atomic<int> writing = 2;
  auto write = [&](const std::string& bytes) {
    for (int k = 0; k < 200; ++k) CHECK(writeOutput(path, bytes, true).has_value());
    --writing;
  };
  std::thread first(write, std::cref(one)), second(write, std::cref(two));
  size_t torn = 0;
  while (writing != 0) {
    const std::string now = text();
    torn += now != one && now != two;
  }
  first.join(), second.join();
  CHECK_EQ(torn, size_t(0));
  // No room: the old one stays, nothing is left beside it, and the message says why.
  CHECK(writeOutput(path, one, false).has_value());
  rlimit before{};
  getrlimit(RLIMIT_FSIZE, &before);
  const rlimit small{100000, before.rlim_max};
  const auto handler = signal(SIGXFSZ, SIG_IGN);
  setrlimit(RLIMIT_FSIZE, &small);
  const auto full = writeOutput(path, two, false);
  setrlimit(RLIMIT_FSIZE, &before);
  signal(SIGXFSZ, handler);
  CHECK(!full && full.error().contains(path) && full.error().contains(std::strerror(EFBIG)));
  CHECK(text() == one);
  CHECK_EQ(std::distance(fs::directory_iterator(dir), fs::directory_iterator()), 1);
  // What is no file of its own is written to, not replaced.
  const std::string link = (dir / "link").string();
  fs::create_symlink(path, link);
  CHECK(writeOutput(link, two, false).has_value());
  CHECK(fs::is_symlink(link) && text() == two);
  // ... but of a link to a program the file behind it is replaced: who has the old one open, or runs it, keeps it.
  std::ifstream old(path, std::ios::binary);
  CHECK(writeOutput(link, one, true).has_value());
  CHECK(fs::is_symlink(link) && text() == one);
  CHECK(std::string(std::istreambuf_iterator<char>(old), {}) == two);
  CHECK(!writeOutput("/dev/full", two, false) && fs::is_character_file("/dev/full"));
  fs::remove_all(dir);
}

// (a test is a process of its own: what it sets in the environment is nobody else's)
TEST(a_temporary_folder_that_is_not_there_is_named) {
  const fs::path dir = fs::temp_directory_path() / ("vera-ut-tmpdir-" + std::to_string(getpid()));
  fs::create_directories(dir);
  const std::string source = dir / "m.va", none = dir / "none";
  std::ofstream(source) << kPrelude
                        << "module m(a, c); inout a, c; electrical a, c; analog I(a, c) <+ V(a, c); endmodule\n";
  setenv("TMPDIR", none.c_str(), 1);
  for (const std::vector<std::string>& kind :
       {std::vector<std::string>{"--emit=core", "--shared", "--target-cpu=native"},
        {"--emit=exe", "--no-cache"},
        {"--emit=osdi", "--no-cache"},
        {"--emit=shared", "--no-cache"}}) {
    std::vector<std::string> args = kind;
    args.insert(args.end(), {"--color=never", "-o", (dir / "out").string(), source});
    std::string out, err;
    CHECK(runCompiler(parse(args), out, err) != 0);
    CHECK(err.contains("`" + none + "`") && err.contains("$TMPDIR") && err.contains(std::strerror(ENOENT)));
    CHECK(!fs::exists(dir / "out"));
  }
  fs::remove_all(dir);
}

// Where the disk is full the system ends lld with a signal, and nothing that it has written says so.
TEST(a_link_without_room_says_so) {
  const fs::path dir = fs::temp_directory_path() / ("vera-ut-room-" + std::to_string(getpid()));
  fs::create_directories(dir);
  const std::string lld = dir / "ld.lld";
  std::ofstream(lld) << "#!/bin/sh\nkill -BUS $$\n";
  fs::permissions(lld, fs::perms::owner_all);
  setenv("VERA_LD_LLD", lld.c_str(), 1);
  const std::string object = "an object";
  const auto linked = linkWithLld({&object, 1}, {"-shared"});
  CHECK(!linked && linked.error().contains("no room") && linked.error().contains("$TMPDIR"));
  fs::remove_all(dir);
}

TEST(a_core_library_is_asked_for_in_full) {
  auto refusal = [](std::vector<std::string> more) {
    more.insert(more.end(), {"--shared", "m.va"});
    const auto o = parseArgs(more);
    return o ? std::string() : o.error();
  };
  CHECK_EQ(refusal({"--emit=core", "--target-cpu=x86-64-v3", "-o", "m.so", "--values", "--messages"}), std::string());
  CHECK(refusal({"--emit=core", "-o", "m.so"}).contains("--target-cpu"));  // never this machine's without being told
  CHECK(refusal({"--emit=core", "--target-cpu=native"}).contains("-o"));
  CHECK(refusal({"--emit=core", "--target-cpu=native", "-o", "m.so", "--shape=s"}).contains("--shape"));
  CHECK(refusal({"--emit=core", "--target-cpu=native", "-o", "m.so", "n.va"}).contains("one source"));
  CHECK(refusal({"--emit=shared", "--target-cpu=native", "-o", "m.so"}).contains("--emit=core"));
  CHECK(!parseArgs(std::vector<std::string>{"--emit=core", "--values", "--messages", "m.va"}));
}

TEST(a_processor_is_named_with_its_features) {
  auto target = [](const std::string& cpu) {
    CodegenOptions o;
    o.cpu = cpu;
    return *resolveTarget(o);
  };
#ifdef __x86_64__
  const TargetInfo v3 = target("x86-64-v3"), no = target("x86-64-v3,-fma,-avx2"),
                   more = target("x86-64-v3,+avx512f,+avx512dq,+avx512vl");
  CHECK(v3.cpu == "x86-64-v3" && v3.features.empty() && v3.fma && v3.avx2 && !v3.avx512 && v3.vectorWidth == 4);
  CHECK(no.cpu == "x86-64-v3" && no.features == "-fma,-avx2" && !no.fma && !no.avx2 && no.vectorWidth == 2);
  CHECK(more.avx512 && more.vectorWidth == 8);
#endif
  CHECK(target("").cpu == target("native").cpu && target("native").cpu != "native");
  CHECK(target("native,-fma").features.ends_with(",-fma"));
  // LLVM only warns of a name that it does not know, and then ends the process or compiles for the plainest one.
  auto refusal = [](const std::string& cpu) {
    CodegenOptions o;
    o.cpu = cpu;
    return targetError(o);
  };
  const std::string own = target("native").cpu;
  CHECK_EQ(refusal(own + "," + target("native").features), std::string());  // all that this machine has and lacks
  for (const std::string& good : {std::string(), std::string("native"), own, std::string("generic")})
    CHECK_EQ(refusal(good), std::string());
  CHECK(refusal("x86_64_v3").contains("no processor `x86_64_v3`"));
  CHECK(refusal(own + ",+nonsense").contains("no feature `+nonsense`"));
#ifdef __x86_64__
  // ... and one that cannot carry the code ended it too, or got wrong code.
  for (const std::string cpu : {"i686", "x86-64-v3,-sse2", "x86-64-v3,-sse", "x86-64-v3,-64bit"})
    CHECK(refusal(cpu).contains("--target-cpu=" + cpu + ":") && refusal(cpu).contains("64 bits and SSE2"));
  for (const std::string cpu : {"k8", "x86-64-v3,-avx", "x86-64,-sse2,+fma"}) CHECK_EQ(refusal(cpu), std::string());
#endif
  std::string out, err;
  CHECK_EQ(runCompiler(parse({"--emit=core", "--target-cpu=x86_64_v3", "m.va"}), out, err), 2);
  CHECK(err.contains("`x86_64_v3`"));
}

TEST(option_values_are_checked) {
  for (const char* bad : {"-jabc", "-j-3", "-j", "-j100000", "--error-limit=abc", "--error-limit=", "--vector-width=3",
                          "--vector-width=4x", "--target-cpu=x86-64-v3,avx512f", "--target-cpu=x86-64-v3,+",
                          "--codegen-units=-1", "--cache-size=1GB", "--param=r", "--param=r=4k"})
    CHECK(!parseArgs(std::vector<std::string>{bad, "f.va"}).has_value());
  CHECK_EQ(parse({"-j", "0", "--vector-width", "8", "--tolerance", "reltol=1e-4", "--run", "f.va"}).runTolerance,
           std::string("reltol=1e-4"));
}

TEST(options_that_contradict_each_other_are_refused) {
  using Args = std::vector<std::string>;
  for (const Args& bad : {Args{"--run", "--emit=exe"}, Args{"--dump=amir", "--emit=shared"},
                          Args{"--stop-after=parse", "--emit=exe"}, Args{"--dump=ast", "--run"}, Args{"--param=r=1"},
                          Args{"--tolerance=reltol=1"}, Args{"-o", "out"}, Args{"--run", "-o", "out"}})
    CHECK(!parseArgs(bad).has_value());
}

TEST(options_that_do_not_fit_the_inputs_are_refused) {
  const std::string kVerilog = "module m; endmodule\n";
  std::string err;
  CHECK_EQ(run({"--run", "--param", "n=1", "m.v"}, kVerilog, nullptr, &err), 2);
  CHECK(err.find("defparam") != std::string::npos);
  CHECK_EQ(run({"--run", "--tolerance", "reltol=1e-3", "m.v"}, kVerilog), 2);
  CHECK_EQ(run({"--gpu=nvptx64", "m.v"}, kVerilog), 2);
  CHECK_EQ(run({"--emit=exe", "--dump=llvm", "m.va"}, kVerilog, nullptr, &err), 2);
  CHECK_EQ(run({"--dump=llvm", "m.v"}, kVerilog, nullptr, &err), 2);
  CHECK(err.find("add --emit=exe") != std::string::npos);
  CHECK_EQ(run({"--run", "m.v", "n.va"}, kVerilog, nullptr, &err), 2);
  CHECK(err.find("-x verilog-ams") != std::string::npos);
  CHECK_EQ(run({"--run", "--vpi-testbench=/no/such/file.c", "m.va"}, kVerilog), 2);
  CHECK_EQ(run({"--eval=a=x", "m.va"},
               std::string(kPrelude) + "module m(a); inout a; electrical a; analog I(a) <+ V(a); endmodule\n"),
           2);
}

// $save, and $restart in another run: what was before the $save went by the first one's command line, what is behind it goes by this one's.
TEST(a_run_is_saved_and_goes_on_in_another_one) {
  const std::string at = (std::filesystem::temp_directory_path() / ("vera_save_" + std::to_string(getpid()))).string(),
                    words = at + ".hex", state = at + ".state";
  const std::string source = R"(module m;
  integer k = 0; reg [7:0] memory[0:1];
  always #10 k = k + memory[$reset_count];
  initial begin
    if ($test$plusargs("resume")) $restart(")" +
                             state + R"(");
    if ($test$plusargs("fast")) k = 100;
    $readmemh(")" + words + R"(", memory);
    #25 if ($reset_count == 0) $reset(1);
    #30 $display("before %0d", k);
    $save(")" + state + R"(");
    $display("%0t k %0d resets %0d fast %0d resume %0d", $time, k, $reset_count, $test$plusargs("fast"), $test$plusargs("resume"));
    #10 $finish(0);
  end
endmodule
)";
  std::ofstream(words) << "01 02\n";
  std::string out, err;
  CHECK_EQ(run({"--run", "+fast", "m.v"}, source, &out, &err), 0);
  CHECK_EQ(out, std::string("before 110\n55 k 110 resets 1 fast 1 resume 0\n"));
  out.clear();
  CHECK_EQ(run({"--run", "+resume", "m.v"}, source, &out, &err), 0);
  CHECK_EQ(out, std::string("55 k 110 resets 1 fast 0 resume 1\n"));
  std::ofstream(words) << "01 03\n";  // (the state has the memory, not the file that it came from)
  out.clear();
  CHECK_EQ(run({"--run", "+resume", "m.v"}, source, &out, &err), 0);
  CHECK_EQ(out, std::string("55 k 110 resets 1 fast 0 resume 1\n"));
  {
    std::fstream damaged(state, std::ios::in | std::ios::out | std::ios::binary);
    damaged.seekp(200), damaged.put('!');
  }
  CHECK_EQ(run({"--run", "+resume", "m.v"}, source, &out, &err), 3);
  CHECK(err.contains("is damaged"));
  CHECK_EQ(run({"--run", "+resume", "m.v"}, "module m; integer other; initial $restart(\"" + state + "\"); endmodule\n",
               &out, &err),
           3);
  CHECK(err.contains("another design"));
  CHECK_EQ(run({"--run", "m.v"}, "module m; initial $restart(\"" + words + "\"); endmodule\n", &out, &err), 3);
  CHECK(err.contains("no state that"));
  std::filesystem::remove(words), std::filesystem::remove(state);
}

// A released variable keeps the value of the force until its `always @(*)` block runs again (9.3.2): --run has to write down that it has not.
TEST(a_program_goes_on_from_a_state_of_run) {
  const std::string at =
                        (std::filesystem::temp_directory_path() / ("vera_resume_" + std::to_string(getpid()))).string(),
                    state = at + ".state";
  const std::string source = R"(module part(input c, input [7:0] a, output [7:0] q);
  reg [7:0] y, r;
  always @(*) y = a ^ 8'h0f;
  always @(posedge c) r <= r + y;
  initial r = 0;
  assign q = r;
endmodule
module m;
  reg c; reg [7:0] a; wire [7:0] q;
  part u(c, a, q);
  always #5 c = ~c;
  initial begin
    if ($test$plusargs("resume")) $restart(")" +
                             state + R"(");
    c = 0; a = 1;
    #50 force u.y = 3;
    #20 release u.y;
    #2 $save(")" + state + R"(");
    #100 $display("%0t y %0d q %0d", $time, u.y, q);
    $finish(0);
  end
endmodule
)";
  const std::string wanted = "172 y 3 q 106\n";
  std::string out, err;
  CHECK_EQ(run({"--run", "m.v"}, source, &out, &err), 0);
  CHECK_EQ(out, wanted);
  CHECK_EQ(run({"--emit=exe", "-o", at, "m.v"}, source, &out, &err), 0);
  out.clear();
  if (FILE* p = popen((at + " +resume").c_str(), "r")) {
    char text[256];
    out.assign(text, fread(text, 1, sizeof text, p));
    CHECK_EQ(pclose(p), 0);
  }
  CHECK_EQ(out, wanted);
  std::filesystem::remove(at), std::filesystem::remove(state);
}

// Where the run-time libraries have GCC's libraries beside them, as in a release, lld links alone.
TEST(programs_and_libraries_need_no_c_compiler) {
  if (findLld().empty()) return;
  const fs::path dir = fs::temp_directory_path() / ("vera_nocc_" + std::to_string(getpid()));
  fs::create_directories(dir);
  for (const auto& entry : fs::directory_iterator(fs::read_symlink("/proc/self/exe").parent_path()))
    if (entry.path().extension() == ".a" || entry.path().filename() == "lto")
      fs::create_symlink(entry.path(), dir / entry.path().filename());
  for (const std::string file : {"libstdc++.a", "libgcc.a", "libgcc_eh.a"}) {
    std::string at;
    if (FILE* p = popen(("cc -print-file-name=" + file).c_str(), "r")) {
      char text[4096];
      at.assign(text, fread(text, 1, sizeof text, p));
      pclose(p);
    }
    while (at.ends_with('\n')) at.pop_back();
    if (!at.starts_with('/')) return;  // no GCC here
    fs::create_symlink(at, dir / file);
  }
  setenv("PATH", "/nonexistent", 1);
  unsetenv("VERA_RUNTIME_DIR");  // it would go before --runtime-dir
  const std::string device = std::string(kPrelude) +
                             "module m(a, c); inout a, c; electrical a, c; analog begin\n"
                             "  I(a, c) <+ 1e-3 * absdelay(V(a, c), 1n); $strobe(\"%g\", V(a, c)); end endmodule\n";
  const std::string counter = "module m(input c, output reg [7:0] q); always @(posedge c) q <= q + 1; endmodule\n";
  const std::string library = (dir / "m.so").string(), runtime = "--runtime-dir=" + dir.string();
  std::string out, err;
  for (const auto& [emit, file, source, symbol] : {std::tuple{"--emit=osdi", "m.va", device, "OSDI_DESCRIPTORS"},
                                                   {"--emit=shared", "m.va", device, "vams_models"},
                                                   {"--emit=shared", "m.v", counter, "vams_models"}}) {
    CHECK_EQ(run({emit, runtime, "--no-cache", "-o", library, file}, source, &out, &err), 0);
    void* loaded = dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!loaded) return ut::fail(__FILE__, __LINE__, err + dlerror());
    CHECK(dlsym(loaded, symbol));
    dlclose(loaded);  // and nothing of it is left for exit()
    std::ifstream in(library, std::ios::binary);
    const std::string bytes{std::istreambuf_iterator<char>(in), {}};
    CHECK(bytes.contains("libc.so.6") && bytes.contains("libm.so.6") && !bytes.contains("libstdc++.so"));
  }
  // A program: what it prints goes through a pipe, and its end is its status.
  const std::string program = (dir / "p").string();
  for (const auto& [file, source, option, wanted, status] :
       {std::tuple{"p.v",
                   std::string("module m; integer i; initial begin for (i = 0; i < 3; i = i + 1) $write(\"%0d \", i);\n"
                               "  $finish(0); end endmodule\n"),
                   "", "0 1 2 ", 0},
        {"p.va", device, " --list", "", 0},
        {"p.va", device, " --no-such-option", "", 2}}) {
    CHECK_EQ(run({"--emit=exe", runtime, "--no-cache", "-o", program, file}, source, &out, &err), 0);
    std::string printed;
    int ended = -1;
    if (FILE* p = popen((program + option + " 2>&1").c_str(), "r")) {
      char text[4096];
      printed.assign(text, fread(text, 1, sizeof text, p));
      ended = pclose(p);
    }
    CHECK(!printed.empty() && printed.starts_with(wanted));
    CHECK_EQ(WIFEXITED(ended) ? WEXITSTATUS(ended) : -1, status);
  }
  fs::remove(dir / "libgcc_eh.a");  // an installation without them: the C compiler's work, as ever
  for (const char* emit : {"--emit=osdi", "--emit=exe"}) {
    CHECK_EQ(run({emit, runtime, "--no-cache", "-o", library, "m.va"}, device, &out, &err), 1);
    CHECK(err.contains("install a C compiler"));
  }
  fs::remove_all(dir);
}

// $finish ends the run within a time step, and a dump still shows that step (18.1). Logic that is evaluated for it alone runs to its end: not to
// the first of two values that an `always @*` block gives a variable.
TEST(a_dump_shows_the_step_of_finish_as_it_was) {
  const std::string at =
                        (std::filesystem::temp_directory_path() / ("vera_finish_" + std::to_string(getpid()))).string(),
                    dump = at + ".vcd";
  const std::string source =
      R"(module cell_t(input clk, input rst, input en, input [7:0] d, input [15:0] seed, output [31:0] q);
  reg signed [2:0] r0;
  reg [4:0] r2;
  reg [0:0] r3;
  reg signed [0:0] c0;
  wire signed [15:0] w0;
  wire [2:0] w1;
  always @* begin
      c0 = (((r3 >>> r0) > 16'h1) ? ($unsigned(w1) == (w1[w1] << r2)) : ((16'haf79 - en) * seed));
      c0 = (&(w1 ? 3'h4 : w0));
  end
  always @(posedge clk) begin
      if (rst) begin
      r0 <= seed;
      end
  end
  genvar j;
  generate for (j = 0; j < 16; j = j + 1) begin : b
  end endgenerate
endmodule
module top; initial begin $dumpfile(")" +
      dump + R"("); $dumpvars; end
  parameter N = 3;
  reg clk, rst, en;
  wire [31:0] q [0:N-1];
  genvar g;
  generate for (g = 0; g < N; g = g + 1) begin : u
    cell_t c(.clk(clk), .rst(rst), .en(en), .d(d), .seed(16'h1357 + 0), .q(q[g]));
  end endgenerate
  integer k, i, sel;
  initial begin
    clk = 0; en = 0; rst = 1;
    for (i = 0; i < 68; i = i + 1) begin sel = (sel + 1) % 3; #5 clk = ~clk; end
    $finish;
  end
endmodule
)";
  const auto dumped = [&] {
    std::ifstream in(dump);
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::filesystem::remove(dump);
    return text.substr(std::min(text.size(), text.find("$timescale")));
  };
  std::string out, err;
  CHECK_EQ(run({"--run", "m.v"}, source, &out, &err), 0);
  const std::string wanted = dumped();
  CHECK_EQ(run({"--emit=exe", "-o", at, "m.v"}, source, &out, &err), 0);
  CHECK_EQ(std::system((at + " > /dev/null 2>&1").c_str()), 0);
  CHECK(wanted.contains("#340"));
  CHECK_EQ(dumped(), wanted);
  std::filesystem::remove(at);
}

TEST(explain_and_help) {
  std::string out, err;
  CHECK_EQ(runCompiler(parse({"--explain", "VA0310"}), out, err), 0);
  CHECK(out.find("analog operator") != std::string::npos);
  CHECK_EQ(runCompiler(parse({"--explain=VA0000"}), out, err), 2);
  out.clear();
  CHECK_EQ(runCompiler(parse({"--help"}), out, err), 0);
  for (const DumpInfo& d : kDumps) CHECK(out.find(d.name) != std::string::npos);  // help is generated from the tables
  for (std::string_view name : optionNames())
    if (name != "-O1" && name != "-O2") CHECK(out.find(std::string(name)) != std::string::npos);  // `-O0 .. -O3`
}

TEST(output_is_identical_for_any_thread_count) {
  std::string src = kPrelude;
  for (int i = 0; i < 40; ++i)
    src += "module m" + std::to_string(i) + "(a, b); inout a, b; electrical a, b; real unused" + std::to_string(i) +
           ";\n analog I(a, b) <+ " + std::to_string(i + 1) + " * V(a, b) + exp(V(a) / " + std::to_string(i + 2) +
           ");\nendmodule\n";
  std::string out1, err1, out8, err8;
  CHECK_EQ(run({"--dump=amir", "-j1", "many.va"}, src, &out1, &err1), 0);
  CHECK_EQ(run({"--dump=amir", "-j8", "many.va"}, src, &out8, &err8), 0);
  CHECK(out1 == out8);
  CHECK(err1 == err8);  // 40 warnings, in the same order
  CHECK(!out1.empty() && err1.find("VA0315") != std::string::npos);
}

// ---- incremental session -------------------------------------------------------------------------
static const std::string kTwoModules =
    std::string(kPrelude) +
    "module first(a, b); inout a, b; electrical a, b;\n analog I(a, b) <+ 1.0 * V(a, b);\nendmodule\n"
    "module second(a, b); inout a, b; electrical a, b;\n analog I(a, b) <+ 2.0 * V(a, b);\nendmodule\n";

static IncrementalSession makeSession(const std::string& text, std::vector<std::string> args = {"--dump=amir"}) {
  args.push_back("unit.va");
  Options o = parse(std::move(args));
  o.hasSourceText = true;
  o.sourceText = text;
  return IncrementalSession(o);
}

TEST(session_matches_the_batch_compiler) {
  IncrementalSession s = makeSession(kTwoModules);
  BuildResult r = s.build({});
  std::string batch;
  run({"--dump=amir", "unit.va"}, kTwoModules, &batch);
  CHECK_EQ(r.errors, 0u);
  CHECK(r.output == batch);  // same functions, same result
}

TEST(session_rebuilds_nothing_without_a_change) {
  IncrementalSession s = makeSession(kTwoModules);
  s.build({});
  BuildResult again = s.build({});
  CHECK_EQ(again.totalExecuted(), 0u);
}

TEST(session_recompiles_only_the_edited_module) {
  IncrementalSession s = makeSession(kTwoModules);
  BuildResult first = s.build({});
  CHECK_EQ(first.executed(QueryKind::ModuleAmir), 2u);
  std::string edited = kTwoModules;
  edited.replace(edited.find("2.0"), 3, "5.0");  // an edit inside the body of `second`
  s.setSource("unit.va", edited);
  BuildResult r = s.build({});
  CHECK_EQ(r.errors, 0u);
  CHECK_EQ(r.executed(QueryKind::ModuleAmir), 1u);  // `first` was shielded by early cut-off
  CHECK_EQ(r.executed(QueryKind::Elaborate), 0u);   // the item tree did not change
  CHECK(r.output.find("const 5") != std::string::npos && r.output.find("const 2\n") == std::string::npos);
}

TEST(session_skips_the_parser_for_a_comment_edit) {
  const std::string a = "// version one\nmodule m; endmodule\n", b = "// version two\nmodule m; endmodule\n";
  IncrementalSession s = makeSession(a, {"--stop-after=sema"});
  s.build({});
  s.setSource("unit.va", b);
  BuildResult r = s.build({});
  CHECK_EQ(r.executed(QueryKind::Tokens), 1u);        // re-lexed...
  CHECK_EQ(r.executed(QueryKind::Preprocessed), 0u);  // ...but the tokens are identical
  CHECK_EQ(r.executed(QueryKind::Ast), 0u);
}

TEST(session_replays_diagnostics_from_reused_results) {
  IncrementalSession s = makeSession("module m; real unused; endmodule\n", {"--stop-after=sema"});
  BuildResult first = s.build({});
  BuildResult second = s.build({});
  CHECK_EQ(first.warnings, 1u);
  CHECK_EQ(second.warnings, 1u);
  CHECK(first.diagnostics == second.diagnostics);
}

TEST(session_diagnostics_follow_the_text_when_lines_move) {
  IncrementalSession s = makeSession("module m;\n  real unused;\nendmodule\n", {"--stop-after=sema"});
  BuildResult before = s.build({ErrorFormat::Short, false});
  s.setSource("unit.va", "\n\nmodule m;\n  real unused;\nendmodule\n");
  BuildResult after = s.build({ErrorFormat::Short, false});
  CHECK(before.diagnostics.starts_with("unit.va:2:8:"));
  CHECK(after.diagnostics.starts_with("unit.va:4:8:"));
}

// Whatever is edited, a session says what a compile from scratch says: modules that move,
// change, appear and go; warnings and errors in and around them; directives between them.
TEST(session_agrees_with_the_batch_compiler_after_random_edits) {
  static const char* const kBodies[] = {
      "real idle; analog I(a, b) <+ 1.0 * V(a, b);",
      "analog I(a, b) <+ 2.0 * V(a, b);",
      "parameter real g = 3.0 from (0:inf);\n analog begin\n  I(a, b) <+ g * V(a, b);\n end",
      "real x, y;\n analog begin x = V(a, b); if (x > 0) y = x; I(a, b) <+ ddt(x * y); end",
      "analog I(a, b) <+ transition(V(a, b) > 0 ? 1.0 : 0.0, 0, 1n);",
      "analog I(a, b) <+ nosuch * V(a, b);",  // an error
      "analog V(a, b) <+ I(a, b) * 4.0 + white_noise(1.0, \"n\");",
      "integer k; analog begin for (k = 0; k < 3; k = k + 1) I(a, b) <+ k * V(a, b); end",
      "parameter integer n = 2.5;\n analog I(a, b) <+ n * V(a, b) / 0;",
      "analog V(a) <+ Temp(b);",  // another discipline's access function
  };
  static const char* const kBetween[] = {"",
                                         "\n\n",
                                         "// a comment\n",
                                         "`default_transition 1n\n",
                                         "`resetall\n",
                                         "(* note = 1 *) ",
                                         "nature Extra; units = \"x\"; access = E; abstol = 1; endnature\n"};
  std::mt19937 rng(7);
  auto pick = [&](size_t n) {
    return size_t(rng() % n);
  };
  struct Mod {
    int name;
    size_t body, before;
  };
  std::vector<Mod> mods;
  int names = 0;
  for (; names < 6; ++names) mods.push_back({names, pick(5), pick(3)});
  auto text = [&] {
    std::string s = kPrelude;
    for (const Mod& m : mods)
      s += std::string(kBetween[m.before]) + "module m" + std::to_string(m.name) +
           "(a, b);\n inout a, b; electrical a, b;\n " + kBodies[m.body] + "\nendmodule\n";
    return s;
  };
  for (const char* dump : {"--dump=hir", "--dump=amir"}) {
    IncrementalSession s = makeSession(text(), {"-x", "verilog-a", dump});
    size_t analysed = 0, modules = 0;
    for (int step = 0; step < 150; ++step) {
      BuildResult r = s.build({ErrorFormat::Short, false});
      analysed += r.executed(QueryKind::ModuleHir), modules += mods.size();
      auto c = compileText(text(), {"-x", "verilog-a", dump}, "unit.va");
      std::string err;
      renderCompilationDiagnostics(*c, {ErrorFormat::Short, false}, false, err);
      CHECK_EQ(r.diagnostics, err);
      if (!c->diags.hasErrors()) CHECK_EQ(r.output, c->output);
      switch (size_t i = pick(mods.size()); pick(5)) {
        case 0: mods[i].before = pick(std::size(kBetween)); break;
        case 1:
          mods.insert(mods.begin() + static_cast<std::ptrdiff_t>(i), {names++, pick(std::size(kBodies)), 0});
          break;
        case 2:
          if (mods.size() > 3) mods.erase(mods.begin() + static_cast<std::ptrdiff_t>(i));
          break;
        case 3: std::swap(mods[i], mods[0]); break;
        default: mods[i].body = pick(std::size(kBodies)); break;
      }
      s.setSource("unit.va", text());
    }
    CHECK(analysed * 2 < modules);  // though a directive or a nature between them touches all that follow
  }
}

struct WatchedDirectory {
  std::string name = (std::filesystem::temp_directory_path() / "vera-ut-watch-XXXXXX").string();
  std::filesystem::path dir = mkdtemp(name.data());
  ~WatchedDirectory() {
    std::error_code ignored;
    std::filesystem::remove_all(dir, ignored);
  }
  std::string write(const char* file, const std::string& text) const {
    std::ofstream(dir / file) << text;
    return (dir / file).string();
  }
};

TEST(watching_sees_an_include_file_appear) {
  const WatchedDirectory w;
  const std::string source = w.write("top.va", "`include \"late.vh\"\nmodule m; real x; `LATE endmodule\n");
  Watcher watcher(parse({"--watch", source}), RenderOptions{});
  CHECK_EQ(watcher.build().status, 1);
  CHECK(!watcher.refreshFromDisk());
  w.write("late.vh", "`define LATE real y;\n");
  CHECK(watcher.refreshFromDisk());
  CHECK_EQ(watcher.build().status, 0);
}

TEST(watching_verilog_files_takes_them_as_one_unit) {
  const WatchedDirectory w;
  const std::string first = w.write("first.v", "`define WIDTH 4\n"),
                    second = w.write("second.v", "module m(output [`WIDTH-1:0] y); assign y = 3; endmodule\n");
  Watcher watcher(parse({"--watch", first, second}), RenderOptions{});
  Watcher::Build b = watcher.build();
  CHECK_EQ(b.status, 0);
  CHECK(b.diagnostics.empty());
  w.write("second.v", "module m(output [`WIDTH-1:0] y); assign y = z.z; endmodule\n");
  CHECK(watcher.refreshFromDisk());
  CHECK_EQ(watcher.build().status, 1);
}

// --watch with an output: an edit rebuilds it, and a design with a hierarchy is checked whole.
TEST(watching_an_input_rebuilds_the_output) {
  const WatchedDirectory watched;
  const std::filesystem::path& dir = watched.dir;
  const std::string source = (dir / "unit.va").string(), library = (dir / "unit.a").string();
  auto write = [&](const std::string& text) {
    std::ofstream(source) << text;
  };
  auto read = [&] {
    std::ifstream in(library, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
  };
  write(kTwoModules);
  Watcher watcher(parse({"--watch", "--emit=lib", "--no-cache", "-o", library, source}), RenderOptions{});
  Watcher::Build first = watcher.build();
  CHECK(first.compiled && first.status == 0);
  const std::string before = read();
  CHECK(!before.empty());
  CHECK(!watcher.refreshFromDisk());
  std::string edited = kTwoModules;
  edited.replace(edited.find("2.0"), 3, "5.0");
  write(edited);
  CHECK(watcher.refreshFromDisk());
  Watcher::Build second = watcher.build();
  CHECK(second.compiled && second.status == 0);
  CHECK_EQ(second.front.executed(QueryKind::ModuleHir), 1u);
  CHECK(read() != before);
  edited.replace(edited.find("5.0"), 3, "nil");
  write(edited);
  CHECK(watcher.refreshFromDisk());
  Watcher::Build broken = watcher.build();
  CHECK(!broken.compiled && broken.status == 1 && broken.front.errors == 1);
  // A rule only the whole design shows: the instance connects two incompatible widths.
  write(std::string(kPrelude) +
        "module leaf(p); inout [0:1] p; electrical [0:1] p; analog I(p[0]) <+ V(p[0]); endmodule\n"
        "module top; electrical [0:2] n; leaf u(n); endmodule\n");
  CHECK(watcher.refreshFromDisk());
  Watcher::Build design = watcher.build();
  CHECK(design.front.hierarchy && design.compiled && design.status == 1);
  CHECK(design.diagnostics.find("bit(s) wide") != std::string::npos);
}
