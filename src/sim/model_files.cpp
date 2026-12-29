// The files of a model (LRM 9.5): $fopen to $ferror, $fdisplay and its relatives. What an evaluation does to files is
// state (vams_files): it is done on views of them, and acceptFiles brings it to the disk or, in a mixed design, to the
// digital half's table when the point is accepted.
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

#include "vams/sim/context.h"
#include "vams/sim/format.h"
#include "vams/sim/task_args.h"

using vams::ScanItem;
using vams::sim::displayLine, vams::sim::monitorChanged, vams::sim::number, vams::sim::text;

namespace {

constexpr int64_t kStdout = static_cast<int32_t>(0x80000001u), kStderr = static_cast<int32_t>(0x80000002u);

vams_files::Content* knownContent(vams_ctx* ctx, const std::string& path) {
  auto at = std::ranges::find(ctx->files.content, path, &vams_files::Content::path);
  return at == ctx->files.content.end() ? nullptr : &*at;
}
// The content of a file, read when it is asked for the first time. Null: there is none, and it is not to be created.
vams_files::Content* contentOf(vams_ctx* ctx, const std::string& path, bool create) {
  if (vams_files::Content* known = knownContent(ctx, path)) return known;
  vams_files::Content c;
  c.path = path;
  c.accepted = std::make_shared<std::string>();
  bool there = false;
  if (ctx->shared) ctx->shared->sync();
  if (std::FILE* f = std::fopen(path.c_str(), "rb")) {
    char buf[4096];
    for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) c.accepted->append(buf, n);
    std::fclose(f);
    there = true;
  }
  c.size = c.accepted->size();
  for (const vams_files::Op& op : ctx->files.log)  // what this point has done to it already
    if (op.path == path) {
      if (op.kind == vams_files::Op::Open) there = true;
      if (op.empties) c.empty();
      if (op.kind == vams_files::Op::Write) c.write(op.append ? c.size : op.pos, op.bytes);
    }
  if (!there && !create) return nullptr;
  if (!there) c.empty();
  return &ctx->files.content.emplace_back(std::move(c));
}

// A descriptor is a 32-bit pattern: 32'h8000_0003 and the negative integer it is as an `integer` are the same file.
int64_t descriptor(int64_t fd) {
  return fd > INT32_MAX && fd <= UINT32_MAX ? static_cast<int32_t>(static_cast<uint32_t>(fd)) : fd;
}
int64_t descriptor(const vams_arg* args, uint32_t nargs) {
  return descriptor(static_cast<int64_t>(number(args, nargs, 0, 0.0)));
}

// $fclose(closing) closes `fd`: itself, or a channel of the multichannel descriptor.
bool closes(int64_t closing, int64_t fd) {
  return closing == fd || (closing > 0 && fd > 0 && (closing & fd));
}
vams_files::Open* openFile(vams_ctx* ctx, int64_t fd) {
  using Op = vams_files::Op;
  fd = descriptor(fd);
  auto at = std::ranges::find(ctx->files.open, fd, [](const auto& o) { return o.first; });
  if (at != ctx->files.open.end() && !at->second.stale) return &at->second;
  if (!ctx->shared) return nullptr;
  // As the table has it, and what this point has done with it already.
  for (const Op& op : ctx->files.log | std::views::reverse) {
    if (op.kind == Op::Open && op.fd == fd) break;
    if (op.kind == Op::Close && closes(op.fd, fd)) return nullptr;
  }
  vams::sim::FileTable::View v;
  ctx->shared->sync();
  if (fd == 0 || (fd > 0 && (fd & (fd - 1))) || !ctx->shared->view(static_cast<uint32_t>(fd), v)) return nullptr;
  if (at == ctx->files.open.end()) at = ctx->files.open.emplace(at, fd, vams_files::Open{});
  vams_files::Open& o = at->second;
  for (const Op& op : ctx->files.log)
    if (op.fd == fd)
      v.pos = op.kind == Op::Seek    ? op.pos
              : op.kind == Op::Write ? (op.append ? v.pos : op.pos) + op.bytes.size()
                                     : v.pos;
  o = vams_files::Open{v.path, v.pos, v.read, v.write, o.eof && o.pos == v.pos, v.append, false, o.error};
  return &o;
}
// The view's position has moved: the table's shall, too.
void moved(vams_ctx* ctx, int64_t fd, const vams_files::Open& o) {
  if (!ctx->shared) return;
  if (!ctx->files.log.empty() && ctx->files.log.back().kind == vams_files::Op::Seek &&
      ctx->files.log.back().fd == descriptor(fd))
    ctx->files.log.back().pos = o.pos;
  else
    ctx->files.log.push_back({vams_files::Op::Seek, descriptor(fd), o.pos});
}

