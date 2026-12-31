// The entries of a kernel by shape (core_kernel.cpp) as LLVM IR: docs/core.md, "Kernels by shape". `${key}` stands for a value
// of the kernel. `core.*` are its tables, `kernel.*` the bodies that straight/emit.cpp makes.
#pragma once
#include <string_view>

namespace vams::be {

inline constexpr std::string_view kKernelIntrinsics[][2] = {
    {"llvm.ctlz.i64", "declare i64 @llvm.ctlz.i64(i64, i1)\n"},
    {"llvm.cttz.i64", "declare i64 @llvm.cttz.i64(i64, i1)\n"},
    {"llvm.trap", "declare void @llvm.trap()\n"},
};

inline constexpr std::string_view kKernelEntries = R"(
@${made} = external constant i8
declare void @${model}initialize(ptr)
declare zeroext i8 @${model}set(ptr, ptr, i64, double)
declare zeroext i8 @${model}set_simparam(ptr, ptr, i64, double)
declare zeroext i8 @${model}finish(ptr)
declare void @${model}dc_pattern(ptr, ptr)
declare i32 @${model}seed(ptr)
declare i32 @${model}limit(ptr)
declare i32 @${model}noise(ptr)

; ---- the card ----------------------------------------------------------------------------------
; Only the model it was made of has the symbol: another one does not link.
define zeroext i1 @${symbol}admit(ptr %card, ptr %table) {
entry:
  %out = alloca [${outputs} x double], align 8
  %columns = alloca [${outputs} x ptr], align 8
  %made = load volatile i8, ptr @${made}
  %is = call i1 @kernel.admit(ptr %card, ptr %table)
  br i1 %is, label %next, label %no
next:
  %k = phi i32 [ 0, %entry ], [ %k.next, %column ]
  %more = icmp ult i32 %k, ${outputs}
  br i1 %more, label %column, label %probe
column:
  %out.at = getelementptr double, ptr %out, i32 %k
  %column.at = getelementptr ptr, ptr %columns, i32 %k
  store ptr %out.at, ptr %column.at
  %k.next = add i32 %k, 1
  br label %next
probe:
  ; numbers that make no sense (a junction of no depth) can pass every condition and leave the bodies no number at any point
  %ignored = call i1 @kernel.transient.1(ptr %table, ptr @core.probe, ptr %columns, i64 0) noinline
  br label %ask
ask:
  %o = phi i32 [ 0, %probe ], [ %o.next, %ask.one ]
  %sum = phi double [ 0.0, %probe ], [ %sum.next, %ask.one ]
  %o.more = icmp ult i32 %o, ${outputs}
  br i1 %o.more, label %ask.one, label %asked
ask.one:
  %made.at = getelementptr double, ptr %out, i32 %o
  %number = load double, ptr %made.at
  %none = fmul double %number, 0.0  ; or no number where it is infinite or none
  %sum.next = fadd double %sum, %none
  %o.next = add i32 %o, 1
  br label %ask
asked:
  %good = fcmp ord double %sum, 0.0
  ret i1 %good
no:
  ret i1 false
}

; The first card of the shape, finished.
define zeroext i8 @${symbol}example(ptr %card) {
entry:
  call void @${model}initialize(ptr %card)
  br label %next
next:
  %k = phi i32 [ 0, %entry ], [ %k.next, %said ]
  %more = icmp ult i32 %k, ${settings}
  br i1 %more, label %one, label %all
one:
  %at = getelementptr %core.setting, ptr @core.settings, i32 %k
  %name = load ptr, ptr %at
  %length.at = getelementptr %core.setting, ptr %at, i32 0, i32 1
  %length = load i64, ptr %length.at
  %value.at = getelementptr %core.setting, ptr %at, i32 0, i32 2
  %value = load double, ptr %value.at
  %simulator.at = getelementptr %core.setting, ptr %at, i32 0, i32 3
  %simulator = load i8, ptr %simulator.at
  %is.simulator = icmp ne i8 %simulator, 0
  br i1 %is.simulator, label %its, label %own
its:
  %ignored = call zeroext i8 @${model}set_simparam(ptr %card, ptr %name, i64 %length, double %value)
  br label %said
own:
  %status = call zeroext i8 @${model}set(ptr %card, ptr %name, i64 %length, double %value)
  br label %said
said:
  %k.next = add i32 %k, 1
  br label %next
all:
  %finished = call zeroext i8 @${model}finish(ptr %card)
  ret i8 %finished
}

; The model's pattern over the kernel's unknowns: the row of a merged one is its members' together, without what the
; shape makes zero.
define void @${symbol}dc_pattern(ptr %card, ptr %rows) {
entry:
  %full = alloca [${all} x i64], align 8
  call void @${model}dc_pattern(ptr %card, ptr %full)
  br label %clear
clear:
  %c = phi i32 [ 0, %entry ], [ %c.next, %clear.one ]
  %c.more = icmp ult i32 %c, ${unknowns}
  br i1 %c.more, label %clear.one, label %row
clear.one:
  %c.at = getelementptr i64, ptr %rows, i32 %c
  store i64 0, ptr %c.at
  %c.next = add i32 %c, 1
  br label %clear
row:
  %r = phi i32 [ 0, %clear ], [ %r.next, %row.done ]
  %r.more = icmp ult i32 %r, ${all}
  br i1 %r.more, label %row.one, label %done
row.one:
  %r.place.at = getelementptr i8, ptr @core.place, i32 %r
  %r.place = load i8, ptr %r.place.at
  %r.ground = icmp eq i8 %r.place, -1
  %mask.at = getelementptr i64, ptr %full, i32 %r
  %mask = load i64, ptr %mask.at
  br i1 %r.ground, label %row.done, label %column
column:
  %u = phi i32 [ 0, %row.one ], [ %u.next, %column.one ]
  %sum = phi i64 [ 0, %row.one ], [ %sum.next, %column.one ]
  %u.more = icmp ult i32 %u, ${all}
  br i1 %u.more, label %column.one, label %row.store
column.one:
  %u.place.at = getelementptr i8, ptr @core.place, i32 %u
  %u.place = load i8, ptr %u.place.at
  %u.ground = icmp eq i8 %u.place, -1
  %u.wide = zext i32 %u to i64
  %shifted = lshr i64 %mask, %u.wide
  %bit = and i64 %shifted, 1
  %place.wide = zext i8 %u.place to i64
  %place.safe = and i64 %place.wide, 63
  %there = shl i64 %bit, %place.safe
  %added = select i1 %u.ground, i64 0, i64 %there
  %sum.next = or i64 %sum, %added
  %u.next = add i32 %u, 1
  br label %column
row.store:
  %own.at = getelementptr i64, ptr @core.conducts, i8 %r.place
  %own = load i64, ptr %own.at
  %kept = and i64 %sum, %own
  %into = getelementptr i64, ptr %rows, i8 %r.place
  %already = load i64, ptr %into
  %together = or i64 %already, %kept
  store i64 %together, ptr %into
  br label %row.done
row.done:
  %r.next = add i32 %r, 1
  br label %row
done:
  ret void
}

; ---- evaluations -------------------------------------------------------------------------------
; A body over the chunk's elements, `width` at a time; what is left over at the least width that holds it, beside copies of
; the last element. With `mixed` the table has a card a lane, four of them. Whether a body limited an element.
define internal i1 @core.run(ptr %chunk, ptr %bodies, ptr %of.four, i32 %inputs, i32 %outputs, ptr %held, ptr %made, ptr %in, ptr %out) alwaysinline {
entry:
  %outputs.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 1
  %card.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 2
  %first.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 3
  %end.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 4
  %width.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 5
  %mixed.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 8
  %input = load ptr, ptr %chunk
  %output = load ptr, ptr %outputs.at
  %card = load ptr, ptr %card.at
  %first = load i64, ptr %first.at
  %end = load i64, ptr %end.at
  %width.short = load i32, ptr %width.at
  %width = zext i32 %width.short to i64
  %width.log = call i64 @llvm.cttz.i64(i64 %width, i1 false)
  %mixed = load ptr, ptr %mixed.at
  %is.mixed = icmp ne ptr %mixed, null
  %own = getelementptr double, ptr %card, i64 ${tableAt}
  %table = select i1 %is.mixed, ptr %mixed, ptr %own
  br label %next
next:
  %at = phi i64 [ %first, %entry ], [ %at.whole, %whole ], [ %at.rest, %rest ]
  %bad = phi i1 [ false, %entry ], [ %bad.whole, %whole ], [ %bad.rest, %rest ]
  %more = icmp ult i64 %at, %end
  br i1 %more, label %choose, label %done
choose:
  %left = sub i64 %end, %at
  %fills = icmp uge i64 %left, %width
  %less = sub i64 %left, 1
  %zeros = call i64 @llvm.ctlz.i64(i64 %less, i1 false)
  %least = sub i64 64, %zeros
  %log.own = select i1 %fills, i64 %width.log, i64 %least
  %log = select i1 %is.mixed, i64 2, i64 %log.own
  %w = shl i64 1, %log
  %body.at = getelementptr ptr, ptr %bodies, i64 %log
  %body.own = load ptr, ptr %body.at
  %body = select i1 %is.mixed, ptr %of.four, ptr %body.own
  %fits = icmp uge i64 %left, %w
  br i1 %fits, label %whole, label %pad
whole:
  %b.whole = call i1 %body(ptr %table, ptr %input, ptr %output, i64 %at)
  %bad.whole = or i1 %bad, %b.whole
  %at.whole = add i64 %at, %w
  br label %next
pad:
  %c = phi i32 [ 0, %choose ], [ %c.next, %pad.done ]
  %c.more = icmp ult i32 %c, %inputs
  br i1 %c.more, label %pad.column, label %evaluate
pad.column:
  %from.at = getelementptr ptr, ptr %input, i32 %c
  %from = load ptr, ptr %from.at
  %from.first = getelementptr double, ptr %from, i64 %at
  %copy = getelementptr [8 x double], ptr %held, i32 %c
  %in.at = getelementptr ptr, ptr %in, i32 %c
  store ptr %copy, ptr %in.at
  br label %pad.one
pad.one:
  %k = phi i64 [ 0, %pad.column ], [ %k.next, %pad.one ]
  %inside = icmp ult i64 %k, %left
  %k.used = select i1 %inside, i64 %k, i64 %less
  %value.at = getelementptr double, ptr %from.first, i64 %k.used
  %value = load double, ptr %value.at
  %copy.at = getelementptr double, ptr %copy, i64 %k
  store double %value, ptr %copy.at
  %k.next = add i64 %k, 1
  %k.more = icmp ult i64 %k.next, %w
  br i1 %k.more, label %pad.one, label %pad.done
pad.done:
  %c.next = add i32 %c, 1
  br label %pad
evaluate:
  %o = phi i32 [ 0, %pad ], [ %o.next, %evaluate.one ]
  %o.more = icmp ult i32 %o, %outputs
  br i1 %o.more, label %evaluate.one, label %run
evaluate.one:
  %made.column = getelementptr [8 x double], ptr %made, i32 %o
  %out.at = getelementptr ptr, ptr %out, i32 %o
  store ptr %made.column, ptr %out.at
  %o.next = add i32 %o, 1
  br label %evaluate
run:
  %b.rest = call i1 %body(ptr %table, ptr %in, ptr %out, i64 0)
  %bad.rest = or i1 %bad, %b.rest
  br label %give
give:
  %g = phi i32 [ 0, %run ], [ %g.next, %give.done ]
  %g.more = icmp ult i32 %g, %outputs
  br i1 %g.more, label %give.column, label %rest
give.column:
  %given.column = getelementptr [8 x double], ptr %made, i32 %g
  %into.at = getelementptr ptr, ptr %output, i32 %g
  %into = load ptr, ptr %into.at
  %into.first = getelementptr double, ptr %into, i64 %at
  br label %give.one
give.one:
  %j = phi i64 [ 0, %give.column ], [ %j.next, %give.one ]
  %given.at = getelementptr double, ptr %given.column, i64 %j
  %given = load double, ptr %given.at
  %given.into = getelementptr double, ptr %into.first, i64 %j
  store double %given, ptr %given.into
  %j.next = add i64 %j, 1
  %j.more = icmp ult i64 %j.next, %left
  br i1 %j.more, label %give.one, label %give.done
give.done:
  %g.next = add i32 %g, 1
  br label %give
rest:
  %at.rest = add i64 %at, %left
  br label %next
done:
  ret i1 %bad
}

; The currents carried from the point evaluated at to `iterate`, `width` elements at a time, the last ones alone.
define internal void @core.carry(ptr %chunk) alwaysinline {
entry:
  %outputs.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 1
  %first.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 3
  %end.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 4
  %width.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 5
  %iterate.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 6
  %input = load ptr, ptr %chunk
  %output = load ptr, ptr %outputs.at
  %first = load i64, ptr %first.at
  %end = load i64, ptr %end.at
  %width.short = load i32, ptr %width.at
  %width = zext i32 %width.short to i64
  %width.log = call i64 @llvm.cttz.i64(i64 %width, i1 false)
  %iterate = load ptr, ptr %iterate.at
  %asked = icmp ne ptr %iterate, null
  br i1 %asked, label %next, label %done
next:
  %at = phi i64 [ %first, %entry ], [ %at.next, %one ]
  %more = icmp ult i64 %at, %end
  br i1 %more, label %one, label %done
one:
  %left = sub i64 %end, %at
  %fills = icmp uge i64 %left, %width
  %log = select i1 %fills, i64 %width.log, i64 0
  %w = shl i64 1, %log
  %body.at = getelementptr ptr, ptr @core.carries, i64 %log
  %body = load ptr, ptr %body.at
  %ignored = call i1 %body(ptr %iterate, ptr %input, ptr %output, i64 %at)
  %at.next = add i64 %at, %w
  br label %next
done:
  ret void
}

define internal i32 @core.evaluate(ptr %chunk, ptr %bodies, ptr %of.four, i32 %outputs) alwaysinline {
  %held = alloca [${inputs} x [8 x double]], align 64
  %made = alloca [${outputs} x [8 x double]], align 64
  %in = alloca [${inputs} x ptr], align 8
  %out = alloca [${outputs} x ptr], align 8
  %bad = call i1 @core.run(ptr %chunk, ptr %bodies, ptr %of.four, i32 ${inputs}, i32 %outputs, ptr %held, ptr %made, ptr %in, ptr %out)
  call void @core.carry(ptr %chunk)
  %flags = zext i1 %bad to i32
  ret i32 %flags
}
define i32 @${symbol}linearize(ptr %chunk) {
  %flags = call i32 @core.evaluate(ptr %chunk, ptr @core.transient, ptr @kernel.transient.mixed, i32 ${outputs})
  ret i32 %flags
}
define i32 @${symbol}linearize_static(ptr %chunk) {
  %flags = call i32 @core.evaluate(ptr %chunk, ptr @core.static, ptr @kernel.static.mixed, i32 ${static})
  ret i32 %flags
}
define i32 @${symbol}accept(ptr %chunk) {
entry:
  %held = alloca [${inputs} x [8 x double]], align 64
  %made = alloca [${stateRoom} x [8 x double]], align 64
  %in = alloca [${inputs} x ptr], align 8
  %out = alloca [${stateRoom} x ptr], align 8
  %none = icmp eq i32 ${states}, 0
  br i1 %none, label %done, label %run
run:
  %bad = call i1 @core.run(ptr %chunk, ptr @core.accept, ptr @kernel.accept.mixed, i32 ${inputs}, i32 ${states}, ptr %held, ptr %made, ptr %in, ptr %out)
  br label %done
done:
  ret i32 0
}

; ---- a window of steps ---------------------------------------------------------------------------
; Instance %element / lanes at step %element % lanes (vams_core_window_args).
define void @${symbol}window(ptr %args, i64 %element) {
  ${window}
}

; ---- what the model itself does, at the merged unknowns' potentials ------------------------------
; Element `e` of the columns from `from` on, a value for each unknown of the model: 0 at ground.
define internal void @core.spread(ptr %columns, i32 %from, i64 %e, ptr %x) alwaysinline {
entry:
  br label %next
next:
  %u = phi i32 [ 0, %entry ], [ %u.next, %kept ]
  %more = icmp ult i32 %u, ${all}
  br i1 %more, label %one, label %done
one:
  %place.at = getelementptr i8, ptr @core.place, i32 %u
  %place = load i8, ptr %place.at
  %ground = icmp eq i8 %place, -1
  br i1 %ground, label %kept, label %read
read:
  %place.wide = zext i8 %place to i32
  %column = add i32 %from, %place.wide
  %column.at = getelementptr ptr, ptr %columns, i32 %column
  %values = load ptr, ptr %column.at
  %value.at = getelementptr double, ptr %values, i64 %e
  %value = load double, ptr %value.at
  br label %kept
kept:
  %v = phi double [ 0.0, %one ], [ %value, %read ]
  %into = getelementptr double, ptr %x, i32 %u
  store double %v, ptr %into
  %u.next = add i32 %u, 1
  br label %next
done:
  ret void
}
; Columns of one element each: `count` pointers into `values`.
define internal void @core.columns(ptr %columns, ptr %values, i32 %count) alwaysinline {
entry:
  br label %next
next:
  %k = phi i32 [ 0, %entry ], [ %k.next, %one ]
  %more = icmp ult i32 %k, %count
  br i1 %more, label %one, label %done
one:
  %value = getelementptr double, ptr %values, i32 %k
  %at = getelementptr ptr, ptr %columns, i32 %k
  store ptr %value, ptr %at
  %k.next = add i32 %k, 1
  br label %next
done:
  ret void
}

define i32 @${symbol}noise(ptr %chunk) {
entry:
  %x = alloca [${modelInputs} x double], align 8
  %d = alloca [${densityRoom} x double], align 8
  %in = alloca [${modelInputs} x ptr], align 8
  %out = alloca [${densityRoom} x ptr], align 8
  %one = alloca %core.chunk, align 8
  %outputs.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 1
  %card.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 2
  %first.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 3
  %end.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 4
  %input = load ptr, ptr %chunk
  %output = load ptr, ptr %outputs.at
  %card = load ptr, ptr %card.at
  %first = load i64, ptr %first.at
  %end = load i64, ptr %end.at
  call void @core.columns(ptr %in, ptr %x, i32 ${modelInputs})
  call void @core.columns(ptr %out, ptr %d, i32 ${densities})
  store %core.chunk { ptr null, ptr null, ptr null, i64 0, i64 1, i32 1, ptr null, ptr null, ptr null }, ptr %one
  store ptr %in, ptr %one
  %one.out = getelementptr %core.chunk, ptr %one, i32 0, i32 1
  store ptr %out, ptr %one.out
  %one.card = getelementptr %core.chunk, ptr %one, i32 0, i32 2
  store ptr %card, ptr %one.card
  br label %element
element:
  %e = phi i64 [ %first, %entry ], [ %e.next, %given ]
  %flags = phi i32 [ 0, %entry ], [ %flags.next, %given ]
  %more = icmp ult i64 %e, %end
  br i1 %more, label %point, label %done
point:
  call void @core.spread(ptr %input, i32 0, i64 %e, ptr %x)
  br label %state
state:
  ; the fields, then every state of the model: one the kernel does not keep, at its first value
  %s = phi i32 [ 0, %point ], [ %s.next, %state.kept ]
  %s.more = icmp ult i32 %s, ${modelRest}
  br i1 %s.more, label %state.one, label %run
state.one:
  %from.at = getelementptr i32, ptr @core.restFrom, i32 %s
  %from = load i32, ptr %from.at
  %default.at = getelementptr double, ptr @core.rest, i32 %s
  %default = load double, ptr %default.at
  %is.default = icmp slt i32 %from, 0
  br i1 %is.default, label %state.kept, label %state.read
state.read:
  %column.at = getelementptr ptr, ptr %input, i32 %from
  %column = load ptr, ptr %column.at
  %value.at = getelementptr double, ptr %column, i64 %e
  %value = load double, ptr %value.at
  br label %state.kept
state.kept:
  %v = phi double [ %default, %state.one ], [ %value, %state.read ]
  %place = add i32 %s, ${all}
  %into = getelementptr double, ptr %x, i32 %place
  store double %v, ptr %into
  %s.next = add i32 %s, 1
  br label %state
run:
  %said = call i32 @${model}noise(ptr %one)
  %flags.next = or i32 %flags, %said
  br label %give
give:
  %g = phi i32 [ 0, %run ], [ %g.next, %give.one ]
  %g.more = icmp ult i32 %g, ${densities}
  br i1 %g.more, label %give.one, label %given
give.one:
  %d.at = getelementptr double, ptr %d, i32 %g
  %density = load double, ptr %d.at
  %out.column.at = getelementptr ptr, ptr %output, i32 %g
  %out.column = load ptr, ptr %out.column.at
  %out.at = getelementptr double, ptr %out.column, i64 %e
  store double %density, ptr %out.at
  %g.next = add i32 %g, 1
  br label %give
given:
  %e.next = add i64 %e, 1
  br label %element
done:
  ret i32 %flags
}

define i32 @${symbol}seed(ptr %chunk) {
entry:
  %x = alloca [${all} x double], align 8
  %out = alloca [${all} x ptr], align 8
  %one = alloca %core.chunk, align 8
  %outputs.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 1
  %card.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 2
  %first.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 3
  %end.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 4
  %input = load ptr, ptr %chunk
  %output = load ptr, ptr %outputs.at
  %card = load ptr, ptr %card.at
  %first = load i64, ptr %first.at
  %end = load i64, ptr %end.at
  %none = icmp eq i64 ${modelSeeds}, 0
  %empty = icmp uge i64 %first, %end
  %nothing = or i1 %none, %empty
  br i1 %nothing, label %done, label %run
run:
  call void @core.columns(ptr %out, ptr %x, i32 ${all})
  store %core.chunk { ptr null, ptr null, ptr null, i64 0, i64 1, i32 1, ptr null, ptr null, ptr null }, ptr %one
  store ptr %input, ptr %one
  %one.out = getelementptr %core.chunk, ptr %one, i32 0, i32 1
  store ptr %out, ptr %one.out
  %one.card = getelementptr %core.chunk, ptr %one, i32 0, i32 2
  store ptr %card, ptr %one.card
  %said = call i32 @${model}seed(ptr %one)
  br label %unknown
unknown:
  %u = phi i32 [ 0, %run ], [ %u.next, %unknown.done ]
  %more = icmp ult i32 %u, ${all}
  br i1 %more, label %unknown.one, label %done
unknown.one:
  %u.wide = zext i32 %u to i64
  %shifted = lshr i64 ${modelSeeds}, %u.wide
  %bit = and i64 %shifted, 1
  %seeded = icmp ne i64 %bit, 0
  %place.at = getelementptr i8, ptr @core.place, i32 %u
  %place = load i8, ptr %place.at
  %free = icmp ne i8 %place, -1
  %writes = and i1 %seeded, %free
  br i1 %writes, label %fill, label %unknown.done
fill:
  %value.at = getelementptr double, ptr %x, i32 %u
  %value = load double, ptr %value.at
  %place.wide = zext i8 %place to i32
  %column.at = getelementptr ptr, ptr %output, i32 %place.wide
  %column = load ptr, ptr %column.at
  br label %fill.one
fill.one:
  %e = phi i64 [ %first, %fill ], [ %e.next, %fill.one ]
  %into = getelementptr double, ptr %column, i64 %e
  store double %value, ptr %into
  %e.next = add i64 %e, 1
  %e.more = icmp ult i64 %e.next, %end
  br i1 %e.more, label %fill.one, label %unknown.done
unknown.done:
  %u.next = add i32 %u, 1
  br label %unknown
done:
  ret i32 0
}
)";

