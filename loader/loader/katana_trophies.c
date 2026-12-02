/*
 * katana_trophies.c
 *
 * Local PS Vita trophies for Katana ZERO (KTNZ00001_00, 23 trophies: 1 Platinum + 22 Steam achievements).
 *
 * Flow on the PS Vita:
 *   1. Reads app0:trophies.tsv (line 1: "np_comm_id\t<ID>", then "<id>\t<key>").
 *   2. Loads SCE_SYSMODULE_NP and SCE_SYSMODULE_NP_TROPHY, initialises NP and NP Trophy, creates the trophy context
 *      with a zeroed 160-byte signature (retail firmware needs NoTrpDrm under *main; Vita3K accepts unsigned packs
 *      directly), and runs SceNpTrophySetupDialog while pumping vglSwapBuffers(GL_TRUE).
 *   3. Checks sceNpTrophySetupDialogGetResult(): any error (such as 0x8055160c / 0x80551617 without NoTrpDrm) logs
 *      one KTNZ_TROPHY disabled line, tears down cleanly and lets gameplay continue unaffected.
 *   4. Seeds a 128-bit unlocked bitmask from sceNpTrophyGetTrophyUnlockState and starts one background worker thread
 *      (pinned to WORKER_THREAD_CPU_MASK, off core 1) that drains a non-blocking 128-slot ring buffer via
 *      sceNpTrophyUnlockTrophy.
 *   5. Hooks three places in the Netflix Android runner (katana_trophies_install):
 *      - gml_Script_trigger_steam_achievement (entry_hook): routes all 19 achievement triggers still active in
 *        Android (Android's trigger_steam_achievement calls trigger_xbox_achievement, which is a no-op stub).
 *      - gml_Object_obj_miscmaster_Other_4 (gml_replace): restores the PC Room Start checks for ACH_BEAT_DRAGON
 *        (global.level_unlocked > 8) and ACH_SECRET_0/1/3/4/5 + ACH_ALL_SECRETS (global.secret[0,1,3,4,5] > 0.5),
 *        which Android compiled out.
 *      - gml_Object_obj_cutscene_bunker_basic_Step_0 (gml_replace): restores the PC L104 trigger for ACH_FUNNY_PRANK
 *        (step == 6 && obj_player.invincible && obj_player.on_fire), which Android removed.
 *
 * Set trophies=0 in ux0:data/gms/katanazero/yyl.cfg to disable trophy initialisation and unlocks.
 */

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vitasdk.h>
#include <vitaGL.h>
#include <psp2/np/common.h>

#include "main.h"
#include "katana_internal.h"

#define KTNZ_TROPHY_MAX 128
#define KTNZ_TROPHY_MAP_PATH "app0:trophies.tsv"
#define KTNZ_TROPHY_INVALID_CTX (-1)
#define KTNZ_TROPHY_INVALID_HANDLE (-1)

#define KTNZ_ERR_NP_ALREADY_INITED ((int)0x80550001u)
#define KTNZ_ERR_TROPHY_ALREADY_INITED ((int)0x80551602u)
#define KTNZ_ERR_COMM_SIGN_VERIFY ((int)0x8055160cu)
#define KTNZ_ERR_ALREADY_UNLOCKED ((int)0x8055160fu)
#define KTNZ_ERR_PLATINUM_CANNOT_UNLOCK ((int)0x80551610u)
#define KTNZ_ERR_TRP_VERIFY ((int)0x80551617u)

// Declared with signatures matching upstream loader/loader/trophies.c so LTO type checks stay clean.
typedef struct {
	int sdkVersion;
	SceCommonDialogParam commonParam;
	int context;
	int options;
	uint8_t reserved[128];
} SceNpTrophySetupDialogParam;

typedef struct {
	int result;
	uint8_t reserved[128];
} SceNpTrophySetupDialogResult;

typedef struct {
	uint32_t unk[4];
} SceNpTrophyUnlockState;

