// $table_model (LRM 9.21) and noise_table (4.6.4.3, 4.6.4.4).
#include "analyzer.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include "vams/source/file_table.h"

namespace vams::sema {

// $table_model(inputs..., source, [control]) (LRM 9.21). The source is a file name (a string) or N + 1 or more arrays
// (variables, parameters or assignment patterns). The call carries (N, mode, M, inputs..., file | (length,
// elements...) per array, control); src/sim/table_model.cpp says what it does.
bool Analyzer::isArrayArg(NodeId an) {
  an = unwrap(an);
  if (isPattern(an) || ast_.kind(an) == NodeKind::Concat) return true;  // `{1.0, 3.0}`: a column too (9.21.1:3)
  if (ast_.kind(an) != NodeKind::Ident) return false;
  const Entity* e = scope_.find(sym(ast_.mainToken(an)));
  return e && ((e->kind == Entity::Var && m_.vars[e->index].isArray) ||
               (e->kind == Entity::Param && m_.params[e->index].isArray()));
}

HExprId Analyzer::tableModelCall(NodeId n, Ctx& c) {
  std::span<const uint32_t> args = ast_.list(n);
  size_t s = 0;
  ScratchVec<HExprId> inputs;
  for (; s < args.size(); ++s) {
    NodeId an = unwrap(NodeId(args[s]));
    if (isArrayArg(an)) break;
    HExprId e = expr(an, c);
    if (isError(e)) return errorExpr(n);
    if (m_.type(e) == Type::String) break;
    inputs.push_back(toReal(e));
  }
  if (inputs.empty() || s >= args.size()) {
    tableError(n, inputs.empty() ? "no table inputs before the data source"
                                 : "no data source (a file name or arrays) after the table inputs");
    return errorExpr(n);
  }
  ScratchVec<uint32_t> ids;
  size_t N = inputs.size(), M = 0;
  ids.push_back(intImm(static_cast<int32_t>(N), n).v);
  ScratchVec<HExprId> source;
  size_t next = s;
  std::string fileName;
  bool fileMode = !isArrayArg(NodeId(args[s]));
  ScratchVec<size_t> lengths;
  if (fileMode) {
    HExprId f = expr(NodeId(args[s]), c);
    if (isError(f)) return errorExpr(n);
    if (isStringLiteral(f)) fileName = c_.strings.str(c_.pool.value(InternId(m_.a(f))).s);
    source.push_back(f);
    ++next;
  } else {
    for (; next < args.size() && isArrayArg(NodeId(args[next])); ++next) {
      NodeId an = unwrap(NodeId(args[next]));
      ArrayVal a;
      if (ast_.kind(an) == NodeKind::Concat) {
        a.ok = true;
        for (uint32_t ch : ast_.list(an)) {
          HExprId e = expr(NodeId(ch), c);
          if (isError(e)) return errorExpr(n);
          a.elems.push_back(e);
        }
        a.shape = {static_cast<uint32_t>(a.elems.size())};
      } else {
        a = arrayValue(an, c);
      }
      if (!a.ok) return errorExpr(n);
      // One two-dimensional array (LRM 9.21) holds what a file does: a row per point, its columns
      // the independent and then the dependent variables.
      const bool whole =
          a.shape.size() == 2 && M == 0 && (next + 1 == args.size() || !isArrayArg(NodeId(args[next + 1])));
      if (a.shape.size() != 1 && !whole) {
        tableError(an, "a data array has one dimension, or two if it is the only one");
        return errorExpr(n);
      }
      for (HExprId e : a.elems)
        if (m_.type(e) == Type::String) {
          tableError(an, "a data array holds numbers");
          return errorExpr(n);
        }
      const size_t columns = whole ? a.shape[1] : 1, rows = a.elems.size() / columns;
      for (size_t col = 0; col < columns; ++col) {
        source.push_back(intImm(static_cast<int32_t>(rows), n));
        for (size_t row = 0; row < rows; ++row) source.push_back(toReal(a.elems[row * columns + col]));
        lengths.push_back(rows);
        ++M;
      }
    }
    for (size_t k = 1; k < lengths.size(); ++k)
      if (lengths[k] != lengths[0]) {
        tableError(NodeId(args[s + k]), "the data arrays have different lengths (" + std::to_string(lengths[0]) +
                                            " and " + std::to_string(lengths[k]) + ")");
        return errorExpr(n);
      }
    if (M < 2) {
      tableError(NodeId(args[s]), "a data source of arrays has at least one independent and one dependent array");
      return errorExpr(n);
    }
  }
  HExprId control;
  if (next < args.size()) {
    control = expr(NodeId(args[next]), c);
    if (isError(control)) return errorExpr(n);
    if (m_.type(control) != Type::String) {
      tableError(NodeId(args[next]), "the control string is a string");
      return errorExpr(n);
    }
    ++next;
  }
  if (next != args.size()) {
    tableError(NodeId(args[next]), "unexpected argument after the control string");
    return errorExpr(n);
  }
  // A constant control string is checked here (Table 9-30..9-32).
  if (control.valid() && isStringLiteral(control)) {
    std::string text(c_.strings.str(c_.pool.value(InternId(m_.a(control))).s));
    std::string interp = text, sel;
    if (size_t semi = text.find(';'); semi != std::string::npos)
      interp = text.substr(0, semi), sel = text.substr(semi + 1);
    size_t subs = 0, dims = 0;
    std::string bad;
    if (!interp.empty()) {
      size_t start = 0;
      while (bad.empty()) {
        size_t comma = interp.find(',', start);
        std::string sub = interp.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        ++subs;
        size_t k = 0;
        bool ignore = !sub.empty() && sub[0] == 'I';
        if (!sub.empty() && std::string_view("ID123").find(sub[0]) != std::string_view::npos) ++k;
        if (!ignore) ++dims;
        if (sub.size() > 3) bad = "the sub-string `" + sub + "` has more than 3 characters (LRM 9.21.2)";
        for (size_t j = k; j < sub.size() && bad.empty(); ++j)
          if (std::string_view("CLE").find(sub[j]) == std::string_view::npos || ignore)
            bad = "`" + std::string(1, sub[j]) + "` in `" + sub +
                  "` is no interpolation or extrapolation character (Table 9-30, 9-31)";
        if (sub.size() - k > 2 && bad.empty())
          bad = "the sub-string `" + sub + "` has more than 2 extrapolation characters";
        if (comma == std::string::npos) break;
        start = comma + 1;
      }
      if (bad.empty() && dims != N)
        bad = "the control string has " + std::to_string(dims) + " dimension(s), but " + std::to_string(N) +
              " table input(s) are given";
    }
    long selector = 1;
    if (bad.empty() && !sel.empty()) {
      char* end = nullptr;
      selector = std::strtol(sel.c_str(), &end, 10);
      if (*end != '\0' || selector < 1) bad = "the dependent selector `" + sel + "` is not a column number from 1";
    }
    size_t columns = fileMode ? 0 : M;
    if (fileMode && !fileName.empty()) {  // the file as it is at compile time, if it is there
      std::string dir;
      if (!c_.ts.files.empty()) {
        std::string root = c_.sm.path(c_.ts.files[0]);
        if (size_t slash = root.rfind('/'); slash != std::string::npos) dir = root.substr(0, slash + 1);
      }
      for (const std::string& path : {fileName, dir + fileName}) {
        const auto text = readSource(path);
        if (!text) continue;
        std::istringstream in(*text);
        for (std::string l; columns == 0 && std::getline(in, l);) {
          if (size_t hash = l.find('#'); hash != std::string::npos) l.erase(hash);
          size_t words = 0;
          bool inWord = false;
          for (char ch : l) {
            bool space = ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r';
            if (!space && !inWord) ++words;
            inWord = !space;
          }
          columns = words;
        }
        break;
      }
    }
    size_t leading = subs ? subs : N;
    if (bad.empty() && columns > 0 && leading + static_cast<size_t>(selector) > columns)
      bad = "dependent variable " + std::to_string(selector) + " names no dependent column: the data has " +
            std::to_string(columns) + " column(s)";
    if (!bad.empty()) {
      tableError(NodeId(args[next - 1]), bad);
      return errorExpr(n);
    }
  } else if (!fileMode && N + 1 > M) {
    tableError(NodeId(args[s]),
               std::to_string(N) + " table input(s) need at least " + std::to_string(N + 1) + " data arrays");
    return errorExpr(n);
  }
  ids.push_back(intImm(fileMode ? 0 : 1, n).v);
  ids.push_back(intImm(static_cast<int32_t>(M), n).v);
  for (HExprId e : inputs) ids.push_back(e.v);
  for (HExprId e : source) ids.push_back(e.v);
  ids.push_back(control.valid() ? control.v
                                : add(HOp::Const, Type::String, c_.pool.getString(c_.strings.intern("")).v, 0, n).v);
  if (c.mode != Ctx::Analog) {
    c_.diags.report(DiagId::SemaWrongContext, span(n))
        .arg("`$table_model`")
        .arg(c.mode == Ctx::Constant ? "a constant expression" : "a digital process");
    return errorExpr(n);
  }
  uint32_t x = static_cast<uint32_t>(m_.extra.size());
  m_.extra.push_back(static_cast<uint32_t>(ids.size()));
  m_.extra.insert(m_.extra.end(), ids.begin(), ids.end());
  return add(HOp::Call, Type::Real, static_cast<uint32_t>(Builtin::TableModel), x, n);
}

// noise_table(vector | file [, name]), noise_table_log (LRM 4.6.4.3, 4.6.4.4): (frequency,
// power) pairs from an array parameter (or a part-select of one), an assignment pattern,
// or a file named by a string literal or string parameter. Zero in every large-signal
// analysis, like the other noise functions.
HExprId Analyzer::noiseTableCall(NodeId n, Builtin b, Ctx& c) {
  std::string_view fname = info(b).spelling;
  std::span<const uint32_t> args = ast_.list(n);
  auto bad = [&](NodeId at, const std::string& why) {
    c_.diags.report(DiagId::SemaOperatorArgValue, span(at)).arg(fname).arg("the table").arg(why);
    return errorExpr(n);
  };
  if (args.empty() || args.size() > 2) {
    c_.diags.report(DiagId::SemaArgCount, span(n)).arg(fname).arg("1 or 2").arg(static_cast<long long>(args.size()));
    return errorExpr(n);
  }
  NodeId a0 = unwrap(NodeId(args[0]));
  ScratchVec<HExprId> elems;
  bool file = false;
  if (isPattern(a0)) {
    ArrayVal v = arrayValue(a0, c);
    if (!v.ok) return errorExpr(n);
    elems = v.elems;
  } else if (ast_.kind(a0) == NodeKind::RangeSelect && ast_.kind(ast_.lhsNode(a0)) == NodeKind::Ident) {  // tbl[2:7]
    const Entity* e = scope_.find(sym(ast_.mainToken(ast_.lhsNode(a0))));
    if (!e || e->kind != Entity::Param || !m_.params[e->index].isArray() || m_.params[e->index].dims.size() != 1)
      return bad(a0, "must select from a one-dimensional array parameter");
    const HParam& p = m_.params[e->index];
    Ctx cc;
    cc.mode = Ctx::Constant;
    uint32_t bounds = ast_.rhs(a0);
    auto lo = quietConst(expr(ast_.pairFirst(bounds), cc)), hi = quietConst(expr(ast_.pairSecond(bounds), cc));
    if (!lo || !hi || !lo->isNumeric() || !hi->isNumeric()) return bad(a0, "must have constant bounds");
    int64_t l = static_cast<int64_t>(lo->asReal()), r = static_cast<int64_t>(hi->asReal());
    int64_t cl = p.dims[0].cell(l), cr = p.dims[0].cell(r);
    if (cl < 0 || cr < 0) return bad(a0, "must select elements inside the parameter's range");
    for (int64_t k = std::min(cl, cr); k <= std::max(cl, cr); ++k) elems.push_back(p.elems[static_cast<size_t>(k)]);
  } else if (ast_.kind(a0) == NodeKind::Ident && scope_.find(sym(ast_.mainToken(a0))) &&
             scope_.find(sym(ast_.mainToken(a0)))->kind == Entity::Param &&
             m_.params[scope_.find(sym(ast_.mainToken(a0)))->index].isArray()) {
    const std::vector<HExprId>& all = m_.params[scope_.find(sym(ast_.mainToken(a0)))->index].elems;
    elems.assign(all.begin(), all.end());
  } else {
    HExprId f = expr(a0, c);
    if (isError(f)) return errorExpr(n);
    if (m_.type(f) != Type::String || (!isStringLiteral(f) && m_.op(f) != HOp::ParamRef))
      return bad(a0, "must be an array or a file name (a string literal or string parameter)");
    file = true;
    elems.push_back(f);
  }
  if (!file) {
    if (elems.size() < 2 || elems.size() % 2 != 0) return bad(a0, "must hold (frequency, power) pairs");
    ScratchVec<double> freqs;
    for (size_t k = 0; k < elems.size(); k += 2)
      if (auto v = quietConst(elems[k]); v && v->isNumeric()) {
        double fq = v->asReal();
        if (std::find(freqs.begin(), freqs.end(), fq) != freqs.end()) {
          char buf[40];
          std::snprintf(buf, sizeof buf, "%g", fq);
          return bad(a0, std::string("must not list a frequency twice (") + buf + " appears twice)");
        }
        if (b == Builtin::NoiseTableLog && fq <= 0.0)
          return bad(a0, "must have positive frequencies (a logarithmic table)");
        freqs.push_back(fq);
      }
  }
  HExprId name = add(HOp::Const, Type::String, c_.pool.getString(c_.strings.intern("")).v, 0, n);
  if (args.size() == 2) {
    HExprId nm = expr(NodeId(args[1]), c);
    if (!isError(nm) && m_.type(nm) != Type::String) return bad(NodeId(args[1]), "name must be a string");
    if (!isError(nm)) name = nm;
  }
  if (c.mode != Ctx::Analog) {
    c_.diags.report(DiagId::SemaWrongContext, span(n)).arg("`" + std::string(fname) + "`").arg("this context");
    return errorExpr(n);
  }
  if (c.initialTok != 0 && inAnalogInitial(c, span(n), "the small-signal function `" + std::string(fname) + "`"))
    return errorExpr(n);
  // 0 in every large-signal analysis; the call (name, then the file name or the
  // (frequency, power) elements) is a noise generator of the module (AmirDevice::noise).
  uint32_t x = static_cast<uint32_t>(m_.extra.size());
  m_.extra.push_back(static_cast<uint32_t>(elems.size() + 1));
  m_.extra.push_back(name.v);
  for (HExprId e : elems) m_.extra.push_back((file ? e : toReal(e)).v);
  return add(HOp::Call, Type::Real, static_cast<uint32_t>(b), x, n);
}

}  // namespace vams::sema
