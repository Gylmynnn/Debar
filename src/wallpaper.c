#define _GNU_SOURCE
#include "wallpaper.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <gio/gio.h>

#ifdef DEBAR_HAVE_GDK_PIXBUF
#include <gdk-pixbuf/gdk-pixbuf.h>
#endif

#include "jobs.h"

#define WP_PREVIEW_W 320 /* preview decode size, in px (full-HD-ish) */
#define WP_PREVIEW_H 180
#define WP_QUERY_TIMEOUT_MS 3000
#define WP_APPLY_TIMEOUT_MS 20000

/* Status line shown in the popup footer. Only touched on the main thread
 * (scan, query and apply callbacks), so it needs no locking. */
static char g_status[96];
static bool g_status_error = false;
static bool g_dirty = false;

/* Paths reported as current by `awww query`, also main-thread only. */
static char g_active_paths[8][1024];
static int g_active_count = 0;

typedef struct wallpaper {
  GMutex mutex;
  GCond cond;
  GThread *thread;
  gint stop; /* atomic: shutdown */
  gint gen;  /* atomic: bumped on every scan */
  int wake_read;
  int wake_write;
  int count;
  wallpaper_entry_t entries[WALLPAPER_MAX_ITEMS];
  bool loading;    /* guarded by mutex: a load pass is pending/running */
  int request_gen; /* generation of the pending load request */
} wallpaper_t;

static void wallpaper_notify(wallpaper_t *wp) {
  if (wp->wake_write >= 0) {
    const char byte = 1;
    const ssize_t ignored = write(wp->wake_write, &byte, 1);
    (void)ignored;
  }
}

static void wallpaper_query_current(wallpaper_t *wp);

/* ---------------- preview loading ----------------------------------------- */

/* Copies a GdkPixbuf into an ARGB32 cairo surface, premultiplying alpha. */
#ifdef DEBAR_HAVE_GDK_PIXBUF
static cairo_surface_t *pixbuf_to_surface(GdkPixbuf *pb) {
  const int w = gdk_pixbuf_get_width(pb);
  const int h = gdk_pixbuf_get_height(pb);
  if (w <= 0 || h <= 0) {
    return NULL;
  }

  cairo_surface_t *surface =
      cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
  if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
    cairo_surface_destroy(surface);
    return NULL;
  }

  const int nch = gdk_pixbuf_get_n_channels(pb);
  const bool has_alpha = gdk_pixbuf_get_has_alpha(pb);
  const int rowstride = gdk_pixbuf_get_rowstride(pb);
  const guchar *pixels = gdk_pixbuf_get_pixels(pb);
  unsigned char *data = cairo_image_surface_get_data(surface);
  const int stride = cairo_image_surface_get_stride(surface);

  for (int y = 0; y < h; y++) {
    const guchar *row = pixels + (gsize)y * rowstride;
    unsigned char *dst = data + (gsize)y * stride;
    for (int x = 0; x < w; x++) {
      const guchar *p = row + (gsize)x * nch;
      unsigned char *d = dst + (gsize)x * 4;
      if (has_alpha) {
        const guint a = p[3];
        d[0] = (unsigned char)((p[2] * a + 127) / 255); /* blue */
        d[1] = (unsigned char)((p[1] * a + 127) / 255); /* green */
        d[2] = (unsigned char)((p[0] * a + 127) / 255); /* red */
        d[3] = (unsigned char)a;
      } else {
        d[0] = p[2];
        d[1] = p[1];
        d[2] = p[0];
        d[3] = 0xff;
      }
    }
  }
  cairo_surface_mark_dirty(surface);
  return surface;
}
#endif

/* Scales an image down so it fits inside max_w x max_h, preserving the aspect
 * ratio. Returns a new surface (src is destroyed either way). Only needed
 * without gdk-pixbuf, where the PNG loader cannot scale while decoding. */
