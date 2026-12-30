#pragma once
#include <stdbool.h>

/* "Start with open_agb_firm": the console's own GBA hardware plays the game (systems/gba/gba_oaf.c).
 * Weak: builds without the GBA system have no row. */
extern const char bb_oaf_label[] __attribute__((weak));
bool bb_oaf_offered(const char *path) __attribute__((weak));
void bb_oaf_start(const char *path) __attribute__((weak));
void bb_oaf_cleanup(void) __attribute__((weak));
