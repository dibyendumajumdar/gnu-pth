/* Cooperative Winsock I/O. The owning scheduler keeps sockets nonblocking. */
#include "pth_p.h"
#include <limits.h>

/* Preserve the native error as well as the Pth-facing errno. */
intern int pth_winsock_error(int error)
{
    int code;
    switch (error) {
    case WSA_NOT_ENOUGH_MEMORY: code = ENOMEM; break;
    case WSAEACCES:          code = EACCES; break;
    case WSAEADDRINUSE:      code = EADDRINUSE; break;
    case WSAEADDRNOTAVAIL:   code = EADDRNOTAVAIL; break;
    case WSAEAFNOSUPPORT:    code = EAFNOSUPPORT; break;
    case WSAEALREADY:        code = EALREADY; break;
    case WSAECONNABORTED:    code = ECONNABORTED; break;
    case WSAECONNREFUSED:    code = ECONNREFUSED; break;
    case WSAECONNRESET:      code = ECONNRESET; break;
    case WSAEDESTADDRREQ:    code = EDESTADDRREQ; break;
    case WSAEFAULT:          code = EFAULT; break;
    case WSAEHOSTDOWN:
    case WSAEHOSTUNREACH:    code = EHOSTUNREACH; break;
    case WSAEINPROGRESS:     code = EINPROGRESS; break;
    case WSAEINTR:           code = EINTR; break;
    case WSAEINVAL:          code = EINVAL; break;
    case WSAEISCONN:         code = EISCONN; break;
    case WSAEMFILE:          code = EMFILE; break;
    case WSAEMSGSIZE:        code = EMSGSIZE; break;
    case WSAENETDOWN:        code = ENETDOWN; break;
    case WSAENETRESET:       code = ENETRESET; break;
    case WSAENETUNREACH:     code = ENETUNREACH; break;
    case WSAENOBUFS:         code = ENOBUFS; break;
    case WSAENOPROTOOPT:     code = ENOPROTOOPT; break;
    case WSAENOTCONN:        code = ENOTCONN; break;
    case WSAEBADF:
    case WSAENOTSOCK:        code = EBADF; break;
    case WSAEOPNOTSUPP:      code = EOPNOTSUPP; break;
    case WSAEPROTONOSUPPORT: code = EPROTONOSUPPORT; break;
    case WSAEPROTOTYPE:      code = EPROTOTYPE; break;
    case WSAESHUTDOWN:       code = EPIPE; break;
    case WSAETIMEDOUT:       code = ETIMEDOUT; break;
    case WSAEWOULDBLOCK:     code = EAGAIN; break;
    default:                 code = EIO; break;
    }
    errno = code;
    WSASetLastError(error);
    return SOCKET_ERROR;
}

static void isolate_socket_event(void *arg)
{
    pth_event_isolate(arg);
}

/* This event lives on the waiting fiber's stack. Unlink it from the caller's
   ring before cancellation cleanup can run user handlers or delete the stack. */
static int wait_socket(SOCKET fd, uint64_t identity, unsigned long goal,
                       pth_event_t extra)
{
    struct pth_event_st event;
    int n, error, native;
    pth_event(PTH_EVENT_FD | PTH_MODE_REUSE | goal, &event, fd);
    if (extra) {
        if (!pth_cleanup_push(isolate_socket_event, &event))
            return pth_winsock_error(WSA_NOT_ENOUGH_MEMORY);
        pth_event_concat(&event, extra, NULL);
    }
    n = pth_wait(&event);
    native = WSAGetLastError();
    error = errno;
    if (extra)
        pth_cleanup_pop(TRUE);
    if (n < 0) {
        errno = error;
        WSASetLastError(native);
        return SOCKET_ERROR;
    }
    /* A different green thread may have closed and replaced this handle
       after readiness was delivered but before we got to run again. */
    if (event.ev_status == PTH_STATUS_FAILED || pth_socket_identity(fd) != identity)
        return pth_winsock_error(WSAENOTSOCK);
    if (event.ev_status != PTH_STATUS_OCCURRED)
        return pth_winsock_error(WSAEINTR);
    return 0;
}

int pth_connect_ev(pth_socket_t fd, const struct sockaddr *addr, int len,
                   pth_event_t extra)
{
    int error, size = sizeof(error);
    uint64_t identity = pth_socket_prepare(fd);
    if (!identity)
        return SOCKET_ERROR;
    if (connect(fd, addr, len) == 0)
        return 0;
    error = WSAGetLastError();
    if (error != WSAEWOULDBLOCK && error != WSAEINPROGRESS && error != WSAEALREADY)
        return pth_winsock_error(error);
    if (wait_socket(fd, identity, PTH_UNTIL_FD_WRITEABLE, extra))
        return SOCKET_ERROR;
    /* Both successful and refused connects signal readiness. */
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, (char *)&error, &size))
        return pth_winsock_error(WSAGetLastError());
    return error ? pth_winsock_error(error) : 0;
}

