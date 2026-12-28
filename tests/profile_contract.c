#include "profile.h"
#include "platform.h"

#include <string.h>

/* Finish recording details after child scopes have consumed enough slots
 * to move to a later page. No network or FFmpeg runtime is needed here. */
static void nested(int64_t index)
{
    FMD_SCOPE("http.perform");
    for (unsigned i = 0; i < 3; ++i) {
        FMD_SCOPE("child");
        FMD_VALUES(i, 0);
        if (i == 0) {
            fmd_profile_queue(fmd_scope_, 20, 15, (size_t)index + 10, 4);
        }
    }
    const int64_t times[6] = {index, 1, 2, 3, 4, 5};
    fmd_profile_http(fmd_scope_, times);
}

static fmd_mutex trace_mutex;

// fmd_thread_call uses a mutable worker context.
// cppcheck-suppress constParameterCallback
static void short_trace(void *opaque)
{
    const int *index = opaque;
    FMD_SCOPE("worker", .input = (size_t)*index + 1);
    fmd_lock(&trace_mutex);
    fmd_unlock(&trace_mutex);
    nested(*index);
}

static int run_workers(void)
{
    /* A scheduler, two readers and twenty concurrent transfers. */
    enum { count = 23 };
    int indices[count];
    struct fmd_thread_call calls[count];
    fmd_thread threads[count];
    fmd_condition condition;
    if (!fmd_sync_init(&trace_mutex, &condition)) {
        return 1;
    }
    int started = 0;
    while (started < count) {
        indices[started] = started;
        calls[started] = (struct fmd_thread_call){short_trace, &indices[started]};
        if (!fmd_thread_start(&threads[started], &calls[started])) {
            break;
        }
        ++started;
    }
    for (int i = 0; i < started; ++i) {
        fmd_thread_join(threads[i]);
    }
    fmd_sync_destroy(&trace_mutex, &condition);
    return started != count;
}

int main(int argc, char **argv)
{
    fmd_profile_start();
    FMD_SCOPE("run");
    if (argc == 2 && strcmp(argv[1], "--workers") == 0) {
        return run_workers();
    }
    for (int i = 0; i < 10000; ++i) {
        FMD_SCOPE("outer", .input = 1, .segment = (size_t)i + 1);
        /* Exercise the full range of unsigned field widths, including UINT64_MAX. */
        FMD_VALUES(UINT64_MAX >> (i % 64), -i);
        nested(i);
        if (i % 2 == 0) {
            fmd_profile_packet(fmd_scope_, 1, i, i, 5, 1, 1000, i * 2);
        } else {
            FMD_ATTEMPT((uint64_t)i, 206);
        }
    }
    return 0;
}
