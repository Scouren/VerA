// The entries of --emit=core (core.cpp) as LLVM IR: what docs/core.md promises, over the tables core.cpp writes.
// `${key}` stands for a value of the model. The kernels are called at lane 0 of arrays with a stride of 1.
#pragma once
#include <string_view>

namespace vams::be {

inline constexpr std::string_view kCoreTypes = R"(
%core.name = type { ptr, i64, i32 }
%core.parameter = type { double, double, i32 }
%core.generator = type { ptr, i8, i8, i8, i8 }
%core.layout = type { i32, i32, i32, ptr, [12 x i8], i64, [4 x i64], i64, i64, i32, i32, [3 x i8], i8, i32, i32, i32, ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, i32, i8, i8, i8, i8 }
%core.chunk = type { ptr, ptr, ptr, i64, i64, i32, ptr, ptr, ptr }
)";

// The intrinsics of the entries, where the kernels have not declared them.
inline constexpr std::string_view kCoreIntrinsics[][2] = {
    {"llvm.memcpy.p0.p0.i64", "declare void @llvm.memcpy.p0.p0.i64(ptr, ptr, i64, i1)\n"},
    {"llvm.memset.p0.i64", "declare void @llvm.memset.p0.i64(ptr, i8, i64, i1)\n"},
    {"llvm.trunc.f64", "declare double @llvm.trunc.f64(double)\n"},
    {"llvm.fabs.f64", "declare double @llvm.fabs.f64(double)\n"},
    {"llvm.cttz.i64", "declare i64 @llvm.cttz.i64(i64, i1)\n"},
    {"llvm.copysign.f64", "declare double @llvm.copysign.f64(double, double)\n"},
};

// Of a device without $limit.
inline constexpr std::string_view kCoreNoLimits = R"(
define i32 @${symbol}seed(ptr %chunk) {
  ret i32 0
}
define i32 @${symbol}limit(ptr %chunk) {
  ret i32 0
}
)";

inline constexpr std::string_view kCoreEntries = R"(

; ---- names -------------------------------------------------------------------------------------
; The index beside a name, in letters of any case; -1: there is none. The table is in the order of the names' lengths, then of their bytes; the first
; of equal ones counts.
define internal i32 @core.find(ptr %table, i32 %count, ptr %name, i64 %length) {
entry:
  br label %next
next:
  %low = phi i32 [ 0, %entry ], [ %low.above, %above ], [ %low, %below ]
  %left = phi i32 [ %count, %entry ], [ %left.above, %above ], [ %half, %below ]
  %found = phi i32 [ -1, %entry ], [ %found, %above ], [ %found.below, %below ]
  %more = icmp ne i32 %left, 0
  br i1 %more, label %look, label %done
look:
  %half = lshr i32 %left, 1
  %k = add i32 %low, %half
  %known = getelementptr %core.name, ptr %table, i32 %k
  %known.length.at = getelementptr %core.name, ptr %known, i32 0, i32 1
  %known.length = load i64, ptr %known.length.at
  %fits = icmp eq i64 %known.length, %length
  br i1 %fits, label %text.of, label %other.length
other.length:
  %shorter = icmp ult i64 %known.length, %length
  br i1 %shorter, label %above, label %below
text.of:
  %text = load ptr, ptr %known
  br label %letter
letter:
  %j = phi i64 [ 0, %text.of ], [ %j.next, %equal ]
  %all = icmp eq i64 %j, %length
  br i1 %all, label %same.name, label %compare
compare:
  %given.at = getelementptr i8, ptr %name, i64 %j
  %given = load i8, ptr %given.at
  %from.a = sub i8 %given, 65
  %capital = icmp ult i8 %from.a, 26
  %small = or i8 %given, 32
  %folded = select i1 %capital, i8 %small, i8 %given
  %wanted.at = getelementptr i8, ptr %text, i64 %j
  %wanted = load i8, ptr %wanted.at
  %same = icmp eq i8 %folded, %wanted
  br i1 %same, label %equal, label %other
equal:
  %j.next = add i64 %j, 1
  br label %letter
other:
  %before = icmp ult i8 %wanted, %folded
  br i1 %before, label %above, label %below
same.name:
  %index.at = getelementptr %core.name, ptr %known, i32 0, i32 2
  %index = load i32, ptr %index.at
  br label %below
above:
  %low.above = add i32 %k, 1
  %behind = add i32 %half, 1
  %left.above = sub i32 %left, %behind
  br label %next
below:
  %found.below = phi i32 [ %found, %other.length ], [ %found, %other ], [ %index, %same.name ]
  br label %next
done:
  ret i32 %found
}

; ---- the card ----------------------------------------------------------------------------------
define void @${symbol}initialize(ptr %card) {
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %card, ptr align 8 @core.defaults, i64 ${wordsBytes}, i1 false)
  ret void
}

; What the simulator says of itself: status 1 where the model does not ask for it.
define zeroext i8 @${symbol}set_simparam(ptr %card, ptr %name, i64 %length, double %value) {
entry:
  %index = call i32 @core.find(ptr @core.simulator, i32 ${simulator}, ptr %name, i64 %length)
  %none = icmp eq i32 %index, -1
  br i1 %none, label %unknown, label %known
unknown:
  ret i8 1
known:
  %word = and i32 %index, 65535
  %word.at = getelementptr double, ptr %card, i32 %word
  store double %value, ptr %word.at
  %which = lshr i32 %index, 16
  %default = icmp ne i32 %which, 0
  br i1 %default, label %parameter, label %done
parameter:
  %p = sub i32 %which, 1
  %p.at = getelementptr double, ptr %card, i32 %p
  store double %value, ptr %p.at
  %given = getelementptr double, ptr %card, i32 ${given}
  %flag.at = getelementptr i8, ptr %given, i32 %p
  store i8 1, ptr %flag.at
  br label %done
done:
  ret i8 0
}

define zeroext i8 @${symbol}set(ptr %card, ptr %name, i64 %length, double %value) {
entry:
  %index = call i32 @core.find(ptr @core.names, i32 ${names}, ptr %name, i64 %length)
  %none = icmp eq i32 %index, -1
  br i1 %none, label %unknown, label %known
unknown:
  ret i8 1
known:
  %flags.at = getelementptr %core.parameter, ptr @core.about, i32 %index, i32 2
  %flags = load i32, ptr %flags.at
  %is.integer = and i32 %flags, ${flagInteger}
  %real = icmp eq i32 %is.integer, 0
  br i1 %real, label %store, label %integer
integer:
  %whole = call double @llvm.trunc.f64(double %value)
  %exact = fcmp oeq double %whole, %value
  %above = fcmp oge double %value, -2147483648.0
  %below = fcmp ole double %value, 2147483647.0
  %inside = and i1 %above, %below
  %fits = and i1 %exact, %inside
  br i1 %fits, label %store, label %fraction
fraction:
  ret i8 2
store:
  %at = getelementptr double, ptr %card, i32 %index
  store double %value, ptr %at
  %given = getelementptr double, ptr %card, i32 ${given}
  %flag.at = getelementptr i8, ptr %given, i32 %index
  store i8 1, ptr %flag.at
  ret i8 0
}

