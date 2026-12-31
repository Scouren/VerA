// The SIMD layer: every kernel variant against the scalar reference, the hash table
// that probes with SIMD, the two-word keys, and the chunked thread pool.
#include <atomic>
#include <cstring>
#include <random>
#include <set>

#include "helpers.h"
#include "vams/base/flat_index.h"
#include "vams/base/thread_pool.h"
#include "vams/lex/token_tables.h"
#include "vams/simd/kernels.h"

using namespace vams;

namespace {

// Text that looks like source: identifiers, numbers, operators, comments, odd bytes.
std::string randomText(std::mt19937& rng, size_t n) {
  static const char alphabet[] = "abcXYZ_$019 \t\n\r\f\v  ()+-*/<>=;,.`\"\\'#@{}[]!&|^~%?:*/*//";
  std::string s(n, ' ');
  for (char& c : s) {
    unsigned r = rng() % 100;
    c = r < 96 ? alphabet[rng() % (sizeof(alphabet) - 1)] : static_cast<char>(rng() % 256);
  }
  return s;
}

}  // namespace

TEST(simd_every_kernel_variant_matches_the_scalar_reference) {
  std::mt19937 rng(42);
  const simd::Kernels& ref = simd::scalarKernels();
  CHECK(simd::usableKernels().size() >= 2);  // the reference and at least one SIMD variant
  // Every length around the block sizes (16, 32, 64, 128), at several alignments.
  for (size_t n = 0; n <= 300; ++n) {
    std::string padded = std::string(n % 7, 'x') + randomText(rng, n) + std::string(64, '\0');
    const char* text = padded.data() + n % 7;
    size_t words = simd::bitmapWords(n);
    std::vector<uint64_t> want(4 * words), got(4 * words);
    auto maps = [&](std::vector<uint64_t>& v) {
      return simd::CharBitmaps{v.data(), v.data() + words, v.data() + 2 * words, v.data() + 3 * words};
    };
    ref.classify(text, n, maps(want));
    std::vector<uint32_t> wantLines(n + 1), gotLines(n + 1);
    size_t lines = ref.lineStarts(text, n, wantLines.data());
    CHECK_EQ(lines, ref.countByte(text, n, '\n'));
    for (const simd::Kernels* k : simd::usableKernels()) {
      std::ranges::fill(got, ~0ull);
      k->classify(text, n, maps(got));
      CHECK(got == want);
      CHECK_EQ(k->countByte(text, n, '\n'), lines);
      CHECK_EQ(k->lineStarts(text, n, gotLines.data()), lines);
      CHECK(std::equal(gotLines.begin(), gotLines.begin() + static_cast<std::ptrdiff_t>(lines), wantLines.begin()));
      CHECK_EQ(k->hash(text, n, n), ref.hash(text, n, n));
      for (size_t from : {size_t(0), n / 3, n}) {
        const uint8_t* bytes = reinterpret_cast<const uint8_t*>(text);
        CHECK_EQ(k->findEither(bytes, from, n, '(', ';'), ref.findEither(bytes, from, n, '(', ';'));
      }
    }
  }
  // Words that differ, at every length around the bitmap's words.
  std::vector<uint64_t> is(200), was(200), one(4), two(4);
  for (size_t n = 0; n < 199; ++n) {
    for (size_t i = 0; i < 200; ++i) is[i] = rng(), was[i] = rng() % 4 ? is[i] : is[i] ^ uint64_t(1) << rng() % 64;
    for (const simd::Kernels* k : simd::usableKernels()) {
      k->differ(is.data() + 1, was.data() + 1, n, one.data()), ref.differ(is.data() + 1, was.data() + 1, n, two.data());
      for (size_t w = 0; w <= n / 64; ++w) CHECK_EQ(one[w], two[w]);
    }
  }
  // Lines of a value change dump: variables of every width, anywhere in a word, with unknown bits or without.
  for (int round = 0; round < 500; ++round) {
    std::vector<uint8_t> state(1024);
    for (uint8_t& v : state) v = static_cast<uint8_t>(rng() % 3 ? rng() : rng() % 2 * 255);
    const std::vector<uint8_t> zeros(8);
    std::vector<simd::DumpLine> lines(64);
    std::vector<simd::DumpPlace> places(64);
    for (size_t i = 0; i < 64; ++i) {
      lines[i].width = static_cast<uint32_t>(rng() % 4 ? rng() % 64 + 1 : 1);
      lines[i].tailSize = static_cast<uint8_t>(rng() % 6 + 2);
      for (uint8_t k = 0; k < lines[i].tailSize; ++k) lines[i].tail[k] = static_cast<char>('!' + rng() % 90);
      places[i] = {&state[rng() % 1016], rng() % 2 ? &state[rng() % 1016] : zeros.data(),
                   static_cast<uint32_t>(rng() % (65 - lines[i].width))};
    }
    const uint64_t which = uint64_t(rng()) << 32 | rng();
    std::vector<char> want(64 * simd::kDumpLine), got(64 * simd::kDumpLine);
    std::vector<simd::DumpLine> after = lines;
    const size_t size =
        static_cast<size_t>(ref.dumpLines(want.data(), after.data(), places.data(), which) - want.data());
    for (const simd::Kernels* k : simd::usableKernels()) {
      std::vector<simd::DumpLine> now = lines;
      const char* const end = k->dumpLines(got.data(), now.data(), places.data(), which);
      CHECK_EQ(std::string_view(got.data(), static_cast<size_t>(end - got.data())),
               std::string_view(want.data(), size));
      for (size_t i = 0; i < 64; ++i) CHECK(now[i].a == after[i].a && now[i].b == after[i].b);
    }
  }
  // A long input: many stripes, so the hash's periodic scramble is exercised.
  std::string big = randomText(rng, 70000);
  for (const simd::Kernels* k : simd::usableKernels())
    CHECK_EQ(k->hash(big.data(), big.size(), 7), ref.hash(big.data(), big.size(), 7));
}

