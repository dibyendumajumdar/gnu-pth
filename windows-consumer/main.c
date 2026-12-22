/* Standalone program. Only the installed header and target are required. */
#include <pth.h>
#include <stdio.h>
#include <stdlib.h>

#if defined(EXPECT_MP) && EXPECT_MP != defined(PTH_MP)
#error Installed scheduler mode differs from requested mode
#endif

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "line %d: %s failed\n", __LINE__, #expr); \
    exit(1); \
} } while (0)

static void *receive(void *arg)
{
    pth_socket_t fd = *(pth_socket_t *)arg;
    char byte;
    CHECK(pth_recv(fd, &byte, 1, 0) == 1 && byte == 'x');
    CHECK(!pth_socket_close(fd));
    return arg;
}

int main(void)
{
    struct sockaddr_in addr = {0};
    int len = sizeof(addr);
    void *result;
    CHECK(pth_init());
#ifdef PTH_MP
    CHECK(pth_mp_init(2) && pth_sched_count() == 2);
#endif
    pth_socket_t input = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    pth_socket_t output = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    CHECK(input != INVALID_SOCKET && output != INVALID_SOCKET);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(!bind(input, (struct sockaddr *)&addr, len));
    CHECK(!getsockname(input, (struct sockaddr *)&addr, &len));
    pth_t t = pth_spawn_on(pth_sched_count() - 1, NULL, receive, &input);
    CHECK(t && pth_nap(pth_time(0, 10000)));
    CHECK(pth_sendto(output, "x", 1, 0, (struct sockaddr *)&addr, len) == 1);
    CHECK(pth_join(t, &result) && result == &input);
    CHECK(!pth_socket_close(output));
    CHECK(pth_mp_shutdown() && pth_kill());
    return 0;
}
