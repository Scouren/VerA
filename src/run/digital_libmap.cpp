// The library map of a Verilog design (IEEE 1364-2005 13.2): `--libmap` names a file of
// `library` and `include` statements; each source file is compiled into the library
// whose file path specification matches it best (13.2.1.1), else into `work`.
#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>

#include "digital_sim.h"

namespace vams::dig {

namespace {

namespace fs = std::filesystem;

struct Spec {
  std::string library;
  std::regex pattern;
  int rank = 0;   // 0 an explicit file name, 1 a wildcarded file name, 2 a directory (13.2.1.1)
};

std::string normal(const fs::path& p) {
  std::error_code ec;
  fs::path a = fs::absolute(p, ec);
  return (ec ? p : a).lexically_normal().string();
}

// A file_path_spec relative to `dir`: `*` and `?` within one name, `...` any number of
// directories, a trailing `/` every file of the directory (13.2.1).
bool makeSpec(const std::string& text, const fs::path& dir, const std::string& library, Spec& out) {
  if (text.empty()) return false;
  bool directory = text.back() == '/';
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
        while (i < text.size() && !std::isspace(static_cast<unsigned char>(text[i])) && text[i] != ';' && text[i] != ',') ++i;
        out.push_back(text.substr(s, i - s));
      }
    }
    return out;
  }
  static std::string unquote(const std::string& t) { return !t.empty() && t[0] == '"' ? t.substr(1) : t; }

  void read(const std::string& path) {
    std::ifstream in(path);
    if (!in) {
      fail(path, "cannot be read");
      return;
    }
    if (++depth > 32) {
      fail(path, "includes nest too deeply");
      return;
    }
    std::stringstream ss;
    ss << in.rdbuf();
    std::vector<std::string> t = tokens(ss.str());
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
        i += 2;
        size_t n = 0;
        bool incdir = false;
        for (; i < t.size() && t[i] != ";"; ++i) {
          if (t[i] == ",") continue;
          if (t[i] == "-incdir") {
            incdir = true;
            continue;
          }
          if (incdir) continue;   // include directories: `include is resolved by -I
          Spec sp;
          if (makeSpec(unquote(t[i]), dir, lib, sp)) specs.push_back(std::move(sp)), ++n;
        }
        if (i >= t.size()) {
          fail(path, "the declaration of library `" + lib + "` ends with `;` (IEEE 1364-2005 A.1.1)");
          return;
        }
        if (n == 0) {
          fail(path, "the declaration of library `" + lib + "` needs a file_path_spec (IEEE 1364-2005 13.2.1, Syntax 13-2)");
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
      fail(path, "found `" + unquote(t[i]) + "`: a library map holds `library` and `include` statements only (IEEE 1364-2005 13.2.2)");
      return;
    }
    --depth;
  }
};

}  // namespace

bool loadLibraryMap(const DigitalRunOptions& o, elab::Options& eo, DiagSink& diags) {
  if (o.libmap.empty()) {
    if (!o.liblist.empty()) diags.report(DiagId::DigLibraryMap).arg("<none>").arg("--liblist names libraries of a library map: give one with --libmap (IEEE 1364-2005 13.7.1)");
    return o.liblist.empty();
  }
  Reader r(diags);
  r.read(normal(o.libmap));
  if (!r.ok) return false;
  eo.libraryMap = true;
  eo.libraryOrder = r.order;
  for (const std::string& lib : o.liblist) {
    if (lib != "work" && std::find(r.order.begin(), r.order.end(), lib) == r.order.end()) {
      diags.report(DiagId::DigLibraryMap).arg(o.libmap).arg("no library map declares library `" + lib + "` (IEEE 1364-2005 13.7.1)");
      return false;
    }
    eo.searchOrder.push_back(lib);
  }
  // Each source file: the best-ranked match; two libraries at that rank are an error.
  for (const std::string& input : o.inputs) {
    std::string file = normal(input);
    int best = 3;
    std::string lib, other;
    for (const Spec& sp : r.specs) {
      if (!std::regex_match(file, sp.pattern)) continue;
      if (sp.rank < best) {
        best = sp.rank, lib = sp.library, other.clear();
      } else if (sp.rank == best && sp.library != lib) {
        other = sp.library;
      }
    }
    if (!other.empty()) {
      diags.report(DiagId::DigLibraryMap)
          .arg(o.libmap)
          .arg("`" + input + "` matches libraries `" + lib + "` and `" + other + "` equally well (IEEE 1364-2005 13.2.1.1)");
      return false;
    }
    if (!lib.empty()) eo.fileLibrary[file] = lib;
  }
  return true;
}

}  // namespace vams::dig
