#ifndef DEBAR_WALLPAPER_H
#define DEBAR_WALLPAPER_H

#include <cairo.h>
#include <stdbool.h>

/* Backend of the wallpaper switcher popup.
 *
 * The popup shows a grid of thumbnails of the images in a folder (default
 * ~/Pictures/wallpapers, configurable through config.lua). The bar itself
 * never decodes images: a background loader thread walks the folder and
 * produces small previews that arrive through a wake pipe, so the Wayland
 * loop only repaints when a new thumbnail is ready.
 *
 * Applying a wallpaper runs `awww img <file> --transition-type any` (with a
 * `swww` fallback) as an async job (see jobs.h); `awww query` marks the
 * entry that is currently on screen. Everything is asynchronous: the popup
 * stays responsive while the daemon transitions. */

#define WALLPAPER_MAX_ITEMS 256 /* images beyond this are not listed */

typedef struct wallpaper wallpaper_t;

typedef struct wallpaper_entry {
  char name[256];          /* file name, no directory */
  char path[1024];         /* full path (used by awww and active matching) */
  cairo_surface_t *preview; /* thumbnail, NULL until loaded */
  bool attempted;           /* loading was tried (failed => placeholder) */
  bool active;              /* current wallpaper per `awww query` */
} wallpaper_entry_t;

/* Always returns a usable object (even when no wallpaper tool exists); the
 * popup then only shows the folder contents. */
wallpaper_t *wallpaper_create(void);
void wallpaper_destroy(wallpaper_t *wallpaper);

/* Read end of the wake pipe. Readable when a preview finished loading. */
int wallpaper_event_fd(const wallpaper_t *wallpaper);
void wallpaper_drain_events(wallpaper_t *wallpaper);

/* Replaces the list with the image files in dir (sorted by name) and starts
 * loading previews in the background. Returns the number of entries. */
int wallpaper_scan(wallpaper_t *wallpaper, const char *dir);

int wallpaper_count(wallpaper_t *wallpaper);

/* Copies entries (previews referenced, release them with
 * wallpaper_entries_free). */
int wallpaper_entries(wallpaper_t *wallpaper, wallpaper_entry_t *out,
                      int max);
void wallpaper_entries_free(wallpaper_entry_t *out, int count);

/* Index of the current wallpaper (from `awww query`), or -1. */
int wallpaper_active(wallpaper_t *wallpaper);

/* Applies entry `index` with `awww img ...` (async). Returns false when the
 * index is out of range or no job slot was free. */
bool wallpaper_apply(wallpaper_t *wallpaper, int index);

/* True once after a scan, a query, or an apply finished. */
bool wallpaper_take_dirty(void);

/* Status line for the popup footer (set by scan/query/apply). */
const char *wallpaper_status(void);
bool wallpaper_status_error(void);

#endif