// A multichannel descriptor (no bit 31) names every channel whose bit is set; bit 0 is the transcript.
void fileWrite(vams_ctx* ctx, int64_t fd, const std::string& line, bool atEnd) {
  auto one = [&](int64_t key) {
    if (key == kStdout || key == kStderr || key == 1) {
      (atEnd ? ctx->strobeText : ctx->text) += line;
      return;
    }
    vams_files::Open* o = openFile(ctx, key);
    if (!o || !o->write) return;
    if (ctx->shared) {  // (the content only where something has read it)
      ctx->files.log.push_back({vams_files::Op::Write, key, o->pos, o->path, line, o->append});
      vams_files::Content* read = knownContent(ctx, o->path);
      o->pos = read ? read->write(o->append ? read->size : o->pos, line) : o->pos + line.size();
      return;
    }
    vams_files::Content* file = contentOf(ctx, o->path, true);
    // "a": every write goes to the end (LRM 9.5.1, C's append mode)
    o->pos = file->write(o->append ? file->size : o->pos, line);
  };
  fd = descriptor(fd);
  if (fd < 0) return one(fd);
  for (int bit = 0; bit < 31; ++bit)
    if (fd >> bit & 1) one(int64_t(1) << bit);
}
}  // namespace

void vams_files::Content::empty() {
  edits.assign(1, Edit{0, {}, true});
  edited.reset();
  size = 0;
}
size_t vams_files::Content::write(size_t pos, std::string_view text) {
  edited.reset();
  if (!edits.empty() && edits.back().pos + edits.back().bytes.size() == pos)
    edits.back().bytes += text;
  else
    edits.push_back(Edit{pos, std::string(text)});
  size = std::max(size, pos + text.size());
  return pos + text.size();
}
static void applyEdits(std::span<const vams_files::Content::Edit> edits, std::string& to) {
  for (const auto& e : edits) {
    if (e.empties) to.clear();
    if (to.size() < e.pos + e.bytes.size()) to.resize(e.pos + e.bytes.size(), '\0');
    to.replace(e.pos, e.bytes.size(), e.bytes);
  }
}
const std::string& vams_files::Content::text() {
  if (edits.empty()) return *accepted;
  if (!edited) {
    edited = std::make_shared<std::string>(*accepted);
    applyEdits(edits, *edited);
  }
  return *edited;
}
void vams_files::Content::accept(bool toDisk) {
  if (edits.empty()) return;
  std::FILE* f = nullptr;
  if (toDisk) f = std::fopen(path.c_str(), std::ranges::any_of(edits, &Edit::empties) ? "wb" : "r+b");
  if (f) {
    for (const Edit& e : edits)
      if (std::fseek(f, static_cast<long>(e.pos), SEEK_SET) == 0) std::fwrite(e.bytes.data(), 1, e.bytes.size(), f);
    std::fclose(f);
  }
  applyEdits(edits, *accepted);
  edits.clear();
  edited.reset();
  if (toDisk && !f) {  // somebody took the file away: all of it again
    f = std::fopen(path.c_str(), "wb");
    if (f) std::fwrite(accepted->data(), 1, accepted->size(), f), std::fclose(f);
  }
}

void vams::keepFileOps(vams_ctx& ctx, std::span<const vams_files::Op> with) {
  for (vams_files::Op& op : entriesBeyond<vams_files::Op>(with, ctx.files.log)) {
    if (op.kind == vams_files::Op::Open) std::erase(ctx.reserved, static_cast<uint32_t>(op.fd));  // given out for good
    ctx.filesAccepted.log.push_back(std::move(op));
  }
}