define zeroext i8 @${symbol}finish(ptr %card) {
entry:
  %in = alloca [${parameters} x double], align 8
  %given = alloca [${givenWords} x double], align 8
  %refused = alloca [${parameters} x i8], align 8
  %texts = alloca [${parameters} x ptr], align 8
  %textsOut = alloca [${parameters} x ptr], align 8
  %given.at = getelementptr double, ptr %card, i32 ${given}
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %in, ptr align 8 %card, i64 ${parametersBytes}, i1 false)
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %given, ptr align 8 %given.at, i64 ${givenWordsBytes}, i1 false)
  call void @llvm.memset.p0.i64(ptr align 8 %refused, i8 0, i64 ${parameters}, i1 false)
  call void @llvm.memset.p0.i64(ptr align 8 %texts, i8 0, i64 ${parametersBytes}, i1 false)
  %failed = ${paramSetup}
  %computed = icmp eq i32 %failed, 0
  br i1 %computed, label %check, label %range
check:
  %k = phi i32 [ 0, %entry ], [ %k.next, %good ]
  %more = icmp ult i32 %k, ${parameters}
  br i1 %more, label %parameter, label %setup
parameter:
  %about = getelementptr %core.parameter, ptr @core.about, i32 %k
  %high.at = getelementptr %core.parameter, ptr %about, i32 0, i32 1
  %flags.at = getelementptr %core.parameter, ptr %about, i32 0, i32 2
  %low = load double, ptr %about
  %high = load double, ptr %high.at
  %flags = load i32, ptr %flags.at
  %value.at = getelementptr double, ptr %card, i32 %k
  %value = load double, ptr %value.at
  %flag.at = getelementptr i8, ptr %given, i32 %k
  %flag = load i8, ptr %flag.at
  %is.given = icmp ne i8 %flag, 0
  %shape.bit = and i32 %flags, ${flagShape}
  %is.shape = icmp ne i32 %shape.bit, 0
  %default.at = getelementptr double, ptr @core.defaults, i32 %k
  %default = load double, ptr %default.at
  %changed = fcmp une double %value, %default
  %fixed = and i1 %is.given, %is.shape
  %other.shape = and i1 %fixed, %changed
  br i1 %other.shape, label %structure, label %bounds
bounds:
  %refused.at = getelementptr i8, ptr %refused, i32 %k
  %refused.flag = load i8, ptr %refused.at
  %is.refused = icmp ne i8 %refused.flag, 0
  %low.bit = and i32 %flags, ${flagLow}
  %low.in = icmp ne i32 %low.bit, 0
  %above.or = fcmp oge double %value, %low
  %above.only = fcmp ogt double %value, %low
  %above = select i1 %low.in, i1 %above.or, i1 %above.only
  %high.bit = and i32 %flags, ${flagHigh}
  %high.in = icmp ne i32 %high.bit, 0
  %below.or = fcmp ole double %value, %high
  %below.only = fcmp olt double %value, %high
  %below = select i1 %high.in, i1 %below.or, i1 %below.only
  %inside = and i1 %above, %below
  %range.bit = and i32 %flags, ${flagRange}
  %free = icmp eq i32 %range.bit, 0
  %unchecked = or i1 %free, ${hasParamSetup}
  %fits = or i1 %inside, %unchecked
  %not.refused = xor i1 %is.refused, true
  %is.good = and i1 %fits, %not.refused
  br i1 %is.good, label %good, label %range
good:
  %k.next = add i32 %k, 1
  br label %check
structure:
  ret i8 6
range:
  ret i8 4
setup:
  ; a model that stops at its first evaluation refuses its card, whatever the bias
  %status = call i32 @core.check(ptr %card, ptr null)
  %stops = and i32 %status, ${refusing}
  %good.card = icmp eq i32 %stops, 0
  %answer = select i1 %good.card, i8 0, i8 4
  ret i8 %answer
}

; What the card and the temperature decide of an evaluation, computed once into the words behind the card: for the whole model's
; linearize, accept and limit. A card that kernels alone read has no such words.
define void @${symbol}prepare(ptr %card) {
  %cache = getelementptr double, ptr %card, i32 ${cache}
  call void @core.setup(ptr %card, ptr %cache)
  ret void
}
define internal void @core.setup(ptr %card, ptr %cache) alwaysinline {
  %T.at = getelementptr double, ptr %card, i32 ${temperature}
  %T = load double, ptr %T.at
  ${setup}
  ret void
}

; The part of an evaluation that a card alone is asked for, with every unknown at 0: what each branch with an unknown of its own is
; (4: a short), and whether the model gives up. Its status.
define internal i32 @core.check(ptr %card, ptr %modes) {
  %env = alloca [${envSize} x i8], align 8
  %x = alloca [${nodes} x double], align 8
  %out = alloca [${checkRoom} x double], align 8
  %next = alloca [${cells} x double], align 8
  call void @llvm.memset.p0.i64(ptr align 8 %x, i8 0, i64 ${nodesBytes}, i1 false)
  call void @core.prepare(ptr %env, ptr @core.fieldsAtRest, ptr %card, ptr null, ptr %modes, ptr null, i32 ${analysisDc})
  %T.at = getelementptr double, ptr %card, i32 ${temperature}
  %T = load double, ptr %T.at
  %conductance = getelementptr double, ptr %out, i32 ${checkNodes}
  %status = ${check}
  ret i32 %status
}

define zeroext i8 @${symbol}value(ptr %card, ptr %name, i64 %length, ptr %into) {
entry:
  %index = call i32 @core.find(ptr @core.names, i32 ${names}, ptr %name, i64 %length)
  %none = icmp eq i32 %index, -1
  br i1 %none, label %unknown, label %known
unknown:
  ret i8 1
known:
  %flags.at = getelementptr %core.parameter, ptr @core.about, i32 %index, i32 2
  %flags = load i32, ptr %flags.at
  %is.integer = and i32 %flags, ${flagInteger}
  %real = icmp eq i32 %is.integer, 0
  br i1 %real, label %answer, label %integer
integer:
  ret i8 5
answer:
  %at = getelementptr double, ptr %card, i32 %index
  %value = load double, ptr %at
  store double %value, ptr %into
  ret i8 0
}

