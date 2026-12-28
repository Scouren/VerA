// pp/protect: protected envelopes (IEEE 1364-2005 clause 28). The encodings, digests and
// DES against their published test vectors, the key provider, and the interpreter on
// envelopes built here with the same primitives.
#include "ut.h"
#include "vams/pp/protect.h"

using namespace vams::protect;

namespace {
// The encoders, whose decoders are under test (the compiler only reads envelopes).
constexpr char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
std::string base64Encode(std::string_view in) {
  std::string out;
  size_t i = 0;
  for (; i + 3 <= in.size(); i += 3) {
    uint32_t v =
        static_cast<uint8_t>(in[i]) << 16 | static_cast<uint8_t>(in[i + 1]) << 8 | static_cast<uint8_t>(in[i + 2]);
    for (int s = 18; s >= 0; s -= 6) out += kB64[(v >> s) & 63];
  }
  if (size_t rest = in.size() - i) {
    uint32_t v = static_cast<uint8_t>(in[i]) << 16 | (rest == 2 ? static_cast<uint8_t>(in[i + 1]) << 8 : 0);
    out += kB64[(v >> 18) & 63];
    out += kB64[(v >> 12) & 63];
    out += rest == 2 ? kB64[(v >> 6) & 63] : '=';
    out += '=';
  }
  return out;
}

std::string uuencode(std::string_view in) {
  auto ch = [](uint32_t v) {
    return v == 0 ? '`' : static_cast<char>(v + 32);
  };
  std::string out;
  for (size_t at = 0; at < in.size(); at += 45) {
    size_t n = std::min<size_t>(45, in.size() - at);
    out += ch(static_cast<uint32_t>(n));
    for (size_t i = 0; i < n; i += 3) {
      uint32_t v = 0;
      for (size_t k = 0; k < 3; ++k) v = v << 8 | (i + k < n ? static_cast<uint8_t>(in[at + i + k]) : 0u);
      for (int s = 18; s >= 0; s -= 6) out += ch((v >> s) & 63);
    }
    out += '\n';
  }
  out += "`\n";
  return out;
}

std::string hexEncode(std::string_view bytes) {
  static constexpr char d[] = "0123456789abcdef";
  std::string out;
  for (char c : bytes) {
    out += d[static_cast<uint8_t>(c) >> 4];
    out += d[static_cast<uint8_t>(c) & 15];
  }
  return out;
}

// CBC with the padding cbcDecrypt expects, over the library's block cipher: one key, or E(k1) D(k2) E(k3) (16 bytes: k3 = k1).
std::string cbcEncrypt(std::string_view key, std::string_view iv, std::string_view plain) {
  std::vector<Des> keys;
  for (size_t at = 0; at + 8 <= key.size(); at += 8)
    keys.emplace_back(reinterpret_cast<const uint8_t*>(key.data() + at));
  auto word = [](std::string_view b) {
    uint64_t v = 0;
    for (char c : b) v = v << 8 | static_cast<uint8_t>(c);
    return v;
  };
  std::string data(plain),
      out(iv.size() == 8 ? 0 : 8,
          '\0');  // no IV given: a zero block goes first (the reader takes the first block as the IV)
  data.append(8 - data.size() % 8, static_cast<char>(8 - data.size() % 8));
  uint64_t chain = iv.size() == 8 ? word(iv) : 0;
  for (size_t at = 0; at < data.size(); at += 8) {
    chain = keys[0].encrypt(word(std::string_view(data).substr(at, 8)) ^ chain);
    if (keys.size() > 1) chain = keys[keys.size() == 2 ? 0 : 2].encrypt(keys[1].decrypt(chain));
    for (int s = 56; s >= 0; s -= 8) out += static_cast<char>(chain >> s);
  }
  return out;
}

template <size_t N>
std::string hexOf(const std::array<uint8_t, N>& a) {
  return hexEncode(std::string_view(reinterpret_cast<const char*>(a.data()), N));
}
std::string unhex(std::string_view h) {
  return hexDecode(h).value_or("<bad hex>");
}
uint64_t u64(std::string_view h) {
  std::string b = unhex(h);
  uint64_t v = 0;
  for (char c : b) v = v << 8 | static_cast<uint8_t>(c);
  return v;
}
}  // namespace

