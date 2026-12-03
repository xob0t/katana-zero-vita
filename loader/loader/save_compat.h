/*
 * save_compat.h
 *
 * KatanaSave.zero in the PC (Steam) format on the memory card, so the file copies between the PC and the Vita both
 * ways (save_compat.c).
 */
#ifndef SAVE_COMPAT_H
#define SAVE_COMPAT_H

#include <stdio.h>

enum { SAVE_UNKNOWN = 0, SAVE_PC = 1, SAVE_ANDROID = 2 };

// Room index <-> name of the running game (Android room order)
typedef struct {
	const char *(*name)(int index); // NULL for an invalid index
	int (*find)(const char *name);  // -1 if there is no such room
} savecompat_rooms;

// Pure conversions (no I/O). Text in either line ending; the result uses `eol`. Returns a malloc block or NULL when
// `text` isn't a valid save of the source format (wrong shape, unknown room, checksum mismatch).
int savecompat_kind(const char *text);
// SAVE_PC or SAVE_ANDROID for a save the conversion accepts (shape, hash and room), else SAVE_UNKNOWN
int savecompat_understood(const char *text, const savecompat_rooms *rooms);
char *savecompat_to_pc(const char *android, const savecompat_rooms *rooms, const char *eol);
// date_seed: the Android save's ceil(date_current_datetime() * 10000), which seeds its hash
char *savecompat_to_android(const char *pc, const savecompat_rooms *rooms, const char *profile, double date_seed,
	const char *eol);
// Checksum lines as the games write them (exposed for the host test)
void savecompat_pc_hash(const char *const *lines, int n, char *out, size_t size);
void savecompat_android_hash(const char *const *lines, int n, char *out, size_t size, double *seed);

#ifndef SAVECOMPAT_HOST
// 0: the old behaviour (Android format on the card); yyl.cfg saveFormat
extern int savecompat_cfg;
// Runner fopen for the save file (KatanaSave.zero in the save directory): writes are stored in the PC format, a PC
// file is read in the Android format. NULL: not handled, open it as before.
FILE *savecompat_fopen(const char *path, const char *mode);
// The Netflix savegame slot's content: the save file in the Android format (the file is the save, the slot follows
// it). NULL: no save file, read the slot.
char *savecompat_cloud_text(void);
void savecompat_init(const char *save_dir);
#endif

#endif
