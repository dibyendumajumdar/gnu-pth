/* Native Windows socket readiness and scheduler notification. */
#include "pth_p.h"
#include "wepoll/wepoll.h"

typedef struct pth_win_poll win_poll;
typedef struct pth_win_slot slot;

/* Slots have stable addresses. Only the owner updates its waiter lists.
   The process-wide hash serializes first use, foreign access and close. */
struct pth_win_slot {
    SOCKET fd;
    win_poll *owner;
    slot *next;                 /* hash chain or owner's free list */
    uint32_t index, generation, mask;
    uint64_t identity;          /* stable across rearming, invalidated on close */
    pth_event_t waiters;
};

struct pth_win_poll {
    HANDLE port;
    SOCKET reader, writer;
    slot **slots;
    slot *unused;
    uint32_t count, capacity, active;
    uint64_t next_identity;
    unsigned long fallback_waits;
#ifdef PTH_WIN_TEST
    HANDLE entered, release;
#endif
};

static SRWLOCK registry_lock = SRWLOCK_INIT;
static slot *owners[1024];

/* Called under registry_lock. */
static slot **lookup(SOCKET fd)
{
    uintptr_t hash = fd ^ (fd >> 32);
    slot **link = &owners[((hash >> 2) ^ (hash >> 12)) % 1024];
    while (*link && (*link)->fd != fd)
        link = &(*link)->next;
    return link;
}

static slot *allocate_slot(win_poll *p)
{
    slot *s = p->unused;
    if (s) {
        p->unused = s->next;
        return s;
    }
    if (p->count == p->capacity) {
        uint32_t cap = p->capacity ? p->capacity * 2 : 32;
        slot **slots;
        if (cap <= p->capacity)
            return NULL;
        slots = realloc(p->slots, cap * sizeof(*slots));
        if (!slots)
            return NULL;
        p->slots = slots;
        p->capacity = cap;
    }
    s = calloc(1, sizeof(*s));
    if (s) {
        s->owner = p;
        s->index = p->count;
        p->slots[p->count++] = s;
    }
    return s;
}

static uint32_t interests(pth_event_t ev)
{
    uint32_t mask = 0;
    if (ev->ev_goal & PTH_UNTIL_FD_READABLE)
        mask |= EPOLLIN | EPOLLRDHUP;
    if (ev->ev_goal & PTH_UNTIL_FD_WRITEABLE)
        mask |= EPOLLOUT;
    if (ev->ev_goal & PTH_UNTIL_FD_EXCEPTION)
        mask |= EPOLLPRI;
    return mask;
}

static uint64_t token(slot *s)
{
    return ((uint64_t)s->generation << 32) | s->index;
}

/* Zero is reserved for the scheduler notification socket. Each ADD uses
   a fresh generation, including rearming the same SOCKET after a timeout. */
static int set_mask(slot *s, uint32_t mask)
{
    win_poll *p = s->owner;
    struct epoll_event e = {0};
    int op;
    if (mask == s->mask)
        return TRUE;
    if (!s->mask && ++s->generation == 0)
        ++s->generation;
    e.data.u64 = token(s);
    e.events = mask;
    op = !mask ? EPOLL_CTL_DEL : s->mask ? EPOLL_CTL_MOD : EPOLL_CTL_ADD;
#ifdef PTH_WIN_TEST
    if (pth_test_fail(FAIL_CTL, pth_sched_id()))
        return pth_error(FALSE, ENOMEM);
#endif
    if (epoll_ctl(p->port, op, s->fd, &e) != 0)
        return FALSE;
    if (!s->mask)
        ++p->active;
    if (!mask)
        --p->active;
    s->mask = mask;
    return TRUE;
}

/* Stop watching a socket whose registration can no longer be changed. */
static void force_off(slot *s)
{
    struct epoll_event e = {0};
    if (!s->mask)
        return;
    epoll_ctl(s->owner->port, EPOLL_CTL_DEL, s->fd, &e);
    s->mask = 0;
    --s->owner->active;
}

