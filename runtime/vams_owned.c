/* What instances share, and have outside themselves (vams_owned.h, and vams_dev_owned of vams_device.h).
 * Two hash tables under one lock, which is held for a few loads and stores: the blocks by their contents, the
 * instances' records by the 512 bytes their place begins in. Start at vams_dev_own and vams_dev_block_share. */
#include "vams_owned.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "vams_pool.h"

struct vams_dev_shared {
  struct vams_dev_shared* next;
  struct vams_dev_shared* card; /* the block this one points to, and holds */
  const vams_model* m;
  uint64_t hash;
  uint32_t refs, size;
  void* recipe; /* vams_dev_block_remember; or null */
  uint64_t recipe_hash;
  uint32_t recipe_size;
  /* the bytes follow, at SHARED_HEAD */
};
enum { SHARED_HEAD = 64, PLACE_SHIFT = 9, RECIPES = 1024 };
_Static_assert(sizeof(struct vams_dev_shared) <= SHARED_HEAD, "the bytes of a block begin behind its head");
typedef struct vams_dev_part {
  struct vams_dev_part* next;
  double align;
} vams_dev_part;
static struct {
  atomic_flag lock;
  vams_dev_shared** blocks;
  vams_dev_owned** places;
  size_t block_slots, num_blocks, place_slots, num_places;
  uint32_t longest; /* place, in bytes */
  /* by the hash of its recipe: the last block for each slot. One that another pushed out is still found by its contents. */
  vams_dev_shared* made[RECIPES];
} pooled = {.lock = ATOMIC_FLAG_INIT};
static void pooled_lock(void) {
  while (atomic_flag_test_and_set_explicit(&pooled.lock, memory_order_acquire)) vams_pool_relax();
}
static void pooled_unlock(void) {
  atomic_flag_clear_explicit(&pooled.lock, memory_order_release);
}
static size_t place_slot(uintptr_t granule) {
  return (size_t)((uint64_t)granule * 0x9e3779b97f4a7c15ull >> 20) & (pooled.place_slots - 1);
}
static uint64_t mix(uint64_t h, uint64_t v) {
  h = (h ^ v) * 0xbf58476d1ce4e5b9ull;
  return h ^ h >> 29;
}
static uint64_t contents_hash(const void* bytes, uint32_t size) { /* size: a multiple of 8 */
  uint64_t a = 0x9e3779b97f4a7c15ull, b = size, v;
  for (uint32_t k = 0; k < size; k += 8) {
    memcpy(&v, (const char*)bytes + k, 8);
    if (k & 8)
      a = mix(a, v);
    else
      b = mix(b, v);
  }
  return mix(a, b);
}
/* with the lock held */
static void recipe_drop(vams_dev_shared* b) {
  vams_dev_shared** at = &pooled.made[b->recipe_hash % RECIPES];
  if (*at == b) *at = NULL;
  free(b->recipe);
  b->recipe = NULL;
}
static void block_drop(vams_dev_shared* b) {
  while (b && --b->refs == 0) {
    vams_dev_shared **at = &pooled.blocks[b->hash & (pooled.block_slots - 1)], *card = b->card;
    while (*at != b) at = &(*at)->next;
    *at = b->next;
    --pooled.num_blocks;
    recipe_drop(b);
    free(b);
    b = card;
  }
}
/* Out of the table, with the lock held; its memory is freed by `record_free`, without. */
static void record_unlink(vams_dev_owned* o) {
  vams_dev_owned** at = &pooled.places[place_slot((uintptr_t)o->at >> PLACE_SHIFT)];
  while (*at != o) at = &(*at)->next;
  *at = o->next;
  --pooled.num_places;
  block_drop(o->shared);
  o->shared = NULL;
}
static void record_free(vams_dev_owned* o) {
  if (o->ctx) vams_ctx_free(o->ctx);
  for (vams_dev_part *p = (vams_dev_part*)o->parts, *next; p; p = next) next = p->next, free(p);
  free(o);
}
/* With the lock held: twice the slots when there are as many records. False: no slot at all, and no memory. */
static int room_for_place(void) {
  if (pooled.num_places < pooled.place_slots) return 1;
  const size_t was = pooled.place_slots, slots = was ? 2 * was : 64;
  vams_dev_owned **old = pooled.places, **grown = (vams_dev_owned**)calloc(slots, sizeof *grown);
  if (!grown) return was != 0;
  pooled.places = grown, pooled.place_slots = slots;
  for (size_t k = 0; k < was; ++k)
    for (vams_dev_owned *o = old[k], *next; o; o = next) {
      next = o->next;
      vams_dev_owned** to = &grown[place_slot((uintptr_t)o->at >> PLACE_SHIFT)];
      o->next = *to, *to = o;
    }
  free(old);
  return 1;
}
vams_dev_owned* vams_dev_own(void* place, uint32_t size, vams_dev_owned* known) {
  char* at = (char*)place;
  int found = 0;
  vams_dev_owned *stale = NULL, *mine = (vams_dev_owned*)calloc(1, sizeof *mine);
  if (!mine) return NULL;
  pooled_lock();
  if (!room_for_place()) {
    pooled_unlock();
    free(mine);
    return NULL;
  }
  if (size > pooled.longest) pooled.longest = size;
  /* every record whose place overlaps: it begins less than the longest place before this one, or inside it */
  const uintptr_t first = ((uintptr_t)at - (pooled.longest < (uintptr_t)at ? pooled.longest : (uintptr_t)at)) >>
                          PLACE_SHIFT,
                  last = ((uintptr_t)at + size - 1) >> PLACE_SHIFT;
  for (uintptr_t g = first; g <= last; ++g)
    for (vams_dev_owned *o = pooled.places[place_slot(g)], *next; o; o = next) {
      next = o->next;
      if ((uintptr_t)o->at >> PLACE_SHIFT != g || o->at + o->size <= at || at + size <= o->at) continue;
      if (o == known && o->at == at) {
        found = 1;
        continue;
      }
      record_unlink(o);
      o->next = stale, stale = o;
    }
  if (found) {
    pooled_unlock();
    free(mine);
    for (vams_dev_owned* next; stale; stale = next) next = stale->next, record_free(stale);
    return known;
  }
  mine->at = at, mine->size = size;
  vams_dev_owned** to = &pooled.places[place_slot((uintptr_t)at >> PLACE_SHIFT)];
  mine->next = *to, *to = mine;
  ++pooled.num_places;
  pooled_unlock();
  for (vams_dev_owned* next; stale; stale = next) next = stale->next, record_free(stale);
  return mine;
}
void* vams_dev_own_part(vams_dev_owned* o, size_t bytes) {
  vams_dev_part* p = o ? (vams_dev_part*)calloc(1, sizeof *p + bytes) : NULL;
  if (!p) return NULL;
  p->next = (vams_dev_part*)o->parts; /* one thread at a time works on an instance */
  o->parts = p;
  return p + 1;
}
void vams_dev_disown(vams_dev_owned* o) {
  if (!o) return;
  pooled_lock();
  record_unlink(o);
  pooled_unlock();
  record_free(o);
}

