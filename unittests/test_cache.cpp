// The object cache (src/backend/object_cache.h), the work queue and link-time optimisation:
// an output is the same bytes with and without the cache and for every -j; a damaged entry
// is a miss; an edit compiles what it changed and nothing else.
#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <set>
#include <thread>

#include "../src/backend/object_cache.h"
#include "helpers.h"
#include "vams/base/work_queue.h"

extern char** environ;

namespace {
namespace fs = std::filesystem;
using vams::be::Hasher;
using vams::be::hashOf;
using vams::be::ObjectCache;
using Kind = ObjectCache::Kind;

struct Dir {
  fs::path path = [] {
    std::string p = (fs::temp_directory_path() / "vera-ut-cache-XXXXXX").string();
    return fs::path(mkdtemp(p.data()));
  }();
  ~Dir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
  std::string operator/(const std::string& name) const { return (path / name).string(); }
};
std::string slurp(const std::string& p) {
  std::ifstream f(p, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(f), {});
}
void write(const std::string& p, const std::string& text) {
  std::ofstream(p, std::ios::binary) << text;
}

struct Counts {
  int unitHits = -1, unitMisses = -1, moduleHits = -1, moduleMisses = -1, linkHits = -1, linkMisses = -1;
};
Counts countsOf(const std::string& report) {
  Counts c;
  auto row = [&](const char* name, int& hits, int& misses) {
    if (size_t at = report.find(std::string("  ") + name + " "); at != std::string::npos)
      std::sscanf(report.c_str() + at + 2 + std::string(name).size(), "%d hits %d misses", &hits, &misses);
  };
  row("units", c.unitHits, c.unitMisses);
  row("modules", c.moduleHits, c.moduleMisses);
  row("links", c.linkHits, c.linkMisses);
  return c;
}
// One run of the compiler; the output file's bytes. `counts`: what --cache-stats says.
std::string build(const std::string& source, const std::string& output, std::vector<std::string> args,
                  Counts* counts = nullptr, int expected = 0) {
  args.insert(args.end(), {"-w", "-o", output, "--cache-stats", source});
  std::string out, err;
  int rc = vams::runCompiler(vams::parseArgs(args).value(), out, err);
  if (rc != expected) std::fprintf(stderr, "%s\n", err.c_str());
  CHECK_EQ(rc, expected);
  if (counts) *counts = countsOf(err);
  return slurp(output);
}
std::vector<fs::path> filesIn(const fs::path& dir) {
  std::vector<fs::path> out;
  for (const auto& e : fs::recursive_directory_iterator(dir))
    if (e.is_regular_file()) out.push_back(e.path());
  return out;
}

// A model of about `stages` steps, all four kinds of what an edit can touch in it.
std::string model(const std::string& name, int stages, const char* gain = "1.5", const char* extra = "") {
  std::string s = "module " + name + "(a, b); inout a, b; electrical a, b;\n  parameter real g = " + gain +
                  ";\n  real x;\n  analog begin\n    x = V(a, b);\n";
  for (int k = 0; k < stages; ++k) s += std::format("    x = g * tanh(x + {}.5) + exp(-x * x);\n", k);
  return s + extra + "    I(a, b) <+ 1e-3 * x;\n    I(b) <+ ddt(1e-12 * V(b));\n  end\nendmodule\n";
}
std::string library(int count, int edited = -1, const char* gain = "1.5", const char* extra = "", int without = -1,
                    int added = -1) {
  std::string s(kPrelude);
  for (int m = 0; m < count; ++m) {
    if (m == added) s += model("extra_model", 4);
    if (m != without)
      s += model("dev" + std::to_string(m), 2 + m % 7, m == edited ? gain : "1.5", m == edited ? extra : "");
  }
  return s;
}
const char* const kOperators =
    "module ops(a, b); inout a, b; electrical a, b;\n  real q, s;\n  analog begin\n    q = idt(V(a, b), 0.0);\n    s = "
    "slew(V(a), 1e9, -1e9);\n"
    "    I(a, b) <+ 1e-3 * q + 1e-6 * s + 1e-9 * transition(V(b) > 0.5 ? 1.0 : 0.0, 0, 1e-9, 1e-9);\n  "
    "end\nendmodule\n";
const char* const kCounter =
    "module top;\n  reg clk = 0;\n  reg [31:0] n = 0;\n  integer k;\n  always @(posedge clk) n <= n + 3;\n"
    "  initial begin for (k = 0; k < 9; k = k + 1) begin #5 clk = 1; #5 clk = 0; end $display(\"n = %0d\", n); "
    "end\nendmodule\n";
}  // namespace

