#include "profile.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* A page belongs exclusively to its producer until all workers have joined.
 * Only page allocation touches shared counters. Export happens after the run. */
struct fmd_event {
    const char *name, *function;
    struct fmd_owner owner;
    uint64_t start, wall, cpu, bytes;
    size_t parent;
    int status;
    union {
        struct { int64_t pts, dts, duration; int num, den; } packet;
        int64_t http[5];
    };
    enum { BASIC, PACKET, HTTP } detail;
};

struct page {
    struct page *previous;
    size_t thread, first, count;
    struct fmd_event events[512];
};

static _Atomic(struct page *) pages;
static atomic_size_t reserved, threads;
static atomic_bool incomplete;
static thread_local struct page *page;
static thread_local struct fmd_event *current;
static const char *path;
static size_t limit;
static uint64_t origin;
static bool cpu, packets;

static uint64_t now(clockid_t id)
{
    struct timespec time;
    if (clock_gettime(id, &time) != 0) {
        atomic_store(&incomplete, true);
        return 0;
    }
    return (uint64_t)time.tv_sec * 1000000000 + time.tv_nsec;
}

static void export_profile(void)
{
    FILE *file = fopen(path, "wx");
    if (file == NULL)
        perror("FMD_PROFILE");
    struct page *first = NULL;
    for (struct page *p = atomic_exchange(&pages, NULL), *prev; p != NULL; p = prev) {
        prev = p->previous;
        p->previous = first;
        first = p;
    }
    if (file != NULL)
        fputs("thread,id,parent,operation,function,start_ns,wall_ns,cpu_ns,input,segment,track,bytes,status,"
              "pts,dts,duration,time_base_num,time_base_den,lookup_us,connect_us,tls_us,first_byte_us,total_us\n", file);
    for (struct page *p = first, *next; p != NULL; p = next) {
        next = p->previous;
        for (size_t i = 0; file != NULL && i < p->count; ++i) {
            const struct fmd_event *e = &p->events[i];
            if (e->wall == UINT64_MAX)
                atomic_store(&incomplete, true);
            fprintf(file, "%zu,%zu,%zu,%s,%s,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%zu,%zu,%zu,%" PRIu64 ",%d",
                    p->thread, p->first + i, e->parent, e->name, e->function, e->start - origin, e->wall, e->cpu,
                    e->owner.input, e->owner.segment, e->owner.track, e->bytes, e->status);
            if (e->detail == PACKET)
                fprintf(file, ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%d,%d", e->packet.pts,
                        e->packet.dts, e->packet.duration, e->packet.num, e->packet.den);
            else
                fputs(",,,,,", file);
            if (e->detail == HTTP)
                for (size_t j = 0; j < 5; ++j)
                    fprintf(file, ",%" PRId64, e->http[j]);
            else
                fputs(",,,,,", file);
            fputc('\n', file);
        }
        free(p);
    }
    if (file != NULL) {
        bool failed = ferror(file) || atomic_load(&incomplete);
        fputs(failed ? "# incomplete\n" : "# complete\n", file);
        if (fclose(file) != 0 || failed)
            fputs("FMD_PROFILE: incomplete trace\n", stderr);
    }
}

static bool enabled(const char *variable)
{
    const char *value = getenv(variable);
    return value != NULL && strcmp(value, "1") == 0;
}

void fmd_profile_start(void)
{
    const char *output = getenv("FMD_PROFILE");
    if (output == NULL || *output == '\0')
        return;
    const char *value = getenv("FMD_PROFILE_LIMIT_MIB");
    char *end;
    uintmax_t mib = value == NULL ? 128 : strtoumax(value, &end, 10);
    if (!mib || mib > SIZE_MAX / 1048576 || (value && *end) || atexit(export_profile) != 0) {
        fputs("FMD_PROFILE: invalid limit or setup failure\n", stderr);
        return;
    }
    limit = mib * 1048576 / sizeof(struct page);
    cpu = enabled("FMD_PROFILE_CPU");
    packets = enabled("FMD_PROFILE_PACKETS");
    path = output;
    origin = now(CLOCK_MONOTONIC);
}

static struct page *new_page(void)
{
    if (atomic_load(&incomplete))
        return NULL;
    struct page *p = atomic_fetch_add(&reserved, 1) < limit ? calloc(1, sizeof(*p)) : NULL;
    if (p == NULL) {
        atomic_store(&incomplete, true);
        return NULL;
    }
    p->thread = page ? page->thread : atomic_fetch_add(&threads, 1) + 1;
    p->first = page ? page->first + page->count : 1;
    p->previous = atomic_load(&pages);
    while (!atomic_compare_exchange_weak(&pages, &p->previous, p)) {}
    return p;
}

static thread_local size_t current_id;

struct fmd_scope fmd_profile_enter(const char *name, const char *function, struct fmd_owner owner)
{
    if (path == NULL)
        return (struct fmd_scope){};
    if (page == NULL || page->count == sizeof(page->events) / sizeof(*page->events)) {
        struct page *next = new_page();
        if (next == NULL)
            return (struct fmd_scope){};
        page = next;
    }
    if (current != NULL) {
        if (!owner.input) owner.input = current->owner.input;
        if (!owner.segment && owner.input == current->owner.input) owner.segment = current->owner.segment;
        if (!owner.track && owner.input == current->owner.input) owner.track = current->owner.track;
    }
    struct fmd_event *e = &page->events[page->count];
    e->name = name;
    e->function = function;
    e->owner = owner;
    e->parent = current_id;
    e->wall = UINT64_MAX;
    struct fmd_scope scope = {e, current};
    current = e;
    current_id = page->first + page->count++;
    if (cpu || !e->parent)
        e->cpu = now(CLOCK_THREAD_CPUTIME_ID);
    e->start = now(CLOCK_MONOTONIC);
    return scope;
}

void fmd_profile_leave(struct fmd_scope *scope)
{
    struct fmd_event *e = scope->event;
    if (e == NULL)
        return;
    e->wall = now(CLOCK_MONOTONIC) - e->start;
    if (cpu || !e->parent)
        e->cpu = now(CLOCK_THREAD_CPUTIME_ID) - e->cpu;
    current = scope->parent;
    current_id = e->parent;
}

void fmd_profile_values(struct fmd_scope scope, uint64_t bytes, int status)
{
    if (scope.event != NULL) {
        scope.event->bytes = bytes;
        scope.event->status = status;
    }
}

void fmd_profile_packet(struct fmd_scope scope, size_t track, int64_t pts, int64_t dts, int64_t duration,
                        int num, int den)
{
    struct fmd_event *e = scope.event;
    if (e == NULL)
        return;
    e->owner.track = track;
    if (packets) {
        e->detail = PACKET;
        e->packet = (typeof(e->packet)){pts, dts, duration, num, den};
    }
}

void fmd_profile_http(struct fmd_scope scope, const int64_t times[5])
{
    if (scope.event != NULL) {
        scope.event->detail = HTTP;
        memcpy(scope.event->http, times, sizeof(scope.event->http));
    }
}
