#ifndef DOWNLOAD_AV_H
#define DOWNLOAD_AV_H

/* Run the built-in FFmpeg pipeline.  Writes a fragmented MP4 stream to
 * stdout (which the download relay converts to a standard MP4).  Returns 0
 * on success, non-zero on failure. */
int download_av_run(const char *input_url, int local_input, long duration_seconds);

#endif
