// A token stream made from another one (rewriter.h).
#include "rewriter.h"

#include <algorithm>

#include "vams/lex/lexer.h"

namespace vams::mixed {

Rewriter::Tok Rewriter::ident(std::string_view name) {
  if (std::ranges::all_of(name, [](char ch) { return isIdentChar(ch); })) return tok(TK::Identifier, name);
  return tok(TK::Identifier, "\\" + std::string(name));  // (tok() ends it with a line)
}

void Rewriter::dropListItems(std::span<const uint32_t> starts, const std::vector<bool>& gone, uint32_t first,
                             uint32_t last, const hier::TokenExtents& extents) {
  const auto kept = static_cast<size_t>(std::ranges::count(gone, false));
  if (kept == 0 && !gone.empty()) return drop(first, last);
  bool before = false;  // an item that stays precedes
  for (size_t j = 0; j < starts.size(); ++j) {
    if (!gone[j]) {
      before = true;
      continue;
    }
    size_t end = j;
    while (end + 1 < starts.size() && gone[end + 1]) ++end;
    // The run goes with the comma after it, or, at the end of the list, with the one before it.
    if (end + 1 < starts.size())
      drop(starts[j], starts[end + 1] - 1);
    else if (before)
      drop(extents.operandEnd(starts[j - 1]) + 1, extents.operandEnd(starts[end]));
    j = end;
  }
}

TokenStream Rewriter::build(const std::string& name, std::vector<uint32_t>* origin) {
  struct Pending {
    uint32_t outIndex, offset;
  };
  std::vector<Pending> pending;
  TokenStream out;
  out.files = in_.files;
  std::vector<uint32_t> newIndex(in_.size() + 1, 0);
  auto emit = [&](const Tok& t) {
    if (t.synth) {
      pending.push_back(Pending{out.size(), t.v});
      out.toks.push(t.kind, 0u);
    } else {
      out.toks.push(in_.kind(t.v), in_.loc(t.v).raw);
    }
    if (origin) origin->push_back(t.synth ? kNone32 : t.v);
  };
  auto ins = ins_.begin();
  auto repl = repl_.begin();
  for (uint32_t t = 0; t < in_.size();) {
    while (ins != ins_.end() && ins->first < t) ++ins;  // (an edit inside a replaced range is dropped)
    while (repl != repl_.end() && repl->first < t) ++repl;
    newIndex[t] = out.size();
    if (ins != ins_.end() && ins->first == t) {
      for (const Tok& k : ins->second) emit(k);
      ++ins;
    }
    if (repl != repl_.end() && repl->first == t) {
      for (const Tok& k : repl->second.with) emit(k);
      const uint32_t end = std::min(std::max(repl->second.end, t) + 1, in_.size());
      std::fill(newIndex.begin() + t + 1, newIndex.begin() + end, out.size());
      t = end;
      continue;
    }
    // Up to the next edit the tokens are copied as they are.
    uint32_t next = in_.size();
    if (ins != ins_.end()) next = std::min(next, ins->first);
    if (repl != repl_.end()) next = std::min(next, repl->first);
    const uint32_t at = out.toks.grow(next - t);
    std::copy_n(in_.toks.col<TokenStream::Kind>() + t, next - t, out.toks.col<TokenStream::Kind>() + at);
    std::copy_n(in_.toks.col<TokenStream::Loc>() + t, next - t, out.toks.col<TokenStream::Loc>() + at);
    for (uint32_t u = t + 1; u < next; ++u) newIndex[u] = at + (u - t);
    if (origin)
      for (uint32_t u = t; u < next; ++u) origin->push_back(u);
    t = next;
  }
  newIndex[in_.size()] = out.size();
  if (!synth_.empty() || pending.empty()) {
    FileId f = sm_.addVirtualFile(name, synth_);
    for (const Pending& p : pending) out.toks.at<TokenStream::Loc>(p.outIndex) = sm_.loc(f, p.offset).raw;
  }
  for (TokenStream::Mark m : in_.marks) {
    m.token = newIndex[std::min<uint32_t>(m.token, in_.size())];
    out.marks.push_back(m);
  }
  out.markTexts = in_.markTexts;
  return out;
}

}  // namespace vams::mixed
