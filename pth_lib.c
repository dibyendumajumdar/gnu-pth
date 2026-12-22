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
**  pth_lib.c: Pth main library code
*/
                             /* ``It took me fifteen years to discover
                                  I had no talent for programming, but
                                  I couldn't give it up because by that
                                  time I was too famous.''
                                            -- Unknown                */
#include "pth_p.h"

/* return the hexadecimal Pth library version number */
long pth_version(void)
{
    return PTH_VERSION;
}

/* implicit initialization support */
intern int pth_initialized = FALSE;
#if cpp
#define pth_implicit_init() \
    if (!pth_initialized) \
        pth_init();
#endif

#ifdef PTH_EX
/* exception handling callback functions */
static ex_ctx_t *pth_ex_ctx(void)
{
    return &(pth_current->ex_ctx);
}
static void pth_ex_terminate(ex_t *ex)
{
    pth_exit(ex->ex_value);
}
#endif

/* initialize the package */
int pth_init(void)
{
    pth_attr_t t_attr;

    /* support for implicit initialization calls
       and to prevent multiple explict initialization, too */
    if (pth_initialized)
        return pth_error(FALSE, EPERM);
    else
        pth_initialized = TRUE;

    pth_debug1("pth_init: enter");

    /* initialize syscall wrapping */
#if PTH_HAVE_POSIX
    pth_syscall_init();
#else
    if (!pth_fiber_enter()) {
        pth_initialized = FALSE;
        return FALSE;
    }
#endif

    /* initialize the scheduler */
    if (!pth_scheduler_init()) {
#if PTH_HAVE_POSIX
        pth_shield { pth_syscall_kill(); }
#else
        pth_fiber_leave();
        pth_initialized = FALSE;
#endif
        return pth_error(FALSE, EAGAIN);
    }

    /* register the primary scheduler (MP support) */
    pth_gsched_pri.id = 0;
    pth_gsched_tab[0] = &pth_gsched_pri;
    pth_atomic_store(&pth_gsched_ntab, 1);

#ifdef PTH_EX
    /* optional support for exceptional handling */
    __ex_ctx       = pth_ex_ctx;
    __ex_terminate = pth_ex_terminate;
#endif

    /* spawn the scheduler thread */
    t_attr = pth_attr_new();
    if (t_attr == NULL)
        goto fail;
    pth_attr_set(t_attr, PTH_ATTR_PRIO,         PTH_PRIO_MAX);
    pth_attr_set(t_attr, PTH_ATTR_NAME,         "**SCHEDULER**");
    pth_attr_set(t_attr, PTH_ATTR_JOINABLE,     FALSE);
    pth_attr_set(t_attr, PTH_ATTR_CANCEL_STATE, PTH_CANCEL_DISABLE);
    pth_attr_set(t_attr, PTH_ATTR_STACK_SIZE,   64*1024);
    pth_attr_set(t_attr, PTH_ATTR_STACK_ADDR,   NULL);
    pth_sched = pth_spawn(t_attr, pth_scheduler, NULL);
    if (pth_sched == NULL)
        goto fail;

    /* spawn a thread for the main program */
    pth_attr_set(t_attr, PTH_ATTR_PRIO,         PTH_PRIO_STD);
    pth_attr_set(t_attr, PTH_ATTR_NAME,         "main");
    pth_attr_set(t_attr, PTH_ATTR_JOINABLE,     TRUE);
    pth_attr_set(t_attr, PTH_ATTR_CANCEL_STATE, PTH_CANCEL_ENABLE|PTH_CANCEL_DEFERRED);
    pth_attr_set(t_attr, PTH_ATTR_STACK_SIZE,   0 /* special */);
    pth_attr_set(t_attr, PTH_ATTR_STACK_ADDR,   NULL);
    pth_main = pth_spawn(t_attr, (void *(*)(void *))(-1), NULL);
    if (pth_main == NULL)
        goto fail;
    pth_attr_destroy(t_attr);

    /*
     * The first time we've to manually switch into the scheduler to start
     * threading. Because at this time the only non-scheduler thread is the
     * "main thread" we will come back immediately. We've to also initialize
     * the pth_current variable here to allow the pth_spawn_trampoline
     * function to find the scheduler.
     */
    pth_current = pth_sched;
    pth_mctx_switch(&pth_main->mctx, &pth_sched->mctx);

    /* came back, so let's go home... */
    pth_debug1("pth_init: leave");
    return TRUE;

fail:
    pth_shield {
        if (t_attr != NULL)
            pth_attr_destroy(t_attr);
        pth_scheduler_kill();
        pth_tcb_free(pth_sched);
#if PTH_HAVE_POSIX
        pth_syscall_kill();
#else
        pth_fiber_leave();
#endif
        pth_initialized = FALSE;
    }
    return FALSE;
}