#ifndef DEBAR_HAVE_GDK_PIXBUF
static cairo_surface_t *scale_surface_fit(cairo_surface_t *src, int max_w,
                                          int max_h) {
  const int w = cairo_image_surface_get_width(src);
  const int h = cairo_image_surface_get_height(src);
  if (w <= 0 || h <= 0) {
    cairo_surface_destroy(src);
    return NULL;
  }
  if (w <= max_w && h <= max_h) {
    return src; /* already small enough */
  }

  const double s = fmin((double)max_w / (double)w, (double)max_h / (double)h);
  int tw = (int)((double)w * s + 0.5);
  int th = (int)((double)h * s + 0.5);
  if (tw < 1) {
    tw = 1;
  }
  if (th < 1) {
    th = 1;
  }

  cairo_surface_t *out =
      cairo_image_surface_create(CAIRO_FORMAT_ARGB32, tw, th);
  if (cairo_surface_status(out) != CAIRO_STATUS_SUCCESS) {
    cairo_surface_destroy(out);
    cairo_surface_destroy(src);
    return NULL;
  }

  cairo_t *cr = cairo_create(out);
  cairo_scale(cr, s, s);
  cairo_set_source_surface(cr, src, 0.0, 0.0);
  cairo_paint(cr);
  cairo_destroy(cr);
  cairo_surface_destroy(src);
  return out;
}
#endif /* !DEBAR_HAVE_GDK_PIXBUF */

/* Decodes one image into a preview thumbnail, or NULL when it cannot be
 * decoded (the cell then shows a placeholder). */
static cairo_surface_t *load_preview(const char *path) {
#ifdef DEBAR_HAVE_GDK_PIXBUF
  GError *error = NULL;
  GdkPixbuf *pb = gdk_pixbuf_new_from_file_at_scale(
      path, WP_PREVIEW_W, WP_PREVIEW_H, TRUE, &error);
  if (pb == NULL) {
    g_clear_error(&error);
    return NULL;
  }
  cairo_surface_t *surface = pixbuf_to_surface(pb);
  g_object_unref(pb);
  return surface;
#else
  cairo_surface_t *full = cairo_image_surface_create_from_png(path);
  if (cairo_surface_status(full) != CAIRO_STATUS_SUCCESS) {
    cairo_surface_destroy(full);
    return NULL;
  }
  return scale_surface_fit(full, WP_PREVIEW_W, WP_PREVIEW_H);
#endif
}

/* The loader lives for the bar's lifetime and only works while a scan is
 * pending (signaled through wp->cond). Each preview is published under the
 * mutex and announced through the wake pipe. */
static gpointer loader_thread(gpointer data) {
  wallpaper_t *wp = data;

  g_mutex_lock(&wp->mutex);
  for (;;) {
    if (g_atomic_int_get(&wp->stop)) {
      break;
    }
    if (!wp->loading) {
      g_cond_wait(&wp->cond, &wp->mutex);
      continue;
    }

    const int gen = wp->request_gen;
    const int n = wp->count < WALLPAPER_MAX_ITEMS ? wp->count
                                                  : WALLPAPER_MAX_ITEMS;
    g_mutex_unlock(&wp->mutex);

    for (int i = 0; i < n; i++) {
      if (g_atomic_int_get(&wp->stop) ||
          g_atomic_int_get(&wp->gen) != gen) {
        break; /* superseded by a newer scan, or shutting down */
      }

      char path[1024];
      g_mutex_lock(&wp->mutex);
      if (i >= wp->count) {
        g_mutex_unlock(&wp->mutex);
        break;
      }
      snprintf(path, sizeof(path), "%.*s", (int)sizeof(path) - 1,
               wp->entries[i].path);
      g_mutex_unlock(&wp->mutex);

      cairo_surface_t *preview = load_preview(path);

      g_mutex_lock(&wp->mutex);
      if (g_atomic_int_get(&wp->gen) == gen && i < wp->count) {
        wp->entries[i].attempted = true;
        if (preview != NULL && wp->entries[i].preview == NULL) {
          wp->entries[i].preview = preview;
          preview = NULL;
        }
      }
      g_mutex_unlock(&wp->mutex);
      if (preview != NULL) {
        cairo_surface_destroy(preview);
      }
      wallpaper_notify(wp);
    }

    g_mutex_lock(&wp->mutex);
    if (g_atomic_int_get(&wp->gen) == gen) {
      wp->loading = false; /* this pass is done */
    }
  }
  g_mutex_unlock(&wp->mutex);
  return NULL;
}

/* ---------------- folder scanning ------------------------------------------ */

static bool image_extension(const char *name) {
  const char *dot = strrchr(name, '.');
  if (dot == NULL || dot[1] == '\0') {
    return false;
  }
  const char *ext = dot + 1;
  static const char *const EXTS[] = {
      "png",  "jpg",  "jpeg", "webp", "gif",  "bmp",  "svg", "tga",
      "tiff", "tif",  "avif", "qoi",  "jxl",  "ppm",  "exr", "ico",
  };
  for (size_t i = 0; i < G_N_ELEMENTS(EXTS); i++) {
    if (strcasecmp(ext, EXTS[i]) == 0) {
      return true;
    }
  }
  return false;
}