static void acceptShared(vams_ctx* ctx) {
  using Op = vams_files::Op;
  vams::sim::FileTable& table = *ctx->shared;
  for (const Op& op : ctx->files.log) {
    const uint32_t fd = static_cast<uint32_t>(op.fd);
    switch (op.kind) {
      case Op::Open:
        table.ready(fd);
        if (op.empties) ctx->files.truncated.push_back(op.path);
        break;
      case Op::Write: table.write(fd, op.bytes); break;
      case Op::Seek: table.seek(fd, static_cast<int64_t>(op.pos), 0); break;
      case Op::Close: table.close(fd); break;
    }
  }
  if (!ctx->files.log.empty()) table.sync();
  for (size_t k = ctx->opens; k < ctx->reserved.size(); ++k) table.close(ctx->reserved[k]);
  ctx->reserved.clear();
  ctx->files.log.clear();
  ctx->files.content.clear();
  for (auto& [fd, o] : ctx->files.open) o.stale = true;
}

void vams::sim::acceptFiles(vams_ctx* ctx) {
  if (ctx->shared)
    acceptShared(ctx);
  else
    for (vams_files::Content& file : ctx->files.content) file.accept(true);
  for (const std::string& path : ctx->files.truncated)
    if (!std::ranges::contains(ctx->truncatedInRun, path)) ctx->truncatedInRun.push_back(path);
  ctx->files.truncated.clear();
}