/* kill the package internals */
int pth_kill(void)
{
    if (!pth_initialized)
        return pth_error(FALSE, EINVAL);
    if (pth_current != pth_main)
        return pth_error(FALSE, EPERM);
#if !PTH_HAVE_POSIX
    if (pth_sched_count() != 1)
        return pth_error(FALSE, EBUSY);
    if (!IsThreadAFiber() || GetCurrentFiber() != pth_main->mctx.fiber)
        return pth_error(FALSE, EPERM);
#endif
    pth_debug1("pth_kill: enter");
    pth_thread_cleanup(pth_main);
    pth_scheduler_kill();
    pth_initialized = FALSE;
    pth_tcb_free(pth_sched);
    pth_tcb_free(pth_main);
#if PTH_HAVE_POSIX
    pth_syscall_kill();
#else
    pth_fiber_leave();
#endif
#ifdef PTH_EX
    __ex_ctx       = __ex_ctx_default;
    __ex_terminate = __ex_terminate_default;
#endif
    pth_debug1("pth_kill: leave");
    return TRUE;
}

/* scheduler control/query */
pth_ctrl_t pth_ctrl(unsigned long query, ...)
{
    pth_ctrl_t rc;
    va_list ap;

    rc = 0;
    va_start(ap, query);
    if (query & PTH_CTRL_GETTHREADS) {
        if (query & PTH_CTRL_GETTHREADS_NEW)
            rc += pth_pqueue_elements(&pth_NQ);
        if (query & PTH_CTRL_GETTHREADS_READY)
            rc += pth_pqueue_elements(&pth_RQ);
        if (query & PTH_CTRL_GETTHREADS_RUNNING)
            rc += 1; /* pth_current only */
        if (query & PTH_CTRL_GETTHREADS_WAITING)
            rc += pth_pqueue_elements(&pth_WQ);
        if (query & PTH_CTRL_GETTHREADS_SUSPENDED)
            rc += pth_pqueue_elements(&pth_SQ);
        if (query & PTH_CTRL_GETTHREADS_DEAD)
            rc += pth_pqueue_elements(&pth_DQ);
    }
    else if (query & PTH_CTRL_GETAVLOAD) {
        float *pload = va_arg(ap, float *);
        *pload = pth_loadval;
    }
    else if (query & PTH_CTRL_GETPRIO) {
        pth_t t = va_arg(ap, pth_t);
        rc = t->prio;
    }
    else if (query & PTH_CTRL_GETNAME) {
        pth_t t = va_arg(ap, pth_t);
        rc = (pth_ctrl_t)t->name;
    }
    else if (query & PTH_CTRL_DUMPSTATE) {
        FILE *fp = va_arg(ap, FILE *);
        pth_dumpstate(fp);
    }
    else if (query & PTH_CTRL_FAVOURNEW) {
        int favournew = va_arg(ap, int);
        pth_favournew = (favournew ? 1 : 0);
    }
    else
        rc = -1;
    va_end(ap);
    if (rc == -1)
        return pth_error(-1, EINVAL);
    return rc;
}

