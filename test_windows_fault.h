/* Single-use fault injection for the instrumented Windows test library. */
enum { FAIL_WORKER = 1, FAIL_POLLER, FAIL_WAKE, FAIL_FIBER,
       FAIL_CTL, FAIL_NOTIFY, FAIL_WAIT };
void pth_test_arm(int point, int scheduler);
int pth_test_fail(int point, int scheduler);