extern int sceNpInit(const void *opt, const void *param);
extern int sceNpTerm(void);
extern int sceNpTrophyInit(void *unk);
extern int sceNpTrophyTerm(void);
extern int sceNpTrophyCreateContext(int *context, char *commId, char *commSign, uint64_t options);
extern int sceNpTrophyDestroyContext(int context);
extern int sceNpTrophySetupDialogInit(SceNpTrophySetupDialogParam *param);
extern SceCommonDialogStatus sceNpTrophySetupDialogGetStatus(void);
extern int sceNpTrophySetupDialogGetResult(SceNpTrophySetupDialogResult *result);
extern int sceNpTrophySetupDialogAbort(void);
extern int sceNpTrophySetupDialogTerm(void);
extern int sceNpTrophyCreateHandle(int *handle);
extern int sceNpTrophyDestroyHandle(int handle);
extern int sceNpTrophyAbortHandle(int handle);
extern int sceNpTrophyUnlockTrophy(int ctx, int handle, int id, int *plat_id);
extern int sceNpTrophyGetTrophyUnlockState(int ctx, int handle, SceNpTrophyUnlockState *state, uint32_t *count);

// yyl.cfg key `trophies` (default 1: enabled)
int trophies_cfg = 1;

typedef struct {
	char key[64];
	int id;
} trophy_map_entry;

static trophy_map_entry s_map[KTNZ_TROPHY_MAX];
static const char *s_id_to_key[KTNZ_TROPHY_MAX];
static int s_map_count = 0;
static char s_comm_id_str[16];

static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_cond = PTHREAD_COND_INITIALIZER;
static pthread_t s_worker;
static int s_worker_started = 0;
static int s_worker_cpu_mask = 0;

static int s_ctx = KTNZ_TROPHY_INVALID_CTX;
static int s_inflight_handle = KTNZ_TROPHY_INVALID_HANDLE;
static int s_loaded_np = 0;
static int s_loaded_trophy = 0;
static int s_np_inited = 0;
static int s_trophy_inited = 0;
static volatile int s_ready = 0;
static volatile int s_disabled = 0;
static volatile int s_stopping = 0;

static uint32_t s_unlocked_mask[4];
static uint32_t s_queued_mask[4];
static uint32_t s_ignored_mask[4];
static int s_queue[KTNZ_TROPHY_MAX];
static int s_qhead = 0, s_qtail = 0, s_qcount = 0;

static inline int mask_test(const uint32_t m[4], int id) {
	return (m[id >> 5] & (1u << (id & 31))) != 0;
}

static inline void mask_set(uint32_t m[4], int id) {
	m[id >> 5] |= 1u << (id & 31);
}

static inline void mask_clear(uint32_t m[4], int id) {
	m[id >> 5] &= ~(1u << (id & 31));
}

static const char *error_hint(int code) {
	if (code == KTNZ_ERR_COMM_SIGN_VERIFY || code == KTNZ_ERR_TRP_VERIFY)
		return " (install NoTrpDrm under *main for retail firmware)";
	return "";
}

int katana_trophies_needs_cdlg(void) {
	if (!trophies_cfg)
		return 0;
	SceIoStat st;
	return sceIoGetstat(KTNZ_TROPHY_MAP_PATH, &st) >= 0;
}

static int parse_comm_id(const char *str, SceNpCommunicationId *out) {
	if (!str || !out)
		return 0;
	for (int i = 0; i < 9; i++) {
		char c = str[i];
		if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')))
			return 0;
	}
	if (str[9] != '_' || str[10] < '0' || str[10] > '9' || str[11] < '0' || str[11] > '9' || str[12] != '\0')
		return 0;
	memset(out, 0, sizeof(*out));
	memcpy(out->data, str, 9);
	out->term = '\0';
	out->num = (SceUChar8)((str[10] - '0') * 10 + (str[11] - '0'));
	out->dummy = 0;
	return 1;
}

static int load_trophy_map(const char *path) {
	FILE *f = fopen(path, "r");
	if (!f)
		return 0;

	s_map_count = 0;
	s_comm_id_str[0] = '\0';
	memset(s_id_to_key, 0, sizeof(s_id_to_key));

	char line[256];
	while (fgets(line, sizeof(line), f)) {
		size_t n = strlen(line);
		while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
			line[--n] = '\0';
		if (n == 0 || line[0] == '#')
			continue;
		char *tab = strchr(line, '\t');
		if (!tab || tab == line)
			continue;
		*tab = '\0';
		const char *left = line;
		const char *right = tab + 1;
		if (!strcmp(left, "np_comm_id")) {
			snprintf(s_comm_id_str, sizeof(s_comm_id_str), "%s", right);
			continue;
		}
		if (!right[0] || s_map_count >= KTNZ_TROPHY_MAX)
			continue;
		char *end = NULL;
		long id = strtol(left, &end, 10);
		if (!end || *end != '\0' || id < 0 || id >= KTNZ_TROPHY_MAX)
			continue;
		snprintf(s_map[s_map_count].key, sizeof(s_map[s_map_count].key), "%s", right);
		s_map[s_map_count].id = (int)id;
		s_id_to_key[id] = s_map[s_map_count].key;
		s_map_count++;
	}
	fclose(f);
	return s_comm_id_str[0] != '\0' && s_map_count > 0;
}