/* create a new thread of execution by spawning a cooperative thread */
static void pth_spawn_trampoline(void)
{
    void *data;

    /* just jump into the start routine */
    data = (*pth_current->start_func)(pth_current->start_arg);

    /* and do an implicit exit of the thread with the result value */
    pth_exit(data);

    /* NOTREACHED */
    abort();
}
static pth_t pth_spawn_common(pth_attr_t attr, void *(*func)(void *), void *arg)
{
    pth_t t;
    unsigned int stacksize;
    void *stackaddr;
    pth_time_t ts;

    pth_debug1("pth_spawn: enter");

    /* consistency */
    if (func == NULL)
        return pth_error((pth_t)NULL, EINVAL);

    /* support the special case of main() */
    if (func == (void *(*)(void *))(-1))
        func = NULL;

    /* allocate a new thread control block */
    stacksize = (attr == PTH_ATTR_DEFAULT ? 64*1024 : attr->a_stacksize);
    stackaddr = (attr == PTH_ATTR_DEFAULT ? NULL    : attr->a_stackaddr);
#if !PTH_HAVE_POSIX
    if (stackaddr != NULL || (func != NULL && stacksize == 0))
        return pth_error(NULL, EINVAL);
    if (stacksize && stacksize < 65536)
        stacksize = 65536;
#endif
    if ((t = pth_tcb_alloc(stacksize, stackaddr)) == NULL)
        return pth_error((pth_t)NULL, errno);

    /* configure remaining attributes */
    if (attr != PTH_ATTR_DEFAULT) {
        /* overtake fields from the attribute structure */
        t->prio        = attr->a_prio;
        t->joinable    = attr->a_joinable;
        t->cancelstate = attr->a_cancelstate;
        t->dispatches  = attr->a_dispatches;
        pth_util_cpystrn(t->name, attr->a_name, PTH_TCB_NAMELEN);
    }
    else if (pth_current != NULL) {
        /* overtake some fields from the parent thread */
        t->prio        = pth_current->prio;
        t->joinable    = pth_current->joinable;
        t->cancelstate = pth_current->cancelstate;
        t->dispatches  = 0;
#if PTH_HAVE_POSIX
        pth_snprintf(t->name, PTH_TCB_NAMELEN, "%s.child@%d=0x%lx",
                     pth_current->name, (unsigned int)time(NULL),
                     (unsigned long)pth_current);
#else
        pth_snprintf(t->name, PTH_TCB_NAMELEN, "%s.child@%d=%p",
                     pth_current->name, (unsigned int)time(NULL),
                     (void *)pth_current);
#endif
    }
    else {
        /* defaults */
        t->prio        = PTH_PRIO_STD;
        t->joinable    = TRUE;
        t->cancelstate = PTH_CANCEL_DEFAULT;
        t->dispatches  = 0;
        pth_snprintf(t->name, PTH_TCB_NAMELEN,
                     "user/%x", (unsigned int)time(NULL));
    }

    /* initialize the time points and ranges */
    pth_time_set(&ts, PTH_TIME_NOW);
    pth_time_set(&t->spawned, &ts);
    pth_time_set(&t->lastran, &ts);
    pth_time_set(&t->running, PTH_TIME_ZERO);

    /* initialize events */
    t->events = NULL;

#if PTH_HAVE_POSIX
    /* clear raised signals */
    sigemptyset(&t->sigpending);
    t->sigpendcnt = 0;
#endif

    /* remember the start routine and arguments for our trampoline */
    t->start_func = func;
    t->start_arg  = arg;

    /* initialize join argument */
    t->join_arg = NULL;

    /* initialize thread specific storage */
    t->data_value = NULL;
    t->data_count = 0;

    /* initialize cancellation stuff */
    t->cancelreq   = FALSE;
    t->cleanups    = NULL;

    /* initialize mutex stuff */
    pth_ring_init(&t->mutexring);

#ifdef PTH_EX
    /* initialize exception handling context */
    EX_CTX_INITIALIZE(&t->ex_ctx);
#endif

    /* initialize the machine context of this new thread */
#if !PTH_HAVE_POSIX
    if (!pth_fiber_create(&t->mctx, pth_spawn_trampoline, t->stacksize)) {
        pth_tcb_free(t);
        return pth_error(NULL, ENOMEM);
    }
#else
    if (t->stacksize > 0) { /* the "main thread" (indicated by == 0) is special! */
        if (!pth_mctx_set(&t->mctx, pth_spawn_trampoline,
                          t->stack, ((char *)t->stack+t->stacksize))) {
            pth_shield { pth_tcb_free(t); }
            return pth_error((pth_t)NULL, errno);
        }
    }

#endif
    pth_debug1("pth_spawn: leave");

    /* the returned thread id is just the pointer
       to the thread control block... */
    return t;
}

