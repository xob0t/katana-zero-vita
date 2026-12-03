/*
 * save_compat.c
 *
 * KatanaSave.zero (the story progress) is kept on the memory card in the PC (Steam) format, so the file copies
 * between the PC and the Vita in both directions. The Android game still reads and writes its own format: the loader
 * converts at the runner's fopen.
 *
 * The two formats (one value per line, CRLF):
 * - Lines 0-120 hold the same values in the same order, except line 98, the continue room: its index on the PC, its
 *   name on Android. The Android build has one extra room, room_netflixSDK, so the indices differ.
 * - PC (125 lines): 121-123 are 0, 124 is the hash.
 * - Android (126 lines): 121 is the Netflix profile (load_game rejects another profile), 122 is 0, 123 is
 *   ceil(date_current_datetime() * 10000), 124 is the hash, 125 is the hash seed.
 * Both hashes are strings drawn from an RNG seeded with a checksum of the numeric lines before the hash
 * (generate_hash, the same shape on both): a76z135y37bbb502b61y129.
 * - PC: per value v, hash_seed += v + v * ceil(hash_seed / 10); random_set_seed(hash_seed) on the runner's WELL512a
 *   (seeded through an MS LCG), irandom and choose.
 * - Android: per value v, hash_seed += (v + v * generateHashMultiplier(counter)) mod 10000 with counter 1..111;
 *   cstmSeed = hash_seed, then its own LCG (scrRngSeedmod, scrRngInt, scrRngPick).
 * Reproduced from the Steam exe and libyoyo.so, and checked against the PC save and 106 Vita saves. A save is only
 * "understood" if it has exactly this shape (reserved lines 0, finite numbers, no NUL, under 64 KiB), its hash checks
 * out and its room maps both ways; anything else, a future PC format included, is never converted.
 *
 * Runtime:
 * - The game writes KatanaSave.zero: the Android text is converted and stored in the PC format (through asyncsave).
 * - The game reads KatanaSave.zero in the PC format: it gets the Android text. The last text it wrote comes back
 *   unchanged; any other file (one copied from a PC) is converted with a hash dated by the file's modification time.
 * - The Netflix savegame slot is read from KatanaSave.zero, so a copied file wins over the slot. Without the file the
 *   slot is read as before.
 * - Once per boot, before the game first reads or writes the file (sc_check): a file in the Android format (an older
 *   loader) is stored in the PC format, the original kept as KatanaSave.zero.vita-backup (-N if a different one is
 *   there). Any other file that isn't understood (a newer PC format, an edited file, one that can't be read) is
 *   copied byte for byte to KatanaSave.zero.unrecognized-N first, never overwriting a backup; the game then loads the
 *   Vita's own slot and may replace the file with its progress. Backups are written to name.new, synced and renamed,
 *   so a backup under its final name is always complete.
 * - Protect: when such a file can't be backed up (or a PC file can't be converted for the game), the file is left as
 *   it is for the rest of the boot. The game loads the Netflix slot; its writes to the file are kept in memory only
 *   (the slot still keeps the Vita's progress), and its reads get its last write, or before that the slot's text,
 *   never the card file.
 * saveFormat=0 in yyl.cfg turns all of this off.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE // fopencookie
#endif
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "save_compat.h"

#define PC_LINES 125
#define ANDROID_LINES 126
#define LINE_ROOM 98
#define LINE_TAIL 121 // first line after the shared part
#define LINE_HASH 124
#define MAX_NUM_CHARS 24
#define MAX_SAVE_BYTES (64 * 1024)

// ---- Lines ----

typedef struct {
	char *buf;
	const char *line[ANDROID_LINES + 1];
	int n;
} sc_lines;

// Splits text at LF (a CR before it is dropped). Returns -1 for more lines than any save has.
static int sc_split(const char *text, sc_lines *l) {
	l->n = 0;
	l->buf = strdup(text);
	if (!l->buf)
		return -1;
	char *p = l->buf;
	while (*p) {
		if (l->n > ANDROID_LINES) {
			free(l->buf);
			l->buf = NULL;
			return -1;
		}
		l->line[l->n++] = p;
		char *nl = strchr(p, '\n');
		char *end = nl ? nl : p + strlen(p);
		if (end > p && end[-1] == '\r')
			end[-1] = 0;
		if (!nl)
			break;
		*nl = 0;
		p = nl + 1;
	}
	return 0;
}

// A number as GML's string() writes it: -?digits(.digits)?, short enough to stay finite
static int sc_is_num(const char *s) {
	const char *start = s;
	if (*s == '-')
		s++;
	if (*s < '0' || *s > '9')
		return 0;
	while (*s >= '0' && *s <= '9')
		s++;
	if (*s == '.') {
		s++;
		if (*s < '0' || *s > '9')
			return 0;
		while (*s >= '0' && *s <= '9')
			s++;
	}
	return !*s && s - start <= MAX_NUM_CHARS;
}

static int sc_markers(const sc_lines *l) {
	return !strcmp(l->line[99], "Please") && !strcmp(l->line[100], "Save") && !strcmp(l->line[101], "Me");
}

// Numeric everywhere except the given string lines
static int sc_numeric_except(const sc_lines *l, int upto, const int *strings, int ns) {
	for (int i = 0; i < upto; i++) {
		int str = 0;
		for (int k = 0; k < ns; k++)
			str |= strings[k] == i;
		if (!str && !sc_is_num(l->line[i]))
			return 0;
	}
	return 1;
}

static int sc_kind(const sc_lines *l) {
	if (l->n == PC_LINES && sc_markers(l)) {
		static const int strings[] = { 99, 100, 101 };
		// 121-123 are always 0 today: a file using them is a newer format, not this one
		if (sc_numeric_except(l, LINE_HASH, strings, 3) && *l->line[LINE_HASH] && !sc_is_num(l->line[LINE_HASH]) &&
			!strcmp(l->line[121], "0") && !strcmp(l->line[122], "0") && !strcmp(l->line[123], "0"))
			return SAVE_PC;
	}
	if (l->n == ANDROID_LINES && sc_markers(l)) {
		static const int strings[] = { LINE_ROOM, 99, 100, 101, LINE_TAIL };
		if (sc_numeric_except(l, LINE_HASH, strings, 5) && *l->line[LINE_ROOM] && *l->line[LINE_HASH] &&
			!sc_is_num(l->line[LINE_HASH]) && sc_is_num(l->line[125]) && !strcmp(l->line[122], "0"))
			return SAVE_ANDROID;
	}
	return SAVE_UNKNOWN;
}

int savecompat_kind(const char *text) {
	sc_lines l;
	if (!text || sc_split(text, &l) < 0)
		return SAVE_UNKNOWN;
	int kind = sc_kind(&l);
	free(l.buf);
	return kind;
}

// GML string() of a real: an integer without decimals, anything else with two
static void sc_real_str(double v, char *out, size_t size) {
	if (v == floor(v) && fabs(v) < 1e15)
		snprintf(out, size, "%.0f", v);
	else
		snprintf(out, size, "%.2f", v);
}

// ---- generate_hash, on either game's RNG ----

typedef struct sc_rng sc_rng;
struct sc_rng {
	int (*irandom)(sc_rng *r, int n); // 0..n
	int (*choose)(sc_rng *r, int count); // index 0..count-1
	uint32_t well[16];
	unsigned well_i;
	int64_t lcg;
	double lcg_first; // the Android seed starts as a real
	int lcg_real;
};

static void sc_cat(char *out, size_t size, const char *s) {
	size_t len = strlen(out);
	if (len < size)
		snprintf(out + len, size - len, "%s", s);
}

static void sc_cat_int(char *out, size_t size, int v) {
	char num[16];
	snprintf(num, sizeof(num), "%d", v);
	sc_cat(out, size, num);
}

// Evaluation order as compiled: the irandom calls of an expression come before its choose calls
static void sc_generate_hash(sc_rng *r, char *out, size_t size) {
	static const char *const abc[] = { "a", "b", "c" }, *const zyx[] = { "z", "y", "x" },
		*const tab[] = { "t", "a", "b" }, *const tail[] = { "zi4", "2b6", "l00" }, *const nby[] = { "n", "b", "y" };
	out[0] = 0;
	int n = r->irandom(r, 360);
	sc_cat(out, size, abc[r->choose(r, 3)]);
	sc_cat_int(out, size, n);
	for (int k = r->irandom(r, 3); k > 0; k--) {
		n = r->irandom(r, 360);
		sc_cat(out, size, zyx[r->choose(r, 3)]);
		sc_cat_int(out, size, n);
	}
	int n1 = r->irandom(r, 360), n2 = r->irandom(r, 5);
	sc_cat(out, size, "bb");
	sc_cat(out, size, tab[r->choose(r, 3)]);
	sc_cat_int(out, size, n1);
	sc_cat(out, size, tail[r->choose(r, 3)]);
	sc_cat_int(out, size, n2);
	for (int k = r->irandom(r, 3); k > 0; k--)
		sc_cat(out, size, nby[r->choose(r, 3)]);
	for (int k = r->irandom(r, 3); k > 0; k--)
		sc_cat_int(out, size, r->irandom(r, 360));
}

// PC runner: random_set_seed fills WELL512a through an MS LCG; irandom(n) takes 63 random bits mod n+1, choose one
// word mod count
static uint32_t well_next(sc_rng *r) {
	uint32_t *st = r->well, i = r->well_i;
	uint32_t a = st[i], c = st[(i + 13) & 15];
	uint32_t b = a ^ (a << 16) ^ c ^ (c << 15);
	c = st[(i + 9) & 15];
	c ^= c >> 11;
	a = st[i] = b ^ c;
	uint32_t d = a ^ ((a << 5) & 0xda442d24u);
	i = (i + 15) & 15;
	a = st[i];
	st[i] = a ^ b ^ d ^ (a << 2) ^ (b << 18) ^ (c << 28);
	r->well_i = i;
	return st[i];
}

static int well_irandom(sc_rng *r, int n) {
	uint64_t lo = well_next(r), hi = well_next(r) & 0x7fffffffu;
	return (int)(((hi << 32) | lo) % (uint64_t)(n + 1));
}

static int well_choose(sc_rng *r, int count) {
	return (int)(well_next(r) % (uint32_t)count);
}

static void well_seed(sc_rng *r, uint32_t seed) {
	int32_t s = (int32_t)seed;
	for (int i = 0; i < 16; i++) {
		s = (int32_t)((uint32_t)s * 0x343fdu + 0x269ec3u);
		s = (s >> 16) & 0x7fffffff;
		r->well[i] = (uint32_t)s;
	}
	r->well_i = 0;
	r->irandom = well_irandom;
	r->choose = well_choose;
}

// random_set_seed's argument conversion (YYGetInt32 on x86: cvttsd2si below 0, __dtoui3 from 0, 0 from 2^63).
// Only comparisons come before each cast, so NaN and the infinities never reach one.
static uint32_t pc_seed_of(double h) {
	if (h >= 0)
		return h < 9223372036854775808.0 ? (uint32_t)(uint64_t)(int64_t)h : 0;
	return h > -2147483649.0 ? (uint32_t)(int32_t)h : 0x80000000u;
}

// Android: scrRngSeedmod, cstmSeed = int64(cstmSeed * 214013 + 2531011) & 0x7fffffff (the first step on a real;
// savecompat_android_hash only seeds values whose first step fits an int64)
static void lcg_step(sc_rng *r) {
	int64_t v;
	if (r->lcg_real) {
		double d = r->lcg_first * 214013.0 + 2531011.0;
		v = isfinite(d) && fabs(d) < 9.2e18 ? (int64_t)d : 0;
		r->lcg_real = 0;
	} else
		v = r->lcg * 214013 + 2531011;
	r->lcg = v & 0x7fffffff;
}

static int lcg_irandom(sc_rng *r, int n) { // scrRngInt
	lcg_step(r);
	return n > 0 ? (int)(r->lcg % (n + 1)) : 0;
}

static int lcg_choose(sc_rng *r, int count) { // scrRngPick: a step, then scrRngInt(count - 1)
	lcg_step(r);
	return lcg_irandom(r, count - 1);
}

static void lcg_seed(sc_rng *r, double seed) {
	r->lcg_first = seed;
	r->lcg_real = 1;
	r->irandom = lcg_irandom;
	r->choose = lcg_choose;
}

// ---- Checksums ----

int savecompat_pc_hash(const char *const *lines, int n, char *out, size_t size) {
	double h = 0;
	out[0] = 0;
	for (int i = 0; i < n; i++) {
		if (!sc_is_num(lines[i]))
			continue; // save_variable hashes reals only
		double v = strtod(lines[i], NULL);
		double c = ceil(h / 10.0);
		double t = v * c;
		t = v + t;
		h = h + t;
		if (!isfinite(v) || !isfinite(t) || !isfinite(h))
			return -1;
	}
	sc_rng r;
	well_seed(&r, pc_seed_of(h));
	sc_generate_hash(&r, out, size);
	return 0;
}

// generateHashMultiplier: floor(c div 11 + 1 + c mod 5 + c div 3 + c mod 9)
static double hash_multiplier(int c) {
	return floor((double)(c / 11) + 1.0 + fmod(c, 5) + (double)(c / 3) + fmod(c, 9));
}

int savecompat_android_hash(const char *const *lines, int n, char *out, size_t size, double *seed) {
	double h = 0;
	int counter = 1;
	out[0] = 0;
	*seed = 0;
	for (int i = 0; i < n; i++) {
		if (!sc_is_num(lines[i]))
			continue; // increase_hash skips strings
		double v = strtod(lines[i], NULL);
		double t = v * hash_multiplier(counter);
		t = v + t;
		h = h + fmod(t, 10000.0);
		if (!isfinite(v) || !isfinite(t) || !isfinite(h))
			return -1;
		if (++counter > 111)
			counter -= 111;
	}
	if (!(fabs(h * 214013.0 + 2531011.0) < 9.2e18))
		return -1; // the LCG's first step must fit an int64
	sc_rng r;
	lcg_seed(&r, h);
	sc_generate_hash(&r, out, size);
	*seed = h;
	return 0;
}

// ---- Conversions ----

typedef struct {
	char *buf;
	size_t len, cap;
	int failed;
} sc_out;

static void sc_put(sc_out *o, const char *s, const char *eol) {
	size_t a = strlen(s), b = strlen(eol);
	if (o->failed)
		return;
	if (o->len + a + b + 1 > o->cap) {
		size_t cap = o->cap ? o->cap * 2 : 1024;
		while (cap < o->len + a + b + 1)
			cap *= 2;
		char *p = realloc(o->buf, cap);
		if (!p) {
			o->failed = 1;
			return;
		}
		o->buf = p;
		o->cap = cap;
	}
	memcpy(o->buf + o->len, s, a);
	memcpy(o->buf + o->len + a, eol, b);
	o->len += a + b;
	o->buf[o->len] = 0;
}

static char *sc_done(sc_out *o) {
	if (o->failed) {
		free(o->buf);
		return NULL;
	}
	return o->buf;
}

// The Android build has room_netflixSDK where the PC build has none
static int sc_netflix_room(const savecompat_rooms *rooms) {
	return rooms->find("room_netflixSDK");
}

char *savecompat_to_pc(const char *android, const savecompat_rooms *rooms, const char *eol) {
	sc_lines l;
	if (!android || sc_split(android, &l) < 0)
		return NULL;
	char *res = NULL;
	if (sc_kind(&l) != SAVE_ANDROID)
		goto out;
	char hash[128], seed_str[48];
	double seed;
	if (savecompat_android_hash(l.line, LINE_HASH, hash, sizeof(hash), &seed) < 0)
		goto out;
	sc_real_str(seed, seed_str, sizeof(seed_str));
	if (strcmp(hash, l.line[LINE_HASH]) || strcmp(seed_str, l.line[125]))
		goto out; // not what the game wrote
	int room = rooms->find(l.line[LINE_ROOM]), skip = sc_netflix_room(rooms);
	if (room < 0 || room == skip)
		goto out;
	if (skip >= 0 && room > skip)
		room--;
	char num[32];
	snprintf(num, sizeof(num), "%d", room);
	const char *pc[PC_LINES];
	for (int i = 0; i < LINE_TAIL; i++)
		pc[i] = i == LINE_ROOM ? num : l.line[i];
	pc[121] = pc[122] = pc[123] = "0";
	if (savecompat_pc_hash(pc, LINE_HASH, hash, sizeof(hash)) < 0)
		goto out;
	pc[LINE_HASH] = hash;
	sc_out o = { 0 };
	for (int i = 0; i < PC_LINES; i++)
		sc_put(&o, pc[i], eol);
	res = sc_done(&o);
out:
	free(l.buf);
	return res;
}

char *savecompat_to_android(const char *pc, const savecompat_rooms *rooms, const char *profile, double date_seed,
	const char *eol) {
	sc_lines l;
	if (!pc || sc_split(pc, &l) < 0)
		return NULL;
	char *res = NULL;
	if (sc_kind(&l) != SAVE_PC)
		goto out;
	char hash[128];
	if (savecompat_pc_hash(l.line, LINE_HASH, hash, sizeof(hash)) < 0 || strcmp(hash, l.line[LINE_HASH]))
		goto out; // the PC game would reject it too
	char *end;
	long room = strtol(l.line[LINE_ROOM], &end, 10);
	int skip = sc_netflix_room(rooms);
	if (*end || room < 0 || room > 100000)
		goto out;
	if (skip >= 0 && room >= skip)
		room++;
	// The runner's Room_Name gives "<undefined>" out of range: the name must lead back to the same room
	const char *name = rooms->name((int)room);
	if (!name || !*name || rooms->find(name) != (int)room)
		goto out;
	char date[48], seed_str[48];
	sc_real_str(date_seed, date, sizeof(date));
	const char *an[ANDROID_LINES];
	for (int i = 0; i < LINE_TAIL; i++)
		an[i] = i == LINE_ROOM ? name : l.line[i];
	an[121] = profile;
	an[122] = "0";
	an[123] = date;
	double seed;
	if (savecompat_android_hash(an, LINE_HASH, hash, sizeof(hash), &seed) < 0)
		goto out;
	sc_real_str(seed, seed_str, sizeof(seed_str));
	an[LINE_HASH] = hash;
	an[125] = seed_str;
	sc_out o = { 0 };
	for (int i = 0; i < ANDROID_LINES; i++)
		sc_put(&o, an[i], eol);
	res = sc_done(&o);
out:
	free(l.buf);
	return res;
}

int savecompat_understood(const char *text, size_t len, const savecompat_rooms *rooms) {
	if (!text || len >= MAX_SAVE_BYTES || memchr(text, 0, len) || strlen(text) != len)
		return SAVE_UNKNOWN;
	int kind = savecompat_kind(text);
	char *conv = kind == SAVE_PC ? savecompat_to_android(text, rooms, "vita", 0, "\n")
		: kind == SAVE_ANDROID ? savecompat_to_pc(text, rooms, "\n") : NULL;
	int ok = conv != NULL;
	free(conv);
	return ok ? kind : SAVE_UNKNOWN;
}

#ifndef SAVECOMPAT_HOST
// ---- Runner and Netflix hooks ----

#include <errno.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#ifndef SAVECOMPAT_RUNTIME_HOST
#include <vitasdk.h>

#include "asyncsave.h"
#include "main.h"
#include "so_util.h"
#endif
// The host test (tests/save_compat_runtime_test.c) defines debugPrintf, hang_io_begin/end and the asyncsave calls

#define SAVE_NAME "KatanaSave.zero"
#define NETFLIX_PROFILE "vita" // netflix.c NETFLIX_PLAYER_ID: the profile load_game expects
#define COPY_CHUNK 4096

int savecompat_cfg = 1;

static char sc_save_path[512];
static pthread_mutex_t sc_lock = PTHREAD_MUTEX_INITIALIZER;
// The last Android text the game wrote and the PC text stored for it: reading that file back gives the same text
static char *sc_last_android, *sc_last_pc;
static int sc_checked;
// The file on the card must stay as it is for the rest of the boot (it couldn't be backed up or converted)
static int sc_protect;
// Protect mode: the game's last write of the file, kept in memory and read back instead of the card file
static char *sc_protect_text;
static void sc_check(void);
// netflix.c: the savegame slot's text, NULL if there is none
extern char *netflix_savegame_slot_text(void);

static const char *(*sc_room_name)(int);
static int (*sc_room_find)(const char *);

static const char *sc_name_cb(int index) {
	return sc_room_name(index);
}

static int sc_find_cb(const char *name) {
	return sc_room_find(name);
}

static const savecompat_rooms sc_rooms = { sc_name_cb, sc_find_cb };

static int sc_active(void) {
	return savecompat_cfg && sc_save_path[0] && sc_room_name && sc_room_find;
}

static void sc_set_protect(const char *why) {
	if (!sc_protect)
		debugPrintf("[SAVEFMT] %s: %s; the file is left as it is for this boot (the game uses the Vita's own slot, "
			"writes to the file are dropped)\n", SAVE_NAME, why);
	sc_protect = 1;
}

static int sc_is_save(const char *path) {
	if (!asyncsave_is_save_file(path))
		return 0;
	const char *slash = strrchr(path, '/');
	return !strcasecmp(slash ? slash + 1 : path, SAVE_NAME);
}

enum { SC_READ_OK, SC_READ_ABSENT, SC_READ_TOO_BIG, SC_READ_FAIL };

// The whole file (NUL-terminated, *len bytes). SC_READ_TOO_BIG: 64 KiB or more, no save of either format.
// SC_READ_FAIL: it exists but can't be read.
static int sc_read_file(const char *path, char **out, size_t *len, double *mtime) {
	*out = NULL;
	*len = 0;
	struct stat st;
	FILE *f = fopen(path, "rb");
	if (!f)
		return stat(path, &st) != 0 ? SC_READ_ABSENT : SC_READ_FAIL;
	int res = SC_READ_FAIL;
	long size = -1;
	if (fseek(f, 0, SEEK_END) == 0)
		size = ftell(f);
	char *buf = NULL;
	if (size >= MAX_SAVE_BYTES)
		res = SC_READ_TOO_BIG;
	else if (size >= 0 && fseek(f, 0, SEEK_SET) == 0 && (buf = malloc(size + 1))) {
		if (fread(buf, 1, size, f) == (size_t)size && !ferror(f)) {
			buf[size] = 0;
			*out = buf;
			*len = (size_t)size;
			buf = NULL;
			res = SC_READ_OK;
		}
	}
	free(buf);
	fclose(f);
	if (res == SC_READ_OK && mtime)
		*mtime = stat(path, &st) == 0 ? (double)st.st_mtime : (double)time(NULL);
	return res;
}

// GameMaker's datetime (days since 1899-12-30) of a Unix time, as save_game stores it: ceil(datetime * 10000)
static double sc_date_seed(double unix_time) {
	return ceil((unix_time / 86400.0 + 25569.0) * 10000.0);
}

static const char *sc_eol_of(const char *text) {
	const char *nl = strchr(text, '\n');
	return nl && nl > text && nl[-1] == '\r' ? "\r\n" : "\n";
}

// The same lines with another line ending
static char *sc_reflow(const char *text, const char *eol) {
	sc_lines l;
	if (sc_split(text, &l) < 0)
		return NULL;
	sc_out o = { 0 };
	for (int i = 0; i < l.n; i++)
		sc_put(&o, l.line[i], eol);
	free(l.buf);
	return sc_done(&o);
}

// An Android text whose profile line is the one this loader reports
static int sc_own_profile(const char *android) {
	sc_lines l;
	if (sc_split(android, &l) < 0)
		return 0;
	int own = l.n == ANDROID_LINES && !strcmp(l.line[LINE_TAIL], NETFLIX_PROFILE);
	free(l.buf);
	return own;
}

enum { SC_TEXT_NONE, SC_TEXT_OK, SC_TEXT_FAIL };

// The save file as Android text in the given line ending. SC_TEXT_NONE: no file, or not a save this loader
// understands. SC_TEXT_FAIL: the file is there but its text couldn't be read or made (out of memory). *kind: the
// file's format.
static int sc_android_text(const char *eol, char **out, int *kind) {
	double mtime = 0;
	char *text;
	size_t len;
	*out = NULL;
	*kind = SAVE_UNKNOWN;
	asyncsave_wait_path(sc_save_path);
	int r = sc_read_file(sc_save_path, &text, &len, &mtime);
	if (r == SC_READ_ABSENT || r == SC_READ_TOO_BIG)
		return SC_TEXT_NONE; // nothing to convert (the boot check kept a copy of a big file)
	if (r == SC_READ_FAIL)
		return SC_TEXT_FAIL;
	*kind = savecompat_understood(text, len, &sc_rooms);
	int res = SC_TEXT_NONE;
	if (*kind == SAVE_ANDROID) {
		*out = sc_reflow(text, eol);
		res = *out ? SC_TEXT_OK : SC_TEXT_FAIL;
	} else if (*kind == SAVE_PC) {
		pthread_mutex_lock(&sc_lock);
		if (sc_last_pc && sc_last_android && !strcmp(text, sc_last_pc))
			*out = sc_reflow(sc_last_android, eol); // what the game wrote last, unchanged
		pthread_mutex_unlock(&sc_lock);
		if (!*out) {
			*out = savecompat_to_android(text, &sc_rooms, NETFLIX_PROFILE, sc_date_seed(mtime), eol);
			debugPrintf("[SAVEFMT] %s: PC format, %s\n", SAVE_NAME, *out ? "converted for the game" : "conversion failed");
		}
		res = *out ? SC_TEXT_OK : SC_TEXT_FAIL; // understood, so only memory can fail
	}
	free(text);
	return res;
}

// Stores the game's Android text in the PC format (synchronously if the writer can't take it). Takes `data`.
static int sc_store(const char *path, char *data, size_t len) {
	if (sc_protect) {
		// Kept in memory: the game reads back what it wrote, the card file stays as it is
		debugPrintf("[SAVEFMT] %s kept in memory, not written: the file on the card is kept as it is for this boot\n",
			SAVE_NAME);
		pthread_mutex_lock(&sc_lock);
		free(sc_protect_text);
		sc_protect_text = data;
		pthread_mutex_unlock(&sc_lock);
		return 0;
	}
	char *pc = savecompat_understood(data, len, &sc_rooms) == SAVE_ANDROID
		? savecompat_to_pc(data, &sc_rooms, sc_eol_of(data)) : NULL;
	if (pc) {
		pthread_mutex_lock(&sc_lock);
		free(sc_last_android);
		free(sc_last_pc);
		sc_last_android = sc_last_pc = NULL;
		// Only text the game accepts back as it is (its own profile) is given back unchanged
		if (sc_own_profile(data)) {
			sc_last_android = data;
			sc_last_pc = strdup(pc);
			if (!sc_last_pc) {
				free(sc_last_android);
				sc_last_android = NULL;
			}
		} else
			free(data);
		pthread_mutex_unlock(&sc_lock);
		data = pc;
		len = strlen(pc);
	} else
		debugPrintf("[SAVEFMT] %s written as the game wrote it (not a convertible save)\n", SAVE_NAME);
	if (asyncsave_queue(path, data, len, asyncsave_commit_file) == 0)
		return 0;
	extern void hang_io_begin(void), hang_io_end(void);
	asyncsave_wait_path(path); // an older queued or running commit of this file finishes first
	hang_io_begin();
	int res = asyncsave_commit_file(path, data, len);
	hang_io_end();
	free(data);
	return res < 0 ? -1 : 0;
}

// ---- In-memory FILEs for the runner ----

typedef struct {
	char path[512];
	char *buf;
	size_t len, cap, pos;
	int write, failed;
} sc_file;

#if defined(SAVECOMPAT_RUNTIME_HOST) && defined(__GLIBC__)
typedef __off64_t sc_off;
#elif defined(__LARGE64_FILES)
typedef _off64_t sc_off;
#else
typedef off_t sc_off;
#endif

static ssize_t sc_ck_read(void *cookie, char *buf, size_t n) {
	sc_file *f = cookie;
	if (f->pos >= f->len)
		return 0;
	size_t left = f->len - f->pos;
	if (n > left)
		n = left;
	memcpy(buf, f->buf + f->pos, n);
	f->pos += n;
	return n;
}

static ssize_t sc_ck_write(void *cookie, const char *buf, size_t n) {
	sc_file *f = cookie;
	size_t end;
	if (f->failed || __builtin_add_overflow(f->pos, n, &end) || end > MAX_SAVE_BYTES) {
		f->failed = 1;
		errno = EFBIG;
		return -1;
	}
	if (end + 1 > f->cap) {
		size_t cap = f->cap ? f->cap : 1024;
		while (cap < end + 1)
			cap *= 2;
		char *p = realloc(f->buf, cap);
		if (!p) {
			f->failed = 1;
			errno = ENOMEM;
			return -1;
		}
		f->buf = p;
		f->cap = cap;
	}
	if (f->pos > f->len)
		memset(f->buf + f->len, 0, f->pos - f->len); // a seek past the end leaves zeros, as on a file
	memcpy(f->buf + f->pos, buf, n);
	f->pos = end;
	if (end > f->len)
		f->len = end;
	f->buf[f->len] = 0;
	return n;
}

static int sc_ck_seek(void *cookie, sc_off *off, int whence) {
	sc_file *f = cookie;
	long long base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? (long long)f->pos : whence == SEEK_END ? (long long)f->len : -1;
	long long delta = (long long)*off;
	if (base < 0 || delta > MAX_SAVE_BYTES || delta < -(long long)MAX_SAVE_BYTES || base + delta < 0 ||
		base + delta > MAX_SAVE_BYTES) {
		errno = EINVAL;
		return -1;
	}
	f->pos = (size_t)(base + delta);
	*off = (sc_off)f->pos;
	return 0;
}

static int sc_ck_close(void *cookie) {
	sc_file *f = cookie;
	int res = 0;
	if (f->write) {
		if (f->failed || (!f->buf && !(f->buf = calloc(1, 1)))) {
			// Out of memory: leave the file on the card as it was rather than write part of it
			debugPrintf("[SAVEFMT] %s not written: out of memory while buffering it\n", SAVE_NAME);
			free(f->buf);
			res = -1;
		} else
			res = sc_store(f->path, f->buf, f->len);
	} else
		free(f->buf);
	free(f);
	if (res < 0)
		errno = EIO;
	return res;
}

FILE *savecompat_fopen(const char *path, const char *mode, int *handled) {
	*handled = 0;
	if (!sc_active() || !path || !mode || strchr(mode, '+') || (mode[0] != 'r' && mode[0] != 'w') || !sc_is_save(path))
		return NULL;
	sc_check();
	int write = mode[0] == 'w';
	*handled = 1;
	if (strlen(path) >= sizeof(((sc_file *)0)->path)) {
		if (!write)
			sc_set_protect("its path is too long to open it for the game");
		errno = ENAMETOOLONG;
		return NULL;
	}
	sc_file *f = calloc(1, sizeof(*f));
	if (!f) {
		if (!write)
			sc_set_protect("no memory to open it for the game");
		errno = ENOMEM;
		return NULL;
	}
	strcpy(f->path, path);
	f->write = write;
	if (!write && !sc_protect) {
		int kind, r = sc_android_text("\r\n", &f->buf, &kind);
		if (r == SC_TEXT_NONE || (r == SC_TEXT_OK && kind != SAVE_PC)) {
			// No file, not a save, or already Android text: the runner opens the file itself
			free(f->buf);
			free(f);
			*handled = 0;
			return NULL;
		}
		if (r == SC_TEXT_FAIL)
			sc_set_protect("it couldn't be read or converted for the game"); // read below like any protect read
		else
			f->len = strlen(f->buf);
	}
	if (!write && sc_protect) {
		// The card file is never shown to the game: it reads its own last write, or before that the Vita's slot (a
		// missing file would make load_game save a fresh game over the slot)
		pthread_mutex_lock(&sc_lock);
		f->buf = sc_protect_text ? strdup(sc_protect_text) : NULL;
		pthread_mutex_unlock(&sc_lock);
		if (!f->buf) {
			char *slot = netflix_savegame_slot_text();
			if (slot) {
				f->buf = sc_reflow(slot, "\r\n");
				if (!f->buf)
					f->buf = slot;
				else
					free(slot);
			}
		}
		if (!f->buf) {
			free(f);
			errno = ENOENT; // no progress anywhere on the Vita
			return NULL;
		}
		f->len = strlen(f->buf);
	}
	cookie_io_functions_t io = { write ? NULL : sc_ck_read, write ? sc_ck_write : NULL, sc_ck_seek, sc_ck_close };
	FILE *fp = fopencookie(f, write ? "w" : "r", io);
	if (!fp) {
		free(f->buf);
		free(f);
		if (!write)
			sc_set_protect("no memory to open it for the game");
		errno = ENOMEM;
	}
	return fp;
}

// ---- Backups ----

static int sc_exists(const char *path) {
	struct stat st;
	return stat(path, &st) == 0;
}

// 1 if two files hold the same bytes, 0 if not, -1 if one can't be read
static int sc_same_file(const char *a, const char *b) {
	FILE *fa = fopen(a, "rb"), *fb = fopen(b, "rb");
	int res = fa && fb ? 1 : -1;
	static char ba[COPY_CHUNK], bb[COPY_CHUNK];
	while (res == 1) {
		size_t na = fread(ba, 1, sizeof(ba), fa), nb = fread(bb, 1, sizeof(bb), fb);
		if (ferror(fa) || ferror(fb))
			res = -1;
		else if (na != nb || memcmp(ba, bb, na))
			res = 0;
		else if (!na)
			break;
	}
	if (fa)
		fclose(fa);
	if (fb)
		fclose(fb);
	return res;
}

// Copies src byte for byte to dst through dst.new (written, synced, closed, then renamed): dst is complete or absent
static int sc_copy_file(const char *src, const char *dst) {
	char stage[640];
	snprintf(stage, sizeof(stage), "%s.new", dst);
	remove(stage); // a copy a crash interrupted
	FILE *in = fopen(src, "rb");
	if (!in)
		return -1;
	FILE *out = fopen(stage, "wb");
	if (!out) {
		fclose(in);
		return -1;
	}
	static char buf[COPY_CHUNK];
	int ok = 1;
	for (;;) {
		size_t n = fread(buf, 1, sizeof(buf), in);
		if (n && fwrite(buf, 1, n, out) != n)
			ok = 0;
		if (n < sizeof(buf) || !ok)
			break;
	}
	if (ferror(in))
		ok = 0;
	fclose(in);
	ok &= fflush(out) == 0 && fsync(fileno(out)) == 0;
	ok &= fclose(out) == 0;
	if (!ok || sc_exists(dst) || rename(stage, dst) != 0) {
		remove(stage);
		return -1;
	}
	return 0;
}

// Backs the save file up as name, or name-N when name holds other bytes (numbered: always name-N, first free N).
// An identical existing backup counts. 0, or -1 if no backup could be written.
static int sc_backup(const char *name, int numbered, char *out, size_t size) {
	if (!numbered) {
		snprintf(out, size, "%s.%s", sc_save_path, name);
		if (!sc_exists(out))
			return sc_copy_file(sc_save_path, out);
		if (sc_same_file(sc_save_path, out) == 1)
			return 0;
	}
	for (int n = 1; n < 1000; n++) {
		snprintf(out, size, "%s.%s-%d", sc_save_path, name, n);
		if (sc_exists(out)) {
			if (sc_same_file(sc_save_path, out) == 1)
				return 0; // already kept
			continue;
		}
		return sc_copy_file(sc_save_path, out);
	}
	return -1;
}

// Once per boot, before the game first touches the save (the runner's rooms are loaded by then): converts an older
// loader's Android file, and backs up a file that isn't an exact save of either format before the game can replace it.
static void sc_check(void) {
	if (sc_checked)
		return;
	sc_checked = 1;
	asyncsave_wait_path(sc_save_path);
	char *text;
	size_t len;
	int r = sc_read_file(sc_save_path, &text, &len, NULL);
	if (r == SC_READ_ABSENT || (r == SC_READ_OK && len == 0)) {
		free(text);
		return; // nothing to keep
	}
	int kind = r == SC_READ_OK ? savecompat_understood(text, len, &sc_rooms) : SAVE_UNKNOWN;
	char backup[640];
	if (kind == SAVE_ANDROID) {
		if (sc_backup("vita-backup", 0, backup, sizeof(backup)) < 0)
			sc_set_protect("Android format, and no backup could be written");
		else {
			int stored = sc_store(sc_save_path, text, len); // takes text
			text = NULL;
			if (stored == 0)
				debugPrintf("[SAVEFMT] %s stored in the PC format (Android original kept as %s)\n", SAVE_NAME, backup);
			else
				debugPrintf("[SAVEFMT] %s: Android format, the PC format couldn't be written; it stays as it is (a "
					"copy is in %s)\n", SAVE_NAME, backup);
		}
	} else if (kind == SAVE_UNKNOWN) {
		if (sc_backup("unrecognized", 1, backup, sizeof(backup)) < 0)
			sc_set_protect(r == SC_READ_FAIL ? "it can't be read, and no backup could be written"
				: "not a save this loader knows, and no backup could be written");
		else
			debugPrintf("[SAVEFMT] %s: not a save this loader knows (newer PC format, edited, or unreadable), kept as "
				"%s; the game continues from the Vita's own slot\n", SAVE_NAME, backup);
	}
	free(text);
}

char *savecompat_cloud_text(void) {
	if (!sc_active())
		return NULL;
	sc_check();
	if (sc_protect)
		return NULL;
	int kind;
	char *text;
	int r = sc_android_text("\n", &text, &kind); // the game's slot text uses LF
	if (r == SC_TEXT_FAIL) {
		sc_set_protect("it couldn't be read or converted for the game");
		return NULL;
	}
	if (text)
		debugPrintf("[SAVEFMT] savegame slot read from %s (%s format)\n", SAVE_NAME, kind == SAVE_PC ? "PC" : "Android");
	return text;
}

#ifdef SAVECOMPAT_RUNTIME_HOST
void savecompat_init_rooms(const char *save_dir, const char *(*name)(int), int (*find)(const char *)) {
	snprintf(sc_save_path, sizeof(sc_save_path), "%s%s", save_dir, SAVE_NAME);
	sc_room_name = name;
	sc_room_find = find;
}
#else
void savecompat_init(const char *save_dir) {
	snprintf(sc_save_path, sizeof(sc_save_path), "%s%s", save_dir, SAVE_NAME);
	sc_room_name = (const char *(*)(int))so_symbol(&yoyoloader_mod, "_Z9Room_Namei");
	sc_room_find = (int (*)(const char *))so_symbol(&yoyoloader_mod, "_Z9Room_FindPKc");
	debugPrintf("[SAVEFMT] %s stored in the PC format: %s\n", SAVE_NAME,
		!savecompat_cfg ? "off (saveFormat=0)" : sc_room_name && sc_room_find ? "on" : "off (runner room functions not found)");
}
#endif
#endif
