// base/: arena, SoA storage, interners, compile-time tables, thread pool.
#include <atomic>
#include <unordered_map>

#include "ut.h"
#include "vams/base/arena.h"
#include "vams/base/intern_pool.h"
#include "vams/base/static_table.h"
#include "vams/base/thread_pool.h"
#include "vams/elab/design.h"

using namespace vams;

TEST(arena_allocates_aligned_and_stable) {
  Arena arena(128);
  std::string_view a = arena.copy("hello");
  void* p = arena.allocate(24, 8);
  for (int i = 0; i < 1000; ++i) arena.allocate(40, 16);  // forces many chunks
  CHECK_EQ(a, std::string_view("hello"));                 // earlier allocations never move
  CHECK_EQ(reinterpret_cast<uintptr_t>(p) % 8, uintptr_t(0));
  CHECK(arena.chunkCount() > 1);
}

TEST(multi_array_is_struct_of_arrays) {
  MultiArray<uint8_t, uint32_t, uint32_t, uint32_t> t;
  static_assert(decltype(t)::kBytesPerRow == 13, "no padding between columns");
  for (uint32_t i = 0; i < 1000; ++i) CHECK_EQ(t.push(static_cast<uint8_t>(i), i * 2, i * 3, i * 5), i);
  CHECK_EQ(t.size(), 1000u);
  CHECK_EQ(t.at<1>(999), 1998u);
  CHECK_EQ(t.column<0>().size(), size_t(1000));  // one contiguous column per field
  CHECK_EQ(t.bytesUsed(), size_t(13000));
}

TEST(string_interner_gives_equal_ids_for_equal_text) {
  StringInterner in;
  Symbol a = in.intern("resistor"), b = in.intern("capacitor"), c = in.intern(std::string("resi") + "stor");
  CHECK(a == c);
  CHECK(a != b);
  CHECK_EQ(in.str(b), std::string_view("capacitor"));
  CHECK(!in.find("inductor").valid());
  for (int i = 0; i < 5000; ++i) in.intern("n" + std::to_string(i));  // table growth keeps ids stable
  CHECK(in.intern("resistor") == a);
}

TEST(intern_pool_makes_equality_an_integer_compare) {
  InternPool pool;
  CHECK(pool.typeId(Type::Real) == InternId(static_cast<uint32_t>(Type::Real)));
  CHECK(pool.getReal(1.5) == pool.getReal(1.5));
  CHECK(pool.getReal(1.5) != pool.getInt(1));
  CHECK(pool.getReal(0.0) != pool.getReal(-0.0));  // bitwise identity
  CHECK_EQ(pool.value(pool.getInt(-42)).i, int64_t(-42));
  StringInterner s;
  InternPool::NatureKey k{s.intern("Voltage"), s.intern("V"), s.intern("V"), pool.getReal(1e-6)};
  InternId n = pool.getNature(k);
  CHECK(n == pool.getNature(k));
  CHECK(pool.nature(n).access == s.intern("V"));
  InternPool::Binding bind[] = {{s.intern("r"), pool.getReal(2e3)}};
  CHECK(pool.getParamEnv(bind) == pool.getParamEnv(bind));
  CHECK(pool.getParamEnv(bind) != pool.getParamEnv({}));
}

TEST(scope_table_is_direct_mapped) {
  ScopeTable<int> scope;
  scope.insert(Symbol(3), 30);
  scope.insert(Symbol(700), 7);
  CHECK_EQ(*scope.find(Symbol(700)), 7);
  CHECK(scope.find(Symbol(4)) == nullptr);
  scope.clear();
  CHECK(scope.find(Symbol(3)) == nullptr);
}

// Compile-time tables: these checks run inside the C++ compiler.
constexpr StaticStringMap<3> kMap{std::array<StrEntry, 3>{{{"pear", 2}, {"apple", 1}, {"zebra", 3}}}};
static_assert(kMap.find("apple") == 1 && kMap.find("zebra") == 3 && kMap.find("kiwi") == kNone32);
constexpr auto kHash = makePerfectHash<3, 16>(std::array<std::string_view, 3>{"module", "endmodule", "analog"});
static_assert(kHash.find("module") != kHash.find("analog"));
static_assert(fnv1a("abc") == fnv1a("abc") && fnv1a("abc") != fnv1a("abd"));

