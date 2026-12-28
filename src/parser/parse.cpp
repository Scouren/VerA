// parse(): a token stream -> a syntax tree, in parts on several threads when that pays.
//
// The top level of a source is a list of items, and at the start of an item the parser
// has no memory of the ones before it (if they had no errors). So the token stream is cut
// between modules, every part is parsed into a tree of its own, and the trees are put
// behind one another: the node ids and list positions of a part move by what the parts
// before it hold, which is exactly what they would have been in one parse.
//
// A part that reports anything, or does not end where the next one starts, makes the
// result worthless: then the whole stream is parsed again in one go. The tree and the
// diagnostics are therefore the same for any number of threads and parts.
#include <algorithm>
#include <array>
#include <cstring>

#include "parser_impl.h"
#include "vams/base/thread_pool.h"
#include "vams/sema/sema.h"

namespace vams {
namespace {
struct ParsePart {
  uint32_t begin = 0, end = 0;
  Ast ast;
  std::vector<uint32_t> items;
  bool ok = false;
  uint32_t firstNode = 0, firstExtra = 0;  // where the part's own nodes and lists go
};

// How the two operand columns of a node move with its part: 0xFFFFFFFF where the column
// is a node id, or an index into `extra`.
struct Relocation {
  uint32_t lhsNode, rhsNode, lhsExtra, rhsExtra;
};
constexpr auto kRelocation = [] {
  std::array<Relocation, kNumNodeKinds> t{};
  auto node = [](Slot s) {
    return s == Slot::N ? ~0u : 0u;
  };
  auto extra = [](Slot s) {
    return s == Slot::P || s == Slot::RB || s == Slot::RE ? ~0u : 0u;
  };
  for (size_t i = 0; i < kNumNodeKinds; ++i)
    t[i] = {node(kNodeInfo[i].lhs), node(kNodeInfo[i].rhs), extra(kNodeInfo[i].lhs), extra(kNodeInfo[i].rhs)};
  return t;
}();
// A node id of the part: 0 stays "none".
uint32_t moved(uint32_t node, uint32_t by) {
  return node + (by & (0u - static_cast<uint32_t>(node != 0)));
}

void place(const ParsePart& p, Ast& out) {
  const uint32_t n = p.ast.size() - 1;  // without the part's Root
  const uint32_t byNode = p.firstNode - 1, byExtra = p.firstExtra;
  std::memcpy(out.nodes.col<Ast::Kind>() + p.firstNode, p.ast.nodes.col<Ast::Kind>() + 1, n * sizeof(NodeKind));
  std::memcpy(out.nodes.col<Ast::MainToken>() + p.firstNode, p.ast.nodes.col<Ast::MainToken>() + 1,
              n * sizeof(uint32_t));
  const NodeKind* kind = p.ast.nodes.col<Ast::Kind>() + 1;
  const uint32_t *lhs = p.ast.nodes.col<Ast::Lhs>() + 1, *rhs = p.ast.nodes.col<Ast::Rhs>() + 1;
  uint32_t *toLhs = out.nodes.col<Ast::Lhs>() + p.firstNode, *toRhs = out.nodes.col<Ast::Rhs>() + p.firstNode;
  for (uint32_t i = 0; i < n; ++i) {
    const Relocation& r = kRelocation[idx(kind[i])];
    toLhs[i] = moved(lhs[i], byNode & r.lhsNode) + (byExtra & r.lhsExtra);
    toRhs[i] = moved(rhs[i], byNode & r.rhsNode) + (byExtra & r.rhsExtra);
  }
  uint32_t* extra = out.extra.data() + p.firstExtra;
  for (size_t i = 0; i < p.ast.extra.size(); ++i) extra[i] = moved(p.ast.extra[i], byNode);
}

// Cuts [0, n) at `module` keywords that follow an `endmodule`, into parts of at least
// `target` tokens.
std::vector<ParsePart> cut(const TokenStream& ts, uint32_t target) {
  const TokenKind* k = ts.toks.col<TokenStream::Kind>();
  const uint32_t n = ts.size();
  std::vector<ParsePart> parts;
  uint32_t begin = 0;
  while (begin < n) {
    uint32_t at = n;
    if (n - begin > target + target / 2)
      for (const TokenKind *p = k + begin + target, *last = k + n - 1;;) {
        p = static_cast<const TokenKind*>(
            std::memchr(p, static_cast<int>(TokenKind::KwEndmodule), static_cast<size_t>(last - p)));
        if (p == nullptr) break;
        ++p;
        if (*p == TokenKind::KwModule) {
          at = static_cast<uint32_t>(p - k);
          break;
        }
      }
    ParsePart part;
    part.begin = begin;
    part.end = at;
    parts.push_back(std::move(part));
    begin = at;
  }
  return parts;
}

bool parseInParts(const TokenStream& ts, const SourceManager& sm, Language language, ThreadPool& threads, Ast& out) {
  constexpr uint32_t kMinPart = 4096;  // tokens: some 100 us of work
  if (ts.size() < 2 * kMinPart) return false;
  std::vector<ParsePart> parts = cut(ts, std::max(kMinPart, ts.size() / (threads.size() * 4)));
  if (parts.size() < 2) return false;
  threads.parallelFor(
      parts.size(),
      [&](size_t i) {
        DiagSink sink;
        ParsePart& p = parts[i];
        p.ok = Parser(ts, sm, language, sink, p.ast).runPart(p.begin, p.end, p.items) && sink.all().empty();
      },
      1);
  uint32_t nodes = 1, extra = 0;
  size_t items = 0;
  for (ParsePart& p : parts) {
    if (!p.ok) return false;
    p.firstNode = nodes;
    p.firstExtra = extra;
    nodes += p.ast.size() - 1;
    extra += static_cast<uint32_t>(p.ast.extra.size());
    items += p.items.size();
  }
  out.nodes.clear();
  out.sideAttributes.clear();
  out.nodes.grow(nodes);
  out.extra.resize(extra + items);
  threads.parallelFor(parts.size(), [&](size_t i) { place(parts[i], out); }, 1);
  uint32_t at = extra;
  for (const ParsePart& p : parts) {
    for (uint32_t item : p.items) out.extra[at++] = moved(item, p.firstNode - 1);
    for (auto [node, attrs] : p.ast.sideAttributes)
      out.sideAttributes.emplace_back(moved(node, p.firstNode - 1), moved(attrs, p.firstNode - 1));
  }
  out.nodes.at<Ast::Kind>(0) = NodeKind::Root;
  out.nodes.at<Ast::MainToken>(0) = 0;
  out.nodes.at<Ast::Lhs>(0) = extra;
  out.nodes.at<Ast::Rhs>(0) = at;
  return true;
}
}  // namespace

// `real cos;`: the analog operators and the math functions are reserved (LRM Annex B), but
// they are identifiers to the parser, and sema refuses such a declaration (VA0635). Sema does
// not run after a syntax error, so the variables it would refuse are reported here: a source
// with several reserved names gets all of its errors in one run.
static void reservedVariables(const TokenStream& ts, const SourceManager& sm, DiagSink& diags, const Ast& ast) {
  for (uint32_t i = 1; i < ast.size(); ++i) {
    if (ast.kind(NodeId(i)) != NodeKind::VarDecl) continue;
    for (uint32_t c : ast.list(NodeId(i))) {
      if (ast.kind(NodeId(c)) != NodeKind::Ident && ast.kind(NodeId(c)) != NodeKind::Declarator) continue;
      uint32_t tok = ast.mainToken(NodeId(c));
      std::string_view name = tokenText(ts, sm, tok);
      if (ts.kind(tok) != TokenKind::Identifier || name.starts_with('\\') ||
          (!TokenValues::nameInfo(name).reserved && name != "net_resolution"))
        continue;
      if (inKeywordSet(name, TokenValues::nameInfo(name).reserved, ts.keywordSetAt(tok)))  // (LRM 10.6)
        diags.report(DiagId::SemaReservedName, DiagSpan::token(tok)).arg(name).label("a reserved word");
    }
  }
}

void parse(const TokenStream& ts, const SourceManager& sm, Language language, DiagSink& diags, Ast& out,
           ThreadPool* threads) {
  // The parser reads the token at its cursor without a bound check: the cursor starts inside the
  // stream and advance() stops at an Eof, so all it needs is that the stream ends with one.
  check(ts.size() != 0 && ts.kind(ts.size() - 1) == TokenKind::Eof, "parse: the token stream does not end with Eof");
  const uint32_t before = diags.errorCount();
  if (threads == nullptr || !parseInParts(ts, sm, language, *threads, out)) Parser(ts, sm, language, diags, out).run();
  if (language != Language::Verilog && diags.errorCount() != before) reservedVariables(ts, sm, diags, out);
  out.noteKinds();
}

}  // namespace vams
