// Protected envelopes (IEEE 1364-2005 clause 28, `pragma protect): the encodings, the
// ciphers and digests, the key provider and the interpreter of protect pragmas. The
// preprocessor (src/pp/preprocessor.cpp) drives it; the lexer asks it which lines after a
// `pragma protect ..._block are encoded data (encodedDataEnd). Everything here is the C++
// standard library only. docs/notes/protect.md has the profile it implements.
#pragma once
#include <array>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vams::protect {

// ---- encodings (28.4.9) ---------------------------------------------------------------------
std::optional<std::string> base64Decode(std::string_view text);  // RFC 4648; white space ignored
std::optional<std::string> uudecode(std::string_view text);
std::optional<std::string> quotedPrintableDecode(std::string_view text);  // RFC 2045 6.7
std::optional<std::string> hexDecode(std::string_view text);

// ---- digests (Table 28-4) -------------------------------------------------------------------
std::array<uint8_t, 16> md5(std::string_view bytes);   // RFC 1321
std::array<uint8_t, 20> sha1(std::string_view bytes);  // FIPS 180-4

// ---- DES (FIPS 46-3) and its CBC mode ---------------------------------------------------------
class Des {
 public:
  explicit Des(const uint8_t key[8]);
  uint64_t encrypt(uint64_t block) const { return crypt(block, false); }
  uint64_t decrypt(uint64_t block) const { return crypt(block, true); }

 private:
  uint64_t crypt(uint64_t block, bool decrypt) const;
  uint64_t sub_[16];  // round keys, 48 bits each
};
// `key` is 8 bytes (des-cbc) or 24 bytes (3des-cbc, EDE with three keys). The result of a
// decryption has its PKCS#7 padding removed; nullopt when the padding is not valid (the
// usual sign of a wrong key) or the data is not whole blocks.
std::optional<std::string> cbcDecrypt(std::string_view key, std::string_view iv, std::string_view cipher);

// ---- the key provider -------------------------------------------------------------------------
// Keys reach vamsc only through --protect-keys=<file> and --protect-key=[owner:]name=<hex>.
// The file is the suite's JSON profile (keys[].owner/name/key_hex, profile.iv_hex) or plain
// lines `key <owner> <name> <hex>` / `iv <hex>` (# starts a comment).
struct Key {
  std::string owner, name, bytes;
};
struct KeyRing {
  std::vector<Key> keys;
  std::string iv;  // the CBC initialisation vector; empty: the first ciphertext block is the IV
  std::expected<void, std::string> loadFile(const std::string& path);
  std::expected<void, std::string> loadText(std::string_view text);
  std::expected<void, std::string> addOption(std::string_view spec);  // [owner:]name=hex
  std::expected<void, std::string> setIv(std::string_view hex);
  // By owner and name; an empty owner matches a key of any owner if only one has the name.
  const Key* find(std::string_view owner, std::string_view name) const;
};

// ---- shared by the interpreter and the key provider ---------------------------------------------
std::string lower(std::string_view s);
bool symmetricMethod(std::string_view method);  // one vamsc has: des-cbc, 3des-cbc

// ---- the lexer's question ---------------------------------------------------------------------
// `afterPragma` is the offset just past a `pragma token. If its line is a `pragma protect
// directive whose last keyword is followed by encoded lines (data_block, key_block,
// digest_block, the *_decrypt_key and *_public_key keywords), the offset where lexing
// resumes: past the encoded lines, at the next line that begins with `pragma. Else 0.
size_t encodedDataEnd(std::string_view text, size_t afterPragma);

// ---- the interpreter ---------------------------------------------------------------------------
enum class ProblemKind : uint8_t {
  Syntax,       // a malformed pragma expression, an unknown keyword or value       VA1500
  NoKey,        // the key a block names is not provided                              VA1501
  Decrypt,      // the key does not decrypt the block (padding, length)               VA1502
  Method,       // an encryption, digest or encoding method this tool does not have   VA1503
  Encoding,     // the encoded text is not valid in its encoding, or `bytes` differs  VA1504
  Digest,       // the digest_block does not match                                     VA1505
  Structure,    // envelope structure: begin_protected without end_protected, ...     VA1506
  NotLicensed,  // decrypt_license / runtime_license (28.4.28, 28.4.29)               VA1507
  Viewport,     // a viewport's object is not in its envelope (28.4.32)               VA1508
  Encryption,   // an encryption envelope (`pragma protect begin ... end, 28.2.1)    VA1509
};
struct Problem {
  ProblemKind kind;
  size_t offset, length;  // in the text the directive was read from
  std::string message;    // never contains decrypted text
};
struct Viewport {
  std::string object, access;
};

// A decrypt_license or runtime_license (28.4.28, 28.4.29): calls the entry function of the
// library with the feature and gives what it returns, or says why it cannot.
struct License {
  std::string library, entry, feature, exit;
  bool runtime = false;
};
using LicenseCheck = std::function<std::expected<long long, std::string>(const License&)>;
// The check for the libraries the command line names (--license-library): only those are
// loaded. Empty without any. `runs`: false when the output is a file, which carries no
// runtime license. The exit functions run when vamsc exits.
LicenseCheck licenseLibraries(std::vector<std::string> libraries, bool runs);

struct PExpr;  // a pragma expression (protect.cpp)

class Protector {
 public:
  explicit Protector(const KeyRing* keys, LicenseCheck license = {});
  ~Protector();
  Protector(const Protector&) = delete;
  Protector& operator=(const Protector&) = delete;

  // What a `pragma protect directive asks of the preprocessor.
  struct Action {
    size_t resume = 0;       // offset in `text` from which preprocessing goes on
    bool envelope = false;   // a decryption envelope was read: call leave() after `cleartext`
    bool decrypted = false;  // ... and its data blocks were decrypted into `cleartext`
    std::string cleartext;   // the data blocks' cleartext, in order (never shown to the user)
    std::vector<Viewport> viewports;
    size_t envelopeBegin = 0;  // offset of `begin_protected`
  };
  // `text` is the whole text the directive is in, `args` the offset just past `protect`.
  Action directive(std::string_view text, size_t args, std::vector<Problem>& problems);
  // The preprocessor has processed an envelope's cleartext: the envelope's pragma values
  // go out of scope (28.3), and the rest of the end_protected line applies. If another
  // envelope begins on that line: the offset of its keyword, to call directive() with; else npos.
  size_t leave(std::string_view text, std::vector<Problem>& problems);
  uint32_t depth() const;  // of the envelope it is in
  void reset();            // `pragma reset protect, `pragma resetall (19.10.1)

  struct State;

 private:
  void readEnvelope(std::string_view text, const PExpr& begin, const std::vector<PExpr>& rest, size_t lineEnd,
                    Action& act, std::vector<Problem>& problems);
  const KeyRing* keys_;
  LicenseCheck license_;
  std::vector<std::unique_ptr<State>> stack_;        // [0]: outside any envelope
  std::vector<std::pair<size_t, size_t>> trailing_;  // per open envelope: the rest of its end_protected line
};

}  // namespace vams::protect
