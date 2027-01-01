/*
    Copyright (C) 2026, The AROS Development Team. All rights reserved.

    LockIBase() and UnlockIBase() of a 68k program, through the thunks the
    dispatch tables name, on a model of the native semaphore.
*/
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint32_t ULONG;
typedef uintptr_t IPTR;

struct Task { int unused; };
struct M68KTaskState { struct Task *task; ULONG ibase_locks; };
struct M68KEmuContext { struct M68KTaskState state[2]; };

static struct Task tasks[3];    /* two of the program, one of the system */
static struct Task *current;
static ULONG reg_d0, reg_a0;
#define THUNK_D(n) (reg_d0)
#define THUNK_A(n) (reg_a0)
#define FindTask(name) (current)

/* IntuitionBase's semaphore, without the waiting: a task that would wait is
   counted, and so is a release by a task that does not hold it */
static struct Task *owner;
static unsigned nest, would_wait, bad_release;
static ULONG last_what, last_lock;

static ULONG LockIBase(ULONG what)
{
    last_what = what;
    if (nest && owner != current)
        would_wait++;
    else
    {
        owner = current;
        nest++;
    }
    return what + 1;
}

static void UnlockIBase(ULONG lock)
{
    last_lock = lock;
    if (!nest || owner != current)
        bad_release++;
    else if (!--nest)
        owner = NULL;
}

static struct M68KTaskState *m68k_ts_find(struct M68KEmuContext *ctx, struct Task *task)
{
    for (int i = 0; i < 2; i++)
        if (ctx->state[i].task == task)
            return &ctx->state[i];
    return NULL;
}

static struct M68KTaskState *m68k_ts(struct M68KEmuContext *ctx)
{
    return m68k_ts_find(ctx, current);
}

#include "ibase_lock.inc"

static unsigned checks, failures;

static void check(int ok, const char *what)
{
    checks++;
    if (!ok)
    {
        failures++;
        printf("FAIL: %s\n", what);
    }
}

static int system_waits(void)
{
    struct Task *me = current;
    unsigned before = would_wait;

    current = &tasks[2];
    LockIBase(0);
    if (would_wait == before)
        UnlockIBase(0);
    current = me;
    return would_wait != before;
}

int main(void)
{
    struct M68KEmuContext ctx;

    memset(&ctx, 0, sizeof(ctx));
    ctx.state[0].task = &tasks[0];
    ctx.state[1].task = &tasks[1];
    current = &tasks[0];

    reg_d0 = 7;
    check(CALL_LOCK(&ctx, NULL) == 8 && last_what == 7, "LockIBase passes its argument and the lock");
    check(system_waits(), "the lock is the native one while the program holds it");
    reg_a0 = 8;
    CALL_UNLOCK(&ctx, NULL);
    check(last_lock == 8 && !nest && !system_waits(), "UnlockIBase gives it back");

    /* a program that ends between the two calls, twice locked */
    CALL_LOCK(&ctx, NULL);
    CALL_LOCK(&ctx, NULL);
    m68k_ibase_task_end(&ctx);
    check(!nest && !system_waits(), "the system can lock IntuitionBase after the program has ended");
    m68k_ibase_task_end(&ctx);
    check(!bad_release, "nothing is given back twice");

    /* each task gives back its own, and only its own */
    owner = NULL;
    nest = 0;
    CALL_LOCK(&ctx, NULL);
    current = &tasks[1];
    m68k_ibase_task_end(&ctx);
    check(nest == 1 && owner == &tasks[0] && !bad_release, "another task's end leaves the lock where it is");
    CALL_UNLOCK(&ctx, NULL);
    check(nest == 1 && owner == &tasks[0] && !bad_release, "an unlock without a lock is not passed on");
    current = &tasks[2];
    m68k_ibase_task_end(&ctx);
    check(nest == 1, "a task unknown to the program has nothing to give back");
    current = &tasks[0];
    CALL_UNLOCK(&ctx, NULL);
    check(!nest, "the owner can still unlock");

    check(TASK_ENDS == 3 && TASK_ENDS_WITH_RELEASE == TASK_ENDS,
          "every end of a task gives the lock back before its input handlers go");
    printf("IntuitionBase lock: %u checks, %u failed\n", checks, failures);
    return failures != 0;
}
