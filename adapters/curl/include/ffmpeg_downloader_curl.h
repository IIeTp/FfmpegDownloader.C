#ifndef FFMPEG_DOWNLOADER_CURL_H
#define FFMPEG_DOWNLOADER_CURL_H

#include "ffmpeg_downloader.h"

#ifdef __cplusplus
extern "C" {
#endif

enum fmd_curl_http_version {
    FMD_CURL_AUTO,       /* Negotiate HTTP/2 over TLS, otherwise use HTTP/1.1. */
    FMD_CURL_HTTP_1_1,
    FMD_CURL_HTTP_2      /* Require HTTP/2, using prior knowledge for cleartext. */
};

struct fmd_curl_options {
    enum fmd_curl_http_version http_version;
    const char *ca_file; /* Optional PEM trust store. Keep valid until close. */
};

/* Initialize once before any fetches. NULL options select the defaults.
 * A transport shares its connection pool across concurrent fetches. */
enum fmd_status fmd_curl_open_with_options(struct fmd_transport *transport,
                                            const struct fmd_curl_options *options, struct fmd_error *error);
enum fmd_status fmd_curl_open(struct fmd_transport *transport, struct fmd_error *error);
/* Close only after all users of the transport have returned. */
void fmd_curl_close(const struct fmd_transport *transport);

#ifdef __cplusplus
}
#endif
#endif
