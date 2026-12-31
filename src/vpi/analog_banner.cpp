// The testbench an application asks for in its banner: the ` *! ` lines of its source (analog_host.h).
#include <algorithm>
#include <filesystem>
#include <sstream>

#include "analog_host_impl.h"
#include "vams/source/file_table.h"

namespace vams::vpi {

namespace {
struct BannerLine {  // `*! word...` in the banner of an application
  size_t number;
  std::string text;                // behind the `*!`
  std::vector<std::string> words;  // at least one
};
std::vector<BannerLine> bannerLines(const std::string& app) {
  std::vector<BannerLine> out;
  for (size_t at = 0, number = 1; at < app.size(); ++number) {
    const size_t eol = std::min(app.find('\n', at), app.size());
    std::string line = app.substr(at, eol - at);
    at = eol + 1;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    const size_t p = line.find_first_not_of(" \t");
    if (p == std::string::npos || line.compare(p, 2, "*!") != 0) continue;
    BannerLine b{number, line.substr(p + 2), {}};
    std::istringstream words(b.text);
    for (std::string w; words >> w;) b.words.push_back(w);
    if (!b.words.empty()) out.push_back(std::move(b));
  }
  return out;
}
}  // namespace

std::vector<std::string> bannerTestbenches(const std::string& app, std::string& err) {
  std::string common;                 // the lines every analysis shares
  std::vector<std::string> analyses;  // the lines of each analysis, in order
  for (auto& [lineNo, text, w] : bannerLines(app)) {
    if (w[0] == "design" || w[0] == "expect" || w[0] == "library" || w[0] == "instances" || w[0] == "external")
      continue;
    auto bad = [&](const std::string& why) {
      err += "line " + std::to_string(lineNo) + ": `*! " + text + "`: " + why + "\n";
      return std::vector<std::string>();
    };
    if (w[0] != "analysis") {
      common += "//!" + text + "\n";
      continue;
    }
    std::string& lines = analyses.emplace_back();
    if (w.size() == 2 && w[1] == "op") {
      lines += "//! analysis static\n//! solve\n";
    } else if (w.size() >= 2 && w[1] == "tran") {
      double start = 0, stop = 0, step = 0;
      if (w.size() < 4 || w.size() > 5 || !parseTbNumber(w[2], start) || !parseTbNumber(w[3], stop) ||
          (w.size() == 5 && !parseTbNumber(w[4], step)))
        return bad("the form is `tran <start> <stop> [<max step>]`");
      if (!(start >= 0) || !(stop > start) || !(step >= 0))
        return bad("a window forward from 0 and a step that is not negative");
      if (step == 0) step = (stop - start) / 50.0;
      double n = std::ceil((stop - start) / step - 1e-9);
      if (!(n <= 1e6)) return bad("more than a million steps");
      lines +=
          "//! analysis tran\n//! solve\n//! breakpoints\n//! time ";  // a simulator's own steps stop at a timer's time
      char buf[40];
      for (size_t k = 0; k <= static_cast<size_t>(n); ++k) {
        double t = k == static_cast<size_t>(n) ? stop : start + static_cast<double>(k) * step;
        std::snprintf(buf, sizeof buf, "%s%.17g", k ? ", " : "", t);
        lines += buf;
      }
      lines += "\n";
    } else if (w.size() == 5 && w[1] == "ac") {
      // `ac <fstart> <fstop> <points>`: the operating point, then the small-signal solution
      // at `points` frequencies spaced evenly from fstart to fstop (analog3).
      double f0 = 0, f1 = 0, n = 0;
      if (!parseTbNumber(w[2], f0) || !parseTbNumber(w[3], f1) || !parseTbNumber(w[4], n))
        return bad("the form is `ac <fstart> <fstop> <points>`");
      if (!(f0 >= 0) || !(f1 >= f0) || !(n >= 1) || n != std::floor(n) || n > 1e5)
        return bad("frequencies from fstart up to fstop, and a whole number of points from 1");
      lines += "//! analysis ac\n//! solve\n//! frequencies ";
      char buf[40];
      for (size_t k = 0; k < static_cast<size_t>(n); ++k) {
        double f = n == 1 ? f0 : f0 + (f1 - f0) * static_cast<double>(k) / (n - 1);
        std::snprintf(buf, sizeof buf, "%s%.17g", k ? ", " : "", f);
        lines += buf;
      }
      lines += "\n";
    } else {
      return bad("the analyses are `op`, `tran <start> <stop> [<max step>]` and `ac <fstart> <fstop> <points>`");
    }
  }
  for (std::string& a : analyses) a = common + a;
  if (analyses.empty() && !common.empty()) analyses.push_back(common);
  return analyses;
}

void runExternalPoints(std::span<const ExternalLibrary> libs, uint32_t instances,
                       const std::vector<ExternalPoint>& points) {
  std::vector<double> none;
  AnalysisKind first = points.empty() ? AnalysisKind::Dc : points[0].analysis;
  for (size_t i = libs.size(); i-- > 0;) {  // the first library's host begins last: it is the run's
    auto& h = dynamic_cast<AnalogHost&>(*libs[i].host);
    h.setSecondary(i > 0);
    h.begin(libs[i].module, libs[i].unknowns, first, none);
  }
  bool stop = false;
  for (const ExternalPoint& p : points) {
    // Per point: each library in order, each of its instances in order (VerA 0.23's host).
    for (const ExternalLibrary& lib : libs) {
      auto& h = dynamic_cast<AnalogHost&>(*lib.host);
      Vpi::get().attach(&h);
      for (uint32_t k = 0; k < instances; ++k) {
        setAnalogHostInstance(k);
        h.externalPoint(p, lib.firstSite, lib.endSite);
      }
      setAnalogHostInstance(0);
      stop = stop || h.stopRequested();
    }
    if (stop) break;
  }
  if (libs.empty()) return;
  Vpi::get().attach(&dynamic_cast<AnalogHost&>(*libs[0].host));
  libs[0].host->end();
}

ExternalHost bannerExternalHost(const std::string& app, std::string& err) {
  ExternalHost r;
  for (auto& [lineNo, text, w] : bannerLines(app)) {
    if (w[0] == "library") {
      if (w.size() != 2)
        err += "line " + std::to_string(lineNo) + ": the form is `*! library <design file>`\n";
      else
        r.libraries.push_back(w[1]);
    } else if (w[0] == "instances") {
      char* end = nullptr;
      long n = w.size() == 2 ? std::strtol(w[1].c_str(), &end, 10) : 0;
      if (w.size() != 2 || *end || n < 1 || n > 1024)
        err += "line " + std::to_string(lineNo) + ": the form is `*! instances <count>` (1 to 1024)\n";
      else
        r.instances = static_cast<uint32_t>(n);
    }
  }
  return r;
}

std::string externalLibraryPath(const std::string& testbench, const std::string& library) {
  const std::filesystem::path beside = std::filesystem::path(testbench).parent_path() / library;
  return sourceExists(beside) ? beside.string() : library;
}

std::vector<ExternalPoint> bannerExternalPoints(const std::string& app, std::string& err) {
  std::vector<ExternalPoint> points;
  for (auto& [lineNo, text, w] : bannerLines(app)) {
    if (w[0] != "external") continue;
    ExternalPoint pt;
    if (w.size() != 5 || (w[1] != "tran" && w[1] != "ac" && w[1] != "op") || !parseTbNumber(w[2], pt.time) ||
        !parseTbNumber(w[3], pt.dt) || !parseTbNumber(w[4], pt.freq)) {
      err += "line " + std::to_string(lineNo) + ": the form is `*! external <tran|ac|op> <time> <step> <frequency>`\n";
      return {};
    }
    pt.analysis = w[1] == "tran" ? AnalysisKind::Tran : w[1] == "ac" ? AnalysisKind::Ac : AnalysisKind::Dc;
    points.push_back(pt);
  }
  return points;
}

std::string bannerTestbench(const std::string& app, std::string& err) {
  std::vector<std::string> all = bannerTestbenches(app, err);
  if (all.size() > 1) {
    err += "a mixed-signal run takes one analysis (EXTEND: several analyses in order)\n";
    return {};
  }
  return all.empty() ? std::string() : all[0];
}

}  // namespace vams::vpi