TEST(protect_base64_rfc4648_vectors) {  // RFC 4648 section 10
  const char* plain[] = {"", "f", "fo", "foo", "foob", "fooba", "foobar"};
  const char* enc[] = {"", "Zg==", "Zm8=", "Zm9v", "Zm9vYg==", "Zm9vYmE=", "Zm9vYmFy"};
  for (int i = 0; i < 7; ++i) {
    CHECK_EQ(base64Encode(plain[i]), std::string(enc[i]));
    CHECK(base64Decode(enc[i]) == std::optional<std::string>(plain[i]));
  }
  CHECK(base64Decode("Zm9v\nYmFy\r\n") == std::optional<std::string>("foobar"));  // line breaks are not data
  CHECK(!base64Decode("Zm9v!"));
  CHECK(!base64Decode("Zm9"));       // not whole quanta
  CHECK(!base64Decode("Zg==Zg=="));  // data after the padding
  CHECK(!base64Decode("Zh=="));      // non-canonical: bits left over
}

TEST(protect_uuencode_round_trip) {
  CHECK_EQ(uuencode("Cat"), std::string("#0V%T\n`\n"));
  CHECK(uudecode("#0V%T\n`\n") == std::optional<std::string>("Cat"));
  std::string all;
  for (int i = 0; i < 256; ++i) all += static_cast<char>(i);
  CHECK(uudecode(uuencode(all)) == std::optional<std::string>(all));
  CHECK(!uudecode("#0v%T\n"));     // lower case is outside the alphabet
  CHECK(!uudecode("`\n#0V%T\n"));  // data after the terminator
}

TEST(protect_quoted_printable_rfc2045) {
  CHECK(quotedPrintableDecode("a=3Db") == std::optional<std::string>("a=b"));
  CHECK(quotedPrintableDecode("soft=\nbreak") == std::optional<std::string>("softbreak"));
  CHECK(quotedPrintableDecode("line  \nnext") ==
        std::optional<std::string>("line\nnext"));  // trailing blanks are not data
  CHECK(quotedPrintableDecode("x=20\ny") == std::optional<std::string>("x \ny"));
  CHECK(!quotedPrintableDecode("bad=G1"));
}

TEST(protect_md5_rfc1321_vectors) {  // RFC 1321 A.5
  CHECK_EQ(hexOf(md5("")), std::string("d41d8cd98f00b204e9800998ecf8427e"));
  CHECK_EQ(hexOf(md5("a")), std::string("0cc175b9c0f1b6a831c399e269772661"));
  CHECK_EQ(hexOf(md5("abc")), std::string("900150983cd24fb0d6963f7d28e17f72"));
  CHECK_EQ(hexOf(md5("message digest")), std::string("f96b697d7cb7938d525a2f31aaf161d0"));
  CHECK_EQ(hexOf(md5("abcdefghijklmnopqrstuvwxyz")), std::string("c3fcd3d76192e4007dfb496cca67e13b"));
  CHECK_EQ(hexOf(md5("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789")),
           std::string("d174ab98d277d9f5a5611c2c9f419d9f"));
  CHECK_EQ(hexOf(md5("12345678901234567890123456789012345678901234567890123456789012345678901234567890")),
           std::string("57edf4a22be3c955ac49da2e2107b67a"));
}

TEST(protect_sha1_fips180_vectors) {  // FIPS 180 examples
  CHECK_EQ(hexOf(sha1("abc")), std::string("a9993e364706816aba3e25717850c26c9cd0d89d"));
  CHECK_EQ(hexOf(sha1("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")),
           std::string("84983e441c3bd26ebaae4aa1f95129e5e54670f1"));
  CHECK_EQ(hexOf(sha1("")), std::string("da39a3ee5e6b4b0d3255bfef95601890afd80709"));
  CHECK_EQ(hexOf(sha1(std::string(1000000, 'a'))), std::string("34aa973cd4c4daa4f61eeb2bdbad27316534016f"));
}