TEST(blake3_is_blake3) {
  CHECK_EQ(hashOf("").hex(), std::string("af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262"));
  CHECK_EQ(hashOf("abc").hex(), std::string("6437b3ac38465133ffb63b75273a8db548c558465d79db03fd359c6cd5bd9d85"));
  // fields do not run together
  CHECK(!(Hasher().field("ab").field("c").finish() == Hasher().field("a").field("bc").finish()));
}

TEST(a_work_queue_runs_tasks_that_add_tasks) {
  for (unsigned threads : {1u, 4u}) {
    vams::ThreadPool pool(threads);
    vams::WorkQueue q;
    std::atomic<int> ran{0};
    for (int i = 0; i < 50; ++i)
      q.add(static_cast<uint64_t>(i), [&] {
        ++ran;
        for (int k = 0; k < 4; ++k) q.add(1, [&] { ++ran, q.add(0, [&] { ++ran; }); });
      });
    q.run(&pool);
    CHECK_EQ(ran.load(), 50 * 9);
  }
  vams::WorkQueue order;  // heaviest first; equals in the order they came
  std::vector<int> seen;
  for (int w : {1, 3, 2, 3}) order.add(static_cast<uint64_t>(w), [&seen, w, n = seen.size()] { seen.push_back(w); });
  order.run(nullptr);
  CHECK(seen == (std::vector<int>{3, 3, 2, 1}));
}

TEST(a_damaged_cache_entry_is_a_miss) {
  Dir d;
  std::string why;
  auto cache = ObjectCache::open({true, d / "c"}, why);
  CHECK(cache != nullptr);
  if (!cache) return;
  auto key = hashOf("key");
  std::vector<std::string> got;
  CHECK(!cache->get(Kind::Module, key, got));
  auto damage = [&](const char* which, auto&& change) {
    cache->put(Kind::Module, key, "the object's bytes");
    CHECK(cache->get(Kind::Module, key, got) && got.size() == 1 && got[0] == "the object's bytes");
    CHECK(!cache->get(Kind::Unit, key, got));  // another kind of record
    cache->put(Kind::Module, key, "the object's bytes");
    for (const fs::path& p : filesIn(d.path / "c" / "v1" / which)) change(p);
    CHECK(!cache->get(Kind::Module, key, got));
  };
  for (const char* which : {"ac", "cas"}) {
    damage(which, [](const fs::path& p) { fs::resize_file(p, fs::file_size(p) - 1); });
    damage(which, [](const fs::path& p) { fs::resize_file(p, 0); });
    damage(which, [](const fs::path& p) { fs::remove(p); });
    damage(which, [](const fs::path& p) {
      std::string bytes = slurp(p.string());
      bytes[bytes.size() / 2] ^= 1;
      write(p.string(), bytes);
    });
  }
  // A whole record in another's place, as a mix-up of files would leave it.
  auto other = hashOf("other");
  cache->put(Kind::Module, key, "the object's bytes");
  const std::vector<fs::path> own = filesIn(d.path / "c" / "v1" / "ac");
  CHECK_EQ(own.size(), 1u);
  const std::string record = own.empty() ? "" : slurp(own[0].string());
  cache->put(Kind::Module, other, "another object's bytes");
  for (const fs::path& p : filesIn(d.path / "c" / "v1" / "ac")) write(p.string(), record);
  CHECK(cache->get(Kind::Module, key, got) && got[0] == "the object's bytes");
  CHECK(!cache->get(Kind::Module, other, got));
  cache->put(Kind::Module, key, "the object's bytes");  // and it recovers
  CHECK(cache->get(Kind::Module, key, got));
  CHECK(filesIn(d.path / "c" / "v1" / "tmp").empty());
}

