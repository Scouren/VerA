// The entries `linearize` and `linearize_static` of --emit=core over four elements at a time (core.cpp), beside core_entries.h, which has them for
// one. An array of a point has four elements side by side: value k of element j at [4 k + j]. The bits are those of one element alone.
#pragma once
#include <string_view>

namespace vams::be {

inline constexpr std::string_view kCoreFour = R"(
; ---- four elements at once ----------------------------------------------------------------------
; Which outputs of a chunk store the column that they share, and which add to it, once for all its elements: two lists, each of where an output
; stands in %row and of its column. Returns how many store.
define internal i32 @core.places(ptr %places, ptr %columns, ptr %row, ptr %new, ptr %new.columns, ptr %more, ptr %more.columns, i32 %count) {
entry:
  br label %next
next:
  %o = phi i32 [ 0, %entry ], [ %o.next, %next ]
  %n = phi i32 [ 0, %entry ], [ %n.next, %next ]
  %place.at = getelementptr i16, ptr %places, i32 %o
  %place.short = load i16, ptr %place.at
  %place = zext i16 %place.short to i32
  %column.at = getelementptr ptr, ptr %columns, i32 %place
  %column = load ptr, ptr %column.at
  %from = getelementptr <4 x double>, ptr %row, i32 %o
  %k = sub i32 %o, %n
  %new.at = getelementptr ptr, ptr %new, i32 %n
  store ptr %from, ptr %new.at
  %new.column = getelementptr ptr, ptr %new.columns, i32 %n
  store ptr %column, ptr %new.column
  %more.at = getelementptr ptr, ptr %more, i32 %k
  store ptr %from, ptr %more.at
  %more.column = getelementptr ptr, ptr %more.columns, i32 %k
  store ptr %column, ptr %more.column
  %is.first = icmp eq i32 %place, %n
  %step = zext i1 %is.first to i32
  %n.next = add i32 %n, %step
  %o.next = add i32 %o, 1
  %going = icmp ult i32 %o.next, %count
  br i1 %going, label %next, label %done
done:
  ret i32 %n.next
}

; core.store and core.store.row for four.
define internal void @core.four.store(ptr %out, ptr %columns, i64 %to, <4 x double> %m, ptr %iterate, i64 %e, ptr %x, i1 %static) alwaysinline {
entry:
  %stays = icmp eq ptr %iterate, null
  br i1 %stays, label %here, label %there
${fourStoreSteps}
}
define internal void @core.four.store.row(ptr %out, ptr %row, <4 x double> %m, ptr %iterate, i64 %e, ptr %x, i1 %static) alwaysinline {
entry:
  %stays = icmp eq ptr %iterate, null
  br i1 %stays, label %here, label %there
${fourRowSteps}
}

; The rows of four elements into the columns that outputs share, by the lists of core.places.
define internal void @core.four.shared(i32 %count, i32 %news, ptr %new, ptr %new.columns, ptr %more, ptr %more.columns, i64 %e) alwaysinline {
entry:
  %mores = sub i32 %count, %news
  br label %store
store:
  %a = phi i32 [ 0, %entry ], [ %a.next, %store ]
  %a.at = getelementptr ptr, ptr %new, i32 %a
  %a.row = load ptr, ptr %a.at
  %a.value = load <4 x double>, ptr %a.row, align 32
  %a.column.at = getelementptr ptr, ptr %new.columns, i32 %a
  %a.column = load ptr, ptr %a.column.at
  %a.into = getelementptr double, ptr %a.column, i64 %e
  store <4 x double> %a.value, ptr %a.into, align 8
  %a.next = add i32 %a, 1
  %a.more = icmp ult i32 %a.next, %news
  br i1 %a.more, label %store, label %stored
stored:
  %any = icmp ne i32 %mores, 0
  br i1 %any, label %add, label %done
add:
  %b = phi i32 [ 0, %stored ], [ %b.next, %add ]
  %b.at = getelementptr ptr, ptr %more, i32 %b
  %b.row = load ptr, ptr %b.at
  %b.value = load <4 x double>, ptr %b.row, align 32
  %b.column.at = getelementptr ptr, ptr %more.columns, i32 %b
  %b.column = load ptr, ptr %b.column.at
  %b.into = getelementptr double, ptr %b.column, i64 %e
  %already = load <4 x double>, ptr %b.into, align 8
  %together = fadd <4 x double> %already, %b.value
  store <4 x double> %together, ptr %b.into, align 8
  %b.next = add i32 %b, 1
  %b.more = icmp ult i32 %b.next, %mores
  br i1 %b.more, label %add, label %done
done:
  ret void
}

; Elements first up to end, a multiple of four of them, at least one.
define internal i32 @core.four(ptr %chunk, i64 %first, i64 %end, i32 %count, i1 %static) alwaysinline {
entry:
  %fields = alloca [${fieldRoom} x <4 x double>], align 32
  %x = alloca [${nodes} x <4 x double>], align 32
  %state = alloca [${cells} x <4 x double>], align 32
  %next = alloca [${cells} x <4 x double>], align 32
  %out = alloca [${room} x <4 x double>], align 32
  %statuses = alloca <4 x double>, align 32
  %row = alloca [${outputs} x <4 x double>], align 32
  %new = alloca [${outputs} x ptr], align 8
  %new.columns = alloca [${outputs} x ptr], align 8
  %more = alloca [${outputs} x ptr], align 8
  %more.columns = alloca [${outputs} x ptr], align 8
  call void @llvm.memset.p0.i64(ptr align 32 %x, i8 0, i64 ${fourNodesBytes}, i1 false)
  %outputs.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 1
  %card.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 2
  %iterate.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 6
  %places.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 7
  %inputs = load ptr, ptr %chunk
  %columns = load ptr, ptr %outputs.at
  %card = load ptr, ptr %card.at
  %iterate = load ptr, ptr %iterate.at
  %places = load ptr, ptr %places.at
  %own.columns = icmp eq ptr %places, null
  %cache = getelementptr double, ptr %card, i32 ${cache}
  %T.at = getelementptr double, ptr %card, i32 ${temperature}
  %T = load double, ptr %T.at
  %charge = getelementptr <4 x double>, ptr %out, i32 ${nodes}
  %conductance = getelementptr <4 x double>, ptr %charge, i32 ${nodes}
  %capacitance = getelementptr <4 x double>, ptr %conductance, i32 ${entries}
  br label %cells
cells:
  %c = phi i32 [ 0, %entry ], [ %c.next, %cells ]
  %c.at = getelementptr double, ptr @core.cells, i32 %c
  %c.value = load double, ptr %c.at
  %c.one = insertelement <4 x double> poison, double %c.value, i32 0
  %c.four = shufflevector <4 x double> %c.one, <4 x double> poison, <4 x i32> zeroinitializer
  %c.into = getelementptr <4 x double>, ptr %state, i32 %c
  store <4 x double> %c.four, ptr %c.into, align 32
  %c.next = add i32 %c, 1
  %c.more = icmp ult i32 %c.next, ${cells}
  br i1 %c.more, label %cells, label %columns.of
columns.of:
  br i1 %own.columns, label %element, label %lists
lists:
  %news.of = call i32 @core.places(ptr %places, ptr %columns, ptr %row, ptr %new, ptr %new.columns, ptr %more, ptr %more.columns, i32 %count)
  br label %element
element:
  %news = phi i32 [ 0, %columns.of ], [ %news.of, %lists ], [ %news, %stored ]
  %e = phi i64 [ %first, %columns.of ], [ %first, %lists ], [ %e.next, %stored ]
  %flags = phi i32 [ 0, %columns.of ], [ 0, %lists ], [ %flags.next, %stored ]
${fourGatherSteps}
  %m.column.at = getelementptr ptr, ptr %inputs, i32 ${unknowns}
  %m.column = load ptr, ptr %m.column.at
  %m.value.at = getelementptr double, ptr %m.column, i64 %e
  %m.given = load <4 x double>, ptr %m.value.at, align 8
  store <4 x double> %m.given, ptr %fields, align 32
  %static.at = getelementptr <4 x double>, ptr %fields, i32 2
  store <4 x double> ${four1}, ptr %static.at, align 32
${fourFieldSteps}  br label %states.start
states.start:
  %state.columns = getelementptr ptr, ptr %m.column.at, i32 ${fields}
  br label %cell
cell:
  %s = phi i32 [ 0, %states.start ], [ %s.next, %cell.one ]
  %s.more = icmp ult i32 %s, ${state}
  br i1 %s.more, label %cell.one, label %evaluate
cell.one:
  %s.column.at = getelementptr ptr, ptr %state.columns, i32 %s
  %s.column = load ptr, ptr %s.column.at
  %s.value.at = getelementptr double, ptr %s.column, i64 %e
  %s.value = load <4 x double>, ptr %s.value.at, align 8
  %cell.at = getelementptr i32, ptr @core.cellOf, i32 %s
  %cell.number = load i32, ptr %cell.at
  %s.at = getelementptr <4 x double>, ptr %state, i32 %cell.number
  store <4 x double> %s.value, ptr %s.at, align 32
  %s.next = add i32 %s, 1
  br label %cell
evaluate:
  br i1 %static, label %currents, label %all
currents:
  %some.status = ${evaluateFourStatic}
  br label %evaluated
all:
  %all.status = ${evaluateFour}
  br label %evaluated
evaluated:
  %status = phi i32 [ %some.status, %currents ], [ %all.status, %all ]
  %ended = call i32 @core.flags(i32 %status)
  %flags.next = or i32 %flags, %ended
  ; no solve may take what a failed evaluation left
  %each = load <4 x double>, ptr %statuses, align 32
  %each.bits = fptosi <4 x double> %each to <4 x i32>
  %each.fails = and <4 x i32> %each.bits, <i32 ${failed}, i32 ${failed}, i32 ${failed}, i32 ${failed}>
  %usable = icmp eq <4 x i32> %each.fails, zeroinitializer
  %m = select <4 x i1> %usable, <4 x double> %m.given, <4 x double> ${fourNaN}
  br i1 %own.columns, label %own, label %shared
own:
  call void @core.four.store(ptr %out, ptr %columns, i64 %e, <4 x double> %m, ptr %iterate, i64 %e, ptr %x, i1 %static)
  br label %stored
shared:
  call void @core.four.store.row(ptr %out, ptr %row, <4 x double> %m, ptr %iterate, i64 %e, ptr %x, i1 %static)
  call void @core.four.shared(i32 %count, i32 %news, ptr %new, ptr %new.columns, ptr %more, ptr %more.columns, i64 %e)
  br label %stored
stored:
  %e.next = add i64 %e, 4
  %going = icmp ult i64 %e.next, %end
  br i1 %going, label %element, label %done
done:
  ret i32 %flags.next
}
define internal i32 @core.four.all(ptr %chunk, i64 %first, i64 %end) {
  %flags = call i32 @core.four(ptr %chunk, i64 %first, i64 %end, i32 ${outputs}, i1 false)
  ret i32 %flags
}
define internal i32 @core.four.static(ptr %chunk, i64 %first, i64 %end) {
  %flags = call i32 @core.four(ptr %chunk, i64 %first, i64 %end, i32 ${static}, i1 true)
  ret i32 %flags
}

; Columns of four elements out of three, from element `first`: the last one twice. The list of them.
define internal void @core.filled(ptr %columns, i32 %how.many, i64 %first, ptr %into, ptr %list) {
entry:
  %third = add i64 %first, 2
  br label %next
next:
  %k = phi i32 [ 0, %entry ], [ %k.next, %next ]
  %column.at = getelementptr ptr, ptr %columns, i32 %k
  %column = load ptr, ptr %column.at
  %two.at = getelementptr double, ptr %column, i64 %first
  %one.at = getelementptr double, ptr %column, i64 %third
  %two = load <2 x double>, ptr %two.at, align 8
  %one = load double, ptr %one.at
  %one.low = insertelement <2 x double> poison, double %one, i32 0
  %four = shufflevector <2 x double> %two, <2 x double> %one.low, <4 x i32> <i32 0, i32 1, i32 2, i32 2>
  %to = getelementptr <4 x double>, ptr %into, i32 %k
  store <4 x double> %four, ptr %to, align 32
  %to.at = getelementptr ptr, ptr %list, i32 %k
  store ptr %to, ptr %to.at
  %k.next = add i32 %k, 1
  %more = icmp ult i32 %k.next, %how.many
  br i1 %more, label %next, label %done
done:
  ret void
}
; Three elements: a group of four with the last one again, in columns of its own.
define internal i32 @core.three(ptr %chunk, i64 %first, i32 %outputs, i1 %static) alwaysinline {
entry:
  %own = alloca %core.chunk, align 8
  %x = alloca [${fourInputs} x <4 x double>], align 32
  %xs = alloca [${fourInputs} x ptr], align 8
  %there = alloca [${unknowns} x <4 x double>], align 32
  %theres = alloca [${unknowns} x ptr], align 8
  %out = alloca [${outputs} x <4 x double>], align 32
  %outs = alloca [${outputs} x ptr], align 8
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %own, ptr align 8 %chunk, i64 72, i1 false)
  %columns.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 1
  %iterate.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 6
  %places.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 7
  %inputs = load ptr, ptr %chunk
  %columns = load ptr, ptr %columns.at
  %iterate = load ptr, ptr %iterate.at
  %places = load ptr, ptr %places.at
  call void @core.filled(ptr %inputs, i32 ${fourInputs}, i64 %first, ptr %x, ptr %xs)
  store ptr %xs, ptr %own
  %carried = icmp ne ptr %iterate, null
  br i1 %carried, label %iterates, label %outputs.start
iterates:
  call void @core.filled(ptr %iterate, i32 ${unknowns}, i64 %first, ptr %there, ptr %theres)
  %own.iterate = getelementptr %core.chunk, ptr %own, i32 0, i32 6
  store ptr %theres, ptr %own.iterate
  br label %outputs.start
outputs.start:
  %own.columns = getelementptr %core.chunk, ptr %own, i32 0, i32 1
  store ptr %outs, ptr %own.columns
  %own.places = getelementptr %core.chunk, ptr %own, i32 0, i32 7
  store ptr null, ptr %own.places
  br label %output
output:
  %k = phi i32 [ 0, %outputs.start ], [ %k.next, %output ]
  %k.at = getelementptr <4 x double>, ptr %out, i32 %k
  %k.list = getelementptr ptr, ptr %outs, i32 %k
  store ptr %k.at, ptr %k.list
  %k.next = add i32 %k, 1
  %k.more = icmp ult i32 %k.next, %outputs
  br i1 %k.more, label %output, label %evaluate
evaluate:
  br i1 %static, label %currents, label %all
currents:
  %some.flags = call i32 @core.four.static(ptr %own, i64 0, i64 4)
  br label %evaluated
all:
  %all.flags = call i32 @core.four.all(ptr %own, i64 0, i64 4)
  br label %evaluated
evaluated:
  %flags = phi i32 [ %some.flags, %currents ], [ %all.flags, %all ]
  %shared = icmp ne ptr %places, null
  br label %next
next:
  %o = phi i32 [ 0, %evaluated ], [ %o.next, %chosen ]
  %stores = phi i32 [ 0, %evaluated ], [ %stores.next, %chosen ]
  br i1 %shared, label %placed, label %chosen
placed:
  %place.at = getelementptr i16, ptr %places, i32 %o
  %place.short = load i16, ptr %place.at
  %place.said = zext i16 %place.short to i32
  br label %chosen
chosen:
  %place = phi i32 [ %o, %next ], [ %place.said, %placed ]
  %is.first = icmp eq i32 %place, %stores
  %column.at = getelementptr ptr, ptr %columns, i32 %place
  %column = load ptr, ptr %column.at
  %two.at = getelementptr double, ptr %column, i64 %first
  %one.at = getelementptr double, ptr %two.at, i64 2
  %two.was = load <2 x double>, ptr %two.at, align 8
  %one.was = load double, ptr %one.at
  %two.already = select i1 %is.first, <2 x double> <double -0.0, double -0.0>, <2 x double> %two.was
  %one.already = select i1 %is.first, double -0.0, double %one.was
  %from = getelementptr <4 x double>, ptr %out, i32 %o
  %from.one = getelementptr double, ptr %from, i64 2
  %two = load <2 x double>, ptr %from, align 32
  %one = load double, ptr %from.one
  %two.now = fadd <2 x double> %two.already, %two
  %one.now = fadd double %one.already, %one
  store <2 x double> %two.now, ptr %two.at, align 8
  store double %one.now, ptr %one.at
  %is.new = zext i1 %is.first to i32
  %stores.next = add i32 %stores, %is.new
  %o.next = add i32 %o, 1
  %o.more = icmp ult i32 %o.next, %outputs
  br i1 %o.more, label %next, label %done
done:
  ret i32 %flags
}