TEST(protect_des_known_answers) {
  struct V {
    const char *key, *plain, *cipher;
  };
  const V vs[] = {
      {"133457799bbcdff1", "0123456789abcdef", "85e813540f0ab405"},  // the worked example of FIPS 46 tutorials
      {"0123456789abcdef", "4e6f772069732074", "3fa40e8a984d4815"},  // FIPS 81 Table B1, ECB "Now is t"
      {"0101010101010101", "8000000000000000", "95f8a5e5dd31d900"},  // NIST SP 800-17 variable plaintext, round 1
      {"0101010101010101", "0000000000000001", "166b40b44aba4bd6"},  // ... round 64
      {"8001010101010101", "0000000000000000", "95a8d72813daa94d"},  // NIST SP 800-17 variable key, round 1
  };
  for (const V& v : vs) {
    std::string k = unhex(v.key);
    Des des(reinterpret_cast<const uint8_t*>(k.data()));
    CHECK_EQ(des.encrypt(u64(v.plain)), u64(v.cipher));
    CHECK_EQ(des.decrypt(u64(v.cipher)), u64(v.plain));
  }
}

TEST(protect_des_cbc_fips81) {
  // FIPS 81 Table C1: CBC, key 0123456789abcdef, IV 1234567890abcdef, "Now is the time for all ".
  std::string key = unhex("0123456789abcdef"), iv = unhex("1234567890abcdef");
  std::string c = cbcEncrypt(key, iv, "Now is the time for all ");
  CHECK_EQ(hexEncode(c.substr(0, 24)), std::string("e5c7cdde872bf27c43e934008c389c0f683788499a7c05f6"));
  CHECK_EQ(c.size(), 32u);  // + one block of PKCS#7 padding
  CHECK(cbcDecrypt(key, iv, c) == std::optional<std::string>("Now is the time for all "));
  CHECK(!cbcDecrypt(unhex("1123456789abcdef"), iv, c));  // a wrong key: the padding is not valid
  CHECK(!cbcDecrypt(key, iv, c.substr(0, 20)));          // not whole blocks
  // No IV: the first block is the IV.
  std::string pre = cbcEncrypt(key, "", "x");
  CHECK_EQ(pre.size(), 16u);
  CHECK(cbcDecrypt(key, "", pre) == std::optional<std::string>("x"));
  // 3des-cbc with k1 = k2 = k3 is des-cbc.
  CHECK(cbcDecrypt(key + key + key, iv, c) == std::optional<std::string>("Now is the time for all "));
}

TEST(protect_key_ring) {
  KeyRing r;
  CHECK(r.loadText(R"({"profile": {"iv_hex": "1234567890abcdef", "padding": "PKCS#7, block size 8"},
                       "keys": [{"owner": "A", "name": "k", "key_hex": "0123456789abcdef"},
                                {"owner": "B", "name": "k", "key_hex": "133457799bbcdff1"}]})")
            .has_value());
  CHECK_EQ(hexEncode(r.iv), std::string("1234567890abcdef"));
  CHECK(r.find("A", "k") && r.find("A", "k")->bytes == unhex("0123456789abcdef"));
  CHECK(!r.find("", "k"));  // two owners: ambiguous without one
  CHECK(!r.find("C", "k"));
  KeyRing t;
  CHECK(t.loadText("# a comment\nkey Own name 0011223344556677\niv 8877665544332211\n").has_value());
  CHECK(t.find("", "name") != nullptr);
  CHECK(!t.addOption("short=0011").has_value());
  CHECK(!t.addOption("=0011223344556677").has_value());
  CHECK(t.addOption("x:y=00112233445566770011223344556677").has_value());  // 16 bytes: 3des
  CHECK(!t.setIv("1234").has_value());
  CHECK(!t.loadText("{\"keys\": [").has_value());
  CHECK(!t.loadText("{\"keys\": \"\\uZZZZ\"}").has_value());  // no hex digits: an error, not an exception
  CHECK(!t.loadText("{\"keys\": \"\\u12").has_value());
  CHECK(!t.loadText("bogus line\n").has_value());
}

TEST(protect_lexer_skips_encoded_lines) {
  std::string_view t = "`pragma protect data_block\nab/*cd\n\"ef\n`pragma protect end_protected\n";
  CHECK_EQ(encodedDataEnd(t, 7), t.find("`pragma protect end"));
  std::string_view k = "`pragma protect data_decrypt_key\nASNFZ4mrze8=\nnext\n";
  CHECK_EQ(encodedDataEnd(k, 7), k.find("next"));
  CHECK_EQ(encodedDataEnd("`pragma protect data_method=\"des-cbc\"\n", 7), 0u);
  CHECK_EQ(encodedDataEnd("`pragma other data_block\n", 7), 0u);
  CHECK_EQ(encodedDataEnd("`pragma protect comment=\"data_block\"\n", 7), 0u);  // inside a string
}