TEST(hashes_are_deterministic) {
  CHECK_EQ(hashString("vamsc"), hashString("vamsc"));
  CHECK(hashString("a") != hashString("b"));
  // Every length below the bulk kernel: the definition, a word at a time with the last one zero-extended.
  unsigned char text[136];
  for (size_t i = 0; i < sizeof text; ++i) text[i] = static_cast<unsigned char>(i * 37 + 11);
  for (size_t n = 0; n < kBulkHashBytes; ++n) {
    uint64_t h = 5 ^ (n * kFnvPrime);
    for (size_t at = 0; at <= n; at += 8) {
      uint64_t w = 0;
      std::memcpy(&w, text + 1 + at, std::min<size_t>(8, n - at));
      h = mix64(h ^ w ^ (n - at < 8 ? uint64_t(n - at) << 56 : 0));
    }
    CHECK_EQ(hashBytes(text + 1, n, 5), h);
  }
  CHECK_EQ(kMap.find("pear"), 2u);  // the constexpr table is usable at run time too
}

TEST(edit_distance) {
  CHECK_EQ(editDistance("sine", "sin"), size_t(1));
  CHECK_EQ(editDistance("resitor", "resistor"), size_t(1));
  CHECK_EQ(editDistance("abc", "abc"), size_t(0));
}

TEST(thread_pool_runs_every_index_once) {
  ThreadPool pool(4);
  std::vector<int> hits(1000, 0);
  std::atomic<int> total{0};
  pool.parallelFor(hits.size(), [&](size_t i) {
    ++hits[i];  // each index is owned by exactly one task
    ++total;
  });
  CHECK_EQ(total.load(), 1000);
  CHECK(std::ranges::all_of(hits, [](int h) { return h == 1; }));
  pool.parallelFor(0, [&](size_t) { ++total; });
  CHECK_EQ(total.load(), 1000);
}

TEST(scope_names_behave_as_a_map) {
  elab::ScopeNames names;
  std::unordered_map<uint32_t, uint32_t> reference;
  uint32_t x = 12345;
  for (int i = 0; i < 4000; ++i) {
    x = x * 1103515245u + 12345u;
    const uint32_t key = (x >> 8) % (i < 20 ? 7u : 3000u);
    CHECK_EQ(names.count(key), reference.count(key));
    CHECK_EQ(names.emplace(key, elab::Entity{elab::Entity::Object, static_cast<uint32_t>(i)}).second,
             reference.emplace(key, i).second);
    CHECK_EQ(names.size(), reference.size());
  }
  for (const auto& [key, id] : reference) CHECK_EQ(names.at(key).id, id);
  names[7000].id = 1;
  CHECK_EQ(names.find(7000)->second.id, 1u);
  CHECK(names.find(7001) == names.end());
}

TEST(grow_only_keeps_references_readable) {
  GrowOnly<LogicVec> t;
  t.push_back(LogicVec(100, 7));  // wide: its words are on the heap
  t.push_back(LogicVec(8, 5));
  t.keepOld();
  const LogicVec& wide = t[0];
  const LogicVec& narrow = t[1];
  const LogicVec* first = t.data();
  for (uint64_t i = 0; i < 5000; ++i) t.push_back(LogicVec(100, i));
  const std::vector<LogicVec> more(3000, LogicVec(9, 1));
  t.append(more.begin(), more.end());
  CHECK(t.data() != first);
  CHECK(wide == LogicVec(100, 7) && narrow == LogicVec(8, 5));
  CHECK_EQ(t.size(), size_t(8002));
  CHECK(t[0] == wide && t[1] == narrow && t[5001] == LogicVec(100, 4999) && t[8001] == LogicVec(9, 1));
}
