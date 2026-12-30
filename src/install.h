/**
 * Finding the game's files, and installing them from the player's disc
 * (src/install.c).
 */
#ifndef RKY_INSTALL_H
#define RKY_INSTALL_H

#include <stddef.h>
#include <stdint.h>

/* Exit codes RecompLauncher explains to the player (recomplauncher.json). */
#define RKY_EXIT_NO_GAME   20   /* the game's files are not there */
#define RKY_EXIT_NO_GPU    21   /* Vulkan, or the window for it, will not start */
#define RKY_EXIT_NO_VRAM   22   /* not enough graphics memory */

/* 1 and the folder in out: the game was found (see install.c for where). */
int rky_find_game(const char *arg, const char *save_dir, const char *exe_dir,
                  char *out, size_t n);

/* Ask for the disc and install it; 1 and the folder in out on success, 0 if
 * the player cancelled. */
int rky_first_run(const char *save_dir, char *out, size_t n);

/* The file dialog and install, without the first-run explanation (the
 * launcher's Game Files page). owner: an HWND or NULL. */
int rky_install_dialog(void *owner, const char *save_dir, char *out, size_t n);

/* Progress of an install: total 0 = unknown length (unpacking an archive). */
typedef void (*rky_progress_fn)(uint64_t done, uint64_t total, void *ud);

/* Install from src (an ISO, a .zip/.7z holding one, or an extracted
 * default.xbe) into save_dir; the game's folder goes to game_dir. */
int rky_install(const char *src, const char *save_dir, char *game_dir, size_t n,
                rky_progress_fn progress, void *ud);

/* RecompLauncher's setup step (Rocky.exe --prepare --game=<image or folder>):
 * no window, no questions, "progress 0.4 Text" lines on stdout. The game ends
 * up in <save_dir>/game; src NULL: only check what is there already. Returns
 * the exit code. */
int rky_prepare(const char *src, const char *save_dir);

/* 1: dir/default.xbe is the USA retail XBE this build was made from. */
int rky_check_xbe(const char *dir);

/* Why the last call failed, for the player. */
const char *rky_install_error(void);

#endif