TEST(the_cache_evicts_by_age_and_size) {
  Dir d;
  std::string why;
  vams::CacheOptions o{true, d / "c"};
  o.maxBytes = 64 * 1024;
  auto cache = ObjectCache::open(o, why);
  CHECK(cache != nullptr);
  if (!cache) return;
  std::vector<std::string> got;
  auto blobFile = [&](const std::string& bytes) {
    std::string h = hashOf(bytes).hex();
    return d.path / "c" / "v1" / "cas" / h.substr(0, 2) / h.substr(2);
  };
  auto age = [&](const fs::path& p, int hours) {
    fs::last_write_time(p, fs::file_time_type::clock::now() - std::chrono::hours(hours));
  };
  for (int i = 0; i < 8; ++i) {  // 8 x 16 KiB, entry 0 the oldest
    std::string bytes(16 * 1024, static_cast<char>('a' + i));
    cache->put(Kind::Module, hashOf(std::to_string(i)), bytes);
    age(blobFile(bytes), 100 - i);
  }
  cache->prune(true);
  CHECK(!cache->get(Kind::Module, hashOf("0"), got));
  CHECK(!cache->get(Kind::Module, hashOf("3"), got));
  CHECK(cache->get(Kind::Module, hashOf("7"), got));
  uintmax_t left = 0;
  for (const fs::path& p : filesIn(d.path / "c" / "v1" / "cas")) left += fs::file_size(p);
  CHECK(left <= o.maxBytes);
  age(blobFile(std::string(16 * 1024, 'h')), 15 * 24);  // unused for more than two weeks
  cache->prune(true);
  CHECK(!cache->get(Kind::Module, hashOf("7"), got));
}

TEST(outputs_do_not_depend_on_the_cache_or_the_threads) {
  Dir d;
  std::string src = d / "lib.va", dig = d / "count.v";
  write(src, library(8) + kOperators);
  write(dig, kCounter);
  int cases = 0;
  auto same = [&](const std::string& source, std::vector<std::string> args) {
    // A cache of its own: without LTO (an lld older than LLVM) a program and a shared library are made of the same
    // objects.
    const std::string dir = "--cache-dir=" + (d / ("c" + std::to_string(cases++)));
    auto with = [&](std::vector<std::string> more) {
      more.insert(more.end(), args.begin(), args.end());
      return more;
    };
    std::string out = d / "out";
    Counts cold, warm, checked;
    std::string plain = build(source, out, with({"--no-cache", "-j1"}));
    CHECK(!plain.empty());
    CHECK(build(source, out, with({"--no-cache", "-j2"})) == plain);
    CHECK(build(source, out, with({dir, "-j2"}), &cold) == plain);
    CHECK(build(source, out, with({dir, "-j1"}), &warm) == plain);
    CHECK_EQ(warm.moduleMisses + warm.unitMisses + warm.linkMisses, 0);
    CHECK(cold.moduleMisses > 0);
    CHECK(build(source, out, with({dir, "-j2", "--cache-verify"}), &checked) == plain);
    CHECK_EQ(checked.moduleMisses, 0);
  };
  same(src, {"--emit=lib"});
  same(src, {"--emit=shared"});
  same(src, {"--emit=osdi"});
  same(src, {"--emit=exe", "--top=ops"});
#ifdef __x86_64__
  const std::string other = "--target-cpu=x86-64-v3";
#else
  const std::string other = "--target-cpu=generic";
#endif
  same(src, {"--emit=shared", "--lto=all", other});
  same(dig, {"--emit=exe"});
  same(dig, {"--emit=shared"});
}

