/* What a device of `vera --emit=core` exports, interface version 15; docs/core.md says what every entry promises. The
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

#define VAMS_CORE_VERSION 15u
/* vera_v15_<model>__<entry>, for instance vera_v15_diode__linearize */
#define VAMS_CORE_SYMBOL(model, entry) vera_v15_##model##__##entry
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
#define VAMS_CORE_LIMITED \
  4u /* a point was limited, or the model says that this iterate is no solution ($discontinuity(-1)) */
#define VAMS_CORE_FINISH 8u     /* $finish or $stop */

enum { VAMS_CORE_F = 0, VAMS_CORE_G = 1, VAMS_CORE_Q = 2, VAMS_CORE_C = 3 };
/* f: current leaving `row`; g: its partial by `column`; q: the charge of site `row`; c: its partial */
typedef struct vams_core_output {
  uint8_t plane, row, column;
} vams_core_output;
typedef struct vams_core_stamp {
  uint8_t site, row, minus; /* the charge of `site` enters `row`, negated with `minus` */
} vams_core_stamp;
/* How a generator's density goes with the frequency: not at all; as 1 over the frequency to its exponent; through the knots of a table
 * (`noise_knots`), by straight lines or by straight lines between the logarithms. */
enum { VAMS_CORE_WHITE = 0, VAMS_CORE_FLICKER = 1, VAMS_CORE_TABLE = 2, VAMS_CORE_TABLE_LOG = 3 };
typedef struct vams_core_generator {
  const char* name;
  uint8_t row, return_row, kind, first; /* first: the first generator of the same source */
} vams_core_generator;

/* What a column of `watch` is (docs/core.md, "Events"). */
enum {
  VAMS_CORE_LEVEL =
      0, /* below 0: not yet. The step has to end where it reaches 0 from below; -infinity: nothing to come */
  VAMS_CORE_TIME_TOLERANCE = 1,  /* of the level `site`, seconds, */
  VAMS_CORE_VALUE_TOLERANCE = 2, /* ... of its value; 0: the source names none. No such column: nor does it */
  VAMS_CORE_UNTIL = 3,           /* the next time at which the model wants a point, after this one; infinity: none */
  VAMS_CORE_LONGEST = 4,         /* the longest next step; infinity: any */
  VAMS_CORE_DELAYED = 5,         /* what goes into the delay line `site`, */
  VAMS_CORE_DELAY = 6            /* ... and for how long, seconds */
};
typedef struct vams_core_watch {
  uint8_t kind, site; /* 255: of no site */
} vams_core_watch;
/* A delay line: an unknown y with the row y - $delayed - $ahead * input. Of the two fields the simulator writes what the input was
 * `delay` ago, as far as accepted points say it, and the share of the present one. */
typedef struct vams_core_delay {
  uint8_t unknown, delayed, ahead; /* the two: of field_names */
  uint8_t input, delay;            /* columns of `watch` */
} vams_core_delay;

typedef struct vams_core_layout {
  uint32_t version, layout_bytes, chunk_bytes;
  const char* name;
  uint8_t unknown_count, terminal_count, row_count, site_count, field_count, generator_count, omitted_count;
  uint8_t limits;
  uint8_t
      copies; /* 1: one device with an mfactor of m is m devices side by side, their inner unknowns too, in all but `values` and `say`, where an
                     output variable or a text may read $mfactor; 0: the model reads it for more */
  uint8_t constant;
  uint8_t reference;
  uint8_t
      return_row; /* the unknown that most of the source's contributions of a charge name second, I(g, s) <+ ddt(...), before a
                         card merges any; VAMS_CORE_NO_ROW: none does, or two have the most */
  uint64_t floating;
  uint64_t coupling[4];
  uint64_t flows, seeds;
  uint32_t word_count, state_count;
  uint8_t bounding_states[3];
  uint8_t
      remembers; /* 0: no state; 1: no output of `linearize` reads one; 2: charges alone do; 3: a current does, or nobody can say */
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
  const char* const* unknown_names;
  const vams_core_watch* watches;
  const vams_core_delay* delays;
  uint32_t
      jumped; /* the state that is 1 after an `accept` in which an event happened, else 0; VAMS_CORE_NO_STATE: no events */
  uint8_t watch_count, delay_count;
  uint8_t
      no_small_signal; /* 1: a filter in z (zi_*), whose answer by frequency nothing here says: no .ac, .noise or the like with it */
  uint8_t
      rejects; /* 1: an evaluation can return VAMS_CORE_LIMITED, since the source calls $discontinuity(-1). Who does not look takes an
                      iterate for a solution that is none. The word is one for the chunk */
} vams_core_layout;
#define VAMS_CORE_NO_STATE 0xffffffffu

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
/* --messages, an object of its own as well: what the source prints ($strobe, $display, $write, $monitor, $debug, $info, $warning, $error,
 * $fatal), and $finish and $stop. `messages`: a statement each. `format`: what it prints as the source has it, every constant string in it already, for the
 * numbers alone, and every field has its width, but for `%0d` and its kind (no blanks); `%%` is a percent sign, `%m` and `%l` the
 * instance's name and its cell. `kinds`: per number 0 for a real one, else the bits of the integer (32 for an `integer`), which `%h`, `%o` and
 * `%b` show of a negative one; with VAMS_CORE_TIME beside them it is the time. A line ends behind each but a $write. */