; A chunk in fours; three that are left as another, one or two one after the other.
define internal i32 @core.in.fours(ptr %chunk, i32 %outputs, i1 %static) alwaysinline {
entry:
  %first.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 3
  %end.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 4
  %first = load i64, ptr %first.at
  %end = load i64, ptr %end.at
  %some = icmp ult i64 %first, %end
  br i1 %some, label %any.output, label %none
none:
  ret i32 0
any.output:
  %silent = icmp eq i32 %outputs, 0
  br i1 %silent, label %flags.alone, label %start
flags.alone:
  %flags.of = call i32 @core.linearize(ptr %chunk, i32 %outputs, i1 %static, i64 %first)
  ret i32 %flags.of
start:
  %count = sub i64 %end, %first
  %whole = and i64 %count, -4
  %left = and i64 %count, 3
  %rest = add i64 %first, %whole
  %any = icmp ne i64 %whole, 0
  br i1 %any, label %fours, label %after
fours:
  br i1 %static, label %fours.static, label %fours.all
fours.static:
  %flags.static = call i32 @core.four.static(ptr %chunk, i64 %first, i64 %rest)
  br label %after
fours.all:
  %flags.all = call i32 @core.four.all(ptr %chunk, i64 %first, i64 %rest)
  br label %after
after:
  %flags = phi i32 [ 0, %start ], [ %flags.static, %fours.static ], [ %flags.all, %fours.all ]
  switch i64 %left, label %ones [ i64 0, label %done
                                  i64 3, label %three ]
three:
  %flags.three = call i32 @core.three(ptr %chunk, i64 %rest, i32 %outputs, i1 %static)
  %with.three = or i32 %flags, %flags.three
  ret i32 %with.three
ones:
  %flags.ones = call i32 @core.linearize(ptr %chunk, i32 %outputs, i1 %static, i64 %rest)
  %with.ones = or i32 %flags, %flags.ones
  ret i32 %with.ones
done:
  ret i32 %flags
}
define i32 @${symbol}linearize(ptr %chunk) {
  %flags = call i32 @core.in.fours(ptr %chunk, i32 ${outputs}, i1 false)
  ret i32 %flags
}
define i32 @${symbol}linearize_static(ptr %chunk) {
  %flags = call i32 @core.in.fours(ptr %chunk, i32 ${static}, i1 true)
  ret i32 %flags
}
)";

