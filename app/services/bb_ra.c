/* RetroAchievements (softcore). GPL-2.0-or-later.
 *
 * Offline play: every answer the server gave is kept in RA_DIR and used again when it
 * cannot be reached. An unlock that cannot be sent is added to QUEUE_PATH, the file
 * the RA Sync app sends (nds-bootstrap's format). */
#include <3ds.h>
#include <curl/curl.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "bb_ra.h"
#include "rc_client.h"
#include "rc_consoles.h"
#include "rc_hash.h"
#include "../../deps/rcheevos/src/rc_libretro.h"
#include "../../deps/rcheevos/src/rhash/md5.h"

#define CFG_PATH "sdmc:/_nds/nds-bootstrap/ra.cfg"
#define CA_PATH  "sdmc:/3ds/ra-sync/cacert.pem"
/* A few roots only: the whole bundle takes hundreds of KB of heap to parse, at each handshake. */
#define ROOTS_PATH "sdmc:/3ds/BreadBox/ra/roots.pem"
#define LOG_PATH "sdmc:/ra_breadbox.log"
#define MAX_MAPS 16
#define RA_DIR   "sdmc:/3ds/BreadBox/ra"
#define QUEUE_PATH   "sdmc:/ra_unlocks.txt"
#define QUEUE_BYTES  3072
#define QUEUE_RECORD 48
#define SYNTHETIC_ID 101000000u   /* the server's own notices are not achievements */

typedef struct job {
 struct job *next;
 rc_client_server_callback_t callback;
 void *callback_data;
 char *url, *post, *body;
 size_t length;
 int status;
 uint32_t award;       /* the achievement an award request is for, else 0 */
 char cache[48];       /* file name in RA_DIR for the answer, else empty */
} job;

static rc_client_t *client;
static rc_libretro_memory_regions_t regions;
static struct retro_memory_descriptor maps[MAX_MAPS];
static unsigned map_count;
static void (*say_line)(const char *);

static Thread worker;
static LightLock lock;
static LightEvent wake;
static job *pending, *done;
static unsigned in_flight;       /* queued or being sent */
static volatile bool quit;
static bool blocking;            /* while loading, requests run on the caller */
static int load_result;
static volatile bool offline;
static unsigned console;         /* what the next start is for */
static char known_hash[33];      /* set by bb_ra_content / bb_ra_disc */
static bool mapped;

static void note(const char *format, ...)
{
 FILE *f = fopen(LOG_PATH, "a");
 if(!f) return;
 va_list args;
 va_start(args, format);
 vfprintf(f, format, args);
 va_end(args);
 fputc('\n', f);
 fclose(f);
}

static void say(const char *format, ...)
{
 char text[96];
 va_list args;
 va_start(args, format);
 vsnprintf(text, sizeof(text), format, args);
 va_end(args);
 note("%s", text);
 if(say_line) say_line(text);
}

/* ---- HTTPS ---- */

static size_t receive(char *data, size_t size, size_t count, void *context)
{
 job *j = context;
 size_t bytes = size * count;
 char *grown = realloc(j->body, j->length + bytes + 1);
 if(!grown) return 0;
 j->body = grown;
 memcpy(grown + j->length, data, bytes);
 j->length += bytes;
 grown[j->length] = 0;
 return bytes;
}

/* One handle for the whole game, so that the connection is opened while the game
 * loads and then reused: a handshake costs seconds of CPU and much heap.
 * One request at a time uses it (the caller while loading, then the worker). */
static CURL *easy;
static CURLM *multi;
static char detail[CURL_ERROR_SIZE];

static bool connection(void)
{
 if(easy && multi) return true;
 if(!easy) easy = curl_easy_init();
 if(!multi) multi = curl_multi_init();
 if(!easy || !multi) return false;
 struct stat info;
 curl_easy_setopt(easy, CURLOPT_USERAGENT, "BreadBox-RA/0.1 rcheevos/12.4");
 curl_easy_setopt(easy, CURLOPT_CAINFO, stat(ROOTS_PATH, &info) ? CA_PATH : ROOTS_PATH);
 curl_easy_setopt(easy, CURLOPT_SSL_VERIFYPEER, 1L);
 curl_easy_setopt(easy, CURLOPT_SSL_VERIFYHOST, 2L);
 curl_easy_setopt(easy, CURLOPT_PROTOCOLS_STR, "https");
 curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT, 20L);
 curl_easy_setopt(easy, CURLOPT_TIMEOUT, 30L);
 curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
 curl_easy_setopt(easy, CURLOPT_ERRORBUFFER, detail);
 curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, receive);
 return true;
}

