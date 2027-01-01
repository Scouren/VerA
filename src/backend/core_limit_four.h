// The entry `limit` of --emit=core over four elements at a time (core.cpp), beside core_limit_entries.h, which has it for one, with branches where
// these choose. Value k of element j of an array of a point stands at [4 k + j]; `%args` has five numbers a call for each. The bits are those of one.
#pragma once
#include <string_view>

namespace vams::be {

inline constexpr std::string_view kCoreLimitFour = R"(
; ---- ngspice's clamps for four -------------------------------------------------------------------
define internal <4 x double> @core.four.pnjlim(<4 x double> %new, <4 x double> %old, <4 x double> %vt, <4 x double> %critical) {
entry:
  %step = fsub <4 x double> %new, %old
  %size = call <4 x double> @llvm.fabs.v4f64(<4 x double> %step)
  %two.vt = fadd <4 x double> %vt, %vt
  %above = fcmp ogt <4 x double> %new, %critical
  %far = fcmp ogt <4 x double> %size, %two.vt
  %damps = and <4 x i1> %above, %far
  %forward = fcmp ogt <4 x double> %old, zeroinitializer
  %negative = fcmp olt <4 x double> %new, zeroinitializer
  %turned = fneg <4 x double> %old
  %floor.forward = fsub <4 x double> %turned, ${four1}
  %twice = fmul <4 x double> ${four2}, %old
  %floor.reverse = fsub <4 x double> %twice, ${four1}
  %floor = select <4 x i1> %forward, <4 x double> %floor.forward, <4 x double> %floor.reverse
  %below = fcmp olt <4 x double> %new, %floor
  %clipped = and <4 x i1> %negative, %below
  %near = select <4 x i1> %clipped, <4 x double> %floor, <4 x double> %new
  %bits = bitcast <4 x i1> %damps to i4
  %none = icmp eq i4 %bits, 0
  br i1 %none, label %free, label %damp
free:
  ret <4 x double> %near
damp:
  %ratio = fdiv <4 x double> %new, %vt
  %arg = fdiv <4 x double> %step, %vt
  %up = fcmp ogt <4 x double> %arg, zeroinitializer
  %arg.up = fsub <4 x double> %arg, ${four2}
  %arg.down = fsub <4 x double> ${four2}, %arg
  %inside.forward = select <4 x i1> %up, <4 x double> %arg.up, <4 x double> %arg.down
  %inside = select <4 x i1> %forward, <4 x double> %inside.forward, <4 x double> %ratio
  %asked = select <4 x i1> %damps, <4 x double> %inside, <4 x double> ${four1}
  %log = call <4 x double> @vera_gm_log_v4(<4 x double> %asked)
  %junction = fmul <4 x double> %vt, %log
  %sum = fadd <4 x double> ${four2}, %log
  %change = fmul <4 x double> %vt, %sum
  %higher = fadd <4 x double> %old, %change
  %lower = fsub <4 x double> %old, %change
  %damped.forward = select <4 x i1> %up, <4 x double> %higher, <4 x double> %lower
  %damped = select <4 x i1> %forward, <4 x double> %damped.forward, <4 x double> %junction
  %limited = select <4 x i1> %damps, <4 x double> %damped, <4 x double> %near
  ret <4 x double> %limited
}

define internal <4 x double> @core.four.fetlim(<4 x double> %new, <4 x double> %old, <4 x double> %vto) {
  %over = fsub <4 x double> %old, %vto
  %over.twice = fmul <4 x double> ${four2}, %over
  %over.size = call <4 x double> @llvm.fabs.v4f64(<4 x double> %over.twice)
  %high = fadd <4 x double> %over.size, ${four2}
  %half = fdiv <4 x double> %high, ${four2}
  %low = fadd <4 x double> %half, ${four2}
  %deep = fadd <4 x double> %vto, ${four3.5}
  %step = fsub <4 x double> %new, %old
  %falls = fcmp ole <4 x double> %step, zeroinitializer
  %drop = fneg <4 x double> %step
  %on = fcmp oge <4 x double> %old, %vto
  %was.deep = fcmp oge <4 x double> %old, %deep
  ; it was on, and deep
  %stays.deep = fcmp oge <4 x double> %new, %deep
  %drops.far = fcmp ogt <4 x double> %drop, %low
  %least = fsub <4 x double> %old, %low
  %a = select <4 x i1> %drops.far, <4 x double> %least, <4 x double> %new
  %edge = fadd <4 x double> %vto, ${four2}
  %under = fcmp olt <4 x double> %new, %edge
  %b = select <4 x i1> %under, <4 x double> %edge, <4 x double> %new
  %ab = select <4 x i1> %stays.deep, <4 x double> %a, <4 x double> %b
  %rises.far = fcmp oge <4 x double> %step, %high
  %most = fadd <4 x double> %old, %high
  %c = select <4 x i1> %rises.far, <4 x double> %most, <4 x double> %new
  %deep.on = select <4 x i1> %falls, <4 x double> %ab, <4 x double> %c
  ; ... in the middle
  %bottom = fsub <4 x double> %vto, ${four0.5}
  %top = fadd <4 x double> %vto, ${four4}
  %under.bottom = fcmp olt <4 x double> %new, %bottom
  %over.top = fcmp ogt <4 x double> %new, %top
  %falling = select <4 x i1> %under.bottom, <4 x double> %bottom, <4 x double> %new
  %rising = select <4 x i1> %over.top, <4 x double> %top, <4 x double> %new
  %middle = select <4 x i1> %falls, <4 x double> %falling, <4 x double> %rising
  ; it was off
  %off.far = fcmp ogt <4 x double> %drop, %high
  %off.least = fsub <4 x double> %old, %high
  %e = select <4 x i1> %off.far, <4 x double> %off.least, <4 x double> %new
  %ceiling = fadd <4 x double> %vto, ${four0.5}
  %under.ceiling = fcmp ole <4 x double> %new, %ceiling
  %rise.far = fcmp ogt <4 x double> %step, %low
  %rise.most = fadd <4 x double> %old, %low
  %slow = select <4 x i1> %rise.far, <4 x double> %rise.most, <4 x double> %new
  %f = select <4 x i1> %under.ceiling, <4 x double> %slow, <4 x double> %ceiling
  %was.off = select <4 x i1> %falls, <4 x double> %e, <4 x double> %f
  %was.on = select <4 x i1> %was.deep, <4 x double> %deep.on, <4 x double> %middle
  %limited = select <4 x i1> %on, <4 x double> %was.on, <4 x double> %was.off
  ret <4 x double> %limited
}

define internal <4 x double> @core.four.limvds(<4 x double> %new, <4 x double> %old) alwaysinline {
  %large = fcmp oge <4 x double> %old, ${four3.5}
  %rises = fcmp ogt <4 x double> %new, %old
  %three = fmul <4 x double> ${four3}, %old
  %most = fadd <4 x double> %three, ${four2}
  %over = fcmp ogt <4 x double> %new, %most
  %up = select <4 x i1> %over, <4 x double> %most, <4 x double> %new
  %under = fcmp olt <4 x double> %new, ${four2}
  %down = select <4 x i1> %under, <4 x double> ${four2}, <4 x double> %new
  %a = select <4 x i1> %rises, <4 x double> %up, <4 x double> %down
  %over.four = fcmp ogt <4 x double> %new, ${four4}
  %four = select <4 x i1> %over.four, <4 x double> ${four4}, <4 x double> %new
  %under.half = fcmp olt <4 x double> %new, ${four-0.5}
  %half = select <4 x i1> %under.half, <4 x double> ${four-0.5}, <4 x double> %new
  %b = select <4 x i1> %rises, <4 x double> %four, <4 x double> %half
  %limited = select <4 x i1> %large, <4 x double> %a, <4 x double> %b
  ret <4 x double> %limited
}

define internal <4 x double> @core.four.steplim(<4 x double> %new, <4 x double> %old, <4 x double> %step) alwaysinline {
  %most = fadd <4 x double> %old, %step
  %least = fsub <4 x double> %old, %step
  %over = fcmp ogt <4 x double> %new, %most
  %under = fcmp olt <4 x double> %new, %least
  %a = select <4 x i1> %under, <4 x double> %least, <4 x double> %new
  %b = select <4 x i1> %over, <4 x double> %most, <4 x double> %a
  ret <4 x double> %b
}

; ---- a point of four ------------------------------------------------------------------------------
define internal <4 x double> @core.four.of(ptr %x, i32 %node) alwaysinline {
  %at = getelementptr <4 x double>, ptr %x, i32 %node
  %v = load <4 x double>, ptr %at, align 32
  ret <4 x double> %v
}
define internal void @core.four.set(ptr %x, i32 %node, <4 x i1> %where, <4 x double> %v) alwaysinline {
  %at = getelementptr <4 x double>, ptr %x, i32 %node
  %was = load <4 x double>, ptr %at, align 32
  %is = select <4 x i1> %where, <4 x double> %v, <4 x double> %was
  store <4 x double> %is, ptr %at, align 32
  ret void
}
define internal <4 x double> @core.four.argument(ptr %args, i32 %site, i32 %k) alwaysinline {
  %first = mul i32 %site, 5
  %at = add i32 %first, %k
  %v = call <4 x double> @core.four.of(ptr %args, i32 %at)
  ret <4 x double> %v
}
define internal <4 x double> @core.four.sign(<4 x double> %v) alwaysinline {
  %negative = fcmp olt <4 x double> %v, zeroinitializer
  %sign = select <4 x i1> %negative, <4 x double> ${four-1}, <4 x double> ${four1}
  ret <4 x double> %sign
}

define internal void @core.four.clamp(ptr %x, ptr %old, ptr %args, i32 %algorithm, i32 %first, i32 %second, i32 %site, i32 %sign.k, i64 %moved, double %direction) alwaysinline {
entry:
  %ran = call <4 x double> @core.four.argument(ptr %args, i32 %site, i32 0)
  %did = fcmp une <4 x double> %ran, zeroinitializer
  %x.first = call <4 x double> @core.four.of(ptr %x, i32 %first)
  %x.second = call <4 x double> @core.four.of(ptr %x, i32 %second)
  %v = fsub <4 x double> %x.first, %x.second
  %old.first = call <4 x double> @core.four.of(ptr %old, i32 %first)
  %old.second = call <4 x double> @core.four.of(ptr %old, i32 %second)
  %was = fsub <4 x double> %old.first, %old.second
  %sign.argument = call <4 x double> @core.four.argument(ptr %args, i32 %site, i32 %sign.k)
  %said = call <4 x double> @core.four.sign(<4 x double> %sign.argument)
  %backward = fcmp olt <4 x double> %was, zeroinitializer
  %forward = fcmp ogt <4 x double> %was, zeroinitializer
  %frame.a = select <4 x i1> %forward, <4 x double> ${four1}, <4 x double> %said
  %frame = select <4 x i1> %backward, <4 x double> ${four-1}, <4 x double> %frame.a
  %is.channel = icmp eq i32 %algorithm, 2
  %sign = select i1 %is.channel, <4 x double> %frame, <4 x double> %said
  %new.f = fmul <4 x double> %sign, %v
  %old.f = fmul <4 x double> %sign, %was
  %a = call <4 x double> @core.four.argument(ptr %args, i32 %site, i32 1)
  %b = call <4 x double> @core.four.argument(ptr %args, i32 %site, i32 2)
  switch i32 %algorithm, label %step [ i32 0, label %junction
                                       i32 1, label %gate
                                       i32 2, label %channel ]
junction:
  %vt = select <4 x i1> %did, <4 x double> %a, <4 x double> ${four1}
  %by.junction = call <4 x double> @core.four.pnjlim(<4 x double> %new.f, <4 x double> %old.f, <4 x double> %vt, <4 x double> %b)
  br label %move
gate:
  %by.gate = call <4 x double> @core.four.fetlim(<4 x double> %new.f, <4 x double> %old.f, <4 x double> %a)
  br label %move
channel:
  %by.channel = call <4 x double> @core.four.limvds(<4 x double> %new.f, <4 x double> %old.f)
  br label %move
step:
  %by.step = call <4 x double> @core.four.steplim(<4 x double> %new.f, <4 x double> %old.f, <4 x double> %a)
  br label %move
move:
  %limited.f = phi <4 x double> [ %by.junction, %junction ], [ %by.gate, %gate ], [ %by.channel, %channel ], [ %by.step, %step ]
  %limited = fmul <4 x double> %sign, %limited.f
  %change.v = fsub <4 x double> %limited, %v
  %direction.one = insertelement <4 x double> poison, double %direction, i32 0
  %direction.four = shufflevector <4 x double> %direction.one, <4 x double> poison, <4 x i32> zeroinitializer
  %change = fmul <4 x double> %direction.four, %change.v
  br label %node
node:
  %rest = phi i64 [ %moved, %move ], [ %rest.next, %one ]
  %more = icmp ne i64 %rest, 0
  br i1 %more, label %one, label %done
one:
  %u.wide = call i64 @llvm.cttz.i64(i64 %rest, i1 true)
  %u = trunc i64 %u.wide to i32
  %node.was = call <4 x double> @core.four.of(ptr %x, i32 %u)
  %node.is = fadd <4 x double> %node.was, %change
  call void @core.four.set(ptr %x, i32 %u, <4 x i1> %did, <4 x double> %node.is)
  %less = sub i64 %rest, 1
  %rest.next = and i64 %rest, %less
  br label %node
done:
  ret void
}

define internal void @core.four.ladder(ptr %x, ptr %old, ptr %args, i32 %gate, i32 %source, i32 %drain, i32 %source.site, i32 %drain.site, i32 %channel.site, i32 %leg.sign, i32 %channel.sign) alwaysinline {
  %ran = call <4 x double> @core.four.argument(ptr %args, i32 %source.site, i32 0)
  %did = fcmp une <4 x double> %ran, zeroinitializer
  %frame.argument = call <4 x double> @core.four.argument(ptr %args, i32 %channel.site, i32 %channel.sign)
  %frame = call <4 x double> @core.four.sign(<4 x double> %frame.argument)
  %old.gate = call <4 x double> @core.four.of(ptr %old, i32 %gate)
  %old.source = call <4 x double> @core.four.of(ptr %old, i32 %source)
  %old.drain = call <4 x double> @core.four.of(ptr %old, i32 %drain)
  %x.gate = call <4 x double> @core.four.of(ptr %x, i32 %gate)
  %x.source = call <4 x double> @core.four.of(ptr %x, i32 %source)
  %x.drain = call <4 x double> @core.four.of(ptr %x, i32 %drain)
  %channel.was = fsub <4 x double> %old.drain, %old.source
  %channel.was.f = fmul <4 x double> %frame, %channel.was
  %normal = fcmp oge <4 x double> %channel.was.f, zeroinitializer
  %turn = select <4 x i1> %normal, <4 x double> ${four1}, <4 x double> ${four-1}
  %x.lead = select <4 x i1> %normal, <4 x double> %x.source, <4 x double> %x.drain
  %old.lead = select <4 x i1> %normal, <4 x double> %old.source, <4 x double> %old.drain
  %v = fsub <4 x double> %x.gate, %x.lead
  %was = fsub <4 x double> %old.gate, %old.lead
  %sign.source = call <4 x double> @core.four.argument(ptr %args, i32 %source.site, i32 %leg.sign)
  %sign.drain = call <4 x double> @core.four.argument(ptr %args, i32 %drain.site, i32 %leg.sign)
  %sign.argument = select <4 x i1> %normal, <4 x double> %sign.source, <4 x double> %sign.drain
  %sign = call <4 x double> @core.four.sign(<4 x double> %sign.argument)
  %vto.source = call <4 x double> @core.four.argument(ptr %args, i32 %source.site, i32 1)
  %vto.drain = call <4 x double> @core.four.argument(ptr %args, i32 %drain.site, i32 1)
  %vto = select <4 x i1> %normal, <4 x double> %vto.source, <4 x double> %vto.drain
  %v.f = fmul <4 x double> %sign, %v
  %was.f = fmul <4 x double> %sign, %was
  %limited.f = call <4 x double> @core.four.fetlim(<4 x double> %v.f, <4 x double> %was.f, <4 x double> %vto)
  %limited = fmul <4 x double> %sign, %limited.f
  %change = fsub <4 x double> %limited, %v
  %back = fneg <4 x double> %change
  %lead.is = fadd <4 x double> %x.lead, %back
  %source.is = select <4 x i1> %normal, <4 x double> %lead.is, <4 x double> %x.source
  %drain.is = select <4 x i1> %normal, <4 x double> %x.drain, <4 x double> %lead.is
  %channel = fsub <4 x double> %drain.is, %source.is
  %own = fmul <4 x double> %turn, %frame
  %channel.f = fmul <4 x double> %own, %channel
  %channel.old.f = fmul <4 x double> %own, %channel.was
  %channel.limited.f = call <4 x double> @core.four.limvds(<4 x double> %channel.f, <4 x double> %channel.old.f)
  %channel.limited = fmul <4 x double> %own, %channel.limited.f
  %channel.change = fsub <4 x double> %channel.limited, %channel
  %follow.change = fmul <4 x double> %turn, %channel.change
  %follow = select <4 x i1> %normal, <4 x double> %drain.is, <4 x double> %source.is
  %follow.is = fadd <4 x double> %follow, %follow.change
  %source.end = select <4 x i1> %normal, <4 x double> %source.is, <4 x double> %follow.is
  %drain.end = select <4 x i1> %normal, <4 x double> %follow.is, <4 x double> %drain.is
  call void @core.four.set(ptr %x, i32 %source, <4 x i1> %did, <4 x double> %source.end)
  call void @core.four.set(ptr %x, i32 %drain, <4 x i1> %did, <4 x double> %drain.end)
  ret void
}

define internal void @core.four.rung(ptr %x, ptr %cur, ptr %old, ptr %args, i32 %bulk, i32 %source, i32 %drain, i32 %source.site, i32 %drain.site, i32 %channel.site, i32 %leg.sign, i32 %channel.sign) alwaysinline {
  %ran = call <4 x double> @core.four.argument(ptr %args, i32 %source.site, i32 0)
  %did = fcmp une <4 x double> %ran, zeroinitializer
  %frame.argument = call <4 x double> @core.four.argument(ptr %args, i32 %channel.site, i32 %channel.sign)
  %frame = call <4 x double> @core.four.sign(<4 x double> %frame.argument)
  %x.source = call <4 x double> @core.four.of(ptr %x, i32 %source)
  %x.drain = call <4 x double> @core.four.of(ptr %x, i32 %drain)
  %channel = fsub <4 x double> %x.drain, %x.source
  %channel.f = fmul <4 x double> %frame, %channel
  %normal = fcmp oge <4 x double> %channel.f, zeroinitializer
  %cur.bulk = call <4 x double> @core.four.of(ptr %cur, i32 %bulk)
  %cur.source = call <4 x double> @core.four.of(ptr %cur, i32 %source)
  %cur.drain = call <4 x double> @core.four.of(ptr %cur, i32 %drain)
  %cur.lead = select <4 x i1> %normal, <4 x double> %cur.source, <4 x double> %cur.drain
  %v = fsub <4 x double> %cur.bulk, %cur.lead
  %old.bulk = call <4 x double> @core.four.of(ptr %old, i32 %bulk)
  %old.source = call <4 x double> @core.four.of(ptr %old, i32 %source)
  %old.drain = call <4 x double> @core.four.of(ptr %old, i32 %drain)
  %old.lead = select <4 x i1> %normal, <4 x double> %old.source, <4 x double> %old.drain
  %was = fsub <4 x double> %old.bulk, %old.lead
  %sign.source = call <4 x double> @core.four.argument(ptr %args, i32 %source.site, i32 %leg.sign)
  %sign.drain = call <4 x double> @core.four.argument(ptr %args, i32 %drain.site, i32 %leg.sign)
  %sign.argument = select <4 x i1> %normal, <4 x double> %sign.source, <4 x double> %sign.drain
  %sign = call <4 x double> @core.four.sign(<4 x double> %sign.argument)
  %vt.source = call <4 x double> @core.four.argument(ptr %args, i32 %source.site, i32 1)
  %vt.drain = call <4 x double> @core.four.argument(ptr %args, i32 %drain.site, i32 1)
  %vt.given = select <4 x i1> %normal, <4 x double> %vt.source, <4 x double> %vt.drain
  %vt = select <4 x i1> %did, <4 x double> %vt.given, <4 x double> ${four1}
  %critical.source = call <4 x double> @core.four.argument(ptr %args, i32 %source.site, i32 2)
  %critical.drain = call <4 x double> @core.four.argument(ptr %args, i32 %drain.site, i32 2)
  %critical = select <4 x i1> %normal, <4 x double> %critical.source, <4 x double> %critical.drain
  %v.f = fmul <4 x double> %sign, %v
  %was.f = fmul <4 x double> %sign, %was
  %limited.f = call <4 x double> @core.four.pnjlim(<4 x double> %v.f, <4 x double> %was.f, <4 x double> %vt, <4 x double> %critical)
  %limited = fmul <4 x double> %sign, %limited.f
  %below = select <4 x i1> %normal, <4 x double> %x.source, <4 x double> %x.drain
  %is = fadd <4 x double> %below, %limited
  call void @core.four.set(ptr %x, i32 %bulk, <4 x i1> %did, <4 x double> %is)
  ret void
}

; Elements first up to end, a multiple of four of them, at least one.
define internal i32 @core.limit.fours(ptr %chunk, i64 %first, i64 %end) {
entry:
  %fields = alloca [${fieldRoom} x <4 x double>], align 32
  %nodes = alloca [${nodes} x <4 x double>], align 32
  %state = alloca [${cells} x <4 x double>], align 32
  %next = alloca [${cells} x <4 x double>], align 32
  %out = alloca [${room} x <4 x double>], align 32
  %statuses = alloca <4 x double>, align 32
  %args = alloca [${limitArguments} x <4 x double>], align 32
  %cur = alloca [${points} x <4 x double>], align 32
  %old = alloca [${points} x <4 x double>], align 32
  %x = alloca [${points} x <4 x double>], align 32
  call void @llvm.memset.p0.i64(ptr align 32 %nodes, i8 0, i64 ${fourNodesBytes}, i1 false)
  call void @llvm.memset.p0.i64(ptr align 32 %cur, i8 0, i64 ${fourPointsBytes}, i1 false)
  call void @llvm.memset.p0.i64(ptr align 32 %old, i8 0, i64 ${fourPointsBytes}, i1 false)
  %outputs.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 1
  %card.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 2
  %now = load ptr, ptr %chunk
  %columns = load ptr, ptr %outputs.at
  %card = load ptr, ptr %card.at
  %cache = getelementptr double, ptr %card, i32 ${cache}
  %T.at = getelementptr double, ptr %card, i32 ${temperature}
  %T = load double, ptr %T.at
  %inputs = getelementptr ptr, ptr %now, i32 ${unknowns}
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
  br label %copy
copy:
  %u = phi i32 [ 0, %element ], [ %u.next, %copy ]
  %now.column.at = getelementptr ptr, ptr %now, i32 %u
  %now.column = load ptr, ptr %now.column.at
  %now.at = getelementptr double, ptr %now.column, i64 %e
  %now.value = load <4 x double>, ptr %now.at, align 8
  %was.column.at = getelementptr ptr, ptr %inputs, i32 %u
  %was.column = load ptr, ptr %was.column.at
  %was.at = getelementptr double, ptr %was.column, i64 %e
  %was.value = load <4 x double>, ptr %was.at, align 8
  %cur.at = getelementptr <4 x double>, ptr %cur, i32 %u
  store <4 x double> %now.value, ptr %cur.at, align 32
  %old.at = getelementptr <4 x double>, ptr %old, i32 %u
  store <4 x double> %was.value, ptr %old.at, align 32
  %node.at = getelementptr i32, ptr @core.nodeOf, i32 %u
  %node = load i32, ptr %node.at
  %nodes.at = getelementptr <4 x double>, ptr %nodes, i32 %node
  store <4 x double> %was.value, ptr %nodes.at, align 32
  %u.next = add i32 %u, 1
  %u.more = icmp ult i32 %u.next, ${unknowns}
  br i1 %u.more, label %copy, label %evaluate
evaluate:
  ; the arguments are those of the point before
  %m.column.at = getelementptr ptr, ptr %inputs, i32 ${unknowns}
  %m.column = load ptr, ptr %m.column.at
  %m.value.at = getelementptr double, ptr %m.column, i64 %e
  %m.given = load <4 x double>, ptr %m.value.at, align 8
  store <4 x double> %m.given, ptr %fields, align 32
  %static.at = getelementptr <4 x double>, ptr %fields, i32 2
  store <4 x double> ${four1}, ptr %static.at, align 32
${fourFieldSteps}  call void @llvm.memset.p0.i64(ptr align 32 %args, i8 0, i64 ${fourArgumentsBytes}, i1 false)
  %conductance = getelementptr <4 x double>, ptr %out, i32 ${nodes}
  %status = call i32 @model_four_limits(ptr %nodes, ptr %card, ptr %cache, double %T, ptr %out, ptr null, ptr %conductance, ptr null, ptr %state, ptr %next, ptr %fields, ptr %statuses, ptr %args) alwaysinline
  call void @llvm.memcpy.p0.p0.i64(ptr align 32 %x, ptr align 32 %cur, i64 ${fourPointsBytes}, i1 false)
${fourLimitSteps}  br label %store
store:
  %o = phi i32 [ 0, %evaluate ], [ %o.next, %store ]
  %moved = phi <4 x i1> [ zeroinitializer, %evaluate ], [ %moved.next, %store ]
  %x.at = getelementptr <4 x double>, ptr %x, i32 %o
  %value = load <4 x double>, ptr %x.at, align 32
  %from.at = getelementptr <4 x double>, ptr %cur, i32 %o
  %from = load <4 x double>, ptr %from.at, align 32
  %differs = fcmp une <4 x double> %value, %from
  %moved.next = or <4 x i1> %moved, %differs
  %column.at = getelementptr ptr, ptr %columns, i32 %o
  %column = load ptr, ptr %column.at
  %into = getelementptr double, ptr %column, i64 %e
  store <4 x double> %value, ptr %into, align 8
  %o.next = add i32 %o, 1
  %o.more = icmp ult i32 %o.next, ${unknowns}
  br i1 %o.more, label %store, label %stored
stored:
  %moved.bits = bitcast <4 x i1> %moved.next to i4
  %moved.any = icmp ne i4 %moved.bits, 0
  %limited = select i1 %moved.any, i32 4, i32 0
  %flags.next = or i32 %flags, %limited
  %e.next = add i64 %e, 4
  %going = icmp ult i64 %e.next, %end
  br i1 %going, label %element, label %done
done:
  ret i32 %flags.next
}
define i32 @${symbol}limit(ptr %chunk) {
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
  %flags.fours = call i32 @core.limit.fours(ptr %chunk, i64 %first, i64 %rest)
  %done = icmp eq i64 %rest, %end
  br i1 %done, label %all, label %ones
all:
  ret i32 %flags.fours
ones:
  %flags = phi i32 [ 0, %entry ], [ %flags.fours, %fours ]
  %flags.ones = call i32 @core.limit(ptr %chunk, i64 %rest)
  %both = or i32 %flags, %flags.ones
  ret i32 %both
}
)";

inline constexpr std::string_view kCoreLimitOne = R"(
define i32 @${symbol}limit(ptr %chunk) {
  %first.at = getelementptr %core.chunk, ptr %chunk, i32 0, i32 3
  %first = load i64, ptr %first.at
  %flags = call i32 @core.limit(ptr %chunk, i64 %first)
  ret i32 %flags
}
)";

}  // namespace vams::be
