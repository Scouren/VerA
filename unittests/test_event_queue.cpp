// The event queue (include/vams/dig/event_queue.h) against a plain model of it, and what the kernel does on it that no
// transcript shows.
#include <map>
#include <random>

#include "../src/run/digital_sim.h"
#include "helpers.h"
#include "vams/dig/event_queue.h"

using namespace vams;
using namespace vams::dig;

namespace {
struct Numbered {
  uint32_t id = 0;
};

// Events run in the order of their times, then regions, then as they came. Each schedules others, at distances from
// none to far behind the wheel.
struct Model {
  EventQueue<Numbered> queue;
  std::map<uint64_t, std::array<std::vector<uint32_t>, 4>> waiting;
  std::mt19937_64 random{7};
  uint32_t next = 0, ran = 0;
  uint64_t now = 0;
  bool right = true;

  void add(uint64_t time, size_t region) {
    waiting[time][region].push_back(next);
    queue.schedule(time, {next++}, static_cast<sim::Region>(region));
  }
  uint64_t distance() {
    constexpr uint64_t kFar[] = {0, 1, 3, 63, 64, 65, 4095, 4096, 4097, 100'000, uint64_t(1) << 40};
    return random() % 2 ? random() % 8 : kFar[random() % std::size(kFar)];
  }

  void beginSlot(uint64_t t) {
    right = right && !waiting.empty() && waiting.begin()->first == t && t >= now;
    now = t;
  }
  void execute(const Numbered& ev) {
    auto& regions = waiting.begin()->second;
    size_t r = 0;
    while (r < 4 && regions[r].empty()) ++r;
    right = right && r < 4 && regions[r].front() == ev.id;
    if (!right) return queue.stop();
    regions[r].erase(regions[r].begin());
    if (r)  // a region becomes the active one as a whole (but for the last, which is not left)
      if (r < 3) regions[0] = std::move(regions[r]), regions[r].clear();
    for (uint64_t n = ++ran < 60'000 ? random() % 3 : 0; n; --n) {
      const uint64_t ahead = distance();
      add(now + ahead, r == 3 && !ahead ? 3 : random() % 8 ? 0 : 1 + random() % 2);
    }
  }
  void endOfSlot() {
    auto& regions = waiting.begin()->second;
    if (std::ranges::all_of(regions, &std::vector<uint32_t>::empty)) waiting.erase(waiting.begin());
  }
};
}  // namespace

TEST(events_run_by_time_region_and_order) {
  Model m;
  for (uint32_t i = 0; i < 50; ++i) m.add(m.distance(), i % 4);
  m.queue.run(m);
  CHECK(m.right);
  CHECK(m.waiting.empty() && m.queue.empty());
  CHECK(m.ran == m.next && m.ran > 1000);
}

TEST(events_for_the_past_are_for_now) {
  struct Client {
    EventQueue<Numbered> queue;
    std::vector<std::pair<uint64_t, uint32_t>> ran;
    void beginSlot(uint64_t) {}
    void execute(const Numbered& ev) {
      ran.emplace_back(queue.now(), ev.id);
      if (ev.id == 1) queue.schedule(3, {2});
    }
    void endOfSlot() {}
  } c;
  c.queue.schedule(10, {1});
  c.queue.schedule(20, {3});
  c.queue.run(c);
  CHECK(c.ran == (std::vector<std::pair<uint64_t, uint32_t>>{{10, 1}, {10, 2}, {20, 3}}));
}

// Gates that never settle and take no time: the run says so and ends, and its list of events does not grow for ever.
TEST(a_loop_of_gates_without_time_ends_the_run) {
  auto c = compileText(
      "module t; reg go; wire a, b; nand g1(a, go, b); bufif1 (pull0, pull1) #0 g2(b, a, 1'b1);\n"
      "initial begin go = 0; #5 go = 1; #5 $display(\"not reached\"); end endmodule",
      {"--stop-after=parse"}, "test.v");
  resolveTokens(c->tokens, c->sm, c->strings, c->pool, c->tokenValues);
  std::string out;
  DigitalRunOptions options;
  options.inputs = {"test.v"};
  options.eventBudget = 100'000;
  Sim sim(c->ast, c->tokens, c->sm, c->strings, c->tokenValues, options, c->diags, out, {});
  CHECK(sim.elaborate());
  CHECK(sim.run() == 3);
  CHECK(sim.now == 5);
  CHECK(out.empty());
}