static void teardown_np_resources(void) {
	if (s_ctx != KTNZ_TROPHY_INVALID_CTX) {
		sceNpTrophyDestroyContext(s_ctx);
		s_ctx = KTNZ_TROPHY_INVALID_CTX;
	}
	if (s_trophy_inited) {
		sceNpTrophyTerm();
		s_trophy_inited = 0;
	}
	if (s_np_inited) {
		sceNpTerm();
		s_np_inited = 0;
	}
	if (s_loaded_trophy) {
		sceSysmoduleUnloadModule(SCE_SYSMODULE_NP_TROPHY);
		s_loaded_trophy = 0;
	}
	if (s_loaded_np) {
		sceSysmoduleUnloadModule(SCE_SYSMODULE_NP);
		s_loaded_np = 0;
	}
}

static void disable_trophies(const char *reason) {
	int first = 0;
	pthread_mutex_lock(&s_lock);
	if (!s_disabled) {
		first = 1;
		s_disabled = 1;
		s_ready = 0;
		s_qhead = s_qtail = s_qcount = 0;
		memset(s_queued_mask, 0, sizeof(s_queued_mask));
		pthread_cond_broadcast(&s_cond);
	}
	pthread_mutex_unlock(&s_lock);
	if (first)
		debugPrintf("KTNZ_TROPHY disabled: %s\n", reason);
}

static void *trophy_worker_main(void *arg) {
	(void)arg;
	if (s_worker_cpu_mask)
		sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), s_worker_cpu_mask);

	for (;;) {
		pthread_mutex_lock(&s_lock);
		while (!s_stopping && !s_disabled && s_qcount == 0)
			pthread_cond_wait(&s_cond, &s_lock);
		if (s_stopping || s_disabled) {
			pthread_mutex_unlock(&s_lock);
			break;
		}
		int id = s_queue[s_qhead];
		s_qhead = (s_qhead + 1) % KTNZ_TROPHY_MAX;
		s_qcount--;
		if (mask_test(s_unlocked_mask, id) || mask_test(s_ignored_mask, id)) {
			mask_clear(s_queued_mask, id);
			pthread_mutex_unlock(&s_lock);
			continue;
		}
		int ctx = s_ctx;
		pthread_mutex_unlock(&s_lock);

		int handle = KTNZ_TROPHY_INVALID_HANDLE;
		int ret = sceNpTrophyCreateHandle(&handle);
		if (ret >= 0) {
			pthread_mutex_lock(&s_lock);
			int abort_now = s_stopping || s_disabled;
			if (!abort_now)
				s_inflight_handle = handle;
			pthread_mutex_unlock(&s_lock);

			if (!abort_now) {
				int plat_id = -1;
				ret = sceNpTrophyUnlockTrophy(ctx, handle, id, &plat_id);
				pthread_mutex_lock(&s_lock);
				s_inflight_handle = KTNZ_TROPHY_INVALID_HANDLE;
				pthread_mutex_unlock(&s_lock);
			} else {
				ret = 0;
			}
			sceNpTrophyDestroyHandle(handle);
		}

		if (s_stopping || s_disabled)
			break;

		if (ret == 0 || ret == KTNZ_ERR_ALREADY_UNLOCKED) {
			pthread_mutex_lock(&s_lock);
			mask_set(s_unlocked_mask, id);
			mask_clear(s_queued_mask, id);
			pthread_mutex_unlock(&s_lock);
			const char *label = s_id_to_key[id];
			debugPrintf("KTNZ_TROPHY unlocked #%03d%s%s%s\n", id, label ? " (" : "", label ? label : "", label ? ")" : "");
		} else if (ret == KTNZ_ERR_PLATINUM_CANNOT_UNLOCK) {
			pthread_mutex_lock(&s_lock);
			mask_set(s_ignored_mask, id);
			mask_clear(s_queued_mask, id);
			pthread_mutex_unlock(&s_lock);
			debugPrintf("KTNZ_TROPHY #%03d is platinum (unlocked automatically)\n", id);
		} else {
			char msg[160];
			snprintf(msg, sizeof(msg), "unlock #%d failed: 0x%08X%s", id, (unsigned)ret, error_hint(ret));
			disable_trophies(msg);
			break;
		}
	}
	return NULL;
}