; Whether two finished cards are one: the same bits in every value, whichever of them were given. Where a model asks what was given,
; the cards are one if all that it works out of them is the same.
define zeroext i1 @${symbol}same(ptr %a, ptr %b) {
entry:
  br label %next
next:
  %k = phi i32 [ 0, %entry ], [ %k.next, %word ]
  %so.far = phi i1 [ true, %entry ], [ %same, %word ]
  %flags.far = phi i1 [ true, %entry ], [ %flags, %word ]
  %more = icmp ult i32 %k, ${words}
  br i1 %more, label %word, label %values
word:
  %a.at = getelementptr i64, ptr %a, i32 %k
  %b.at = getelementptr i64, ptr %b, i32 %k
  %a.word = load i64, ptr %a.at
  %b.word = load i64, ptr %b.at
  %differs = xor i64 %a.word, %b.word
  %flag.word = sub i32 %k, ${given}
  %is.flags = icmp ult i32 %flag.word, ${givenWords}
  %slot = select i1 %is.flags, i32 %flag.word, i32 0
  %read.at = getelementptr i64, ptr @core.givenRead, i32 %slot
  %read = load i64, ptr %read.at
  %noise.at = getelementptr i64, ptr @core.givenNoise, i32 %slot
  %noise = load i64, ptr %noise.at
  %mask = select i1 %is.flags, i64 %noise, i64 -1
  %counts = and i64 %differs, %mask
  %equal = icmp eq i64 %counts, 0
  %same = and i1 %so.far, %equal
  %read.mask = select i1 %is.flags, i64 %read, i64 0
  %read.differs = and i64 %differs, %read.mask
  %read.equal = icmp eq i64 %read.differs, 0
  %flags = and i1 %flags.far, %read.equal
  %k.next = add i32 %k, 1
  br label %next
values:
  br i1 %so.far, label %asked, label %no
asked:
  br i1 %flags.far, label %yes, label %work
work:
  %a.cache = alloca [${cacheRoom} x double], align 8
  %b.cache = alloca [${cacheRoom} x double], align 8
  call void @core.setup(ptr %a, ptr %a.cache)
  call void @core.setup(ptr %b, ptr %b.cache)
  br label %number
number:
  %c = phi i32 [ 0, %work ], [ %c.next, %compare ]
  %c.more = icmp ult i32 %c, ${cacheNumbers}
  br i1 %c.more, label %compare, label %yes
compare:
  %a.number.at = getelementptr i64, ptr %a.cache, i32 %c
  %b.number.at = getelementptr i64, ptr %b.cache, i32 %c
  %a.number = load i64, ptr %a.number.at
  %b.number = load i64, ptr %b.number.at
  %c.next = add i32 %c, 1
  %one = icmp eq i64 %a.number, %b.number
  br i1 %one, label %number, label %no
yes:
  ret i1 true
no:
  ret i1 false
}

define zeroext i8 @${symbol}instance(ptr %fields, ptr %name, i64 %length, double %value) {
  %index = call i32 @core.find(ptr @core.fields, i32 ${fieldNames}, ptr %name, i64 %length)
  %none = icmp eq i32 %index, -1
  br i1 %none, label %unknown, label %known
unknown:
  ret i8 1
known:
  %at = getelementptr double, ptr %fields, i32 %index
  store double %value, ptr %at
  ret i8 0
}

; Per unknown the lowest one that shorts join it with, and a bit for each that they join with ground.
define i64 @${symbol}collapse(ptr %card, ptr %roots) {
entry:
  %modes = alloca [${branches} x i8], align 8
  call void @llvm.memset.p0.i64(ptr align 8 %modes, i8 0, i64 ${branches}, i1 false)
  br label %each
each:
  %u = phi i32 [ 0, %entry ], [ %u.next, %itself ]
  %more = icmp ult i32 %u, ${unknowns}
  br i1 %more, label %itself, label %evaluate
itself:
  %root.at = getelementptr i8, ptr %roots, i32 %u
  %own = trunc i32 %u to i8
  store i8 %own, ptr %root.at
  %u.next = add i32 %u, 1
  br label %each
evaluate:
  %any = icmp ne i32 ${shorts}, 0
  br i1 %any, label %run, label %none
none:
  ret i64 0
run:
  %status = call i32 @core.check(ptr %card, ptr %modes)
  br label %short
short:
  %s = phi i32 [ 0, %run ], [ %s.next, %joined ]
  %ground = phi i64 [ 0, %run ], [ %ground.next, %joined ]
  %left = icmp ult i32 %s, ${shorts}
  br i1 %left, label %look, label %done
look:
  %node.at = getelementptr [4 x i32], ptr @core.shorts, i32 %s, i32 0
  %into.at = getelementptr [4 x i32], ptr @core.shorts, i32 %s, i32 1
  %flow.at = getelementptr [4 x i32], ptr @core.shorts, i32 %s, i32 2
  %branch.at = getelementptr [4 x i32], ptr @core.shorts, i32 %s, i32 3
  %node = load i32, ptr %node.at
  %into = load i32, ptr %into.at
  %flow = load i32, ptr %flow.at
  %branch = load i32, ptr %branch.at
  %mode.at = getelementptr i8, ptr %modes, i32 %branch
  %mode = load i8, ptr %mode.at
  %is.short = icmp eq i8 %mode, 4
  br i1 %is.short, label %join, label %joined
join:
  ; the flow through a short is no unknown: held at ground
  %flow.known = icmp ult i32 %flow, 64
  %flow.shift = and i32 %flow, 63
  %flow.wide = zext i32 %flow.shift to i64
  %flow.bit = shl i64 1, %flow.wide
  %flow.held = select i1 %flow.known, i64 %flow.bit, i64 0
  %with.flow = or i64 %ground, %flow.held
  %a.at = getelementptr i8, ptr %roots, i32 %node
  %a.byte = load i8, ptr %a.at
  %a = zext i8 %a.byte to i32
  %to.ground = icmp eq i32 %into, 64
  %into.slot = select i1 %to.ground, i32 0, i32 %into
  %b.at = getelementptr i8, ptr %roots, i32 %into.slot
  %b.byte = load i8, ptr %b.at
  %b = zext i8 %b.byte to i32
  %a.wide = zext i32 %a to i64
  %b.wide = zext i32 %b to i64
  %a.bit = shl i64 1, %a.wide
  %b.bit = shl i64 1, %b.wide
  %lower = icmp ult i32 %a, %b
  %low = select i1 %lower, i32 %a, i32 %b
  %high = select i1 %lower, i32 %b, i32 %a
  %keep = select i1 %to.ground, i32 %a, i32 %low
  %from = select i1 %to.ground, i32 %a, i32 %high
  %keep.byte = trunc i32 %keep to i8
  br label %rename
rename:
  %r = phi i32 [ 0, %join ], [ %r.next, %one ]
  %r.more = icmp ult i32 %r, ${unknowns}
  br i1 %r.more, label %one, label %renamed
one:
  %r.at = getelementptr i8, ptr %roots, i32 %r
  %r.byte = load i8, ptr %r.at
  %r.root = zext i8 %r.byte to i32
  %moves = icmp eq i32 %r.root, %from
  %r.new = select i1 %moves, i8 %keep.byte, i8 %r.byte
  store i8 %r.new, ptr %r.at
  %r.next = add i32 %r, 1
  br label %rename
renamed:
  ; a group is at ground when one of the two was, or this short leads there: the bit is its root's
  %either = or i64 %a.bit, %b.bit
  %joined.bits = select i1 %to.ground, i64 %a.bit, i64 %either
  %was = and i64 %with.flow, %joined.bits
  %was.held = icmp ne i64 %was, 0
  %held = or i1 %was.held, %to.ground
  %keep.wide = zext i32 %keep to i64
  %keep.bit = shl i64 1, %keep.wide
  %held.bit = select i1 %held, i64 %keep.bit, i64 0
  %with.group = or i64 %with.flow, %held.bit
  br label %joined
joined:
  %ground.next = phi i64 [ %ground, %look ], [ %with.group, %renamed ]
  %s.next = add i32 %s, 1
  br label %short
done:
  ; from the roots to every unknown of a group
  br label %spread
spread:
  %m = phi i32 [ 0, %done ], [ %m.next, %member ]
  %answer = phi i64 [ %ground, %done ], [ %answer.next, %member ]
  %m.more = icmp ult i32 %m, ${unknowns}
  br i1 %m.more, label %member, label %end
member:
  %m.at = getelementptr i8, ptr %roots, i32 %m
  %m.byte = load i8, ptr %m.at
  %m.root = zext i8 %m.byte to i64
  %root.held = lshr i64 %ground, %m.root
  %root.bit = and i64 %root.held, 1
  %m.wide = zext i32 %m to i64
  %m.bit = shl i64 %root.bit, %m.wide
  %answer.next = or i64 %answer, %m.bit
  %m.next = add i32 %m, 1
  br label %spread
end:
  ret i64 %answer
}

