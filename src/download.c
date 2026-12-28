#include "download.h"
#include "configuration.h"
#include "http.h"
#include "utils.h"
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define DOWNLOAD_URL_MAX 8192
#define DOWNLOAD_FILENAME_MAX (HTTP_DOWNLOAD_FILENAME_MAX + 16)
#define DOWNLOAD_HEADERS_MAX 1536
#define DOWNLOAD_ARGV_MAX 256
/* Reserve slots for the fixed FFmpeg arguments appended after user args. */
#define DOWNLOAD_ARGV_RESERVED 64

/* Close every descriptor above stderr, keeping the listed descriptors open.
 * Inherited listeners, epoll fds and other client sockets must not survive
 * into the relay or FFmpeg processes. */
static void download_close_fds_except(const int *keep, size_t keep_count) {
  struct rlimit rl;
  long max_fd = 1024;

  if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY) {
    if (rl.rlim_cur > 65536)
      max_fd = 65536;
    else
      max_fd = (long)rl.rlim_cur;
  }

  for (long fd = 3; fd < max_fd; fd++) {
    int allowed = 0;
    for (size_t i = 0; i < keep_count; i++) {
      if (keep[i] == (int)fd) {
        allowed = 1;
        break;
      }
    }
    if (!allowed)
      close((int)fd);
  }
}

static int download_write_all(int fd, const void *data, size_t len) {
  const char *p = data;

  while (len > 0) {
    ssize_t written = write(fd, p, len);
    if (written < 0) {
      if (errno == EINTR)
        continue;
      return -1;
    }
    if (written == 0)
      return -1;
    p += written;
    len -= (size_t)written;
  }
  return 0;
}

int download_ffmpeg_available(void) {
  const char *path = (config.ffmpeg_path && config.ffmpeg_path[0]) ? config.ffmpeg_path : "ffmpeg";

  if (strchr(path, '/'))
    return access(path, X_OK) == 0;

  const char *env_path = getenv("PATH");
  if (!env_path || !env_path[0])
    return 0;

  char *copy = strdup(env_path);
  if (!copy)
    return 0;

  int found = 0;
  char candidate[1024];
  char *saveptr = NULL;

  for (char *dir = strtok_r(copy, ":", &saveptr); dir; dir = strtok_r(NULL, ":", &saveptr)) {
    int n = snprintf(candidate, sizeof(candidate), "%s/%s", dir[0] ? dir : ".", path);
    if (n > 0 && (size_t)n < sizeof(candidate) && access(candidate, X_OK) == 0) {
      found = 1;
      break;
    }
  }

  free(copy);
  return found;
}

static bool download_url_has_token(const char *url) { return url && strcasestr(url, "r2h-token=") != NULL; }

/* Build the URL FFmpeg should request for a site-relative catch-up path.  We
 * connect to the local address the client used instead of the public Host
 * header, and inject r2h-token here so a cookie-only or User-Agent token on
 * the browser request does not need to be forwarded. */
static int download_build_local_url(connection_t *c, const char *path, char *out, size_t out_size) {
  struct sockaddr_storage local;
  socklen_t local_len = sizeof(local);
  char host[NI_MAXHOST];
  char serv[NI_MAXSERV];
  char authority[512];
  int written;

  if (!c || c->fd < 0 || !path || path[0] != '/')
    return -1;

  if (getsockname(c->fd, (struct sockaddr *)&local, &local_len) != 0)
    return -1;

  if (local.ss_family != AF_INET && local.ss_family != AF_INET6)
    return -1;

  if (getnameinfo((struct sockaddr *)&local, local_len, host, sizeof(host), serv, sizeof(serv),
                  NI_NUMERICHOST | NI_NUMERICSERV) != 0)
    return -1;

  if (local.ss_family == AF_INET6)
    written = snprintf(authority, sizeof(authority), "[%s]:%s", host, serv);
  else
    written = snprintf(authority, sizeof(authority), "%s:%s", host, serv);

  if (written < 0 || (size_t)written >= sizeof(authority))
    return -1;

  written = snprintf(out, out_size, "http://%s%s", authority, path);
  if (written < 0 || (size_t)written >= out_size)
    return -1;

  if (config.r2h_token && config.r2h_token[0] && !download_url_has_token(out)) {
    char *encoded = http_url_encode(config.r2h_token);
    if (!encoded)
      return -1;

    size_t used = strlen(out);
    const char *sep = strchr(out, '?') ? "&" : "?";
    written = snprintf(out + used, out_size - used, "%sr2h-token=%s", sep, encoded);
    free(encoded);
    if (written < 0 || (size_t)written >= out_size - used)
      return -1;
  }

  return 0;
}

