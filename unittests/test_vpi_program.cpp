// A program that takes VPI applications (src/run/program_vpi.h) on its own: away from its source, with other
// applications than the one it was compiled with, with none. (What applications see: tests/vpi, each also as a
// program.)
#include <sys/wait.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "ut.h"
#include "vams/source/file_table.h"

namespace {
namespace fs = std::filesystem;

struct Bench {
  fs::path dir = fs::temp_directory_path() / ("vamsc-vpi-program-" + std::to_string(getpid()));
  std::string said;  // by the last command: standard output, then standard error
  Bench() {
    fs::remove_all(dir);
    fs::create_directories(dir / "src/part"), fs::create_directories(dir / "run");
  }
  ~Bench() {
    std::error_code ignored;
    fs::remove_all(dir, ignored);
  }
  void write(const std::string& name, const std::string& text) const { std::ofstream(dir / name) << text; }
  int sh(const std::string& where, const std::string& command) {
    const int status =
        std::system(("cd '" + (dir / where).string() + "' && (" + command + ") > ../out 2> ../err").c_str());
    said.clear();
    for (const char* from : {"out", "err"}) {
      std::ifstream in(dir / from);
      said.append(std::istreambuf_iterator<char>(in), {});
    }
    return WEXITSTATUS(status);
  }
  int vamsc(const std::string& args) { return sh("src", VAMS_VAMSC " -w --no-cache " + args); }
  // $width gives as many ones as its sizetf says, $name prints `name`; registered in the order given.
  bool application(const std::string& name, int width, bool nameFirst) {
    const std::string
        w = std::to_string(width),
        one =
            "{ s_vpi_systf_data d = {vpiSysFunc, vpiSizedFunc, \"$width\", give, 0, size, 0}; vpi_register_systf(&d); "
            "}\n",
        two = "{ s_vpi_systf_data d = {vpiSysTask, 0, \"$name\", say, 0, 0, 0}; vpi_register_systf(&d); }\n";
    write("src/" + name + ".c",
          "#include \"vpi_user.h\"\nstatic PLI_INT32 size(PLI_BYTE8 *u) { return " + w +
              "; }\n"
              "static PLI_INT32 give(PLI_BYTE8 *u) { s_vpi_value v; v.format = vpiIntVal; v.value.integer = -1; "
              "vpi_put_value(vpi_handle(vpiSysTfCall, 0), &v, 0, vpiNoDelay); return 0; }\n"
              "static PLI_INT32 say(PLI_BYTE8 *u) { vpi_printf(\"" +
              name +
              "\\n\"); return 0; }\n"
              "static void start(void) {\n" +
              (nameFirst ? two + one : one + two) + "}\nvoid (*vlog_startup_routines[])(void) = {start, 0};\n");
    return sh("src", "cc -std=c99 -w -shared -fPIC -I '" + fs::absolute("include/vams/vpi").string() + "' " + name +
                         ".c -o " + name + ".so") == 0;
  }
};
const char* const kDesign =
    "`include \"width.vh\"\nmodule t;\n  reg [`W-1:0] r;\n  integer i;\n  wire q;\n  sub u(q);\n"
    "  initial begin\n    r = 0;\n    for (i = 0; i < 3; i = i + 1) r = r + $width;\n    $name;\n    #1 $display(\"%b "
    "%b\", r, q);\n  end\nendmodule\n";
}  // namespace

TEST(a_vpi_program_does_not_need_its_source_and_takes_other_applications) {
  if (std::system("cc --version > /dev/null 2>&1") != 0) return;
  Bench b;
  b.write("src/t.v", kDesign);
  b.write("src/part/width.vh", "`define W 12\n");
  b.write("src/part/sub.v", "module sub(output q); assign q = 1; endmodule\n");
  CHECK(b.application("one", 4, false) && b.application("order", 4, true) && b.application("wide", 8, false));
  const std::string args = "-I missing -I part -y part t.v";
  CHECK_EQ(b.vamsc("--emit=exe -o ../run/t --vpi=one.so " + args), 0);
  CHECK_EQ(b.said, "");
  b.write("src/tasks", "# as one.so\n$width sized 4\n$name task\n");
  CHECK_EQ(b.vamsc("--emit=exe -o ../run/declared --vpi-systf=tasks " + args), 0);
  CHECK_EQ(b.vamsc(args), 1);
  CHECK_EQ(b.vamsc("--vpi=one.so " + args), 0);  // checked only
  CHECK_EQ(b.vamsc("--run --vpi=wide.so " + args), 0);
  CHECK_EQ(b.said, "wide\n001011111101 1\n");  // 3 * 255
  for (const char* name : {"t.v", "part/width.vh", "part/sub.v"}) fs::remove(b.dir / "src" / name);
  const std::string sum = "\n000000101101 1\n", lib = "--vpi=../src/";  // 3 * 15
  CHECK_EQ(b.sh("run", "./t"), 0);
  CHECK_EQ(b.said, "one" + sum);
  CHECK_EQ(b.sh("run", "./t " + lib + "order.so"), 0);
  CHECK_EQ(b.said, "order" + sum);  // no warning: the numbers of the tasks do not hang on their order
  CHECK_EQ(b.sh("run", "./declared " + lib + "one.so"), 0);
  CHECK_EQ(b.said, "one" + sum);
  CHECK_EQ(b.sh("run", "./t " + lib + "wide.so"), 0);
  CHECK(b.said.starts_with("wide\n001011111101 1\nwarning: "));
  CHECK_EQ(b.sh("run", "./t " + lib + "none.so"), 1);
  CHECK(b.said.starts_with("./t: --vpi=../src/none.so: cannot load it: "));
  CHECK_EQ(b.sh("run", "./declared"), 1);  // nobody registers $width
  CHECK(b.said.find("--vpi=<lib.so>") != std::string::npos);
  CHECK_EQ(b.sh("run", "./t --vip=x"), 2);
}

TEST(a_program_without_vpi_access_says_so) {
  Bench b;
  b.write("src/t.v", "module t; initial $display(\"%d\", 1); endmodule\n");
  CHECK_EQ(b.vamsc("--emit=exe -o ../run/t t.v"), 0);
  CHECK_EQ(b.sh("run", "./t --vpi=app.so"), 2);
  CHECK(b.said.find("--vpi-access") != std::string::npos);
  CHECK_EQ(b.vamsc("--emit=exe -o ../run/t --vpi-access=full t.v"), 0);
  CHECK_EQ(b.sh("run", "./t"), 0);
  CHECK_EQ(b.said, "          1\n");
  CHECK_EQ(b.vamsc("--emit=shared --vpi=app.so t.v"), 2);
}

// The table of the files a compilation read (vams/source/file_table.h).
TEST(a_file_table_answers_for_the_disk) {
  Bench b;
  b.write("src/a", "text");
  const std::string a = (b.dir / "src/a").string(), late = (b.dir / "src/late").string();
  vams::FileTable table;
  table.dir = fs::current_path().string();
  vams::fileTable = &table;
  CHECK_EQ(vams::readSource(a).value_or(""), "text");
  CHECK(!vams::sourceExists(late));
  b.write("src/a", "another");
  b.write("src/late", "now there");
  table.only = true;
  table.dir = (b.dir / "src").string();
  CHECK_EQ(vams::readSource("a").value_or(""), "text");  // relative to where it was compiled
  CHECK(!vams::sourceExists(late) && !vams::sourceExists(b.dir / "src"));
  vams::fileTable = nullptr;
  CHECK_EQ(vams::readSource(late).value_or(""), "now there");
}
