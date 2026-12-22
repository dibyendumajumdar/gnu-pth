#include <pth.h>

#if PTH_HAVE_POSIX
#error Unexpected POSIX features on native Windows
#endif

int main(void)
{
    pth_mutex_t mutex = PTH_MUTEX_INIT;
    pth_time_t timeout = { 0, 0 };
    return mutex.mx_count != 0 || timeout.tv_sec != 0;
}