inline constexpr std::string_view kCoreAcceptFour = R"(
; Elements first up to end, a multiple of four of them, at least one.
define internal i32 @core.accept.fours(ptr %chunk, i64 %first, i64 %end) {
entry:
  %fields = alloca [${fieldRoom} x <4 x double>], align 32
  %x = alloca [${nodes} x <4 x double>], align 32
  %state = alloca [${cells} x <4 x double>], align 32
  %next = alloca [${cells} x <4 x double>], align 32
  %out = alloca [${room} x <4 x double>], align 32
  %statuses = alloca <4 x double>, align 32
  call void @llvm.memset.p0.i64(ptr align 32 %x, i8 0, i64 ${fourNodesBytes}, i1 false)
  %outputs.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 1
  %card.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 2
  %inputs = load ptr, ptr %chunk
  %columns = load ptr, ptr %outputs.at
  %card = load ptr, ptr %card.at
  %cache = getelementptr double, ptr %card, i32 ${cache}
  %T.at = getelementptr double, ptr %card, i32 ${temperature}
  %T = load double, ptr %T.at
  br label %cells
cells:
  %c = phi i32 [ 0, %entry ], [ %c.next, %cells ]
  %c.at = getelementptr double, ptr @core.cells, i32 %c
  %c.value = load double, ptr %c.at
  %c.one = insertelement <4 x double> poison, double %c.value, i32 0
  %c.four = shufflevector <4 x double> %c.one, <4 x double> poison, <4 x i32> zeroinitializer
  %c.into = getelementptr <4 x double>, ptr %state, i32 %c
  store <4 x double> %c.four, ptr %c.into, align 32
  %c.next = add i32 %c, 1
  %c.more = icmp ult i32 %c.next, ${cells}
  br i1 %c.more, label %cells, label %element
element:
  %e = phi i64 [ %first, %cells ], [ %e.next, %stored ]
  %flags = phi i32 [ 0, %cells ], [ %flags.next, %stored ]
${fourGatherSteps}
  %m.column.at = getelementptr ptr, ptr %inputs, i32 ${unknowns}
  %m.column = load ptr, ptr %m.column.at
  %m.value.at = getelementptr double, ptr %m.column, i64 %e
  %m.given = load <4 x double>, ptr %m.value.at, align 8
  store <4 x double> %m.given, ptr %fields, align 32
  %static.at = getelementptr <4 x double>, ptr %fields, i32 2
  store <4 x double> ${four1}, ptr %static.at, align 32
${fourFieldSteps}  br label %states.start
states.start:
  %state.columns = getelementptr ptr, ptr %m.column.at, i32 ${fields}
  br label %cell
cell:
  %s = phi i32 [ 0, %states.start ], [ %s.next, %cell ]
  %s.column.at = getelementptr ptr, ptr %state.columns, i32 %s
  %s.column = load ptr, ptr %s.column.at
  %s.value.at = getelementptr double, ptr %s.column, i64 %e
  %s.value = load <4 x double>, ptr %s.value.at, align 8
  %cell.at = getelementptr i32, ptr @core.cellOf, i32 %s
  %cell.number = load i32, ptr %cell.at
  %s.at = getelementptr <4 x double>, ptr %state, i32 %cell.number
  store <4 x double> %s.value, ptr %s.at, align 32
  %s.next = add i32 %s, 1
  %s.more = icmp ult i32 %s.next, ${state}
  br i1 %s.more, label %cell, label %evaluate
evaluate:
  %conductance = getelementptr <4 x double>, ptr %out, i32 ${nodes}
  %status = call i32 @model_four_states(ptr %x, ptr %card, ptr %cache, double %T, ptr %out, ptr null, ptr %conductance, ptr null, ptr %state, ptr %next, ptr %fields, ptr %statuses, ptr null) alwaysinline
  %ended = call i32 @core.flags(i32 %status)
  %flags.next = or i32 %flags, %ended
  br label %store
store:
  %o = phi i32 [ 0, %evaluate ], [ %o.next, %store ]
  %o.cell.at = getelementptr i32, ptr @core.cellOf, i32 %o
  %o.cell = load i32, ptr %o.cell.at
  %value.at = getelementptr <4 x double>, ptr %next, i32 %o.cell
  %value = load <4 x double>, ptr %value.at, align 32
  %column.at = getelementptr ptr, ptr %columns, i32 %o
  %column = load ptr, ptr %column.at
  %into = getelementptr double, ptr %column, i64 %e
  store <4 x double> %value, ptr %into, align 8
  %o.next = add i32 %o, 1
  %o.more = icmp ult i32 %o.next, ${state}
  br i1 %o.more, label %store, label %stored
stored:
  %e.next = add i64 %e, 4
  %going = icmp ult i64 %e.next, %end
  br i1 %going, label %element, label %done
done:
  ret i32 %flags.next
}
define i32 @${symbol}accept(ptr %chunk) {
entry:
  %first.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 3
  %end.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 4
  %first = load i64, ptr %first.at
  %end = load i64, ptr %end.at
  %some = icmp ult i64 %first, %end
  %count = sub i64 %end, %first
  %most = and i64 %count, -4
  %whole = select i1 %some, i64 %most, i64 0
  %rest = add i64 %first, %whole
  %any = icmp ne i64 %whole, 0
  br i1 %any, label %fours, label %ones
fours:
  %flags.fours = call i32 @core.accept.fours(ptr %chunk, i64 %first, i64 %rest)
  %done = icmp eq i64 %rest, %end
  br i1 %done, label %all, label %ones
all:
  ret i32 %flags.fours
ones:
  %flags = phi i32 [ 0, %entry ], [ %flags.fours, %fours ]
  %flags.ones = call i32 @core.accept(ptr %chunk, i64 %rest)
  %both = or i32 %flags, %flags.ones
  ret i32 %both
}
)";

inline constexpr std::string_view kCoreAcceptOne = R"(
define i32 @${symbol}accept(ptr %chunk) {
  %first.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 3
  %first = load i64, ptr %first.at
  %flags = call i32 @core.accept(ptr %chunk, i64 %first)
  ret i32 %flags
}
)";

// Of a model that no four elements share a vector of (GpuLaneKernels::four).
inline constexpr std::string_view kCoreOne = R"(
define i32 @${symbol}linearize(ptr %chunk) {
  %first.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 3
  %first = load i64, ptr %first.at
  %flags = call i32 @core.linearize(ptr %chunk, i32 ${outputs}, i1 false, i64 %first)
  ret i32 %flags
}
define i32 @${symbol}linearize_static(ptr %chunk) {
  %first.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 3
  %first = load i64, ptr %first.at
  %flags = call i32 @core.linearize(ptr %chunk, i32 ${static}, i1 true, i64 %first)
  ret i32 %flags
}
)";

}  // namespace vams::be