TEST(a_large_table_is_part_of_a_units_key) {  // hashed beside the bitcode: a design's image holds its texts
  Dir d;
  const std::string src = d / "d.v", dir = "--cache-dir=" + (d / "c");
  auto design = [](const char* text) {
    std::string s = "module top;\n  reg clk = 0;\n  integer k;\n";
    for (int i = 0; i < 24; ++i)
      s += std::format("  reg [31:0] r{0} = {0};\n  always @(posedge clk) r{0} <= (r{0} * {1}) ^ (r{0} >> {2});\n", i,
                       2 * i + 3, i % 7 + 1);
    return s + "  initial begin for (k = 0; k < 9; k = k + 1) begin #5 clk = 1; #5 clk = 0; end $display(\"" + text +
           " %h\", r7); end\nendmodule\n";
  };
  Counts first, second;
  write(src, design("one text"));
  const std::string one = build(src, d / "out", {"--emit=exe", dir}, &first);
  write(src, design("another!"));
  const std::string other = build(src, d / "out", {"--emit=exe", dir}, &second);
  CHECK_EQ(first.unitMisses, 1);
  CHECK_EQ(second.unitHits, 0);
  CHECK(one != other);
  CHECK(other == build(src, d / "out", {"--emit=exe", "--no-cache"}));
}

TEST(cache_verify_finds_a_wrong_entry) {
  Dir d;
  std::string src = d / "one.va", dir = "--cache-dir=" + (d / "c");
  write(src, std::string(kPrelude) + model("one", 2));
  std::string good = build(src, d / "one.a", {"--emit=lib", dir});
  // Every module record gets another object, well formed: only compiling again can tell.
  std::string why;
  {
    auto cache = ObjectCache::open({true, d / "c"}, why);
    auto wrong = cache->putBlob("not what LLVM makes of it");
    for (const fs::path& p : filesIn(d.path / "c" / "v1" / "ac")) {
      std::string hex = p.parent_path().filename().string() + p.filename().string();
      vams::be::Hash256 key;
      for (size_t i = 0; i < 32; ++i)
        key.bytes[i] = static_cast<uint8_t>(std::stoul(hex.substr(2 * i, 2), nullptr, 16));
      cache->putRecord(Kind::Module, key, {&wrong, 1});  // a static library of a small model has no other records
    }
  }
  // reported, compiled, replaced
  CHECK(build(src, d / "one.a", {"--emit=lib", dir, "--cache-verify"}, nullptr, 1) == good);
  CHECK(build(src, d / "one.a", {"--emit=lib", dir, "--cache-verify"}) == good);
}

TEST(an_edit_compiles_what_it_changed) {
  Dir d;
  std::string src = d / "pdk.va";
  constexpr int kModels = 120;  // enough for a dozen units
  std::string dir = "--cache-dir=" + (d / "c");
  write(src, library(kModels));
  Counts cold;
  build(src, d / "out.a", {"--emit=lib", dir, "-j8"}, &cold);
  CHECK(cold.moduleMisses >= 8);
  // Each edit against the cache as the first build left it and the edits before it.
  auto misses = [&](const std::string& text) {
    write(src, text);
    Counts c;
    std::string cached = build(src, d / "out.a", {"--emit=lib", dir}, &c);
    CHECK(cached == build(src, d / "plain.a", {"--emit=lib", "--no-cache", "-j8"}));
    return c.moduleMisses;
  };
  CHECK_EQ(misses("// a comment\n" + library(kModels)), 0);
  // one body: its unit (code, tables), and the table of models
  CHECK(misses(library(kModels, 17, "1.5", "    x = x + sin(x);\n")) <= 3);
  CHECK(misses(library(kModels, 17, "2.5")) <= 3);           // one default
  CHECK(misses(library(kModels, -1, "", "", 11)) <= 5);      // a model removed: at most two units
  CHECK(misses(library(kModels, -1, "", "", -1, 23)) <= 5);  // a model added
}

TEST(compilers_share_a_cold_cache) {
  Dir d;
  std::string src = d / "lib.va";
  write(src, library(10) + kOperators);
  std::string plain = build(src, d / "plain.so", {"--emit=shared", "--no-cache"});
  std::vector<pid_t> pids;
  for (int i = 0; i < 4; ++i) {
    std::vector<std::string> args{
        VAMS_VERA, "-w", "--emit=shared", "-j2", "--cache-dir=" + (d / "c"), "-o", d / ("p" + std::to_string(i)), src};
    std::vector<char*> argv;
    for (std::string& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);
    pid_t pid = 0;
    CHECK_EQ(posix_spawn(&pid, argv[0], nullptr, nullptr, argv.data(), environ), 0);
    pids.push_back(pid);
  }
  for (pid_t p : pids) {
    int status = 0;
    waitpid(p, &status, 0);
    CHECK_EQ(status, 0);
  }
  for (int i = 0; i < 4; ++i) CHECK(slurp(d / ("p" + std::to_string(i))) == plain);
  CHECK(filesIn(d.path / "c" / "v1" / "tmp").empty());
}

