// The library map of a Verilog design (IEEE 1364-2005 13.2): `--libmap` names a file of
// `library` and `include` statements; each source file is compiled into the library
// whose file path specification matches it best (13.2.1.1), else into `work`. `-y` and `-v`
// name libraries without a map, as every Verilog tool has them: findLibraryFiles.
#include <filesystem>
#include <regex>

#include "digital_sim.h"
#include "vams/ast/ast.h"
#include "vams/driver/compilation.h"
#include "vams/run/digital_run.h"
#include "vams/source/file_table.h"

namespace vams::dig {

namespace {

namespace fs = std::filesystem;

struct Spec {
  std::string library;
  std::regex pattern;
  int rank = 0;        // 0 an explicit file name, 1 a wildcarded file name, 2 a directory (13.2.1.1)
  size_t incdirs = 0;  // index in Reader::incdirs
};

std::string normal(const fs::path& p) {
  return absolutePath(p).lexically_normal().string();
}

// A file_path_spec relative to `dir`: `*` and `?` within one name, `...` any number of
// directories, a trailing `/` every file of the directory (13.2.1).
bool makeSpec(const std::string& text, const fs::path& dir, const std::string& library, Spec& out) {
  if (text.empty()) return false;
  bool directory = text.back() == '/';
  if (text == "..." || text.ends_with("/...")) directory = true;  // every file below
  std::string full = normal(fs::path(text).is_absolute() ? fs::path(text) : dir / text);
  if (directory && (full.empty() || full.back() != '/')) full += '/';
  std::string name = directory ? std::string() : fs::path(full).filename().string();
  out.library = library;
  out.rank = directory ? 2 : name.find_first_of("*?") != std::string::npos ? 1 : 0;
  std::string re;
  for (size_t i = 0; i < full.size(); ++i) {
    char c = full[i];
    if (full.compare(i, 5, "/.../") == 0) {
      re += "/(.*/)?";
      i += 4;
    } else if (c == '*') {
      re += "[^/]*";
    } else if (c == '?') {
      re += "[^/]";
    } else {
      if (std::string_view(".^$|()[]{}+\\").find(c) != std::string_view::npos) re += '\\';
      re += c;
    }
  }
  if (directory) re += "[^/]+";
  out.pattern = std::regex(re);
  return true;
}

struct Reader {
  explicit Reader(DiagSink& d) : diags(d) {}
  DiagSink& diags;
  std::vector<Spec> specs;
  std::vector<std::string> order;
  std::vector<std::vector<std::string>> incdirs;  // of each `library` statement
  bool ok = true;
  int depth = 0;

  void fail(const std::string& map, const std::string& why) {
    diags.report(DiagId::DigLibraryMap).arg(map).arg(why);
    ok = false;
  }

  // Words, quoted strings, `,` and `;`; comments are skipped.
  static std::vector<std::string> tokens(const std::string& text) {
    std::vector<std::string> out;
    for (size_t i = 0; i < text.size();) {
      char c = text[i];
      if (std::isspace(static_cast<unsigned char>(c))) {
        ++i;
      } else if (text.compare(i, 2, "//") == 0) {
        while (i < text.size() && text[i] != '\n') ++i;
      } else if (text.compare(i, 2, "/*") == 0) {
        size_t e = text.find("*/", i + 2);
        i = e == std::string::npos ? text.size() : e + 2;
      } else if (c == ';' || c == ',') {
        out.emplace_back(1, c);
        ++i;
      } else if (c == '"') {
        size_t e = text.find('"', i + 1);
        out.push_back("\"" + text.substr(i + 1, (e == std::string::npos ? text.size() : e) - i - 1));
        i = e == std::string::npos ? text.size() : e + 1;
      } else {
        size_t s = i;
        while (i < text.size() && !std::isspace(static_cast<unsigned char>(text[i])) && text[i] != ';' &&
               text[i] != ',')
          ++i;
        out.push_back(text.substr(s, i - s));
      }
    }
    return out;
  }
  static std::string unquote(const std::string& t) { return !t.empty() && t[0] == '"' ? t.substr(1) : t; }

  static bool identifier(const std::string& t) {
    if (t.empty()) return false;
    if (t[0] == '\\') return t.size() > 1;
    if (!std::isalpha(static_cast<unsigned char>(t[0])) && t[0] != '_') return false;
    return std::ranges::all_of(t, [](unsigned char c) { return std::isalnum(c) || c == '_' || c == '$'; });
  }