/* Split an FFmpeg argument string on whitespace, honoring simple single and
 * double quotes.  The returned pointers live inside `str`, which the caller
 * keeps alive until after fork(). */
static int download_split_args(char *str, const char **tokens, int max_tokens) {
  int count = 0;
  char *p = str;

  while (*p && count < max_tokens - 1) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
      p++;
    if (!*p)
      break;

    char *start = p;
    char *w = p;
    char quote = 0;

    while (*p) {
      char ch = *p;
      if (quote) {
        if (ch == quote) {
          quote = 0;
          p++;
          continue;
        }
        *w++ = ch;
        p++;
      } else if (ch == '"' || ch == '\'') {
        quote = ch;
        p++;
      } else if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
        break;
      } else {
        *w++ = ch;
        p++;
      }
    }

    char delimiter = *p;
    *w = '\0';
    tokens[count++] = start;
    if (delimiter)
      p++;
  }
  tokens[count] = NULL;
  return count;
}

static int download_parse_duration(const char *value, long *seconds) {
  char *end = NULL;
  long parsed;

  *seconds = 0;
  if (!value || !value[0])
    return 0;

  errno = 0;
  parsed = strtol(value, &end, 10);
  if (errno != 0 || end == value || *end != '\0' || parsed <= 0)
    return -1;

  /* A full-day cap keeps a mistyped or malicious duration from holding a
   * client slot and a router CPU/disk queue open indefinitely. */
  if (parsed > 86400)
    parsed = 86400;
  *seconds = parsed;
  return 0;
}

#define DOWNLOAD_STDERR_MAX 2048
#define DOWNLOAD_FIRST_BYTE_TIMEOUT_MS 20000
#define DOWNLOAD_STREAM_IDLE_TIMEOUT_MS 30000

static void download_write_error(int fd, int status, const char *reason, const char *detail) {
  char head[320];
  char body[512];
  int n;
  int body_len;

  n = snprintf(body, sizeof(body), "Download failed: %s\n", detail);
  body_len = n > 0 ? n : 0;

  n = snprintf(head, sizeof(head),
               "HTTP/1.1 %d %s\r\n"
               "Content-Type: text/plain; charset=utf-8\r\n"
               "Content-Length: %d\r\n"
               "Cache-Control: no-store\r\n"
               "Connection: close\r\n"
               "\r\n",
               status, reason, body_len);
  if (n > 0)
    (void)download_write_all(fd, head, (size_t)n);
  if (body_len > 0)
    (void)download_write_all(fd, body, (size_t)body_len);
}

/* Write one HTTP/1.1 chunk: hex length, data, CRLF. */
static int download_write_chunk(int fd, const void *data, size_t len) {
  char size_line[32];
  int n = snprintf(size_line, sizeof(size_line), "%zx\r\n", len);

  if (n <= 0 || download_write_all(fd, size_line, (size_t)n) != 0)
    return -1;
  if (download_write_all(fd, data, len) != 0)
    return -1;
  return download_write_all(fd, "\r\n", 2);
}

/* Extract the last non-empty line of FFmpeg's stderr, drop control
 * characters, and cut any embedded URL so a failed download reports a short
 * reason without echoing the media URL (which can carry auth tokens). */