; Per row the unknowns its current depends on with this card, and those that the card joins with one of them.
define void @${symbol}dc_pattern(ptr %card, ptr %rows) {
entry:
  %roots = alloca [${unknowns} x i8], align 8
  %own = alloca [${unknowns} x i64], align 8
  %cache = alloca [${cacheRoom} x double], align 8
  %held = call i64 @${symbol}collapse(ptr %card, ptr %roots)
  call void @core.setup(ptr %card, ptr %cache)
${restSteps}  br label %row
row:
  %u = phi i32 [ 0, %entry ], [ %u.next, %store ]
  %more = icmp ult i32 %u, ${unknowns}
  br i1 %more, label %start, label %done
start:
  %declared.at = getelementptr i64, ptr %own, i32 %u
  %declared = load i64, ptr %declared.at
  br label %first
first:
  %i = phi i32 [ 0, %start ], [ %i.next, %first.next ]
  %mask.i = phi i64 [ %declared, %start ], [ %mask.j, %first.next ]
  %i.more = icmp ult i32 %i, ${unknowns}
  br i1 %i.more, label %second, label %store
second:
  %j = phi i32 [ 0, %first ], [ %j.next, %pair ]
  %mask.j = phi i64 [ %mask.i, %first ], [ %mask.next, %pair ]
  %j.more = icmp ult i32 %j, ${unknowns}
  br i1 %j.more, label %pair, label %first.next
pair:
  %i.at = getelementptr i8, ptr %roots, i32 %i
  %j.at = getelementptr i8, ptr %roots, i32 %j
  %i.root = load i8, ptr %i.at
  %j.root = load i8, ptr %j.at
  %joined = icmp eq i8 %i.root, %j.root
  %i.wide = zext i32 %i to i64
  %j.wide = zext i32 %j to i64
  %own.shifted = lshr i64 %declared, %i.wide
  %own.bit = and i64 %own.shifted, 1
  %j.bit = shl i64 %own.bit, %j.wide
  %added = select i1 %joined, i64 %j.bit, i64 0
  %mask.next = or i64 %mask.j, %added
  %j.next = add i32 %j, 1
  br label %second
first.next:
  %i.next = add i32 %i, 1
  br label %first
store:
  %row.at = getelementptr i64, ptr %rows, i32 %u
  store i64 %mask.i, ptr %row.at
  %u.next = add i32 %u, 1
  br label %row
done:
  ret void
}

; ---- evaluations -------------------------------------------------------------------------------
; What an evaluation is told besides its point: the same for all elements of a chunk. `%fields`: the multiplier, the time, whether time stands still.
define internal void @core.prepare(ptr %env, ptr %fields, ptr %card, ptr %noise, ptr %modes, ptr %limits, i32 %analysis) alwaysinline {
  call void @llvm.memset.p0.i64(ptr align 8 %env, i8 0, i64 ${envSize}, i1 false)
  %analysis.at = getelementptr i8, ptr %env, i64 ${envAnalysis}
  store i32 %analysis, ptr %analysis.at
  %simparam = getelementptr double, ptr %card, i32 ${simparams}
  %simparam.at = getelementptr i8, ptr %env, i64 ${envSimparam}
  store ptr %simparam, ptr %simparam.at
  %m.at = getelementptr i8, ptr %env, i64 ${envMfactor}
  store ptr %fields, ptr %m.at
  %given = getelementptr double, ptr %card, i32 ${given}
  %given.at = getelementptr i8, ptr %env, i64 ${envGiven}
  store ptr %given, ptr %given.at
  %noise.at = getelementptr i8, ptr %env, i64 ${envNoise}
  store ptr %noise, ptr %noise.at
  %modes.at = getelementptr i8, ptr %env, i64 ${envModes}
  store ptr %modes, ptr %modes.at
  %limits.at = getelementptr i8, ptr %env, i64 ${envLimits}
  store ptr %limits, ptr %limits.at
  ret void
}

; One device at `x`, a value per node: RES, CHG, JR and JQ side by side in `out`. `static`: RES and JR alone.
define internal i32 @core.evaluate(ptr %x, ptr %state, ptr %fields, ptr %card, ptr %cache, ptr %out, ptr %next, ptr %env, i1 %static) alwaysinline {
entry:
  %time.at = getelementptr double, ptr %fields, i32 1
  %time = load double, ptr %time.at
  %T.at = getelementptr double, ptr %card, i32 ${temperature}
  %T = load double, ptr %T.at
  %charge = getelementptr double, ptr %out, i32 ${nodes}
  %conductance = getelementptr double, ptr %charge, i32 ${nodes}
  %capacitance = getelementptr double, ptr %conductance, i32 ${entries}
  br i1 %static, label %currents, label %all
currents:
  %some.status = call i32 @model_eval_nodes_resist_lane(ptr %x, ptr %card, ptr %cache, double %T, double %time, ptr %out, ptr %conductance, ptr %state, ptr %next, ptr %env, i64 0, i64 1, i64 0)
  ret i32 %some.status
all:
  %all.status = call i32 @model_eval_nodes_lane(ptr %x, ptr %card, ptr %cache, double %T, double %time, ptr %out, ptr %charge, ptr %conductance, ptr %capacitance, ptr %state, ptr %next, ptr %env, i64 0, i64 1, i64 0)
  ret i32 %all.status
}

; Element `e` from the columns: the point, the fields (where the model does not read them the time is 0, and it stands still) and the first `states`
; cells of its state; the multiplier. Before the first element `%state` has every variable's first value (@core.cells).
define internal double @core.gather(ptr %columns, i64 %e, ptr %x, ptr %state, i32 %states, ptr %fields) alwaysinline {
entry:
${gatherSteps}
  %m.column.at = getelementptr ptr, ptr %columns, i32 ${unknowns}
  %m.column = load ptr, ptr %m.column.at
  %m.value.at = getelementptr double, ptr %m.column, i64 %e
  %m = load double, ptr %m.value.at
  store double %m, ptr %fields
  %time.at = getelementptr double, ptr %fields, i32 1
  store double 0.0, ptr %time.at
  %static.at = getelementptr double, ptr %fields, i32 2
  store double 1.0, ptr %static.at
${fieldSteps}  br label %states.start
states.start:
  %state.columns = getelementptr ptr, ptr %m.column.at, i32 ${fields}
  br label %cell
cell:
  %s = phi i32 [ 0, %states.start ], [ %s.next, %cell.one ]
  %s.more = icmp ult i32 %s, %states
  br i1 %s.more, label %cell.one, label %done
cell.one:
  %s.column.at = getelementptr ptr, ptr %state.columns, i32 %s
  %s.column = load ptr, ptr %s.column.at
  %s.value.at = getelementptr double, ptr %s.column, i64 %e
  %s.value = load double, ptr %s.value.at
  %cell.at = getelementptr i32, ptr @core.cellOf, i32 %s
  %cell.number = load i32, ptr %cell.at
  %s.at = getelementptr double, ptr %state, i32 %cell.number
  store double %s.value, ptr %s.at
  %s.next = add i32 %s, 1
  br label %cell
done:
  ret double %m
}

