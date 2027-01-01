/* What a device of `vera --emit=core` exports, interface version 14; docs/core.md says what every entry promises. The
 * circuit simulator that reads it has the same in Zig (its docs/model_abi.h is the C face of version 13). Numbers in,
 * numbers out: no entry allocates, prints, reads a file or writes a global; any number of threads may call each. */
#ifndef VAMS_CORE_H
#define VAMS_CORE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VAMS_CORE_VERSION 14u
/* vera_v14_<model>__<entry>, for instance vera_v14_diode__linearize */
#define VAMS_CORE_SYMBOL(model, entry) vera_v14_##model##__##entry
#define VAMS_CORE_NO_ROW 255u

/* what the entries of a card answer */
enum {
  VAMS_CORE_OK = 0,
  VAMS_CORE_UNKNOWN = 1,        /* no parameter of this name */
  VAMS_CORE_NOT_AN_INTEGER = 2, /* a fraction, or beyond 32 bits, for an integer */
  VAMS_CORE_OUT_OF_RANGE = 4,   /* outside a declared range, or a card the model stops at ($fatal, $error) */
  VAMS_CORE_NOT_REAL = 5,       /* an integer parameter, asked for as a real one */
  VAMS_CORE_STRUCTURE = 6       /* a value the structure depends on: another library (VerA --param) */
};
/* the flags an evaluation returns, of all its elements */
/* (1 was: an output is not finite. No entry looks for that: it took small devices a fifth of their time) */
#define VAMS_CORE_FATAL 2u      /* $fatal, or an evaluation that could not be completed: its outputs are NaN */
#define VAMS_CORE_LIMITED 4u    /* a point was limited */
#define VAMS_CORE_FINISH 8u     /* $finish or $stop */

enum { VAMS_CORE_F = 0, VAMS_CORE_G = 1, VAMS_CORE_Q = 2, VAMS_CORE_C = 3 };
/* f: current leaving `row`; g: its partial by `column`; q: the charge of site `row`; c: its partial */
typedef struct vams_core_output {
  uint8_t plane, row, column;
} vams_core_output;
typedef struct vams_core_stamp {
  uint8_t site, row, minus; /* the charge of `site` enters `row`, negated with `minus` */
} vams_core_stamp;
typedef struct vams_core_generator {
  const char* name;
  uint8_t row, return_row, flicker, first; /* first: the first generator of the same source */
} vams_core_generator;

typedef struct vams_core_layout {
  uint32_t version, layout_bytes, chunk_bytes;
  const char* name;
  uint8_t unknown_count, terminal_count, row_count, site_count, field_count, generator_count, omitted_count;
  uint8_t limits, limits_by_card, constant;
  uint8_t reference;
  uint8_t
      return_row; /* the unknown that most of the source's contributions of a charge name second, I(g, s) <+ ddt(...), before a
                         card merges any; VAMS_CORE_NO_ROW: none does, or two have the most */
  uint64_t floating;
  uint64_t coupling[4];
  uint64_t flows, seeds;
  uint32_t word_count, state_count;
  uint8_t bounding_states[3];
  uint32_t linearize_count, q_stamp_count;
  uint32_t
      prepared_words; /* a card after `prepare`: word_count + 1 + what it writes. The word between is the caller's */
  const vams_core_output* outputs;
  const vams_core_stamp* q_stamps;
  const vams_core_generator* generators;
  const char* const* omitted; /* the names of the noise sources that no entry gives: tables over frequency */
  const double* field_defaults;
  const char* const* field_names;
  const double* state_defaults;
} vams_core_layout;

/* Elements first up to end of a batch's columns. */
typedef struct vams_core_chunk {
  const double* const* inputs;
  double* const* outputs;
  const double* card;
  size_t first, end;
  uint32_t width;
  const double* const* iterate; /* or null: the currents are carried to this point, f + g (iterate - x) */
  const uint16_t* places;       /* or null: per output the column it is added into */
  const double* mixed;
} vams_core_chunk;

/* Every instance of a kernel at the steps of a window, `lanes` steps side by side: what `window` limits, evaluates and carries to
 * the iterate, whatever the instances' cards. Instance i's value v lies at row v * instances + i of the kernel's rows of an array.
 * On a graphics card the pointers are into its global memory. */
typedef struct vams_core_window_args {
  double* x;              /* unknowns by row, `slots` planes of a row side by side; step `lane` stands in plane slot[lane] */
  double* last;           /* the points last evaluated, by first_point's rows and planes as x: where a limit starts from, */
  const uint32_t* slot;   /* but for a step whose seed names a plane of x */
  const uint32_t* seed;   /* VAMS_CORE_NO_SEED: none */
  uint32_t* limited;      /* 1 for a step with an instance evaluated elsewhere than at its iterate */
  double* cells;          /* at the iterate, `lanes` side by side: by first_cell's rows the currents, then the charges; */
  float* partials;        /* by first_partial's the conductances, then the capacitances, in the kernel's order each */
  const uint32_t* rows;   /* the row of x of each terminal, by first_point's rows */
  const double* multiplier;
  const uint32_t* card;   /* per instance: which table */
  const double* tables;   /* a kernel's table (`admit`) a card */
  uint32_t first_point, first_cell, first_partial, instances, lanes;
  uint32_t live;          /* the steps in the window now */
  uint32_t slots;
} vams_core_window_args;
#define VAMS_CORE_NO_SEED 0xffffffffu
#define VAMS_CORE_WINDOW_GROUP 128u /* threads a group of the entry of a graphics card's image, and never more */

typedef void vams_core_initialize(double* card);
typedef uint8_t vams_core_set(double* card, const char* name, size_t length,
                              double value); /* set, set_simparam, instance */
typedef uint8_t vams_core_finish(double* card);
/* What the card decides of the whole model's evaluations, into card[word_count + 1 ..], where a kernel has its table: before `linearize`,
 * `linearize_static`, `accept` and `limit` of the model. A card that kernels alone read needs neither the call nor the words;
 * nor do `finish`, `collapse`, `dc_pattern`, `seed` and `noise`. After `set` and `set_simparam` (gmin, the temperature): `finish`
 * and `prepare` again. */
typedef void vams_core_prepare(double* card);
/* --values, an object of its own: the output variables of the source that state a unit, as it spells them, and an evaluation that
 * writes them, a column each, from the inputs of `linearize`. A value in A, S, A/V, mho, C, coul, F or W is that of all `mfactor`
 * devices. The card needs no `prepare`. */
typedef struct vams_core_names {
  uint32_t count;
  const char* const* list;
} vams_core_names;
typedef uint8_t vams_core_value(const double* card, const char* name, size_t length, double* into);
typedef uint64_t vams_core_collapse(const double* card, uint8_t* roots);
/* A kernel's (--shape), beside its layout, its evaluations and dc_pattern. `example`: a finished card it was made for, the
 * model's words. `admit`: whether it is the card's kernel, and its table; an evaluation finds the table one word behind the card. */
typedef uint8_t vams_core_example(double* card);
typedef bool vams_core_admit(const double* card, double* table);
/* Instance element / lanes at step element % lanes. For a kernel without state and without an unknown of its own; else it traps. */
typedef void vams_core_window(const vams_core_window_args* args, size_t element);
typedef void vams_core_dc_pattern(const double* card, uint64_t* rows);
typedef uint32_t vams_core_evaluate(
    const vams_core_chunk* chunk); /* linearize, linearize_static, seed, limit, accept, noise */

#ifdef __cplusplus
}
#endif
#endif
