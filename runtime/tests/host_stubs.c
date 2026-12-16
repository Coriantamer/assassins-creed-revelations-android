/*
 * host_stubs.c - the few thread.c / loader.c entry points that core.c and k32_core.c reach in
 * the host tests. Thread ids come from a counter; priorities are normal unless a test sets one
 * (tm_test_set_priority); last error is kept per thread instead of in a TEB.
 */
#include "tmrt.h"
#include <stdatomic.h>

static atomic_uint g_next_tid = 0x1004;
static __thread uint32_t t_tid, t_last_error;
static __thread int t_priority;

uint32_t tm_thread_id(void) { if (!t_tid) t_tid = atomic_fetch_add(&g_next_tid, 4); return t_tid; }
int tm_thread_priority(void) { return t_priority; }
void tm_test_set_priority(int p) { t_priority = p; }
uint32_t tm_get_last_error(void) { return t_last_error; }
void tm_set_last_error(uint32_t e) { t_last_error = e; }
const char *tm_import_name(uint32_t va) { (void)va; return NULL; }
