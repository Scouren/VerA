# Straight-line kernels

`vera --emit-zig` writes one device that serves every card. For the cards a
simulator evaluates millions of times, `vera --emit-zig --kernel SHAPE`
writes a second file: one vector body with no branch, no table and no loop,
specialised on a *shape* of card. BSIM4 with its charges and every partial
takes 84 ns a transistor there against 892 through `evalQ` (Sapphire Rapids,
one core, 8 points a vector).

## A shape

A shape is a few cards that take the same arm of every branch the card
decides, an n and a p device for example. The host prepares them (`derive`,
`setup`) and writes the shape file from the prepared `Model`s:

```zig
try contract.writeShape(Device, writer, units, .s, &.{ &nch, &pch });
```

`.s` is the terminal the other potentials are taken against. With `units`,
card values that are 0, 1 or -1 on every card are folded too, which removes
about a quarter of BSIM4's arithmetic and narrows the cards the kernel
serves; without, it serves every card with these flags.

## What the file declares

| Declaration | What it is |
|---|---|
| `unknowns` | the device unknown each kernel unknown is, ports first |
| `roots` | per device unknown, the one the shape's cards merge it into; 255 for one they hold at ground (`collapse_ground`), a terminal without self-heating among them: the kernel does not have it |
| `reference`, `floating` | the unknown whose row and column are not computed: minus the sum of the others' over `floating`, one bit per unknown |
| `currents`, `charges` | the unknowns whose current and charge are computed |
| `conductances`, `capacitances` | the partials computed, row and column |
| `latches` | the `Instance` fields a body of this shape, or a noise density, reads back at a later point; the device's others are left out, and with none there is no `accept` |
| `constant_count`, `setup(model, k)` | the card's table, and the program that fills it and answers whether the kernel is this card's |
| `limits` | whether `Kernel` has `limit` |
| `Kernel(W)` | the bodies at `W` points at once |

Each body is `fn (k, in, out, i)`: it reads elements `i` to `i + W` of the
columns `in` and writes them to `out`.

| Body | Inputs | Outputs |
|---|---|---|
| `transient` | unknowns, `$mfactor`, latches | currents, conductances, charges, capacitances |
| `static` | the same | currents, conductances |
| `values` | the same | currents, charges |
| `accept` | the same | the latches the point leaves once accepted |
| `limit` | the iterate, the previous point | the point to evaluate at (`$limit`) |

Noise, the cold start and operating-point variables stay with the device.

## What holds

- A point's bits do not depend on `W` or on its neighbours: `Kernel(1)` is
  the oracle of every other width.
- The numbers are `evalQ`'s to rounding, not to the bit: the arithmetic is
  reordered, divisors share a reciprocal, and `x * 0` is 0.
- `setup` returns false for a card any folded value or decision does not
  hold for. Such a card goes to another kernel, or to the device.
- A voltage that is not finite makes every current NaN.
- A `$fatal` or `$error` that the card alone decides is not in the bodies: a
  host asks the device once, when it finishes the card. One that a voltage
  decides is a refusal.
- A device or a shape with no straight line is refused with E0541, which
  names the construct. Nothing is approximated.