namespace {
const std::string kKey = "\x01\x23\x45\x67\x89\xab\xcd\xef", kIv = "\x12\x34\x56\x78\x90\xab\xcd\xef";
std::string block(std::string_view plain, std::string_view key = kKey) {
  return base64Encode(cbcEncrypt(key, kIv, plain));
}
std::string encoding(size_t bytes) {
  return "`pragma protect encoding=(enctype=\"base64\", bytes=" + std::to_string(bytes) + ")\n";
}
struct Run {
  KeyRing keys;
  Protector p{&keys};
  std::vector<Problem> problems;
  Run() {
    keys.iv = kIv;
    keys.keys.push_back(Key{"O", "k", kKey});
  }
  // Runs the `pragma protect directive at the start of `text`.
  Protector::Action at(std::string_view text) { return p.directive(text, text.find("protect") + 7, problems); }
};
}  // namespace

TEST(protect_envelope_decrypts_and_checks_digests) {
  const std::string plain = "reg r;\n";
  std::string enc = cbcEncrypt(kKey, kIv, plain);
  auto d = sha1(plain);
  std::string digest = cbcEncrypt(kKey, kIv, std::string(d.begin(), d.end()));
  std::string text =
      "`pragma protect begin_protected\n"
      "`pragma protect data_keyowner=\"O\", data_keyname=\"k\", data_method=\"des-cbc\"\n"
      "`pragma protect digest_keyowner=\"O\", digest_keyname=\"k\", digest_key_method=\"des-cbc\", "
      "digest_method=\"sha1\"\n" +
      encoding(enc.size()) + "`pragma protect data_block\n" + base64Encode(enc) + "\n" + encoding(digest.size()) +
      "`pragma protect digest_block\n" + base64Encode(digest) + "\n`pragma protect end_protected, reset\nafter\n";
  Run r;
  Protector::Action a = r.at(text);
  CHECK(r.problems.empty());
  CHECK(a.envelope && a.decrypted);
  CHECK_EQ(a.cleartext, plain);
  CHECK_EQ(a.resume, text.find("after"));
  CHECK_EQ(r.p.depth(), 1u);
  r.p.leave(text, r.problems);
  CHECK_EQ(r.p.depth(), 0u);
  CHECK(r.problems.empty());
  // A changed digest is a mismatch.
  std::string bad = text;
  bad.replace(bad.find(base64Encode(digest)), 4,
              base64Encode(cbcEncrypt(kKey, kIv, std::string(20, 'x'))).substr(0, 4));
  Run r2;
  Protector::Action b = r2.at(bad);
  CHECK(!b.decrypted);
  CHECK(!r2.problems.empty());
}

TEST(protect_session_key_block) {
  const std::string session = "\xfe\xdc\xba\x98\x76\x54\x32\x10";
  std::string keyBlock = "`pragma protect data_method=\"des-cbc\"\n" + encoding(8) +
                         "`pragma protect data_decrypt_key\n" + base64Encode(session) + "\n";
  std::string kb = cbcEncrypt(kKey, kIv, keyBlock), db = cbcEncrypt(session, kIv, "wire w;\n");
  std::string text =
      "`pragma protect begin_protected\n`pragma protect key_keyowner=\"O\", key_keyname=\"k\", "
      "key_method=\"des-cbc\"\n" +
      encoding(kb.size()) + "`pragma protect key_block\n" + base64Encode(kb) + "\n" + encoding(db.size()) +
      "`pragma protect data_block\n" + base64Encode(db) + "\n`pragma protect end_protected\n";
  Run r;
  Protector::Action a = r.at(text);
  CHECK(r.problems.empty());
  CHECK_EQ(a.cleartext, std::string("wire w;\n"));
}

