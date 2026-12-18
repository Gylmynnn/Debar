#define _GNU_SOURCE
#include "player.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifdef DEBAR_HAVE_GDK_PIXBUF
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gio/gio.h>
#endif

#include "jobs.h"

extern char **environ;

#define PLAYER_POLL_MS 1000
#define PLAYER_ACTION_TIMEOUT_MS 2000
#define PLAYER_META_TIMEOUT_MS 1500
#define PLAYER_COVER_TIMEOUT_MS 3000
#define PLAYER_COVER_DL_TIMEOUT_MS 12000
#define PLAYER_COVER_MAX_URI (24 * 1024 * 1024)
#define PLAYER_COVER_DECODE_MAX 1024
#define CAVA_RESTART_MS 3000
#define CAVA_MISSING_RETRY_MS 5000

struct player {
  /* cava visualizer */
  pid_t cava_pid;
  int cava_fd;
  char cava_config[PATH_MAX];
  char cava_line[2048];
  size_t cava_len;
  bool cava_running;
  long long cava_restart_at_ms;
  double bars[PLAYER_BARS];

  /* MPRIS metadata */
  bool available;
  player_status_t status;
  char player_name[64];
  char player_id[192]; /* MPRIS instance name used to target controls */
  char title[256];
  char artist[256];
  char album[256];
  long long base_position_us;
  long long base_mono_ms;
  long long length_us;
  bool meta_in_flight;
  bool refresh_pending;
  long long next_poll_ms;

  /* cover art (fetched/decoded asynchronously after the track changes) */
  cairo_surface_t *cover;
  char cover_key[1024];     /* key of the last completed attempt */
  char cover_job_key[1024]; /* key currently being fetched */
  char cover_temp[PATH_MAX];
  char cover_remote_url[2048];
  bool cover_in_flight;
  long long cover_retry_ms;

  bool dirty;
};

static long long mono_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

/* ---------------- cava visualizer ----------------------------------------- */

static bool write_all(int fd, const char *text) {
  size_t left = strlen(text);
  while (left > 0) {
    const ssize_t n = write(fd, text, left);
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n <= 0) {
      return false;
    }
    text += n;
    left -= (size_t)n;
  }
  return true;
}

static bool make_cava_config(char *out, size_t size) {
  const char *dir = getenv("XDG_RUNTIME_DIR");
  if (dir == NULL || dir[0] == '\0') {
    dir = "/tmp";
  }
  const int n = snprintf(out, size, "%s/debar-cava-XXXXXX", dir);
  if (n <= 0 || (size_t)n >= size) {
    return false;
  }
  const int fd = mkstemp(out);
  if (fd < 0) {
    return false;
  }
  static const char CONF[] =
      "[general]\n"
      "bars = 32\n"
      "framerate = 30\n"
      "sensitivity = 100\n"
      "[input]\n"
      "method = pulse\n"
      "source = auto\n"
      "[output]\n"
      "method = raw\n"
      "raw_target = /dev/stdout\n"
      "data_format = ascii\n"
      "ascii_max_range = 100\n"
      "bar_delimiter = 59\n";
  const bool ok = write_all(fd, CONF);
  close(fd);
  if (!ok) {
    unlink(out);
    out[0] = '\0';
  }
  return ok;
}

static void cava_clear_bars(player_t *p) {
  bool had = false;
  for (int i = 0; i < PLAYER_BARS; i++) {
    if (p->bars[i] > 0.0) {
      had = true;
    }
    p->bars[i] = 0.0;
  }
  if (had) {
    p->dirty = true;
  }
}

static void cava_mark_exited(player_t *p) {
  if (!p->cava_running && p->cava_fd < 0) {
    return;
  }
  if (p->cava_fd >= 0) {
    close(p->cava_fd);
    p->cava_fd = -1;
  }
  p->cava_running = false;
  p->cava_len = 0;
  cava_clear_bars(p);
  p->cava_restart_at_ms = mono_ms() + CAVA_RESTART_MS;
}

static bool spawn_cava(player_t *p) {
  if (p->cava_config[0] == '\0') {
    p->cava_restart_at_ms = mono_ms() + CAVA_MISSING_RETRY_MS;
    return false;
  }

  int fds[2];
  if (pipe2(fds, O_CLOEXEC) != 0) {
    p->cava_restart_at_ms = mono_ms() + CAVA_RESTART_MS;
    return false;
  }
  const int flags = fcntl(fds[0], F_GETFL, 0);
  if (flags >= 0) {
    (void)fcntl(fds[0], F_SETFL, flags | O_NONBLOCK);
  }

  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null",
                                   O_RDONLY, 0);
  posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO);
  posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null",
                                   O_WRONLY, 0);

  char *const argv[] = {"cava", "-p", p->cava_config, NULL};
  pid_t pid = 0;
  const int rc = posix_spawnp(&pid, "cava", &actions, NULL, argv, environ);
  posix_spawn_file_actions_destroy(&actions);
  close(fds[1]);
  if (rc != 0) {
    close(fds[0]);
    p->cava_restart_at_ms = mono_ms() + CAVA_MISSING_RETRY_MS;
    return false;
  }

  p->cava_pid = pid;
  p->cava_fd = fds[0];
  p->cava_len = 0;
  p->cava_running = true;
  return true;
}

