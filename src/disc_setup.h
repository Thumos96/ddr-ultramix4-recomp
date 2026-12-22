/*
 * disc_setup.h -- the first start without the game's files (disc_setup.c).
 */
#ifndef DDR_DISC_SETUP_H
#define DDR_DISC_SETUP_H

#include <stddef.h>

/* Asks where the game's files are: a disc image, checked (its default.xbe
 * has the SHA-1 `expect_sha1`, lower-case hex) and copied into `dest_dir`,
 * or a folder that already has them, checked the same way.
 *
 * 1: the files are in dest_dir now. 2: the player chose a folder, whose path
 * is in chosen_dir (for the caller to remember). 0: the player quit, or the
 * copy failed (they have been told which); always 0 off Windows. */
int disc_setup_run(const char *dest_dir, const char *expect_sha1,
                   char *chosen_dir, size_t chosen_bytes);

#endif
