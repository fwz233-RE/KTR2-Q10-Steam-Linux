/* SPDX-License-Identifier: GPL-2.0-or-later
 * Real child lifecycle with mocked module syscall; never loads a module.
 */
#define main ktr2_boot_main
#define syscall mock_syscall
#define waitpid mock_waitpid
#define kill mock_kill
#define clock_gettime mock_clock_gettime
#define usleep mock_usleep
#include "init.c"
#undef main
#undef syscall
#undef waitpid
#undef kill
#undef clock_gettime
#undef usleep

extern pid_t waitpid(pid_t child, int *status, int options);
extern int kill(pid_t child, int signal_number);

static int behavior, killed, waits;
static long long clock_ms;

long mock_syscall(long number, ...)
{
    if (number != SYS_finit_module) _exit(125);
    if (behavior == 2) for (;;) pause();
    if (behavior == 1) { errno = EPERM; return -1; }
    return 0;
}

pid_t mock_waitpid(pid_t child, int *status, int options)
{
    if (options != WNOHANG) _exit(124);
    waits++;
    if (behavior == 2 && !killed) return 0;
    return waitpid(child, status, 0);
}

int mock_kill(pid_t child, int sig)
{
    killed++;
    return kill(child, sig);
}

int mock_clock_gettime(clockid_t which, struct timespec *value)
{
    if (which != CLOCK_MONOTONIC) return -1;
    clock_ms += 1000;
    value->tv_sec = clock_ms / 1000;
    value->tv_nsec = 0;
    return 0;
}

int mock_usleep(useconds_t microseconds) { (void)microseconds; return 0; }

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "module supervision failure line %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(void)
{
    behavior = 0;
    CHECK(insert_module(-1, "mock-success.ko", true) == 0);
    CHECK(waits && !killed);
    behavior = 1; waits = 0;
    CHECK(insert_module(-1, "mock-failure.ko", true) == -1 && errno == EPERM);
    CHECK(waits && !killed);
    behavior = 2; waits = 0;
    CHECK(insert_module(-1, "mock-stuck.ko", true) == -1 && errno == ETIMEDOUT);
    CHECK(waits > 1 && killed == 1);
    int status;
    CHECK(waitpid(-1, &status, WNOHANG) == -1 && errno == ECHILD);
    puts("KTR2_MODULE_SUPERVISION_OK (mock module syscall; children reaped; no device access)");
    return 0;
}