static void parse_cava_line(player_t *p, const char *line) {
  double values[PLAYER_BARS];
  int n = 0;
  const char *s = line;
  while (n < PLAYER_BARS) {
    while (*s == ' ' || *s == ';' || *s == '\t' || *s == '\r') {
      s++;
    }
    if (*s == '\0') {
      break;
    }
    char *end = NULL;
    const long v = strtol(s, &end, 10);
    if (end == s) {
      break;
    }
    long clamped = v < 0 ? 0 : (v > 100 ? 100 : v);
    values[n++] = (double)clamped / 100.0;
    s = end;
  }
  if (n == 0) {
    return;
  }
  while (n < PLAYER_BARS) {
    values[n++] = 0.0;
  }

  bool changed = false;
  for (int i = 0; i < PLAYER_BARS; i++) {
    if (fabs(values[i] - p->bars[i]) > 0.004) {
      changed = true;
      break;
    }
  }
  if (changed) {
    memcpy(p->bars, values, sizeof(values));
    p->dirty = true;
  }
}

int player_event_fd(const player_t *p) {
  if (p == NULL || !p->cava_running || p->cava_fd < 0) {
    return -1;
  }
  return p->cava_fd;
}

void player_drain_events(player_t *p) {
  if (p == NULL || p->cava_fd < 0) {
    return;
  }

  char buf[2048];
  for (;;) {
    const ssize_t n = read(p->cava_fd, buf, sizeof(buf));
    if (n > 0) {
      for (ssize_t i = 0; i < n; i++) {
        const char c = buf[i];
        if (c == '\n') {
          p->cava_line[p->cava_len] = '\0';
          parse_cava_line(p, p->cava_line);
          p->cava_len = 0;
        } else if (p->cava_len + 1 < sizeof(p->cava_line)) {
          p->cava_line[p->cava_len++] = c;
        }
      }
      continue;
    }
    if (n == 0) {
      cava_mark_exited(p);
      break;
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      break;
    }
    cava_mark_exited(p);
    break;
  }
}

/* ---------------- MPRIS metadata (playerctl) ------------------------------- */

static void copy_field(const char *start, const char *end, char *dst,
                       size_t cap) {
  size_t n = 0;
  for (const char *s = start; s < end && n + 1 < cap; s++) {
    unsigned char c = (unsigned char)*s;
    if (c < 0x20 || c == 0x7f) {
      c = ' ';
    }
    dst[n++] = (char)c;
  }
  dst[n] = '\0';
}

static long long parse_ll(const char *text, long long fallback) {
  if (text == NULL || text[0] == '\0') {
    return fallback;
  }
  char *end = NULL;
  const long long v = strtoll(text, &end, 10);
  if (end == text) {
    return fallback;
  }
  return v;
}

static void clear_metadata(player_t *p) {
  p->available = false;
  p->status = PLAYER_STATUS_STOPPED;
  p->player_name[0] = '\0';
  p->player_id[0] = '\0';
  p->title[0] = '\0';
  p->artist[0] = '\0';
  p->album[0] = '\0';
  p->base_position_us = 0;
  p->base_mono_ms = mono_ms();
  p->length_us = -1;
}

typedef struct meta_candidate {
  char name[64];
  char instance[192];
  char status_text[32];
  char artist[256];
  char title[256];
  char album[256];
  char position_text[64];
  char length_text[64];
  player_status_t status;
} meta_candidate_t;

static int status_rank(player_status_t status) {
  switch (status) {
  case PLAYER_STATUS_PLAYING:
    return 2;
  case PLAYER_STATUS_PAUSED:
    return 1;
  default:
    return 0;
  }
}