static void disconnect(void)
{
 if(easy) curl_easy_cleanup(easy);
 if(multi) curl_multi_cleanup(multi);
 easy = NULL;
 multi = NULL;
}

/* Driven with curl multi and short sleeps: a thread blocked in poll() holds up
 * the whole socket service, HOME Menu included (see app/ui/covers.c). */
static void transfer(job *j)
{
 j->status = RC_API_SERVER_RESPONSE_RETRYABLE_CLIENT_ERROR;
 if(blocking && offline) return;
 if(!connection()) return;
 curl_easy_setopt(easy, CURLOPT_URL, j->url);
 if(j->post) curl_easy_setopt(easy, CURLOPT_POSTFIELDS, j->post);
 else curl_easy_setopt(easy, CURLOPT_HTTPGET, 1L);
 curl_easy_setopt(easy, CURLOPT_WRITEDATA, j);
 detail[0] = 0;
 curl_multi_add_handle(multi, easy);
 int running = 1;
 while(running && !quit) {
  if(curl_multi_perform(multi, &running) != CURLM_OK) break;
  if(running) svcSleepThread(10000000LL);
 }
 int left;
 CURLMsg *message = curl_multi_info_read(multi, &left);
 if(message && message->msg == CURLMSG_DONE) {
  long opened = 0;
  curl_easy_getinfo(easy, CURLINFO_NUM_CONNECTS, &opened);
  double seconds = 0;
  curl_easy_getinfo(easy, CURLINFO_TOTAL_TIME, &seconds);
  if(message->data.result == CURLE_OK) {
   long code = 0;
   curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &code);
   j->status = (int)code;
   if(opened) note("network: connected in %d ms", (int)(seconds * 1000));
  } else {
   extern u32 __ctru_heap_size;
   struct mallinfo heap = mallinfo();
   note("network: %s: %s (after %d ms, %lu KB of heap free)",
        curl_easy_strerror(message->data.result), detail, (int)(seconds * 1000),
        (unsigned long)((__ctru_heap_size - heap.uordblks) / 1024));
  }
 }
 curl_multi_remove_handle(multi, easy);
 curl_easy_setopt(easy, CURLOPT_POSTFIELDS, NULL);   /* the job owns that text */
}

/* ---- the card ---- */

static void queue_unlock(uint32_t id)
{
 if(!id || id >= SYNTHETIC_ID) return;
 static char file[QUEUE_BYTES];
 memset(file, 0, sizeof(file));
 FILE *f = fopen(QUEUE_PATH, "rb");
 if(f) { size_t got = fread(file, 1, sizeof(file), f); (void)got; fclose(f); }
 int slot = -1;
 for(int at = 0; at + QUEUE_RECORD <= QUEUE_BYTES; at += QUEUE_RECORD) {
  if(!file[at]) { if(slot < 0) slot = at; continue; }
  if(strtoul(file + at, NULL, 10) == id) return;   /* already waiting */
 }
 if(slot < 0) { note("queue full, unlock %lu lost", (unsigned long)id); return; }
 time_t now = time(NULL);
 struct tm when = *gmtime(&now);   /* the console clock has no zone */
 char record[QUEUE_RECORD + 16] = {0};
 snprintf(record, sizeof(record), "%lu\t%04d%02d%02d%02d%02d%02d\tBB\tBreadBox\t0\n",
          (unsigned long)id, when.tm_year + 1900, when.tm_mon + 1, when.tm_mday,
          when.tm_hour, when.tm_min, when.tm_sec);
 memcpy(file + slot, record, QUEUE_RECORD);
 f = fopen(QUEUE_PATH, "wb");
 bool ok = f && fwrite(file, 1, sizeof(file), f) == sizeof(file);
 if(f && fclose(f)) ok = false;
 note(ok ? "unlock %lu kept on the card for RA Sync" : "unlock %lu could not be written", (unsigned long)id);
}

static void md5_hex(const void *data, size_t size, char hex[33])
{
 md5_state_t state;
 md5_byte_t digest[16];
 md5_init(&state);
 md5_append(&state, data, (int)size);
 md5_finish(&state, digest);
 for(int i = 0; i < 16; i++) sprintf(hex + i * 2, "%02x", digest[i]);
}