static void unlink_slot(slot **link)
{
    slot *s = *link;
    *link = s->next;
    s->fd = INVALID_SOCKET;
    s->identity = 0;
    s->next = s->owner->unused;
    s->owner->unused = s;
}

/* Called under registry_lock. A socket gets an owner even when the first
   I/O completes immediately and never needs a wepoll registration. */
static slot *claim(win_poll *p, SOCKET fd, uint32_t mask)
{
    slot **link = lookup(fd);
    slot *s = *link;
    int fresh = !s;
    if (s && s->owner != p) {
        errno = EBUSY;
        WSASetLastError(WSAEINPROGRESS);
        return NULL;
    }
    if (fresh) {
        s = allocate_slot(p);
        if (!s) {
            pth_winsock_error(WSA_NOT_ENOUGH_MEMORY);
            return NULL;
        }
        s->fd = fd;
        s->next = NULL;
        *link = s;
    }
    if (mask) {
        if (!set_mask(s, s->mask | mask)) {
            if (fresh)
                unlink_slot(link);
            return NULL;
        }
    }
    else if (!s->identity) {
        u_long on = 1;
        if (ioctlsocket(fd, FIONBIO, &on) == SOCKET_ERROR) {
            int error = WSAGetLastError();
            if (fresh)
                unlink_slot(link);
            pth_winsock_error(error);
            return NULL;
        }
        s->identity = ++p->next_identity;
    }
    return s;
}

/* Established connections can do I/O on different schedulers concurrently.
   The exclusive registry lock is needed only for first use and changes. */
intern uint64_t pth_socket_identity(SOCKET fd)
{
    slot *s;
    uint64_t identity;
    AcquireSRWLockShared(&registry_lock);
    s = *lookup(fd);
    identity = s && s->owner == pth_gsched_active->winpoll ? s->identity : 0;
    ReleaseSRWLockShared(&registry_lock);
    return identity;
}

intern uint64_t pth_socket_prepare(SOCKET fd)
{
    uint64_t identity;
    slot *s;
    if (!pth_initialized && !pth_init())
        return 0;
    pth_cancel_point();
    identity = pth_socket_identity(fd);
    if (identity)
        return identity;
    AcquireSRWLockExclusive(&registry_lock);
    s = claim(pth_gsched_active->winpoll, fd, 0);
    identity = s ? s->identity : 0;
    ReleaseSRWLockExclusive(&registry_lock);
    return identity;
}

static int attach_one(win_poll *p, pth_event_t ev)
{
    SOCKET fd = ev->ev_args.FD.fd;
    uint32_t mask = interests(ev);
    slot *s;
    if (fd == INVALID_SOCKET || !mask)
        return pth_error(FALSE, fd == INVALID_SOCKET ? EBADF : EINVAL);
    AcquireSRWLockExclusive(&registry_lock);
    s = claim(p, fd, mask);
    ReleaseSRWLockExclusive(&registry_lock);
    if (!s)
        return FALSE;
    ev->ev_args.FD.slot = s;
    ev->ev_args.FD.next = s->waiters;
    s->waiters = ev;
    return TRUE;
}

static void refresh(slot *s)
{
    uint32_t mask = 0;
    pth_event_t ev;
    for (ev = s->waiters; ev; ev = ev->ev_args.FD.next)
        if (ev->ev_status == PTH_STATUS_PENDING)
            mask |= interests(ev);
    if (set_mask(s, mask))
        return;
    /* wepoll ran out of memory, or the socket was closed natively while
       registered. It cannot be watched any longer: fail its waiters
       instead of leaving them parked. The event manager scans the
       waiting queue again before it next blocks. */
    for (ev = s->waiters; ev; ev = ev->ev_args.FD.next)
        if (ev->ev_status == PTH_STATUS_PENDING)
            ev->ev_status = PTH_STATUS_FAILED;
    force_off(s);
}