static bool parse_candidate(const char *start, const char *end,
                            meta_candidate_t *c) {
  const char *fields[8];
  const char *ends[8];
  const char *cursor = start;
  int nfields = 0;
  for (int i = 0; i < 8; i++) {
    fields[i] = cursor;
    if (i == 7) {
      ends[i] = end;
      nfields++;
      break;
    }
    const char *sep = memchr(cursor, '\x1f', (size_t)(end - cursor));
    if (sep == NULL) {
      break;
    }
    ends[i] = sep;
    cursor = sep + 1;
    nfields++;
  }
  if (nfields < 8) {
    return false;
  }

  memset(c, 0, sizeof(*c));
  copy_field(fields[0], ends[0], c->name, sizeof(c->name));
  copy_field(fields[1], ends[1], c->instance, sizeof(c->instance));
  copy_field(fields[2], ends[2], c->status_text, sizeof(c->status_text));
  copy_field(fields[3], ends[3], c->artist, sizeof(c->artist));
  copy_field(fields[4], ends[4], c->title, sizeof(c->title));
  copy_field(fields[5], ends[5], c->album, sizeof(c->album));
  copy_field(fields[6], ends[6], c->position_text, sizeof(c->position_text));
  copy_field(fields[7], ends[7], c->length_text, sizeof(c->length_text));

  if (strncmp(c->status_text, "Playing", 7) == 0) {
    c->status = PLAYER_STATUS_PLAYING;
  } else if (strncmp(c->status_text, "Paused", 6) == 0) {
    c->status = PLAYER_STATUS_PAUSED;
  } else {
    c->status = PLAYER_STATUS_STOPPED;
  }

  /* Fall back to the instance prefix when playerName is missing. */
  if (c->name[0] == '\0' && c->instance[0] != '\0') {
    const char *dot = strchr(c->instance, '.');
    const size_t n = dot != NULL ? (size_t)(dot - c->instance)
                                 : strlen(c->instance);
    size_t out = 0;
    for (size_t i = 0; i < n && out + 1 < sizeof(c->name); i++) {
      c->name[out++] = c->instance[i];
    }
    c->name[out] = '\0';
  }

  const bool has_identity =
      c->name[0] != '\0' || c->instance[0] != '\0' ||
      c->title[0] != '\0' || c->artist[0] != '\0';
  return has_identity || c->status != PLAYER_STATUS_STOPPED;
}

static void meta_done(void *user, bool ok, const char *output) {
  player_t *p = user;
  p->meta_in_flight = false;

  bool was_available = p->available;
  player_status_t old_status = p->status;
  char old_id[192], old_name[64], old_title[256], old_artist[256];
  char old_album[256];
  snprintf(old_id, sizeof(old_id), "%s", p->player_id);
  snprintf(old_name, sizeof(old_name), "%s", p->player_name);
  snprintf(old_title, sizeof(old_title), "%s", p->title);
  snprintf(old_artist, sizeof(old_artist), "%s", p->artist);
  snprintf(old_album, sizeof(old_album), "%s", p->album);
  const long long old_length = p->length_us;

  if (ok && output != NULL) {
    /* One record per MPRIS player, terminated by 0x1e. */
    meta_candidate_t best;
    memset(&best, 0, sizeof(best));
    bool have_best = false;
    bool best_selected = false;
    int best_rank = -1;

    const char *record = output;
    while (*record != '\0') {
      const char *end = strchr(record, '\x1e');
      if (end == NULL) {
        end = record + strlen(record);
      }
      meta_candidate_t c;
      if (parse_candidate(record, end, &c)) {
        const int rank = status_rank(c.status);
        const bool selected =
            p->player_id[0] != '\0' &&
            strcmp(c.instance, p->player_id) == 0;
        if (!have_best || rank > best_rank ||
            (rank == best_rank && selected && !best_selected)) {
          best = c;
          have_best = true;
          best_selected = selected;
          best_rank = rank;
        }
      }
      if (*end == '\0') {
        break;
      }
      record = end + 1;
    }

    if (have_best) {
      p->available = true;
      p->status = best.status;
      snprintf(p->player_name, sizeof(p->player_name), "%s", best.name);
      snprintf(p->player_id, sizeof(p->player_id), "%s", best.instance);
      snprintf(p->title, sizeof(p->title), "%s", best.title);
      snprintf(p->artist, sizeof(p->artist), "%s", best.artist);
      snprintf(p->album, sizeof(p->album), "%s", best.album);
      p->length_us = parse_ll(best.length_text, -1);
      if (p->length_us <= 0) {
        p->length_us = -1;
      }
      p->base_position_us = parse_ll(best.position_text, 0);
      if (p->base_position_us < 0) {
        p->base_position_us = 0;
      }
      p->base_mono_ms = mono_ms();
    } else {
      p->available = false;
      p->player_id[0] = '\0';
      clear_metadata(p);
    }
  } else {
    clear_metadata(p);
  }

  const bool changed =
      was_available != p->available || old_status != p->status ||
      strcmp(old_id, p->player_id) != 0 ||
      strcmp(old_name, p->player_name) != 0 ||
      strcmp(old_title, p->title) != 0 ||
      strcmp(old_artist, p->artist) != 0 ||
      strcmp(old_album, p->album) != 0 || old_length != p->length_us;
  if (changed) {
    p->dirty = true;
  }

  const long long now = mono_ms();
  if (p->refresh_pending) {
    p->refresh_pending = false;
    p->next_poll_ms = now + 120;
  } else {
    p->next_poll_ms = now + PLAYER_POLL_MS;
  }
}

