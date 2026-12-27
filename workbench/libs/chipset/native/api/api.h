#ifndef CHIPSET_API_H
#define CHIPSET_API_H

/* The public functions stand on the private core. Both have a type called Chipset, so the
 * core's goes by another name here. */
#define Chipset ChipsetCore
#include "chipset.h"
#undef Chipset

#include <exec/nodes.h>
#include <libraries/chipset.h>

struct Hook;
struct Chipset {
    struct MinNode node;
    struct ChipsetCore *core;
    UBYTE *ram;
    ULONG ram_size, sound_rate;
    BOOL ram_owned;
    struct Hook *interrupt, *memory;
};

/* list.c. Entering fails when Chip RAM overlaps another chipset's. */
BOOL chipset_api_enter(struct Chipset *chipset);
void chipset_api_leave(struct Chipset *chipset);

#endif
