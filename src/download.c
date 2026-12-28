#include "download.h"
#include "configuration.h"
#include "http.h"
#include "utils.h"
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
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

/* Close every descriptor above stderr.  The download child keeps only its
 * client socket (dup'ed onto stdout), so inherited listeners, epoll fds and
 * other client sockets must not survive the exec. */
static void download_close_extra_fds(void) {
  struct rlimit rl;
  long max_fd = 1024;

  if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY) {
    if (rl.rlim_cur > 65536)
      max_fd = 65536;
    else
      max_fd = (long)rl.rlim_cur;
  }

  for (long fd = 3; fd < max_fd; fd++)
    close((int)fd);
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

static void download_child_exec(int client_fd, const char *headers, size_t headers_len, const char *const argv[]) {
  /* Duplicate above the standard descriptors so redirecting stdin/stderr
   * cannot accidentally close the only copy of the client socket. */
  int out_fd = fcntl(client_fd, F_DUPFD, 3);
  int devnull_fd;

  if (out_fd < 0)
    _exit(1);

  /* The worker ignores SIGPIPE.  FFmpeg should instead die when the browser
   * closes the socket, so restore the default disposition for the child. */
  signal(SIGPIPE, SIG_DFL);

  devnull_fd = open("/dev/null", O_RDWR);
  if (devnull_fd >= 0) {
    (void)dup2(devnull_fd, STDIN_FILENO);
    (void)dup2(devnull_fd, STDERR_FILENO);
    if (devnull_fd > STDERR_FILENO)
      close(devnull_fd);
  }

  if (dup2(out_fd, STDOUT_FILENO) < 0)
    _exit(1);

  download_close_extra_fds();

  int flags = fcntl(STDOUT_FILENO, F_GETFL, 0);
  if (flags >= 0)
    (void)fcntl(STDOUT_FILENO, F_SETFL, flags & ~O_NONBLOCK);

  if (download_write_all(STDOUT_FILENO, headers, headers_len) != 0)
    _exit(1);

  execvp(argv[0], (char *const *)(uintptr_t)argv);
  _exit(127);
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

    download_child_exec(c->fd, headers, (size_t)headers_len, argv);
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
