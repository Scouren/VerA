// The incremental engine: demand-driven, memoised queries with dependency tracking and
// early cut-off (the model of rustc's query system and salsa, kept small).
//
//   * A query is a pure function of its key and of the other queries it reads.
//   * While a query runs, every query it reads is recorded as a dependency.
//   * Inputs are set from outside; changing one starts a new revision.
//   * On the next demand a memo is reused if none of its dependencies changed. If one
//     did, the query re-runs, and if its *fingerprint* comes out the same, it counts as
//     unchanged: queries that depend on it are not re-run (early cut-off). That is what
//     stops an edit inside one module from recompiling the others.
//
// Batch compilation does not use this file at all: the driver calls the same stage
// functions directly, so one-shot builds pay nothing for incrementality.
//
// What a query type must provide is spelled out by the `Query` concept below.
#pragma once
#include <concepts>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "vams/base/hash.h"

namespace vams {

enum class QueryKind : uint8_t {
#define QUERY(name, cli) name,
#include "vams/defs/queries.def"
  Count_
};
constexpr size_t kNumQueryKinds = static_cast<size_t>(QueryKind::Count_);
inline constexpr std::string_view kQueryNames[] = {
#define QUERY(name, cli) cli,
#include "vams/defs/queries.def"
};

struct QueryKey {
  QueryKind kind;
  uint64_t a = 0, b = 0;
  bool operator==(const QueryKey&) const = default;
};

class QueryDb;

// A query: a kind, a value type, a pure compute function and a fingerprint.
template <class Q>
concept Query = requires(QueryDb& db, void* context, const QueryKey& key, const typename Q::Value& value) {
  { Q::kind } -> std::convertible_to<QueryKind>;
  { Q::compute(db, context, key) } -> std::convertible_to<typename Q::Value>;
  { Q::fingerprint(value) } -> std::same_as<uint64_t>;
};
// A query whose value can be written to a byte buffer (the on-disk cache hook).
template <class Q>
concept SerializableQuery = Query<Q> && requires(const typename Q::Value& value, std::string& out) { Q::serialize(value, out); };

class QueryDb {
 public:
  using Revision = uint64_t;
  struct Stats {
    uint32_t executed[kNumQueryKinds] = {};
    uint32_t reused[kNumQueryKinds] = {};
  };

  void setContext(void* context) { context_ = context; }
  Revision revision() const { return revision_; }
  const Stats& stats() const { return stats_; }
  void resetStats() { stats_ = Stats(); }
  size_t memoCount() const { return memos_.size(); }

  // Reads a query, computing or revalidating it as needed, and records the dependency.
  template <Query Q>
  const typename Q::Value& get(uint64_t a, uint64_t b = 0) {
    QueryKey key{Q::kind, a, b};
    if (!frames_.empty() && frames_.back()) frames_.back()->push_back(key);
    Memo& m = memos_[key];
    if (!m.isInput) {
      m.refresh = &refresh<Q>;
      ensure<Q>(key, m);
    }
    VAMS_ASSERT(m.value != nullptr);
    return *static_cast<const typename Q::Value*>(m.value.get());
  }

  // Sets an input. A changed fingerprint starts a new revision.
  template <Query Q>
  void setInput(uint64_t a, typename Q::Value value, uint64_t b = 0) {
    Memo& m = memos_[QueryKey{Q::kind, a, b}];
    uint64_t fp = Q::fingerprint(value);
    if (!m.value || fp != m.fingerprint) {
      if (m.value) ++revision_;   // a brand-new input cannot invalidate anything
      m.changedAt = revision_;
    }
    m.value = std::make_shared<typename Q::Value>(std::move(value));
    m.fingerprint = fp;
    m.isInput = true;
  }
  template <Query Q>
  bool hasInput(uint64_t a, uint64_t b = 0) const {
    auto it = memos_.find(QueryKey{Q::kind, a, b});
    return it != memos_.end() && it->second.isInput;
  }

  // Runs `f` without recording dependencies. Only correct when what `f` reads is
  // already covered by the fingerprint of a recorded dependency (see session.cpp).
  template <std::invocable F>
  decltype(auto) untracked(F&& f) {
    frames_.push_back(nullptr);
    struct Pop {
      std::vector<std::vector<QueryKey>*>& frames;
      ~Pop() { frames.pop_back(); }
    } pop{frames_};
    return f();
  }

  // Hook for an on-disk cache: serialises one memo of a query type that supports it.
  // Persisting the dependency graph across runs builds on this.
  template <SerializableQuery Q>
  bool serialize(uint64_t a, uint64_t b, std::string& out) const {
    auto it = memos_.find(QueryKey{Q::kind, a, b});
    if (it == memos_.end() || !it->second.value) return false;
    Q::serialize(*static_cast<const typename Q::Value*>(it->second.value.get()), out);
    return true;
  }

 private:
  struct Memo {
    std::shared_ptr<void> value;
    uint64_t fingerprint = 0;
    Revision verifiedAt = 0;   // last revision in which this memo was known to be current
    Revision changedAt = 0;    // last revision in which its value actually changed
    std::vector<QueryKey> deps;
    void (*refresh)(QueryDb&, const QueryKey&) = nullptr;
    bool isInput = false, inProgress = false;
  };
  struct KeyHash {
    static size_t operator()(const QueryKey& k) { return static_cast<size_t>(hashCombine(hashCombine(static_cast<uint64_t>(k.kind), k.a), k.b)); }
  };

  template <Query Q>
  static void refresh(QueryDb& db, const QueryKey& key) { db.ensure<Q>(key, db.memos_[key]); }

  template <Query Q>
  void ensure(const QueryKey& key, Memo& m) {
    if (m.value && m.verifiedAt == revision_) return;
    if (m.inProgress) ice("query cycle");
    size_t kind = static_cast<size_t>(Q::kind);
    if (m.value && dependenciesUnchanged(m)) {
      m.verifiedAt = revision_;
      ++stats_.reused[kind];
      return;
    }
    m.inProgress = true;
    std::vector<QueryKey> deps;
    frames_.push_back(&deps);
    auto value = std::make_shared<typename Q::Value>(Q::compute(*this, context_, key));
    frames_.pop_back();
    uint64_t fp = Q::fingerprint(*value);
    if (!m.value || fp != m.fingerprint) m.changedAt = revision_;   // otherwise: early cut-off
    m.value = std::move(value);
    m.fingerprint = fp;
    m.deps = std::move(deps);
    m.verifiedAt = revision_;
    m.inProgress = false;
    ++stats_.executed[kind];
  }

  bool dependenciesUnchanged(const Memo& m) {
    for (const QueryKey& d : m.deps) {
      Memo& dep = memos_[d];
      if (!dep.isInput && dep.refresh) dep.refresh(*this, d);   // bring it up to date first
      if (dep.changedAt > m.verifiedAt) return false;
    }
    return true;
  }

  std::unordered_map<QueryKey, Memo, KeyHash> memos_;   // node-based: references stay valid
  std::vector<std::vector<QueryKey>*> frames_;          // dependency lists of the queries in progress
  Revision revision_ = 1;
  Stats stats_;
  void* context_ = nullptr;
};

}  // namespace vams
