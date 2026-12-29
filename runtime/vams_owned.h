/* What instances share, and have outside themselves (VAMS_DEV_SHARE; the records of vams_device.h are made here too).
 * A block holds what evaluations only read: computed once, then compared with the blocks there are, so that equal
 * instances have one. Not part of the ABI. */
#ifndef VAMS_OWNED_H
#define VAMS_OWNED_H
#include "vams_device.h"

typedef struct vams_dev_shared vams_dev_shared;
/* A new block of `size` zeroed bytes, the caller's own until it is shared; free() it. Null: no memory. */
vams_dev_shared* vams_dev_block_new(const vams_model* m, size_t size);
char* vams_dev_block_bytes(vams_dev_shared* b); /* at a multiple of 64 from the block */
/* The block with these contents, held once more: `b` itself, cut to `size` bytes, or an equal one (then `b` is gone).
 * `card`: a block that this one points to; its hold goes with it. Null: no memory, and `b` is gone. */
vams_dev_shared* vams_dev_block_share(vams_dev_shared* b, uint32_t size, vams_dev_shared* card);
/* The block becomes the instance's, with its hold; the one it had is let go. */
void vams_dev_own_block(vams_dev_owned* o, vams_dev_shared* b);
#endif