static int entry_name_cmp(const void *a, const void *b) {
  const wallpaper_entry_t *ea = a;
  const wallpaper_entry_t *eb = b;
  return strcmp(ea->name, eb->name);
}

/* Expands a leading "~" to $HOME (config.lua already does this, this is just
 * a safety net for the default value). */
static void expand_path(const char *in, char *out, size_t size) {
  if (in == NULL || in[0] == '\0') {
    in = "~/Pictures/wallpapers";
  }
  if (in[0] == '~') {
    const char *home = getenv("HOME");
    if (home != NULL && home[0] != '\0') {
      if (in[1] == '/' || in[1] == '\0') {
        snprintf(out, size, "%s%s", home, in + 1);
        return;
      }
    }
  }
  snprintf(out, size, "%s", in);
}

/* Writes "dir/name" into out (name truncated to fit). */
static void join_path(char *out, size_t size, const char *dir,
                      const char *name) {
  if (size == 0) {
    return;
  }
  const size_t dlen = strlen(dir);
  size_t nlen = strlen(name);
  if (dlen + 2 >= size) {
    nlen = 0; /* the directory alone fills the buffer */
  } else if (dlen + 1 + nlen >= size) {
    nlen = size - dlen - 2;
  }
  memcpy(out, dir, dlen);
  out[dlen] = '/';
  memcpy(out + dlen + 1, name, nlen);
  out[dlen + 1 + nlen] = '\0';
}

int wallpaper_scan(wallpaper_t *wp, const char *dir) {
  if (wp == NULL) {
    return 0;
  }

  char resolved[1024];
  expand_path(dir, resolved, sizeof(resolved));

  DIR *d = opendir(resolved);
  if (d == NULL) {
    g_mutex_lock(&wp->mutex);
    for (int i = 0; i < wp->count; i++) {
      if (wp->entries[i].preview != NULL) {
        cairo_surface_destroy(wp->entries[i].preview);
        wp->entries[i].preview = NULL;
      }
    }
    wp->count = 0;
    g_mutex_unlock(&wp->mutex);

    snprintf(g_status, sizeof(g_status), "Cannot read %.80s", resolved);
    g_status_error = true;
    g_dirty = true;
    return 0;
  }

  wallpaper_entry_t scratch[WALLPAPER_MAX_ITEMS];
  int n = 0;
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    if (n >= WALLPAPER_MAX_ITEMS) {
      break;
    }
    if (de->d_name[0] == '.') {
      continue;
    }
    if (!image_extension(de->d_name)) {
      continue;
    }
    wallpaper_entry_t *e = &scratch[n];
    memset(e, 0, sizeof(*e));
    snprintf(e->name, sizeof(e->name), "%.*s", (int)sizeof(e->name) - 1,
             de->d_name);
    join_path(e->path, sizeof(e->path), resolved, de->d_name);
    n++;
  }
  closedir(d);
  qsort(scratch, (size_t)n, sizeof(scratch[0]), entry_name_cmp);

  g_mutex_lock(&wp->mutex);
  for (int i = 0; i < wp->count; i++) {
    if (wp->entries[i].preview != NULL) {
      cairo_surface_destroy(wp->entries[i].preview);
      wp->entries[i].preview = NULL;
    }
  }
  for (int i = 0; i < n; i++) {
    wp->entries[i] = scratch[i];
  }
  wp->count = n;
  g_atomic_int_inc(&wp->gen);
  wp->request_gen = g_atomic_int_get(&wp->gen);
  wp->loading = true;
  g_mutex_unlock(&wp->mutex);
  g_cond_signal(&wp->cond);

  if (n == 0) {
    snprintf(g_status, sizeof(g_status), "No images in %.64s", resolved);
    g_status_error = false;
  } else {
    g_status[0] = '\0';
    g_status_error = false;
  }
  g_dirty = true;

  wallpaper_query_current(wp);
  return n;
}

/* ---------------- current wallpaper (awww query) --------------------------- */

/* Marks the entries whose path matches one of the paths reported as current.
 * Main thread only (job callback), but still takes the mutex because the
 * loader thread walks the same entries. */
