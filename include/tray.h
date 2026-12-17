#ifndef DEBAR_TRAY_H
#define DEBAR_TRAY_H

#include <cairo.h>
#include <stdbool.h>

/* Dynamic system tray (StatusNotifierItem over D-Bus).
 *
 * tray_create() starts a background GLib main loop that talks to
 * org.kde.StatusNotifierWatcher. The bar never blocks on D-Bus: icons are
 * published through a small mutex-protected snapshot, and a self-pipe wakes
 * the Wayland poll loop when the list changes. */

/* Maximum number of icons the tray can display. */
#define DEBAR_TRAY_MAX_ITEMS 12

typedef struct tray tray_t;

/* Always returns a usable object (even when D-Bus is unavailable); the tray
 * simply stays empty in that case. */
tray_t *tray_create(void);
void tray_destroy(tray_t *tray);

/* Read end of the wake pipe. Readable when the tray contents changed.
 * Returns -1 when no tray is running. */
int tray_event_fd(const tray_t *tray);
void tray_drain_events(tray_t *tray);

/* Copies up to max icon surfaces (references added) into out and returns the
 * number of items. A NULL entry means the item has no resolvable icon.
 * The caller owns the references. */
int tray_snapshot(tray_t *tray, cairo_surface_t **out, int max);

/* Left click activates the item, middle click asks for the secondary
 * action. Runs asynchronously; never blocks the bar. */
void tray_activate(tray_t *tray, int index, bool secondary);

/* How many icons the tray currently holds (used for layout hit-testing). */
int tray_count(tray_t *tray);

/* One visible tray item, as listed by the tray action popup. */
typedef struct tray_entry {
  char title[96];        /* Title, or Id when Title is empty */
  int pid;               /* process behind the item, 0 = unknown */
  cairo_surface_t *icon; /* reference owned by the caller */
} tray_entry_t;

/* Copies the visible items in display order (the same order as
 * tray_snapshot) and references their icons. Returns the number copied. */
int tray_entries(tray_t *tray, tray_entry_t *out, int max);

/* Releases the icon references taken by tray_entries(). */
void tray_entries_free(tray_entry_t *out, int count);

/* Sends SIGTERM to the process behind a visible item (index as in
 * tray_snapshot). The D-Bus lookup and the signal run on a short-lived
 * thread, so the bar never blocks. Returns false when the item is gone or
 * no connection is available. */
bool tray_entry_kill(tray_t *tray, int index);

#endif