static void start_meta_job(player_t *p, long long now) {
  static char fmt[] =
      "{{playerName}}\x1f{{playerInstance}}\x1f{{status}}\x1f{{artist}}"
      "\x1f{{title}}\x1f{{album}}\x1f{{position}}\x1f{{mpris:length}}";
  /* `playerctl --all-players metadata` stops at the first successful player,
   * so iterate over the instance list ourselves and separate records with
   * 0x1e (the format fields use 0x1f). */
  static char script[] =
      "set -f; for p in $(playerctl -l 2>/dev/null); do "
      "playerctl -p \"$p\" metadata --format \"$1\" 2>/dev/null; "
      "printf '\\036'; done";
  char *const argv[] = {"sh", "-c", script, "sh", fmt, NULL};
  if (jobs_start(argv, PLAYER_META_TIMEOUT_MS, meta_done, p)) {
    p->meta_in_flight = true;
    return;
  }
  /* No free slot or shell missing: try again on the next tick. */
  p->next_poll_ms = now + PLAYER_POLL_MS;
}

/* ---------------- cover art (MPRIS mpris:artUrl) ------------------------- */

#ifdef DEBAR_HAVE_GDK_PIXBUF
static void cover_current_key(const player_t *p, char *out, size_t cap) {
  if (cap == 0) {
    return;
  }
  if (p == NULL || !p->available) {
    out[0] = '\0';
    return;
  }
  snprintf(out, cap, "%s\x1f%s\x1f%s\x1f%s", p->player_id, p->title,
           p->artist, p->album);
}

static bool ensure_cover_temp(player_t *p) {
  if (p->cover_temp[0] != '\0') {
    return true;
  }
  const char *dir = getenv("XDG_RUNTIME_DIR");
  if (dir == NULL || dir[0] == '\0') {
    dir = "/tmp";
  }
  const int n = snprintf(p->cover_temp, sizeof(p->cover_temp),
                         "%s/debar-cover-XXXXXX", dir);
  if (n <= 0 || (size_t)n >= sizeof(p->cover_temp)) {
    p->cover_temp[0] = '\0';
    return false;
  }
  const int fd = mkstemp(p->cover_temp);
  if (fd < 0) {
    p->cover_temp[0] = '\0';
    return false;
  }
  close(fd);
  return true;
}

static cairo_surface_t *cover_surface_from_pixbuf(GdkPixbuf *pixbuf) {
  const int width = gdk_pixbuf_get_width(pixbuf);
  const int height = gdk_pixbuf_get_height(pixbuf);
  const int channels = gdk_pixbuf_get_n_channels(pixbuf);
  const int stride = gdk_pixbuf_get_rowstride(pixbuf);
  const guchar *pixels = gdk_pixbuf_get_pixels(pixbuf);
  if (width <= 0 || height <= 0 || (channels != 3 && channels != 4)) {
    return NULL;
  }

  cairo_surface_t *surface =
      cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
  if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
    cairo_surface_destroy(surface);
    return NULL;
  }
  guint32 *dst = (guint32 *)cairo_image_surface_get_data(surface);
  const int dst_stride = cairo_image_surface_get_stride(surface) / 4;
  for (int y = 0; y < height; y++) {
    for (int x = 0; x < width; x++) {
      const guchar *px = pixels + (gsize)y * (gsize)stride +
                         (gsize)x * (gsize)channels;
      const guint32 a = channels == 4 ? px[3] : 255u;
      const guint32 r = (guint32)px[0] * a / 255u;
      const guint32 g = (guint32)px[1] * a / 255u;
      const guint32 b = (guint32)px[2] * a / 255u;
      dst[(gsize)y * (gsize)dst_stride + (gsize)x] =
          (a << 24) | (r << 16) | (g << 8) | b;
    }
  }
  cairo_surface_mark_dirty(surface);
  return surface;
}

static GdkPixbuf *cover_sharpen(GdkPixbuf *pixbuf, double amount) {
  const int w = gdk_pixbuf_get_width(pixbuf);
  const int h = gdk_pixbuf_get_height(pixbuf);
  const int ch = gdk_pixbuf_get_n_channels(pixbuf);
  const int stride = gdk_pixbuf_get_rowstride(pixbuf);
  GdkPixbuf *out = gdk_pixbuf_copy(pixbuf);
  if (out == NULL) {
    return pixbuf;
  }
  const guchar *src = gdk_pixbuf_get_pixels(pixbuf);
  guchar *dst = gdk_pixbuf_get_pixels(out);
  for (int y = 1; y < h - 1; y++) {
    for (int x = 1; x < w - 1; x++) {
      for (int c = 0; c < 3 && c < ch; c++) {
        const gsize i = (gsize)y * (gsize)stride + (gsize)x * (gsize)ch + c;
        const double center = src[i];
        const double lap = 4.0 * center - src[i - ch] - src[i + ch] -
                           src[i - stride] - src[i + stride];
        double v = center + amount * lap;
        if (v < 0.0) {
          v = 0.0;
        } else if (v > 255.0) {
          v = 255.0;
        }
        dst[i] = (guchar)(v + 0.5);
      }
    }
  }
  g_object_unref(pixbuf);
  return out;
}

