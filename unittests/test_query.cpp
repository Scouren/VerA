// query/: memoisation, dependency tracking and early cut-off, on a toy query graph.
//
//   text (input) -> length -> parity -> report
//
// `parity` only changes when the length flips between odd and even, so an edit that
// keeps the parity must not re-run `report`.
#include "ut.h"
#include "vams/query/query_engine.h"

using namespace vams;

namespace {
struct Counters {
  int length = 0, parity = 0, report = 0;
};
Counters& counters(void* ctx) { return *static_cast<Counters*>(ctx); }

// The toy graph borrows four kinds from queries.def; only the engine is under test.
struct TextQ {
  static constexpr QueryKind kind = QueryKind::Source;
  using Value = std::string;
  static Value compute(QueryDb&, void*, const QueryKey&) { return {}; }
  static uint64_t fingerprint(const Value& v) { return hashString(v); }
};
struct LengthQ {
  static constexpr QueryKind kind = QueryKind::Tokens;
  using Value = uint64_t;
  static Value compute(QueryDb& db, void* ctx, const QueryKey& key) {
    ++counters(ctx).length;
    return db.get<TextQ>(key.a).size();
  }
  static uint64_t fingerprint(const Value& v) { return v; }
};
struct ParityQ {
  static constexpr QueryKind kind = QueryKind::Ast;
  using Value = uint64_t;
  static Value compute(QueryDb& db, void* ctx, const QueryKey& key) {
    ++counters(ctx).parity;
    return db.get<LengthQ>(key.a) % 2;
  }
  static uint64_t fingerprint(const Value& v) { return v; }
};
struct ReportQ {
  static constexpr QueryKind kind = QueryKind::Elaborate;
  using Value = std::string;
  static Value compute(QueryDb& db, void* ctx, const QueryKey& key) {
    ++counters(ctx).report;
    return db.get<ParityQ>(key.a) ? "odd" : "even";
  }
  static uint64_t fingerprint(const Value& v) { return hashString(v); }
};
static_assert(Query<ReportQ> && !SerializableQuery<ReportQ>);
}  // namespace

TEST(queries_are_memoised) {
  Counters n;
  QueryDb db;
  db.setContext(&n);
  db.setInput<TextQ>(1, "abc");
  CHECK_EQ(db.get<ReportQ>(1), std::string("odd"));
  CHECK_EQ(db.get<ReportQ>(1), std::string("odd"));
  CHECK_EQ(n.length + n.parity + n.report, 3);   // each ran exactly once
}

TEST(a_changed_input_reruns_what_depends_on_it) {
  Counters n;
  QueryDb db;
  db.setContext(&n);
  db.setInput<TextQ>(1, "abc");
  db.get<ReportQ>(1);
  db.setInput<TextQ>(1, "abcd");
  CHECK_EQ(db.get<ReportQ>(1), std::string("even"));
  CHECK_EQ(n.report, 2);
}

TEST(early_cutoff_stops_the_cascade) {
  Counters n;
  QueryDb db;
  db.setContext(&n);
  db.setInput<TextQ>(1, "abc");
  db.get<ReportQ>(1);
  db.setInput<TextQ>(1, "abcde");   // length 3 -> 5: parity unchanged
  CHECK_EQ(db.get<ReportQ>(1), std::string("odd"));
  CHECK_EQ(n.length, 2);
  CHECK_EQ(n.parity, 2);   // had to re-run to find out...
  CHECK_EQ(n.report, 1);   // ...that nothing downstream needs to
  CHECK_EQ(db.stats().reused[static_cast<size_t>(QueryKind::Elaborate)], 1u);
}

TEST(setting_an_input_to_the_same_value_changes_nothing) {
  Counters n;
  QueryDb db;
  db.setContext(&n);
  db.setInput<TextQ>(1, "abc");
  db.get<ReportQ>(1);
  QueryDb::Revision before = db.revision();
  db.setInput<TextQ>(1, "abc");
  CHECK_EQ(db.revision(), before);
  db.get<ReportQ>(1);
  CHECK_EQ(n.length, 1);
}

TEST(keys_are_independent) {
  Counters n;
  QueryDb db;
  db.setContext(&n);
  db.setInput<TextQ>(1, "abc");
  db.setInput<TextQ>(2, "xy");
  db.get<ReportQ>(1);
  db.get<ReportQ>(2);
  db.setInput<TextQ>(2, "xyz");
  db.get<ReportQ>(1);   // key 1 does not depend on input 2
  CHECK_EQ(n.report, 2);
  CHECK_EQ(db.get<ReportQ>(2), std::string("odd"));
  CHECK_EQ(n.report, 3);
}

TEST(untracked_reads_record_no_dependency) {
  QueryDb db;
  Counters n;
  db.setContext(&n);
  db.setInput<TextQ>(1, "abc");
  size_t len = db.untracked([&] { return db.get<TextQ>(1).size(); });
  CHECK_EQ(len, size_t(3));
}