TEST(simd_hash_depends_on_every_byte_the_length_and_the_seed) {
  std::string a(1000, 'a');
  const simd::Kernels& k = simd::kernels();
  std::set<uint64_t> seen{k.hash(a.data(), a.size(), 0), k.hash(a.data(), a.size(), 1),
                          k.hash(a.data(), a.size() - 1, 0)};
  for (size_t i = 0; i < a.size(); i += 37) {
    std::string b = a;
    b[i] ^= 1;
    seen.insert(k.hash(b.data(), b.size(), 0));
  }
  CHECK_EQ(seen.size(), size_t(3 + (a.size() + 36) / 37));  // all different
}

TEST(simd_lexer_is_identical_under_every_kernel_variant) {
  std::mt19937 rng(7);
  std::string best = simd::kernels().name;
  for (int round = 0; round < 40; ++round) {
    std::string text = randomText(rng, 50 + rng() % 4000);
    SourceManager sm;
    FileId file = sm.addVirtualFile("t.vams", text);
    DiagSink d0;
    RawTokens want;
    CHECK(simd::selectKernels("scalar"));
    lex(sm, file, d0, want);
    for (const simd::Kernels* k : simd::usableKernels()) {
      CHECK(simd::selectKernels(k->name));
      DiagSink d;
      RawTokens got;
      lex(sm, file, d, got);
      CHECK_EQ(got.size(), want.size());
      CHECK_EQ(d.all().size(), d0.all().size());
      CHECK(std::memcmp(got.toks.col<RawTokens::Kind>(), want.toks.col<RawTokens::Kind>(), want.size()) == 0);
      CHECK(std::memcmp(got.toks.col<RawTokens::Offset>(), want.toks.col<RawTokens::Offset>(),
                        size_t(want.size()) * 4) == 0);
    }
  }
  CHECK(simd::selectKernels(best));
  CHECK(!simd::selectKernels("no-such-kernels"));
}

TEST(short_key_is_the_same_at_compile_time_and_from_padded_memory) {
  for (std::string_view s : {"", "a", "module", "endmodul", "endmodule", "enddiscipline", "pulsestyle_ondetect"}) {
    std::string padded = std::string(s) + std::string(16, '#');  // readable bytes after the key
    CHECK(shortKeyAt(padded.data(), s.size()) == shortKey(s));
  }
  CHECK(shortKey("abcdefgh") != shortKey("abcdefgi"));
  CHECK(shortKey("abc") != shortKey("abcd"));
  // The lexer's keyword lookup and the constexpr one agree on every keyword and near miss.
  for (size_t k = kFirstKeyword; k < kNumTokens; ++k) {
    std::string spelling(kTokenInfo[k].spelling), padded = spelling + std::string(16, '\0');
    CHECK(keywordAt(padded.data(), spelling.size()) == static_cast<TokenKind>(k));
    CHECK(keywordAt(padded.data(), spelling.size() - 1) ==
          keywordOrIdentifier(std::string_view(spelling).substr(0, spelling.size() - 1)));
    padded[spelling.size() - 1] = '_';
    CHECK(keywordAt(padded.data(), spelling.size()) == TokenKind::Identifier);
  }
}

