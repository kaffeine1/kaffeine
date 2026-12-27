/* The chipsets that exist, so that two never share Chip RAM. */
#include "api.h"

#include <aros/symbolsets.h>
#include <exec/lists.h>
#include <exec/semaphores.h>
#include <proto/exec.h>

static struct SignalSemaphore lock;
static struct MinList chipsets;

BOOL chipset_api_enter(struct Chipset *chipset)
{
    struct Chipset *other;
    BOOL free = TRUE;

    ObtainSemaphore(&lock);
    ForeachNode(&chipsets, other)
        if (chipset->ram < other->ram + other->ram_size && other->ram < chipset->ram + chipset->ram_size)
            free = FALSE;
    if (free)
        AddTail((struct List *)&chipsets, (struct Node *)&chipset->node);
    ReleaseSemaphore(&lock);
    return free;
}

void chipset_api_leave(struct Chipset *chipset)
{
    ObtainSemaphore(&lock);
    Remove((struct Node *)&chipset->node);
    ReleaseSemaphore(&lock);
}

static int prepare(struct Library *base)
{
    (void)base;
    InitSemaphore(&lock);
    NEWLIST(&chipsets);
    return TRUE;
}
ADD2INITLIB(prepare, 0)
