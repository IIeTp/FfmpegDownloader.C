#include "profile.h"

/* Finish recording details after child scopes have consumed enough slots
 * to move to a later page. No network or FFmpeg runtime is needed here. */
static void nested(int64_t index)
{
    FMD_SCOPE("http.perform");
    for (unsigned i = 0; i < 3; ++i) {
        FMD_SCOPE("child");
        FMD_VALUES(i, 0);
    }
    const int64_t times[6] = {index, 1, 2, 3, 4, 5};
    fmd_profile_http(fmd_scope_, times);
}

int main(void)
{
    fmd_profile_start();
    FMD_SCOPE("run");
    for (int i = 0; i < 10000; ++i) {
        FMD_SCOPE("outer", .input = 1, .segment = (size_t)i + 1);
        nested(i);
        if (i % 2 == 0) {
            fmd_profile_packet(fmd_scope_, 1, i, i, 5, 1, 1000, i * 2);
        } else {
            FMD_ATTEMPT((uint64_t)i, 206);
        }
    }
    return 0;
}
