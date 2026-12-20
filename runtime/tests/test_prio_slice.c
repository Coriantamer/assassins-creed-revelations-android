/*
 * test_prio_slice.c - host test for the machine-lock slice of elevated-priority threads
 * (tm_machine_yield in core.c, TM_PRIO_SLICE_US).
 * Sources: runtime/src/core.c runtime/src/k32_core.c runtime/tests/host_stubs.c
 *
 *   1. normal_yields_at_once: a normal-priority thread's yield hands the machine to a queued
 *      thread straight away.
 *   2. elevated_keeps_slice (child, TM_PRIO_SLICE_US=200000 so timing is not an issue): an
 *      elevated thread's yield within the slice keeps the machine; after the slice it hands it
 *      to the queued thread.
 *   3. slice_off (child, TM_PRIO_SLICE_US=0): an elevated thread yields at once, as before.
 */
#include "tmrt.h"
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

void tm_machine_lock(void);
void tm_machine_unlock(void);
int tm_machine_yield(void);
void tm_test_set_priority(int p);

static int g_fails;
#define CHECK(c, ...) do { if (!(c)) { g_fails++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static atomic_int g_queued, g_ran;
static void *other(void *arg) {
    (void)arg;
    atomic_store(&g_queued, 1);
    tm_machine_lock();
    atomic_store(&g_ran, 1);
    tm_machine_unlock();
    return NULL;
}
/* Take the machine (priority p), then start a normal thread and let it queue for the machine. */
static pthread_t lock_with_waiter(int p) {
    tm_test_set_priority(p);
    atomic_store(&g_queued, 0); atomic_store(&g_ran, 0);
    tm_machine_lock();
    pthread_t t;
    pthread_create(&t, NULL, other, NULL);
    while (!atomic_load(&g_queued)) sched_yield();
    usleep(20000);
    return t;
}

static void normal_yields_at_once(void) {
    pthread_t t = lock_with_waiter(0);
    int r = tm_machine_yield();
    CHECK(r == 1 && atomic_load(&g_ran), "normal priority: yield returned %d, other thread ran %d", r, atomic_load(&g_ran));
    tm_machine_unlock(); pthread_join(t, NULL);
    printf("normal_yields_at_once: ok\n");
}

static void elevated_keeps_slice(void) {         /* TM_PRIO_SLICE_US=200000 */
    pthread_t t = lock_with_waiter(1);           /* the slice started when the machine was taken */
    int r1 = tm_machine_yield(), ran1 = atomic_load(&g_ran);
    usleep(250000);
    int r2 = tm_machine_yield(), ran2 = atomic_load(&g_ran);
    tm_machine_unlock(); pthread_join(t, NULL);
    CHECK(r1 == 0 && !ran1, "within the slice: yield returned %d, other thread ran %d", r1, ran1);
    CHECK(r2 == 1 && ran2, "after the slice: yield returned %d, other thread ran %d", r2, ran2);
}

uint32_t tm_wait_multiple(uint32_t n, const uint32_t *hs, int all, uint32_t ms);
static void failed_poll_hands_off(void) {
    tm_object *o = calloc(1, sizeof *o);
    o->kind = TMO_EVENT;
    uint32_t event = tm_handle_new(o);
    pthread_t t = lock_with_waiter(1);
    CHECK(!tm_machine_yield() && !atomic_load(&g_ran), "expected an active slice");
    uint32_t result = tm_wait_multiple(1, &event, 0, 0);
    CHECK(result == 0x102u && atomic_load(&g_ran), "failed poll kept the producer waiting");
    tm_machine_unlock();
    pthread_join(t, NULL);
}

static void slice_off(void) {                    /* TM_PRIO_SLICE_US=0 */
    pthread_t t = lock_with_waiter(1);
    int r = tm_machine_yield();
    CHECK(r == 1 && atomic_load(&g_ran), "slice off: yield returned %d, other thread ran %d", r, atomic_load(&g_ran));
    tm_machine_unlock(); pthread_join(t, NULL);
}

static void run_child(const char *self, const char *mode, const char *env, const char *name) {
    char *argv[] = { (char *)self, (char *)mode, NULL };
    char *envp[] = { (char *)env, NULL };
    pid_t pid; int st = 0;
    int ok = posix_spawn(&pid, self, NULL, NULL, argv, envp) == 0 && waitpid(pid, &st, 0) == pid;
    CHECK(ok && WIFEXITED(st) && WEXITSTATUS(st) == 0, "%s (%s) failed, status %d", name, env, st);
    if (ok && WIFEXITED(st) && WEXITSTATUS(st) == 0) printf("%s: ok\n", name);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc > 1) {
        if (!strcmp(argv[1], "--slice")) elevated_keeps_slice();
        else if (!strcmp(argv[1], "--poll")) failed_poll_hands_off();
        else if (!strcmp(argv[1], "--off")) slice_off();
        _exit(g_fails ? 1 : 0);
    }
    normal_yields_at_once();
    run_child("/proc/self/exe", "--slice", "TM_PRIO_SLICE_US=200000", "elevated_keeps_slice");
    run_child("/proc/self/exe", "--poll", "TM_PRIO_SLICE_US=200000", "failed_poll_hands_off");
    run_child("/proc/self/exe", "--off", "TM_PRIO_SLICE_US=0", "slice_off");
    if (g_fails) { fprintf(stderr, "%d check(s) failed\n", g_fails); return 1; }
    printf("all passed\n");
    return 0;
}
