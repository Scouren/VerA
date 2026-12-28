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

HExprId Analyzer::tableError(NodeId call, NodeId at, const std::string& what) {
  c_.diags.report(DiagId::SemaTableModel, span(at)).arg(what);
  return errorExpr(call);
}

namespace {

// What is wrong with a constant control string (LRM 9.21.2, tables 9-30 to 9-32) for `inputs` table inputs and data of
// `columns` columns (0: not known); "" if nothing. `L,3CC;2`: per dimension how it interpolates and extrapolates, and
// which dependent column is read.
std::string controlStringFault(const std::string& text, size_t inputs, size_t columns) {
  const size_t semicolon = text.find(';');
  const std::string interpolation = text.substr(0, semicolon);
  size_t parts = 0, dimensions = 0;
  for (size_t start = 0; !interpolation.empty() && start != std::string::npos;) {
    const size_t comma = interpolation.find(',', start);
    const std::string part = interpolation.substr(start, comma == std::string::npos ? comma : comma - start);
    start = comma == std::string::npos ? comma : comma + 1;
    ++parts;
    const bool ignored = part.starts_with('I');
    if (!ignored) ++dimensions;
    if (part.size() > 3) return "the sub-string `" + part + "` has more than 3 characters (LRM 9.21.2)";
    const size_t degree = !part.empty() && std::string_view("ID123").contains(part[0]) ? 1 : 0;
    for (char ch : part.substr(degree))
      if (ignored || !std::string_view("CLE").contains(ch))
        return "`" + std::string(1, ch) + "` in `" + part +
               "` is no interpolation or extrapolation character (Table 9-30, 9-31)";
    if (part.size() - degree > 2) return "the sub-string `" + part + "` has more than 2 extrapolation characters";
  }
  if (parts != 0 && dimensions != inputs)
    return "the control string has " + std::to_string(dimensions) + " dimension(s), but " + std::to_string(inputs) +
           " table input(s) are given";
  long dependent = 1;
  if (semicolon != std::string::npos && semicolon + 1 < text.size()) {
    const std::string selector = text.substr(semicolon + 1);
    char* end = nullptr;
    dependent = std::strtol(selector.c_str(), &end, 10);
    if (*end != '\0' || dependent < 1) return "the dependent selector `" + selector + "` is not a column number from 1";
  }
  const size_t independent = parts != 0 ? parts : inputs;
  if (columns != 0 && independent + static_cast<size_t>(dependent) > columns)
    return "dependent variable " + std::to_string(dependent) + " names no dependent column: the data has " +
           std::to_string(columns) + " column(s)";
  return {};
}

// The columns of the first line of a table file that holds data (`#` starts a comment); 0: none.
size_t columnsOf(const std::string& table) {
  std::istringstream lines(table);
  for (std::string line; std::getline(lines, line);) {
    std::istringstream words(line.substr(0, line.find('#')));
    size_t columns = 0;
    for (std::string word; words >> word;) ++columns;
    if (columns != 0) return columns;
  }
  return 0;
}

}  // namespace

// The columns of the file as it is at compile time, looked for from here and beside the source; 0: not there.
size_t Analyzer::fileColumns(const std::string& name) const {
  if (name.empty()) return 0;
  std::string beside;
  if (!c_.ts.files.empty()) {
    const std::string source = c_.sm.path(c_.ts.files[0]);
    beside = source.substr(0, source.rfind('/') + 1);
  }
  for (const std::string& path : {name, beside + name})
    if (const auto table = readSource(path)) return columnsOf(*table);
  return 0;
}

