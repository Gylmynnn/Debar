# debar

A lightweight Wayland bar written in C with `wayland-client`, `wlr-layer-shell`,
Cairo/Pango, and GDBus. The UI is a row of floating pills: workspaces, clock,
music player, dynamic system tray, Wi-Fi/Bluetooth/power, volume/brightness,
CPU, and RAM.

### Preview
<img width="1546" height="69" alt="image" src="https://github.com/user-attachments/assets/47d5f898-a550-405c-8a0a-9a5b9b2ae72b" />

### Ram Usage
<img width="953" height="144" alt="image" src="https://github.com/user-attachments/assets/893cbce0-b07e-46a0-a037-26edc6de5161" />


## Features

- `top`/`bottom` layer surface with a transparent background and rounded pills.
- Pac-Man-style workspace indicator: Pac-Man = active workspace, filled ghost =
  occupied workspace, outline ghost = empty. At least 6 slots are always shown;
  empty slots are still clickable (the compositor creates the workspace).
- Click a workspace slot to switch to it. Hyprland and Sway are supported
  through their respective IPC sockets.
- Clock pill with a calendar popup (click the clock pill).
- Music player pill right after the clock: a green music-note badge plus a live
  cava visualizer, reading track metadata from MPRIS (`playerctl`). Click the
  pill to open a popup with circular album cover art and a progress ring,
  floating transport controls, a full-width horizontal cava strip, and seek
  controls (see below).
- **Dynamic system tray** (`StatusNotifierItem`): icons appear and disappear
  automatically as applications start and stop. Icons are drawn directly on the
  bar (without a pill), spaced 28 px apart and right-aligned; the volume pill
  and everything to its left shifts with the number of icons. Left click =
  `Activate`, middle click = `SecondaryActivate`, right click = tray action
  popup (see below).
- **Wi-Fi, Bluetooth and power menu**: three Nerd Font icons sit just before
  the volume pill: Wi-Fi (yellow), Bluetooth (blue), and a red power icon next
  to Bluetooth. Click Wi-Fi or Bluetooth to open a Windows/macOS-style manager
  popup, or click the power icon to open the power menu (see below).
- Volume + brightness pill. Scrolling over this pill changes its value;
  scrolling anywhere else on the bar **does not** switch workspaces. Click the
  volume or brightness part to open its slider popup (see below).
- Tray icons belonging to Wi-Fi and Bluetooth applets (nm-applet, blueman, and
  similar) are hidden automatically because the bar has its own popups for
  both.
- CPU and RAM pills read directly from `/proc`. Click a pill to open a detail
  popup with per-core load, temperature, and top programs (see below).
- Wallpaper icon (green image glyph, just left of the Wi-Fi icon): opens a
  grid of sharp wallpaper previews loaded from `~/Pictures/wallpapers`
  (configurable). Click a thumbnail to set it with `awww` (or `swww`) at
  60 fps; applying sends a desktop notification (see below).
- Lua configuration for bar position, padding, and margins.

## Tray action popup

Right-click anywhere on the tray strip (an icon or the empty part to its right)
to open a popup listing every application that currently has a tray icon. This
is a quick way to find and stop a background application without opening a
terminal or a separate task manager. Only real tray items are listed; ordinary
processes never appear here.

| Input | Action |
| --- | --- |
| Left click a row | Activate the application (same as a left click on its icon) and close the popup |
| Kill button | Arm the row; click **Confirm** to send `SIGTERM` |
| `Up` / `Down` | Move the selection (the list scrolls to follow) |
| `Enter` | Activate the selected application |
| `K` / `Delete` | Arm the selected row; press again to confirm the kill |
| Mouse wheel | Scroll the list |
| `Esc` / `Q` / right click | Close the popup |

Killing is deliberately two-step so a stray click cannot stop an application.
The PID is resolved again on a short-lived worker thread at kill time, so a
recycled PID from the cached list is never signalled. For safety the popup
refuses to kill PID 1, debar itself, tray hosts/panels that proxy other items
(for example `xembedsniproxy`, `indicator-application-service`, `kded5`/`kded6`,
`plasmashell`, `waybar`, `swaybar`, `sfwbar`, `yambar`, `tint2`, `xfce4-panel`,
`mate-panel`, `lxpanel`, `trayer`), and the process that owns
`org.kde.StatusNotifierWatcher` (some trays, such as Vicinae, host their own
icon there). Items owned by those processes stay listed, but their Kill button
does nothing.

## Wallpaper switcher