intern void pth_wepoll_detach(pth_event_t ring)
{
    pth_event_t ev = ring;
    if (!ring)
        return;
    do {
        if (ev->ev_type == PTH_EVENT_FD && ev->ev_args.FD.slot) {
            slot *s = ev->ev_args.FD.slot;
            pth_event_t *link = &s->waiters;
            while (*link != ev)
                link = &(*link)->ev_args.FD.next;
            *link = ev->ev_args.FD.next;
            ev->ev_args.FD.slot = NULL;
            ev->ev_args.FD.next = NULL;
            refresh(s);
        }
        ev = ev->ev_next;
    } while (ev != ring);
}

intern int pth_wepoll_attach(pth_event_t ring)
{
    pth_event_t ev = ring;
    do {
        if (ev->ev_type == PTH_EVENT_FD &&
            !attach_one(pth_gsched_active->winpoll, ev)) {
            int error = errno;
            ev->ev_status = PTH_STATUS_FAILED;
            pth_wepoll_detach(ring);
            return pth_error(FALSE, error);
        }
        ev = ev->ev_next;
    } while (ev != ring);
    return TRUE;
}

int pth_socket_close(pth_socket_t fd)
{
    slot **link, *s;
    int rc, error;
    if (!pth_initialized || fd == INVALID_SOCKET)
        return pth_winsock_error(WSAENOTSOCK);
    AcquireSRWLockExclusive(&registry_lock);
    link = lookup(fd);
    s = *link;
    if (s) {
        if (s->owner != pth_gsched_active->winpoll) {
            ReleaseSRWLockExclusive(&registry_lock);
            WSASetLastError(WSAEINPROGRESS);
            return pth_error(-1, EBUSY);
        }
        /* Close even if the registration cannot be removed cleanly. */
        if (!set_mask(s, 0))
            force_off(s);
        while (s->waiters) {
            pth_event_t ev = s->waiters;
            s->waiters = ev->ev_args.FD.next;
            ev->ev_args.FD.slot = NULL;
            ev->ev_args.FD.next = NULL;
            ev->ev_status = PTH_STATUS_FAILED;
        }
    }
    rc = closesocket(fd);
    error = rc == SOCKET_ERROR ? WSAGetLastError() : 0;
    if (!rc && s)
        unlink_slot(link);
    ReleaseSRWLockExclusive(&registry_lock);
    return rc == SOCKET_ERROR ? pth_winsock_error(error) : 0;
}

#ifdef PTH_MP
static int make_pair(win_poll *p)
{
    struct sockaddr_in addr = {0}, peer, client;
    int len = sizeof(addr);
    BOOL on = TRUE;
    u_long nb = 1;
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET)
        return FALSE;
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    p->writer = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (p->writer == INVALID_SOCKET ||
        setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (char *)&on, sizeof(on)) ||
        bind(listener, (struct sockaddr *)&addr, len) ||
        getsockname(listener, (struct sockaddr *)&addr, &len) ||
        listen(listener, 1) ||
        connect(p->writer, (struct sockaddr *)&addr, len) ||
        getsockname(p->writer, (struct sockaddr *)&client, &len)) {
        closesocket(listener);
        return FALSE;
    }
    p->reader = accept(listener, (struct sockaddr *)&peer, &len);
    closesocket(listener);
    return p->reader != INVALID_SOCKET &&
           peer.sin_family == AF_INET && peer.sin_port == client.sin_port &&
           peer.sin_addr.s_addr == client.sin_addr.s_addr &&
           !setsockopt(p->writer, IPPROTO_TCP, TCP_NODELAY, (char *)&on, sizeof(on)) &&
           !ioctlsocket(p->reader, FIONBIO, &nb) && !ioctlsocket(p->writer, FIONBIO, &nb);
}

static int register_wake(win_poll *p)
{
    struct epoll_event e = {0};
    e.events = EPOLLIN;
    return make_pair(p) && !epoll_ctl(p->port, EPOLL_CTL_ADD, p->reader, &e);
}
#endif