HExprId Analyzer::tableModelCall(NodeId n, Ctx& c) {
  std::span<const uint32_t> args = ast_.list(n);
  ScratchVec<HExprId> inputs;
  TableSource source;
  size_t next = 0;
  for (; next < args.size() && !isArrayArg(NodeId(args[next])) && !source.file; ++next) {
    const HExprId e = expr(NodeId(args[next]), c);
    if (isError(e)) return errorExpr(n);
    if (m_.type(e) != Type::String) {
      inputs.push_back(toReal(e));
      continue;
    }
    source.file = true;
    source.values.push_back(e);
    if (isStringLiteral(e)) source.name = literalText(e);
  }
  if (inputs.empty()) return tableError(n, n, "no table inputs before the data source");
  if (!source.file && next == args.size())
    return tableError(n, n, "no data source (a file name or arrays) after the table inputs");
  const NodeId data(args[source.file ? next - 1 : next]);
  if (!source.file && !tableArrays(n, args, next, source, c)) return errorExpr(n);

  HExprId control = stringImm("", n);
  bool isLiteral = false;
  if (next < args.size()) {
    const NodeId at(args[next++]);
    control = expr(at, c);
    if (isError(control)) return control;
    if (m_.type(control) != Type::String) return tableError(n, at, "the control string is a string");
    if (next != args.size()) return tableError(n, NodeId(args[next]), "unexpected argument after the control string");
    isLiteral = isStringLiteral(control);
    if (isLiteral) {
      const size_t columns = source.file ? fileColumns(source.name) : source.columns;
      const std::string fault = controlStringFault(std::string(literalText(control)), inputs.size(), columns);
      if (!fault.empty()) return tableError(n, at, fault);
    }
  }
  if (!isLiteral && !source.file && inputs.size() + 1 > source.columns)
    return tableError(n, data,
                      std::to_string(inputs.size()) + " table input(s) need at least " +
                          std::to_string(inputs.size() + 1) + " data arrays");
  if (c.mode != Ctx::Analog) {
    c_.diags.report(DiagId::SemaWrongContext, span(n))
        .arg("`$table_model`")
        .arg(c.mode == Ctx::Constant ? "a constant expression" : "a digital process");
    return errorExpr(n);
  }
  ScratchVec<uint32_t> ids;
  for (size_t v : {inputs.size(), size_t(!source.file), source.columns})
    ids.push_back(intImm(static_cast<int32_t>(v), n).v);
  for (HExprId e : inputs) ids.push_back(e.v);
  for (HExprId e : source.values) ids.push_back(e.v);
  ids.push_back(control.v);
  return callOf(Builtin::TableModel, Type::Real, ids, n);
}

// One data array: `{1.0, 3.0}` is a column too (9.21.1:3).
Analyzer::ArrayVal Analyzer::tableArray(NodeId n, Ctx& c) {
  if (ast_.kind(n) != NodeKind::Concat) return arrayValue(n, c);
  ArrayVal a;
  for (uint32_t id : ast_.list(n)) {
    a.elems.push_back(expr(NodeId(id), c));
    if (isError(a.elems.back())) return {};
  }
  a.shape = {static_cast<uint32_t>(a.elems.size())};
  a.ok = true;
  return a;
}

// The data arrays from args[next] on: a column each. A two-dimensional one (LRM 9.21) holds what a file does: a row
// per point, its columns the independent and then the dependent variables.
bool Analyzer::tableArrays(NodeId n, std::span<const uint32_t> args, size_t& next, TableSource& source, Ctx& c) {
  const size_t first = next;
  size_t length = 0;
  for (; next < args.size() && isArrayArg(NodeId(args[next])); ++next) {
    const NodeId at = unwrap(NodeId(args[next]));
    const ArrayVal a = tableArray(at, c);
    if (!a.ok) return false;
    const bool only = next == first && (next + 1 == args.size() || !isArrayArg(NodeId(args[next + 1])));
    if (a.shape.size() != 1 && !(a.shape.size() == 2 && only)) {
      tableError(n, at, "a data array has one dimension, or two if it is the only one");
      return false;
    }
    if (std::ranges::any_of(a.elems, [&](HExprId e) { return m_.type(e) == Type::String; })) {
      tableError(n, at, "a data array holds numbers");
      return false;
    }
    const size_t columns = a.shape.size() == 2 ? a.shape[1] : 1, rows = a.shape[0];
    if (next == first) length = rows;
    if (rows != length) {
      tableError(
          n, at,
          "the data arrays have different lengths (" + std::to_string(length) + " and " + std::to_string(rows) + ")");
      return false;
    }
    for (size_t column = 0; column < columns; ++column) {
      source.values.push_back(intImm(static_cast<int32_t>(rows), n));
      for (size_t row = 0; row < rows; ++row) source.values.push_back(toReal(a.elems[row * columns + column]));
    }
    source.columns += columns;
  }
  if (source.columns >= 2) return true;
  tableError(n, NodeId(args[first]), "a data source of arrays has at least one independent and one dependent array");
  return false;
}

