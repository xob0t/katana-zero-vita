/*
 * Host test for the PC <-> Android KatanaSave.zero conversion (loader/loader/save_compat.c, the pure part; the boot
 * check, backups and runner FILEs are in tests/save_compat_runtime_test.c):
 * gcc -O1 -g -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=all -Iloader/loader \
 *   tests/save_compat_test.c -o save-compat-test -lm && ./save-compat-test
 * With file arguments it checks saves from disk instead: ./save-compat-test --rooms ROOMS.txt FILE...
 * (ROOMS.txt: the Android room names in index order, one per line).
 */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SAVECOMPAT_HOST 1
#include "save_compat.c"

#include "save_compat_fixtures.h"

#define MAX_LINES 300

// Any number of lines (KatanaSpeedrun has more than a KatanaSave)
static int split_lines(const char *text, const char **lines, char **buf) {
	int n = 0;
	*buf = strdup(text);
	for (char *p = *buf; *p && n < MAX_LINES;) {
		char *nl = strchr(p, '\n');
		lines[n++] = p;
		if (!nl)
			break;
		if (nl > p && nl[-1] == '\r')
			nl[-1] = 0;
		*nl = 0;
		p = nl + 1;
	}
	return n;
}

static char *join_lines(const char *const *lines, int n, const char *eol) {
	sc_out o = { 0 };
	for (int i = 0; i < n; i++)
		sc_put(&o, lines[i], eol);
	return sc_done(&o);
}

// The hash of every line but the last, as the PC writes its other files (KatanaAch, KatanaSpeedrun)
static void check_pc_file_hash(const char *text, const char *what) {
	const char *lines[MAX_LINES];
	char *buf, hash[128];
	int n = split_lines(text, lines, &buf);
	if (savecompat_pc_hash(lines, n - 1, hash, sizeof(hash)) < 0 || strcmp(hash, lines[n - 1])) {
		printf("FAIL %s: PC hash %s, file %s\n", what, hash, lines[n - 1]);
		exit(1);
	}
	free(buf);
}

static char *with_line(const char *text, int index, const char *value) {
	const char *lines[MAX_LINES];
	char *buf;
	int n = split_lines(text, lines, &buf);
	lines[index] = value;
	char *res = join_lines(lines, n, "\r\n");
	free(buf);
	return res;
}

// A PC save with one line changed and the hash made valid again
static char *pc_with_line(const char *text, int index, const char *value) {
	const char *lines[MAX_LINES];
	char *buf, hash[128];
	int n = split_lines(text, lines, &buf);
	assert(n == PC_LINES);
	lines[index] = value;
	assert(savecompat_pc_hash(lines, LINE_HASH, hash, sizeof(hash)) == 0);
	lines[LINE_HASH] = hash;
	char *res = join_lines(lines, n, "\r\n");
	free(buf);
	return res;
}

static int understood(const char *text) {
	return savecompat_understood(text, strlen(text), &rooms);
}

