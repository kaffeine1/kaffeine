#ifndef CHIPSET_M68KEMU_H
#define CHIPSET_M68KEMU_H

#include <libraries/m68kemu_chips.h>

/* This adapter as a library of custom chips for m68kemu.library: the table of
 * m68kemu's own interface, <libraries/m68kemu_chips.h> of the AROS SDK. Its chips have
 * the names "rigel" and, to compare with, "rigel-instructions" (CHIPSET_SYNC_INSTRUCTIONS). */
const struct M68KChipsOps *chipset_m68kemu_ops(void);

struct ChipsetFrameSink;

/* Not in src/chipset_m68kemu.c: who receives the pictures and sound of the program that
 * the calling task is about to run, or NULL. Asked once, in open(). */
struct ChipsetFrameSink *chipset_m68kemu_sink(void);

#endif
