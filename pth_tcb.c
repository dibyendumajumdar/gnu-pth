/*
**  GNU Pth - The GNU Portable Threads
**  Copyright (c) 1999-2006 Ralf S. Engelschall <rse@engelschall.com>
**
**  This file is part of GNU Pth, a non-preemptive thread scheduling
**  library which can be found at http://www.gnu.org/software/pth/.
**
**  This library is free software; you can redistribute it and/or
**  modify it under the terms of the GNU Lesser General Public
**  License as published by the Free Software Foundation; either
**  version 2.1 of the License, or (at your option) any later version.
**
**  This library is distributed in the hope that it will be useful,
**  but WITHOUT ANY WARRANTY; without even the implied warranty of
**  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
**  Lesser General Public License for more details.
**
**  You should have received a copy of the GNU Lesser General Public
**  License along with this library; if not, write to the Free Software
**  Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA 02111-1307
**  USA, or contact Ralf S. Engelschall <rse@engelschall.com>.
**
**  pth_tcb.c: Pth thread control block handling
*/
                             /* Patient: Doctor, it hurts when I do this!
                                Doctor: Well, then don't do it. */
#include "pth_p.h"

#if cpp

#define PTH_TCB_NAMELEN 40

struct pth_gsched_st; /* forward (defined in pth_sched.c) */

    /* thread control block */
struct pth_st {
    /* priority queue handling */
    pth_t          q_next;               /* next thread in pool                         */
    pth_t          q_prev;               /* previous thread in pool                     */
    int            q_prio;               /* (relative) priority of thread when queued   */

    /* scheduler binding (MP support; a thread never migrates) */
    struct pth_gsched_st *sched_home;    /* home scheduler of this thread               */

    /* wait-queue linkage (parked on a sync primitive; guarded by its spinlock) */
    pth_t          wq_next;              /* next thread in primitive wait queue         */
    pth_event_t    wq_event;             /* event to mark occurred upon wakeup          */
    /* Both are touched by the home scheduler's OS thread only. */
    int            wq_stale;             /* wakeups still due for parks already left    */
    int            wq_zombie;            /* freed, but kept until those wakeups arrive  */
    /* Wakeup delivery without allocation (see pth_gsched_wake). */
    pth_atomic_t   wake_tokens;          /* wakeups posted and not yet drained          */
    pth_t          wake_next;            /* linkage in the home scheduler's wake stack  */

    /* standard thread control block ingredients */
    int            prio;                 /* base priority of thread                     */
    char           name[PTH_TCB_NAMELEN];/* name of thread (mainly for debugging)       */
    int            dispatches;           /* total number of thread dispatches           */
    pth_state_t    state;                /* current state indicator for thread          */

    /* timing */
    pth_time_t     spawned;              /* time point at which thread was spawned      */
    pth_time_t     lastran;              /* time point at which thread was last running */
    pth_time_t     running;              /* time range the thread was already running   */

    /* event handling */
    pth_event_t    events;               /* events the tread is waiting for             */

#if PTH_HAVE_POSIX
    /* per-thread signal handling */
    sigset_t       sigpending;           /* set    of pending signals                   */
    int            sigpendcnt;           /* number of pending signals                   */
#endif

    /* machine context */
    pth_mctx_t     mctx;                 /* last saved machine state of thread          */
    char          *stack;                /* pointer to thread stack                     */
    unsigned int   stacksize;            /* size of thread stack                        */
    long          *stackguard;           /* stack overflow guard                        */
    int            stackloan;            /* stack type                                  */
    void        *(*start_func)(void *);  /* start routine                               */
    void          *start_arg;            /* start argument                              */

    /* thread joining */
    int            joinable;             /* whether thread is joinable                  */
    void          *join_arg;             /* joining argument                            */
    /* cross-scheduler join: a notify queue on the TCB, serviced by this
       thread's home scheduler when it dies (see MULTISCHED-DESIGN.md) */
    volatile int   join_lock;            /* spinlock guarding join_waitq + join_done    */
    pth_waitq_t    join_waitq;           /* threads blocked in pth_join() on this TCB   */
    int            join_done;            /* set under join_lock once this thread is dead*/

