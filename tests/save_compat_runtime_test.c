/*
 * Host test for the runtime half of loader/loader/save_compat.c: the boot check, backups, protect, the runner FILEs
 * and the Netflix slot text, on real files in a temporary directory. Needs glibc (fopencookie), e.g. Linux:
 * gcc -O1 -g -Wall -Wextra -pthread -fsanitize=address,undefined -fno-sanitize-recover=all -Iloader/loader \
 *   tests/save_compat_runtime_test.c -o save-compat-runtime-test -lm && ./save-compat-runtime-test
 */
#define _GNU_SOURCE
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// ---- What the loader provides on the Vita ----

static int verbose;
static int debugPrintf(const char *fmt, ...) {
	if (!verbose)
		return 0;
	va_list ap;
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	return 0;
}

void hang_io_begin(void) {
}
void hang_io_end(void) {
}

typedef int (*asyncsave_commit_fn)(const char *path, const char *data, size_t len);

static char save_dir[512];
static int queue_refuses; // asyncsave_queue can't take the write: the synchronous fallback
static int waits;

static int asyncsave_commit_file(const char *path, const char *data, size_t len) {
	FILE *f = fopen(path, "wb");
	if (!f)
		return -1;
	int ok = fwrite(data, 1, len, f) == len;
	return fclose(f) == 0 && ok ? 0 : -1;
}

static int asyncsave_queue(const char *path, char *data, size_t len, asyncsave_commit_fn commit) {
	if (queue_refuses)
		return -1;
	int res = commit(path, data, len);
	free(data);
	return res < 0 ? -1 : 0;
}

static void asyncsave_wait_path(const char *path) {
	(void)path;
	waits++;
}

static int asyncsave_is_save_file(const char *path) {
	size_t n = strlen(save_dir), len = strlen(path);
	return !strncmp(path, save_dir, n) && !strchr(path + n, '/') && len > n + 5 && !strcmp(path + len - 5, ".zero");
}

// netflix.c: the savegame slot (LF text, as the game writes it), NULL when it was never written
static const char *slot_text;
char *netflix_savegame_slot_text(void) {
	return slot_text ? strdup(slot_text) : NULL;
}

#define SAVECOMPAT_RUNTIME_HOST 1
#include "save_compat.c"

#include "save_compat_fixtures.h"

// ---- Helpers ----

static char *path_of(const char *name) {
	static char buf[4][600];
	static int k;
	k = (k + 1) & 3;
	snprintf(buf[k], sizeof(buf[k]), "%s%s", save_dir, name);
	return buf[k];
}

static void write_file(const char *name, const char *data, size_t len) {
	FILE *f = fopen(path_of(name), "wb");
	assert(f && fwrite(data, 1, len, f) == len && fclose(f) == 0);
}

static char *read_file(const char *name, size_t *len) {
	FILE *f = fopen(path_of(name), "rb");
	if (!f)
		return NULL;
	static char buf[1 << 17];
	size_t n = fread(buf, 1, sizeof(buf), f);
	fclose(f);
	char *copy = malloc(n + 1);
	memcpy(copy, buf, n);
	copy[n] = 0;
	if (len)
		*len = n;
	return copy;
}

static int same_bytes(const char *name, const char *data, size_t len) {
	size_t n;
	char *got = read_file(name, &n);
	int same = got && n == len && !memcmp(got, data, len);
	free(got);
	return same;
}

static int exists(const char *name) {
	struct stat st;
	return stat(path_of(name), &st) == 0;
}

static void remove_tree(const char *path) {
	DIR *d = opendir(path);
	if (!d) {
		remove(path);
		return;
	}
	struct dirent *e;
	while ((e = readdir(d))) {
		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
			continue;
		char sub[1200];
		snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
		remove_tree(sub);
	}
	closedir(d);
	rmdir(path);
}

static int file_count(void) {
	DIR *d = opendir(save_dir);
	int n = 0;
	struct dirent *e;
	while ((e = readdir(d)))
		n += strcmp(e->d_name, ".") && strcmp(e->d_name, "..");
	closedir(d);
	return n;
}