// Of a kernel with the clamps of $limit in it.
inline constexpr std::string_view kKernelLimits = R"(
define i32 @${symbol}limit(ptr %chunk) {
  %held = alloca [${ownLimitInputs} x [8 x double]], align 64
  %made = alloca [${unknowns} x [8 x double]], align 64
  %in = alloca [${ownLimitInputs} x ptr], align 8
  %out = alloca [${unknowns} x ptr], align 8
  %moved = call i1 @core.run(ptr %chunk, ptr @core.limit, ptr @kernel.limit.mixed, i32 ${ownLimitInputs}, i32 ${unknowns}, ptr %held, ptr %made, ptr %in, ptr %out)
  %flags = select i1 %moved, i32 4, i32 0
  ret i32 %flags
}
)";

// Of a model with $limit whose clamps are not in the kernel: the model limits an element at a time.
inline constexpr std::string_view kKernelModelLimits = R"(
define i32 @${symbol}limit(ptr %chunk) {
entry:
  %x = alloca [${limitInputs} x double], align 8
  %moved = alloca [${all} x double], align 8
  %in = alloca [${limitInputs} x ptr], align 8
  %out = alloca [${all} x ptr], align 8
  %one = alloca %core.chunk, align 8
  %old = getelementptr double, ptr %x, i32 ${all}
  %fields = getelementptr double, ptr %old, i32 ${all}
  %outputs.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 1
  %card.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 2
  %first.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 3
  %end.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 4
  %input = load ptr, ptr %chunk
  %output = load ptr, ptr %outputs.at
  %card = load ptr, ptr %card.at
  %first = load i64, ptr %first.at
  %end = load i64, ptr %end.at
  call void @core.columns(ptr %in, ptr %x, i32 ${limitInputs})
  call void @core.columns(ptr %out, ptr %moved, i32 ${all})
  store %core.chunk { ptr null, ptr null, ptr null, i64 0, i64 1, i32 1, ptr null, ptr null, ptr null }, ptr %one
  store ptr %in, ptr %one
  %one.out = getelementptr %core.chunk, ptr %one, i32 0, i32 1
  store ptr %out, ptr %one.out
  %one.card = getelementptr %core.chunk, ptr %one, i32 0, i32 2
  store ptr %card, ptr %one.card
  br label %element
element:
  %e = phi i64 [ %first, %entry ], [ %e.next, %given ]
  %flags = phi i32 [ 0, %entry ], [ %flags.next, %given ]
  %more = icmp ult i64 %e, %end
  br i1 %more, label %point, label %done
point:
  call void @core.spread(ptr %input, i32 0, i64 %e, ptr %x)
  call void @core.spread(ptr %input, i32 ${unknowns}, i64 %e, ptr %old)
  br label %field
field:
  %f = phi i32 [ 0, %point ], [ %f.next, %field.one ]
  %f.more = icmp ult i32 %f, ${fields}
  br i1 %f.more, label %field.one, label %run
field.one:
  %f.column = add i32 %f, ${twice}
  %f.column.at = getelementptr ptr, ptr %input, i32 %f.column
  %f.values = load ptr, ptr %f.column.at
  %f.at = getelementptr double, ptr %f.values, i64 %e
  %f.value = load double, ptr %f.at
  %f.into = getelementptr double, ptr %fields, i32 %f
  store double %f.value, ptr %f.into
  %f.next = add i32 %f, 1
  br label %field
run:
  %said = call i32 @${model}limit(ptr %one)
  %flags.next = or i32 %flags, %said
  br label %same
same:
  %s = phi i32 [ 0, %run ], [ %s.next, %same.one ]
  %s.more = icmp ult i32 %s, ${unknowns}
  br i1 %s.more, label %same.one, label %unknown
same.one:
  %s.from.at = getelementptr ptr, ptr %input, i32 %s
  %s.from = load ptr, ptr %s.from.at
  %s.value.at = getelementptr double, ptr %s.from, i64 %e
  %s.value = load double, ptr %s.value.at
  %s.to.at = getelementptr ptr, ptr %output, i32 %s
  %s.to = load ptr, ptr %s.to.at
  %s.into = getelementptr double, ptr %s.to, i64 %e
  store double %s.value, ptr %s.into
  %s.next = add i32 %s, 1
  br label %same
unknown:
  ; of merged unknowns it moves one: the node behind the drain, not the drain
  %u = phi i32 [ 0, %same ], [ %u.next, %unknown.done ]
  %u.more = icmp ult i32 %u, ${all}
  br i1 %u.more, label %unknown.one, label %given
unknown.one:
  %place.at = getelementptr i8, ptr @core.place, i32 %u
  %place = load i8, ptr %place.at
  %free = icmp ne i8 %place, -1
  %x.at = getelementptr double, ptr %x, i32 %u
  %x.value = load double, ptr %x.at
  %moved.at = getelementptr double, ptr %moved, i32 %u
  %moved.value = load double, ptr %moved.at
  %differs = fcmp une double %x.value, %moved.value
  %writes = and i1 %free, %differs
  br i1 %writes, label %write, label %unknown.done
write:
  %place.wide = zext i8 %place to i32
  %to.at = getelementptr ptr, ptr %output, i32 %place.wide
  %to = load ptr, ptr %to.at
  %into = getelementptr double, ptr %to, i64 %e
  store double %moved.value, ptr %into
  br label %unknown.done
unknown.done:
  %u.next = add i32 %u, 1
  br label %unknown
given:
  %e.next = add i64 %e, 1
  br label %element
done:
  ret i32 %flags
}
)";

}  // namespace vams::be