static void mark_active_paths(wallpaper_t *wp) {
  g_mutex_lock(&wp->mutex);
  for (int i = 0; i < wp->count; i++) {
    bool active = false;
    for (int a = 0; a < g_active_count; a++) {
      if (strcmp(wp->entries[i].path, g_active_paths[a]) == 0) {
        active = true;
        break;
      }
    }
    wp->entries[i].active = active;
  }
  g_mutex_unlock(&wp->mutex);
}

static void query_done(void *user, bool ok, const char *output) {
  wallpaper_t *wp = user;
  if (ok && output != NULL) {
    g_active_count = 0;
    const char *p = output;
    while ((p = strstr(p, "current path:")) != NULL) {
      const char *v = p + strlen("current path:");
      while (*v == ' ' || *v == '\t') {
        v++;
      }
      const char *end = v;
      while (*end != '\0' && *end != '\n' && *end != '\r') {
        end++;
      }
      if (end > v && g_active_count < (int)G_N_ELEMENTS(g_active_paths)) {
        size_t len = (size_t)(end - v);
        if (len >= sizeof(g_active_paths[g_active_count])) {
          len = sizeof(g_active_paths[g_active_count]) - 1;
        }
        memcpy(g_active_paths[g_active_count], v, len);
        g_active_paths[g_active_count][len] = '\0';
        g_active_count++;
      }
      p = end;
    }
    mark_active_paths(wp);
  }
  g_dirty = true;
}

static void wallpaper_query_current(wallpaper_t *wp) {
  if (wp == NULL) {
    return;
  }
  char *const awww[] = {"awww", "query", NULL};
  char *const swww[] = {"swww", "query", NULL};
  if (!jobs_start(awww, WP_QUERY_TIMEOUT_MS, query_done, wp)) {
    (void)jobs_start(swww, WP_QUERY_TIMEOUT_MS, query_done, wp);
  }
}/* ---------------- applying a wallpaper -------------------------------------- */

typedef struct wallpaper_apply_request {
  wallpaper_t *wp;
  int index;
  char name[256];
} wallpaper_apply_request_t;

/* Result of a notify-send spawn: nothing to do, the output is dropped. */
static void notify_done(void *user, bool ok, const char *output) {
  (void)user;
  (void)ok;
  (void)output;
}

/* Desktop notification once a wallpaper was applied. Runs as an async job so
 * the bar never waits on the notification daemon; if notify-send is missing
 * or the daemon is down, the notification is simply dropped. */
static void notify_applied(const char *name) {
  char *const argv[] = {"notify-send", "-a", "debar", "Wallpaper",
                        (char *)name, NULL};
  (void)jobs_start(argv, 3000, notify_done, NULL);
}

static void apply_done(void *user, bool ok, const char *output) {
  wallpaper_apply_request_t *request = user;
  (void)output;

  if (ok) {
    snprintf(g_status, sizeof(g_status), "Applied %.64s", request->name);
    g_status_error = false;
    notify_applied(request->name);

    g_mutex_lock(&request->wp->mutex);
    for (int i = 0; i < request->wp->count; i++) {
      request->wp->entries[i].active = i == request->index;
    }
    g_mutex_unlock(&request->wp->mutex);
  } else {
    snprintf(g_status, sizeof(g_status), "Could not apply %.64s",
             request->name);
    g_status_error = true;
  }
  g_dirty = true;
  g_free(request);
}

bool wallpaper_apply(wallpaper_t *wp, int index) {
  if (wp == NULL || index < 0) {
    return false;
  }

  g_mutex_lock(&wp->mutex);
  if (index >= wp->count) {
    g_mutex_unlock(&wp->mutex);
    return false;
  }
  char path[1024];
  char name[256];
  snprintf(path, sizeof(path), "%.*s", (int)sizeof(path) - 1,
           wp->entries[index].path);
  snprintf(name, sizeof(name), "%.*s", (int)sizeof(name) - 1,
           wp->entries[index].name);
  g_mutex_unlock(&wp->mutex);

  wallpaper_apply_request_t *request =
      g_new0(wallpaper_apply_request_t, 1);
  request->wp = wp;
  request->index = index;
  snprintf(request->name, sizeof(request->name), "%s", name);

  char *const awww[] = {"awww", "img", path,          "--transition-type",
                        "any",  "--transition-fps", "60", NULL};
  char *const swww[] = {"swww", "img", path,          "--transition-type",
                        "any",  "--transition-fps", "60", NULL};
  if (jobs_start(awww, WP_APPLY_TIMEOUT_MS, apply_done, request)) {
    snprintf(g_status, sizeof(g_status), "Applying %.64s...", name);
    g_status_error = false;
    g_dirty = true;
    return true;
  }

  if (jobs_start(swww, WP_APPLY_TIMEOUT_MS, apply_done, request)) {
    snprintf(g_status, sizeof(g_status), "Applying %.64s...", name);
    g_status_error = false;
    g_dirty = true;
    return true;
  }

  snprintf(g_status, sizeof(g_status), "awww/swww not found");
  g_status_error = true;
  g_dirty = true;
  g_free(request);
  return false;
}