pth_t pth_spawn(pth_attr_t attr, void *(*func)(void *), void *arg)
{
    pth_t t;

    if ((t = pth_spawn_common(attr, func, arg)) == NULL)
        return NULL;

    /* bind the thread to the spawning scheduler (its home for its lifetime)
       and insert it into the "new queue" where the scheduler will pick it
       up for dispatching */
    t->sched_home = pth_gsched_active;
    if (func != pth_scheduler) {
        t->state = PTH_STATE_NEW;
        pth_pqueue_insert(&pth_NQ, t->prio, t);
    }
    return t;
}

/* spawn a thread onto an explicitly chosen scheduler */
pth_t pth_spawn_on(int sid, pth_attr_t attr, void *(*func)(void *), void *arg)
{
    pth_gsched_t *g;
    pth_t t;

    if (sid < 0 || sid >= pth_atomic_load(&pth_gsched_ntab))
        return pth_error((pth_t)NULL, EINVAL);
    g = pth_gsched_tab[sid];
    if (g == pth_gsched_active)
        return pth_spawn(attr, func, arg);
    if (func == NULL)
        return pth_error((pth_t)NULL, EINVAL);
    if ((t = pth_spawn_common(attr, func, arg)) == NULL)
        return NULL;

    /* bind the thread to the target scheduler and hand it over through
       the target's inbox (only the home scheduler touches its queues) */
    t->sched_home = g;
    t->state = PTH_STATE_NEW;
    if (!pth_gsched_post(g, PTH_GMSG_SPAWN, t)) {
        pth_tcb_free(t);
        return pth_error((pth_t)NULL, ENOMEM);
    }
    return t;
}

/* returns the current thread */
pth_t pth_self(void)
{
    return pth_current;
}

#if PTH_HAVE_POSIX
/* record a per-thread raised signal on the thread's home scheduler; runs
   either directly (same-scheduler pth_raise) or from the home scheduler's
   inbox drain for a cross-scheduler request. The event manager promotes a
   thread waiting on PTH_EVENT_SIGS once its sigpending set changes. */
intern void pth_raise_local(pth_t t, int sig)
{
    if (!pth_thread_exists(t))
        return;
    if (t->state == PTH_STATE_DEAD)
        return;
    if (!sigismember(&t->sigpending, sig)) {
        sigaddset(&t->sigpending, sig);
        t->sigpendcnt++;
    }
    return;
}

/* raise a signal for a thread */
int pth_raise(pth_t t, int sig)
{
    struct sigaction sa;

    if (t == NULL || t == pth_current || (sig < 0 || sig > PTH_NSIG))
        return pth_error(FALSE, EINVAL);
    if (t->sched_home != pth_gsched_active) {
        /* cross-scheduler: deliver through the target's home scheduler */
        if (sig == 0)
            return TRUE; /* existence test: caller holds a live handle */
        if (sigaction(sig, NULL, &sa) == 0 && sa.sa_handler == SIG_IGN)
            return TRUE; /* globally ignored: nothing to do */
        if (!pth_gsched_post_raise(t->sched_home, t, sig))
            return pth_error(FALSE, EAGAIN);
        return TRUE;
    }
    if (sig == 0)
        /* just test whether thread exists */
        return pth_thread_exists(t);
    else {
        /* raise signal for thread */
        if (sigaction(sig, NULL, &sa) != 0)
            return FALSE;
        if (sa.sa_handler == SIG_IGN)
            return TRUE; /* fine, nothing to do, sig is globally ignored */
        if (!sigismember(&t->sigpending, sig)) {
            sigaddset(&t->sigpending, sig);
            t->sigpendcnt++;
        }
        pth_yield(t);
        return TRUE;
    }
}

