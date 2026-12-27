#ifndef LIBRARIES_CHIPSET_H
#define LIBRARIES_CHIPSET_H

/* chipset.library: a complete classic Amiga chipset for native programs.
 * DRAFT (docs/public-api.md): until version 1 is agreed, names and numbers may change. */

#include <exec/types.h>
#include <utility/tagitem.h>

#define CHIPSETNAME "chipset.library"

struct Chipset;                         /* private */

/* CreateChipsetA() takes those marked C, GetChipsetAttr() gives those marked G. */
#define CHIPSETA_Dummy          (TAG_USER + 0x00c50000)
#define CHIPSETA_Model          (CHIPSETA_Dummy + 1)    /* CG CHIPSET_ECS */
#define CHIPSETA_Video          (CHIPSETA_Dummy + 2)    /* CG CHIPSET_PAL */
#define CHIPSETA_ChipRAMSize    (CHIPSETA_Dummy + 3)    /* CG 524288 (default) or 1048576 */
#define CHIPSETA_ChipRAM        (CHIPSETA_Dummy + 4)    /* CG UBYTE *; allocated if absent */
#define CHIPSETA_SoundRate      (CHIPSETA_Dummy + 5)    /* CG samples a second, or 0 */
#define CHIPSETA_InterruptHook  (CHIPSETA_Dummy + 6)    /* C  struct Hook * */
#define CHIPSETA_MemoryHook     (CHIPSETA_Dummy + 7)    /* C  struct Hook * */
#define CHIPSETA_Time           (CHIPSETA_Dummy + 32)   /* G  colour clocks since the reset */
#define CHIPSETA_ClockRate      (CHIPSETA_Dummy + 33)   /* G  colour clocks in a second */
#define CHIPSETA_InterruptLevel (CHIPSETA_Dummy + 34)   /* G  0 to 6 */
#define CHIPSETA_End            (CHIPSETA_Dummy + 0x1000)   /* unknown tags below it are errors */

#define CHIPSET_OCS     0
#define CHIPSET_ECS     1
#define CHIPSET_NTSC    0
#define CHIPSET_PAL     1

/* What happened, from RunChipset() */
#define CHIPSETEV_FRAME     (1UL << 0)  /* a picture was completed */
#define CHIPSETEV_INTERRUPT (1UL << 1)  /* a source enabled in INTENA was raised */
#define CHIPSETEV_FAULT     (1UL << 2)  /* always reported: DMA left Chip RAM. Time stands still
                                         * until ResetChipset() */
#define CHIPSET_FOREVER     (~(UQUAD)0)

#define CHIPSETERR_None         0
#define CHIPSETERR_NoMemory     1
#define CHIPSETERR_BadValue     2       /* a value that is never allowed */
#define CHIPSETERR_Unsupported  3       /* a tag or value this version cannot do */
#define CHIPSETERR_InUse        4       /* Chip RAM overlaps another chipset's */

/* Set cf_Size before GetChipsetFrame(). Pixels are 0x00RRGGBB in the processor's byte order. */
struct ChipsetFrame {
    ULONG cf_Size;
    ULONG cf_Width, cf_Height;          /* the visible part; follows the display window */
    ULONG cf_BytesPerRow;
    ULONG cf_Flags;
    ULONG cf_Pad;
    const ULONG *cf_Pixels;             /* valid until the next call for this chipset */
    UQUAD cf_Number;
};
#define CHIPSETFRAMEF_HIRES (1UL << 0)  /* pixels are half as wide */
#define CHIPSETFRAMEF_ODD   (1UL << 1)  /* interlaced: the odd field, or */
#define CHIPSETFRAMEF_EVEN  (1UL << 2)  /* the even one */

/* Messages to the hooks; the object is the struct Chipset. A hook must not call the library
 * for that chipset. */
struct ChipsetInterruptMsg { ULONG cim_Level; };
struct ChipsetMemoryMsg { ULONG cmm_Offset, cmm_Length; };

/* Chip RAM is big-endian on every processor. */
static inline void ChipPutWord(UBYTE *ram, ULONG offset, UWORD value)
{
    ram[offset] = (UBYTE)(value >> 8);
    ram[offset + 1] = (UBYTE)value;
}
static inline void ChipPutLong(UBYTE *ram, ULONG offset, ULONG value)
{
    ChipPutWord(ram, offset, (UWORD)(value >> 16));
    ChipPutWord(ram, offset + 2, (UWORD)value);
}
static inline UWORD ChipGetWord(const UBYTE *ram, ULONG offset)
{
    return (UWORD)(ram[offset] << 8 | ram[offset + 1]);
}

/* Copper instructions, for ChipPutLong(). A WAIT is for beam line y (0 to 255) and
 * position x (even); CHIPCOP_END waits for a place that never comes. */
#define CHIPCOP_MOVE(reg, value) (((ULONG)(reg) << 16) | (UWORD)(value))
#define CHIPCOP_WAIT(x, y)       (((ULONG)((y) & 0xff) << 24) | ((ULONG)((x) & 0xfe) << 16) | 0x0001fffe)
#define CHIPCOP_END              0xfffffffeUL

/* Register offsets. <hardware/custom.h> cannot serve: its pointers are as wide as the
 * processor's. Pairs are named by their first word. */
#define CREG_DMACONR    0x002
#define CREG_VPOSR      0x004
#define CREG_VHPOSR     0x006
#define CREG_ADKCONR    0x010
#define CREG_INTENAR    0x01c
#define CREG_INTREQR    0x01e
#define CREG_BLTCON0    0x040
#define CREG_BLTCON1    0x042
#define CREG_BLTAFWM    0x044
#define CREG_BLTALWM    0x046
#define CREG_BLTCPT     0x048
#define CREG_BLTBPT     0x04c
#define CREG_BLTAPT     0x050
#define CREG_BLTDPT     0x054
#define CREG_BLTSIZE    0x058
#define CREG_BLTCMOD    0x060
#define CREG_BLTBMOD    0x062
#define CREG_BLTAMOD    0x064
#define CREG_BLTDMOD    0x066
#define CREG_BLTCDAT    0x070
#define CREG_BLTBDAT    0x072
#define CREG_BLTADAT    0x074
#define CREG_COP1LC     0x080
#define CREG_COP2LC     0x084
#define CREG_COPJMP1    0x088
#define CREG_COPJMP2    0x08a
#define CREG_DIWSTRT    0x08e
#define CREG_DIWSTOP    0x090
#define CREG_DDFSTRT    0x092
#define CREG_DDFSTOP    0x094
#define CREG_DMACON     0x096
#define CREG_INTENA     0x09a
#define CREG_INTREQ     0x09c
#define CREG_ADKCON     0x09e
#define CREG_AUDLC(n)   (0x0a0 + 16 * (n))
#define CREG_AUDLEN(n)  (0x0a4 + 16 * (n))
#define CREG_AUDPER(n)  (0x0a6 + 16 * (n))
#define CREG_AUDVOL(n)  (0x0a8 + 16 * (n))
#define CREG_AUDDAT(n)  (0x0aa + 16 * (n))
#define CREG_BPLPT(n)   (0x0e0 + 4 * (n))
#define CREG_BPLCON0    0x100
#define CREG_BPLCON1    0x102
#define CREG_BPLCON2    0x104
#define CREG_BPL1MOD    0x108
#define CREG_BPL2MOD    0x10a
#define CREG_SPRPT(n)   (0x120 + 4 * (n))
#define CREG_COLOR(n)   (0x180 + 2 * (n))

#endif