static void katana_trophies_unlock_id(int id) {
	if (!s_ready || s_disabled || s_stopping || id < 0 || id >= KTNZ_TROPHY_MAX)
		return;
	pthread_mutex_lock(&s_lock);
	if (s_ready && !s_disabled && !s_stopping &&
	    !mask_test(s_unlocked_mask, id) && !mask_test(s_queued_mask, id) && !mask_test(s_ignored_mask, id) &&
	    s_qcount < KTNZ_TROPHY_MAX) {
		mask_set(s_queued_mask, id);
		s_queue[s_qtail] = id;
		s_qtail = (s_qtail + 1) % KTNZ_TROPHY_MAX;
		s_qcount++;
		pthread_cond_signal(&s_cond);
	}
	pthread_mutex_unlock(&s_lock);
}

static void katana_trophies_unlock_key(const char *key) {
	if (!s_ready || s_disabled || !key || !key[0])
		return;
	for (int i = 0; i < s_map_count; i++) {
		if (!strcmp(s_map[i].key, key)) {
			katana_trophies_unlock_id(s_map[i].id);
			return;
		}
	}
	debugPrintf("KTNZ_TROPHY unknown achievement key: %s\n", key);
}

void katana_trophies_init(int cpu_mask) {
	s_worker_cpu_mask = cpu_mask;
	if (!trophies_cfg) {
		disable_trophies("trophies=0");
		return;
	}
	SceIoStat st;
	if (sceIoGetstat(KTNZ_TROPHY_MAP_PATH, &st) < 0) {
		// Drop-in loader2.bin or VPK built without trophies: stay quiet and disabled.
		s_disabled = 1;
		return;
	}
	if (!load_trophy_map(KTNZ_TROPHY_MAP_PATH)) {
		disable_trophies("invalid " KTNZ_TROPHY_MAP_PATH);
		return;
	}

	SceNpCommunicationId comm_id;
	if (!parse_comm_id(s_comm_id_str, &comm_id)) {
		disable_trophies("invalid np_comm_id");
		return;
	}

	int ret;
	if (sceSysmoduleIsLoaded(SCE_SYSMODULE_NP) != SCE_SYSMODULE_LOADED) {
		ret = sceSysmoduleLoadModule(SCE_SYSMODULE_NP);
		if (ret < 0) {
			char msg[96];
			snprintf(msg, sizeof(msg), "load SCE_SYSMODULE_NP failed: 0x%08X", (unsigned)ret);
			disable_trophies(msg);
			return;
		}
		s_loaded_np = 1;
	}
	if (sceSysmoduleIsLoaded(SCE_SYSMODULE_NP_TROPHY) != SCE_SYSMODULE_LOADED) {
		ret = sceSysmoduleLoadModule(SCE_SYSMODULE_NP_TROPHY);
		if (ret < 0) {
			teardown_np_resources();
			char msg[96];
			snprintf(msg, sizeof(msg), "load SCE_SYSMODULE_NP_TROPHY failed: 0x%08X", (unsigned)ret);
			disable_trophies(msg);
			return;
		}
		s_loaded_trophy = 1;
	}

	ret = sceNpInit(NULL, NULL);
	if (ret == 0) {
		s_np_inited = 1;
	} else if (ret != KTNZ_ERR_NP_ALREADY_INITED) {
		teardown_np_resources();
		char msg[128];
		snprintf(msg, sizeof(msg), "sceNpInit failed: 0x%08X", (unsigned)ret);
		disable_trophies(msg);
		return;
	}

	ret = sceNpTrophyInit(NULL);
	if (ret == 0) {
		s_trophy_inited = 1;
	} else if (ret != KTNZ_ERR_TROPHY_ALREADY_INITED) {
		teardown_np_resources();
		char msg[128];
		snprintf(msg, sizeof(msg), "sceNpTrophyInit failed: 0x%08X", (unsigned)ret);
		disable_trophies(msg);
		return;
	}

	uint8_t zero_sig[160];
	memset(zero_sig, 0, sizeof(zero_sig));
	ret = sceNpTrophyCreateContext(&s_ctx, (char *)&comm_id, (char *)zero_sig, 0);
	if (ret < 0) {
		s_ctx = KTNZ_TROPHY_INVALID_CTX;
		teardown_np_resources();
		char msg[160];
		snprintf(msg, sizeof(msg), "create context failed: 0x%08X%s", (unsigned)ret, error_hint(ret));
		disable_trophies(msg);
		return;
	}

	SceNpTrophySetupDialogParam setup_param;
	memset(&setup_param, 0, sizeof(setup_param));
	_sceCommonDialogSetMagicNumber(&setup_param.commonParam);
	setup_param.sdkVersion = PSP2_SDK_VERSION;
	setup_param.context = s_ctx;
	setup_param.options = 0;

	ret = sceNpTrophySetupDialogInit(&setup_param);
	if (ret < 0) {
		teardown_np_resources();
		char msg[160];
		snprintf(msg, sizeof(msg), "setup dialog init failed: 0x%08X%s", (unsigned)ret, error_hint(ret));
		disable_trophies(msg);
		return;
	}

	debugPrintf("KTNZ_TROPHY setup started (%s, %d mapped)\n", s_comm_id_str, s_map_count);
	while (sceNpTrophySetupDialogGetStatus() == SCE_COMMON_DIALOG_STATUS_RUNNING) {
		glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		vglSwapBuffers(GL_TRUE);
	}

	SceNpTrophySetupDialogResult result;
	memset(&result, 0, sizeof(result));
	int res_ret = sceNpTrophySetupDialogGetResult(&result);
	int term_ret = sceNpTrophySetupDialogTerm();
	// SceCommonDialog resets controller sampling mode to digital on close (same workaround as dialog.c).
	sceCtrlSetSamplingModeExt(SCE_CTRL_MODE_ANALOG_WIDE);
	sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
	if (res_ret < 0 || term_ret < 0 || result.result != SCE_COMMON_DIALOG_RESULT_OK) {
		int code = res_ret < 0 ? res_ret : (result.result < 0 ? result.result : term_ret);
		teardown_np_resources();
		char msg[160];
		snprintf(msg, sizeof(msg), "setup failed: 0x%08X%s", (unsigned)code, error_hint(code));
		disable_trophies(msg);
		return;
	}

	// Seed already-unlocked trophies so save loads / room starts do not re-toast.
	memset(s_unlocked_mask, 0, sizeof(s_unlocked_mask));
	memset(s_queued_mask, 0, sizeof(s_queued_mask));
	memset(s_ignored_mask, 0, sizeof(s_ignored_mask));
	int handle = KTNZ_TROPHY_INVALID_HANDLE;
	ret = sceNpTrophyCreateHandle(&handle);
	if (ret >= 0) {
		SceNpTrophyUnlockState state;
		memset(&state, 0, sizeof(state));
		uint32_t dummy = 0;
		ret = sceNpTrophyGetTrophyUnlockState(s_ctx, handle, &state, &dummy);
		sceNpTrophyDestroyHandle(handle);
		if (ret >= 0)
			memcpy(s_unlocked_mask, state.unk, sizeof(s_unlocked_mask));
	}
	if (ret < 0) {
		teardown_np_resources();
		char msg[160];
		snprintf(msg, sizeof(msg), "mask read failed: 0x%08X%s", (unsigned)ret, error_hint(ret));
		disable_trophies(msg);
		return;
	}

	int seeded = 0;
	for (int id = 0; id < KTNZ_TROPHY_MAX; id++)
		if (mask_test(s_unlocked_mask, id))
			seeded++;

	s_ready = 1;
	if (pthread_create(&s_worker, NULL, trophy_worker_main, NULL) != 0) {
		s_ready = 0;
		teardown_np_resources();
		disable_trophies("worker thread creation failed");
		return;
	}
	s_worker_started = 1;
	debugPrintf("KTNZ_TROPHY ready (%s, %d already unlocked)\n", s_comm_id_str, seeded);
}

