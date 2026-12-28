#ifndef DOWNLOAD_MP4_H
#define DOWNLOAD_MP4_H

#include <stddef.h>
#include <stdint.h>

typedef struct download_mp4 download_mp4_t;
typedef int (*download_mp4_write_fn)(void *ctx, const uint8_t *data, size_t len);

/* Create a streaming fMP4 -> standard MP4 converter.  The callback receives
 * the output file bytes (without HTTP framing).  duration_seconds is only used
 * as a fallback when the sample tables don't provide a duration. */
download_mp4_t *download_mp4_create(long duration_seconds, download_mp4_write_fn write, void *write_ctx);
int download_mp4_feed(download_mp4_t *m, const uint8_t *data, size_t len);
int download_mp4_finish(download_mp4_t *m);
void download_mp4_destroy(download_mp4_t *m);

#endif