; The flags of a kernel's status: 2 for $fatal or a failure, 8 for $finish and $stop.
define internal i32 @core.flags(i32 %status) alwaysinline {
  %fails = and i32 %status, ${failed}
  %does.fail = icmp ne i32 %fails, 0
  %fatal = select i1 %does.fail, i32 2, i32 0
  %ends = and i32 %status, ${ended}
  %does.end = icmp ne i32 %ends, 0
  %finish = select i1 %does.end, i32 8, i32 0
${flags}
  ret i32 %flags
}

; The outputs of element `e` times the multiplier, the currents carried from `x` to the iterate if there is one, into element
; `to` of a column each. `static`: currents and conductances alone. 
define internal void @core.store(ptr %out, ptr %columns, i64 %to, double %m, ptr %iterate, i64 %e, ptr %x, i1 %static) alwaysinline {
entry:
  %stays = icmp eq ptr %iterate, null
  br i1 %stays, label %here, label %there
${oneStoreSteps}
}
; ... into a row of its own, output after output.
define internal void @core.store.row(ptr %out, ptr %row, double %m, ptr %iterate, i64 %e, ptr %x, i1 %static) alwaysinline {
entry:
  %stays = icmp eq ptr %iterate, null
  br i1 %stays, label %here, label %there
${oneRowSteps}
}

; The same for outputs that share columns: each goes where `places` says, added to what an output before has put there.
define internal void @core.store.shared(ptr %row, ptr %columns, ptr %places, i64 %e, i32 %count) alwaysinline {
entry:
  br label %next
next:
  %o = phi i32 [ 0, %entry ], [ %o.next, %written ]
  %stores = phi i32 [ 0, %entry ], [ %stores.next, %written ]
  %more = icmp ult i32 %o, %count
  br i1 %more, label %one, label %done
one:
  %row.at = getelementptr double, ptr %row, i32 %o
  %value = load double, ptr %row.at
  %place.at = getelementptr i16, ptr %places, i32 %o
  %place.short = load i16, ptr %place.at
  %place = zext i16 %place.short to i32
  %column.at = getelementptr ptr, ptr %columns, i32 %place
  %column = load ptr, ptr %column.at
  %into = getelementptr double, ptr %column, i64 %e
  %is.first = icmp eq i32 %place, %stores
  br i1 %is.first, label %new, label %added
new:
  store double %value, ptr %into
  br label %written
added:
  %already = load double, ptr %into
  %together = fadd double %already, %value
  store double %together, ptr %into
  br label %written
written:
  %is.new = zext i1 %is.first to i32
  %stores.next = add i32 %stores, %is.new
  %o.next = add i32 %o, 1
  br label %next${sharedLoop}
done:
  ret void
}

; The elements from %first on, one after the other (core_four_entries.h has the entries).
define internal i32 @core.linearize(ptr %chunk, i32 %count, i1 %static, i64 %first) alwaysinline {
entry:
  %env = alloca [${envSize} x i8], align 8
  %fields = alloca [${fieldRoom} x double], align 8
  %x = alloca [${nodes} x double], align 8
  %state = alloca [${cells} x double], align 8
  %next = alloca [${cells} x double], align 8
  %out = alloca [${room} x double], align 8
  %row = alloca [${outputs} x double], align 8
  call void @llvm.memset.p0.i64(ptr align 8 %x, i8 0, i64 ${nodesBytes}, i1 false)
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %state, ptr align 8 @core.cells, i64 ${cellsBytes}, i1 false)
  %outputs.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 1
  %card.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 2
  %end.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 4
  %iterate.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 6
  %places.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 7
  %inputs = load ptr, ptr %chunk
  %columns = load ptr, ptr %outputs.at
  %card = load ptr, ptr %card.at
  %end = load i64, ptr %end.at
  %iterate = load ptr, ptr %iterate.at
  %places = load ptr, ptr %places.at
  %own.columns = icmp eq ptr %places, null
  %cache = getelementptr double, ptr %card, i32 ${cache}
  call void @core.prepare(ptr %env, ptr %fields, ptr %card, ptr null, ptr null, ptr null, i32 ${analysisDc})
  br label %element
element:
  %e = phi i64 [ %first, %entry ], [ %e.next, %stored ]
  %flags = phi i32 [ 0, %entry ], [ %flags.next, %stored ]
  %more = icmp ult i64 %e, %end
  br i1 %more, label %evaluate, label %done
evaluate:
  %m.given = call double @core.gather(ptr %inputs, i64 %e, ptr %x, ptr %state, i32 ${state}, ptr %fields)
  %status = call i32 @core.evaluate(ptr %x, ptr %state, ptr %fields, ptr %card, ptr %cache, ptr %out, ptr %next, ptr %env, i1 %static)
  %ended = call i32 @core.flags(i32 %status)
  %flags.next = or i32 %flags, %ended
  ; no solve may take what a failed evaluation left
  %fails = and i32 %status, ${failed}
  %usable = icmp eq i32 %fails, 0
  %m = select i1 %usable, double %m.given, double 0x7FF8000000000000
  br i1 %own.columns, label %own, label %shared
own:
  call void @core.store(ptr %out, ptr %columns, i64 %e, double %m, ptr %iterate, i64 %e, ptr %x, i1 %static)
  br label %stored
shared:
  call void @core.store.row(ptr %out, ptr %row, double %m, ptr %iterate, i64 %e, ptr %x, i1 %static)
  call void @core.store.shared(ptr %row, ptr %columns, ptr %places, i64 %e, i32 %count)
  br label %stored
stored:
  %e.next = add i64 %e, 1
  br label %element
done:
  ret i32 %flags
}

; The elements from %first on, one after the other (core_four_entries.h has the entry).
define internal i32 @core.accept(ptr %chunk, i64 %first) {
entry:
  %env = alloca [${envSize} x i8], align 8
  %fields = alloca [${fieldRoom} x double], align 8
  %x = alloca [${nodes} x double], align 8
  %state = alloca [${cells} x double], align 8
  %next = alloca [${cells} x double], align 8
  %out = alloca [${room} x double], align 8
  call void @llvm.memset.p0.i64(ptr align 8 %x, i8 0, i64 ${nodesBytes}, i1 false)
  %outputs.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 1
  %card.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 2
  %end.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 4
  %inputs = load ptr, ptr %chunk
  %columns = load ptr, ptr %outputs.at
  %card = load ptr, ptr %card.at
  %end = load i64, ptr %end.at
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %state, ptr align 8 @core.cells, i64 ${cellsBytes}, i1 false)
  %cache = getelementptr double, ptr %card, i32 ${cache}
  call void @core.prepare(ptr %env, ptr %fields, ptr %card, ptr null, ptr null, ptr null, i32 ${analysisDc})
  %remembers = icmp ne i32 ${state}, 0
  br i1 %remembers, label %element, label %nothing
