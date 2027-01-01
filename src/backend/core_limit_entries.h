// The entries `limit` and `seed` of --emit=core (core_limit.cpp) as LLVM IR, beside core_entries.h. An array of a point has
// ground behind its unknowns; `%args` has five numbers a call of $limit: 1 where it ran, then its arguments.
#pragma once
#include <string_view>

namespace vams::be {

inline constexpr std::string_view kCoreLimitEntries = R"(
; ---- ngspice's clamps (devsup.c) -------------------------------------------------------------------
define internal double @core.pnjlim(double %new, double %old, double %vt, double %critical) {
entry:
  %step = fsub double %new, %old
  %size = call double @llvm.fabs.f64(double %step)
  %two.vt = fadd double %vt, %vt
  %above = fcmp ogt double %new, %critical
  %far = fcmp ogt double %size, %two.vt
  %damps = and i1 %above, %far
  %forward = fcmp ogt double %old, 0.0
  br i1 %damps, label %damp, label %near
near:
  %negative = fcmp olt double %new, 0.0
  br i1 %negative, label %reverse, label %free
free:
  ret double %new
reverse:
  %turned = fneg double %old
  %floor.forward = fsub double %turned, 1.0
  %twice = fmul double 2.0, %old
  %floor.reverse = fsub double %twice, 1.0
  %floor = select i1 %forward, double %floor.forward, double %floor.reverse
  %below = fcmp olt double %new, %floor
  %kept = select i1 %below, double %floor, double %new
  ret double %kept
damp:
  br i1 %forward, label %from.forward, label %from.zero
from.zero:
  %ratio = fdiv double %new, %vt
  %log.ratio = call fastcc double @vera_gm_log(double %ratio)
  %junction = fmul double %vt, %log.ratio
  ret double %junction
from.forward:
  %arg = fdiv double %step, %vt
  %up = fcmp ogt double %arg, 0.0
  %arg.up = fsub double %arg, 2.0
  %arg.down = fsub double 2.0, %arg
  %inside = select i1 %up, double %arg.up, double %arg.down
  %log = call fastcc double @vera_gm_log(double %inside)
  %sum = fadd double 2.0, %log
  %change = fmul double %vt, %sum
  %higher = fadd double %old, %change
  %lower = fsub double %old, %change
  %damped = select i1 %up, double %higher, double %lower
  ret double %damped
}

define internal double @core.fetlim(double %new, double %old, double %vto) {
entry:
  %over = fsub double %old, %vto
  %over.twice = fmul double 2.0, %over
  %over.size = call double @llvm.fabs.f64(double %over.twice)
  %high = fadd double %over.size, 2.0
  %half = fdiv double %high, 2.0
  %low = fadd double %half, 2.0
  %deep = fadd double %vto, 3.5
  %step = fsub double %new, %old
  %falls = fcmp ole double %step, 0.0
  %drop = fneg double %step
  %on = fcmp oge double %old, %vto
  br i1 %on, label %was.on, label %was.off
was.on:
  %was.deep = fcmp oge double %old, %deep
  br i1 %was.deep, label %deep.on, label %middle
deep.on:
  br i1 %falls, label %deep.falls, label %deep.rises
deep.falls:
  %stays.deep = fcmp oge double %new, %deep
  br i1 %stays.deep, label %deep.stays, label %deep.leaves
deep.stays:
  %drops.far = fcmp ogt double %drop, %low
  %least = fsub double %old, %low
  %a = select i1 %drops.far, double %least, double %new
  ret double %a
deep.leaves:
  %edge = fadd double %vto, 2.0
  %under = fcmp olt double %new, %edge
  %b = select i1 %under, double %edge, double %new
  ret double %b
deep.rises:
  %rises.far = fcmp oge double %step, %high
  %most = fadd double %old, %high
  %c = select i1 %rises.far, double %most, double %new
  ret double %c
middle:
  %bottom = fsub double %vto, 0.5
  %top = fadd double %vto, 4.0
  %under.bottom = fcmp olt double %new, %bottom
  %over.top = fcmp ogt double %new, %top
  %falling = select i1 %under.bottom, double %bottom, double %new
  %rising = select i1 %over.top, double %top, double %new
  %d = select i1 %falls, double %falling, double %rising
  ret double %d
was.off:
  br i1 %falls, label %off.falls, label %off.rises
off.falls:
  %off.far = fcmp ogt double %drop, %high
  %off.least = fsub double %old, %high
  %e = select i1 %off.far, double %off.least, double %new
  ret double %e
off.rises:
  %ceiling = fadd double %vto, 0.5
  %under.ceiling = fcmp ole double %new, %ceiling
  %rise.far = fcmp ogt double %step, %low
  %rise.most = fadd double %old, %low
  %slow = select i1 %rise.far, double %rise.most, double %new
  %f = select i1 %under.ceiling, double %slow, double %ceiling
  ret double %f
}

define internal double @core.limvds(double %new, double %old) {
entry:
  %large = fcmp oge double %old, 3.5
  %rises = fcmp ogt double %new, %old
  br i1 %large, label %from.large, label %from.small
from.large:
  %three = fmul double 3.0, %old
  %most = fadd double %three, 2.0
  %over = fcmp ogt double %new, %most
  %up = select i1 %over, double %most, double %new
  %under = fcmp olt double %new, 2.0
  %down = select i1 %under, double 2.0, double %new
  %a = select i1 %rises, double %up, double %down
  ret double %a
from.small:
  %over.four = fcmp ogt double %new, 4.0
  %four = select i1 %over.four, double 4.0, double %new
  %under.half = fcmp olt double %new, -0.5
  %half = select i1 %under.half, double -0.5, double %new
  %b = select i1 %rises, double %four, double %half
  ret double %b
}

define internal double @core.steplim(double %new, double %old, double %step) {
  %most = fadd double %old, %step
  %least = fsub double %old, %step
  %over = fcmp ogt double %new, %most
  %under = fcmp olt double %new, %least
  %a = select i1 %under, double %least, double %new
  %b = select i1 %over, double %most, double %a
  ret double %b
}

; ---- a point ------------------------------------------------------------------------------------
define internal double @core.across(ptr %x, i32 %first, i32 %second) alwaysinline {
  %a.at = getelementptr double, ptr %x, i32 %first
  %b.at = getelementptr double, ptr %x, i32 %second
  %a = load double, ptr %a.at
  %b = load double, ptr %b.at
  %v = fsub double %a, %b
  ret double %v
}
define internal void @core.add(ptr %x, i32 %node, double %change) alwaysinline {
  %at = getelementptr double, ptr %x, i32 %node
  %was = load double, ptr %at
  %is = fadd double %was, %change
  store double %is, ptr %at
  ret void
}
define internal double @core.argument(ptr %args, i32 %site, i32 %k) alwaysinline {
  %at = getelementptr [5 x double], ptr %args, i32 %site, i32 %k
  %v = load double, ptr %at
  ret double %v
}
; -1 where argument %k is negative, else 1; %k 0 is the mark that the call ran
define internal double @core.sign(ptr %args, i32 %site, i32 %k) alwaysinline {
  %v = call double @core.argument(ptr %args, i32 %site, i32 %k)
  %negative = fcmp olt double %v, 0.0
  %sign = select i1 %negative, double -1.0, double 1.0
  ret double %sign
}

define internal void @core.clamp(ptr %x, ptr %old, ptr %args, i32 %algorithm, i32 %first, i32 %second, i32 %site, i32 %sign.k, i64 %moved, double %direction) alwaysinline {
entry:
  %ran = call double @core.argument(ptr %args, i32 %site, i32 0)
  %did = fcmp une double %ran, 0.0
  br i1 %did, label %limit, label %done
limit:
  %v = call double @core.across(ptr %x, i32 %first, i32 %second)
  %was = call double @core.across(ptr %old, i32 %first, i32 %second)
  %said = call double @core.sign(ptr %args, i32 %site, i32 %sign.k)
  ; a channel alone is limited in the frame it was in
  %backward = fcmp olt double %was, 0.0
  %forward = fcmp ogt double %was, 0.0
  %frame.a = select i1 %forward, double 1.0, double %said
  %frame = select i1 %backward, double -1.0, double %frame.a
  %is.channel = icmp eq i32 %algorithm, 2
  %sign = select i1 %is.channel, double %frame, double %said
  %new.f = fmul double %sign, %v
  %old.f = fmul double %sign, %was
  %a = call double @core.argument(ptr %args, i32 %site, i32 1)
  %b = call double @core.argument(ptr %args, i32 %site, i32 2)
  switch i32 %algorithm, label %step [ i32 0, label %junction
                                       i32 1, label %gate
                                       i32 2, label %channel ]
junction:
  %by.junction = call double @core.pnjlim(double %new.f, double %old.f, double %a, double %b)
  br label %move
gate:
  %by.gate = call double @core.fetlim(double %new.f, double %old.f, double %a)
  br label %move
channel:
  %by.channel = call double @core.limvds(double %new.f, double %old.f)
  br label %move
step:
  %by.step = call double @core.steplim(double %new.f, double %old.f, double %a)
  br label %move
move:
  %limited.f = phi double [ %by.junction, %junction ], [ %by.gate, %gate ], [ %by.channel, %channel ], [ %by.step, %step ]
  %limited = fmul double %sign, %limited.f
  %change.v = fsub double %limited, %v
  %change = fmul double %direction, %change.v
  br label %node
node:
  %rest = phi i64 [ %moved, %move ], [ %rest.next, %one ]
  %more = icmp ne i64 %rest, 0
  br i1 %more, label %one, label %done
one:
  %u.wide = call i64 @llvm.cttz.i64(i64 %rest, i1 true)
  %u = trunc i64 %u.wide to i32
  call void @core.add(ptr %x, i32 %u, double %change)
  %less = sub i64 %rest, 1
  %rest.next = and i64 %rest, %less
  br label %node
done:
  ret void
}

; A gate's two legs and the channel: the leg on the side that was the source is limited, then the channel.
define internal void @core.ladder(ptr %x, ptr %old, ptr %args, i32 %gate, i32 %source, i32 %drain, i32 %source.site, i32 %drain.site, i32 %channel.site, i32 %leg.sign, i32 %channel.sign) {
entry:
  %ran = call double @core.argument(ptr %args, i32 %source.site, i32 0)
  %did = fcmp une double %ran, 0.0
  br i1 %did, label %limit, label %done
limit:
  %frame = call double @core.sign(ptr %args, i32 %channel.site, i32 %channel.sign)
  %channel.was = call double @core.across(ptr %old, i32 %drain, i32 %source)
  %channel.was.f = fmul double %frame, %channel.was
  %normal = fcmp oge double %channel.was.f, 0.0
  %lead = select i1 %normal, i32 %source, i32 %drain
  %follow = select i1 %normal, i32 %drain, i32 %source
  %site = select i1 %normal, i32 %source.site, i32 %drain.site
  %turn = select i1 %normal, double 1.0, double -1.0
  %v = call double @core.across(ptr %x, i32 %gate, i32 %lead)
  %was = call double @core.across(ptr %old, i32 %gate, i32 %lead)
  %sign = call double @core.sign(ptr %args, i32 %site, i32 %leg.sign)
  %vto = call double @core.argument(ptr %args, i32 %site, i32 1)
  %v.f = fmul double %sign, %v
  %was.f = fmul double %sign, %was
  %limited.f = call double @core.fetlim(double %v.f, double %was.f, double %vto)
  %limited = fmul double %sign, %limited.f
  %change = fsub double %limited, %v
  %back = fneg double %change
  call void @core.add(ptr %x, i32 %lead, double %back)
  %channel = call double @core.across(ptr %x, i32 %drain, i32 %source)
  %own = fmul double %turn, %frame
  %channel.f = fmul double %own, %channel
  %channel.old.f = fmul double %own, %channel.was
  %channel.limited.f = call double @core.limvds(double %channel.f, double %channel.old.f)
  %channel.limited = fmul double %own, %channel.limited.f
  %channel.change = fsub double %channel.limited, %channel
  %follow.change = fmul double %turn, %channel.change
  call void @core.add(ptr %x, i32 %follow, double %follow.change)
  br label %done
done:
  ret void
}

; A bulk's two legs: the one on the side that is the source now is limited, from the iterate, and the bulk put there.
define internal void @core.rung(ptr %x, ptr %cur, ptr %old, ptr %args, i32 %bulk, i32 %source, i32 %drain, i32 %source.site, i32 %drain.site, i32 %channel.site, i32 %leg.sign, i32 %channel.sign) {
entry:
  %ran = call double @core.argument(ptr %args, i32 %source.site, i32 0)
  %did = fcmp une double %ran, 0.0
  br i1 %did, label %limit, label %done
limit:
  %frame = call double @core.sign(ptr %args, i32 %channel.site, i32 %channel.sign)
  %channel = call double @core.across(ptr %x, i32 %drain, i32 %source)
  %channel.f = fmul double %frame, %channel
  %normal = fcmp oge double %channel.f, 0.0
  %lead = select i1 %normal, i32 %source, i32 %drain
  %site = select i1 %normal, i32 %source.site, i32 %drain.site
  %v = call double @core.across(ptr %cur, i32 %bulk, i32 %lead)
  %was = call double @core.across(ptr %old, i32 %bulk, i32 %lead)
  %sign = call double @core.sign(ptr %args, i32 %site, i32 %leg.sign)
  %vt = call double @core.argument(ptr %args, i32 %site, i32 1)
  %critical = call double @core.argument(ptr %args, i32 %site, i32 2)
  %v.f = fmul double %sign, %v
  %was.f = fmul double %sign, %was
  %limited.f = call double @core.pnjlim(double %v.f, double %was.f, double %vt, double %critical)
  %limited = fmul double %sign, %limited.f
  %lead.at = getelementptr double, ptr %x, i32 %lead
  %below = load double, ptr %lead.at
  %is = fadd double %below, %limited
  %bulk.at = getelementptr double, ptr %x, i32 %bulk
  store double %is, ptr %bulk.at
  br label %done
done:
  ret void
}

; A node of a cold start: argument %k of a call above or below the node %from; at %from where the call does not run.
define internal void @core.start(ptr %s, ptr %args, i32 %node, i32 %from, i32 %site, i32 %k, i32 %sign.k, double %direction) {
  %value = call double @core.argument(ptr %args, i32 %site, i32 %k)
  %sign = call double @core.sign(ptr %args, i32 %site, i32 %sign.k)
  %value.f = fmul double %sign, %value
  %away = fmul double %direction, %value.f
  %from.at = getelementptr double, ptr %s, i32 %from
  %base = load double, ptr %from.at
  %is = fadd double %base, %away
  %at = getelementptr double, ptr %s, i32 %node
  store double %is, ptr %at
  ret void
}

; ---- the entries --------------------------------------------------------------------------------
; The elements from %first on, one after the other (core_limit_four.h has the entry).
define internal i32 @core.limit(ptr %chunk, i64 %first) {
entry:
  %env = alloca [${envSize} x i8], align 8
  %fields = alloca [${fieldRoom} x double], align 8
  %nodes = alloca [${nodes} x double], align 8
  %state = alloca [${cells} x double], align 8
  %next = alloca [${cells} x double], align 8
  %out = alloca [${room} x double], align 8
  %args = alloca [${limitSites} x [5 x double]], align 8
  %cur = alloca [${points} x double], align 8
  %old = alloca [${points} x double], align 8
  %x = alloca [${points} x double], align 8
  call void @llvm.memset.p0.i64(ptr align 8 %nodes, i8 0, i64 ${nodesBytes}, i1 false)
  call void @llvm.memset.p0.i64(ptr align 8 %cur, i8 0, i64 ${pointsBytes}, i1 false)
  call void @llvm.memset.p0.i64(ptr align 8 %old, i8 0, i64 ${pointsBytes}, i1 false)
  %outputs.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 1
  %card.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 2
  %end.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 4
  %inputs = load ptr, ptr %chunk
  %columns = load ptr, ptr %outputs.at
  %card = load ptr, ptr %card.at
  %end = load i64, ptr %end.at
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %state, ptr align 8 @core.cells, i64 ${cellsBytes}, i1 false)
  %cache = getelementptr double, ptr %card, i32 ${cache}
  call void @core.prepare(ptr %env, ptr %fields, ptr %card, ptr null, ptr null, ptr %args, i32 ${analysisDc})
  %before = getelementptr ptr, ptr %inputs, i32 ${unknowns}
  br label %element
element:
  %e = phi i64 [ %first, %entry ], [ %e.next, %stored ]
  %flags = phi i32 [ 0, %entry ], [ %flags.next, %stored ]
  %more = icmp ult i64 %e, %end
  br i1 %more, label %evaluate, label %done
evaluate:
  ; the arguments are those of the point before; its columns, then the fields, are what an evaluation takes
  %m = call double @core.gather(ptr %before, i64 %e, ptr %nodes, ptr %state, i32 0, ptr %fields)
  call void @llvm.memset.p0.i64(ptr align 8 %args, i8 0, i64 ${limitSitesBytes}, i1 false)
  %part.time.at = getelementptr double, ptr %fields, i32 1
  %part.time = load double, ptr %part.time.at
  %part.T.at = getelementptr double, ptr %card, i32 ${temperature}
  %part.T = load double, ptr %part.T.at
  %part.conductance = getelementptr double, ptr %out, i32 ${nodes}
  %status = ${evaluateLimits}
  br label %copy
copy:
  %u = phi i32 [ 0, %evaluate ], [ %u.next, %copy.one ]
  %u.more = icmp ult i32 %u, ${unknowns}
  br i1 %u.more, label %copy.one, label %step
copy.one:
  %now.column.at = getelementptr ptr, ptr %inputs, i32 %u
  %now.column = load ptr, ptr %now.column.at
  %now.at = getelementptr double, ptr %now.column, i64 %e
  %now = load double, ptr %now.at
  %was.column.at = getelementptr ptr, ptr %before, i32 %u
  %was.column = load ptr, ptr %was.column.at
  %was.at = getelementptr double, ptr %was.column, i64 %e
  %was = load double, ptr %was.at
  %cur.at = getelementptr double, ptr %cur, i32 %u
  store double %now, ptr %cur.at
  %old.at = getelementptr double, ptr %old, i32 %u
  store double %was, ptr %old.at
  %u.next = add i32 %u, 1
  br label %copy
step:
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %x, ptr align 8 %cur, i64 ${pointsBytes}, i1 false)
${limitSteps}  br label %store
store:
  %o = phi i32 [ 0, %step ], [ %o.next, %store.one ]
  %moved = phi i1 [ false, %step ], [ %moved.next, %store.one ]
  %o.more = icmp ult i32 %o, ${unknowns}
  br i1 %o.more, label %store.one, label %stored
