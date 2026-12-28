#include "profile.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/resource.h>

union event_detail {
    struct { int64_t pts, dts, duration; int num, den; int64_t position; } packet;
    struct { uint64_t offset; unsigned int response; } attempt;
    struct { size_t limit, occupied, pending, audio; } queue;
    int64_t http[6];
};

struct fmd_event {
    const char *name, *function;
    struct fmd_owner owner;
    uint64_t start, wall, cpu, bytes;
    size_t parent;
    int status;
    enum { BASIC, PACKET, HTTP, ATTEMPT, QUEUE } detail;
    union event_detail *extra;
};

/* A producer fills events from the front and only reserves space for
 * optional details when needed, from the back. A detail can be added
 * after nested calls have moved to another page. Export visits pages in
 * allocation order, so the detail always outlives the event that uses it. */
/* Each worker keeps its last page, even on a short manifest download. */
enum { page_size = 128, details_per_slot = sizeof(struct fmd_event) / sizeof(union event_detail) };
struct page {
    struct page *previous;
    size_t thread, first, count, details;
    union {
        struct fmd_event event;
        union event_detail extra[details_per_slot];
    } slots[page_size];
};

static _Atomic(struct page *) pages;
static atomic_size_t reserved, threads;
static atomic_bool incomplete;
static thread_local struct page *page;
static thread_local struct fmd_event *current;
static const char *path;
static size_t page_limit;
static uint64_t origin;
static bool cpu, packets, locks;

struct usage {
    struct rusage process;
    uint64_t peak;
};

static struct usage before, after;

static void snapshot(struct usage *usage)
{
    if (getrusage(RUSAGE_SELF, &usage->process) != 0) {
        atomic_store(&incomplete, true);
        return;
    }
#ifdef __linux__
    /* ru_maxrss may include the parent process before exec. VmHWM describes
     * only this address space, including preloaded inputs and trace pages. */
    FILE *status = fopen("/proc/self/status", "r");
    if (status != NULL) {
        char line[256];
        while (fgets(line, sizeof(line), status)) {
            if (strncmp(line, "VmHWM:", 6) == 0) {
                char *end;
                uintmax_t value = strtoumax(line + 6, &end, 10);
                if (strcmp(end, " kB\n") == 0 && value <= UINT64_MAX / 1024)
                    usage->peak = value * 1024;
                break;
            }
        }
        fclose(status);
    }
#elif defined(__APPLE__)
    usage->peak = (uint64_t)usage->process.ru_maxrss;
#endif
}

static int64_t micros(struct timeval time)
{
    return (int64_t)time.tv_sec * 1000000 + time.tv_usec;
}

static void export_usage(FILE *file)
{
    const struct rusage *a = &before.process, *b = &after.process;
    fprintf(file, ",%" PRId64 ",%" PRId64 ",%ld,%ld,%ld,%ld,%ld,%ld,%" PRIu64 ",%" PRIu64 ",%zu,%zu",
            micros(b->ru_utime) - micros(a->ru_utime), micros(b->ru_stime) - micros(a->ru_stime),
            b->ru_minflt - a->ru_minflt, b->ru_majflt - a->ru_majflt,
            b->ru_nvcsw - a->ru_nvcsw, b->ru_nivcsw - a->ru_nivcsw,
            b->ru_inblock - a->ru_inblock, b->ru_oublock - a->ru_oublock,
            before.peak, after.peak, atomic_load(&reserved) * sizeof(struct page), page_limit * sizeof(struct page));
}

static uint64_t now(clockid_t id)
{
    struct timespec time;
    if (clock_gettime(id, &time) != 0) {
        atomic_store(&incomplete, true);
        return 0;
    }
    return (uint64_t)time.tv_sec * 1000000000 + time.tv_nsec;
}

/* Build adjacent unsigned CSV fields from right to left, including the
 * trailing comma. One uint64_t needs at most 20 digits. */
