/* The few C library functions the adapter and Rigel call, on Exec alone.
 *
 * AROS's C runtime bases belong to the program that opened them, and a resident
 * library outlives its callers. chipset.library therefore opens neither
 * stdc.library nor posixc.library. The build fails if a base is linked in. */
#include <aros/debug.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <stddef.h>
#include <stdio.h>

void *calloc(size_t count, size_t size)
{
    if (size != 0 && count > (size_t)-1 / size)
        return NULL;
    return AllocVec(count * size, MEMF_PUBLIC | MEMF_CLEAR);
}

void free(void *memory)
{
    FreeVec(memory);
}

/* Rigel prints a few diagnostics to stderr, even with its logging disabled.
 * A library has no stderr; send the unexpanded text to AROS's debug log. */
#undef stderr
FILE *__posixc_getstderr(void)
{
    return NULL;
}

int __posixc_fprintf(FILE *stream, const char *format, ...)
{
    (void)stream;
    bug("[chipset] %s", format);
    return 0;
}
