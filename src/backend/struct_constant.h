// A constant that a C program reads as the structure S (vams_model, OsdiDescriptor): its numbers are the members of an
// ordinary S, its addresses are LLVM values set by member. LLVM gets 32-bit words and pointers at the offsets the C++
// compiler gave them, so there is one description of the layout: the header the host includes.
#pragma once
#include <cstring>
#include <map>
#include <type_traits>
#include <vector>

#include "llvm_unit.h"

namespace vams::be {

template <class S>
class StructConstant {
  static_assert(std::is_trivially_copyable_v<S> && alignof(S) == 8);

 public:
  S numbers;  // its pointers stay null: address() below

  StructConstant() { std::memset(&numbers, 0, sizeof numbers); }  // the padding too, and all of a union

  template <class T, class Of>
  void address(T* Of::*member, LLVMValueRef value) {
    address(offsetOf(member), value);
  }
  void address(size_t offset, LLVMValueRef value) { addresses_[offset] = value; }

  // The first `size` bytes of it.
  LLVMValueRef value(const Unit& x, size_t size = sizeof(S)) const {
    const char* bytes = reinterpret_cast<const char*>(&numbers);
    std::vector<LLVMValueRef> fields;
    for (size_t at = 0; at < size;) {
      if (const auto it = addresses_.find(at); it != addresses_.end() && it->second) {
        fields.push_back(it->second);
        at += sizeof(void*);
      } else {
        uint32_t word;
        std::memcpy(&word, bytes + at, sizeof word);
        fields.push_back(x.ci32(word));
        at += sizeof word;
      }
    }
    return LLVMConstStructInContext(x.c, fields.data(), static_cast<unsigned>(fields.size()), 0);
  }

 private:
  template <class T, class Of>
  size_t offsetOf(T Of::*member) const {  // Of: S, or the first member's type (OsdiDescriptor in OsdiDescriptor_0_5)
    const Of& of = reinterpret_cast<const Of&>(numbers);
    return static_cast<size_t>(reinterpret_cast<const char*>(&(of.*member)) - reinterpret_cast<const char*>(&of));
  }
  std::map<size_t, LLVMValueRef> addresses_;  // by offset
};

}  // namespace vams::be