nothing:
  ret i32 0
element:
  %e = phi i64 [ %first, %entry ], [ %e.next, %stored ]
  %flags = phi i32 [ 0, %entry ], [ %flags.next, %stored ]
  %more = icmp ult i64 %e, %end
  br i1 %more, label %evaluate, label %done
evaluate:
  %m = call double @core.gather(ptr %inputs, i64 %e, ptr %x, ptr %state, i32 ${state}, ptr %fields)
  %part.time.at = getelementptr double, ptr %fields, i32 1
  %part.time = load double, ptr %part.time.at
  %part.T.at = getelementptr double, ptr %card, i32 ${temperature}
  %part.T = load double, ptr %part.T.at
  %part.conductance = getelementptr double, ptr %out, i32 ${nodes}
  %status = ${evaluateStates}
  %ended = call i32 @core.flags(i32 %status)
  %flags.next = or i32 %flags, %ended
  br label %store
store:
  %s = phi i32 [ 0, %evaluate ], [ %s.next, %store.one ]
  %s.more = icmp ult i32 %s, ${state}
  br i1 %s.more, label %store.one, label %stored
store.one:
  %cell.at = getelementptr i32, ptr @core.cellOf, i32 %s
  %cell.number = load i32, ptr %cell.at
  %value.at = getelementptr double, ptr %next, i32 %cell.number
  %value = load double, ptr %value.at
  %column.at = getelementptr ptr, ptr %columns, i32 %s
  %column = load ptr, ptr %column.at
  %into = getelementptr double, ptr %column, i64 %e
  store double %value, ptr %into
  %s.next = add i32 %s, 1
  br label %store
stored:
  %e.next = add i64 %e, 1
  br label %element
done:
  ret i32 %flags
}

; Per generator its density at 1 Hz, then per generator its exponent. The kernel gives a coefficient, a power, an exponent.
define i32 @${symbol}noise(ptr %chunk) {
entry:
  %env = alloca [${envSize} x i8], align 8
  %fields = alloca [${fieldRoom} x double], align 8
  %x = alloca [${nodes} x double], align 8
  %state = alloca [${cells} x double], align 8
  %next = alloca [${cells} x double], align 8
  %out = alloca [${room} x double], align 8
  %terms = alloca [${generators} x [3 x double]], align 8
  call void @llvm.memset.p0.i64(ptr align 8 %x, i8 0, i64 ${nodesBytes}, i1 false)
  %outputs.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 1
  %card.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 2
  %first.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 3
  %end.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 4
  %inputs = load ptr, ptr %chunk
  %columns = load ptr, ptr %outputs.at
  %card = load ptr, ptr %card.at
  %first = load i64, ptr %first.at
  %end = load i64, ptr %end.at
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %state, ptr align 8 @core.cells, i64 ${cellsBytes}, i1 false)
  %T.at = getelementptr double, ptr %card, i32 ${temperature}
  %T = load double, ptr %T.at
  %time.at = getelementptr double, ptr %fields, i32 1
  %conductance = getelementptr double, ptr %out, i32 ${nodes}
  call void @core.prepare(ptr %env, ptr %fields, ptr %card, ptr %terms, ptr null, ptr null, i32 ${analysisNoise})
  %any = icmp ne i32 ${generators}, 0
  br i1 %any, label %element, label %nothing
nothing:
  ret i32 0
element:
  %e = phi i64 [ %first, %entry ], [ %e.next, %stored ]
  %flags = phi i32 [ 0, %entry ], [ %flags.next, %stored ]
  %more = icmp ult i64 %e, %end
  br i1 %more, label %evaluate, label %done
evaluate:
  call void @llvm.memset.p0.i64(ptr align 8 %terms, i8 0, i64 ${generatorsBytes}, i1 false)
  %m = call double @core.gather(ptr %inputs, i64 %e, ptr %x, ptr %state, i32 ${state}, ptr %fields)
  %time = load double, ptr %time.at
  %status = ${noise}
  %ended = call i32 @core.flags(i32 %status)
  br label %store
store:
  %k = phi i32 [ 0, %evaluate ], [ %k.next, %store.one ]
  %k.more = icmp ult i32 %k, ${generators}
  br i1 %k.more, label %store.one, label %stored
store.one:
  %coefficient.at = getelementptr [3 x double], ptr %terms, i32 %k, i32 0
  %power.at = getelementptr [3 x double], ptr %terms, i32 %k, i32 1
  %exponent.at = getelementptr [3 x double], ptr %terms, i32 %k, i32 2
  %coefficient = load double, ptr %coefficient.at
  %power = load double, ptr %power.at
  %exponent = load double, ptr %exponent.at
  %kind.at = getelementptr i8, ptr @core.noiseKinds, i32 %k
  %kind = load i8, ptr %kind.at
  %flicker.bit = and i8 %kind, 1
  %flicker = icmp ne i8 %flicker.bit, 0
  %shared.bit = and i8 %kind, 2
  %shared = icmp ne i8 %shared.bit, 0
  ; a flicker power may be negative: the sign of its contribution (LRM 4.6.4.2), not of a density
  %power.size = call double @llvm.fabs.f64(double %power)
  %power.used = select i1 %flicker, double %power.size, double %power
  %once = fmul double %m, %coefficient
  %twice = fmul double %once, %coefficient
  %product = fmul double %twice, %power.used
  ; a source whose statement did not run is silent, whatever its power
  %silent = fcmp oeq double %coefficient, 0.0
  %density = select i1 %silent, double 0.0, double %product
  %signed = call double @llvm.copysign.f64(double %density, double %coefficient)
  %given = select i1 %shared, double %signed, double %density
  %column.at = getelementptr ptr, ptr %columns, i32 %k
  %column = load ptr, ptr %column.at
  %into = getelementptr double, ptr %column, i64 %e
  store double %given, ptr %into
  %second = add i32 %k, ${generators}
  %exponent.column.at = getelementptr ptr, ptr %columns, i32 %second
  %exponent.column = load ptr, ptr %exponent.column.at
  %exponent.into = getelementptr double, ptr %exponent.column, i64 %e
  %exponent.given = select i1 %flicker, double %exponent, double 0.0
  store double %exponent.given, ptr %exponent.into
  %k.next = add i32 %k, 1
  br label %store
stored:
  %flags.next = or i32 %flags, %ended
  %e.next = add i64 %e, 1
  br label %element
done:
  ret i32 %flags
}
)";

