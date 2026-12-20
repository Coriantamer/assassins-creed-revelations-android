/*
 * test_cs_handoff.c - host test for critical sections under the machine lock (k32_core.c).
 * Sources: runtime/src/core.c runtime/src/k32_core.c runtime/tests/host_stubs.c
 *
 *   1. owner_polls_inside: thread A loops Enter, a failed zero-timeout wait (which yields the
 *      machine while A owns the section), Leave. Thread B wants the section. B must get in.
 *      Without the handoff, B gets the machine only while A owns the section, so it may starve.
 *   2. basics: recursion, an uncontended Leave leaves no reservation, a contended Leave
 *      reserves the released section for the waiter, and the waiter clears the reservation.
 *
 * Case 2 also runs with TM_CS_HANDOFF=0 to verify immediate re-entry without relying on starvation.
 */
#include "tmrt.h"
#include <pthread.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

uint32_t tm_wait_multiple(uint32_t n, const uint32_t *hs, int all, uint32_t ms);
void tm_machine_lock(void);
void tm_machine_unlock(void);
void tm_cs_init(uint32_t cs);
void tm_cs_enter(uint32_t cs);
int tm_cs_try_enter(uint32_t cs);
void tm_cs_leave(uint32_t cs);

#define WAIT_TIMEOUT 0x102u
#define LIMIT_NS (3ull * 1000000000ull)
#define GUEST_VA 0x10000u            /* a small block of "guest memory" for the sections */

static int g_fails;
#define CHECK(c, ...) do { if (!(c)) { g_fails++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static void map_guest(void) {
    static uint8_t mem[4096] __attribute__((aligned(64)));
    g_mem_base = (ptrdiff_t)((uintptr_t)mem - GUEST_VA);
}
static uint32_t new_event(int manual, int initial) {
    tm_object *o = calloc(1, sizeof *o);
    o->kind = TMO_EVENT; o->manual_reset = manual; o->signaled = initial;
    return tm_handle_new(o);
}

/* ---- case 1 ---------------------------------------------------------------- */
static const uint32_t CS1 = GUEST_VA;
static atomic_int g_b_started, g_b_in;

static void *wants_section(void *arg) {
    (void)arg;
    tm_machine_lock();
    atomic_store(&g_b_started, 1);
    tm_cs_enter(CS1);
    atomic_store(&g_b_in, 1);
    tm_cs_leave(CS1);
    tm_machine_unlock();
    return NULL;
}

static void owner_polls_inside(void) {
    tm_cs_init(CS1);
    uint32_t never = new_event(0, 0);
    tm_machine_lock();
    tm_cs_enter(CS1);                           /* A owns the section before B asks for it */
    pthread_t b;
    pthread_create(&b, NULL, wants_section, NULL);
    uint64_t t0 = tm_now_ns(), loops = 0;
    for (;;) {
        CHECK(tm_wait_multiple(1, &never, 0, 0) == WAIT_TIMEOUT, "poll of an unsignaled event succeeded");
        tm_cs_leave(CS1);
        if (atomic_load(&g_b_in) || tm_now_ns() - t0 > LIMIT_NS) break;
        tm_cs_enter(CS1);
        loops++;
    }
    tm_machine_unlock();
    CHECK(atomic_load(&g_b_started), "second thread never ran");
    CHECK(atomic_load(&g_b_in), "second thread never got the section (%llu Enter/poll/Leave loops in 3 s)",
          (unsigned long long)loops);
    if (atomic_load(&g_b_in)) {
        pthread_join(b, NULL);
        printf("owner_polls_inside: ok after %llu loops\n", (unsigned long long)loops);
    }
}

/* ---- case 2 ---------------------------------------------------------------- */
static const uint32_t CS2 = GUEST_VA + 64;
static atomic_int g_w_queued;
static void *waiter(void *arg) {
    (void)arg;
    tm_machine_lock();
    atomic_store(&g_w_queued, 1);
    tm_cs_enter(CS2);                           /* blocks: the main thread owns it */
    tm_cs_leave(CS2);
    tm_machine_unlock();
    return NULL;
}
static void basics(int handoff) {
    tm_cs_init(CS2);
    tm_machine_lock();
    tm_cs_enter(CS2); tm_cs_enter(CS2);
    CHECK(rd32(CS2 + 8) == 2, "recursion count %u, want 2", rd32(CS2 + 8));
    tm_cs_leave(CS2);
    CHECK(rd32(CS2 + 12) != 0, "section released after one of two Leaves");
    tm_cs_leave(CS2);
    CHECK(rd32(CS2 + 12) == 0 && !(rd32(CS2 + 20) & 0x80000000u), "uncontended Leave left the section owned or reserved");

    tm_cs_enter(CS2);
    pthread_t w;
    if (pthread_create(&w, NULL, waiter, NULL)) {
        CHECK(0, "could not start waiter");
        tm_cs_leave(CS2);
        tm_machine_unlock();
        return;
    }
    uint64_t start = tm_now_ns();
    while ((!atomic_load(&g_w_queued) || !rd32(CS2 + 16)) && tm_now_ns() - start < LIMIT_NS) {
        tm_machine_unlock(); usleep(1000); tm_machine_lock();
    }
    CHECK(rd32(CS2 + 16) != 0, "waiter did not register");
    tm_cs_leave(CS2);
    // Keep the machine until the probe completes. No scheduler timing can
    // let the queued waiter acquire the section between Leave and TryEnter.
    CHECK(rd32(CS2 + 12) == 0 && !!(rd32(CS2 + 20) & 0x80000000u) == handoff,
          "unexpected reservation with handoff=%d", handoff);
    int acquired = tm_cs_try_enter(CS2);
    CHECK(acquired == !handoff, "TryEnter=%d with handoff=%d", acquired, handoff);
    if (acquired) tm_cs_leave(CS2);
    tm_machine_unlock();
    pthread_join(w, NULL);
    tm_machine_lock();
    CHECK(rd32(CS2 + 12) == 0 && !(rd32(CS2 + 20) & 0x80000000u) && rd32(CS2 + 16) == 0,
          "after the waiter: owner %u, flags %08X, waiters %u", rd32(CS2 + 12), rd32(CS2 + 20), rd32(CS2 + 16));
    tm_machine_unlock();
    printf("basics: ok\n");
}

static void check_disabled(const char *self) {
    char *argv[] = { (char *)self, (char *)"--old-behaviour", NULL };
    char *envp[] = { (char *)"TM_CS_HANDOFF=0", NULL };
    pid_t pid;
    int st = 0;
    int ok = posix_spawn(&pid, self, NULL, NULL, argv, envp) == 0 && waitpid(pid, &st, 0) == pid;
    CHECK(ok && WIFEXITED(st) && WEXITSTATUS(st) == 0, "disabled handoff check failed (status %d)", st);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    map_guest();
    if (argc > 1 && !strcmp(argv[1], "--old-behaviour")) { basics(0); _exit(g_fails ? 1 : 0); }
    basics(1);
    owner_polls_inside();
    check_disabled("/proc/self/exe");
    if (g_fails) { fprintf(stderr, "%d check(s) failed\n", g_fails); _exit(1); }
    printf("all passed\n");
    return 0;
}