/* ---------------- public accessors ----------------------------------------- */

int wallpaper_count(wallpaper_t *wp) {
  if (wp == NULL) {
    return 0;
  }
  g_mutex_lock(&wp->mutex);
  const int count = wp->count;
  g_mutex_unlock(&wp->mutex);
  return count;
}

int wallpaper_entries(wallpaper_t *wp, wallpaper_entry_t *out, int max) {
  if (wp == NULL || out == NULL || max <= 0) {
    return 0;
  }

  int n = 0;
  g_mutex_lock(&wp->mutex);
  const int total = wp->count < max ? wp->count : max;
  for (int i = 0; i < total; i++) {
    out[i] = wp->entries[i];
    if (out[i].preview != NULL) {
      out[i].preview = cairo_surface_reference(out[i].preview);
    }
    n++;
  }
  g_mutex_unlock(&wp->mutex);
  return n;
}

void wallpaper_entries_free(wallpaper_entry_t *out, int count) {
  if (out == NULL) {
    return;
  }
  for (int i = 0; i < count; i++) {
    if (out[i].preview != NULL) {
      cairo_surface_destroy(out[i].preview);
      out[i].preview = NULL;
    }
  }
}

int wallpaper_active(wallpaper_t *wp) {
  if (wp == NULL) {
    return -1;
  }
  int active = -1;
  g_mutex_lock(&wp->mutex);
  for (int i = 0; i < wp->count; i++) {
    if (wp->entries[i].active) {
      active = i;
      break;
    }
  }
  g_mutex_unlock(&wp->mutex);
  return active;
}

bool wallpaper_take_dirty(void) {
  const bool was = g_dirty;
  g_dirty = false;
  return was;
}

const char *wallpaper_status(void) { return g_status; }
bool wallpaper_status_error(void) { return g_status_error; }

/* ---------------- lifecycle ------------------------------------------------- */

wallpaper_t *wallpaper_create(void) {
  wallpaper_t *wp = g_new0(wallpaper_t, 1);
  g_mutex_init(&wp->mutex);
  g_cond_init(&wp->cond);
  wp->wake_read = -1;
  wp->wake_write = -1;

  int fds[2] = {-1, -1};
  if (pipe2(fds, O_CLOEXEC | O_NONBLOCK) == 0) {
    wp->wake_read = fds[0];
    wp->wake_write = fds[1];
  }

  wp->thread = g_thread_new("debar-wallpaper", loader_thread, wp);
  return wp;
}

void wallpaper_destroy(wallpaper_t *wp) {
  if (wp == NULL) {
    return;
  }

  g_atomic_int_set(&wp->stop, 1);
  g_cond_signal(&wp->cond);
  if (wp->thread != NULL) {
    g_thread_join(wp->thread);
    wp->thread = NULL;
  }

  for (int i = 0; i < wp->count; i++) {
    if (wp->entries[i].preview != NULL) {
      cairo_surface_destroy(wp->entries[i].preview);
      wp->entries[i].preview = NULL;
    }
  }
  wp->count = 0;

  if (wp->wake_read >= 0) {
    close(wp->wake_read);
  }
  if (wp->wake_write >= 0) {
    close(wp->wake_write);
  }

  g_cond_clear(&wp->cond);
  g_mutex_clear(&wp->mutex);
  g_free(wp);
}

int wallpaper_event_fd(const wallpaper_t *wp) {
  return wp != NULL ? wp->wake_read : -1;
}

void wallpaper_drain_events(wallpaper_t *wp) {
  if (wp == NULL || wp->wake_read < 0) {
    return;
  }
  char buffer[64];
  while (read(wp->wake_read, buffer, sizeof(buffer)) > 0) {
  }
}