/* Decodes a pixbuf at its native resolution and only scales it down when it
 * exceeds PLAYER_COVER_DECODE_MAX, halving first so large covers do not alias.
 * Tiny covers are upscaled once with a high-quality filter (plus a light
 * sharpen) so they do not show blocky bilinear steps in the popup. */
static GdkPixbuf *cover_pixbuf_finish(GdkPixbuf *pixbuf) {
  if (pixbuf == NULL) {
    return NULL;
  }
  int w = gdk_pixbuf_get_width(pixbuf);
  int h = gdk_pixbuf_get_height(pixbuf);
  const int max = PLAYER_COVER_DECODE_MAX;
  const int small = w < h ? w : h;
  if (small > 0 && small < 256) {
    const double ratio = 512.0 / (double)small;
    int nw = (int)((double)w * ratio + 0.5);
    int nh = (int)((double)h * ratio + 0.5);
    if (nw < 1) {
      nw = 1;
    }
    if (nh < 1) {
      nh = 1;
    }
    GdkPixbuf *up = gdk_pixbuf_scale_simple(pixbuf, nw, nh, GDK_INTERP_HYPER);
    if (up == NULL) {
      up = gdk_pixbuf_scale_simple(pixbuf, nw, nh, GDK_INTERP_BILINEAR);
    }
    g_object_unref(pixbuf);
    if (up == NULL) {
      return NULL;
    }
    pixbuf = cover_sharpen(up, 0.5);
    w = gdk_pixbuf_get_width(pixbuf);
    h = gdk_pixbuf_get_height(pixbuf);
  }
  while (w > max * 2 || h > max * 2) {
    const int nw = w > 1 ? (w + 1) / 2 : 1;
    const int nh = h > 1 ? (h + 1) / 2 : 1;
    GdkPixbuf *half = gdk_pixbuf_scale_simple(
        pixbuf, nw, nh, GDK_INTERP_BILINEAR);
    g_object_unref(pixbuf);
    if (half == NULL) {
      return NULL;
    }
    pixbuf = half;
    w = nw;
    h = nh;
  }
  if (w > max || h > max) {
    const double ratio =
        w >= h ? (double)max / (double)w : (double)max / (double)h;
    int nw = (int)((double)w * ratio + 0.5);
    int nh = (int)((double)h * ratio + 0.5);
    if (nw < 1) {
      nw = 1;
    }
    if (nh < 1) {
      nh = 1;
    }
    GdkPixbuf *scaled =
        gdk_pixbuf_scale_simple(pixbuf, nw, nh, GDK_INTERP_BILINEAR);
    g_object_unref(pixbuf);
    if (scaled == NULL) {
      return NULL;
    }
    pixbuf = scaled;
  }
  return pixbuf;
}

static GdkPixbuf *cover_pixbuf_from_memory(const guchar *bytes, gsize len) {
  if (bytes == NULL || len == 0) {
    return NULL;
  }
  GInputStream *stream =
      g_memory_input_stream_new_from_data(bytes, (gssize)len, NULL);
  GError *error = NULL;
  GdkPixbuf *pixbuf =
      gdk_pixbuf_new_from_stream(stream, NULL, &error);
  g_object_unref(stream);
  if (pixbuf == NULL) {
    g_clear_error(&error);
    return NULL;
  }
  return cover_pixbuf_finish(pixbuf);
}

static cairo_surface_t *cover_load_file(const char *path) {
  GError *error = NULL;
  GdkPixbuf *pixbuf = gdk_pixbuf_new_from_file(path, &error);
  if (pixbuf == NULL) {
    g_clear_error(&error);
    return NULL;
  }
  pixbuf = cover_pixbuf_finish(pixbuf);
  if (pixbuf == NULL) {
    return NULL;
  }
  cairo_surface_t *surface = cover_surface_from_pixbuf(pixbuf);
  g_object_unref(pixbuf);
  return surface;
}

static cairo_surface_t *cover_decode_data_uri(const char *url) {
  const char *marker = strstr(url, ";base64,");
  if (marker == NULL) {
    return NULL;
  }
  const char *payload = marker + 8;
  gsize out_len = 0;
  guchar *bytes = g_base64_decode(payload, &out_len);
  if (bytes == NULL || out_len == 0) {
    g_free(bytes);
    return NULL;
  }
  GdkPixbuf *pixbuf = cover_pixbuf_from_memory(bytes, out_len);
  g_free(bytes);
  if (pixbuf == NULL) {
    return NULL;
  }
  cairo_surface_t *surface = cover_surface_from_pixbuf(pixbuf);
  g_object_unref(pixbuf);
  return surface;
}

