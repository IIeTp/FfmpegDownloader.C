#ifndef FMD_CURL_TRANSPORT_H
#define FMD_CURL_TRANSPORT_H

#include "ffmpeg_downloader.h"

/* Initialize once before any fetches, then close after all fetches return. */
enum fmd_status fmd_curl_open(struct fmd_transport *transport, struct fmd_error *error);
void fmd_curl_close(const struct fmd_transport *transport);

#endif