/* Which request this is, leaving out the password and the login token. */
static void classify(job *j)
{
 const char *post = j->post;
 if(!post || strncmp(post, "r=", 2)) return;
 if(!strncmp(post, "r=ping", 6)) return;
 if(!strncmp(post, "r=awardachievement", 18)) {
  const char *id = strstr(post, "&a=");
  if(id) j->award = (uint32_t)strtoul(id + 3, NULL, 10);
  return;
 }
 md5_state_t state;
 md5_byte_t digest[16];
 md5_init(&state);
 for(const char *part = post; *part;) {
  size_t length = strcspn(part, "&");
  if(strncmp(part, "p=", 2) && strncmp(part, "t=", 2)) md5_append(&state, (const md5_byte_t *)part, (int)length + 0);
  part += length + (part[length] == '&');
 }
 md5_finish(&state, digest);
 for(int i = 0; i < 16; i++) sprintf(j->cache + i * 2, "%02x", digest[i]);
}

static void keep_answer(const job *j)
{
 char path[96];
 snprintf(path, sizeof(path), RA_DIR "/%s", j->cache);
 FILE *f = fopen(path, "wb");
 if(!f) return;
 bool ok = fwrite(j->body, 1, j->length, f) == j->length;
 if(fclose(f)) ok = false;
 if(!ok) remove(path);
}

static bool kept_answer(job *j)
{
 char path[96];
 snprintf(path, sizeof(path), RA_DIR "/%s", j->cache);
 FILE *f = fopen(path, "rb");
 if(!f) return false;
 long size = fseek(f, 0, SEEK_END) ? -1 : ftell(f);
 char *body = size > 0 ? malloc((size_t)size + 1) : NULL;
 bool ok = body && !fseek(f, 0, SEEK_SET) && fread(body, 1, (size_t)size, f) == (size_t)size;
 fclose(f);
 if(!ok) { free(body); return false; }
 body[size] = 0;
 free(j->body);
 j->body = body;
 j->length = (size_t)size;
 j->status = 200;
 return true;
}

static void answer(job *j)
{
 bool reached = j->status > 0 && j->status < 500;
 if(j->award && !reached) {
  /* Kept for RA Sync, and rcheevos told it is done so it does not retry. */
  queue_unlock(j->award);
  char body[160];
  snprintf(body, sizeof(body), "{\"Success\":true,\"AchievementID\":%lu,\"Score\":0,"
           "\"SoftcoreScore\":0,\"AchievementsRemaining\":1}", (unsigned long)j->award);
  free(j->body);
  j->body = strdup(body);
  j->length = j->body ? strlen(body) : 0;
  j->status = 200;
 } else if(j->cache[0]) {
  if(j->status == 200 && j->body && strstr(j->body, "\"Success\":true")) keep_answer(j);
  else if(!reached && kept_answer(j)) offline = true;
 }
 rc_api_server_response_t response = {
  .body = j->body ? j->body : "", .body_length = j->length, .http_status_code = j->status};
 j->callback(&response, j->callback_data);
}

static void release(job *j)
{
 free(j->url); free(j->post); free(j->body); free(j);
}

static void push(job **list, job *j)
{
 j->next = NULL;
 while(*list) list = &(*list)->next;
 *list = j;
}

static job *pop(job **list)
{
 LightLock_Lock(&lock);
 job *j = *list;
 if(j) *list = j->next;
 LightLock_Unlock(&lock);
 return j;
}

static void work(void *unused)
{
 (void)unused;
 while(!quit) {
  job *j = pop(&pending);
  if(!j) { LightEvent_Wait(&wake); continue; }
  transfer(j);
  LightLock_Lock(&lock);
  push(&done, j);
  in_flight--;
  LightLock_Unlock(&lock);
 }
}

static void call_server(const rc_api_request_t *request, rc_client_server_callback_t callback,
                        void *callback_data, rc_client_t *owner)
{
 (void)owner;
 job *j = calloc(1, sizeof(*j));
 if(j) {
  j->callback = callback;
  j->callback_data = callback_data;
  j->url = strdup(request->url);
  if(request->post_data) j->post = strdup(request->post_data);
 }
 if(!j || !j->url || (request->post_data && !j->post)) {
  rc_api_server_response_t failed = {.body = "", .http_status_code = RC_API_SERVER_RESPONSE_CLIENT_ERROR};
  callback(&failed, callback_data);
  if(j) release(j);
  return;
 }
 classify(j);
 if(blocking || !worker) {
  transfer(j);
  answer(j);
  release(j);
  return;
 }
 LightLock_Lock(&lock);
 push(&pending, j);
 in_flight++;
 LightLock_Unlock(&lock);
 LightEvent_Signal(&wake);
}

static void deliver(void)
{
 job *j;
 while((j = pop(&done))) { answer(j); release(j); }
}

/* ---- rcheevos ---- */

static void no_core_memory(uint32_t id, rc_libretro_core_memory_info_t *info);