static void cover_finish(player_t *p, cairo_surface_t *surface) {
  p->cover_in_flight = false;
  char current[sizeof(p->cover_job_key)];
  cover_current_key(p, current, sizeof(current));
  if (current[0] != '\0' && strcmp(current, p->cover_job_key) == 0) {
    if (p->cover != NULL) {
      cairo_surface_destroy(p->cover);
    }
    p->cover = surface;
    surface = NULL;
    snprintf(p->cover_key, sizeof(p->cover_key), "%s", p->cover_job_key);
    p->dirty = true;
  }
  if (surface != NULL) {
    cairo_surface_destroy(surface);
  }
  p->cover_job_key[0] = '\0';
}

static char *cover_read_url_text(const player_t *p) {
  FILE *f = fopen(p->cover_temp, "rb");
  if (f == NULL) {
    return NULL;
  }
  if (fseek(f, 0, SEEK_END) != 0) {
    fclose(f);
    return NULL;
  }
  const long size = ftell(f);
  if (size <= 0 || (unsigned long)size > PLAYER_COVER_MAX_URI) {
    fclose(f);
    return NULL;
  }
  rewind(f);
  char *buf = malloc((size_t)size + 1);
  if (buf == NULL) {
    fclose(f);
    return NULL;
  }
  const size_t got = fread(buf, 1, (size_t)size, f);
  fclose(f);
  buf[got] = '\0';

  size_t start = 0;
  while (buf[start] == ' ' || buf[start] == '\t' || buf[start] == '\r' ||
         buf[start] == '\n') {
    start++;
  }
  size_t end = got;
  while (end > start && (buf[end - 1] == ' ' || buf[end - 1] == '\t' ||
                         buf[end - 1] == '\r' || buf[end - 1] == '\n')) {
    end--;
  }
  if (start > 0) {
    memmove(buf, buf + start, end - start);
  }
  buf[end - start] = '\0';
  if (end == start) {
    free(buf);
    return NULL;
  }
  return buf;
}

static void cover_download_done(void *user, bool ok, const char *output) {
  (void)output;
  player_t *p = user;
  if (!ok) {
    cover_finish(p, NULL);
    return;
  }
  cover_finish(p, cover_load_file(p->cover_temp));
}

static void cover_fetch_done(void *user, bool ok, const char *output) {
  (void)output;
  player_t *p = user;
  if (!ok) {
    cover_finish(p, NULL);
    return;
  }
  char current[sizeof(p->cover_job_key)];
  cover_current_key(p, current, sizeof(current));
  if (current[0] == '\0' || strcmp(current, p->cover_job_key) != 0) {
    cover_finish(p, NULL);
    return;
  }

  char *url = cover_read_url_text(p);
  if (url == NULL) {
    cover_finish(p, NULL);
    return;
  }

  if (strncmp(url, "data:", 5) == 0) {
    cairo_surface_t *surface = cover_decode_data_uri(url);
    free(url);
    cover_finish(p, surface);
    return;
  }
  if (strncmp(url, "http://", 7) == 0 || strncmp(url, "https://", 8) == 0) {
    const size_t len = strlen(url);
    if (len < sizeof(p->cover_remote_url)) {
      snprintf(p->cover_remote_url, sizeof(p->cover_remote_url), "%s", url);
      free(url);
      char *const argv[] = {"curl", "-fsSL", "--connect-timeout", "4",
                            "--max-time", "10", "-o", p->cover_temp,
                            p->cover_remote_url, NULL};
      if (jobs_start(argv, PLAYER_COVER_DL_TIMEOUT_MS, cover_download_done,
                     p)) {
        return; /* download job still in flight */
      }
    } else {
      free(url);
    }
    cover_finish(p, NULL);
    return;
  }

  cairo_surface_t *surface = NULL;
  if (strncmp(url, "file://", 7) == 0) {
    GError *error = NULL;
    char *path = g_filename_from_uri(url, NULL, &error);
    if (path != NULL) {
      surface = cover_load_file(path);
    }
    g_free(path);
    g_clear_error(&error);
  } else if (url[0] == '/') {
    surface = cover_load_file(url);
  }
  free(url);
  cover_finish(p, surface);
}

static void start_cover_fetch(player_t *p, const char *key, long long now) {
  if (!ensure_cover_temp(p)) {
    snprintf(p->cover_key, sizeof(p->cover_key), "%s", key);
    return;
  }
  snprintf(p->cover_job_key, sizeof(p->cover_job_key), "%s", key);
  static char script[] =
      "playerctl --player=\"$1\" metadata --format '{{mpris:artUrl}}' "
      "> \"$2\" 2>/dev/null";
  char *const argv[] = {"sh", "-c", script, "sh", p->player_id,
                        p->cover_temp, NULL};
  if (jobs_start(argv, PLAYER_COVER_TIMEOUT_MS, cover_fetch_done, p)) {
    p->cover_in_flight = true;
  } else {
    p->cover_job_key[0] = '\0';
    p->cover_retry_ms = now + 1000;
  }
}