/* ---- blocks ---- */
vams_dev_shared* vams_dev_block_new(const vams_model* m, size_t size) {
  vams_dev_shared* b = (vams_dev_shared*)calloc(1, SHARED_HEAD + size);
  if (b) b->m = m;
  return b;
}
char* vams_dev_block_bytes(vams_dev_shared* b) {
  return (char*)b + SHARED_HEAD;
}
/* As room_for_place. */
static int room_for_block(void) {
  if (pooled.num_blocks < pooled.block_slots) return 1;
  const size_t was = pooled.block_slots, slots = was ? 2 * was : 64;
  vams_dev_shared **old = pooled.blocks, **grown = (vams_dev_shared**)calloc(slots, sizeof *grown);
  if (!grown) return was != 0;
  pooled.blocks = grown, pooled.block_slots = slots;
  for (size_t k = 0; k < was; ++k)
    for (vams_dev_shared *b = old[k], *next; b; b = next) {
      next = b->next;
      vams_dev_shared** to = &grown[b->hash & (slots - 1)];
      b->next = *to, *to = b;
    }
  free(old);
  return 1;
}
static int same_block(vams_dev_shared* a, vams_dev_shared* b) {
  return a->hash == b->hash && a->m == b->m && a->size == b->size &&
         memcmp(vams_dev_block_bytes(a), vams_dev_block_bytes(b), a->size) == 0;
}
vams_dev_shared* vams_dev_block_share(vams_dev_shared* b, uint32_t size, vams_dev_shared* card) {
  vams_dev_shared* cut = (vams_dev_shared*)realloc(b, SHARED_HEAD + (size_t)size);
  if (cut) b = cut;
  b->size = size;
  b->card = card;
  b->hash = contents_hash(vams_dev_block_bytes(b), size) ^ (uint64_t)(uintptr_t)b->m;
  pooled_lock();
  if (!room_for_block()) {
    pooled_unlock();
    free(b);
    return NULL;
  }
  vams_dev_shared **slot = &pooled.blocks[b->hash & (pooled.block_slots - 1)], *known = *slot;
  while (known && !same_block(known, b)) known = known->next;
  if (known) {
    ++known->refs;
    block_drop(card);
    pooled_unlock();
    free(b);
    return known;
  }
  b->refs = 1;
  b->next = *slot, *slot = b;
  ++pooled.num_blocks;
  pooled_unlock();
  return b;
}
vams_dev_shared* vams_dev_block_made_of(const void* recipe, uint32_t size) {
  const uint64_t hash = contents_hash(recipe, size);
  pooled_lock();
  vams_dev_shared* b = pooled.made[hash % RECIPES];
  if (b && b->recipe_hash == hash && b->recipe_size == size && memcmp(b->recipe, recipe, size) == 0)
    ++b->refs;
  else
    b = NULL;
  pooled_unlock();
  return b;
}
void vams_dev_block_remember(vams_dev_shared* b, const void* recipe, uint32_t size) {
  void* copy = malloc(size);
  if (!copy) return;
  memcpy(copy, recipe, size);
  pooled_lock();
  recipe_drop(b);
  b->recipe = copy, b->recipe_size = size, b->recipe_hash = contents_hash(recipe, size);
  pooled.made[b->recipe_hash % RECIPES] = b;
  pooled_unlock();
}
void vams_dev_own_block(vams_dev_owned* o, vams_dev_shared* b) {
  pooled_lock();
  block_drop(o->shared);
  o->shared = b;
  pooled_unlock();
}

/* The library is unloaded, or the program ends: what no simulator has said it no longer needs. */
__attribute__((destructor)) static void free_pooled(void) {
  pooled_lock();
  for (size_t k = 0; k < pooled.place_slots; ++k)
    for (vams_dev_owned *o = pooled.places[k], *next; o; o = next) next = o->next, record_free(o);
  for (size_t k = 0; k < pooled.block_slots; ++k)
    for (vams_dev_shared *b = pooled.blocks[k], *next; b; b = next) next = b->next, free(b->recipe), free(b);
  memset(pooled.made, 0, sizeof pooled.made);
  free(pooled.places), free(pooled.blocks);
  pooled.places = NULL, pooled.blocks = NULL;
  pooled.place_slots = pooled.num_places = pooled.block_slots = pooled.num_blocks = 0;
  pooled_unlock();
}