// What the model waits for, of a model that waits for something.
inline constexpr std::string_view kCoreWatch = R"(
define i32 @${symbol}watch(ptr %chunk) {
entry:
  %env = alloca [${envSize} x i8], align 8
  %fields = alloca [${fieldRoom} x double], align 8
  %x = alloca [${nodes} x double], align 8
  %state = alloca [${cells} x double], align 8
  %next = alloca [${cells} x double], align 8
  %out = alloca [${room} x double], align 8
  call void @llvm.memset.p0.i64(ptr align 8 %x, i8 0, i64 ${nodesBytes}, i1 false)
  %outputs.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 1
  %card.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 2
  %first.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 3
  %end.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 4
  %inputs = load ptr, ptr %chunk
  %columns = load ptr, ptr %outputs.at
  %card = load ptr, ptr %card.at
  %first = load i64, ptr %first.at
  %end = load i64, ptr %end.at
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %state, ptr align 8 @core.cells, i64 ${cellsBytes}, i1 false)
  %cache = getelementptr double, ptr %card, i32 ${cache}
  call void @core.prepare(ptr %env, ptr %fields, ptr %card, ptr null, ptr null, ptr null, i32 ${analysisDc})
  br label %element
element:
  %e = phi i64 [ %first, %entry ], [ %e.next, %stored ]
  %flags = phi i32 [ 0, %entry ], [ %flags.next, %stored ]
  %more = icmp ult i64 %e, %end
  br i1 %more, label %evaluate, label %done
evaluate:
  %m = call double @core.gather(ptr %inputs, i64 %e, ptr %x, ptr %state, i32 ${state}, ptr %fields)
  %part.time.at = getelementptr double, ptr %fields, i32 1
  %part.time = load double, ptr %part.time.at
  %part.T.at = getelementptr double, ptr %card, i32 ${temperature}
  %part.T = load double, ptr %part.T.at
  %part.conductance = getelementptr double, ptr %out, i32 ${nodes}
  %status = ${evaluateWatch}
  %ended = call i32 @core.flags(i32 %status)
  %flags.next = or i32 %flags, %ended
  br label %store
store:
  %w = phi i32 [ 0, %evaluate ], [ %w.next, %store ]
  %cell.at = getelementptr i32, ptr @core.watchCells, i32 %w
  %cell.number = load i32, ptr %cell.at
  %value.at = getelementptr double, ptr %next, i32 %cell.number
  %value = load double, ptr %value.at
  %column.at = getelementptr ptr, ptr %columns, i32 %w
  %column = load ptr, ptr %column.at
  %into = getelementptr double, ptr %column, i64 %e
  store double %value, ptr %into
  %w.next = add i32 %w, 1
  %w.more = icmp ult i32 %w.next, ${watchCount}
  br i1 %w.more, label %store, label %stored
stored:
  %e.next = add i64 %e, 1
  br label %element
done:
  ret i32 %flags
}
)";

// The knots of a generator's table, in the order of their frequencies.
inline constexpr std::string_view kCoreKnots = R"(
define i32 @${symbol}noise_knots(ptr %card, i32 %generator, ptr %pairs) {
entry:
  %env = alloca [${envSize} x i8], align 8
  %x = alloca [${nodes} x double], align 8
  %next = alloca [${cells} x double], align 8
  %out = alloca [${room} x double], align 8
  %cache = alloca [${cacheRoom} x double], align 8
  %first.at = getelementptr [2 x i32], ptr @core.tableOf, i32 %generator, i32 0
  %count.at = getelementptr [2 x i32], ptr @core.tableOf, i32 %generator, i32 1
  %first = load i32, ptr %first.at
  %count = load i32, ptr %count.at
  %none = icmp eq i32 %count, 0
  %asks = icmp eq ptr %pairs, null
  %alone = or i1 %none, %asks
  br i1 %alone, label %done, label %evaluate
evaluate:
  call void @llvm.memset.p0.i64(ptr align 8 %x, i8 0, i64 ${nodesBytes}, i1 false)
  call void @core.setup(ptr %card, ptr %cache)
  call void @core.prepare(ptr %env, ptr @core.fieldsAtRest, ptr %card, ptr null, ptr null, ptr null, i32 ${analysisDc})
  %part.time = fadd double 0.0, 0.0
  %part.T.at = getelementptr double, ptr %card, i32 ${temperature}
  %part.T = load double, ptr %part.T.at
  %part.conductance = getelementptr double, ptr %out, i32 ${nodes}
  %fields = getelementptr double, ptr @core.fieldsAtRest, i32 0
  %status = ${evaluateKnots}
  br label %knot
knot:
  %k = phi i32 [ 0, %evaluate ], [ %k.next, %placed ]
  %two = shl i32 %k, 1
  %f.cell = add i32 %first, %two
  %p.cell = add i32 %f.cell, 1
  %f.at = getelementptr double, ptr %next, i32 %f.cell
  %p.at = getelementptr double, ptr %next, i32 %p.cell
  %f = load double, ptr %f.at
  %p = load double, ptr %p.at
  br label %look
look:
  ; those with a higher frequency go one place on
  %j = phi i32 [ %k, %knot ], [ %j.before, %shift ]
  %at.start = icmp eq i32 %j, 0
  br i1 %at.start, label %placed, label %compare
compare:
  %j.before = sub i32 %j, 1
  %before.two = shl i32 %j.before, 1
  %before.f.at = getelementptr double, ptr %pairs, i32 %before.two
  %before.f = load double, ptr %before.f.at
  %higher = fcmp ogt double %before.f, %f
  br i1 %higher, label %shift, label %placed
shift:
  %before.p.at = getelementptr double, ptr %before.f.at, i32 1
  %before.p = load double, ptr %before.p.at
  %to.f = getelementptr double, ptr %before.f.at, i32 2
  %to.p = getelementptr double, ptr %before.f.at, i32 3
  store double %before.f, ptr %to.f
  store double %before.p, ptr %to.p
  br label %look
placed:
  %place.two = shl i32 %j, 1
  %into.f = getelementptr double, ptr %pairs, i32 %place.two
  %into.p = getelementptr double, ptr %into.f, i32 1
  store double %f, ptr %into.f
  store double %p, ptr %into.p
  %k.next = add i32 %k, 1
  %more = icmp ult i32 %k.next, %count
  br i1 %more, label %knot, label %done
done:
  ret i32 %count
}
)";

// --values: what the model names of itself at a point (its output variables), a text of its own.
inline constexpr std::string_view kCoreValues = R"(
; Only the device made of the same files has the symbol: another one does not link.
@${cardSymbol} = external constant i8

define i32 @${symbol}values(ptr %chunk) {
entry:
  %made = load volatile i8, ptr @${cardSymbol}
  %env = alloca [${envSize} x i8], align 8
  %fields = alloca [${fieldRoom} x double], align 8
  %x = alloca [${nodes} x double], align 8
  %state = alloca [${cells} x double], align 8
  %next = alloca [${cells} x double], align 8
  %out = alloca [${room} x double], align 8
  %cache = alloca [${cacheRoom} x double], align 8
  call void @llvm.memset.p0.i64(ptr align 8 %x, i8 0, i64 ${nodesBytes}, i1 false)
  %outputs.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 1
  %card.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 2
  %first.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 3
  %end.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 4
  %inputs = load ptr, ptr %chunk
  %columns = load ptr, ptr %outputs.at
  %card = load ptr, ptr %card.at
  %first = load i64, ptr %first.at
  %end = load i64, ptr %end.at
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %state, ptr align 8 @core.cells, i64 ${cellsBytes}, i1 false)
  call void @core.setup(ptr %card, ptr %cache)
  call void @core.prepare(ptr %env, ptr %fields, ptr %card, ptr null, ptr null, ptr null, i32 ${analysisDc})
  %any = icmp ne i32 ${valueCount}, 0
  br i1 %any, label %element, label %nothing
