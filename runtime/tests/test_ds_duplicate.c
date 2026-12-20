/* Exercise real DirectSound ownership, including both release orders.
 * Sources:
 */
#include "../src/ac_dsound.c"
#include <assert.h>

static int freed;
void tm_gfree(uint32_t va) { assert(va == 123); freed++; }

static void check_duplicate(int original_first) {
    ds_buffer *a = calloc(1, sizeof *a);
    assert(a);
    a->data = calloc(1, sizeof *a->data);
    assert(a->data);
    a->data->va = 123;
    a->refs = a->data->refs = a->playing = 1;
    a->stream_unlocks = 2;
    assert(ds_stale_init(&a->stale, 64));
    ds_buffer *b = duplicate_buffer(a);
    assert(b && !b->playing && !b->stream_unlocks && !b->stale.written);
    assert(b->data == a->data && a->data->refs == 2);
    b->refs = 1;
    assert(ds_stale_init(&b->stale, 64));
    assert(a->stale.written != b->stale.written);
    ds_stale_play(&b->stale, 1);
    ds_stale_play(&a->stale, 1);
    assert(a->stale.played == 1 && a->stale.stale == 0);
    ds_buffer *remaining = original_first ? b : a;
    freed = 0;
    buf_unref(original_first ? a : b);
    assert(!freed && remaining->data->refs == 1);
    ds_stale_play(&remaining->stale, 2);
    assert(!remaining->stale.stale);
    buf_unref(remaining);
    assert(freed == 1);
}
int main(void) {
    check_duplicate(0);
    check_duplicate(1);
    puts("independent diagnostics and both release orders passed");
    return 0;
}