    /* per-thread specific storage */
    const void   **data_value;           /* thread specific  values                     */
    int            data_count;           /* number of stored values                     */

    /* cancellation support */
    int            cancelreq;            /* cancellation request is pending             */
    unsigned int   cancelstate;          /* cancellation state of thread                */
    pth_cleanup_t *cleanups;             /* stack of thread cleanup handlers            */

    /* mutex ring */
    pth_ring_t     mutexring;            /* ring of aquired mutex structures            */

#ifdef PTH_EX
    /* per-thread exception handling */
    ex_ctx_t       ex_ctx;               /* exception handling context                  */
#endif
};

/* A disabled request stays pending without interrupting a wait. */
#define pth_cancel_actionable(t) ((t)->cancelreq && ((t)->cancelstate & PTH_CANCEL_ENABLE))

#endif /* cpp */

intern const char *pth_state_names[] = {
    "scheduler", "new", "ready", "running", "waiting", "dead"
};

#if defined(MINSIGSTKSZ) && !defined(SIGSTKSZ)
#define SIGSTKSZ MINSIGSTKSZ
#endif
#if !defined(SIGSTKSZ)
#define SIGSTKSZ 8192
#endif

/* allocate a thread control block */
intern pth_t pth_tcb_alloc(unsigned int stacksize, void *stackaddr)
{
    pth_t t;

    if (stacksize > 0 && stacksize < SIGSTKSZ)
        stacksize = SIGSTKSZ;
    if ((t = (pth_t)malloc(sizeof(struct pth_st))) == NULL)
        return NULL;
    t->sched_home = NULL;
    t->wq_next    = NULL;
    t->wq_event   = NULL;
    t->wq_stale   = 0;
    t->wq_zombie  = FALSE;
    pth_atomic_store(&t->wake_tokens, 0);
    t->wake_next  = NULL;
    pth_spin_init(&t->join_lock);
    pth_waitq_init(&t->join_waitq);
    t->join_done  = FALSE;
    t->stacksize  = stacksize;
    t->stack      = NULL;
    t->stackguard = NULL;
    t->stackloan  = (stackaddr != NULL ? TRUE : FALSE);
#if !PTH_HAVE_POSIX
    memset(&t->mctx, 0, sizeof(t->mctx));
#else
    if (stacksize > 0) { /* stacksize == 0 means "main" thread */
        if (stackaddr != NULL)
            t->stack = (char *)(stackaddr);
        else {
            if ((t->stack = (char *)malloc(stacksize)) == NULL) {
                pth_shield { free(t); }
                return NULL;
            }
        }
#if PTH_STACKGROWTH < 0
        /* guard is at lowest address (alignment is guarrantied) */
        t->stackguard = (long *)((long)t->stack); /* double cast to avoid alignment warning */
#else
        /* guard is at highest address (be careful with alignment) */
        t->stackguard = (long *)(t->stack+(((stacksize/sizeof(long))-1)*sizeof(long)));
#endif
        *t->stackguard = 0xDEAD;
    }
#endif
    return t;
}

/* free a thread control block */
intern void pth_tcb_free(pth_t t)
{
    if (t == NULL)
        return;
#if PTH_HAVE_POSIX
    if (t->stack != NULL && !t->stackloan)
        free(t->stack);
    t->stack = NULL;
#else
    pth_fiber_release(t);
#endif
    free(t->data_value);
    t->data_value = NULL;
    if (t->cleanups != NULL)
        pth_cleanup_popall(t, FALSE);
    /* A waker that dequeued this thread still holds its address until the
       wakeup message is drained (see pth_waitq_settle). Keep the bare
       control block until then. The drain calls us again. */
    if (t->wq_stale > 0) {
        t->wq_zombie = TRUE;
        return;
    }
    free(t);
    return;
}