static void builtin_tests(void) {
	builtin_rooms();
	assert(savecompat_kind(PC_SAVE) == SAVE_PC);
	assert(savecompat_kind(VITA_SAVE) == SAVE_ANDROID);
	assert(savecompat_kind(PC_ACH) == SAVE_UNKNOWN);
	assert(savecompat_kind("") == SAVE_UNKNOWN);
	assert(savecompat_kind("undefined\r\n") == SAVE_UNKNOWN);

	// The games' own hashes
	check_pc_file_hash(PC_SAVE, "KatanaSave");
	check_pc_file_hash(PC_ACH, "KatanaAch");
	check_pc_file_hash(PC_SPEEDRUN, "KatanaSpeedrun (seed above 2^63)");
	const char *lines[MAX_LINES];
	char *buf, hash[128];
	double seed;
	split_lines(VITA_SAVE, lines, &buf);
	assert(savecompat_android_hash(lines, LINE_HASH, hash, sizeof(hash), &seed) == 0);
	assert(!strcmp(hash, lines[LINE_HASH]) && seed == strtod(lines[125], NULL));
	double vita_date = strtod(lines[123], NULL);
	char vita_seed_line[64];
	snprintf(vita_seed_line, sizeof(vita_seed_line), "%s", lines[125]);
	free(buf);

	// Vita -> PC -> Vita with the same date: the original, byte for byte
	char *pc = savecompat_to_pc(VITA_SAVE, &rooms, "\r\n");
	assert(pc && savecompat_kind(pc) == SAVE_PC);
	split_lines(pc, lines, &buf);
	assert(!strcmp(lines[LINE_ROOM], "23") && !strcmp(lines[121], "0") && !strcmp(lines[123], "0"));
	free(buf);
	char *back = savecompat_to_android(pc, &rooms, "vita", vita_date, "\r\n");
	assert(back && !strcmp(back, VITA_SAVE));
	free(back);
	free(pc);

	// PC -> Vita -> PC: the original, byte for byte, whatever the date
	char *an = savecompat_to_android(PC_SAVE, &rooms, "vita", 463600000, "\n");
	assert(an && savecompat_kind(an) == SAVE_ANDROID && !strchr(an, '\r'));
	split_lines(an, lines, &buf);
	assert(!strcmp(lines[LINE_ROOM], "room_haunted_0") && !strcmp(lines[121], "vita") && !strcmp(lines[123], "463600000"));
	free(buf);
	pc = savecompat_to_pc(an, &rooms, "\r\n");
	assert(pc && !strcmp(pc, PC_SAVE));
	free(pc);
	free(an);

	// Line endings: LF-only input, no final line ending; a trailing blank line is another shape
	{
		const char *pl[MAX_LINES];
		char *pbuf;
		int n = split_lines(PC_SAVE, pl, &pbuf);
		char *lf = join_lines(pl, n, "\n");
		assert(understood(lf) == SAVE_PC);
		char *lf_an = savecompat_to_android(lf, &rooms, "vita", 463600000, "\r\n");
		pc = lf_an ? savecompat_to_pc(lf_an, &rooms, "\r\n") : NULL;
		assert(pc && !strcmp(pc, PC_SAVE));
		free(pc);
		free(lf_an);
		lf[strlen(lf) - 1] = 0; // no final LF
		assert(understood(lf) == SAVE_PC);
		free(lf);
		free(pbuf);
		size_t len = strlen(PC_SAVE);
		char *blank = malloc(len + 3);
		memcpy(blank, PC_SAVE, len);
		memcpy(blank + len, "\r\n", 3);
		assert(savecompat_kind(blank) == SAVE_UNKNOWN && understood(blank) == SAVE_UNKNOWN);
		free(blank);
	}

	// Edited or broken saves are not converted
	char *bad = with_line(PC_SAVE, 3, "1");
	assert(savecompat_kind(bad) == SAVE_PC && !savecompat_to_android(bad, &rooms, "vita", 1, "\r\n"));
	free(bad);
	bad = with_line(VITA_SAVE, 3, "1");
	assert(savecompat_kind(bad) == SAVE_ANDROID && !savecompat_to_pc(bad, &rooms, "\r\n"));
	free(bad);
	bad = with_line(VITA_SAVE, LINE_ROOM, "room_nowhere");
	assert(!savecompat_to_pc(bad, &rooms, "\r\n"));
	free(bad);
	bad = with_line(PC_SAVE, 100, "Load");
	assert(savecompat_kind(bad) == SAVE_UNKNOWN);
	free(bad);
	// The hash seed line is compared as GML writes it, not as a number
	char seed_line[80];
	snprintf(seed_line, sizeof(seed_line), "%s.00", vita_seed_line);
	bad = with_line(VITA_SAVE, 125, seed_line);
	assert(savecompat_kind(bad) == SAVE_ANDROID && !savecompat_to_pc(bad, &rooms, "\r\n"));
	free(bad);

	// Reserved lines: a hash-valid PC save using 121-123, or an Android one using 122, is a newer format
	for (int line = 121; line <= 123; line++) {
		bad = pc_with_line(PC_SAVE, line, "1");
		assert(savecompat_kind(bad) == SAVE_UNKNOWN && understood(bad) == SAVE_UNKNOWN);
		free(bad);
	}
	bad = with_line(VITA_SAVE, 122, "1");
	assert(savecompat_kind(bad) == SAVE_UNKNOWN);
	free(bad);

	// Rooms: the runner's Room_Name gives "<undefined>" past its list
	room_count = 40; // the PC continue room 46 has no room here
	assert(!savecompat_to_android(PC_SAVE, &rooms, "vita", 1, "\r\n") && understood(PC_SAVE) == SAVE_UNKNOWN);
	room_count = 64;
	bad = pc_with_line(PC_SAVE, LINE_ROOM, "0"); // room_init: before room_netflixSDK, not shifted
	an = savecompat_to_android(bad, &rooms, "vita", 463600000, "\r\n");
	assert(an);
	split_lines(an, lines, &buf);
	assert(!strcmp(lines[LINE_ROOM], "room_init"));
	free(buf);
	pc = savecompat_to_pc(an, &rooms, "\r\n");
	assert(pc && !strcmp(pc, bad));
	free(pc);
	free(an);
	free(bad);
	bad = with_line(VITA_SAVE, LINE_ROOM, "room_netflixSDK"); // the room line isn't hashed: still hash-valid
	assert(understood(bad) == SAVE_UNKNOWN && !savecompat_to_pc(bad, &rooms, "\r\n"));
	free(bad);

	// Numbers: too long to be one GML writes, or a checksum that leaves the doubles
	bad = with_line(PC_SAVE, 3, "1234567890123456789012345");
	assert(savecompat_kind(bad) == SAVE_UNKNOWN);
	free(bad);
	{
		const char *pl[MAX_LINES];
		char *pbuf;
		int n = split_lines(PC_SAVE, pl, &pbuf);
		for (int i = 0; i < 60; i++)
			pl[i] = "999999999999999999999999";
		assert(savecompat_pc_hash(pl, LINE_HASH, hash, sizeof(hash)) < 0);
		pl[LINE_HASH] = "a1bbt1zi41";
		char *huge = join_lines(pl, n, "\r\n");
		assert(savecompat_kind(huge) == SAVE_PC && understood(huge) == SAVE_UNKNOWN);
		assert(!savecompat_to_android(huge, &rooms, "vita", 1, "\r\n"));
		free(huge);
		free(pbuf);
		// The same values on Android stay finite (mod 10000)
		n = split_lines(VITA_SAVE, pl, &pbuf);
		for (int i = 0; i < 60; i++)
			pl[i] = "999999999999999999999999";
		assert(savecompat_android_hash(pl, LINE_HASH, hash, sizeof(hash), &seed) == 0 && isfinite(seed));
		free(pbuf);
	}
	// The LCG never converts a non-finite first value
	sc_rng r;
	lcg_seed(&r, INFINITY);
	assert(r.irandom(&r, 360) >= 0);
	lcg_seed(&r, NAN);
	assert(r.irandom(&r, 360) >= 0);
	// random_set_seed's conversion
	assert(pc_seed_of(405133.0) == 405133u);
	assert(pc_seed_of(4294967301.0) == 5u);
	assert(pc_seed_of(1e19) == 0u);
	assert(pc_seed_of(INFINITY) == 0u);
	assert(pc_seed_of(-1.5) == 0xffffffffu);
	assert(pc_seed_of(-2147483648.0) == 0x80000000u);
	assert(pc_seed_of(-3e9) == 0x80000000u);
	assert(pc_seed_of(-INFINITY) == 0x80000000u);
	assert(pc_seed_of(NAN) == 0x80000000u);

	// What the boot check keeps (savecompat_understood) and what it backs up before the game can replace it
	assert(understood(PC_SAVE) == SAVE_PC);
	assert(understood(VITA_SAVE) == SAVE_ANDROID);
	bad = with_line(PC_SAVE, 3, "1"); // edited: the PC hash no longer matches
	assert(understood(bad) == SAVE_UNKNOWN);
	free(bad);
	bad = with_line(VITA_SAVE, 3, "1");
	assert(understood(bad) == SAVE_UNKNOWN);
	free(bad);
	{
		// A future PC format: today's lines plus 15 more values before a valid hash
		const char *lines[MAX_LINES], *fut[MAX_LINES];
		char *pbuf, hash[128];
		int n = split_lines(PC_SAVE, lines, &pbuf), m = 0;
		for (int i = 0; i < n - 1; i++)
			fut[m++] = lines[i];
		for (int i = 0; i < 15; i++)
			fut[m++] = i % 3 ? "0" : "1";
		assert(savecompat_pc_hash(fut, m, hash, sizeof(hash)) == 0);
		fut[m++] = hash;
		assert(m == 140);
		char *future = join_lines(fut, m, "\r\n");
		assert(savecompat_kind(future) == SAVE_UNKNOWN && understood(future) == SAVE_UNKNOWN);
		assert(!savecompat_to_android(future, &rooms, "vita", 1, "\r\n"));
		free(future);
		free(pbuf);
	}
	// Bytes the string functions would stop at, and sizes no save has
	{
		size_t len = strlen(PC_SAVE);
		char *nul = malloc(len + 8);
		memcpy(nul, PC_SAVE, len);
		memcpy(nul + len, "\0extra", 7);
		assert(savecompat_understood(nul, len + 6, &rooms) == SAVE_UNKNOWN); // a valid save, then NUL and more
		assert(savecompat_understood(nul, len, &rooms) == SAVE_PC);
		nul[0] = 0;
		assert(savecompat_understood(nul, len, &rooms) == SAVE_UNKNOWN); // starts with NUL
		free(nul);
		assert(savecompat_understood(PC_SAVE, MAX_SAVE_BYTES, &rooms) == SAVE_UNKNOWN);
	}
	assert(understood("") == SAVE_UNKNOWN);
	assert(understood("garbage\r\nmore garbage\r\n") == SAVE_UNKNOWN);
	assert(understood(PC_ACH) == SAVE_UNKNOWN);
	assert(savecompat_understood(NULL, 0, &rooms) == SAVE_UNKNOWN);
	puts("save_compat: all tests passed");
}

