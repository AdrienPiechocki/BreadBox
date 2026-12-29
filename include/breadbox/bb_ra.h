/* RetroAchievements (softcore). GPL-2.0-or-later.
 * All calls are from the main thread; only the HTTPS transfers during play run elsewhere.
 * A launch is: bb_ra_expect, optionally bb_ra_content or bb_ra_disc, bb_ra_start,
 * bb_ra_frame after each emulated frame, bb_ra_stop. */
#ifndef BB_RA_H
#define BB_RA_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* RetroAchievements console numbers. */
enum { BB_RA_GB = 4, BB_RA_GBA = 5, BB_RA_NES = 7, BB_RA_PS1 = 12 };

#ifdef BB_RA   /* the console build */
/* The system about to run. Without it bb_ra_start does nothing. */
void bb_ra_expect(unsigned console);
/* Identify the game from its bytes, for content that is not the launch file (zip). */
void bb_ra_content(const void *data, size_t size);
/* Identify a disc game. read gives the 2048 data bytes of one sector. */
void bb_ra_disc(bool (*read)(uint32_t sector, uint8_t *out));
/* Log in and load the game's set. Blocks for a few seconds. Does nothing without
 * sdmc:/_nds/nds-bootstrap/ra.cfg. Without a network the last answers kept on the
 * card are used. */
void bb_ra_start(const char *rom_path, void (*say)(const char *text));
void bb_ra_frame(void);   /* after each emulated frame */
void bb_ra_reset(void);   /* the game was reset, or a state was loaded */
void bb_ra_stop(void);    /* before the core closes; an unsent unlock goes to the card */
/* The core's retro_memory_map, copied for the game's memory reads. */
void bb_ra_memory_map(const void *map);
#else
/* Host checks build the emulators without the service. */
static inline void bb_ra_expect(unsigned console){(void)console;}
static inline void bb_ra_content(const void *data,size_t size){(void)data;(void)size;}
static inline void bb_ra_disc(bool (*read)(uint32_t sector,uint8_t *out)){(void)read;}
static inline void bb_ra_start(const char *rom_path,void (*say)(const char *text)){(void)rom_path;(void)say;}
static inline void bb_ra_frame(void){}
static inline void bb_ra_reset(void){}
static inline void bb_ra_stop(void){}
static inline void bb_ra_memory_map(const void *map){(void)map;}
#endif

#endif
