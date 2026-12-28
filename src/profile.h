#ifndef FMD_PROFILE_H
#define FMD_PROFILE_H

#ifdef FMD_PROFILE
#include <stddef.h>
#include <stdint.h>

struct fmd_owner {
    size_t input, segment, track; /* one-based, zero inherits the surrounding scope */
};

struct fmd_event;
struct fmd_scope {
    struct fmd_event *event, *parent;
};

/* The test executables record one invocation. All names must have static storage. */
void fmd_profile_start(void);
struct fmd_scope fmd_profile_lock_enter(const char *function);
void fmd_profile_http(struct fmd_scope scope, const int64_t times[6]);
struct fmd_scope fmd_profile_enter(const char *name, const char *function, struct fmd_owner owner);
void fmd_profile_leave(struct fmd_scope *scope);
void fmd_profile_values(struct fmd_scope scope, uint64_t bytes, int status);
void fmd_profile_attempt(struct fmd_scope scope, uint64_t offset, unsigned int response);
void fmd_profile_queue(struct fmd_scope scope, size_t limit, size_t occupied, size_t pending, size_t audio);
void fmd_profile_source(struct fmd_scope scope, size_t segment, size_t track);
void fmd_profile_packet(struct fmd_scope scope, size_t track, int64_t pts, int64_t dts, int64_t duration,
                        int num, int den, int64_t position);

static inline size_t fmd_profile_index(const size_t *indices, size_t index)
{
    return (indices != NULL ? indices[index] : index) + 1;
}

#define FMD_SCOPE(label, ...) \
    struct fmd_scope fmd_scope_ __attribute__((cleanup(fmd_profile_leave))) = \
        fmd_profile_enter((label), __func__, (struct fmd_owner){__VA_ARGS__})
#define FMD_VALUES(bytes, status) fmd_profile_values(fmd_scope_, (bytes), (status))
#define FMD_ATTEMPT(offset, response) fmd_profile_attempt(fmd_scope_, (offset), (response))
#define FMD_QUEUE(limit, session) \
    fmd_profile_queue(fmd_scope_, (limit), (session)->active_count, (session)->outstanding_media, (session)->buffered_audio)
#define FMD_PACKET(track, packet, base, position) \
    fmd_profile_packet(fmd_scope_, (track), (packet)->pts, (packet)->dts, (packet)->duration, \
                       (base).num, (base).den, (position))
#else
#define fmd_profile_start() ((void)0)
#define FMD_SCOPE(...) ((void)0)
#define FMD_VALUES(...) ((void)0)
#define FMD_ATTEMPT(...) ((void)0)
#define FMD_QUEUE(...) ((void)0)
#define FMD_PACKET(...) ((void)0)
#endif

#define FMD_MEASURE(label, statement) do { FMD_SCOPE(label); statement; } while (0)
#define FMD_RESULT(label, result, expression) \
    do { FMD_SCOPE(label); (result) = (expression); FMD_VALUES(0, result); } while (0)
#endif