intern int pth_wepoll_init(pth_gsched_t *g)
{
    WSADATA data;
    win_poll *p = calloc(1, sizeof(*p));
    if (!p)
        return pth_error(FALSE, ENOMEM);
    if (WSAStartup(MAKEWORD(2, 2), &data)) {
        free(p);
        return pth_error(FALSE, EAGAIN);
    }
    g->winpoll = p;
    p->reader = p->writer = INVALID_SOCKET;
    p->port = epoll_create1(0);
    if (!p->port)
        goto failed;
#ifdef PTH_WIN_TEST
    if (pth_test_fail(FAIL_POLLER, g->id))
        goto failed;
#endif
#ifdef PTH_MP
    if (!register_wake(p))
        goto failed;
#ifdef PTH_WIN_TEST
    if (pth_test_fail(FAIL_WAKE, g->id))
        goto failed;
#endif
#endif
    return TRUE;

failed:
    pth_wepoll_kill(g);
    return pth_error(FALSE, EAGAIN);
}

intern void pth_wepoll_kill(pth_gsched_t *g)
{
    win_poll *p = g->winpoll;
    uint32_t i;
    if (!p)
        return;
    if (p->port)
        epoll_close(p->port);
    if (p->reader != INVALID_SOCKET)
        closesocket(p->reader);
    if (p->writer != INVALID_SOCKET)
        closesocket(p->writer);
    AcquireSRWLockExclusive(&registry_lock);
    for (i = 0; i < p->count; ++i) {
        slot *s = p->slots[i];
        if (s->fd != INVALID_SOCKET)
            *lookup(s->fd) = s->next;
        free(s);
    }
    ReleaseSRWLockExclusive(&registry_lock);
    free(p->slots);
    free(p);
    g->winpoll = NULL;
    WSACleanup();
}

intern void pth_wepoll_notify(pth_gsched_t *g)
{
    DWORD saved;
    int error = 0;
    /* A loopback send costs far more than the work it announces. Only a
       scheduler that has declared it is about to block needs one, and one
       byte per sleep is enough: whoever clears the flag sends it. The
       scheduler rechecks all its inputs after setting the flag (see
       pth_sched_eventmanager), so a producer that finds it clear has
       published in time to be seen. */
#ifdef PTH_MP
    /* Ends the target's idle spin early. Some notifications announce
       work the spin cannot see for itself, such as a message on a port. */
    pth_atomic_store(&g->nudged, 1);
    if (!pth_atomic_cas(&g->sleeping, 1, 0))
        return;
#endif
    saved = GetLastError();
#ifdef PTH_WIN_TEST
    if (pth_test_fail(FAIL_NOTIFY, g->id))
        error = WSAENOBUFS;
    else
#endif
    if (send(g->winpoll->writer, "!", 1, 0) != 1)
        error = WSAGetLastError();
    /* A full buffer means earlier bytes are outstanding. Without buffer
       space the byte is lost, and the target's watchdog rechecks its inbox
       within a second. Any other failure means the pair is broken. */
    if (error && error != WSAEWOULDBLOCK && error != WSAENOBUFS)
        pth_win_fatal("scheduler notification socket failed on send");
    SetLastError(saved);
}

static void drain(win_poll *p)
{
    char buf[1024];
    int n;
    do {
        n = recv(p->reader, buf, sizeof(buf), 0);
    } while (n > 0);
    if (n == 0)
        pth_win_fatal("scheduler notification socket was closed");
    if (WSAGetLastError() != WSAEWOULDBLOCK && WSAGetLastError() != WSAENOBUFS)
        pth_win_fatal("scheduler notification socket failed on receive");
}