  // The specification that decides the library of a file (13.2.1.1), or null; `other`: a
  // second library at that rank.
  const Spec* match(const std::string& file, std::string& other) const {
    const Spec* best = nullptr;
    for (const Spec& sp : specs) {
      if (best && sp.rank > best->rank) continue;
      if (!std::regex_match(file, sp.pattern)) continue;
      if (!best || sp.rank < best->rank)
        best = &sp, other.clear();
      else if (sp.library != best->library)
        other = sp.library;
    }
    return best;
  }

  void read(const std::string& path) {
    const auto text = readSource(path);
    if (!text) {
      fail(path, "cannot be read");
      return;
    }
    if (++depth > 32) {
      fail(path, "includes nest too deeply");
      return;
    }
    std::vector<std::string> t = tokens(*text);
    fs::path dir = fs::path(path).parent_path();
    for (size_t i = 0; i < t.size() && ok;) {
      if (t[i] == ";") {
        ++i;
        continue;
      }
      if (t[i] == "library") {
        if (i + 1 >= t.size() || t[i + 1] == ";" || t[i + 1] == ",") {
          fail(path, "`library` names a library");
          return;
        }
        std::string lib = t[i + 1];
        if (!identifier(lib)) {
          fail(path, "`" + unquote(lib) + "` is no name of a library: that is an identifier (IEEE 1364-2005 A.1.1)");
          return;
        }
        i += 2;
        size_t n = 0;
        bool incdir = false, wanted = true;  // wanted: a specification comes next, not `,` or `-incdir`
        incdirs.emplace_back();
        for (; i < t.size() && t[i] != ";"; ++i) {
          if (t[i] == "," && !wanted) {
            wanted = true;
            continue;
          }
          if (t[i] == "-incdir" && !wanted && !incdir) {
            incdir = wanted = true;
            continue;
          }
          if (!wanted || t[i] == "," || t[i] == "-incdir") {
            if (n == 0) break;
            fail(path, "in the declaration of library `" + lib + "` found `" + unquote(t[i]) +
                           "`: file_path_specs are separated by single commas, and one `-incdir` may follow them (IEEE "
                           "1364-2005 A.1.1)");
            return;
          }
          wanted = false;
          std::string text = unquote(t[i]);
          if (incdir) {
            incdirs.back().push_back(normal(fs::path(text).is_absolute() ? fs::path(text) : dir / text));
            continue;
          }
          Spec sp;
          sp.incdirs = incdirs.size() - 1;
          if (makeSpec(text, dir, lib, sp)) specs.push_back(std::move(sp)), ++n;
        }
        if (i >= t.size()) {
          fail(path, "the declaration of library `" + lib + "` ends with `;` (IEEE 1364-2005 A.1.1)");
          return;
        }
        if (n == 0) {
          fail(path,
               "the declaration of library `" + lib + "` needs a file_path_spec (IEEE 1364-2005 13.2.1, Syntax 13-2)");
          return;
        }
        if (wanted) {
          fail(path, "the declaration of library `" + lib + "` ends with " +
                         (incdir ? "`-incdir` or a comma" : "a comma") + " (IEEE 1364-2005 A.1.1)");
          return;
        }
        if (std::find(order.begin(), order.end(), lib) == order.end()) order.push_back(lib);
        ++i;
        continue;
      }
      if (t[i] == "include") {
        if (i + 1 >= t.size() || t[i + 1] == ";") {
          fail(path, "`include` names a library map file (IEEE 1364-2005 13.2.2)");
          return;
        }
        if (i + 2 >= t.size() || t[i + 2] != ";") {
          fail(path, "an `include` statement ends with `;` (IEEE 1364-2005 A.1.1)");
          return;
        }
        std::string inc = unquote(t[i + 1]);
        read(normal(fs::path(inc).is_absolute() ? fs::path(inc) : dir / inc));
        i += 3;
        continue;
      }
      fail(path, "found `" + unquote(t[i]) +
                     "`: a library map holds `library` and `include` statements only (IEEE 1364-2005 13.2.2)");
      return;
    }
    --depth;
  }
};

}  // namespace

bool loadLibraryMap(const DigitalRunOptions& o, elab::Options& eo, DiagSink& diags) {
  for (const std::string& f : o.libraryFiles) eo.libraryFiles.insert(normal(f));
  if (o.libmap.empty()) {
    if (!o.liblist.empty())
      diags.report(DiagId::DigLibraryMap)
          .arg("<none>")
          .arg("--liblist names libraries of a library map: give one with --libmap (IEEE 1364-2005 13.7.1)");
    return o.liblist.empty();
  }
  auto map = std::make_shared<Reader>(diags);
  Reader& r = *map;
  r.read(normal(o.libmap));
  if (!r.ok) return false;
  eo.libraryMap = true;
  eo.libraryOrder = r.order;
  for (const std::string& lib : o.liblist) {
    if (lib != "work" && std::find(r.order.begin(), r.order.end(), lib) == r.order.end()) {
      diags.report(DiagId::DigLibraryMap)
          .arg(o.libmap)
          .arg("no library map declares library `" + lib + "` (IEEE 1364-2005 13.7.1)");
      return false;
    }
    eo.searchOrder.push_back(lib);
  }
  eo.libraryOfFile = [map](const std::string& file, std::string& other) {
    const Spec* sp = map->match(file, other);
    return sp ? sp->library : std::string();
  };
  // Two libraries that match a source file equally well are an error.
  for (const std::string& input : o.inputs) {
    std::string file = normal(input), other;
    const Spec* sp = r.match(file, other);
    if (!other.empty()) {
      diags.report(DiagId::DigLibraryMap)
          .arg(o.libmap)
          .arg("`" + input + "` matches libraries `" + sp->library + "` and `" + other +
               "` equally well (IEEE 1364-2005 13.2.1.1)");
      return false;
    }
  }
  return true;
}

// `-incdir` of the library map (Syntax 13-2): the directories `include searches for the
// source files of that library, before the ones of -I.
std::unordered_map<std::string, std::vector<std::string>> libraryIncludeDirs(const std::string& libmap,
                                                                             const std::vector<std::string>& inputs) {
  std::unordered_map<std::string, std::vector<std::string>> out;
  if (libmap.empty()) return out;
  DiagSink quiet;  // loadLibraryMap reports what is wrong with the map
  Reader r(quiet);
  r.read(normal(libmap));
  for (const std::string& input : inputs) {
    std::string file = normal(input), other;
    if (const Spec* sp = r.match(file, other); sp && !r.incdirs[sp->incdirs].empty())
      out[file] = r.incdirs[sp->incdirs];
  }
  return out;
}

// The library files a design needs: every -v file, and for each module or primitive that is
// instantiated and defined nowhere the file `<dir>/<name><ext>` of the first -y directory
// that has one (extensions: +libext+, else none and `.v`). Those files' own instances count
// too, so this repeats until nothing is missing that a directory has.
std::vector<std::string> findLibraryFiles(const Options& options,
                                          const std::function<Options(const std::vector<std::string>&)>& parseOptions) {
  std::vector<std::string> found = options.libraryFiles;
  if (options.libraryDirs.empty()) return found;
  std::vector<std::string> ext = options.libraryExtensions;
  if (ext.empty()) ext = {"", ".v"};
  std::unordered_set<std::string> tried;
  for (bool more = true; more;) {
    more = false;
    std::vector<std::string> inputs = options.inputs;
    inputs.insert(inputs.end(), found.begin(), found.end());
    Compilation c(parseOptions(inputs));
    parseInput(c, nullptr);
    std::unordered_set<std::string> defined;
    std::vector<std::string> wanted;
    for (uint32_t i = 1; i < c.ast.size(); ++i) {
      NodeKind k = c.ast.kind(NodeId(i));
      if (k != NodeKind::Module && k != NodeKind::Primitive && k != NodeKind::Instance) continue;
      std::string name(identName(tokenText(c.tokens, c.sm, c.ast.mainToken(NodeId(i)))));
      if (k == NodeKind::Instance)
        wanted.push_back(name);
      else
        defined.insert(name);
    }
    for (const std::string& name : wanted) {
      if (defined.count(name) || !tried.insert(name).second) continue;
      [&] {
        for (const std::string& dir : options.libraryDirs)
          for (const std::string& e : ext) {
            fs::path file = fs::path(dir) / (name + e);
            if (!sourceExists(file)) continue;
            found.push_back(file.string());
            more = true;
            return;
          }
      }();
    }
  }
  return found;
}

}  // namespace vams::dig