static void tick_cover(player_t *p, long long now) {
  if (!p->available) {
    if (p->cover != NULL) {
      cairo_surface_destroy(p->cover);
      p->cover = NULL;
      p->dirty = true;
    }
    p->cover_key[0] = '\0';
    return;
  }

  char key[sizeof(p->cover_key)];
  cover_current_key(p, key, sizeof(key));
  if (p->cover != NULL && strcmp(p->cover_key, key) != 0) {
    cairo_surface_destroy(p->cover);
    p->cover = NULL;
    p->dirty = true;
  }
  if (!p->cover_in_flight && strcmp(p->cover_key, key) != 0 &&
      now >= p->cover_retry_ms) {
    start_cover_fetch(p, key, now);
  }
}
#else
static void tick_cover(player_t *p, long long now) {
  (void)p;
  (void)now;
}
#endif

void player_tick(player_t *p, long long now_ms) {
  if (p == NULL) {
    return;
  }

  /* Reap / restart cava. */
  if (p->cava_pid > 0) {
    int status = 0;
    const pid_t r = waitpid(p->cava_pid, &status, WNOHANG);
    if (r == p->cava_pid) {
      p->cava_pid = 0;
      if (p->cava_running) {
        cava_mark_exited(p);
      }
    }
  }
  if (!p->cava_running && p->cava_pid == 0 && now_ms >= p->cava_restart_at_ms) {
    (void)spawn_cava(p);
  }

  /* Keep the metadata fresh (once a second; shortly after a control). */
  if (!p->meta_in_flight && now_ms >= p->next_poll_ms) {
    start_meta_job(p, now_ms);
  }

  /* Fetch/decode album art for the selected track asynchronously. */
  tick_cover(p, now_ms);
}

int player_timeout_ms(const player_t *p) {
  if (p == NULL) {
    return -1;
  }
  const long long now = mono_ms();
  long long best = -1;

  if (!p->cava_running && p->cava_pid == 0) {
    long long left = p->cava_restart_at_ms - now;
    if (left < 0) {
      left = 0;
    }
    best = left;
  } else if (!p->cava_running && p->cava_pid > 0) {
    best = 200; /* reap the exited cava soon */
  }

  if (!p->meta_in_flight) {
    long long left = p->next_poll_ms - now;
    if (left < 0) {
      left = 0;
    }
    if (best < 0 || left < best) {
      best = left;
    }
  }

  if (best < 0) {
    return -1;
  }
  if (best > 1000) {
    best = 1000;
  }
  return (int)best;
}

void player_info_get(const player_t *p, player_info_t *out) {
  if (out == NULL) {
    return;
  }
  memset(out, 0, sizeof(*out));
  if (p == NULL) {
    out->length_us = -1;
    return;
  }

  out->available = p->available;
  out->status = p->status;
  snprintf(out->player_name, sizeof(out->player_name), "%s", p->player_name);
  snprintf(out->title, sizeof(out->title), "%s", p->title);
  snprintf(out->artist, sizeof(out->artist), "%s", p->artist);
  snprintf(out->album, sizeof(out->album), "%s", p->album);
  out->length_us = p->length_us;
  out->cava_running = p->cava_running;
  out->cover = p->cover;
  memcpy(out->bars, p->bars, sizeof(out->bars));

  long long pos = p->base_position_us;
  if (p->available && p->status == PLAYER_STATUS_PLAYING) {
    const long long elapsed = mono_ms() - p->base_mono_ms;
    if (elapsed > 0) {
      pos += elapsed * 1000LL;
    }
  }
  if (pos < 0) {
    pos = 0;
  }
  if (p->length_us > 0 && pos > p->length_us) {
    pos = p->length_us;
  }
  out->position_us = pos;
}

bool player_take_dirty(player_t *p) {
  if (p == NULL || !p->dirty) {
    return false;
  }
  p->dirty = false;
  return true;
}

void player_refresh(player_t *p) {
  if (p == NULL) {
    return;
  }
  p->refresh_pending = true;
  if (!p->meta_in_flight) {
    p->next_poll_ms = mono_ms();
  }
}

/* ---------------- playback controls --------------------------------------- */

static void action_done(void *user, bool ok, const char *output) {
  (void)ok;
  (void)output;
  player_t *p = user;
  p->refresh_pending = true;
  p->next_poll_ms = mono_ms() + 100;
}

