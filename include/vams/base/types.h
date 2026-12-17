// The scalar value types of the language, and the transient value used by the
// compile-time evaluator. Durable constants live in the InternPool as InternIds.
#pragma once
#include "vams/base/ids.h"

namespace vams {

// Kept to one byte so it packs into SoA columns and 16-byte IR instructions.
enum class Type : uint8_t { Error, Real, Integer, String, Void };

constexpr const char* typeName(Type t) {
  switch (t) {
    case Type::Error: return "<error>";
    case Type::Real: return "real";
    case Type::Integer: return "integer";
    case Type::String: return "string";
    case Type::Void: return "void";
  }
  std::unreachable();
}

struct ConstValue {
  Type type = Type::Error;
  double r = 0;
  int64_t i = 0;
  Symbol s;
  static ConstValue real(double v) { ConstValue c; c.type = Type::Real; c.r = v; return c; }
  static ConstValue integer(int64_t v) { ConstValue c; c.type = Type::Integer; c.i = v; return c; }
  static ConstValue string(Symbol v) { ConstValue c; c.type = Type::String; c.s = v; return c; }
  bool isNumeric() const { return type == Type::Real || type == Type::Integer; }
  double asReal() const { return type == Type::Integer ? static_cast<double>(i) : r; }
};

}  // namespace vams
