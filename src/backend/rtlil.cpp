#include "vams/backend/rtlil.h"

namespace vams {

void emitRtlil(const Dmir&, const StringInterner&, DiagSink& diags, std::string&) {
  diags.report(DiagId::Unimplemented).arg("RTLIL output (--emit=rtlil)");
}

}  // namespace vams