static const char *columns(char *end, const uint64_t *values, size_t count)
{
    *end = '\0';
    while (count != 0) {
        uint64_t value = values[--count];
        *--end = ',';
        do {
            *--end = (char)('0' + value % 10);
            value /= 10;
        } while (value != 0);
    }
    return end;
}

static void export_profile(void)
{
    locks = false;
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
              "pts,dts,duration,time_base_num,time_base_den,lookup_us,connect_us,tls_us,first_byte_us,total_us,new_connections,"
              "user_us,system_us,minor_faults,major_faults,voluntary_switches,involuntary_switches,"
              "input_blocks,output_blocks,peak_rss_start_bytes,peak_rss_end_bytes,trace_bytes,trace_limit_bytes,"
              "accepted_offset,http_status,demux_position,worker_limit,occupied_slots,pending_media,buffered_audio\n", file);
    for (struct page *p = first, *next; p != NULL; p = next) {
        next = p->previous;
        for (size_t i = 0; file != NULL && i < p->count; ++i) {
            const struct fmd_event *e = &p->slots[i].event;
            if (e->wall == UINT64_MAX)
                atomic_store(&incomplete, true);
            const uint64_t ids[] = {p->thread, p->first + i, e->parent};
            const uint64_t data[] = {e->start - origin, e->wall, e->cpu, e->owner.input,
                                     e->owner.segment, e->owner.track, e->bytes};
            enum { id_count = sizeof(ids) / sizeof(*ids), data_count = sizeof(data) / sizeof(*data) };
            char a[21 * id_count + 1], b[21 * data_count + 1];
            fprintf(file, "%s%s,%s,%s%d", columns(a + sizeof(a) - 1, ids, id_count), e->name, e->function,
                    columns(b + sizeof(b) - 1, data, data_count), e->status);
            bool root = p->thread == 1 && p->first + i == 1;
            if (e->detail == BASIC && !root) {
                /* Packet, HTTP, process, attempt, demux position and queue. */
                fputs(",,,,," ",,,,,," ",,,,,,,,,,,," ",," "," ",,,,\n", file);
                continue;
            }
            if (e->detail == PACKET)
                fprintf(file, ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%d,%d", e->extra->packet.pts,
                        e->extra->packet.dts, e->extra->packet.duration, e->extra->packet.num, e->extra->packet.den);
            else
                fputs(",,,,,", file);
            if (e->detail == HTTP)
                for (size_t j = 0; j < 6; ++j)
                    fprintf(file, ",%" PRId64, e->extra->http[j]);
            else
                fputs(",,,,,,", file);
            if (root)
                export_usage(file);
            else
                fputs(",,,,,,,,,,,,", file);
            if (e->detail == ATTEMPT)
                fprintf(file, ",%" PRIu64 ",%u", e->extra->attempt.offset, e->extra->attempt.response);
            else
                fputs(",,", file);
            fputc(',', file);
            if (e->detail == PACKET && e->extra->packet.position >= 0)
                fprintf(file, "%" PRId64, e->extra->packet.position);
            if (e->detail == QUEUE)
                fprintf(file, ",%zu,%zu,%zu,%zu", e->extra->queue.limit, e->extra->queue.occupied,
                        e->extra->queue.pending, e->extra->queue.audio);
            else
                fputs(",,,,", file);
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
    page_limit = mib * 1048576 / sizeof(struct page);
    cpu = enabled("FMD_PROFILE_CPU");
    packets = enabled("FMD_PROFILE_PACKETS");
    locks = enabled("FMD_PROFILE_LOCKS");
    path = output;
    snapshot(&before);
    origin = now(CLOCK_MONOTONIC);
}

static struct page *new_page(void)
{
    if (atomic_load(&incomplete))
        return NULL;
    struct page *p = atomic_fetch_add(&reserved, 1) < page_limit ? calloc(1, sizeof(*p)) : NULL;
    if (p == NULL) {
        atomic_fetch_sub(&reserved, 1);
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

static bool ensure_space(size_t units)
{
    if (page != NULL && (page_size - page->count) * details_per_slot >= page->details + units)
        return true;
    struct page *next = new_page();
    if (next == NULL)
        return false;
    page = next;
    return true;
}

static bool add_detail(struct fmd_event *e)
{
    if (e == NULL)
        return false;
    if (e->extra == NULL) {
        if (!ensure_space(1))
            return false;
        size_t index = page->details++;
        e->extra = &page->slots[page_size - 1 - index / details_per_slot].extra[index % details_per_slot];
    }
    return true;
}

struct fmd_scope fmd_profile_enter(const char *name, const char *function, struct fmd_owner owner)
{
    if (path == NULL || !ensure_space(details_per_slot))
        return (struct fmd_scope){};
    if (current != NULL) {
        if (!owner.input) owner.input = current->owner.input;
        if (!owner.segment && owner.input == current->owner.input) owner.segment = current->owner.segment;
        if (!owner.track && owner.input == current->owner.input) owner.track = current->owner.track;
    }
    struct fmd_event *e = &page->slots[page->count].event;
    e->name = name;
    e->function = function;
    e->owner = owner;
    e->parent = current_id;
    e->wall = UINT64_MAX;
    struct fmd_scope scope = {e, current};
    current = e;
    current_id = page->first + page->count++;
    e->start = now(CLOCK_MONOTONIC);
    if (cpu || !e->parent)
        e->cpu = now(CLOCK_THREAD_CPUTIME_ID);
    return scope;
}

struct fmd_scope fmd_profile_lock_enter(const char *function)
{
    if (!locks)
        return (struct fmd_scope){};
    return fmd_profile_enter("mutex.acquire", function, (struct fmd_owner){});
}

void fmd_profile_leave(struct fmd_scope *scope)
{
    struct fmd_event *e = scope->event;
    if (e == NULL)
        return;
    if (cpu || !e->parent)
        e->cpu = now(CLOCK_THREAD_CPUTIME_ID) - e->cpu;
    e->wall = now(CLOCK_MONOTONIC) - e->start;
    if (!e->parent && page->thread == 1)
        snapshot(&after);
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

void fmd_profile_attempt(struct fmd_scope scope, uint64_t offset, unsigned int response)
{
    if (add_detail(scope.event)) {
        scope.event->detail = ATTEMPT;
        scope.event->extra->attempt.offset = offset;
        scope.event->extra->attempt.response = response;
    }
}

void fmd_profile_queue(struct fmd_scope scope, size_t limit, size_t occupied, size_t pending, size_t audio)
{
    if (add_detail(scope.event)) {
        scope.event->detail = QUEUE;
        scope.event->extra->queue.limit = limit;
        scope.event->extra->queue.occupied = occupied;
        scope.event->extra->queue.pending = pending;
        scope.event->extra->queue.audio = audio;
    }
}

void fmd_profile_source(struct fmd_scope scope, size_t segment, size_t track)
{
    if (scope.event != NULL) {
        scope.event->owner.segment = segment;
        scope.event->owner.track = track;
    }
}

void fmd_profile_packet(struct fmd_scope scope, size_t track, int64_t pts, int64_t dts, int64_t duration,
                        int num, int den, int64_t position)
{
    struct fmd_event *e = scope.event;
    if (e == NULL)
        return;
    e->owner.track = track;
    if (packets && add_detail(e)) {
        e->detail = PACKET;
        e->extra->packet = (typeof(e->extra->packet)){pts, dts, duration, num, den, position};
    }
}

void fmd_profile_http(struct fmd_scope scope, const int64_t times[6])
{
    if (add_detail(scope.event)) {
        scope.event->detail = HTTP;
        memcpy(scope.event->extra->http, times, sizeof(scope.event->extra->http));
    }
}
