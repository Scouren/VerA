# Protected envelopes (IEEE 1364-2005 clause 28, `` `pragma protect ``)

vamsc reads decryption envelopes: it decodes and decrypts their blocks with keys given on
the command line, checks their digests, and compiles the cleartext as if it were written
where the envelope is. The cleartext stays hidden: diagnostics, dumps and VPI do not show it.
vamsc provides no encryption service: an encryption envelope (`` `pragma protect begin ``
... `` end ``) is refused (VA1509).

## Usage

    vamsc ip.v --protect-keys=keys.json                       # JSON key profile (below)
    vamsc ip.v --protect-key=Vendor:k1=0123456789abcdef --protect-iv=1234567890abcdef

* `--protect-keys=<file>` (repeatable): the suite's JSON profile
  `{"profile": {"iv_hex": ...}, "keys": [{"owner", "name", "key_hex"}]}`, or plain lines
  `key <owner> <name> <hex>`, `iv <hex>` (`#` comments).
* `--protect-key=[<owner>:]<name>=<hex>`: one key, 8 bytes (des-cbc) or 16/24 (3des-cbc).
* `--protect-iv=<hex>`: the CBC IV. Without one, the first ciphertext block is the IV.
* Keys reach vamsc only through these options; nothing is built in.
* The conformance runner maps `//@ protect-keys <file>` to `--protect-keys=<path>`
  (`tools/conformance/run.py`, `at_options`).

## What is implemented

| Clause 28 item | vamsc |
|---|---|
| encodings (28.4.9) | uuencode (historical lines + zero-length line, with or without the begin/end frame), base64 (RFC 4648), quoted-printable (RFC 2045), raw; `bytes=` checked |
| data/key/digest methods (Table 28-3) | des-cbc, 3des-cbc (EDE), PKCS#7 padding. Others: VA1503 |
| digests (Table 28-4) | sha1, md5. A `digest_block` follows its key_block/data_block; it is decrypted with the digest key (`digest_decrypt_key` from the key_block, else `digest_keyowner`/`digest_keyname`) under `digest_key_method`, or compared as is if no digest key is named. Mismatch: VA1505 |
| key_block (28.4.27) | several of them are alternatives: the first whose key is known counts. It is decrypted with `key_keyowner`/`key_keyname`/`key_method`; its cleartext is `` `pragma protect `` lines: `data_method`, `encoding`, `data_decrypt_key` (next line: the encoded session key), `digest_key_method`, `digest_decrypt_key` |
| scope (28.3) and `reset` (28.4.31) | values set outside an envelope hold for later envelopes; `begin_protected` copies them, `end_protected` restores the values from before it; `reset` restores the defaults (no key, no method, enctype uuencode) |
| nesting | the cleartext is preprocessed like an included file, so an envelope in it is read in turn (depth limit = the include limit) |
| metadata | author, author_info, encrypt_agent, encrypt_agent_info, comment: accepted, no effect on decryption |
| licenses (28.4.28, 28.4.29) | asked only of a library named by `--license-library=<file>`, never of one a source file names; without the option a `decrypt_license`/`runtime_license` means "not licensed": VA1507, nothing compiled |
| viewport (28.4.32) | the object must occur in the envelope's cleartext (VA1508). Access `read`, `write`, `readwrite`, `none`: what VPI may do with the object's value |
| structure | clear text inside an envelope, a missing `end_protected`, a stray `end_protected`, a block outside an envelope: VA1506. Unknown keyword or malformed value: VA1500 |

## Where the cleartext is hidden

* **Lexer** (`src/lex/lexer.cpp`, one hook): after `` `pragma `` the lexer asks
  `protect::encodedDataEnd`; a line that announces encoded data and the encoded lines after
  it (up to the next line that begins with `` `pragma ``) are not tokenized. Ciphertext can
  hold `"`, `` ` ``, `/*`, which would otherwise produce lexer errors or swallow text.
* **Preprocessor** (`src/pp/preprocessor.cpp`, `protectDirective`): reads the directive as
  text through `protect::Protector`, puts the cleartext in a virtual file `<protected>`
  marked with `SourceManager::markProtected(file, envelope)`, records viewports with
  `addViewport`, and preprocesses it (macros from outside the envelope expand in it).
* **Diagnostics** (`src/diag/render.cpp`, `redactProtected`): a diagnostic whose primary
  location is in protected text (directly, or through a macro call made there) keeps its
  code and severity, but its message becomes "in protected text (the details are
  withheld ...)" and it points at the envelope's `begin_protected`; labels, notes and fix-its
  in protected text are dropped from other diagnostics. Applies to human, short and JSON
  output. Messages of `protect::Problem` never quote decrypted text.
* **Dumps** (`src/driver/compilation.cpp`, `session.cpp`): with protected text, every
  `--dump` but `tokens` (the root's raw tokens: ciphertext only) and `--dump-after` are
  refused (VA1511).
* **VPI** (`src/vpi/vpi.cpp`, `vpi.h` `Host::protection`, `src/run/digital_vpi.cpp`):
  `vpiIsProtected` is 1 for an object whose declaring token is in protected text;
  `vpiFile`/`vpiLineNo` of such an object give the envelope's position; `vpi_get_value` /
  `vpi_put_value` of a protected object are a VPI error unless a viewport of its envelope
  gives read / write access. Handles by name still work (names are not hidden).

## Files

`include/vams/pp/protect.h`; `src/pp/protect_crypto.cpp` (encodings, MD5, SHA-1, DES,
CBC); `src/pp/protect.cpp` (pragma expressions, key provider with a small JSON reader, the
envelope interpreter); `unittests/test_protect.cpp` (RFC 4648, RFC 1321, FIPS 180,
FIPS 46/81 and NIST SP 800-17 vectors; envelopes built in the test);
`tests/preproc/protect_errors.v`, `protect_dump.v`; `tests/vpi/protected.v`.
Diagnostics VA1500-VA1511 (`docs/diag/`).

## Limits

* Asymmetric methods (rsa, elgamal, pgp-rsa) and the optional ciphers (aes, blowfish,
  twofish, serpent, cast128), md2 and ripemd-160 are not implemented (VA1503).
* `*_public_key` lines are decoded and ignored.
* IEEE 1364 fixes neither IV transport nor padding; vamsc's profile is PKCS#7 and an IV
  from the key provider, else prefixed to the ciphertext.
* Message arguments of a diagnostic located in clear text can still name a protected
  object (e.g. an instance port); the location and source lines are hidden only when the
  diagnostic points into protected text. Programmatic consumers of `Diagnostic` (the test
  runner's annotation matcher) see unredacted messages; only rendering redacts.
* vamsc does not encrypt (no encryption service, 28.2.1).