static uint32_t read_memory(uint32_t address, uint8_t *buffer, uint32_t bytes, rc_client_t *owner)
{
 if(!mapped) {
  /* The set says which console it is for (Game Boy or Game Boy Color). */
  const rc_client_game_t *game = rc_client_get_game_info(owner);
  struct retro_memory_map map = {.descriptors = maps, .num_descriptors = map_count};
  if(!rc_libretro_memory_init(&regions, &map, no_core_memory, game ? game->console_id : console))
   note("no memory map from the core");
  mapped = true;
 }
 return rc_libretro_memory_read(&regions, address, buffer, bytes);
}

static void on_event(const rc_client_event_t *event, rc_client_t *owner)
{
 (void)owner;
 if(event->type == RC_CLIENT_EVENT_ACHIEVEMENT_TRIGGERED && event->achievement->id < SYNTHETIC_ID)
  say("Achievement: %s (%u)", event->achievement->title, (unsigned)event->achievement->points);
 else if(event->type == RC_CLIENT_EVENT_GAME_COMPLETED)
  say("All achievements earned!");
 else if(event->type == RC_CLIENT_EVENT_SERVER_ERROR)
  say("RetroAchievements: %s", event->server_error->error_message);
}

static void loaded(int result, const char *error, rc_client_t *owner, void *data)
{
 (void)owner; (void)data;
 load_result = result;
 if(result != RC_OK) note("failed: %s", error ? error : rc_error_str(result));
}

static void no_core_memory(uint32_t id, rc_libretro_core_memory_info_t *info)
{
 (void)id;
 info->data = NULL;
 info->size = 0;
}

void bb_ra_memory_map(const void *data)
{
 const struct retro_memory_map *map = data;
 map_count = 0;
 if(!map || !map->descriptors) return;
 for(unsigned i = 0; i < map->num_descriptors && map_count < MAX_MAPS; i++)
  maps[map_count++] = map->descriptors[i];
}

static bool read_config(char *user, char *password, size_t cap)
{
 FILE *f = fopen(CFG_PATH, "r");
 if(!f) return false;
 char line[256];
 user[0] = password[0] = 0;
 while(fgets(line, sizeof(line), f)) {
  line[strcspn(line, "\r\n")] = 0;
  char *value = strchr(line, '=');
  if(!value || line[0] == '#') continue;
  *value++ = 0;
  if(!strcmp(line, "username")) snprintf(user, cap, "%s", value);
  else if(!strcmp(line, "password")) snprintf(password, cap, "%s", value);
 }
 fclose(f);
 return user[0] && password[0];
}

/* ---- which game this is ---- */

static bool have_account(void)
{
 char user[64], password[128];
 bool ok = read_config(user, password, sizeof(user));
 memset(password, 0, sizeof(password));
 return ok;
}

void bb_ra_expect(unsigned id)
{
 console = id;
 known_hash[0] = 0;
}

void bb_ra_content(const void *data, size_t size)
{
 known_hash[0] = 0;
 if(!console || !data || !size || !have_account()) return;
 if(!rc_hash_generate_from_buffer(known_hash, console, data, size)) known_hash[0] = 0;
}

static bool (*disc_read)(uint32_t sector, uint8_t *out);

static void *disc_open(const char *path, uint32_t track)
{
 (void)path; (void)track;
 return &disc_read;
}

static size_t disc_sector(void *handle, uint32_t sector, void *buffer, size_t bytes)
{
 (void)handle;
 static uint8_t data[2048];
 if(bytes > sizeof(data)) bytes = sizeof(data);
 if(!disc_read(sector, data)) return 0;
 memcpy(buffer, data, bytes);
 return bytes;
}

static void disc_close(void *handle) { (void)handle; }
static uint32_t disc_first(void *handle) { (void)handle; return 0; }

void bb_ra_disc(bool (*read)(uint32_t sector, uint8_t *out))
{
 known_hash[0] = 0;
 if(!console || !have_account()) return;
 disc_read = read;
 rc_hash_iterator_t iterator;
 rc_hash_initialize_iterator(&iterator, "disc", NULL, 0);
 iterator.callbacks.cdreader.open_track_iterator = NULL;   /* the default one would win over ours */
 iterator.callbacks.cdreader.open_track = disc_open;
 iterator.callbacks.cdreader.read_sector = disc_sector;
 iterator.callbacks.cdreader.close_track = disc_close;
 iterator.callbacks.cdreader.first_track_sector = disc_first;
 if(!rc_hash_generate(known_hash, console, &iterator)) known_hash[0] = 0;
 rc_hash_destroy_iterator(&iterator);
}