TEST(protect_values_scope_and_reset) {
  std::string b = block("x\n");
  std::string env = "`pragma protect begin_protected\n" + encoding(8) + "`pragma protect data_block\n" + b +
                    "\n`pragma protect end_protected\n";
  // Values set outside hold for a later envelope (28.3) ...
  Run r;
  r.at("`pragma protect data_keyowner=\"O\", data_keyname=\"k\", data_method=\"des-cbc\"\n");
  Protector::Action a = r.at(env);
  CHECK(a.decrypted && r.problems.empty());
  r.p.leave(env, r.problems);
  // ... until a reset restores the defaults (28.4.31): no key.
  r.at("`pragma protect reset\n");
  Protector::Action c = r.at(env);
  CHECK(!c.decrypted);
  CHECK(r.problems.size() == 1 && r.problems[0].kind == ProblemKind::NoKey);
  r.p.leave(env, r.problems);
  // Values set inside an envelope end with it.
  Run s;
  std::string inside =
      "`pragma protect begin_protected\n`pragma protect data_keyowner=\"O\", data_keyname=\"k\", "
      "data_method=\"des-cbc\"\n" +
      encoding(8) + "`pragma protect data_block\n" + b + "\n`pragma protect end_protected\n";
  CHECK(s.at(inside).decrypted);
  s.p.leave(inside, s.problems);
  CHECK(!s.at(env).decrypted);
}

TEST(protect_structure_rules) {
  Run r;
  auto kinds = [&](std::string_view text) {
    r.problems.clear();
    Protector::Action a = r.at(text);
    if (a.envelope) r.p.leave(text, r.problems);
    std::vector<ProblemKind> k;
    for (const Problem& p : r.problems) k.push_back(p.kind);
    return k;
  };
  CHECK(kinds("`pragma protect begin_protected\nreg r;\n`pragma protect end_protected\n") ==
        std::vector<ProblemKind>{ProblemKind::Structure});
  CHECK(kinds("`pragma protect begin_protected\n") == std::vector<ProblemKind>{ProblemKind::Structure});
  CHECK(kinds("`pragma protect end_protected\n") == std::vector<ProblemKind>{ProblemKind::Structure});
  CHECK(kinds("`pragma protect begin\nreg r;\n`pragma protect end\n") ==
        std::vector<ProblemKind>{ProblemKind::Encryption});
  CHECK(kinds("`pragma protect bogus\n") == std::vector<ProblemKind>{ProblemKind::Syntax});
  CHECK(kinds("`pragma protect data_method=des\n") == std::vector<ProblemKind>{ProblemKind::Syntax});
  CHECK(kinds("`pragma protect encoding=(enctype=\"base32\")\n") == std::vector<ProblemKind>{ProblemKind::Method});
  CHECK(kinds("`pragma protect decrypt_license=(library=\"l.so\", entry=\"e\", feature=\"f\", match=1)\n") ==
        std::vector<ProblemKind>{ProblemKind::NotLicensed});
  CHECK(kinds("`pragma protect author=\"a\", author_info=\"b\", encrypt_agent=\"c\", encrypt_agent_info=\"d\", "
              "comment=\"e\"\n")
            .empty());
  // A viewport names an object of its envelope.
  std::string b = block("reg seen;\n");
  std::string env =
      "`pragma protect begin_protected\n`pragma protect data_keyowner=\"O\", data_keyname=\"k\", "
      "data_method=\"des-cbc\"\n" +
      encoding(16) + "`pragma protect viewport=(object=\"%\", access=\"read\")\n`pragma protect data_block\n" + b +
      "\n`pragma protect end_protected\n";
  std::string good = env, bad = env;
  good.replace(good.find('%'), 1, "seen");
  bad.replace(bad.find('%'), 1, "see");
  CHECK(kinds(good).empty());
  CHECK(kinds(bad) == std::vector<ProblemKind>{ProblemKind::Viewport});
  // A license pragma in the cleartext: not decrypted (28.4.28.2).
  std::string lic =
      block("`pragma protect runtime_license=(library=\"l.so\", entry=\"e\", feature=\"f\", match=1)\nreg r;\n");
  std::string licEnv =
      "`pragma protect begin_protected\n`pragma protect data_keyowner=\"O\", data_keyname=\"k\", "
      "data_method=\"des-cbc\"\n"
      "`pragma protect encoding=(enctype=\"base64\")\n`pragma protect data_block\n" +
      lic + "\n`pragma protect end_protected\n";
  r.problems.clear();
  Protector::Action a = r.at(licEnv);
  CHECK(!a.decrypted && a.cleartext.empty());
  CHECK(r.problems.size() == 1 && r.problems[0].kind == ProblemKind::NotLicensed);
  r.p.leave(licEnv, r.problems);
  // Problems never quote decrypted text.
  for (const Problem& p : r.problems) CHECK(p.message.find("reg r") == std::string::npos);
}