nothing:
  ret i32 0
element:
  %e = phi i64 [ %first, %entry ], [ %e.next, %stored ]
  %flags = phi i32 [ 0, %entry ], [ %flags.next, %stored ]
  %more = icmp ult i64 %e, %end
  br i1 %more, label %evaluate, label %done
evaluate:
  %m = call double @core.gather(ptr %inputs, i64 %e, ptr %x, ptr %state, i32 ${state}, ptr %fields)
  %part.time.at = getelementptr double, ptr %fields, i32 1
  %part.time = load double, ptr %part.time.at
  %part.T.at = getelementptr double, ptr %card, i32 ${temperature}
  %part.T = load double, ptr %part.T.at
  %part.conductance = getelementptr double, ptr %out, i32 ${nodes}
  %status = ${evaluateValues}
  %ended = call i32 @core.flags(i32 %status)
  %flags.next = or i32 %flags, %ended
  br label %store
store:
  %v = phi i32 [ 0, %evaluate ], [ %v.next, %store.one ]
  %v.more = icmp ult i32 %v, ${valueCount}
  br i1 %v.more, label %store.one, label %stored
store.one:
  %cell.at = getelementptr i32, ptr @core.valueCells, i32 %v
  %cell.number = load i32, ptr %cell.at
  %value.at = getelementptr double, ptr %next, i32 %cell.number
  %value = load double, ptr %value.at
  ; a current, a conductance, a charge or a capacitance is that of all devices side by side
  %adds.at = getelementptr i8, ptr @core.valueAdds, i32 %v
  %adds.byte = load i8, ptr %adds.at
  %adds = icmp ne i8 %adds.byte, 0
  %together = fmul double %m, %value
  %given = select i1 %adds, double %together, double %value
  %column.at = getelementptr ptr, ptr %columns, i32 %v
  %column = load ptr, ptr %column.at
  %into = getelementptr double, ptr %column, i64 %e
  store double %given, ptr %into
  %v.next = add i32 %v, 1
  br label %store
stored:
  %e.next = add i64 %e, 1
  br label %element
done:
  ret i32 %flags
}
)";

// --messages: the numbers in its texts at a point, one record a statement, as `accept` sees the point.
inline constexpr std::string_view kCoreSay = R"(
; Only the device made of the same files has the symbol: another one does not link.
@${cardSymbol} = external constant i8

; Behind the environment stand where the records go, for how many numbers there is room, how many there are, how many there were before
; this element, and its number. %message below 0: the evaluation begins again. (Not inline: LLVM takes minutes over 200 copies.)
define internal void @core.say(ptr %env, i32 %message, ptr %numbers, i32 %count) noinline {
entry:
  %at.at = getelementptr i8, ptr %env, i64 ${sayAt}
  %base.at = getelementptr i8, ptr %env, i64 ${sayBase}
  %again = icmp slt i32 %message, 0
  br i1 %again, label %restart, label %one
restart:
  %base = load i64, ptr %base.at
  store i64 %base, ptr %at.at
  ret void
one:
  %at = load i64, ptr %at.at
  %n = zext i32 %count to i64
  %size = add i64 %n, 2
  %end = add i64 %at, %size
  store i64 %end, ptr %at.at
  %room.at = getelementptr i8, ptr %env, i64 ${sayRoom}
  %room = load i64, ptr %room.at
  %fits = icmp ule i64 %end, %room
  br i1 %fits, label %write, label %done
write:
  %records.at = getelementptr i8, ptr %env, i64 ${sayRecords}
  %records = load ptr, ptr %records.at
  %to = getelementptr double, ptr %records, i64 %at
  %element.at = getelementptr i8, ptr %env, i64 ${sayElement}
  %element = load i64, ptr %element.at
  %e = uitofp i64 %element to double
  store double %e, ptr %to
  %to.which = getelementptr double, ptr %to, i64 1
  %which = uitofp i32 %message to double
  store double %which, ptr %to.which
  %to.numbers = getelementptr double, ptr %to, i64 2
  %bytes = mul i64 %n, 8
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %to.numbers, ptr align 8 %numbers, i64 %bytes, i1 false)
  br label %done
done:
  ret void
}

define i64 @${symbol}say(ptr %chunk, ptr %records, i64 %room) {
entry:
  %made = load volatile i8, ptr @${cardSymbol}
  %env = alloca [${sayEnv} x i8], align 8
  %fields = alloca [${fieldRoom} x double], align 8
  %x = alloca [${nodes} x double], align 8
  %state = alloca [${cells} x double], align 8
  %next = alloca [${cells} x double], align 8
  %out = alloca [${room} x double], align 8
  %cache = alloca [${cacheRoom} x double], align 8
  call void @llvm.memset.p0.i64(ptr align 8 %x, i8 0, i64 ${nodesBytes}, i1 false)
  %card.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 2
  %first.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 3
  %end.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 4
  %inputs = load ptr, ptr %chunk
  %card = load ptr, ptr %card.at
  %first = load i64, ptr %first.at
  %end = load i64, ptr %end.at
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %state, ptr align 8 @core.cells, i64 ${cellsBytes}, i1 false)
  call void @core.setup(ptr %card, ptr %cache)
  call void @core.prepare(ptr %env, ptr %fields, ptr %card, ptr null, ptr null, ptr null, i32 ${analysisDc})
  %records.at = getelementptr i8, ptr %env, i64 ${sayRecords}
  %room.at = getelementptr i8, ptr %env, i64 ${sayRoom}
  %said.at = getelementptr i8, ptr %env, i64 ${sayAt}
  %base.at = getelementptr i8, ptr %env, i64 ${sayBase}
  %element.at = getelementptr i8, ptr %env, i64 ${sayElement}
  store ptr %records, ptr %records.at
  store i64 %room, ptr %room.at
  store i64 0, ptr %said.at
  br label %element
element:
  %e = phi i64 [ %first, %entry ], [ %e.next, %evaluate ]
  %said = load i64, ptr %said.at
  %more = icmp ult i64 %e, %end
  br i1 %more, label %evaluate, label %done
evaluate:
  store i64 %said, ptr %base.at
  store i64 %e, ptr %element.at
  %m = call double @core.gather(ptr %inputs, i64 %e, ptr %x, ptr %state, i32 ${state}, ptr %fields)
  %part.time.at = getelementptr double, ptr %fields, i32 1
  %part.time = load double, ptr %part.time.at
  %part.T.at = getelementptr double, ptr %card, i32 ${temperature}
  %part.T = load double, ptr %part.T.at
  %part.conductance = getelementptr double, ptr %out, i32 ${nodes}
  %status = ${evaluateSay}
  %e.next = add i64 %e, 1
  br label %element
done:
  ret i64 %said
}
)";

}  // namespace vams::be