void katana_trophies_term(void) {
	pthread_mutex_lock(&s_lock);
	s_stopping = 1;
	s_ready = 0;
	int inflight = s_inflight_handle;
	if (inflight != KTNZ_TROPHY_INVALID_HANDLE)
		sceNpTrophyAbortHandle(inflight);
	pthread_cond_broadcast(&s_cond);
	pthread_mutex_unlock(&s_lock);

	if (s_worker_started) {
		pthread_join(s_worker, NULL);
		s_worker_started = 0;
	}
	teardown_np_resources();
}

// ---------------------------------------------------------------- Game hooks (Katana ZERO Netflix Android 1.1.10)

typedef void (*yy_get_value_fn)(const gml_rvalue *target, int var, int index, gml_rvalue *out, int a, int b);
typedef int (*yy_bool_fn)(const gml_rvalue *v);
typedef void (*yy_free_fn)(gml_rvalue *v);

static gml_script_fn orig_trigger_steam_achievement;
static event_func orig_miscmaster_other4;
static event_func orig_bunker_basic_step;

static int *var_level_unlocked;
static int *var_secret;
static int *var_step;
static int *var_invincible;
static int *var_on_fire;
static yy_get_value_fn yy_get_value;
static yy_bool_fn yy_bool;
static yy_free_fn yy_free;

