/*
 * test_wait_poll.c - host test for zero-timeout waits (tm_wait_multiple with ms == 0).
 *
 * Built and run on Linux by tools/run_runtime_tests.sh against the real core.c (machine lock,
 * sync mutex) and k32_core.c (tm_wait_multiple). Guest threads are plain pthreads here: each
 * takes the machine lock the way a guest thread does before it runs guest code.
 * Sources: runtime/src/core.c runtime/src/k32_core.c runtime/tests/host_stubs.c
 *
 *   1. poll_needs_other_thread: thread A holds the machine and polls an event with a zero
 *      timeout until it is signaled. Thread B can only signal after it gets the machine, so A
 *      must give the machine up while it polls. Before the fix, A spun forever.
 *   2. poll_already_signaled: polling an event that is already signaled returns WAIT_OBJECT_0
 *      at once, consumes an auto-reset event, leaves a manual-reset event set, and does not
 *      hand the machine to a waiting thread.
 *
 * Exit status 0 = pass. The test then runs case 1 again in a child process with TM_POLL_YIELD=0
 * (the old behaviour), where it must fail: otherwise the test no longer catches the bug.
 */
#define _GNU_SOURCE
#include "tmrt.h"
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/wait.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

uint32_t tm_wait_multiple(uint32_t n, const uint32_t *hs, int all, uint32_t ms);
void tm_machine_lock(void);
void tm_machine_unlock(void);

#define WAIT_OBJECT_0 0u
#define WAIT_TIMEOUT 0x102u
#define POLL_LIMIT_NS (3ull * 1000000000ull)

static int g_fails;
#define CHECK(c, ...) do { if (!(c)) { g_fails++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static uint32_t new_event(int manual, int initial) {
    tm_object *o = calloc(1, sizeof *o);
    o->kind = TMO_EVENT; o->manual_reset = manual; o->signaled = initial;
    return tm_handle_new(o);
}
static void set_event(uint32_t h) {            /* what SetEvent does */
    tm_object *o = tm_handle_get(h, TMO_EVENT);
    tm_sync_lock(); o->signaled = 1; tm_sync_wake(o); tm_sync_unlock();
}
static int event_state(uint32_t h) {
    tm_object *o = tm_handle_get(h, TMO_EVENT);
    tm_sync_lock(); int s = o->signaled; tm_sync_unlock();
    return s;
}

/* ---- case 1 ---------------------------------------------------------------- */
static uint32_t g_ev;
static atomic_int g_b_queued, g_b_ran;

static void *signaler(void *arg) {
    (void)arg;
    atomic_store(&g_b_queued, 1);
    tm_machine_lock();                          /* blocks until the poller lets go */
    atomic_store(&g_b_ran, 1);
    set_event(g_ev);
    tm_machine_unlock();
    return NULL;
}

static void poll_needs_other_thread(void) {
    g_ev = new_event(0, 0);
    tm_machine_lock();
    pthread_t b;
    pthread_create(&b, NULL, signaler, NULL);
    while (!atomic_load(&g_b_queued)) sched_yield();
    usleep(20000);                              /* let B reach the machine queue */

    uint64_t t0 = tm_now_ns(), polls = 0;
    uint32_t r;
    while ((r = tm_wait_multiple(1, &g_ev, 0, 0)) == WAIT_TIMEOUT) {
        polls++;
        if (tm_now_ns() - t0 > POLL_LIMIT_NS) break;
    }
    tm_machine_unlock();
    CHECK(r == WAIT_OBJECT_0, "poll never saw the event (%llu polls in 3 s): the signaling thread never got the machine",
          (unsigned long long)polls);
    if (r == WAIT_OBJECT_0) {
        pthread_join(b, NULL);
        CHECK(atomic_load(&g_b_ran), "event signaled without the signaling thread running");
        CHECK(event_state(g_ev) == 0, "auto-reset event still set after the poll consumed it");
        printf("poll_needs_other_thread: ok after %llu failed polls\n", (unsigned long long)polls);
    }
    /* on failure B is still queued for the machine: leave it, the process exits */
}

/* ---- case 2 ---------------------------------------------------------------- */
static atomic_int g_c_queued, g_c_ran;
static void *bystander(void *arg) {
    (void)arg;
    atomic_store(&g_c_queued, 1);
    tm_machine_lock();
    atomic_store(&g_c_ran, 1);
    tm_machine_unlock();
    return NULL;
}

static void poll_already_signaled(void) {
    uint32_t ev_auto = new_event(0, 1), ev_manual = new_event(1, 1);
    tm_machine_lock();
    pthread_t c;
    pthread_create(&c, NULL, bystander, NULL);
    while (!atomic_load(&g_c_queued)) sched_yield();
    usleep(20000);

    uint32_t r1 = tm_wait_multiple(1, &ev_auto, 0, 0);
    uint32_t r2 = tm_wait_multiple(1, &ev_manual, 0, 0);
    uint32_t r3 = tm_wait_multiple(1, &ev_manual, 0, 0);
    int c_ran_during = atomic_load(&g_c_ran);
    uint32_t r4 = tm_wait_multiple(1, &ev_auto, 0, 0);   /* consumed above: now a failed poll */
    tm_machine_unlock();
    pthread_join(c, NULL);

    CHECK(r1 == WAIT_OBJECT_0, "signaled auto-reset event: got %X", r1);
    CHECK(r2 == WAIT_OBJECT_0 && r3 == WAIT_OBJECT_0, "signaled manual-reset event: got %X, %X", r2, r3);
    CHECK(!c_ran_during, "a successful poll handed the machine to another thread");
    CHECK(r4 == WAIT_TIMEOUT, "consumed auto-reset event polled again: got %X", r4);
    CHECK(event_state(ev_manual) == 1, "manual-reset event was reset by a poll");
    CHECK(atomic_load(&g_c_ran), "waiting thread never ran");
    printf("poll_already_signaled: ok\n");
}

extern char **environ;

/* Case 1 with the old behaviour, in a child process (the setting is read once per process). */
static void old_behaviour_fails(const char *self) {
    char *argv[] = { (char *)self, (char *)"--old-behaviour", NULL };
    char *envp[] = { (char *)"TM_POLL_YIELD=0", NULL };
    posix_spawn_file_actions_t fa;               /* its expected failure and warnings stay quiet */
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    pid_t pid; int st = 0;
    int ok = posix_spawn(&pid, self, &fa, NULL, argv, envp) == 0 && waitpid(pid, &st, 0) == pid;
    posix_spawn_file_actions_destroy(&fa);
    CHECK(ok, "could not run %s", self);
    if (!ok) return;
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 1,
          "with TM_POLL_YIELD=0 the poll test must fail (status %d): it no longer catches a poll that keeps the machine", st);
    if (WIFEXITED(st) && WEXITSTATUS(st) == 1) printf("old_behaviour_fails: ok (fails with TM_POLL_YIELD=0)\n");
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc > 1 && !strcmp(argv[1], "--old-behaviour")) {
        poll_needs_other_thread();
        _exit(g_fails ? 1 : 0);
    }
    poll_already_signaled();
    poll_needs_other_thread();
    old_behaviour_fails("/proc/self/exe");
    if (g_fails) { fprintf(stderr, "%d check(s) failed\n", g_fails); _exit(1); }
    printf("all passed\n");
    return 0;
}