static void download_stderr_last_line(const char *buf, char *out, size_t out_size) {
  size_t len = strlen(buf);
  size_t start;
  size_t n = 0;
  const char *p;

  while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r' || buf[len - 1] == ' ' || buf[len - 1] == '\t'))
    len--;
  start = len;
  while (start > 0 && buf[start - 1] != '\n')
    start--;

  for (p = buf + start; p < buf + len && n + 1 < out_size; p++) {
    unsigned char ch = (unsigned char)*p;
    if (ch == '\r' || ch == '\n' || ch == '\t')
      ch = ' ';
    if (ch < 32 || ch == 127)
      continue;
    out[n++] = (char)ch;
  }
  out[n] = '\0';

  for (size_t i = 0; i + 7 < n; i++) {
    if (strncmp(out + i, "http://", 7) == 0 || strncmp(out + i, "https://", 8) == 0) {
      n = i;
      break;
    }
  }
  while (n > 0 && out[n - 1] == ' ')
    n--;
  out[n] = '\0';
}

#define DOWNLOAD_INIT_MAX 32768

static uint32_t download_be32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t download_be64(const uint8_t *p) {
  return ((uint64_t)download_be32(p) << 32) | (uint64_t)download_be32(p + 4);
}

static void download_put_be32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v >> 24);
  p[1] = (uint8_t)(v >> 16);
  p[2] = (uint8_t)(v >> 8);
  p[3] = (uint8_t)v;
}

static void download_put_be64(uint8_t *p, uint64_t v) {
  download_put_be32(p, (uint32_t)(v >> 32));
  download_put_be32(p + 4, (uint32_t)v);
}

/* The fragmented MP4 from FFmpeg has an empty moov with zero durations, so
 * players show a 0:00 progress bar and refuse to seek.  Patch the movie and
 * track durations to the programme length requested by the client. */
static void download_patch_mp4_boxes(uint8_t *data, size_t start, size_t end, long seconds,
                                     uint32_t *movie_timescale, int depth) {
  size_t off = start;

  if (seconds <= 0 || depth > 4)
    return;

  while (off + 8 <= end) {
    uint64_t box_size = download_be32(data + off);
    size_t header = 8;

    if (box_size == 1) {
      if (off + 16 > end)
        break;
      box_size = download_be64(data + off + 8);
      header = 16;
    } else if (box_size == 0) {
      box_size = end - off;
    }
    if (box_size < header || box_size > end - off)
      break;

    if (memcmp(data + off + 4, "mvhd", 4) == 0 && box_size >= header + 20) {
      uint8_t *p = data + off + header;
      if (p[0] == 0) {
        uint32_t ts = download_be32(p + 12);
        uint64_t dur = (uint64_t)ts * (uint64_t)seconds;
        if (ts != 0) {
          if (movie_timescale)
            *movie_timescale = ts;
          download_put_be32(p + 16, dur > UINT32_MAX ? UINT32_MAX : (uint32_t)dur);
        }
      } else if (p[0] == 1 && box_size >= header + 32) {
        uint32_t ts = download_be32(p + 20);
        if (ts != 0) {
          if (movie_timescale)
            *movie_timescale = ts;
          download_put_be64(p + 24, (uint64_t)ts * (uint64_t)seconds);
        }
      }
    } else if (memcmp(data + off + 4, "tkhd", 4) == 0 && movie_timescale && *movie_timescale != 0) {
      uint8_t *p = data + off + header;
      uint64_t dur = (uint64_t)*movie_timescale * (uint64_t)seconds;
      if (p[0] == 0 && box_size >= header + 24)
        download_put_be32(p + 20, dur > UINT32_MAX ? UINT32_MAX : (uint32_t)dur);
      else if (p[0] == 1 && box_size >= header + 36)
        download_put_be64(p + 28, dur);
    } else if (memcmp(data + off + 4, "mdhd", 4) == 0) {
      uint8_t *p = data + off + header;
      if (p[0] == 0 && box_size >= header + 20) {
        uint32_t ts = download_be32(p + 12);
        uint64_t dur = (uint64_t)ts * (uint64_t)seconds;
        if (ts != 0)
          download_put_be32(p + 16, dur > UINT32_MAX ? UINT32_MAX : (uint32_t)dur);
      } else if (p[0] == 1 && box_size >= header + 32) {
        uint32_t ts = download_be32(p + 20);
        if (ts != 0)
          download_put_be64(p + 24, (uint64_t)ts * (uint64_t)seconds);
      }
    } else if (memcmp(data + off + 4, "mehd", 4) == 0) {
      uint8_t *p = data + off + header;
      uint64_t dur = (uint64_t)(movie_timescale && *movie_timescale ? *movie_timescale : 1000) * (uint64_t)seconds;
      if (p[0] == 0 && box_size >= header + 8)
        download_put_be32(p + 4, dur > UINT32_MAX ? UINT32_MAX : (uint32_t)dur);
      else if (p[0] == 1 && box_size >= header + 12)
        download_put_be64(p + 4, dur);
    } else if (memcmp(data + off + 4, "moov", 4) == 0 || memcmp(data + off + 4, "trak", 4) == 0 ||
               memcmp(data + off + 4, "mdia", 4) == 0) {
      download_patch_mp4_boxes(data, off + header, off + (size_t)box_size, seconds, movie_timescale, depth + 1);
    }

    off += (size_t)box_size;
  }
}