static const char *rvalue_cstr(const gml_rvalue *v) {
	if (!v || (v->kind & 0x00FFFFFFu) != VALUE_STRING)
		return NULL;
	const char *const *ref = NULL;
	memcpy(&ref, &v->val, sizeof(ref));
	return ref ? *ref : NULL;
}

static int rvalue_gt_half(const gml_rvalue *v) {
	if (!v)
		return 0;
	uint32_t kind = v->kind & 0x00FFFFFFu;
	if (kind == VALUE_REAL || kind == VALUE_BOOL)
		return v->val > 0.5;
	if (kind == VALUE_INT32) {
		int32_t iv = 0;
		memcpy(&iv, &v->val, sizeof(iv));
		return iv > 0;
	}
	if (kind == VALUE_INT64) {
		int64_t lv = 0;
		memcpy(&lv, &v->val, sizeof(lv));
		return lv > 0;
	}
	return 0;
}

static void *hook_trigger_steam_achievement(void *self, void *other, void *result, int argc, void **args) {
	if (argc >= 1 && args && args[0]) {
		const char *key = rvalue_cstr((const gml_rvalue *)args[0]);
		if (key)
			katana_trophies_unlock_key(key);
	}
	return orig_trigger_steam_achievement(self, other, result, argc, args);
}

static void hook_miscmaster_other4(void *self, void *other) {
	orig_miscmaster_other4(self, other);
	if (!s_ready || s_disabled)
		return;

	// Restore PC obj_miscmaster_Other_4 L82: global.level_unlocked > 8 -> ACH_BEAT_DRAGON
	if (var_level_unlocked && global_real(var_level_unlocked, 0.0) > 8.0)
		katana_trophies_unlock_key("ACH_BEAT_DRAGON");

	// Restore PC obj_miscmaster_Other_4 L88-L95: global.secret[0,1,3,4,5] -> ACH_SECRET_* & ACH_ALL_SECRETS
	gml_rvalue *sec = (var_secret && global_obj_ptr && *global_obj_ptr) ? gml_vget(*global_obj_ptr, var_secret[1]) : NULL;
	if (sec && (sec->kind & 0x00FFFFFFu) == VALUE_ARRAY) {
		uint8_t *arr = NULL;
		memcpy(&arr, &sec->val, sizeof(arr));
		if (arr) {
			gml_rvalue *elems = NULL;
			int len = 0;
			memcpy(&elems, arr + 4, sizeof(elems));
			memcpy(&len, arr + 0x1c, sizeof(len));
			if (elems && len > 5) {
				static const int key_idx[5] = { 0, 1, 3, 4, 5 };
				static const char *const key_ach[5] = {
					"ACH_SECRET_0", "ACH_SECRET_1", "ACH_SECRET_3", "ACH_SECRET_4", "ACH_SECRET_5"
				};
				int all = 1;
				for (int i = 0; i < 5; i++) {
					if (rvalue_gt_half(&elems[key_idx[i]]))
						katana_trophies_unlock_key(key_ach[i]);
					else
						all = 0;
				}
				if (all)
					katana_trophies_unlock_key("ACH_ALL_SECRETS");
			}
		}
	}
}

