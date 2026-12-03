/*
 * Shared by tests/save_compat_test.c and tests/save_compat_runtime_test.c: real saves and a room table.
 * PC_SAVE, PC_ACH, PC_SPEEDRUN: the PC (Steam) KatanaSave.zero, KatanaAch.zero and KatanaSpeedrun.zero.
 * VITA_SAVE: a Vita (Android format) KatanaSave.zero.
 */
#ifndef SAVE_COMPAT_FIXTURES_H
#define SAVE_COMPAT_FIXTURES_H

#include <stdio.h>
#include <string.h>

#include "save_compat.h"

// The Android room order around the fixtures' rooms; the PC order is the same without room_netflixSDK
static const char *rooms_builtin[64];
static const char **room_names = rooms_builtin;
static int room_count;

// Like the runner's Room_Name: "<undefined>" out of range
static const char *t_name(int i) {
	return i >= 0 && i < room_count && room_names[i] ? room_names[i] : "<undefined>";
}

static int t_find(const char *name) {
	for (int i = 0; i < room_count; i++)
		if (room_names[i] && !strcmp(room_names[i], name))
			return i;
	return -1;
}

static const savecompat_rooms rooms = { t_name, t_find };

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

#endif