#endif
/* check whether a thread exists */
intern int pth_thread_exists(pth_t t)
{
    if (!pth_pqueue_contains(&pth_NQ, t))
        if (!pth_pqueue_contains(&pth_RQ, t))
            if (!pth_pqueue_contains(&pth_WQ, t))
                if (!pth_pqueue_contains(&pth_SQ, t))
                    if (!pth_pqueue_contains(&pth_DQ, t))
                        return pth_error(FALSE, ESRCH); /* not found */
    return TRUE;
}

/* cleanup a particular thread */
intern void pth_thread_cleanup(pth_t thread)
{
    pth_t current_saved;

    /* Run the target thread's cleanup handlers, TSD destructors and mutex
       release *as if it were the current thread*. This matters for
       asynchronous cancellation, where this runs from another (e.g. the
       scheduler's) context: the internal sync-primitive wait cleanups and
       pth_mutex_releaseall() consult pth_current to identify the waiter /
       lock owner, so without this they would touch the wrong thread (leaving
       the cancelled thread stranded in a primitive wait queue, or failing to
       release a mutex it holds). It is also correct POSIX semantics: cleanup
       handlers and destructors run in the cancelled thread's context. When
       called from pth_exit()/pth_kill() pth_current already equals thread, so
       this is a no-op there. No context switch occurs in the body. */
    current_saved = pth_current;
    pth_current = thread;

    /* run the cleanup handlers */
    if (thread->cleanups != NULL)
        pth_cleanup_popall(thread, TRUE);

    /* run the specific data destructors */
    if (thread->data_value != NULL)
        pth_key_destroydata(thread);

    /* release still acquired mutex variables */
    pth_mutex_releaseall(thread);

    pth_current = current_saved;
    return;
}

/* terminate the current thread */
static int pth_exit_cb(void *arg)
{
    int rc;

    /* BE CAREFUL HERE: THIS FUNCTION EXECUTES
       FROM WITHIN THE _SCHEDULER_ THREAD! */

    /* calculate number of still existing threads in system. Only
       skipped queue is pth_DQ (dead queue). This queue does not
       count here, because those threads are non-detached but already
       terminated ones -- and if we are the only remaining thread (which
       also wants to terminate and not join those threads) we can signal
       us through the scheduled event (for which we are running as the
       test function inside the scheduler) that the whole process can
       terminate now. */
    rc = 0;
    rc += pth_pqueue_elements(&pth_NQ);
    rc += pth_pqueue_elements(&pth_RQ);
    rc += pth_pqueue_elements(&pth_WQ);
    rc += pth_pqueue_elements(&pth_SQ);

    if (rc == 1 /* just our main thread */)
        return TRUE;
    else
        return FALSE;
}
void pth_exit(void *value)
{
    pth_event_t ev;

    pth_debug2("pth_exit: marking thread \"%s\" as dead", pth_current->name);

    /* the main thread is special, because its termination
       would terminate the whole process, so we have to delay 
       its termination until it is really the last thread */
    if (pth_current == pth_main) {
        if (!pth_exit_cb(NULL)) {
            ev = pth_event(PTH_EVENT_FUNC, pth_exit_cb);
            pth_wait(ev);
            pth_event_free(ev, PTH_FREE_THIS);
        }
    }

    /* execute cleanups */
    pth_thread_cleanup(pth_current);

    if (pth_current != pth_main) {
        /*
         * Now mark the current thread as dead, explicitly switch into the
         * scheduler and let it reap the current thread structure; we can't
         * free it here, or we'd be running on a stack which malloc() regards
         * as free memory, which would be a somewhat perilous situation.
         */
        pth_current->join_arg = value;
        pth_current->state = PTH_STATE_DEAD;
        pth_debug2("pth_exit: switching from thread \"%s\" to scheduler", pth_current->name);
        pth_mctx_switch(&pth_current->mctx, &pth_sched->mctx);
    }
    else {
        /*
         * main thread is special: exit the _process_
         * [double-casted to avoid warnings because of size]
         */
        pth_kill();
        exit((int)(intptr_t)value);
    }

    /* NOTREACHED */
    abort();
}

/* dequeue us from a foreign thread's join wait queue if we get cancelled
   inside pth_wait(3), so the dying thread's scheduler never dereferences
   our freed thread control block */
