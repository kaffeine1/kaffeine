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

/* A program that has chips of this library, and its receiver. m68kemu keeps the chips
 * until the last process of the program has ended, so the program can outlive both the
 * call that started it and its receiver. Another task may change all but next. */
struct ChipsetProgram {
    struct ChipsetProgram *next;
    struct ChipsetFrameSink *sink;      /* NULL: no receiver, or not any more */
    struct Task *remover;               /* waits for the end of an output() */
    volatile BOOL busy;                 /* in an output() */
    volatile BOOL ended;                /* the program must end */
    volatile BOOL returned;             /* its first process has: m68kemu's stop is for that
                                         * one only, and the others end on an error */
};

/* Not in src/chipset_m68kemu.c either: the list of the programs. */
void chipset_program_add(struct ChipsetProgram *program);
void chipset_program_remove(struct ChipsetProgram *program);
/* The receiver, which then stays until chipset_program_leave(), or NULL. */
struct ChipsetFrameSink *chipset_program_enter(struct ChipsetProgram *program);
void chipset_program_leave(struct ChipsetProgram *program);

#endif