TEST(flat_index_finds_what_was_inserted_through_growth_and_clear) {
  std::vector<uint64_t> keys;
  FlatIndex index;
  std::mt19937_64 rng(1);
  auto hashOf = [&](uint32_t i) {
    return mix64(keys[i]);
  };
  for (int round = 0; round < 2; ++round) {
    for (uint32_t i = 0; i < 5000; ++i) {
      keys.push_back(rng() % 4000);  // duplicates on purpose
      uint64_t key = keys.back();
      uint32_t found = index.find(mix64(key), [&](uint32_t p) { return keys[p] == key; });
      if (found == FlatIndex::kAbsent)
        index.insert(mix64(key), static_cast<uint32_t>(keys.size() - 1), hashOf);
      else
        CHECK_EQ(keys[found], key);
    }
    std::set<uint64_t> distinct(keys.begin(), keys.end());
    CHECK_EQ(size_t(index.size()), distinct.size());
    for (uint64_t key : distinct)
      CHECK(index.find(mix64(key), [&](uint32_t p) { return keys[p] == key; }) != FlatIndex::kAbsent);
    CHECK(index.find(mix64(999999), [&](uint32_t p) { return keys[p] == 999999; }) == FlatIndex::kAbsent);
    index.clear();
    CHECK_EQ(index.size(), 0u);
    CHECK(index.find(mix64(keys[0]), [&](uint32_t p) { return keys[p] == keys[0]; }) == FlatIndex::kAbsent);
    keys.clear();
  }
}

TEST(thread_pool_chunks_cover_every_index_for_any_grain) {
  ThreadPool pool(3);
  for (size_t n : {size_t(1), size_t(2), size_t(7), size_t(1000), size_t(4097)})
    for (size_t grain : {size_t(0), size_t(1), size_t(3), size_t(5000)}) {
      std::vector<std::atomic<int>> hits(n);
      pool.parallelFor(n, [&](size_t i) { ++hits[i]; }, grain);
      for (size_t i = 0; i < n; ++i) CHECK_EQ(hits[i].load(), 1);
    }
}

TEST(source_text_is_padded_and_line_tables_use_the_kernels) {
  SourceManager sm;
  FileId f = sm.addVirtualFile("a.va", "one\ntwo\n\nfour");
  std::string_view text = sm.text(f);
  CHECK_EQ(text.size(), size_t(13));
  for (size_t i = 0; i < kSourcePadding; ++i) CHECK_EQ(text.data()[text.size() + i], '\0');
  CHECK_EQ(sm.lineCol(sm.loc(f, 0)).line, 1u);
  CHECK_EQ(sm.lineCol(sm.loc(f, 4)).line, 2u);
  CHECK_EQ(sm.lineCol(sm.loc(f, 9)).line, 4u);
  CHECK_EQ(sm.lineCol(sm.loc(f, 11)).col, 3u);
}

TEST(sixteen_bytes_say_which_of_them_match) {
  std::mt19937 rng(7);
  for (int round = 0; round < 2000; ++round) {
    uint8_t bytes[16];
    for (uint8_t& b : bytes) b = static_cast<uint8_t>(rng() % 4 ? rng() % 3 : rng());
    const uint8_t wanted = static_cast<uint8_t>(rng() % 3);
    uint32_t same = 0, below = 0;
    for (uint32_t i = 0; i < 16; ++i) same |= uint32_t(bytes[i] == wanted) << i, below |= uint32_t(bytes[i] < 0x80) << i;
    const Bytes16 v = load16(bytes);
    CHECK_EQ(bits16(v == wanted), same);
    CHECK_EQ(bits16Portable(v == wanted), same);  // what processors other than x86-64 run
    CHECK_EQ(bits16(v < uint8_t{0x80}), below);
  }
}