int pth_connect(pth_socket_t fd, const struct sockaddr *addr, int len)
{
    return pth_connect_ev(fd, addr, len, NULL);
}

pth_socket_t pth_accept_ev(pth_socket_t fd, struct sockaddr *addr, int *len,
                           pth_event_t extra)
{
    uint64_t identity = pth_socket_prepare(fd);
    if (!identity)
        return INVALID_SOCKET;
    for (;;) {
        SOCKET client = accept(fd, addr, len);
        int error;
        if (client != INVALID_SOCKET) {
            /* Leave the new socket unclaimed for dispatch to another worker. */
            u_long on = 1;
            if (ioctlsocket(client, FIONBIO, &on) == 0)
                return client;
            error = WSAGetLastError();
            closesocket(client);
            pth_winsock_error(error);
            return INVALID_SOCKET;
        }
        error = WSAGetLastError();
        if (error != WSAEWOULDBLOCK) {
            pth_winsock_error(error);
            return INVALID_SOCKET;
        }
        if (wait_socket(fd, identity, PTH_UNTIL_FD_READABLE, extra))
            return INVALID_SOCKET;
    }
}

pth_socket_t pth_accept(pth_socket_t fd, struct sockaddr *addr, int *len)
{
    return pth_accept_ev(fd, addr, len, NULL);
}

int pth_recvfrom_ev(pth_socket_t fd, void *buf, size_t len, int flags,
                    struct sockaddr *from, int *fromlen, pth_event_t extra)
{
    uint64_t identity;
    unsigned long goal = flags & MSG_OOB ? PTH_UNTIL_FD_EXCEPTION : PTH_UNTIL_FD_READABLE;
    if (len > INT_MAX)
        return pth_winsock_error(WSAEMSGSIZE);
    if (flags & MSG_WAITALL)
        return pth_winsock_error(WSAEOPNOTSUPP);
    identity = pth_socket_prepare(fd);
    if (!identity)
        return SOCKET_ERROR;
    for (;;) {
        int rc = from ? recvfrom(fd, buf, (int)len, flags, from, fromlen)
                      : recv(fd, buf, (int)len, flags);
        if (rc != SOCKET_ERROR)
            return rc;
        int error = WSAGetLastError();
        if (error != WSAEWOULDBLOCK)
            return pth_winsock_error(error);
        if (wait_socket(fd, identity, goal, extra))
            return SOCKET_ERROR;
    }
}

int pth_recvfrom(pth_socket_t fd, void *buf, size_t len, int flags,
                 struct sockaddr *from, int *fromlen)
{
    return pth_recvfrom_ev(fd, buf, len, flags, from, fromlen, NULL);
}

int pth_recv_ev(pth_socket_t fd, void *buf, size_t len, int flags, pth_event_t extra)
{
    return pth_recvfrom_ev(fd, buf, len, flags, NULL, NULL, extra);
}

int pth_recv(pth_socket_t fd, void *buf, size_t len, int flags)
{
    return pth_recv_ev(fd, buf, len, flags, NULL);
}

int pth_sendto_ev(pth_socket_t fd, const void *buf, size_t len, int flags,
                  const struct sockaddr *to, int tolen, pth_event_t extra)
{
    uint64_t identity;
    if (len > INT_MAX)
        return pth_winsock_error(WSAEMSGSIZE);
    identity = pth_socket_prepare(fd);
    if (!identity)
        return SOCKET_ERROR;
    for (;;) {
        int rc = to ? sendto(fd, buf, (int)len, flags, to, tolen)
                    : send(fd, buf, (int)len, flags);
        if (rc != SOCKET_ERROR)
            return rc; /* Preserve short writes and datagram boundaries. */
        int error = WSAGetLastError();
        if (error != WSAEWOULDBLOCK)
            return pth_winsock_error(error);
        if (wait_socket(fd, identity, PTH_UNTIL_FD_WRITEABLE, extra))
            return SOCKET_ERROR;
    }
}

int pth_sendto(pth_socket_t fd, const void *buf, size_t len, int flags,
               const struct sockaddr *to, int tolen)
{
    return pth_sendto_ev(fd, buf, len, flags, to, tolen, NULL);
}

int pth_send_ev(pth_socket_t fd, const void *buf, size_t len, int flags, pth_event_t extra)
{
    return pth_sendto_ev(fd, buf, len, flags, NULL, 0, extra);
}

int pth_send(pth_socket_t fd, const void *buf, size_t len, int flags)
{
    return pth_send_ev(fd, buf, len, flags, NULL);
}