static void pth_join_cleanup(void *arg)
{
    pth_t tid = (pth_t)arg;
    pth_spin_lock(&tid->join_lock);
    pth_waitq_settle(pth_current, pth_waitq_remove(&tid->join_waitq, pth_current));
    pth_spin_unlock(&tid->join_lock);
    return;
}

/* waits for the termination of the specified thread */
int pth_join(pth_t tid, void **value)
{
    pth_event_t ev;
    static pth_key_t ev_key = PTH_KEY_INIT;

    pth_debug2("pth_join: joining thread \"%s\"", tid == NULL ? "-ANY-" : tid->name);
    if (tid == pth_current)
        return pth_error(FALSE, EDEADLK);
    if (tid != NULL && !tid->joinable)
        return pth_error(FALSE, EINVAL);
    if (tid != NULL && tid->sched_home != pth_gsched_active) {
        /* cross-scheduler join: park on the target thread's per-TCB notify
           queue, which its home scheduler drains when the thread dies. Then
           read the return value and ask that scheduler to reap the TCB (it
           owns the dead thread's control block; see MULTISCHED-DESIGN.md).
           NOTE: a thread joined across schedulers must have exactly one
           joiner and must not also be subject to join-any on its own
           scheduler (same single-joiner rule as classic pth_join). */
        void *arg;
        pth_spin_lock(&tid->join_lock);
        if (!tid->join_done) {
            ev = pth_event(PTH_EVENT_NOTIFY|PTH_MODE_STATIC, &ev_key, (void *)tid);
            pth_current->wq_event = ev;
            pth_waitq_append(&tid->join_waitq, pth_current);
            pth_spin_unlock(&tid->join_lock);
            pth_cleanup_push(pth_join_cleanup, tid);
            pth_wait(ev);
            pth_cleanup_pop(FALSE);
            pth_spin_lock(&tid->join_lock);
            /* no-op if the dying scheduler already dequeued us */
            pth_waitq_settle(pth_current, pth_waitq_remove(&tid->join_waitq, pth_current));
        }
        arg = tid->join_arg;
        pth_spin_unlock(&tid->join_lock);
        if (value != NULL)
            *value = arg;
        pth_gsched_post(tid->sched_home, PTH_GMSG_REAP, tid);
        return TRUE;
    }
    if (pth_ctrl(PTH_CTRL_GETTHREADS) == 1)
        return pth_error(FALSE, EDEADLK);
    if (tid == NULL)
        tid = pth_pqueue_head(&pth_DQ);
    if (tid == NULL || (tid != NULL && tid->state != PTH_STATE_DEAD)) {
        ev = pth_event(PTH_EVENT_TID|PTH_UNTIL_TID_DEAD|PTH_MODE_STATIC, &ev_key, tid);
        pth_wait(ev);
    }
    if (tid == NULL)
        tid = pth_pqueue_head(&pth_DQ);
    if (tid == NULL || (tid != NULL && tid->state != PTH_STATE_DEAD))
        return pth_error(FALSE, EIO);
    if (value != NULL)
        *value = tid->join_arg;
    pth_pqueue_delete(&pth_DQ, tid);
    pth_tcb_free(tid);
    return TRUE;
}

/* delegates control back to scheduler for context switches */
int pth_yield(pth_t to)
{
    pth_pqueue_t *q = NULL;

    pth_debug2("pth_yield: enter from thread \"%s\"", pth_current->name);

    /* a given thread has to be new or ready or we ignore the request */
    if (to != NULL) {
        if (to->sched_home != pth_gsched_active) {
            /* cross-scheduler yield-to: we cannot favour a thread that runs on
               another scheduler, so hand its home scheduler a hint to bump it
               and then simply yield our own scheduler (like pth_yield(NULL)) */
            (void)pth_gsched_post(to->sched_home, PTH_GMSG_FAVOR, to);
        }
        else {
            switch (to->state) {
                case PTH_STATE_NEW:    q = &pth_NQ; break;
                case PTH_STATE_READY:  q = &pth_RQ; break;
                default:               q = NULL;
            }
            if (q == NULL || !pth_pqueue_contains(q, to))
                return pth_error(FALSE, EINVAL);
            /* give a favored thread maximum priority in his queue */
            pth_pqueue_favorite(q, to);
        }
    }

    /* switch to scheduler */
    if (to != NULL)
        pth_debug2("pth_yield: give up control to scheduler "
                   "in favour of thread \"%s\"", to->name);
    else
        pth_debug1("pth_yield: give up control to scheduler");
    pth_mctx_switch(&pth_current->mctx, &pth_sched->mctx);
    pth_debug1("pth_yield: got back control from scheduler");

    pth_debug2("pth_yield: leave to thread \"%s\"", pth_current->name);
    return TRUE;
}

