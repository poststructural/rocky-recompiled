# settings.ini

`settings.ini` sits beside `Rocky.exe` (or in `%LOCALAPPDATA%\RockyRecompiled`
when that folder is not writable). It is written with the defaults and a
comment per key on first start; the launcher's **PC Options** page and the
in-game PC OPTIONS screen (F1) change it for you. Delete it to get the
defaults back.

## [display]

| Key | Values | Default |
|---|---|---|
| `mode` | `windowed`, `fullscreen` (borderless, the monitor's resolution), `exclusive` | `windowed` |
| `resolution` | window size, e.g. `1920x1080`, or `native` | `1920x1080` |
| `aspect` | `auto` (the window's shape), `4:3`, `16:9`, `16:10`, `21:9`, `32:9` | `auto` |
| `vsync` | `on`, `off`, `adaptive` | `on` |
| `show_fps` | `on` / `off` (F10 in game) | `off` |

Fights use the game's own 16:9 mode at any shape wider than 4:3 (more of
the ring at the sides); menus and movies stay 4:3 with side bars.

## [graphics]

| Key | Values | Default |
|---|---|---|
| `render_scale` | `auto` or 1-8 (times the console's 640x480) | `auto` |
| `max_render_scale` | the limit for `auto` | `6` |
| `texture_filter` | `original` (as the Xbox drew it), `smooth`, or 2/4/8/16 (anisotropic) | `smooth` |

## [game]

| Key | Values | Default |
|---|---|---|
| `skip_intro` | `on` skips the Ubi Soft and MGM logos and the intro movie | `off` |

## [launcher]

| Key | Values | Default |
|---|---|---|
| `skip_launcher` | `on` starts the game straight away | `off` |
| `update_check` | `on` looks for a new release when the launcher opens | `on` |

## Portable mode

An empty file named `portable.txt` beside `Rocky.exe` keeps everything in
`userdata\` beside it instead of `%LOCALAPPDATA%\RockyRecompiled`: saves, the
installed game files, the game's cache and `log.txt`.

## RecompLauncher

[RecompLauncher](https://recomplauncher.com) starts the game with
`RECOMPLAUNCHER=1` and `RECOMPLAUNCHER_DATA`, its `recompdata` folder. Then:

- everything is kept in that folder: `settings.ini`, saves, the installed game
  files, `mods\` and `logs\rocky.log` (`portable.txt` is ignored);
- Rocky's updater is off, because the launcher updates the game;
- Big Picture mode starts in fullscreen when `mode` is `windowed`;
- a problem ends the game with an exit code the launcher explains: 20 no game
  files, 21 no Vulkan, 22 not enough graphics memory.

## Command line

| | |
|---|---|
| `Rocky.exe --play` | no launcher |
| `Rocky.exe --launcher` | the launcher even with `skip_launcher = on` |
| `Rocky.exe --install <image>` | install the game files from a disc image, then play |
| `Rocky.exe --update` | install a newer release from GitLab, then quit |
| `Rocky.exe --prepare --game=<image or folder>` | RecompLauncher's setup step: install the game files without a window, then quit |
| `Rocky.exe <folder>` | use the game files in that folder |