static void dispatch(win_poll *p, uint64_t id, uint32_t events)
{
    uint32_t index = (uint32_t)id;
    slot *s;
    pth_event_t ev;
    if (index >= p->count)
        return;
    s = p->slots[index];
    if (!s->mask || token(s) != id)
        return;
    for (ev = s->waiters; ev; ev = ev->ev_args.FD.next)
        if (events & (interests(ev) | EPOLLERR | EPOLLHUP))
            ev->ev_status = PTH_STATUS_OCCURRED;
    /* Suspended waiters may remain outside the run queues indefinitely. */
    refresh(s);
}

intern void pth_wepoll_wait(pth_gsched_t *g, int timeout)
{
    win_poll *p = g->winpoll;
    struct epoll_event events[64];
    int n, i, watchdog = FALSE;
    if (timeout == 0 && !p->active)
        return;
#ifdef PTH_MP
    /* Bring-up watchdog. A full nonblocking send buffer implies earlier
       bytes are outstanding. Recheck the inbox even if no byte arrives. */
    if (timeout < 0 || timeout > 1000) {
        watchdog = TRUE;
        timeout = 1000;
    }
#else
    if (!p->active) {
        Sleep(timeout < 0 ? INFINITE : (DWORD)timeout);
        return;
    }
#endif
#ifdef PTH_WIN_TEST
    if (timeout && p->entered) {
        SetEvent(p->entered);
        if (WaitForSingleObject(p->release, 5000) != WAIT_OBJECT_0)
            abort();
        p->entered = NULL;
    }
#endif
#ifdef PTH_WIN_TEST
    if (pth_test_fail(FAIL_WAIT, g->id)) {
        n = -1;
        errno = ENOMEM;
    }
    else
#endif
    n = epoll_wait(p->port, events, 64, timeout);
    if (n < 0) {
        /* Resource exhaustion passes. Back off briefly and let the event
           manager recompute its deadlines and try again. */
        if (errno != ENOMEM)
            pth_win_fatal("epoll_wait failed");
        if (timeout)
            Sleep(1);
        return;
    }
    if (!n && watchdog)
        ++p->fallback_waits;
    for (i = 0; i < n; ++i) {
        if (events[i].data.u64 == 0)
            drain(p);
        else
            dispatch(p, events[i].data.u64, events[i].events);
    }
}

#ifdef PTH_WIN_TEST
#ifdef PTH_MP
/* Pause only the next blocking wait, after checking the inbox. */
unsigned long pth_test_wait_gate(HANDLE entered, HANDLE release)
{
    win_poll *p = pth_gsched_active->winpoll;
    p->entered = entered;
    p->release = release;
    return p->fallback_waits;
}

int pth_test_fill_wake(int sid)
{
    SOCKET writer = pth_gsched_tab[sid]->winpoll->writer;
    static const char data[16384] = {0};
    for (int i = 0; i < 1024; ++i) {
        if (send(writer, data, sizeof(data), 0) == SOCKET_ERROR)
            return WSAGetLastError() == WSAEWOULDBLOCK;
    }
    return FALSE;
}
#endif

/* Slots ever allocated by the calling scheduler. Closed sockets must
   return theirs for reuse. */
unsigned pth_test_slots(void)
{
    return pth_gsched_active->winpoll->count;
}

/* Give an idle managed socket a new identity, as if it had been closed
   and the OS had handed the same SOCKET value to a new socket. */
int pth_test_recycle(SOCKET fd)
{
    win_poll *p = pth_gsched_active->winpoll;
    slot **link, *s;
    AcquireSRWLockExclusive(&registry_lock);
    link = lookup(fd);
    s = *link;
    if (s && s->owner == p && !s->waiters && !s->mask) {
        unlink_slot(link);
        s = claim(p, fd, 0);
    }
    else
        s = NULL;
    ReleaseSRWLockExclusive(&registry_lock);
    return s != NULL;
}

/* Reproduce a late completion deterministically, independent of the OS
   handle allocator and completion ordering. */
uint64_t pth_test_token(pth_event_t ev)
{
    return token(ev->ev_args.FD.slot);
}

void pth_test_late_read(uint64_t old)
{
    dispatch(pth_gsched_active->winpoll, old, EPOLLIN);
}
#endif