static char *read_all(const char *path, size_t *len) {
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	static char buf[65536];
	size_t n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = 0;
	char *copy = malloc(n + 1);
	memcpy(copy, buf, n + 1);
	*len = n;
	return copy;
}

// Every save on disk: its own hash, and the round trip through the other format
static int file_tests(int argc, char **argv) {
	int fails = 0, i = 1;
	if (argc > 2 && !strcmp(argv[1], "--rooms")) {
		size_t len;
		char *list = read_all(argv[2], &len);
		assert(list);
		static const char *names[1024];
		for (char *p = strtok(list, "\r\n"); p && room_count < 1024; p = strtok(NULL, "\r\n"))
			names[room_count++] = p;
		room_names = names;
		i = 3;
	}
	for (; i < argc; i++) {
		size_t len = 0;
		char *text = read_all(argv[i], &len);
		int kind = text ? savecompat_kind(text) : SAVE_UNKNOWN;
		if (kind != SAVE_UNKNOWN && savecompat_understood(text, len, &rooms) != kind) {
			printf("%-14s %s\n", "NOT UNDERSTOOD", argv[i]);
			fails++;
			free(text);
			continue;
		}
		const char *res = "skipped (not a KatanaSave)";
		if (kind == SAVE_PC) {
			char *an = savecompat_to_android(text, &rooms, "vita", 463600000, "\r\n");
			char *pc = an ? savecompat_to_pc(an, &rooms, "\r\n") : NULL;
			res = pc && !strcmp(pc, text) ? "PC ok" : "PC FAIL";
			free(an);
			free(pc);
		} else if (kind == SAVE_ANDROID) {
			const char *lines[MAX_LINES];
			char *buf;
			split_lines(text, lines, &buf);
			double date = strtod(lines[123], NULL);
			char profile[64];
			snprintf(profile, sizeof(profile), "%s", lines[121]);
			free(buf);
			char *pc = savecompat_to_pc(text, &rooms, "\r\n");
			const char *eol = strstr(text, "\r\n") ? "\r\n" : "\n";
			char *an = pc ? savecompat_to_android(pc, &rooms, profile, date, eol) : NULL;
			res = an && !strcmp(an, text) ? "Android ok" : "Android FAIL";
			free(an);
			free(pc);
		}
		fails += strstr(res, "FAIL") != NULL;
		printf("%-14s %s\n", res, argv[i]);
		free(text);
	}
	printf("%d failed\n", fails);
	return fails != 0;
}

int main(int argc, char **argv) {
	if (argc > 1)
		return file_tests(argc, argv);
	builtin_tests();
	return 0;
}
