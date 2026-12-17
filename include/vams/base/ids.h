// Strongly typed 32-bit handles. Rule of the code base: pass 4-byte ids, never pointers
// into compiler data. Ids survive reallocation, serialise as-is, and halve the size of
// every reference compared with a 64-bit pointer.
#pragma once
#include <compare>
#include <functional>

#include "vams/base/config.h"

namespace vams {

template <class Tag>
struct Id {
  uint32_t v = kNone32;
  constexpr Id() = default;
  constexpr explicit Id(uint32_t x) : v(x) {}
  constexpr bool valid() const { return v != kNone32; }
  constexpr auto operator<=>(const Id&) const = default;
};

#define VAMS_ID(Name)   \
  struct Name##Tag_ {}; \
  using Name = ::vams::Id<Name##Tag_>

VAMS_ID(FileId);      // a source file known to the SourceManager
VAMS_ID(Symbol);      // an interned string
VAMS_ID(InternId);    // an interned type or constant value (InternPool)
VAMS_ID(TokenId);     // index into a TokenStream
VAMS_ID(NodeId);      // index into an Ast (0 is the root, and doubles as "no node" in child slots)
VAMS_ID(NetId);       // index into HModule::nets
VAMS_ID(ParamId);     // index into HModule::params
VAMS_ID(VarId);       // index into HModule::vars
VAMS_ID(BranchId);    // index into HModule::branches
VAMS_ID(HExprId);     // index into HModule::exprs
VAMS_ID(HStmtId);     // index into HModule::stmts

static_assert(sizeof(NodeId) == 4, "ids must stay 4 bytes");

}  // namespace vams

template <class Tag>
struct std::hash<vams::Id<Tag>> {
  static size_t operator()(vams::Id<Tag> id) noexcept { return std::hash<uint32_t>()(id.v); }
};
