// The text of --emit=core: how LLVM's own printing is made portable, constants, templates (core_facts.h).
#include <algorithm>
#include <bit>
#include <format>

#include "core_facts.h"

namespace vams::be {

std::string number(double v) {
  return std::format("double 0x{:016X}", std::bit_cast<uint64_t>(v));
}

void CoreTables::table(std::string_view name, std::string_view constant) {
  tables += std::format("@core.{} = private unnamed_addr constant {}, align 8\n", name, constant);
}
std::string CoreTables::text(std::string_view s) {
  std::string bytes;
  for (const char ch : s) bytes += std::format("\\{:02X}", static_cast<unsigned char>(ch));
  tables +=
      std::format("@core.text{} = private unnamed_addr constant [{} x i8] c\"{}\\00\"\n", texts, s.size() + 1, bytes);
  return std::format("ptr @core.text{}", texts++);
}

// The text of LLVM's constant `[n x type] [...]`, one element for an empty list: a table always has an address.
std::string arrayOf(std::string_view type, const std::vector<std::string>& elements) {
  if (elements.empty()) return std::format("[1 x {}] zeroinitializer", type);
  std::string text = std::format("[{} x {}] [", elements.size(), type);
  for (size_t k = 0; k < elements.size(); ++k) text += (k ? ", " : "") + elements[k];
  return text + "]";
}

// A template with the values of a model in it.
std::string coreFilled(std::string_view rest, const std::map<std::string, std::string>& values) {
  std::string out;
  for (size_t at; (at = rest.find("${")) != std::string_view::npos;) {
    const size_t end = rest.find('}', at);
    out += rest.substr(0, at);
    out += values.at(std::string(rest.substr(at + 2, end - at - 2)));
    rest.remove_prefix(end + 1);
  }
  return out.append(rest);
}

// What LLVM prints, without the machine it was made for, and with constants as every version reads them: LLVM 23 writes
// `f0x3FF0...`, `+inf` and `+qnan` where the ones before have the bits alone.
std::string portableIr(std::string_view printed) {
  static constexpr std::pair<std::string_view, std::string_view> kSpelled[] = {{"+inf", "0x7FF0000000000000"},
                                                                               {"-inf", "0xFFF0000000000000"},
                                                                               {"+qnan", "0x7FF8000000000000"},
                                                                               {"-qnan", "0xFFF8000000000000"},
                                                                               {"f0x", "0x"}};
  std::string out;
  while (!printed.empty()) {
    const size_t end = std::min(printed.find('\n'), printed.size());
    std::string_view line = printed.substr(0, end);
    printed.remove_prefix(std::min(end + 1, printed.size()));
    if (line.starts_with(';') || line.starts_with("target ") || line.starts_with("source_filename") ||
        line.starts_with("attributes #"))
      continue;
    bool quoted = false;
    for (size_t i = 0; i < line.size();) {
      quoted ^= line[i] == '"';
      const bool word = !quoted && i > 0 && (line[i - 1] == ' ' || line[i - 1] == '(');
      if (word && line[i] == '#') {  // a group of attributes
        while (i < line.size() && line[i] != ' ') ++i;
        continue;
      }
      const auto* spelled =
          word ? std::ranges::find_if(kSpelled, [&](const auto& s) { return line.substr(i).starts_with(s.first); })
               : std::end(kSpelled);
      if (spelled != std::end(kSpelled))
        out += spelled->second, i += spelled->first.size();
      else
        out += line[i++];
    }
    out += '\n';
  }
  return out;
}

// Parses and verifies the whole; everything called has a body.
std::string mistakeInIr(const std::string& text) {
  LLVMContextRef context = LLVMContextCreate();
  LLVMMemoryBufferRef buffer = LLVMCreateMemoryBufferWithMemoryRangeCopy(text.data(), text.size(), "core");
  LLVMModuleRef mod = nullptr;
  char* message = nullptr;
  std::string error;
  if (LLVMParseIRInContext(context, buffer, &mod, &message))
    error = "the text of --emit=core is no LLVM IR (a compiler bug): " + takeMessage(message);
  else
    error = invalidity(mod, "the text of --emit=core");
  for (LLVMValueRef f = error.empty() ? LLVMGetFirstFunction(mod) : nullptr; f && error.empty();
       f = LLVMGetNextFunction(f)) {
    size_t length = 0;
    const char* called = LLVMGetValueName2(f, &length);
    if (!LLVMGetFirstBasicBlock(f) && !std::string_view(called, length).starts_with("llvm.") &&
        !std::string_view(called, length).starts_with("vera_v"))
      error = "--emit=core calls `" + std::string(called, length) + "`, which has no body (a compiler bug)";
  }
  if (mod) LLVMDisposeModule(mod);
  LLVMContextDispose(context);
  return error;
}

}  // namespace vams::be
