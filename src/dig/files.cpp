// The digital simulator: reading files (IEEE 1364-2005 17.2.4 to 17.2.8). Descriptors,
// scanning and the data file format are sim/fileio.h and sim/readmem.h; this connects
// them to the arguments of the tasks and functions.
#include <fstream>
#include <sstream>

#include "vams/sim/scan.h"
#include "vams/dig/kernel.h"

namespace vams::dig {

namespace {
struct FileSource final : sim::CharSource {
  sim::FileTable& t;
  uint32_t fd;
  FileSource(sim::FileTable& table, uint32_t d) : t(table), fd(d) {}
  int get() override { return t.getc(fd); }
  void unget(int c) override {
    if (c >= 0) t.ungetc(c, fd);
  }
};
}  // namespace

// $readmemb / $readmemh (17.2.8): file, memory [, start [, finish]].
// $sreadmemb / $sreadmemh (Annex C.13): memory, start, finish, strings with the text of a file.
void Kernel::readmem(const Instr& in, bool hex, bool fromStrings) {
  uint32_t n = extra[in.b];
  auto arg = [&](uint32_t i) {
    return extra[in.b + 1 + (fromStrings ? i == 0 ? 3 : i - 1 : i)];
  };  // the order of $readmemb: text, memory, start, finish
  auto present = [&](uint32_t i) {
    return i < n && exprs[arg(i)].op != EOp::Empty;
  };
  std::string task(kSysTable[in.a].name);
  if (n < 2 || exprs[arg(1)].op != EOp::Read || objects[exprs[arg(1)].a].dims.empty()) {
    runTimeError(in.node, "`" + task + "` takes a file name and a memory (IEEE 1364-2005 17.2.8)");
    return;
  }
  std::string name = fromStrings ? "the string" : stringArg(arg(0));
  uint32_t mem = rep(exprs[arg(1)].a);
  const Object& o = objects[mem];
  const Dim d = o.dims[0];
  int64_t lo = std::min(d.left, d.right), hi = std::max(d.left, d.right);
  int64_t start = lo, finish = hi;
  bool hasStart = present(2), hasFinish = present(3);
  if (hasStart && !evalInt(arg(2), start)) return;
  if (hasFinish && !evalInt(arg(3), finish)) return;
  if (hasStart && !hasFinish) finish = start <= hi ? hi : lo;
  if (start < lo || start > hi || finish < lo || finish > hi) {
    runTimeWarning(in.node, "`" + task + "`: the address range [" + std::to_string(start) + ":" +
                                std::to_string(finish) + "] is outside the memory [" + std::to_string(d.left) + ":" +
                                std::to_string(d.right) + "] (IEEE 1364-2005 17.2.8)");
    return;
  }
  std::string text;
  if (fromStrings) {
    for (uint32_t i = 3; i < n; ++i) text += stringArg(extra[in.b + 1 + i]) + "\n";
  } else {
    std::ifstream file(fio.resolve(name, true), std::ios::binary);
    if (!file) {
      runTimeWarning(in.node, "`" + task + "`: cannot open `" + name + "`");
      return;
    }
    std::stringstream ss;
    ss << file.rdbuf();
    text = ss.str();
  }
  std::vector<sim::ReadmemItem> items;
  std::string why = sim::parseReadmem(text, hex, o.width, items);
  struct Report {  // a malformed file is reported once the words before the error are loaded
    Kernel& s;
    const Instr& in;
    std::string text;
    ~Report() {
      if (!text.empty()) s.runTimeError(in.node, text);
    }
  } report{*this, in, why.empty() ? std::string() : "`" + task + "`: `" + name + "`: " + why};
  bool addressed = false;
  for (const sim::ReadmemItem& it : items) addressed = addressed || it.isAddress;
  int64_t step = start <= finish ? 1 : -1;
  int64_t addr = start, words = 0;
  bool done = false;
  for (const sim::ReadmemItem& it : items) {
    if (it.isAddress) {
      int64_t a = static_cast<int64_t>(it.address);
      if (step > 0 ? (a < start || a > finish) : (a > start || a < finish)) {
        runTimeError(in.node, "`" + task + "`: `" + name + "` line " + std::to_string(it.line) + ": address " +
                                  std::to_string(a) + " is outside the range being loaded [" + std::to_string(start) +
                                  ":" + std::to_string(finish) + "] (IEEE 1364-2005 17.2.8)");
        return;
      }
      addr = a;
      done = false;
      continue;
    }
    if (done) {
      ++words;  // counted for the warning below; nothing is written outside the range
      continue;
    }
    int64_t off = d.offset(addr);
    if (off >= 0) {
      uint32_t elem = d.size() - 1 - static_cast<uint32_t>(off);
      uint32_t inner = o.count / d.size();
      if (o.kind == ObjKind::Real)
        writeReal(mem, elem * inner, lv::toReal(it.value, false));
      else
        writeBits(mem, elem * inner, 0, it.value);
    }
    ++words;
    if (addr == finish)
      done = true;
    else
      addr += step;
  }
  int64_t span = (finish >= start ? finish - start : start - finish) + 1;
  if (!addressed && why.empty() && words != span)
    runTimeWarning(in.node, "`" + task + "`: `" + name + "` holds " + std::to_string(words) + " word(s) for the " +
                                std::to_string(span) + " of the address range [" + std::to_string(start) + ":" +
                                std::to_string(finish) + "] (IEEE 1364-2005 17.2.9)");
}

// $fgetc, $ungetc, $fgets, $fscanf, $sscanf, $fread, $ftell, $fseek, $rewind, $feof, $ferror.
Value Kernel::fileFunction(const Expr& e) {
  Sys id = static_cast<Sys>(e.a);
  uint32_t n = extra[e.b];
  auto arg = [&](uint32_t i) {
    return extra[e.b + 1 + i];
  };
  auto present = [&](uint32_t i) {
    return i < n && exprs[arg(i)].op != EOp::Empty;
  };
  auto integer = [](int64_t v) {
    Value r;
    r.v = LogicVec::fromInt(32, v);
    return r;
  };
  auto intArg = [&](uint32_t i) -> int64_t {
    int64_t v = 0;
    if (!present(i) || !evalInt(arg(i), v)) return 0;
    return v;
  };
  switch (id) {
    case Sys::Fgetc: return integer(present(0) ? fio.getc(fdArg(arg(0))) : -1);
    case Sys::Ungetc:  // 17.2.4.3: EOF on an error, else zero
      return integer(
          n >= 2 && fio.ungetc(static_cast<int>(intArg(0) & 0xff), fdArg(arg(1))) != sim::FileTable::kEof ? 0 : -1);
    case Sys::Fgets: {
      if (n < 2) return integer(0);
      uint32_t width = exprs[arg(0)].width;
      if (width < 8) return integer(0);  // the target holds no whole character: nothing is read
      std::string s = fio.gets(fdArg(arg(1)), width / 8);
      if (s.empty()) return integer(0);
      Value v;
      v.v = lv::resize(LogicVec::fromString(s), width, false);
      assignToArg(arg(0), v);
      return integer(static_cast<int64_t>(s.size()));
    }
    case Sys::Fscanf:
    case Sys::Sscanf: {
      if (n < 2) return integer(-1);
      // An input string or a format with x or z bits cannot be read: EOF (17.2.4.3).
      for (uint32_t k = id == Sys::Sscanf ? 0 : 1; k < 2; ++k) {
        if (exprs[arg(k)].isReal()) continue;
        Value probe = eval(arg(k));
        if (!probe.isReal && probe.v.hasUnknown()) return integer(-1);
      }
      std::string fmt = stringArg(arg(1));
      std::vector<uint32_t> widths;
      for (uint32_t i = 2; i < n; ++i) widths.push_back(exprs[arg(i)].width);
      std::vector<sim::ScanItem> items;
      int count;
      std::string text;
      if (id == Sys::Sscanf) {
        text = stringArg(arg(0));
        sim::StringSource src(text);
        count = sim::scan(src, fmt, widths, items);
      } else {
        FileSource src(fio, fdArg(arg(0)));
        count = sim::scan(src, fmt, widths, items);
      }
      for (size_t k = 0; k < items.size() && k + 2 < n; ++k) {
        Value v;
        if (items[k].conv == 'm')
          v.v = LogicVec::fromString(scopes[curScope].path);
        else if (items[k].isReal && items[k].conv == 't') {
          // %t reads a time in the $timeformat units, rounded to its precision, and gives it in
          // the time unit of the module (17.2.4.3, 17.3.2). Without a $timeformat: Table 17-11.
          const int32_t unit = timeFormatUnit != 127 ? timeFormatUnit : precision;
          double scale = std::pow(10.0, timeFormatPrecision);
          double r = std::round(items[k].real * scale) / scale;
          uint32_t m = curScope;
          while (scopes[m].kind != ScopeKind::Module && scopes[m].parent != kNone32) m = scopes[m].parent;
          v.isReal = true, v.r = r * std::pow(10.0, unit - scopes[m].timeUnit);
        } else if (items[k].isReal)
          v.isReal = true, v.r = items[k].real;
        else
          v.v = items[k].value;
        if (!v.isReal && exprs[arg(static_cast<uint32_t>(k) + 2)].isReal())
          v = Value{LogicVec(), lv::toReal(v.v, items[k].conv == 'd'), true};
        assignToArg(arg(static_cast<uint32_t>(k) + 2), v);
      }
      return integer(count);
    }
    case Sys::Fread: {
      // $fread(reg or memory, fd [, start [, count]]): big-endian bytes (17.2.4.4).
      if (n < 2) return integer(0);
      uint32_t fd = fdArg(arg(1));
      const Expr& dst = exprs[arg(0)];
      int64_t total = 0;
      // The first byte fills the most significant bits; bits that the file does not reach stay as they are. False: nothing was left.
      auto readWord = [&](uint32_t width, LogicVec& out) -> bool {
        uint32_t bytes = (width + 7) / 8;
        std::vector<uint8_t> buf(bytes);
        size_t got = fio.read(fd, buf.data(), bytes);
        total += static_cast<int64_t>(got);
        for (uint32_t k = 0; k < got; ++k)
          for (uint32_t b = 0; b < 8; ++b) {
            uint32_t bit = (bytes - 1 - k) * 8 + b;
            if (bit < width) out.setBit(bit, (buf[k] >> b & 1) ? Bit::One : Bit::Zero);
          }
        return got != 0;
      };
      if (dst.op == EOp::Read && !objects[dst.a].dims.empty()) {
        uint32_t mem = rep(dst.a);
        const Object& o = objects[mem];
        const Dim d = o.dims[0];
        int64_t lo = std::min(d.left, d.right), hi = std::max(d.left, d.right);
        const int64_t start = present(2) ? intArg(2) : lo;
        int64_t count = present(3) ? intArg(3) : hi - start + 1;
        if (start < lo || start > hi) {
          runTimeWarning(e.node, "`$fread`: the start address " + std::to_string(start) + " is outside the memory [" +
                                     std::to_string(d.left) + ":" + std::to_string(d.right) +
                                     "] (IEEE 1364-2005 17.2.4.4)");
          return integer(0);
        }
        for (int64_t a = start; a <= hi && count > 0; ++a, --count) {
          int64_t off = d.offset(a);
          if (off < 0) continue;
          const uint32_t elem = d.size() - 1 - static_cast<uint32_t>(off);
          LogicVec w = objVal(mem, elem);
          if (!readWord(o.width, w)) break;
          writeBits(mem, elem, 0, w);
        }
      } else {
        LogicVec w = evalVec(arg(0));
        if (readWord(dst.width, w)) {
          Value v;
          v.v = w;
          assignToArg(arg(0), v);
        }
      }
      return integer(total);
    }
    case Sys::Ftell: return integer(present(0) ? fio.tell(fdArg(arg(0))) : -1);
    case Sys::Fseek: return integer(n >= 3 ? fio.seek(fdArg(arg(0)), intArg(1), static_cast<int>(intArg(2))) : -1);
    case Sys::Rewind: return integer(present(0) ? fio.seek(fdArg(arg(0)), 0, 0) : -1);
    case Sys::Feof: return integer(present(0) && fio.eof(fdArg(arg(0))) ? 1 : 0);
    case Sys::Ferror: {
      std::string msg;
      int code = present(0) ? fio.error(fdArg(arg(0)), msg) : 0;
      if (present(1)) {
        Value v;
        v.v = lv::resize(LogicVec::fromString(msg), std::max<uint32_t>(exprs[arg(1)].width, 8), false);
        assignToArg(arg(1), v);
      }
      return integer(code);
    }
    default: return integer(-1);
  }
}

}  // namespace vams::dig