static void hook_bunker_basic_step(void *self, void *other) {
	gml_rvalue *sv = var_step ? instance_var(self, var_step) : NULL;
	int is_step6 = sv && (sv->kind & 0x00FFFFFFu) == VALUE_REAL && sv->val == 6.0;
	orig_bunker_basic_step(self, other);
	if (!is_step6 || !s_ready || s_disabled || !var_invincible || !var_on_fire || !yy_get_value || !yy_bool)
		return;

	// Restore PC obj_cutscene_bunker_basic_Step_0 L104: step == 6 && obj_player.invincible && obj_player.on_fire
	gml_rvalue obj_player = { 0, 0, VALUE_REF };
	uint32_t ref_lo = 745u;       // obj_player asset index on Android (0x2e9)
	uint32_t ref_hi = 0x01000000u;
	memcpy((uint8_t *)&obj_player.val, &ref_lo, 4);
	memcpy((uint8_t *)&obj_player.val + 4, &ref_hi, 4);

	gml_rvalue inv = { 0, 0, VALUE_UNDEFINED };
	yy_get_value(&obj_player, var_invincible[1], (int)0x80000000u, &inv, 0, 0);
	int inv_on = yy_bool(&inv);
	if (yy_free && ((1u << (inv.kind & 31u)) & 0x46u))
		yy_free(&inv);
	if (!inv_on)
		return;

	gml_rvalue fire = { 0, 0, VALUE_UNDEFINED };
	yy_get_value(&obj_player, var_on_fire[1], (int)0x80000000u, &fire, 0, 0);
	int fire_on = yy_bool(&fire);
	if (yy_free && ((1u << (fire.kind & 31u)) & 0x46u))
		yy_free(&fire);
	if (fire_on)
		katana_trophies_unlock_key("ACH_FUNNY_PRANK");
}

void katana_trophies_install(gml_func_entry *table) {
	if (!s_ready || s_disabled)
		return;

	uintptr_t trig = so_symbol(&yoyoloader_mod, "_Z36gml_Script_trigger_steam_achievementP9CInstanceS0_R8YYRValueiPPS1_");
	if (trig)
		orig_trigger_steam_achievement = (gml_script_fn)entry_hook(trig, (void *)hook_trigger_steam_achievement);

	var_level_unlocked = (int *)so_symbol(&yoyoloader_mod, "g_VAR_level_unlocked");
	var_secret = (int *)so_symbol(&yoyoloader_mod, "g_VAR_secret");
	if (table && (var_level_unlocked || var_secret))
		orig_miscmaster_other4 = gml_replace(table, "gml_Object_obj_miscmaster_Other_4", hook_miscmaster_other4);

	var_step = (int *)so_symbol(&yoyoloader_mod, "g_VAR_step");
	var_invincible = (int *)so_symbol(&yoyoloader_mod, "g_VAR_invincible");
	var_on_fire = (int *)so_symbol(&yoyoloader_mod, "g_VAR_on_fire");
	yy_get_value = (yy_get_value_fn)so_symbol(&yoyoloader_mod, "_Z23YYGML_Variable_GetValueRK8YYRValueiiP6RValuebb");
	yy_bool = (yy_bool_fn)so_symbol(&yoyoloader_mod, "_Z11BOOL_RValuePK6RValue");
	yy_free = (yy_free_fn)so_symbol(&yoyoloader_mod, "_Z16FREE_RValue__PreP6RValue");
	if (table && var_step && var_invincible && var_on_fire && yy_get_value && yy_bool)
		orig_bunker_basic_step = gml_replace(table, "gml_Object_obj_cutscene_bunker_basic_Step_0", hook_bunker_basic_step);

	debugPrintf("KTNZ_TROPHY hooks: trigger=%d miscmaster=%d bunker_prank=%d\n",
		orig_trigger_steam_achievement != NULL,
		orig_miscmaster_other4 != NULL,
		orig_bunker_basic_step != NULL);
}
