/* HOST_TLS must give each host thread its own copy. MinGW's GCC once took
 * __declspec(thread) and silently made it a shared global: a new guest thread
 * then saw its creator's baton depth, took the CPU it did not hold, and two
 * guests ran on one register file. */
#include "../src/hle/host_thread.h"

static HOST_TLS int g_mine;
static int g_seen = -1;

static void *peek(void *arg) {
    (void)arg;
    g_seen = g_mine;        /* a fresh thread's copy: zero */
    return NULL;
}

int main(void) {
    host_thread t;
    g_mine = 7;
    if (host_thread_create(&t, 1 << 16, peek, NULL)) { puts("FAIL: thread create"); return 1; }
    host_thread_join(t);
    if (g_seen != 0) { printf("FAIL: thread saw %d, HOST_TLS is shared\n", g_seen); return 1; }
    puts("host_tls: ok");
    return 0;
}