/* 1: complete moov follows ftyp, 0: need more bytes, -1: no moov at start. */
static int download_mp4_moov_state(const uint8_t *buf, size_t len) {
  size_t off = 0;

  while (off + 8 <= len) {
    uint64_t box_size = download_be32(buf + off);
    size_t header = 8;

    if (box_size == 1) {
      if (off + 16 > len)
        return 0;
      box_size = download_be64(buf + off + 8);
      header = 16;
    } else if (box_size == 0) {
      return 0;
    }
    if (box_size < header)
      return -1;

    if (memcmp(buf + off + 4, "moov", 4) == 0)
      return box_size > len - off ? 0 : 1;
    if (memcmp(buf + off + 4, "mdat", 4) == 0 || memcmp(buf + off + 4, "moof", 4) == 0)
      return -1;
    if (box_size > len - off)
      return 0;
    off += (size_t)box_size;
  }
  return 0;
}

static void download_patch_moov_duration(uint8_t *buf, size_t len, long seconds) {
  size_t off = 0;

  while (off + 8 <= len) {
    uint64_t box_size = download_be32(buf + off);
    size_t header = 8;

    if (box_size == 1) {
      if (off + 16 > len)
        return;
      box_size = download_be64(buf + off + 8);
      header = 16;
    } else if (box_size == 0) {
      box_size = len - off;
    }
    if (box_size < header || box_size > len - off)
      return;

    if (memcmp(buf + off + 4, "moov", 4) == 0) {
      uint32_t movie_timescale = 0;
      download_patch_mp4_boxes(buf, off + header, off + (size_t)box_size, seconds, &movie_timescale, 0);
      return;
    }
    off += (size_t)box_size;
  }
}

static void download_kill_child(pid_t pid) {
  kill(pid, SIGKILL);
  while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {
  }
}

/* Relay FFmpeg's MP4 output to the client socket.  The response headers are
 * written only after FFmpeg produces its first byte, so an unreachable or
 * empty source yields a real HTTP error instead of a zero-byte 200 file. */