// A new boot: empty directory unless keep, fresh module state
static void boot(int keep) {
	if (!keep) {
		DIR *d = opendir(save_dir);
		struct dirent *e;
		while ((e = readdir(d)))
			if (strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
				remove_tree(path_of(e->d_name));
		closedir(d);
	}
	free(sc_last_android);
	free(sc_last_pc);
	free(sc_protect_text);
	sc_last_android = sc_last_pc = sc_protect_text = NULL;
	slot_text = NULL;
	sc_checked = sc_protect = 0;
	savecompat_cfg = 1;
	queue_refuses = 0;
}

static void game_write(const char *text) {
	int handled;
	FILE *f = savecompat_fopen(path_of(SAVE_NAME), "w", &handled);
	assert(handled && f);
	assert(fwrite(text, 1, strlen(text), f) == strlen(text));
	assert(fclose(f) == 0);
}

// What the runner reads: through the module, or the file itself when it isn't handled
static char *game_read(int *handled) {
	FILE *f = savecompat_fopen(path_of(SAVE_NAME), "r", handled);
	if (!*handled)
		return read_file(SAVE_NAME, NULL);
	if (!f)
		return NULL;
	static char buf[1 << 16];
	size_t n = fread(buf, 1, sizeof(buf) - 1, f);
	buf[n] = 0;
	fclose(f);
	return strdup(buf);
}

static char *line_of(const char *text, int index) {
	static char out[256];
	sc_lines l;
	assert(sc_split(text, &l) == 0 && index < l.n);
	snprintf(out, sizeof(out), "%s", l.line[index]);
	free(l.buf);
	return out;
}

// ---- Tests ----

static const char GARBAGE[] = "FUTURE FORMAT\r\n1\r\n2\r\n";

static void test_unknown_backed_up(void) {
	boot(0);
	write_file(SAVE_NAME, GARBAGE, strlen(GARBAGE));
	assert(savecompat_cloud_text() == NULL); // the game uses its slot
	assert(same_bytes(SAVE_NAME ".unrecognized-1", GARBAGE, strlen(GARBAGE)) && !sc_protect);
	game_write(VITA_SAVE); // the game's progress may replace it now
	char *pc = savecompat_to_pc(VITA_SAVE, &rooms, "\r\n");
	assert(same_bytes(SAVE_NAME, pc, strlen(pc)));
	free(pc);
	// Another unknown file gets the next number; the same one again isn't copied twice
	static const char OTHER[] = "FUTURE FORMAT 2\r\n";
	boot(1);
	write_file(SAVE_NAME, OTHER, strlen(OTHER));
	assert(!savecompat_cloud_text());
	assert(same_bytes(SAVE_NAME ".unrecognized-2", OTHER, strlen(OTHER)));
	boot(1);
	write_file(SAVE_NAME, GARBAGE, strlen(GARBAGE));
	assert(!savecompat_cloud_text() && !exists(SAVE_NAME ".unrecognized-3") && !sc_protect);
	puts("ok: unknown file backed up byte for byte, then the game may write");
}

static void test_backup_fails_protects(void) {
	boot(0);
	write_file(SAVE_NAME, GARBAGE, strlen(GARBAGE));
	// The backup's stage can't be written: a directory with a file in it stands where it goes
	assert(mkdir(path_of(SAVE_NAME ".unrecognized-1.new"), 0755) == 0);
	write_file(SAVE_NAME ".unrecognized-1.new/x", "x", 1);
	assert(savecompat_cloud_text() == NULL && sc_protect);
	int handled;
	// Before the game writes, a read never shows the card file: no slot = no file
	errno = 0;
	assert(!savecompat_fopen(path_of(SAVE_NAME), "r", &handled) && handled && errno == ENOENT);
	// ... and with a slot, the slot's text (CRLF, as the file has it)
	char *slot_lf = sc_reflow(VITA_SAVE, "\n");
	slot_text = slot_lf;
	char *read = game_read(&handled);
	assert(handled && read && !strcmp(read, VITA_SAVE));
	free(read);
	slot_text = NULL;
	free(slot_lf);
	// The game's writes stay in memory and its reads get the last one back; the card file never changes
	char *other = savecompat_to_android(PC_SAVE, &rooms, "vita", 463600000, "\r\n");
	game_write(other);
	read = game_read(&handled);
	assert(handled && read && !strcmp(read, other));
	free(read);
	game_write(VITA_SAVE);
	read = game_read(&handled);
	assert(handled && read && !strcmp(read, VITA_SAVE));
	free(read);
	free(other);
	assert(same_bytes(SAVE_NAME, GARBAGE, strlen(GARBAGE)));
	assert(!exists(SAVE_NAME ".unrecognized-1"));
	puts("ok: no backup -> protect: writes kept in memory and read back, card file unchanged");
}

static void test_large_and_nul(void) {
	boot(0);
	size_t big = 70000;
	char *data = malloc(big);
	for (size_t i = 0; i < big; i++)
		data[i] = (char)('a' + i % 26);
	write_file(SAVE_NAME, data, big);
	assert(!savecompat_cloud_text() && !sc_protect);
	assert(same_bytes(SAVE_NAME ".unrecognized-1", data, big));
	free(data);

	boot(0);
	static const char NUL[] = "FUTURE\0PROGRESS";
	write_file(SAVE_NAME, NUL, sizeof(NUL) - 1);
	assert(!savecompat_cloud_text() && !sc_protect);
	assert(same_bytes(SAVE_NAME ".unrecognized-1", NUL, sizeof(NUL) - 1));

	// A valid save followed by a NUL and more bytes isn't that save
	boot(0);
	size_t len = strlen(PC_SAVE);
	char *tail = malloc(len + 6);
	memcpy(tail, PC_SAVE, len);
	memcpy(tail + len, "\0more", 6);
	write_file(SAVE_NAME, tail, len + 6);
	assert(!savecompat_cloud_text());
	assert(same_bytes(SAVE_NAME ".unrecognized-1", tail, len + 6));
	free(tail);

	// A file that can't be read can't be backed up either: protect
	if (geteuid() != 0) {
		boot(0);
		write_file(SAVE_NAME, PC_SAVE, strlen(PC_SAVE));
		assert(chmod(path_of(SAVE_NAME), 0) == 0);
		assert(!savecompat_cloud_text() && sc_protect);
		game_write(VITA_SAVE);
		int handled;
		char *read = game_read(&handled);
		assert(handled && read && !strcmp(read, VITA_SAVE)); // the unreadable file is never opened for the game
		free(read);
		assert(chmod(path_of(SAVE_NAME), 0644) == 0);
		assert(same_bytes(SAVE_NAME, PC_SAVE, strlen(PC_SAVE)));
		puts("ok: unreadable file -> protect");
	}
	puts("ok: 70000-byte and NUL files backed up byte for byte");
}

static void test_migration(void) {
	boot(0);
	write_file(SAVE_NAME, VITA_SAVE, strlen(VITA_SAVE));
	write_file(SAVE_NAME ".vita-backup.new", "partial", 7); // a copy a crash interrupted
	char *slot = savecompat_cloud_text();
	assert(slot && !strchr(slot, '\r'));
	assert(savecompat_understood(slot, strlen(slot), &rooms) == SAVE_ANDROID);
	char *slot_crlf = sc_reflow(slot, "\r\n");
	assert(!strcmp(slot_crlf, VITA_SAVE)); // the game gets back exactly what it wrote
	free(slot_crlf);
	free(slot);
	assert(same_bytes(SAVE_NAME ".vita-backup", VITA_SAVE, strlen(VITA_SAVE)));
	assert(!exists(SAVE_NAME ".vita-backup.new"));
	char *pc = savecompat_to_pc(VITA_SAVE, &rooms, "\r\n");
	assert(same_bytes(SAVE_NAME, pc, strlen(pc)));
	free(pc);

	// Another Android file later: the backup there holds other bytes, so it goes to -1
	char *other = savecompat_to_android(PC_SAVE, &rooms, "vita", 463600000, "\r\n");
	boot(1);
	write_file(SAVE_NAME, other, strlen(other));
	free(savecompat_cloud_text());
	assert(same_bytes(SAVE_NAME ".vita-backup", VITA_SAVE, strlen(VITA_SAVE)));
	assert(same_bytes(SAVE_NAME ".vita-backup-1", other, strlen(other)));
	// The first file again: its backup is there already
	boot(1);
	write_file(SAVE_NAME, VITA_SAVE, strlen(VITA_SAVE));
	free(savecompat_cloud_text());
	assert(!exists(SAVE_NAME ".vita-backup-2"));
	free(other);
	puts("ok: migration with atomic, numbered .vita-backup");
}

static void test_foreign_profile(void) {
	boot(0);
	char *foreign = savecompat_to_android(PC_SAVE, &rooms, "android-player", 463600000, "\r\n");
	write_file(SAVE_NAME, foreign, strlen(foreign));
	char *slot = savecompat_cloud_text();
	assert(slot && !strcmp(line_of(slot, LINE_TAIL), "vita") && !sc_last_android);
	free(slot);
	free(foreign);
	puts("ok: another profile's Android save is given to the game with the Vita profile");
}

static void test_other_files_untouched(void) {
	boot(0);
	int handled;
	assert(!savecompat_fopen(path_of("test_KatanaSave.zero"), "w", &handled) && !handled);
	assert(!savecompat_fopen(path_of("test_KatanaSave.zero"), "r", &handled) && !handled);
	assert(!savecompat_fopen(path_of("KatanaAch.zero"), "w", &handled) && !handled);
	assert(!savecompat_fopen(path_of(SAVE_NAME), "a", &handled) && !handled);
	assert(!savecompat_fopen(path_of(SAVE_NAME), "r+", &handled) && !handled);
	puts("ok: test_KatanaSave.zero and other files are not handled");
}

static void test_read_hook(void) {
	boot(0);
	write_file(SAVE_NAME, PC_SAVE, strlen(PC_SAVE));
	int handled;
	char *text = game_read(&handled);
	assert(handled && strstr(text, "\r\n"));
	assert(savecompat_understood(text, strlen(text), &rooms) == SAVE_ANDROID);
	assert(!strcmp(line_of(text, LINE_ROOM), "room_haunted_0") && !strcmp(line_of(text, LINE_TAIL), "vita"));
	free(text);
	assert(same_bytes(SAVE_NAME, PC_SAVE, strlen(PC_SAVE))); // reading changes nothing
	// No file: not handled
	boot(0);
	assert(!savecompat_fopen(path_of(SAVE_NAME), "r", &handled) && !handled);
	puts("ok: a PC file is read as Android text");
}

static void test_sync_fallback(void) {
	boot(0);
	queue_refuses = 1;
	int before = waits;
	game_write(VITA_SAVE);
	assert(waits > before);
	char *pc = savecompat_to_pc(VITA_SAVE, &rooms, "\r\n");
	assert(same_bytes(SAVE_NAME, pc, strlen(pc)));
	free(pc);
	puts("ok: synchronous fallback waits for the file's pending writes");
}

static void test_save_format_off(void) {
	boot(0);
	savecompat_cfg = 0;
	write_file(SAVE_NAME, GARBAGE, strlen(GARBAGE));
	int handled;
	assert(!savecompat_cloud_text());
	assert(!savecompat_fopen(path_of(SAVE_NAME), "w", &handled) && !handled);
	assert(file_count() == 1);
	puts("ok: saveFormat=0 handles nothing");
}

static void test_memory_files(void) {
	boot(0);
	int handled;
	FILE *f = savecompat_fopen(path_of(SAVE_NAME), "w", &handled);
	assert(handled && f);
	assert(fseek(f, 70000, SEEK_SET) != 0); // past the size any save has
	assert(fseek(f, -1, SEEK_SET) != 0);
	assert(fputs("partial", f) >= 0);
	assert(fclose(f) == 0); // not a save: written as the game wrote it
	assert(same_bytes(SAVE_NAME, "partial", 7));
	write_file(SAVE_NAME, PC_SAVE, strlen(PC_SAVE));
	boot(1);
	f = savecompat_fopen(path_of(SAVE_NAME), "r", &handled);
	assert(handled && f);
	assert(fseek(f, 1000, SEEK_SET) == 0);
	char buf[16];
	assert(fread(buf, 1, sizeof(buf), f) == 0); // past the end: nothing, no out-of-range copy
	assert(fputs("x", f) == EOF); // a read FILE has no write callback
	fclose(f);
	puts("ok: in-memory FILE bounds");
}

int main(int argc, char **argv) {
	(void)argv;
	verbose = argc > 1; // any argument: print the module's [SAVEFMT] lines
	setvbuf(stdout, NULL, _IONBF, 0); // the lines before a failed assert are kept
	const char *tmp = getenv("TMPDIR");
	snprintf(save_dir, sizeof(save_dir), "%s/savecompat-XXXXXX", tmp && *tmp ? tmp : "/tmp");
	assert(mkdtemp(save_dir));
	strcat(save_dir, "/");
	builtin_rooms();
	savecompat_init_rooms(save_dir, t_name, t_find);

	test_unknown_backed_up();
	test_backup_fails_protects();
	test_large_and_nul();
	test_migration();
	test_foreign_profile();
	test_other_files_untouched();
	test_read_hook();
	test_sync_fallback();
	test_save_format_off();
	test_memory_files();

	boot(0);
	save_dir[strlen(save_dir) - 1] = 0;
	rmdir(save_dir);
	puts("save_compat runtime: all tests passed");
	return 0;
}
