#ifndef DEBAR_PLAYER_H
#define DEBAR_PLAYER_H

#include <cairo.h>
#include <stdbool.h>
#include <stddef.h>

/* Music player backend for the bar pill and its popup.
 *
 * Metadata comes from MPRIS through `playerctl` (run as an async job, never
 * blocking the bar). The visualizer is a single hidden `cava` process whose
 * raw ASCII frames are read from a pipe the Wayland poll loop watches; the
 * same frame feeds both the small pill bars and the big popup bars.
 *
 * When playerctl/cava is missing or no player is running everything
 * degrades gracefully: the pill stays visible with idle bars and the popup
 * explains that no player is running. */

#define PLAYER_BARS 32

typedef enum player_status {
  PLAYER_STATUS_STOPPED = 0,
  PLAYER_STATUS_PLAYING,
  PLAYER_STATUS_PAUSED,
} player_status_t;

/* Snapshot passed to the renderer. Bars are 0..1, position is extrapolated
 * to the moment of the call (microseconds). */
typedef struct player_info {
  bool available; /* an MPRIS player answered */
  player_status_t status;
  char player_name[64];
  char title[256];
  char artist[256];
  char album[256];
  long long position_us; /* current position, >= 0 */
  long long length_us;   /* total length, < 0 when unknown */
  double bars[PLAYER_BARS];
  bool cava_running;      /* the cava process is alive (else bars are idle) */
  const cairo_surface_t *cover; /* decoded album art, or NULL; owned by player_t */
} player_info_t;

typedef struct player player_t;

/* Always returns a usable object; starts cava and the first metadata poll on
 * the first player_tick() (or immediately for cava). NULL only on OOM. */
player_t *player_create(void);
void player_destroy(player_t *player);

/* Read end of cava's stdout, or -1 when cava is not running. Poll for POLLIN;
 * call player_drain_events() when it is readable. */
int player_event_fd(const player_t *player);
void player_drain_events(player_t *player);

/* Call regularly from the main loop: restarts cava when it exited, schedules
 * the once-a-second `playerctl metadata` job, reaps exited helpers. */
void player_tick(player_t *player, long long now_ms);

/* Milliseconds until player_tick() has something to do, or -1 for "no timer
 * needed" (poll may sleep until another event). */
int player_timeout_ms(const player_t *player);

/* Copies a snapshot for drawing; position advances while playing. */
void player_info_get(const player_t *player, player_info_t *out);

/* True once after bars or metadata changed (drives a bar/popup redraw). */
bool player_take_dirty(player_t *player);

/* Asks for a fresh metadata poll as soon as possible (e.g. popup opened or
 * a control was pressed). */
void player_refresh(player_t *player);

/* Async playback controls (`playerctl`). Safe to call when no player runs;
 * they simply do nothing then. */
void player_toggle_play(player_t *player);
void player_next(player_t *player);
void player_previous(player_t *player);

/* Seek: fraction 0..1 of the track length, or a relative +/- seconds jump.
 * Both are no-ops while length is unknown. */
void player_seek_fraction(player_t *player, double fraction);
void player_seek_relative(player_t *player, int delta_seconds);

#endif
