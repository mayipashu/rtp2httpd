#ifndef DOWNLOAD_H
#define DOWNLOAD_H

#include "connection.h"

/**
 * Check whether the configured FFmpeg executable can be run.
 *
 * The player uses this to decide whether to offer MP4 replay downloads, and
 * the download endpoint uses it before committing to an HTTP 200 response.
 *
 * @return 1 when an executable FFmpeg is available, 0 otherwise
 */
int download_ffmpeg_available(void);

/**
 * Handle a /download.mp4 request.
 *
 * The request carries the already-resolved catch-up media URL, the expected
 * duration and an optional output filename.  FFmpeg is started in a detached
 * child process which writes an HTTP response and a fragmented MP4 stream
 * directly to the client socket, so the worker event loop never blocks on a
 * long-running download.
 *
 * @return 0 when the request has been handled (including error responses)
 */
int handle_download_request(connection_t *c);

#endif /* DOWNLOAD_H */