Click the wallpaper icon (a green image glyph just left of the Wi-Fi icon) to
open a grid of the images in `~/Pictures/wallpapers` (change it with
`wallpapers_dir` in `config.lua`). Preview thumbnails are decoded at a higher
resolution and drawn in large cells, so they look sharp. They load in the
background, a few at a time, so the bar never freezes even with a large folder.
If a preview cannot be decoded it is drawn as a dim placeholder; the entry can
still be applied. `wallpapers_scale` (0.5-2.0) scales the whole popup: its
size, the grid, and the text all grow or shrink together.

| Input | Action |
| --- | --- |
| Left click a thumbnail | Set it as the wallpaper (`awww img ... --transition-type any --transition-fps 60`) |
| `Up` / `Down` / `Left` / `Right` | Move the selection around the grid |
| `Enter` | Set the selected wallpaper |
| Mouse wheel | Scroll the grid |
| `Esc` / `Q` / right click | Close the popup |

Backed by [`awww`](https://codeberg.org/LGFae/awww) (the successor of `swww`),
with `swww` as a fallback. The image is sent to the running daemon, so
`awww-daemon` (or `swww-daemon`) must be running for the change to show.
`wallpaper_scan` lists the usual image extensions (`png`, `jpg`, `webp`,
`gif`, `bmp`, `svg`, and others). When a wallpaper is applied, a desktop
notification is shown through `notify-send` (no marker is drawn on the grid).

All popups scale this way: the calendar, Wi-Fi, Bluetooth, power menu, CPU,
RAM, volume, brightness, tray action, wallpaper, and music player popups each
have their own `<popup>_scale` option in `config.lua` (see the configuration
table below).

## Music player

The pill immediately after the clock mirrors the CPU/RAM style: a green badge
with a music-note glyph and a dark half showing 16 cava bars. Metadata comes
from `playerctl` (any MPRIS-capable player such as Spotify, Chromium, VLC,
mpv, or Rhythmbox); the visualizer is a single hidden `cava` process. When
several MPRIS players are open, the bar follows the one that is currently
playing (pausing/playing a player switches to it, otherwise the last selected
player is kept) and sends controls to that player. Click the pill to open the
player popup (`player_scale` scales it from 0.5 to 2.0).

| Input | Action |
| --- | --- |
| Left click a control | Previous / play-pause / next |
| Left click the progress bar | Seek to that position |
| `Space` | Play / pause |
| `P` / `N` | Previous / next track |
| `Left` / `Right` | Seek back / forward 5 seconds |
| `Esc` / `Q` / right click | Close the popup |
| Mouse wheel | Ignored (does not scroll the calendar) |

The popup shows a large circular album cover with a progress ring and playhead,
floating previous/play-pause/next controls over the disc, centered track title,
artist, album, player name and playback status, elapsed/total time, and a
full-width horizontal cava strip (no panel behind it) with frequency labels.
Cover art comes from `mpris:artUrl` (`data:` URLs such as embedded mpv art,
`file://` paths, and `http(s)://` URLs) and falls back to a music-note
placeholder when no cover is available or `gdk-pixbuf` is not installed. If no
player is running it shows a short hint and the controls stay dimmed. `cava`
and `playerctl` must be installed for the visualizer and metadata. Note that
`mpv` does not expose MPRIS by itself: install the `mpv-mpris` plugin for local
mpv playback to appear (see Requirements).

## Power menu

Click the red power icon (just right of the Bluetooth icon) to open the power
menu popup. It lists four actions: **Sleep** (`systemctl suspend`),
**Shutdown** (`systemctl poweroff`), **Restart** (`systemctl reboot`), and
**Hibernate** (`systemctl hibernate`). Commands run asynchronously; the popup
closes when the command is accepted, and if it fails the error is shown in the
popup footer. Hibernate requires configured swap. `power_scale` (0.5-2.0)
scales the whole popup. No Hyprland/Sway configuration is needed: the actions
talk to systemd (`systemctl`) directly.

| Input | Action |
| --- | --- |
| Left click a row | Run that action |
| `Up` / `Down` | Move the selection |
| `Enter` | Run the selected action |
| `Esc` / `Q` / right click | Close the popup |
| Mouse wheel | Ignored |

## Dependencies

### Debian / Ubuntu

```sh
sudo apt install build-essential meson ninja-build pkg-config \
  libwayland-dev libwayland-bin wayland-protocols libcairo2-dev libpango1.0-dev \
  liblua5.4-dev libglib2.0-dev libgdk-pixbuf-2.0-dev libxkbcommon-dev
```

### Arch Linux

```sh
sudo pacman -S --needed base-devel meson ninja pkgconf \
  wayland wayland-protocols cairo pango lua54 glib2 gdk-pixbuf2 libxkbcommon
```

`wayland-scanner` must be available in `PATH` (on Debian/Ubuntu it is provided
by the `libwayland-bin` package).

- A Nerd Font is required for the Wi-Fi, Bluetooth, power, and wallpaper icons.
  The bar font (`JetBrainsMono Nerd Font` by default) is tried first, then
  `Symbols Nerd Font` as a fallback.
- `xkbcommon` is required (typing the Wi-Fi password in the popup).
- `gio-2.0` (GLib) is required for the system tray.
- `gdk-pixbuf-2.0` is optional. Without it the tray can only load PNG icons;
  with it (and an SVG/librsvg loader) SVG icons from the icon theme are also
  supported.
- For volume/brightness, provide `wpctl` (WirePlumber) or `pactl`
  (PulseAudio / PipeWire-pulse), plus `brightnessctl`.
- Wi-Fi management needs `nmcli` (NetworkManager); Bluetooth management needs
  `bluetoothctl` (BlueZ).
- The power menu runs `systemctl` (`suspend`, `poweroff`, `reboot`,
  `hibernate`); hibernate needs swap configured. No compositor-specific setup
  is required.
- The system tray needs `org.kde.StatusNotifierWatcher` on the session bus
  (provided by Waybar, KDE, or another implementation).
- For the wallpaper switcher, install `awww` (Arch: `pacman -S awww`; binary
  release or build from source elsewhere) and run `awww-daemon` once. `swww`
  (its predecessor) works as a fallback.
- For the music player, install `playerctl` (Arch: `pacman -S playerctl`) and
  `cava` (Arch: `pacman -S cava`) for metadata/controls and the visualizer.
  For local `mpv` playback also install `mpv-mpris` (Arch: `pacman -S
  mpv-mpris`); without sudo the plugin can be placed at
  `~/.config/mpv/scripts/mpris.so`.

## Build

```sh
meson setup build
meson compile -C build
```

The file `protocols/wlr-layer-shell-unstable-v1.xml` keeps the v1 request order
and the `xdg_popup` argument type from the upstream protocol. Do not remove
requests that are not used yet, such as `set_margin` or `get_popup`: Wayland
opcodes are assigned by order, so removing one request shifts the following
opcodes and causes a protocol error at runtime. Because `get_popup` references
the `xdg_popup` interface, the build also takes `xdg-shell.xml` from the
`wayland-protocols` package and compiles its interface descriptors.

## Install

### Installer script (curl)

The recommended way to install a prebuilt binary:

```sh
curl -fsSL https://raw.githubusercontent.com/Gylmynnn/Debar/main/install.sh | bash
```

The installer downloads the latest GitHub release, verifies its SHA-256
checksum, and installs `debar` to `~/.local/bin` (no sudo required). Pass
options after `bash -s --`:

```sh
# System-wide install (uses sudo when needed)
curl -fsSL https://raw.githubusercontent.com/Gylmynnn/Debar/main/install.sh | bash -s -- --system

# Custom prefix and/or a specific release tag
curl -fsSL https://raw.githubusercontent.com/Gylmynnn/Debar/main/install.sh | bash -s -- \
  --prefix "$HOME/.local" --version v0.1.0
```

Run `install.sh --help` for all options. Prebuilt binaries are currently
`x86_64` only: the installer automatically picks the Arch Linux build on Arch
(or Arch-based) systems and the Debian/Ubuntu-compatible build elsewhere. On
other architectures, or on distributions with a different Lua SONAME, build
from source. The installer needs `curl`, `tar`, and `install` (coreutils), and
uses `sha256sum` for checksum verification when available.

Uninstall with:

```sh
curl -fsSL https://raw.githubusercontent.com/Gylmynnn/Debar/main/uninstall.sh | bash
```

`--system` removes a system-wide installation, and `--purge` also deletes
`~/.config/debar`:

```sh
curl -fsSL https://raw.githubusercontent.com/Gylmynnn/Debar/main/uninstall.sh | bash -s -- --purge
```

### Makefile

`Makefile` wraps the Meson commands:

```sh
make            # incremental build (runs Meson setup on first use)
make i          # remove build/ and rebuild from scratch
make install    # install to ~/.local/bin/debar
```

`PREFIX` defaults to `~/.local`, so `make install` needs no sudo and the binary
is available as `debar` as long as `~/.local/bin` is in `PATH`. For a
system-wide installation:

```sh
sudo make install PREFIX=/usr/local
```

Remove it with `make uninstall`, or `sudo make uninstall PREFIX=/usr/local` for
a system-wide install. Run `make help` for the target and variable list
(`PREFIX`, `BUILD_DIR`, `DESTDIR`).

## Run

Run it from a Wayland session that supports `wlr-layer-shell`, such as Sway or
Hyprland:

```sh
./build/debar
```

Stop it with `Ctrl+C` in the terminal where it runs, or `pkill -x debar`.

### Debug

```sh
DEBAR_DEBUG=1 ./build/debar
```

Detailed tray, IPC, and input logs go to stderr. If a popup closes by itself,
the log records why (`popup closed: ...`), for example a keyboard focus change,
a click on the bar, or the compositor closing its layer. Without this variable
debar stays quiet; only important warnings (such as no compositor IPC detected)
are printed.

`DEBAR_ICON_THEME` forces the icon theme used by the tray:

```sh
DEBAR_ICON_THEME=Gruvbox-Plus-Dark ./build/debar
```

Without it, debar reads `gtk-icon-theme-name` from
`~/.config/gtk-3.0/settings.ini` or `gtk-4.0/settings.ini`, then falls back to
`hicolor`. The theme inheritance chain (`Inherits`) is followed as well.

## Performance and memory usage

- The bar wakes once per second, and a new frame is only drawn when the data
  changes (the clock only changes once a minute; CPU/RAM/volume labels when
  their values change).
- Wayland buffers are reused (at most two idle buffers), so no new `memfd` +
  `mmap` is created for every frame.
- Volume is read every 2 seconds through `wpctl`/`pactl`, run directly (without
  a shell) with a 300 ms timeout, so a stuck audio server cannot freeze the bar.
  Scrolling on the volume pill reads the value back immediately.
- The battery (not displayed yet) is only read every 30 seconds.
- Tray icons larger than 48 px are downscaled once when loaded (a 512 px pixmap
  goes from 1 MB to 9 KB).
- The glibc heap is tuned to stay small: one arena for all threads and memory
  from icon lookups is returned to the OS (`malloc_trim`).

## Configuration (Lua)

debar reads `~/.config/debar/config.lua` (or
`$XDG_CONFIG_HOME/debar/config.lua`) at startup. If the file does not exist,
the defaults are used. An example is in `examples/config.lua`:

```sh
mkdir -p ~/.config/debar
cp examples/config.lua ~/.config/debar/config.lua
```

The file is plain Lua and must end with `return { ... }`. Every option is
optional.

| Option | Value | Default |
| --- | --- | --- |
| `position` | `"top"` or `"bottom"` | `"top"` |
| `padding` | a number (all sides) or a table `{ top, bottom, left, right }` in px | `{ top = 9, bottom = 9, left = 24, right = 24 }` |
| `margin` | same as `padding` | `{ top = 6, bottom = 6, left = 5, right = 5 }` |
| `wallpapers_dir` | wallpaper folder path (`~/...` or absolute) | `"~/Pictures/wallpapers"` |
| `calendar_scale` | scale of the calendar popup (0.5-2.0) | `1.0` |
| `wifi_scale` | scale of the Wi-Fi popup (0.5-2.0) | `1.0` |
| `bt_scale` | scale of the Bluetooth popup (0.5-2.0) | `1.0` |
| `cpu_scale` | scale of the CPU popup (0.5-2.0) | `1.0` |
| `mem_scale` | scale of the RAM popup (0.5-2.0) | `1.0` |
| `volume_scale` | scale of the volume popup (0.5-2.0) | `1.0` |
| `brightness_scale` | scale of the brightness popup (0.5-2.0) | `1.0` |
| `tasks_scale` | scale of the tray action popup (0.5-2.0) | `1.0` |
| `wallpapers_scale` | scale of the wallpaper popup (0.5-2.0) | `1.0` |
| `player_scale` | scale of the music player popup (0.5-2.0) | `1.0` |
| `power_scale` | scale of the power menu popup (0.5-2.0) | `1.0` |

Every popup has its own scale factor. It scales the entire popup: its window
size, text, controls, grid, and click areas grow or shrink together. The
value must be between `0.5` and `2.0`.

- `padding` is the space between the bar edges and the pills inside it. The bar
  height follows `pill_height + padding.top + padding.bottom`; the default
  produces 53 px.
- `margin` is the space between the bar and the screen edges. For a `top` bar,
  `margin.top` is the distance from the top edge and `margin.bottom` is the
  empty space kept between the bar and windows; for a `bottom` bar it is the
  other way around. `margin.left` and `margin.right` control the distance to the
  left/right edges, so the bar narrows accordingly.
- Typos, out-of-range values, or Lua syntax errors do not stop the bar: the
  message is written to stderr and the affected option keeps its default.
- `position = "left"` / `"right"` is not supported yet; `"top"` is used with a
  warning.
- Other visual values (radius, pill height, gap, font, colors) still live in
  `src/config.c`. Change them there and rebuild.

## Notes

- The main target is a Wayland compositor that provides `zwlr_layer_shell_v1`
  (Hyprland, Sway, and other wlroots compositors).
- Workspaces and workspace switching require Hyprland or Sway. On other
  compositors the bar still renders, but the workspace indicator is not
  populated.
- The project does not support multi-monitor selection or per-output bar
  placement yet; the bar appears on the output chosen by the compositor.
