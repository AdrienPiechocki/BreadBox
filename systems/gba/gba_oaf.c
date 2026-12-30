/* GPL-2.0-or-later. Hand a GBA game to open_agb_firm, which runs it on the console's GBA hardware.
 * It is a FIRM, so an application cannot start it. A build of it that knows about this
 * (tools/open_agb_firm/breadbox.patch, on beta_2024-12-24) takes boot.firm's place for one restart: it puts the
 * console's boot.firm back before anything else and opens the game named in bb-autoboot.txt.
 * boot.firm is what the console starts from: the saved copy is never removed unless an identical
 * boot.firm stands. */
#include "bb_oaf.h"

#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "app_log.h"
#include "bb_platform.h"
#include "cold_code.h"
#include "ui.h"

#define OAF_DIR "sdmc:/3ds/open_agb_firm"
#define OAF_FIRM OAF_DIR "/open_agb_firm-breadbox.firm"
#define OAF_GAME OAF_DIR "/bb-autoboot.txt"
#define BOOT "sdmc:/boot.firm"
#define BOOT_SAVED "sdmc:/boot.firm.bb-saved"   /* the name the FIRM restores */
#define BOOT_NEW "sdmc:/boot.firm.bb-new"
#define OAF_MAX_ROM (32u * 1024u * 1024u)
#define FIRM_MAX (4u * 1024u * 1024u)

const char bb_oaf_label[] = "Start with open_agb_firm";

BB_MENU_CODE bool bb_oaf_offered(const char *path)
{
 static int installed = -1;   /* asked at every rebuild of the list: the card is read once */
 static char asked[512];
 static bool fits;
 size_t n = path ? strlen(path) : 0;
 if (n < 4 || n >= sizeof(asked) || strcasecmp(path + n - 4, ".gba")) return false;
 if (installed < 0) installed = access(OAF_FIRM, F_OK) == 0 && access(BOOT, F_OK) == 0;
 if (!installed) return false;
 if (strcmp(asked, path)) {
  struct stat st;
  fits = stat(path, &st) == 0 && st.st_size > 0 && (uint64_t)st.st_size <= OAF_MAX_ROM;
  strcpy(asked, path);
 }
 return fits;
}

/* The whole file in memory, or NULL: absent, unreadable or not a FIRM. */
static BB_MENU_CODE unsigned char *read_firm(const char *file, size_t *size)
{
 struct stat st;
 if (stat(file, &st) || st.st_size < 0x200 || (uint64_t)st.st_size > FIRM_MAX) return NULL;
 unsigned char *data = malloc((size_t)st.st_size);
 FILE *f = data ? fopen(file, "rb") : NULL;
 bool ok = f && fread(data, 1, (size_t)st.st_size, f) == (size_t)st.st_size && !memcmp(data, "FIRM", 4);
 if (f) fclose(f);
 if (!ok) { free(data); return NULL; }
 *size = (size_t)st.st_size;
 return data;
}

static BB_MENU_CODE bool same_firm(const char *a, const char *b)
{
 size_t na = 0, nb = 0;
 unsigned char *da = read_firm(a, &na), *db = da ? read_firm(b, &nb) : NULL;
 bool same = da && db && na == nb && !memcmp(da, db, na);
 free(da);
 free(db);
 return same;
}

static BB_MENU_CODE bool write_file(const char *file, const void *data, size_t size)
{
 FILE *f = fopen(file, "wb");
 if (!f) return false;
 bool ok = fwrite(data, 1, size, f) == size;
 return !fclose(f) && ok;
}

/* Undo a swap the FIRM did not undo itself (the restart never happened). */
BB_MENU_CODE void bb_oaf_cleanup(void)
{
 if (access(BOOT_SAVED, F_OK) == 0) {
  if (access(BOOT, F_OK) != 0 || same_firm(BOOT, OAF_FIRM)) {
   remove(BOOT);
   if (rename(BOOT_SAVED, BOOT)) log_printf("oaf: boot.firm NOT restored, copy kept in boot.firm.bb-saved\n");
  } else if (same_firm(BOOT, BOOT_SAVED)) {
   remove(BOOT_SAVED);
  }
 }
 remove(BOOT_NEW);
 remove(OAF_GAME);
}

/* boot.firm becomes the FIRM, the console's one waits beside it. Each file is complete and read back
 * before the two renames that exchange them. */
static BB_MENU_CODE bool swap_in(const char *game)
{
 bb_oaf_cleanup();
 if (access(BOOT_SAVED, F_OK) == 0) return false;   /* an unexplained copy: touch nothing */
 size_t size = 0;
 unsigned char *firm = read_firm(OAF_FIRM, &size);
 bool ok = firm && write_file(BOOT_NEW, firm, size) && same_firm(BOOT_NEW, OAF_FIRM) &&
           write_file(OAF_GAME, game, strlen(game));
 free(firm);
 if (ok) ok = !rename(BOOT, BOOT_SAVED);
 if (ok) ok = !rename(BOOT_NEW, BOOT);
 if (!ok) bb_oaf_cleanup();
 return ok;
}

BB_MENU_CODE void bb_oaf_start(const char *path)
{
 if (!bb_oaf_offered(path)) return;
 if (!ui_confirm_action("Start with open_agb_firm?",
   "The console restarts into the game.\nIt has its own saves and no save states.", "A  Start", false))
  return;
 if (bb_platform_saves(BB_SAVES_MENU) != BB_SAVES_GO) return;   /* the last game's save comes first */
 bool saved = bb_platform_settings_exit();
 if (!swap_in(path)) {
  log_printf("oaf: boot.firm not exchanged\n");
  ui_confirm_ok("open_agb_firm", "The SD card could not be prepared. Nothing was changed.", false);
  return;
 }
 log_printf("oaf: restart for %s settings_saved=%d\n", path, saved);
 Result rc = APT_HardwareResetAsync();
 if (R_FAILED(rc)) {
  log_printf("oaf: restart refused %08lx\n", (unsigned long)rc);
  bb_oaf_cleanup();
  ui_confirm_ok("open_agb_firm", "The console could not restart.", false);
  return;
 }
 while (aptMainLoop()) gspWaitForVBlank();   /* the reset ends the process */
}