enum {
  VAMS_CORE_DISPLAY = 0,
  VAMS_CORE_WRITE = 1,
  VAMS_CORE_STROBE = 2,
  VAMS_CORE_MONITOR = 3, /* to be printed if its numbers, but for the time, are not what they were (LRM 9.4.1) */
  VAMS_CORE_DEBUG = 4,
  VAMS_CORE_INFO = 5,
  VAMS_CORE_WARNING = 6,
  VAMS_CORE_ERROR = 7,
  VAMS_CORE_FATAL_TEXT = 8,
  VAMS_CORE_FINISH_TEXT =
      9, /* $finish, $stop: no text, but the number that says what to print of the end, if the source gives one */
  VAMS_CORE_STOP_TEXT = 10 /* ... (LRM table 9-25: 0 nothing, 1, which stands for none, the time and the place) */
};
#define VAMS_CORE_TIME 128u
#define VAMS_CORE_ONCE 1u /* to be printed at the first accepted point alone: the device does not know which that is */
#define VAMS_CORE_INITIAL 2u /* it stands in an `analog initial`: the place is the initialization, not a time */
typedef struct vams_core_message {
  const char* format;
  const uint8_t* kinds;
  uint8_t task, count; /* ... of the numbers */
  uint8_t when;        /* VAMS_CORE_ONCE, VAMS_CORE_INITIAL */
} vams_core_message;
typedef struct vams_core_messages {
  uint32_t count;
  const vams_core_message* list;
} vams_core_messages;
/* The inputs of `accept`, at a point that is accepted: a record per statement that is reached, in their order, all doubles: the element, the
 * statement, its numbers. How many doubles there are; more than `room`: the records that did not fit are left out, ask again.
 * The card needs no `prepare`. */
typedef uint64_t vams_core_say(const vams_core_chunk* chunk, double* records, uint64_t room);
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
    const vams_core_chunk*
        chunk); /* linearize, linearize_static, seed, limit, accept, noise, watch (where watch_count is not 0) */
/* Of a model with a generator of a table: its knots with this finished card, the frequency and the density of each, ascending, into `pairs`
 * (or null), and how many knots there are. `noise` gives the factor of all of them. Below the first knot and above the last one their
 * densities stand; on a stretch with a density of 0 at one end a VAMS_CORE_TABLE_LOG goes in a straight line, too. */
typedef uint32_t vams_core_noise_knots(const double* card, uint32_t generator, double* pairs);

/* The digital half of a mixed design, or a Verilog design (--digital, an object of its own; docs/core-mixed.md says what each call
 * promises). Its names are vera_v16_<name>__digital (the record), __open, __turn and __close, and it links with libvamscore.a. */
#define VAMS_CORE_DIGITAL_VERSION 16u
#define VAMS_CORE_DIGITAL_SYMBOL(model, entry) vera_v16_##model##__##entry
/* what an entry of `in` and `out` is */
enum {
  VAMS_CORE_TURN_NUMBER = 0,
  VAMS_CORE_TURN_BIT = 1, /* 0, 1, 2 for z, 3 for x */
  VAMS_CORE_TURN_VALUE =
      2, /* up to 32 bits of a vector as a signed number, those its name has: 1 where the bit is 1 or x ... */
  VAMS_CORE_TURN_UNKNOWN = 3 /* ... and 1 where it is x or z */
};
/* vams_core_turn.flags */
enum {
  VAMS_CORE_TURN_CHANGED =
      1, /* solve this time again with `out`, accept from the state before the point, and call again */
  VAMS_CORE_TURN_KEEP = 2, /* ... but the states `kept` go on from this round */
  VAMS_CORE_TURN_FINISH = 4,
  VAMS_CORE_TURN_STOP = 8,
  VAMS_CORE_TURN_FAILED = 16
};
/* A record of vams_core_turn.text: one of these, how many bytes follow (both uint32_t, at any address), and the bytes. */
enum { VAMS_CORE_TURN_PRINTED = 0, VAMS_CORE_TURN_TOLD = 1 /* an error or a warning of the run */ };
typedef struct vams_core_digital {
  uint32_t version, bytes;
  double tick; /* seconds */
  uint32_t in_count, out_count;
  const char *const *in_names, *const *out_names;
  const uint8_t *in_kinds, *out_kinds;
  const uint32_t* in_states;  /* of a mixed design: in[k] is this state of the device after `accept`; null: pins */
  const uint32_t* out_fields; /* ... out[k] goes into this field */
  uint32_t kept_count, carried_count;
  const uint32_t *kept, *carried; /* states of the device */
  uint32_t no_value;       /* the state that is 1 after an `accept` whose solution used x or z, or VAMS_CORE_NO_STATE */
  uint32_t instance_bytes; /* roughly */
  const void* program;     /* the library's: the design, */
  const uint32_t* places;  /* and of each pin, those of `in` first, its declaration and its bit */
} vams_core_digital;
typedef struct vams_core_turn {
  double time; /* of the accepted point, seconds */
  const double* in;
  double* out;
  double next; /* when something digital happens next; infinity: nothing will */
  uint32_t flags;
  uint32_t text_bytes;
  const char* text; /* records, until the next call for this instance */
} vams_core_turn;
typedef void* vams_core_open(const char* path); /* null: no memory */
typedef void vams_core_turns(void* instance, vams_core_turn* turn);
typedef void vams_core_close(void* instance);
/* What these three do for the record `digital` (libvamscore.a). */
void* vams_turn_open(const vams_core_digital* digital, const char* path);
void vams_turn(void* instance, vams_core_turn* turn);
void vams_turn_close(void* instance);
#ifdef __cplusplus
}
#endif
#endif