TEST(a_link_falls_back_without_lld_and_without_lto) {
  Dir d;
  std::string src = d / "ops.va", out = d / "ops";
  write(src, std::string(kPrelude) + "//! bias V(a) = 1\n" + kOperators);
  // A compiler driver that knows no -fuse-ld=lld.
  std::string cc = d / "oldcc";
  write(cc,
        "#!/bin/sh\nfor a in \"$@\"; do [ \"$a\" = -fuse-ld=lld ] && { echo unknown linker; exit 1; }; done\nexec cc "
        "\"$@\"\n");
  ::chmod(cc.c_str(), 0755);
  CHECK(!build(src, out, {"--emit=exe", "--no-cache", "--linker=" + cc}).empty());
  auto transcript = [&] {
    std::string text;
    if (FILE* p = popen(out.c_str(), "r")) {
      char buf[4096];
      while (size_t n = fread(buf, 1, sizeof buf, p)) text.append(buf, n);
      pclose(p);
    }
    return text;
  };
  std::string fallen = transcript();
  CHECK(!fallen.empty());
  for (const char* lto : {"--lto=off", "--lto=auto", "--lto=all"}) {
    build(src, out, {"--emit=exe", "--no-cache", lto});
    CHECK(transcript() == fallen);
  }
}

TEST(lto_keeps_what_a_library_exports) {
  Dir d;
  std::string src = d / "ops.va";
  write(src, library(2) + kOperators);
  auto exported = [&](const std::string& lib) {
    std::set<std::string> names;
    if (FILE* p = popen(("nm -D --defined-only " + lib).c_str(), "r")) {
      char line[1024];
      while (std::fgets(line, sizeof line, p)) {
        std::string s(line);
        names.insert(s.substr(s.rfind(' ') + 1));
      }
      pclose(p);
    }
    return names;
  };
  for (const char* emit : {"--emit=shared", "--emit=osdi"}) {
    build(src, d / "off.so", {emit, "--no-cache", "--lto=off"});
    build(src, d / "auto.so", {emit, "--no-cache"});
    build(src, d / "all.so", {emit, "--no-cache", "--lto=all"});
    auto off = exported(d / "off.so");
    CHECK(!off.empty());
    CHECK(exported(d / "auto.so") == off);
    CHECK(exported(d / "all.so") == off);
  }
}

TEST(a_burst_of_builds_does_not_outgrow_the_cache) {  // the hourly prune comes early when much was written
  Dir d;
  const std::string blob(1 << 20, 'x');
  for (int run = 0; run < 40; ++run) {  // 40 runs that each keep 1 MiB, a limit of 8 MiB
    std::string why;
    auto cache = ObjectCache::open({.enabled = true, .dir = d / "c", .maxBytes = 8u << 20}, why);
    std::string own = blob + std::to_string(run);
    cache->put(Kind::Module, hashOf(own), own);
  }
  uint64_t bytes = 0;
  for (const fs::path& p : filesIn(d.path)) bytes += p.filename() == "stamp" ? 0 : fs::file_size(p);
  CHECK(bytes <= (11u << 20));
}

TEST(small_builds_count_towards_the_prune_too) {  // each writes less than the 64 KiB unit of the stamp
  Dir d;
  std::string why;
  const std::string blob(40 << 10, 'y');
  for (int run = 0; run < 300; ++run) {  // 12 MiB in all, a limit of 4 MiB
    auto cache = ObjectCache::open({.enabled = true, .dir = d / "c", .maxBytes = 4u << 20}, why);
    std::string own = blob + std::to_string(run);
    cache->put(Kind::Module, hashOf(own), own);
  }
  uint64_t bytes = 0;
  for (const fs::path& p : filesIn(d.path)) bytes += p.filename() == "stamp" ? 0 : fs::file_size(p);
  CHECK(bytes <= (6u << 20));
}
