// The digital half of a split Verilog-AMS design in a compiled program: dig::KernelHalf
// (vams/dig/half.h, the one `vamsc --run` uses) over the kernel the program's image fills.
// The analog half is the compiled device of runtime/vams_tb.cpp; vamssim's runMixed runs
// the two (`vams_mixed`, vams_model.h).
#include <cstdlib>
#include <cstring>
#include <memory>

#include "vams/dig/half.h"
#include "vams_dig.h"
#include "vams/sim/transcript.h"

namespace vams::dig {
namespace {

// One analysis' digital half; the diagnostics of every half go to the session's list.
struct Session {
  const vd_program* program;
  ProgramKernel::DiagList list;
};

class ProgramHalf final : public KernelHalf {
 public:
  ProgramHalf(Session& s, std::string* out) : k_(makeKernel(s.program)) {
    if (!k_) return;
    // the runner's transcript, in order
    k_->fio.toStdout = [out](std::string_view text) {
      sim::toTranscript(*out, text);
    };
    k_->diagList = &s.list;
    k_->reportElaboration();
    k_->start();
    attach(k_.get(), k_->info.linkObjs, k_->info.linkWreal);
  }
  bool ok() const { return k_ != nullptr; }

 private:
  std::unique_ptr<ProgramKernel> k_;
};

}  // namespace
}  // namespace vams::dig

using namespace vams::dig;

extern "C" {
void* vd_mixed_session_new(const void* program) {
  return new Session{static_cast<const vd_program*>(program), {}};
}
// The links between the two halves (a vams::MixedLinks), as the compiler planned them.
int vd_mixed_links(void* session, void* links) {
  std::unique_ptr<ProgramKernel> k(makeKernel(static_cast<Session*>(session)->program));
  if (!k) return 0;
  *static_cast<vams::MixedLinks*>(links) = k->info.links;
  return 1;
}
// A vams::DigitalHalf* printing into the std::string *out.
void* vd_mixed_half_new(void* session, void* out) {
  auto* h = new ProgramHalf(*static_cast<Session*>(session), static_cast<std::string*>(out));
  if (!h->ok()) {
    delete h;
    return nullptr;
  }
  return static_cast<vams::DigitalHalf*>(h);
}
// The halves' diagnostics as `vamsc --run` prints them after the transcript (malloc'd).
char* vd_mixed_session_end(void* session) {
  auto* s = static_cast<Session*>(session);
  std::string text = renderSorted(s->list.diags);
  delete s;
  char* out = static_cast<char*>(std::malloc(text.size() + 1));
  std::memcpy(out, text.c_str(), text.size() + 1);
  return out;
}
}