/* move a thread we own onto the suspend queue; runs directly (same scheduler)
   or from the home scheduler's inbox drain for a cross-scheduler request */
intern int pth_suspend_local(pth_t t)
{
    pth_pqueue_t *q;

    if (t == pth_sched)
        return pth_error(FALSE, EPERM);
    /* the thread may have terminated since a cross-scheduler request was
       posted; pth_thread_exists() only compares queue node addresses, so it
       is safe even if the TCB was freed */
    if (!pth_thread_exists(t))
        return pth_error(FALSE, ESRCH);
    switch (t->state) {
        case PTH_STATE_NEW:     q = &pth_NQ; break;
        case PTH_STATE_READY:   q = &pth_RQ; break;
        case PTH_STATE_WAITING: q = &pth_WQ; break;
        default:                q = NULL;
    }
    if (q == NULL)
        return pth_error(FALSE, EPERM);
    if (!pth_pqueue_contains(q, t))
        return pth_error(FALSE, ESRCH);
    pth_pqueue_delete(q, t);
    pth_pqueue_insert(&pth_SQ, PTH_PRIO_STD, t);
    pth_debug2("pth_suspend: suspend thread \"%s\"\n", t->name);
    return TRUE;
}

/* suspend a thread until its again manually resumed */
int pth_suspend(pth_t t)
{
    if (t == NULL)
        return pth_error(FALSE, EINVAL);
    if (t == pth_sched || t == pth_current)
        return pth_error(FALSE, EPERM);
    if (t->sched_home != pth_gsched_active) {
        /* cross-scheduler: hand the request to the target's home scheduler,
           which owns its run queues. Carried out asynchronously (a request);
           if the target is momentarily running on its scheduler it is back in
           a queue by the time the message is drained. */
        if (!pth_gsched_post(t->sched_home, PTH_GMSG_SUSPEND, t))
            return pth_error(FALSE, EAGAIN);
        return TRUE;
    }
    return pth_suspend_local(t);
}

/* move a thread we own off the suspend queue back to its live queue */
intern int pth_resume_local(pth_t t)
{
    pth_pqueue_t *q;

    if (t == pth_sched)
        return pth_error(FALSE, EPERM);
    if (!pth_pqueue_contains(&pth_SQ, t))
        return pth_error(FALSE, EPERM);
    pth_pqueue_delete(&pth_SQ, t);
    switch (t->state) {
        case PTH_STATE_NEW:     q = &pth_NQ; break;
        case PTH_STATE_READY:   q = &pth_RQ; break;
        case PTH_STATE_WAITING: q = &pth_WQ; break;
        default:                q = NULL;
    }
    pth_pqueue_insert(q, PTH_PRIO_STD, t);
    pth_debug2("pth_resume: resume thread \"%s\"\n", t->name);
    return TRUE;
}

/* resume a previously suspended thread */
int pth_resume(pth_t t)
{
    if (t == NULL)
        return pth_error(FALSE, EINVAL);
    if (t == pth_sched || t == pth_current)
        return pth_error(FALSE, EPERM);
    if (t->sched_home != pth_gsched_active) {
        if (!pth_gsched_post(t->sched_home, PTH_GMSG_RESUME, t))
            return pth_error(FALSE, EAGAIN);
        return TRUE;
    }
    return pth_resume_local(t);
}