static void download_child_exec(int client_fd, const char *headers, size_t headers_len,
                                const char *const argv[], long duration_seconds) {
  int out_pipe[2];
  int err_pipe[2];
  int err_fd;
  pid_t ff_pid;
  int status = 0;
  int headers_sent = 0;
  int source_eof = 0;
  int init_done = 0;
  char errbuf[DOWNLOAD_STDERR_MAX];
  size_t errlen = 0;
  char buf[65536];
  unsigned char init_buf[DOWNLOAD_INIT_MAX];
  size_t init_len = 0;
  char detail[300];

  if (pipe(out_pipe) != 0)
    _exit(1);
  if (pipe(err_pipe) != 0)
    _exit(1);

  ff_pid = fork();
  if (ff_pid < 0)
    _exit(1);

  if (ff_pid == 0) {
    int keep[2] = {out_pipe[1], err_pipe[1]};
    int devnull_fd;

    signal(SIGPIPE, SIG_DFL);

    devnull_fd = open("/dev/null", O_RDWR);
    if (devnull_fd >= 0) {
      (void)dup2(devnull_fd, STDIN_FILENO);
      if (devnull_fd > STDERR_FILENO)
        close(devnull_fd);
    }
    if (dup2(out_pipe[1], STDOUT_FILENO) < 0)
      _exit(1);
    if (dup2(err_pipe[1], STDERR_FILENO) < 0)
      _exit(1);

    download_close_fds_except(keep, 2);

    execvp(argv[0], (char *const *)(uintptr_t)argv);
    _exit(127);
  }

  close(out_pipe[1]);
  close(err_pipe[1]);
  err_fd = err_pipe[0];

  {
    int keep[3] = {client_fd, out_pipe[0], err_pipe[0]};
    download_close_fds_except(keep, 3);
  }

  {
    int flags = fcntl(client_fd, F_GETFL, 0);
    if (flags >= 0)
      (void)fcntl(client_fd, F_SETFL, flags & ~O_NONBLOCK);
  }
  for (int i = 0; i < 2; i++) {
    int fd = i == 0 ? out_pipe[0] : err_pipe[0];
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0)
      (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  }

  for (;;) {
    struct pollfd fds[2];
    int pr;

    fds[0].fd = out_pipe[0];
    fds[0].events = POLLIN;
    fds[0].revents = 0;
    fds[1].fd = err_fd;
    fds[1].events = POLLIN;
    fds[1].revents = 0;

    pr = poll(fds, 2, headers_sent ? DOWNLOAD_STREAM_IDLE_TIMEOUT_MS : DOWNLOAD_FIRST_BYTE_TIMEOUT_MS);
    if (pr < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    if (pr == 0) {
      download_kill_child(ff_pid);
      if (!headers_sent)
        download_write_error(client_fd, 504, "Gateway Timeout", "timed out waiting for media data from the source");
      _exit(0);
    }

    if (err_fd >= 0 && (fds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
      ssize_t n = read(err_fd, buf, sizeof(buf));
      if (n > 0) {
        if (errlen + (size_t)n >= sizeof(errbuf)) {
          size_t drop = errlen + (size_t)n - (sizeof(errbuf) - 1);
          if (drop >= errlen)
            errlen = 0;
          else {
            memmove(errbuf, errbuf + drop, errlen - drop);
            errlen -= drop;
          }
        }
        memcpy(errbuf + errlen, buf, (size_t)n);
        errlen += (size_t)n;
        errbuf[errlen] = '\0';
      } else if (n == 0) {
        close(err_fd);
        err_fd = -1;
      }
    }

    if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
      ssize_t n = read(out_pipe[0], buf, sizeof(buf));
      if (n > 0) {
        if (!init_done) {
          size_t copy = (size_t)n;
          int moov_state;

          if (copy > sizeof(init_buf) - init_len)
            copy = sizeof(init_buf) - init_len;
          memcpy(init_buf + init_len, buf, copy);
          init_len += copy;

          moov_state = download_mp4_moov_state(init_buf, init_len);
          if (moov_state == 1)
            download_patch_moov_duration(init_buf, init_len, duration_seconds);

          if (moov_state != 0 || init_len == sizeof(init_buf)) {
            if (download_write_all(client_fd, headers, headers_len) != 0) {
              download_kill_child(ff_pid);
              _exit(0);
            }
            headers_sent = 1;
            if (download_write_chunk(client_fd, init_buf, init_len) != 0) {
              download_kill_child(ff_pid);
              _exit(0);
            }
            init_done = 1;
            if (copy < (size_t)n && download_write_chunk(client_fd, buf + copy, (size_t)n - copy) != 0) {
              download_kill_child(ff_pid);
              _exit(0);
            }
          }
        } else if (download_write_chunk(client_fd, buf, (size_t)n) != 0) {
          download_kill_child(ff_pid);
          _exit(0);
        }
      } else if (n == 0) {
        source_eof = 1;
        break;
      }
    }
  }

  close(out_pipe[0]);
  if (err_fd >= 0)
    close(err_fd);
  while (waitpid(ff_pid, &status, 0) < 0 && errno == EINTR) {
  }

  if (headers_sent && source_eof)
    (void)download_write_all(client_fd, "0\r\n\r\n", 5);

  if (!headers_sent) {
    errbuf[errlen] = '\0';
    detail[0] = '\0';
    download_stderr_last_line(errbuf, detail, sizeof(detail));
    if (detail[0] == '\0') {
      if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
        snprintf(detail, sizeof(detail), "the source produced no media data");
      else
        snprintf(detail, sizeof(detail), "FFmpeg could not read the source (exit status %d)",
                 WIFEXITED(status) ? WEXITSTATUS(status) : 1);
    }
    download_write_error(client_fd, 502, "Bad Gateway", detail);
  }
  _exit(0);
}

int handle_download_request(connection_t *c) {
  const char *query_start = NULL;
  const char *params = NULL;
  int is_get;
  int is_post;
  char raw_url[DOWNLOAD_URL_MAX];
  char duration_value[32] = {0};
  char raw_filename[1024] = {0};
  char input_url[DOWNLOAD_URL_MAX];
  char filename[DOWNLOAD_FILENAME_MAX];
  char disposition[1024];
  char headers[DOWNLOAD_HEADERS_MAX];
  char duration_arg[32];
  char *args_copy = NULL;
  const char *argv[DOWNLOAD_ARGV_MAX];
  char ffmpeg_path[1024];
  long duration = 0;
  int local_input = 0;
  int headers_len;
  int argc = 0;
  int disposition_len;
  pid_t pid;

  if (!c)
    return -1;
  if (!c->http_req) {
    http_send_500(c);
    return 0;
  }

  is_get = strcasecmp(c->http_req->method, "GET") == 0;
  is_post = strcasecmp(c->http_req->method, "POST") == 0;
  if (!is_get && !is_post) {
    http_send_400(c);
    return 0;
  }

  if (is_post) {
    if (!c->http_req->body || c->http_req->body_len == 0) {
      http_send_400(c);
      return 0;
    }
    /* application/x-www-form-urlencoded uses '+' for spaces; the generic
     * query parser only understands %XX escapes. */
    for (char *p = c->http_req->body; *p; p++) {
      if (*p == '+')
        *p = ' ';
    }
    params = c->http_req->body;
  } else {
    query_start = strchr(c->http_req->url, '?');
    if (!query_start) {
      http_send_400(c);
      return 0;
    }
    params = query_start + 1;
  }

  if (http_parse_query_param(params, "url", raw_url, sizeof(raw_url)) != 0 || raw_url[0] == '\0') {
    http_send_400(c);
    return 0;
  }

  (void)http_parse_query_param(params, "duration", duration_value, sizeof(duration_value));
  (void)http_parse_query_param(params, "filename", raw_filename, sizeof(raw_filename));

  if (download_parse_duration(duration_value, &duration) != 0) {
    http_send_400(c);
    return 0;
  }

  if (raw_url[0] == '/') {
    if (download_build_local_url(c, raw_url, input_url, sizeof(input_url)) != 0) {
      logger(LOG_ERROR, "Download: Failed to build local media URL");
      http_send_503(c);
      return 0;
    }
    local_input = 1;
  } else if (strncasecmp(raw_url, "http://", 7) == 0 || strncasecmp(raw_url, "https://", 8) == 0) {
    if (strlen(raw_url) >= sizeof(input_url)) {
      http_send_400(c);
      return 0;
    }
    snprintf(input_url, sizeof(input_url), "%s", raw_url);
  } else {
    http_send_400(c);
    return 0;
  }

  snprintf(filename, sizeof(filename), "%s", "download.mp4");
  if (raw_filename[0] &&
      http_sanitize_download_filename_with_suffix(raw_filename, filename, sizeof(filename), ".mp4") != 0) {
    snprintf(filename, sizeof(filename), "%s", "download.mp4");
  }

  if (!download_ffmpeg_available()) {
    logger(LOG_ERROR, "Download: FFmpeg executable not available");
    http_send_503(c);
    return 0;
  }

  disposition_len = http_build_content_disposition_header(filename, disposition, sizeof(disposition));
  if (disposition_len < 0) {
    http_send_500(c);
    return 0;
  }

  headers_len = snprintf(headers, sizeof(headers),
                         "HTTP/1.1 200 OK\r\n"
                         "Content-Type: video/mp4\r\n"
                         "%s"
                         "Cache-Control: no-store\r\n"
                         "Transfer-Encoding: chunked\r\n"
                         "Connection: close\r\n"
                         "\r\n",
                         disposition);
  if (headers_len < 0 || (size_t)headers_len >= sizeof(headers)) {
    http_send_500(c);
    return 0;
  }

  snprintf(ffmpeg_path, sizeof(ffmpeg_path), "%s",
           (config.ffmpeg_path && config.ffmpeg_path[0]) ? config.ffmpeg_path : "ffmpeg");
  argv[argc++] = ffmpeg_path;

  args_copy = strdup(config.ffmpeg_args ? config.ffmpeg_args : "");
  if (!args_copy) {
    http_send_500(c);
    return 0;
  }

  argc += download_split_args(args_copy, argv + argc, DOWNLOAD_ARGV_MAX - argc - DOWNLOAD_ARGV_RESERVED);

  argv[argc++] = "-hide_banner";
  argv[argc++] = "-loglevel";
  argv[argc++] = "error";
  argv[argc++] = "-nostdin";
  argv[argc++] = "-fflags";
  argv[argc++] = "+genpts";
  if (local_input) {
    argv[argc++] = "-headers";
    argv[argc++] = "X-R2H-Download: 1\r\n";
  }
  argv[argc++] = "-i";
  argv[argc++] = input_url;

  if (duration > 0) {
    snprintf(duration_arg, sizeof(duration_arg), "%ld", duration);
    argv[argc++] = "-t";
    argv[argc++] = duration_arg;
  }

  argv[argc++] = "-map";
  argv[argc++] = "0:v:0?";
  argv[argc++] = "-map";
  argv[argc++] = "0:a:0?";
  argv[argc++] = "-c:v";
  argv[argc++] = "copy";
  argv[argc++] = "-c:a";
  argv[argc++] = "aac";
  argv[argc++] = "-b:a";
  argv[argc++] = "128k";
  argv[argc++] = "-movflags";
  argv[argc++] = "frag_keyframe+empty_moov+default_base_moof";
  argv[argc++] = "-f";
  argv[argc++] = "mp4";
  argv[argc++] = "pipe:1";
  argv[argc] = NULL;

  pid = fork();
  if (pid < 0) {
    logger(LOG_ERROR, "Download: fork failed: %s", strerror(errno));
    free(args_copy);
    http_send_503(c);
    return 0;
  }

  if (pid == 0) {
    /* Double-fork: the intermediate child exits immediately, so the worker
     * does not accumulate zombies and the download survives a worker
     * restart.  The grandchild is reparented to init. */
    pid_t grandchild = fork();
    if (grandchild < 0)
      _exit(1);
    if (grandchild > 0)
      _exit(0);

    download_child_exec(c->fd, headers, (size_t)headers_len, argv, duration);
    _exit(127);
  }

  while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {
  }

  /* The child owns its duplicate of the socket.  Mark this connection so the
   * worker closes its descriptor after the route handler returns; it must not
   * send anything else on a socket the child is writing to. */
  c->state = CONN_CLOSING;

  free(args_copy);
  return 0;
}