static void run_action(player_t *p, const char *command, const char *arg) {
  if (p == NULL) {
    return;
  }
  char player_arg[224];
  char *argv[5];
  int n = 0;
  argv[n++] = "playerctl";
  if (p->player_id[0] != '\0') {
    snprintf(player_arg, sizeof(player_arg), "--player=%s", p->player_id);
    argv[n++] = player_arg;
  }
  argv[n++] = (char *)command;
  if (arg != NULL) {
    argv[n++] = (char *)arg;
  }
  argv[n] = NULL;
  if (jobs_start(argv, PLAYER_ACTION_TIMEOUT_MS, action_done, p)) {
    p->refresh_pending = true;
    p->next_poll_ms = mono_ms() + 150;
  }
}

void player_toggle_play(player_t *p) {
  if (p == NULL) {
    return;
  }
  if (p->available) {
    const long long now = mono_ms();
    long long pos = p->base_position_us;
    if (p->status == PLAYER_STATUS_PLAYING) {
      const long long elapsed = now - p->base_mono_ms;
      if (elapsed > 0) {
        pos += elapsed * 1000LL;
      }
    }
    if (pos < 0) {
      pos = 0;
    }
    if (p->length_us > 0 && pos > p->length_us) {
      pos = p->length_us;
    }
    p->base_position_us = pos;
    p->base_mono_ms = now;
    p->status = p->status == PLAYER_STATUS_PLAYING ? PLAYER_STATUS_PAUSED
                                                   : PLAYER_STATUS_PLAYING;
    p->dirty = true;
  }
  run_action(p, "play-pause", NULL);
}

void player_next(player_t *p) {
  run_action(p, "next", NULL);
}

void player_previous(player_t *p) {
  run_action(p, "previous", NULL);
}

static void seek_to_us(player_t *p, long long target_us) {
  if (p == NULL || !p->available || p->length_us <= 0) {
    return;
  }
  if (target_us < 0) {
    target_us = 0;
  } else if (target_us > p->length_us) {
    target_us = p->length_us;
  }
  p->base_position_us = target_us;
  p->base_mono_ms = mono_ms();
  p->dirty = true;

  char seconds[32];
  snprintf(seconds, sizeof(seconds), "%.3f",
           (double)target_us / 1000000.0);
  run_action(p, "position", seconds);
}

void player_seek_fraction(player_t *p, double fraction) {
  if (p == NULL || !p->available || p->length_us <= 0) {
    return;
  }
  if (fraction < 0.0) {
    fraction = 0.0;
  } else if (fraction > 1.0) {
    fraction = 1.0;
  }
  seek_to_us(p, (long long)(fraction * (double)p->length_us + 0.5));
}

void player_seek_relative(player_t *p, int delta_seconds) {
  if (p == NULL || !p->available || p->length_us <= 0) {
    return;
  }
  long long pos = p->base_position_us;
  if (p->status == PLAYER_STATUS_PLAYING) {
    const long long elapsed = mono_ms() - p->base_mono_ms;
    if (elapsed > 0) {
      pos += elapsed * 1000LL;
    }
  }
  seek_to_us(p, pos + (long long)delta_seconds * 1000000LL);
}

/* ---------------- lifecycle ------------------------------------------------- */

player_t *player_create(void) {
  player_t *p = calloc(1, sizeof(*p));
  if (p == NULL) {
    return NULL;
  }
  p->cava_fd = -1;
  p->length_us = -1;
  p->next_poll_ms = 0;
  p->cava_restart_at_ms = 0;
  if (!make_cava_config(p->cava_config, sizeof(p->cava_config))) {
    p->cava_config[0] = '\0';
  }
  /* Start cava right away (so the first frame arrives while the bar draws)
   * and request the first metadata poll. */
  (void)spawn_cava(p);
  return p;
}

void player_destroy(player_t *p) {
  if (p == NULL) {
    return;
  }
  if (p->cava_fd >= 0) {
    close(p->cava_fd);
  }
  if (p->cava_pid > 0) {
    kill(p->cava_pid, SIGTERM);
    int status = 0;
    for (int i = 0; i < 20; i++) {
      if (waitpid(p->cava_pid, &status, WNOHANG) == p->cava_pid) {
        p->cava_pid = 0;
        break;
      }
      struct timespec nap = {.tv_sec = 0, .tv_nsec = 5000000L};
      nanosleep(&nap, NULL);
    }
    if (p->cava_pid > 0) {
      kill(p->cava_pid, SIGKILL);
      (void)waitpid(p->cava_pid, &status, 0);
    }
  }
  if (p->cover != NULL) {
    cairo_surface_destroy(p->cover);
    p->cover = NULL;
  }
  if (p->cover_temp[0] != '\0') {
    unlink(p->cover_temp);
  }
  if (p->cava_config[0] != '\0') {
    unlink(p->cava_config);
  }
  free(p);
}