/* A large cartridge takes seconds to read: its hash is kept, keyed by path, size and date. */
static bool hash_file(const char *path, char hex[33])
{
 struct stat info;
 if(stat(path, &info)) return false;
 char key[640], name[33], kept[96];
 int length = snprintf(key, sizeof(key), "%s|%lu|%lu", path, (unsigned long)info.st_size,
                       (unsigned long)info.st_mtime);
 if(length < 0 || (size_t)length >= sizeof(key)) return false;
 md5_hex(key, (size_t)length, name);
 snprintf(kept, sizeof(kept), RA_DIR "/hash-%s", name);
 FILE *f = fopen(kept, "rb");
 if(f) {
  bool ok = fread(hex, 1, 32, f) == 32;
  fclose(f);
  if(ok) { hex[32] = 0; return true; }
 }
 if(!rc_hash_generate_from_file(hex, console, path)) return false;
 f = fopen(kept, "wb");
 if(f) { fwrite(hex, 1, 32, f); fclose(f); }
 return true;
}

void bb_ra_start(const char *path, void (*line)(const char *))
{
 if(client) return;
 say_line = line;
 if(!console) return;
 remove(LOG_PATH);
 mkdir("sdmc:/3ds/BreadBox/ra", 0777);
 char user[64], password[128], hash[33];
 if(!read_config(user, password, sizeof(user))) {
  note("no account in %s", CFG_PATH);
  return;
 }
 if(known_hash[0])
  memcpy(hash, known_hash, sizeof(hash));
 else {
  if(console == BB_RA_PS1 || !hash_file(path, hash)) {
   say("Achievements: cannot identify this game");
   return;
  }
 }
 note("game hash %s", hash);
 u32 wifi = 0;
 if(R_SUCCEEDED(acInit())) { if(R_FAILED(ACU_GetWifiStatus(&wifi))) wifi = 0; acExit(); }
 offline = !wifi;

 LightLock_Init(&lock);
 LightEvent_Init(&wake, RESET_ONESHOT);
 quit = false;
 pending = done = NULL;
 in_flight = 0;
 client = rc_client_create(read_memory, call_server);
 if(!client) return;
 rc_client_set_event_handler(client, on_event);
 rc_client_set_hardcore_enabled(client, 0);
 blocking = true;
 load_result = RC_NO_RESPONSE;
 rc_client_begin_login_with_password(client, user, password, loaded, NULL);
 memset(password, 0, sizeof(password));
 if(load_result == RC_OK) {
  load_result = RC_NO_RESPONSE;
  rc_client_begin_load_game(client, hash, loaded, NULL);
 }
 blocking = false;
 if(load_result != RC_OK) {
  say(load_result == RC_NO_GAME_LOADED ? "No achievements for this game" : "Achievements unavailable");
  bb_ra_stop();
  return;
 }
 int32_t priority = 0x30;
 svcGetThreadPriority(&priority, CUR_THREAD_HANDLE);
 /* Above the game: the Old 3DS does not age priorities, so below it a game running
  * under full speed would leave the network nothing. The worker sleeps while it waits. */
 worker = threadCreate(work, NULL, 0x10000, priority > 0x19 ? priority - 1 : priority, -2, false);
 rc_client_user_game_summary_t summary;
 rc_client_get_user_game_summary(client, &summary);
 say(offline ? "Achievements (offline): %u/%u" : "Achievements: %u/%u",
     (unsigned)summary.num_unlocked_achievements,
     (unsigned)summary.num_core_achievements);
}

void bb_ra_frame(void)
{
 if(!client) return;
 deliver();
 rc_client_do_frame(client);
}

void bb_ra_reset(void)
{
 if(client) rc_client_reset(client);
}

static void disarm(void)
{
 console = 0;
 map_count = 0;
 say_line = NULL;
}

void bb_ra_stop(void)
{
 if(!client) { disarm(); return; }
 /* An unlock still on its way gets ten seconds. */
 for(int i = 0; worker && i < 1000; i++) {
  LightLock_Lock(&lock);
  unsigned left = in_flight;
  LightLock_Unlock(&lock);
  if(!left) break;
  svcSleepThread(10000000LL);
 }
 if(worker) {
  quit = true;
  LightEvent_Signal(&wake);
  threadJoin(worker, U64_MAX);
  threadFree(worker);
  worker = NULL;
 }
 deliver();
 /* Raised now: rcheevos crashes on a "game completed" still pending when it unloads. */
 rc_client_do_frame(client);
 job *j;
 while((j = pop(&pending))) { if(j->award) queue_unlock(j->award); release(j); }
 rc_client_destroy(client);
 client = NULL;
 disconnect();
 if(mapped) rc_libretro_memory_destroy(&regions);
 mapped = false;
 disarm();
}