// noise_table(vector | file [, name]), noise_table_log (LRM 4.6.4.3, 4.6.4.4). Zero in every large-signal analysis,
// like the other noise functions; the call (the name, then the file name or the elements) is a noise generator of the
// module (AmirDevice::noise).
HExprId Analyzer::noiseTableCall(NodeId n, Builtin b, Ctx& c) {
  const std::string name(info(b).spelling);
  std::span<const uint32_t> args = ast_.list(n);
  if (args.empty() || args.size() > 2) {
    c_.diags.report(DiagId::SemaArgCount, span(n)).arg(name).arg("1 or 2").arg(static_cast<long long>(args.size()));
    return errorExpr(n);
  }
  ScratchVec<HExprId> table;
  if (!noiseTable(n, unwrap(NodeId(args[0])), b, table, c)) return errorExpr(n);
  HExprId label = stringImm("", n);
  if (args.size() == 2) {
    label = expr(NodeId(args[1]), c);
    if (isError(label)) return label;
    if (m_.type(label) != Type::String) {
      c_.diags.report(DiagId::SemaOperatorArgValue, span(NodeId(args[1])))
          .arg(name)
          .arg("the name")
          .arg("must be a string");
      return errorExpr(n);
    }
  }
  if (c.mode != Ctx::Analog) {
    c_.diags.report(DiagId::SemaWrongContext, span(n)).arg("`" + name + "`").arg("this context");
    return errorExpr(n);
  }
  if (c.initialTok != 0 && inAnalogInitial(c, span(n), "the small-signal function `" + name + "`")) return errorExpr(n);
  ScratchVec<uint32_t> ids{label.v};
  for (HExprId e : table) ids.push_back((m_.type(e) == Type::String ? e : toReal(e)).v);
  return callOf(b, Type::Real, ids, n);
}

// The first argument of noise_table: (frequency, power) pairs from an array parameter, a part of one or an assignment
// pattern; or a file, named by a string literal or a string parameter. False after a diagnostic.
bool Analyzer::noiseTable(NodeId call, NodeId input, Builtin b, ScratchVec<HExprId>& out, Ctx& c) {
  auto bad = [&](const std::string& why) {
    c_.diags.report(DiagId::SemaOperatorArgValue, span(input))
        .arg(text(ast_.mainToken(call)))
        .arg("the table")
        .arg(why);
    return false;
  };
  const NodeId base = ast_.kind(input) == NodeKind::RangeSelect ? ast_.lhsNode(input) : input;
  const Entity* e = entityOf(base);
  const bool isArray = e && e->kind == Entity::Param && m_.params[e->index].isArray();
  if (isPattern(input)) {
    const ArrayVal v = arrayValue(input, c);
    if (!v.ok) return false;
    out = v.elems;
  } else if (isArray && base == input) {
    out.assign(m_.params[e->index].elems.begin(), m_.params[e->index].elems.end());
  } else if (base != input) {  // tbl[2:7]
    if (!isArray || m_.params[e->index].dims.size() != 1)
      return bad("must select from a one-dimensional array parameter");
    const HParam& p = m_.params[e->index];
    HDim part;
    if (!constBounds(input, part)) return bad("must have constant bounds");
    const int64_t left = p.dims[0].cell(part.left), right = p.dims[0].cell(part.right);
    if (left < 0 || right < 0) return bad("must select elements inside the parameter's range");
    const auto elems = std::span(p.elems).subspan(static_cast<size_t>(std::min(left, right)), part.size());
    out.assign(elems.begin(), elems.end());
  } else {
    const HExprId file = expr(input, c);
    if (isError(file)) return false;
    if (m_.type(file) != Type::String || (!isStringLiteral(file) && m_.op(file) != HOp::ParamRef))
      return bad("must be an array or a file name (a string literal or string parameter)");
    out.push_back(file);
    return true;
  }
  if (out.size() < 2 || out.size() % 2 != 0) return bad("must hold (frequency, power) pairs");
  ScratchVec<double> frequencies;
  for (size_t k = 0; k < out.size(); k += 2) {
    const auto v = quietConst(out[k]);
    if (!v || !v->isNumeric()) continue;
    const double f = v->asReal();
    if (std::ranges::contains(frequencies, f)) {
      char number[40];
      std::snprintf(number, sizeof number, "%g", f);
      return bad(std::string("must not list a frequency twice (") + number + " appears twice)");
    }
    if (b == Builtin::NoiseTableLog && f <= 0.0) return bad("must have positive frequencies (a logarithmic table)");
    frequencies.push_back(f);
  }
  return true;
}

}  // namespace vams::sema