extern "C" {

// $fdisplay, $fwrite, $fstrobe, $fmonitor, $fdebug: the same text, to the file(s) the descriptor names (LRM 9.5.2).
void vams_sys_fdisplay(vams_ctx* ctx, uint32_t what, const vams_arg* args, uint32_t nargs) {
  if (!monitorChanged(ctx, what, args, nargs, 1)) return;
  uint32_t variant = what & 0xff;
  const std::string line = displayLine(ctx, what, args, nargs, 1);
  int64_t to = nargs > 0 ? descriptor(args, nargs) : 0;
  // $fdebug writes at every iteration (LRM 9.5.9, 9.4.6): the files at once, below the standard output
  if (variant == VAMS_DEBUG && ctx->shared) {
    const bool standard = to == kStdout || to == kStderr;
    if (!standard) ctx->shared->write(static_cast<uint32_t>(to) & (to < 0 ? ~0u : ~1u), line);
    ctx->files.content.clear();
    if (!standard) to = to > 0 ? to & 1 : 0;
  } else if (nargs > 0 && variant == VAMS_DEBUG) {
    // $fdebug writes at every iteration (LRM 9.5.9, 9.4.6): its text survives a rejected
    // iterate, so it goes into the accepted files too (they are what the next evaluation starts from).
    // The accepted files may not have the descriptor open (an `analog initial` $fopen of
    // this iterate): the text goes to the end of the file each open of it names.
    std::vector<std::string> paths;
    const int64_t fd = to;
    auto named = [&](int64_t key) {
      if (key == kStdout || key == kStderr || key == 1) return;
      if (vams_files::Open* o = openFile(ctx, key); o && o->write && !std::ranges::contains(paths, o->path))
        paths.push_back(o->path);
    };
    if (fd < 0)
      named(fd);
    else
      for (int bit = 0; bit < 31; ++bit)
        if (fd >> bit & 1) named(int64_t(1) << bit);
    std::swap(ctx->files, ctx->filesAccepted);
    for (const std::string& path : paths) {
      vams_files::Content* file = contentOf(ctx, path, true);
      file->write(file->size, line);
    }
    std::swap(ctx->files, ctx->filesAccepted);
  }
  if (nargs > 0) fileWrite(ctx, to, line, variant == VAMS_STROBE);
}

// $fclose, $fflush (LRM 9.5.1, 9.5.6). Content reaches the disk when the point is accepted, so a flush has nothing to
// do.
void vams_sys_file(vams_ctx* ctx, uint32_t what, const vams_arg* args, uint32_t nargs) {
  if (what != VAMS_FCLOSE || nargs == 0) return;
  int64_t fd = descriptor(args, nargs);
  if (ctx->shared) ctx->files.log.push_back({vams_files::Op::Close, fd});
  std::erase_if(ctx->files.open, [&](const auto& o) { return closes(fd, o.first); });
}

// $fopen(name) opens a multichannel descriptor for writing; $fopen(name, mode) a file
// descriptor (bit 31 set) with C's modes (LRM 9.5.1).
double vams_sys_fopen(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  bool hasMode = nargs > 1;
  const std::string name(text(args, nargs, 0));
  std::string_view mode = hasMode ? text(args, nargs, 1) : std::string_view("w");
  const std::string path = ctx->shared ? ctx->shared->resolve(name, mode.starts_with('r')) : name;
  vams_files::Open o;
  o.path = path;
  bool plus = mode.find('+') != std::string_view::npos;
  if (!vams::sim::FileTable::isType(mode)) return 0.0;
  char kind = mode[0];
  // A "w" of a file the run has emptied before appends, unless this evaluation emptied it
  // (a second "w" in one evaluation empties it again).
  const bool again = kind == 'w' && std::ranges::contains(ctx->truncatedInRun, path) &&
                     !std::ranges::contains(ctx->files.truncated, path);
  vams_files::Content* file = ctx->shared && kind != 'r' ? nullptr : contentOf(ctx, path, kind != 'r');
  if (!file && (!ctx->shared || kind == 'r')) {  // "r" of a file that does not exist: $ferror(0, ...) reports it
    ctx->files.lastError = 2;
    return 0.0;
  }
  if (ctx->shared) {  // the table's next descriptor; the file opens with this point, or when the digital half uses it
    std::string type(mode);
    if (again) type[0] = 'a';
    const size_t k = ctx->opens++;
    const uint32_t before = k < ctx->reserved.size() ? ctx->reserved[k] : 0,
                   fd = ctx->shared->reserve(name, type, !hasMode, before);
    if (k < ctx->reserved.size())
      ctx->reserved[k] = fd;
    else
      ctx->reserved.push_back(fd);
    ctx->files.log.push_back({vams_files::Op::Open, descriptor(fd), 0, path, {}, false, type[0] == 'w'});
    if (type[0] == 'w') std::erase_if(ctx->files.content, [&](const auto& f) { return f.path == path; });
    return static_cast<double>(descriptor(fd));
  }
  if (kind == 'w' && !again) {  // the first "w" of the run empties the file; a later one appends
    file->empty();
    ctx->files.truncated.push_back(path);
    // ... whether or not this iterate is accepted: an `analog initial` block (or an
    // `@(initial_step)`) runs again at every iterate until the first accepted point, and its
    // "w" must not empty what $fdebug wrote at the rejected ones (LRM 9.5.9).
    ctx->truncatedInRun.push_back(path);
    std::swap(ctx->files, ctx->filesAccepted);
    contentOf(ctx, path, true)->empty();
    std::swap(ctx->files, ctx->filesAccepted);
  }
  if (again) kind = 'a';
  o.read = kind == 'r' || plus;
  o.write = kind != 'r' || plus;
  o.append = kind == 'a';
  o.pos = kind == 'a' ? file->size : 0;
  // The lowest free descriptor or channel: closed ones are reused (LRM 9.5.1); channels
  // are bits 1..30 of a multichannel descriptor (bit 31 marks an fd), so a 31st fails.
  auto inUse = [&](int64_t fd) {
    return openFile(ctx, fd) != nullptr;
  };
  int64_t fd = 0;
  if (hasMode) {
    for (uint32_t k = 3; k < 0x7fffffffu && fd == 0; ++k)
      if (int64_t f = static_cast<int32_t>(0x80000000u | k); !inUse(f)) fd = f;
  } else {
    for (int bit = 1; bit < 31 && fd == 0; ++bit)
      if (!inUse(int64_t(1) << bit)) fd = int64_t(1) << bit;
    if (fd == 0) return 0.0;
  }
  ctx->files.open.emplace_back(fd, o);
  return static_cast<double>(fd);
}

// $fgets(str, fd): one line, its newline included; 0 at the end of the file (LRM 9.5.4.1).
double vams_sys_fgets(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  ctx->scanned.clear();
  vams_files::Open* o = openFile(ctx, descriptor(args, nargs));
  if (o && !o->read) {  // a descriptor opened for writing only (LRM 9.5.4.1, 9.5.7)
    o->error = 9;
    return 0.0;
  }
  vams_files::Content* file = o && o->read ? contentOf(ctx, o->path, false) : nullptr;
  if (!file || o->pos >= file->size) {
    if (o) o->eof = true;
    return 0.0;
  }
  const std::string& bytes = file->text();
  size_t nl = bytes.find('\n', o->pos);
  size_t end = nl == std::string::npos ? bytes.size() : nl + 1;
  ScanItem line;
  line.kind = ScanItem::String;
  line.s = bytes.substr(o->pos, end - o->pos);
  o->pos = end;
  moved(ctx, descriptor(args, nargs), *o);
  if (nl == std::string::npos) o->eof = true;  // the read ran into the end of the file (C's fgets)
  double count = static_cast<double>(line.s.size());
  ctx->scanned.push_back(std::move(line));
  return count;
}

double vams_sys_fscanf(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  ctx->scanned.clear();
  vams_files::Open* o = openFile(ctx, descriptor(args, nargs));
  vams_files::Content* file = o && o->read ? contentOf(ctx, o->path, false) : nullptr;
  if (!file) return -1.0;
  const std::string& bytes = file->text();
  size_t used = 0;
  ctx->scanned = vams::scanFormat(std::string_view(bytes).substr(std::min(o->pos, bytes.size())), text(args, nargs, 1),
                                  &used, ctx->hierName);
  o->pos += used;
  moved(ctx, descriptor(args, nargs), *o);
  // looking for a field consumes white space; the end of the input before any is EOF (9.5.4.2)
  if (ctx->scanned.empty()) {
    while (o->pos < bytes.size() && std::isspace(static_cast<unsigned char>(bytes[o->pos]))) ++o->pos;
    moved(ctx, descriptor(args, nargs), *o);
    if (o->pos >= bytes.size()) {
      o->eof = true;
      return -1.0;
    }
  }
  if (o->pos >= bytes.size()) o->eof = true;
  return static_cast<double>(ctx->scanned.size());
}

double vams_sys_feof(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  vams_files::Open* o = openFile(ctx, descriptor(args, nargs));
  return o && o->eof ? 1.0 : 0.0;  // no descriptor: nothing was read, no end of file seen (9.5.8)
}

double vams_sys_ftell(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  vams_files::Open* o = openFile(ctx, descriptor(args, nargs));
  return o ? static_cast<double>(o->pos) : -1.0;
}

double vams_sys_fseek(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  vams_files::Open* o = openFile(ctx, descriptor(args, nargs));
  const vams_files::Content* file = o ? contentOf(ctx, o->path, false) : nullptr;
  if (!file) return -1.0;
  double offset = number(args, nargs, 1, 0.0), whence = number(args, nargs, 2, 0.0);
  double target = whence == 0.0   ? offset
                  : whence == 1.0 ? static_cast<double>(o->pos) + offset
                                  : static_cast<double>(file->size) + offset;
  if (target < 0.0 || (whence != 0.0 && whence != 1.0 && whence != 2.0)) return -1.0;
  o->pos = static_cast<size_t>(target);
  moved(ctx, descriptor(args, nargs), *o);
  o->eof = false;
  return 0.0;
}

double vams_sys_rewind(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  return vams_sys_fseek(ctx, args, std::min<uint32_t>(nargs, 1));
}

double vams_sys_ferror(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  ctx->scanned.clear();
  int64_t fd = descriptor(args, nargs);
  vams_files::Open* o = openFile(ctx, fd);
  int code = o ? o->error : fd == 0 && ctx->files.lastError ? ctx->files.lastError : 9;
  ScanItem message;
  message.kind = ScanItem::String;
  message.s = code == 0 ? "" : code == 2 ? "no such file or directory" : "bad file descriptor";
  ctx->scanned.push_back(std::move(message));
  return static_cast<double>(code);
}

}  // extern "C"
