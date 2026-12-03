/*
 * Host test for the PC <-> Android KatanaSave.zero conversion (loader/loader/save_compat.c):
 * gcc -O1 -g -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=all -Iloader/loader \
 *   tests/save_compat_test.c -o save-compat-test -lm && ./save-compat-test
 * With file arguments it checks saves from disk instead: ./save-compat-test --rooms ROOMS.txt FILE...
 * (ROOMS.txt: the Android room names in index order, one per line).
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SAVECOMPAT_HOST 1
#include "save_compat.c"

// The Android room order around the fixtures' rooms; the PC order is the same without room_netflixSDK
static const char *rooms_builtin[64];
static const char **room_names = rooms_builtin;
static int room_count;

static const char *t_name(int i) {
	return i >= 0 && i < room_count && room_names[i] ? room_names[i] : NULL;
}

static int t_find(const char *name) {
	for (int i = 0; i < room_count; i++)
		if (room_names[i] && !strcmp(room_names[i], name))
			return i;
	return -1;
}

static const savecompat_rooms rooms = { t_name, t_find };

static const char PC_SAVE[] =
	"12\r\n" "0\r\n" "2\r\n" "0\r\n" "1\r\n" "1\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "1\r\n" "0\r\n"
	"0\r\n" "0\r\n" "0\r\n" "1\r\n" "1\r\n" "0\r\n" "1\r\n" "0\r\n" "1\r\n" "0\r\n" "1\r\n" "0\r\n" "1\r\n" "0\r\n"
	"786\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "-1\r\n" "0\r\n"
	"1\r\n" "0\r\n" "0\r\n" "0\r\n" "-1\r\n" "0\r\n" "0\r\n" "0\r\n" "-2\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n"
	"0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "-1\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n"
	"0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "2\r\n" "2\r\n" "2\r\n" "0\r\n" "1\r\n" "0\r\n" "5\r\n"
	"1\r\n" "1\r\n" "1\r\n" "1\r\n" "0\r\n" "1\r\n" "1\r\n" "1\r\n" "1\r\n" "1\r\n" "0\r\n" "1\r\n" "1\r\n" "1\r\n"
	"2\r\n" "5\r\n" "46\r\n" "Please\r\n" "Save\r\n" "Me\r\n" "1\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n"
	"0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n"
	"0\r\n" "0\r\n" "a76z135y37bbb502b61y129\r\n";

static const char PC_ACH[] =
	"1\r\n" "3\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n"
	"0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "a106bbt82b60bny284106233\r\n";

static const char PC_SPEEDRUN[] =
	"0\r\n" "0\r\n" "1\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n"
	"0\r\n" "1\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "1\r\n" "1\r\n" "0\r\n" "0\r\n" "0\r\n" "5\r\n"
	"29\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n"
	"0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n"
	"0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n"
	"0\r\n" "0\r\n" "0\r\n" "2\r\n" "2\r\n" "2\r\n" "1\r\n" "0\r\n" "0\r\n" "2\r\n" "1\r\n" "1\r\n" "0\r\n" "1\r\n"
	"1\r\n" "1\r\n" "0\r\n" "11\r\n" "121\r\n" "0\r\n" "1831.50\r\n" "39\r\n" "-1\r\n" "-1\r\n" "70.35\r\n" "0\r\n"
	"87.98\r\n" "0\r\n" "139.30\r\n" "1\r\n" "66.87\r\n" "0\r\n" "322.87\r\n" "4\r\n" "325.92\r\n" "7\r\n"
	"143.05\r\n" "2\r\n" "79.62\r\n" "0\r\n" "241.48\r\n" "8\r\n" "198.27\r\n" "9\r\n" "155.80\r\n" "8\r\n" "-1\r\n"
	"-1\r\n" "88\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n"
	"c308x354bbt28l002b286269\r\n";

static const char VITA_SAVE[] =
	"12\r\n" "0\r\n" "99\r\n" "0\r\n" "1\r\n" "1\r\n" "0\r\n" "0\r\n" "1\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n"
	"0\r\n" "0\r\n" "0\r\n" "0\r\n" "1\r\n" "1\r\n" "0\r\n" "1\r\n" "0\r\n" "1\r\n" "0\r\n" "1\r\n" "0\r\n" "0\r\n"
	"0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "-1\r\n" "0\r\n"
	"1\r\n" "0\r\n" "0\r\n" "0\r\n" "1\r\n" "0\r\n" "0\r\n" "0\r\n" "-1\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n"
	"0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n"
	"0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "1\r\n" "0\r\n" "0\r\n" "0\r\n"
	"1\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "2\r\n"
	"3\r\n" "room_club_1\r\n" "Please\r\n" "Save\r\n" "Me\r\n" "1\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n"
	"0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n" "0\r\n"
	"vita\r\n" "0\r\n" "463518255\r\n" "a256x301x59y93bba254zi40ynn\r\n" "5267\r\n";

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

// The hash of every line but the last, as the PC writes its other files (KatanaAch, KatanaSpeedrun)
static void check_pc_file_hash(const char *text, const char *what) {
	const char *lines[MAX_LINES];
	char *buf, hash[128];
	int n = split_lines(text, lines, &buf);
	savecompat_pc_hash(lines, n - 1, hash, sizeof(hash));
	if (strcmp(hash, lines[n - 1])) {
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
	sc_out o = { 0 };
	for (int i = 0; i < n; i++)
		sc_put(&o, lines[i], "\r\n");
	free(buf);
	return sc_done(&o);
}

static void builtin_rooms(void) {
	for (int i = 0; i < 64; i++) {
		static char names[64][24];
		snprintf(names[i], sizeof(names[i]), "room_test_%d", i);
		rooms_builtin[i] = names[i];
	}
	rooms_builtin[0] = "room_init";
	rooms_builtin[1] = "room_netflixSDK";
	rooms_builtin[24] = "room_club_1";    // the Vita fixture's continue room (PC 23)
	rooms_builtin[47] = "room_haunted_0"; // the PC fixture's continue room 46
	room_count = 64;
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
	savecompat_android_hash(lines, LINE_HASH, hash, sizeof(hash), &seed);
	assert(!strcmp(hash, lines[LINE_HASH]) && seed == strtod(lines[125], NULL));
	double vita_date = strtod(lines[123], NULL);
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
	// A PC room index past the room list
	room_count = 40;
	assert(!savecompat_to_android(PC_SAVE, &rooms, "vita", 1, "\r\n"));
	room_count = 64;

	// What the boot check keeps (savecompat_understood) and what it backs up before the game can replace it
	assert(savecompat_understood(PC_SAVE, &rooms) == SAVE_PC);
	assert(savecompat_understood(VITA_SAVE, &rooms) == SAVE_ANDROID);
	bad = with_line(PC_SAVE, 3, "1"); // edited: the PC hash no longer matches
	assert(savecompat_understood(bad, &rooms) == SAVE_UNKNOWN);
	free(bad);
	bad = with_line(VITA_SAVE, 3, "1");
	assert(savecompat_understood(bad, &rooms) == SAVE_UNKNOWN);
	free(bad);
	room_count = 40; // the PC continue room 46 has no room here
	assert(savecompat_understood(PC_SAVE, &rooms) == SAVE_UNKNOWN);
	room_count = 64;
	{
		// A future PC format: today's lines plus 15 more values before a valid hash
		const char *lines[MAX_LINES], *fut[MAX_LINES];
		char *pbuf, hash[128];
		int n = split_lines(PC_SAVE, lines, &pbuf), m = 0;
		for (int i = 0; i < n - 1; i++)
			fut[m++] = lines[i];
		for (int i = 0; i < 15; i++)
			fut[m++] = i % 3 ? "0" : "1";
		savecompat_pc_hash(fut, m, hash, sizeof(hash));
		fut[m++] = hash;
		assert(m == 140);
		sc_out o = { 0 };
		for (int i = 0; i < m; i++)
			sc_put(&o, fut[i], "\r\n");
		char *future = sc_done(&o);
		assert(savecompat_kind(future) == SAVE_UNKNOWN && savecompat_understood(future, &rooms) == SAVE_UNKNOWN);
		assert(!savecompat_to_android(future, &rooms, "vita", 1, "\r\n"));
		free(future);
		free(pbuf);
	}
	assert(savecompat_understood("", &rooms) == SAVE_UNKNOWN);
	assert(savecompat_understood("garbage\r\nmore garbage\r\n", &rooms) == SAVE_UNKNOWN);
	assert(savecompat_understood(PC_ACH, &rooms) == SAVE_UNKNOWN);
	assert(savecompat_understood(NULL, &rooms) == SAVE_UNKNOWN);
	puts("save_compat: all tests passed");
}

static char *read_all(const char *path) {
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	static char buf[65536];
	size_t n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = 0;
	return strdup(buf);
}

// Every save on disk: its own hash, and the round trip through the other format
static int file_tests(int argc, char **argv) {
	int fails = 0, i = 1;
	if (argc > 2 && !strcmp(argv[1], "--rooms")) {
		char *list = read_all(argv[2]);
		assert(list);
		static const char *names[1024];
		for (char *p = strtok(list, "\r\n"); p && room_count < 1024; p = strtok(NULL, "\r\n"))
			names[room_count++] = p;
		room_names = names;
		i = 3;
	}
	for (; i < argc; i++) {
		char *text = read_all(argv[i]);
		int kind = text ? savecompat_kind(text) : SAVE_UNKNOWN;
		if (kind != SAVE_UNKNOWN && savecompat_understood(text, &rooms) != kind) {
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