store.one:
  %x.at = getelementptr double, ptr %x, i32 %o
  %value = load double, ptr %x.at
  %from.at = getelementptr double, ptr %cur, i32 %o
  %from = load double, ptr %from.at
  %differs = fcmp une double %value, %from
  %moved.next = or i1 %moved, %differs
  %column.at = getelementptr ptr, ptr %columns, i32 %o
  %column = load ptr, ptr %column.at
  %into = getelementptr double, ptr %column, i64 %e
  store double %value, ptr %into
  %o.next = add i32 %o, 1
  br label %store
stored:
  %limited = select i1 %moved, i32 4, i32 0
  %flags.next = or i32 %flags, %limited
  %e.next = add i64 %e, 1
  br label %element
done:
  ret i32 %flags
}

define i32 @${symbol}seed(ptr %chunk) {
entry:
  %env = alloca [${envSize} x i8], align 8
  %fields = alloca [${fieldRoom} x double], align 8
  store [${fieldRoom} x double] [${fieldsRest}], ptr %fields
  %nodes = alloca [${nodes} x double], align 8
  %next = alloca [${cells} x double], align 8
  %out = alloca [${room} x double], align 8
  %args = alloca [${limitSites} x [5 x double]], align 8
  %s = alloca [${points} x double], align 8
  call void @llvm.memset.p0.i64(ptr align 8 %nodes, i8 0, i64 ${nodesBytes}, i1 false)
  %outputs.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 1
  %card.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 2
  %first.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 3
  %end.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 4
  %inputs = load ptr, ptr %chunk
  %columns = load ptr, ptr %outputs.at
  %card = load ptr, ptr %card.at
  %first = load i64, ptr %first.at
  %end = load i64, ptr %end.at
  %cache = alloca [${cacheRoom} x double], align 8  ; the card may be a kernel's, which has none
  call void @core.setup(ptr %card, ptr %cache)
  call void @core.prepare(ptr %env, ptr %fields, ptr %card, ptr null, ptr null, ptr %args, i32 ${analysisDc})
  %m.column = load ptr, ptr %inputs
  br label %element
element:
  %e = phi i64 [ %first, %entry ], [ %e.next, %stored ]
  %more = icmp ult i64 %e, %end
  br i1 %more, label %evaluate, label %done
evaluate:
  %m.at = getelementptr double, ptr %m.column, i64 %e
  %m = load double, ptr %m.at
  store double %m, ptr %fields
  call void @llvm.memset.p0.i64(ptr align 8 %args, i8 0, i64 ${limitSitesBytes}, i1 false)
  call void @llvm.memset.p0.i64(ptr align 8 %s, i8 0, i64 ${pointsBytes}, i1 false)
  %part.time.at = getelementptr double, ptr %fields, i32 1
  %part.time = load double, ptr %part.time.at
  %part.T.at = getelementptr double, ptr %card, i32 ${temperature}
  %part.T = load double, ptr %part.T.at
  %part.conductance = getelementptr double, ptr %out, i32 ${nodes}
  %status = ${evaluateSeed}
${seedSteps}  br label %store
store:
  %rest = phi i64 [ ${seeds}, %evaluate ], [ %rest.next, %store.one ]
  %rest.more = icmp ne i64 %rest, 0
  br i1 %rest.more, label %store.one, label %stored
store.one:
  %u.wide = call i64 @llvm.cttz.i64(i64 %rest, i1 true)
  %u = trunc i64 %u.wide to i32
  %s.at = getelementptr double, ptr %s, i32 %u
  %value = load double, ptr %s.at
  %column.at = getelementptr ptr, ptr %columns, i32 %u
  %column = load ptr, ptr %column.at
  %into = getelementptr double, ptr %column, i64 %e
  store double %value, ptr %into
  %less = sub i64 %rest, 1
  %rest.next = and i64 %rest, %less
  br label %store
stored:
  %e.next = add i64 %e, 1
  br label %element
done:
  ret i32 0
}
)";

}  // namespace vams::be