/* yield-to hint applied on a thread's own scheduler (see pth_yield) */
intern void pth_favor_local(pth_t t)
{
    pth_pqueue_t *q;

    if (!pth_thread_exists(t))
        return;
    switch (t->state) {
        case PTH_STATE_NEW:   q = &pth_NQ; break;
        case PTH_STATE_READY: q = &pth_RQ; break;
        default:              return;
    }
    if (pth_pqueue_contains(q, t))
        pth_pqueue_favorite(q, t);
    return;
}
#if PTH_HAVE_POSIX

/* switch a filedescriptor's I/O mode */
int pth_fdmode(int fd, int newmode)
{
    int fdmode;
    int oldmode;

    /* retrieve old mode (usually a very cheap operation) */
    if ((fdmode = fcntl(fd, F_GETFL, NULL)) == -1)
        oldmode = PTH_FDMODE_ERROR;
    else if (fdmode & O_NONBLOCKING)
        oldmode = PTH_FDMODE_NONBLOCK;
    else
        oldmode = PTH_FDMODE_BLOCK;

    /* set new mode (usually a more expensive operation) */
    if (oldmode == PTH_FDMODE_BLOCK && newmode == PTH_FDMODE_NONBLOCK)
        fcntl(fd, F_SETFL, (fdmode | O_NONBLOCKING));
    if (oldmode == PTH_FDMODE_NONBLOCK && newmode == PTH_FDMODE_BLOCK)
        fcntl(fd, F_SETFL, (fdmode & ~(O_NONBLOCKING)));

    /* return old mode */
    return oldmode;
}
#endif

/* wait for specific amount of time */
int pth_nap(pth_time_t naptime)
{
#if !PTH_HAVE_POSIX
    return pth_fiber_nap(naptime);
#else
    pth_time_t until;
    pth_event_t ev;
    static pth_key_t ev_key = PTH_KEY_INIT;

    if (pth_time_cmp(&naptime, PTH_TIME_ZERO) == 0)
        return pth_error(FALSE, EINVAL);
    pth_time_set(&until, PTH_TIME_NOW);
    pth_time_add(&until, &naptime);
    ev = pth_event(PTH_EVENT_TIME|PTH_MODE_STATIC, &ev_key, until);
    pth_wait(ev);
    return TRUE;
#endif
}

/* runs a constructor once */
/*
 * pth_once uses the control word as a small atomic state machine so that,
 * under multi-scheduler (MP) operation, concurrent callers run the
 * constructor exactly once: 0 = uninitialized (== PTH_ONCE_INIT), 1 =
 * initialization in progress, 2 = done. The winner of the 0->1 CAS runs the
 * constructor and publishes 2; the losers wait cooperatively until they
 * observe 2 (POSIX requires the constructor to have completed on return). We
 * do not hold a lock across the user constructor, which may itself call back
 * into Pth or block.
 */
/* If the once initializer does not complete (its thread is cancelled or exits
   non-locally via pth_exit), reset the control from IN_PROGRESS back to
   UNINITIALIZED so a later caller retries -- POSIX requires cancellation inside
   the init routine to leave the control as if pth_once() was never called.
   Registered as a cleanup handler around the initializer; on normal completion
   it is popped without executing. */
intern void pth_once_cleanup(void *arg)
{
    pth_atomic_store((pth_atomic_t *)arg, 0);
    return;
}

int pth_once(pth_once_t *oncectrl, void (*constructor)(void *), void *arg)
{
    if (oncectrl == NULL || constructor == NULL)
        return pth_error(FALSE, EINVAL);
    for (;;) {
        int st = pth_atomic_load(oncectrl);
        if (st == 2)
            return TRUE;                      /* already initialized */
        if (st == 0) {
            if (pth_atomic_cas(oncectrl, 0, 1)) {
                pth_cleanup_push(pth_once_cleanup, oncectrl);
                constructor(arg);             /* we won: run it once */
                pth_cleanup_pop(FALSE);       /* completed: keep IN_PROGRESS -> DONE */
                pth_atomic_store(oncectrl, 2);
                return TRUE;
            }
            /* lost the race; loop and observe the new state */
        }
        else /* st == 1: another caller is initializing */
            pth_yield(NULL);                  /* wait cooperatively for it */
    }
}

