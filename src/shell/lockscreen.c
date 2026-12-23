#include "infiniland/lockscreen.h"
#include "infiniland/background.h"
#include "infiniland/config.h"
#include "infiniland/font.h"
#include "infiniland/launcher.h"
#include "infiniland/osk.h"
#include "infiniland/output.h"
#include "infiniland/overview.h"
#include "infiniland/render.h"
#include "infiniland/server.h"
#include "infiniland/system.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <pthread.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/util/log.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#define LOCK_MAX_TOUCH_FAILS 5
#define LOCK_MIN_CODE_LEN    4
#define LOCK_MAX_CODE_LEN    12
#define LOCK_SWIPE_THRESH    42.0
#define LOCK_CLEAR_MS        2600
#define LOCK_FLASH_MS        320

/* ---- Minimal standalone SHA-256 (zero OpenSSL dependency) ---- */

static const uint32_t K256[64] = {
	0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
	0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
	0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
	0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
	0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
	0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
	0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
	0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
	0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
	0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
	0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
	0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
	0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
	0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
	0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
	0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

static inline uint32_t rotr32(uint32_t x, int n)
{
	return (x >> n) | (x << (32 - n));
}

struct sha256_ctx {
	uint32_t h[8];
	uint64_t len;
	uint8_t buf[64];
	size_t bidx;
};

static void sha256_block(struct sha256_ctx *ctx, const uint8_t blk[64])
{
	uint32_t w[64];
	for (int i = 0; i < 16; i++) {
		w[i] = ((uint32_t)blk[i * 4] << 24) |
		       ((uint32_t)blk[i * 4 + 1] << 16) |
		       ((uint32_t)blk[i * 4 + 2] << 8) |
		       ((uint32_t)blk[i * 4 + 3]);
	}
	for (int i = 16; i < 64; i++) {
		uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
		uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	uint32_t a = ctx->h[0], b = ctx->h[1], c = ctx->h[2], d = ctx->h[3];
	uint32_t e = ctx->h[4], f = ctx->h[5], g = ctx->h[6], h = ctx->h[7];
	for (int i = 0; i < 64; i++) {
		uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
		uint32_t ch = (e & f) ^ ((~e) & g);
		uint32_t t1 = h + S1 + ch + K256[i] + w[i];
		uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
		uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
		uint32_t t2 = S0 + maj;
		h = g; g = f; f = e; e = d + t1;
		d = c; c = b; b = a; a = t1 + t2;
	}
	ctx->h[0] += a; ctx->h[1] += b; ctx->h[2] += c; ctx->h[3] += d;
	ctx->h[4] += e; ctx->h[5] += f; ctx->h[6] += g; ctx->h[7] += h;
}

static void sha256_init(struct sha256_ctx *ctx)
{
	ctx->h[0] = 0x6a09e667u; ctx->h[1] = 0xbb67ae85u;
	ctx->h[2] = 0x3c6ef372u; ctx->h[3] = 0xa54ff53au;
	ctx->h[4] = 0x510e527fu; ctx->h[5] = 0x9b05688cu;
	ctx->h[6] = 0x1f83d9abu; ctx->h[7] = 0x5be0cd19u;
	ctx->len = 0;
	ctx->bidx = 0;
}

static void sha256_update(struct sha256_ctx *ctx, const void *data, size_t n)
{
	const uint8_t *p = data;
	ctx->len += n;
	while (n > 0) {
		size_t take = 64 - ctx->bidx;
		if (take > n) take = n;
		memcpy(ctx->buf + ctx->bidx, p, take);
		ctx->bidx += take;
		p += take;
		n -= take;
		if (ctx->bidx == 64) {
			sha256_block(ctx, ctx->buf);
			ctx->bidx = 0;
		}
	}
}

static void sha256_final(struct sha256_ctx *ctx, uint8_t out[32])
{
	uint64_t bits = ctx->len * 8;
	ctx->buf[ctx->bidx++] = 0x80;
	if (ctx->bidx > 56) {
		memset(ctx->buf + ctx->bidx, 0, 64 - ctx->bidx);
		sha256_block(ctx, ctx->buf);
		ctx->bidx = 0;
	}
	memset(ctx->buf + ctx->bidx, 0, 56 - ctx->bidx);
	for (int i = 0; i < 8; i++) {
		ctx->buf[56 + i] = (uint8_t)(bits >> (56 - i * 8));
	}
	sha256_block(ctx, ctx->buf);
	for (int i = 0; i < 8; i++) {
		out[i * 4]     = (uint8_t)(ctx->h[i] >> 24);
		out[i * 4 + 1] = (uint8_t)(ctx->h[i] >> 16);
		out[i * 4 + 2] = (uint8_t)(ctx->h[i] >> 8);
		out[i * 4 + 3] = (uint8_t)(ctx->h[i]);
	}
}

static void hex_encode(const uint8_t *in, size_t n, char *out)
{
	static const char hex[] = "0123456789abcdef";
	for (size_t i = 0; i < n; i++) {
		out[i * 2] = hex[(in[i] >> 4) & 0xF];
		out[i * 2 + 1] = hex[in[i] & 0xF];
	}
	out[n * 2] = '\0';
}

static void compute_salted_hash(const char *salt, const char *secret, char out_hex[65])
{
	/* Stretch with 4096 SHA-256 rounds so offline brute-force is slower */
	uint8_t digest[32];
	struct sha256_ctx ctx;
	sha256_init(&ctx);
	sha256_update(&ctx, salt, strlen(salt));
	sha256_update(&ctx, ":", 1);
	sha256_update(&ctx, secret, strlen(secret));
	sha256_final(&ctx, digest);
	for (int r = 0; r < 4096; r++) {
		sha256_init(&ctx);
		sha256_update(&ctx, digest, sizeof(digest));
		sha256_update(&ctx, salt, strlen(salt));
		sha256_final(&ctx, digest);
	}
	hex_encode(digest, sizeof(digest), out_hex);
}

static bool consttime_eq(const char *a, const char *b)
{
	size_t la = strlen(a), lb = strlen(b);
	if (la != lb) return false;
	uint8_t diff = 0;
	for (size_t i = 0; i < la; i++) {
		diff |= (uint8_t)(a[i] ^ b[i]);
	}
	return diff == 0;
}

static void random_salt(char out_hex[33])
{
	uint8_t raw[16] = {0};
	int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		ssize_t got = read(fd, raw, sizeof(raw));
		(void)got;
		close(fd);
	} else {
		struct timespec ts;
		clock_gettime(CLOCK_MONOTONIC, &ts);
		uint64_t v = (uint64_t)ts.tv_nsec ^ ((uint64_t)ts.tv_sec << 20);
		memcpy(raw, &v, 8);
	}
	hex_encode(raw, sizeof(raw), out_hex);
}

static void secure_wipe(void *p, size_t n)
{
	volatile unsigned char *vp = p;
	while (n--) *vp++ = 0;
}

static int64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ---- Secret persistence (~/.config/infiniland/lock.secrets, mode 0600) ---- */

static bool secrets_path(char *out, size_t sz)
{
	const char *xdg = getenv("XDG_CONFIG_HOME");
	const char *home = getenv("HOME");
	if (xdg && xdg[0]) {
		snprintf(out, sz, "%s/infiniland/lock.secrets", xdg);
		return true;
	}
	if (home && home[0]) {
		snprintf(out, sz, "%s/.config/infiniland/lock.secrets", home);
		return true;
	}
	return false;
}

void il_lockscreen_reload_secrets(struct il_lockscreen *ls)
{
	ls->has_swipe = false;
	ls->swipe_target_len = 0;
	ls->swipe_salt[0] = '\0';
	ls->swipe_hash[0] = '\0';
	ls->has_knock = false;
	ls->knock_target_len = 0;
	ls->knock_salt[0] = '\0';
	ls->knock_hash[0] = '\0';

	char path[600];
	if (!secrets_path(path, sizeof(path))) {
		return;
	}
	FILE *fp = fopen(path, "re");
	if (!fp) {
		return;
	}
	char line[256];
	while (fgets(line, sizeof(line), fp)) {
		char *nl = strpbrk(line, "\r\n");
		if (nl) *nl = '\0';
		if (strncmp(line, "swipe_len=", 10) == 0) {
			ls->swipe_target_len = atoi(line + 10);
		} else if (strncmp(line, "swipe_salt=", 11) == 0) {
			snprintf(ls->swipe_salt, sizeof(ls->swipe_salt), "%s", line + 11);
		} else if (strncmp(line, "swipe_hash=", 11) == 0) {
			snprintf(ls->swipe_hash, sizeof(ls->swipe_hash), "%s", line + 11);
		} else if (strncmp(line, "knock_len=", 10) == 0) {
			ls->knock_target_len = atoi(line + 10);
		} else if (strncmp(line, "knock_salt=", 11) == 0) {
			snprintf(ls->knock_salt, sizeof(ls->knock_salt), "%s", line + 11);
		} else if (strncmp(line, "knock_hash=", 11) == 0) {
			snprintf(ls->knock_hash, sizeof(ls->knock_hash), "%s", line + 11);
		}
	}
	fclose(fp);
	if (ls->swipe_target_len >= LOCK_MIN_CODE_LEN &&
	    strlen(ls->swipe_salt) == 32 && strlen(ls->swipe_hash) == 64) {
		ls->has_swipe = true;
	}
	if (ls->knock_target_len >= LOCK_MIN_CODE_LEN &&
	    strlen(ls->knock_salt) == 32 && strlen(ls->knock_hash) == 64) {
		ls->has_knock = true;
	}
}

static void save_secrets(const struct il_lockscreen *ls)
{
	char path[600];
	if (!secrets_path(path, sizeof(path))) {
		return;
	}
	char dir[600];
	snprintf(dir, sizeof(dir), "%s", path);
	char *slash = strrchr(dir, '/');
	if (slash) {
		*slash = '\0';
		mkdir(dir, 0700);
	}
	char tmp[620];
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0) {
		return;
	}
	FILE *fp = fdopen(fd, "w");
	if (!fp) {
		close(fd);
		unlink(tmp);
		return;
	}
	if (ls->has_swipe) {
		fprintf(fp, "swipe_len=%d\nswipe_salt=%s\nswipe_hash=%s\n",
				ls->swipe_target_len, ls->swipe_salt, ls->swipe_hash);
	}
	if (ls->has_knock) {
		fprintf(fp, "knock_len=%d\nknock_salt=%s\nknock_hash=%s\n",
				ls->knock_target_len, ls->knock_salt, ls->knock_hash);
	}
	if (fclose(fp) != 0) {
		unlink(tmp);
		return;
	}
	chmod(tmp, 0600);
	if (rename(tmp, path) != 0) {
		unlink(tmp);
	}
}

void il_lockscreen_clear_secrets(struct il_lockscreen *ls, int kind)
{
	if (kind == 0 || kind == 1) {
		ls->has_swipe = false;
		ls->swipe_target_len = 0;
		ls->swipe_salt[0] = '\0';
		ls->swipe_hash[0] = '\0';
	}
	if (kind == 0 || kind == 2) {
		ls->has_knock = false;
		ls->knock_target_len = 0;
		ls->knock_salt[0] = '\0';
		ls->knock_hash[0] = '\0';
	}
	save_secrets(ls);
}

/* ---- Runtime dlopen() PAM verification (no build-time libpam dep) ---- */

struct il_pam_message {
	int msg_style;
	const char *msg;
};

struct il_pam_response {
	char *resp;
	int resp_retcode;
};

struct il_pam_conv {
	int (*conv)(int num_msg, const struct il_pam_message **msg,
			struct il_pam_response **resp, void *appdata_ptr);
	void *appdata_ptr;
};

typedef void il_pam_handle_t;
typedef int (*fn_pam_start)(const char *, const char *,
		const struct il_pam_conv *, il_pam_handle_t **);
typedef int (*fn_pam_authenticate)(il_pam_handle_t *, int);
typedef int (*fn_pam_end)(il_pam_handle_t *, int);

static int pam_conv_cb(int num_msg, const struct il_pam_message **msg,
		struct il_pam_response **resp, void *appdata_ptr)
{
	const char *pw = appdata_ptr;
	if (num_msg <= 0 || !resp) {
		return 19; /* PAM_CONV_ERR */
	}
	struct il_pam_response *arr = calloc((size_t)num_msg, sizeof(*arr));
	if (!arr) {
		return 5; /* PAM_BUF_ERR */
	}
	for (int i = 0; i < num_msg; i++) {
		if (msg[i]->msg_style == 1 || msg[i]->msg_style == 2) {
			/* PAM_PROMPT_ECHO_OFF (1) / PAM_PROMPT_ECHO_ON (2) */
			arr[i].resp = strdup(pw ? pw : "");
			if (!arr[i].resp) {
				free(arr);
				return 5;
			}
		}
	}
	*resp = arr;
	return 0; /* PAM_SUCCESS */
}

struct pam_job {
	int pipe_w;
	char password[128];
};

static void *pam_worker_thread(void *arg)
{
	struct pam_job *job = arg;
	uint8_t result = 0; /* 0 = fail, 1 = ok, 2 = pam unavailable */

	static void *pam_lib = NULL;
	if (!pam_lib) {
		pam_lib = dlopen("libpam.so.0", RTLD_LAZY);
	}
	void *lib = pam_lib;
	if (!lib) {
		result = 2;
		goto done;
	}
	fn_pam_start p_start = (fn_pam_start)dlsym(lib, "pam_start");
	fn_pam_authenticate p_auth = (fn_pam_authenticate)dlsym(lib, "pam_authenticate");
	fn_pam_end p_end = (fn_pam_end)dlsym(lib, "pam_end");
	if (!p_start || !p_auth || !p_end) {
		result = 2;
		goto done;
	}

	const char *user = getenv("USER");
	if (!user || !user[0]) {
		result = 2;
		goto done;
	}

	struct il_pam_conv conv = {
		.conv = pam_conv_cb,
		.appdata_ptr = job->password,
	};
	il_pam_handle_t *pamh = NULL;
	int rc = p_start("login", user, &conv, &pamh);
	if (rc != 0 || !pamh) {
		rc = p_start("system-auth", user, &conv, &pamh);
	}
	if (rc == 0 && pamh) {
		rc = p_auth(pamh, 0);
		if (rc == 0) {
			result = 1;
		}
		p_end(pamh, rc);
	} else {
		result = 2;
	}

done:
	secure_wipe(job->password, sizeof(job->password));
	ssize_t w = write(job->pipe_w, &result, 1);
	(void)w;
	free(job);
	return NULL;
}

static int on_auth_pipe(int fd, uint32_t mask, void *data)
{
	(void)mask;
	struct il_lockscreen *ls = data;
	uint8_t res = 0;
	ssize_t n = read(fd, &res, 1);
	if (n <= 0) {
		return 0;
	}
	ls->auth_busy = false;
	if (res == 1) {
		il_lockscreen_unlock(ls->server);
		return 0;
	}
	if (res == 2) {
		snprintf(ls->status_msg, sizeof(ls->status_msg), "PAM unavailable on this system");
	} else {
		ls->fail_count++;
		snprintf(ls->status_msg, sizeof(ls->status_msg), "Incorrect password");
	}
	ls->status_is_err = true;
	secure_wipe(ls->pass_buf, sizeof(ls->pass_buf));
	ls->pass_len = 0;
	il_outputs_damage_all(ls->server);
	return 0;
}

static void submit_pam_password(struct il_lockscreen *ls)
{
	if (ls->auth_busy || ls->pass_len == 0) {
		return;
	}
	struct pam_job *job = calloc(1, sizeof(*job));
	if (!job) {
		return;
	}
	job->pipe_w = ls->auth_pipe_w;
	snprintf(job->password, sizeof(job->password), "%s", ls->pass_buf);
	secure_wipe(ls->pass_buf, sizeof(ls->pass_buf));
	ls->pass_len = 0;

	ls->auth_busy = true;
	snprintf(ls->status_msg, sizeof(ls->status_msg), "Checking password...");
	ls->status_is_err = false;
	il_outputs_damage_all(ls->server);

	pthread_t tid;
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	if (pthread_create(&tid, &attr, pam_worker_thread, job) != 0) {
		secure_wipe(job->password, sizeof(job->password));
		free(job);
		ls->auth_busy = false;
		snprintf(ls->status_msg, sizeof(ls->status_msg), "Auth thread failed");
		ls->status_is_err = true;
		il_outputs_damage_all(ls->server);
	}
	pthread_attr_destroy(&attr);
}

/* ---- Timers & buffer helpers ---- */

static void clear_touch_buffers(struct il_lockscreen *ls)
{
	ls->swipe_len = 0;
	ls->swipe_buf[0] = '\0';
	ls->knock_len = 0;
	ls->knock_buf[0] = '\0';
	if (ls->clear_timer) {
		wl_event_source_timer_update(ls->clear_timer, 0);
	}
}

static int on_clear_timer(void *data)
{
	struct il_lockscreen *ls = data;
	if (!ls->locked) {
		return 0;
	}
	if (!ls->enrolling && (ls->swipe_len > 0 || ls->knock_len > 0)) {
		clear_touch_buffers(ls);
		il_outputs_damage_all(ls->server);
	}
	return 0;
}

static int on_flash_timer(void *data)
{
	struct il_lockscreen *ls = data;
	ls->last_quad = -1;
	ls->last_dir = 0;
	if (ls->locked) {
		il_outputs_damage_all(ls->server);
	}
	return 0;
}

static void bump_clear_timer(struct il_lockscreen *ls)
{
	if (ls->clear_timer) {
		wl_event_source_timer_update(ls->clear_timer, LOCK_CLEAR_MS);
	}
}

static void trigger_flash(struct il_lockscreen *ls)
{
	ls->flash_until_ms = now_ms() + LOCK_FLASH_MS;
	if (ls->flash_timer) {
		wl_event_source_timer_update(ls->flash_timer, LOCK_FLASH_MS + 10);
	}
}

/* ---- Init / fini / lock / unlock ---- */

void il_lockscreen_init(struct il_lockscreen *ls, struct il_server *server)
{
	memset(ls, 0, sizeof(*ls));
	ls->server = server;
	ls->last_quad = -1;
	ls->auth_pipe_r = -1;
	ls->auth_pipe_w = -1;

	int fds[2];
	if (pipe(fds) == 0) {
		fcntl(fds[0], F_SETFL, O_NONBLOCK);
		fcntl(fds[0], F_SETFD, FD_CLOEXEC);
		fcntl(fds[1], F_SETFL, O_NONBLOCK);
		fcntl(fds[1], F_SETFD, FD_CLOEXEC);
		ls->auth_pipe_r = fds[0];
		ls->auth_pipe_w = fds[1];
		ls->auth_ev = wl_event_loop_add_fd(server->wl_event_loop,
				ls->auth_pipe_r, WL_EVENT_READABLE, on_auth_pipe, ls);
	}
	ls->clear_timer = wl_event_loop_add_timer(server->wl_event_loop, on_clear_timer, ls);
	ls->flash_timer = wl_event_loop_add_timer(server->wl_event_loop, on_flash_timer, ls);
	struct passwd *pw = getpwuid(getuid());
	snprintf(ls->username, sizeof(ls->username), "%s",
			(pw && pw->pw_name) ? pw->pw_name : (getenv("USER") ? getenv("USER") : "User"));
	il_lockscreen_reload_secrets(ls);
}

void il_lockscreen_fini(struct il_lockscreen *ls)
{
	secure_wipe(ls->pass_buf, sizeof(ls->pass_buf));
	if (ls->flash_timer) {
		wl_event_source_remove(ls->flash_timer);
		ls->flash_timer = NULL;
	}
	if (ls->clear_timer) {
		wl_event_source_remove(ls->clear_timer);
		ls->clear_timer = NULL;
	}
	if (ls->auth_ev) {
		wl_event_source_remove(ls->auth_ev);
		ls->auth_ev = NULL;
	}
	if (ls->auth_pipe_r >= 0) {
		close(ls->auth_pipe_r);
		ls->auth_pipe_r = -1;
	}
	if (ls->auth_pipe_w >= 0) {
		close(ls->auth_pipe_w);
		ls->auth_pipe_w = -1;
	}
}

static int effective_touch_kind(const struct il_lockscreen *ls)
{
	int m = ls->server->config.lock_method;
	if (m == IL_LOCK_METHOD_KNOCK) return 2;
	if (m == IL_LOCK_METHOD_SWIPE) return 1;
	return 0; /* password only */
}

void il_lockscreen_lock(struct il_server *server)
{
	struct il_lockscreen *ls = &server->lockscreen;
	il_lockscreen_reload_secrets(ls);

	/* Close all overlays & release client focus so nothing leaks */
	if (server->overview.active) {
		il_overview_close_restore(server);
	}
	il_launcher_close(server);
	il_power_panel_close(server);
	il_network_panel_close(server);
	il_bluetooth_panel_close(server);
	il_mixer_panel_close(server);
	il_osk_builtin_close(server);
	if (server->widgets.edit_mode) {
		il_widgets_set_edit_mode(server, false);
	}
	if (server->input.hw_key_repeat_timer) {
		wl_event_source_timer_update(server->input.hw_key_repeat_timer, 0);
	}
	server->input.cursor_mode = IL_CURSOR_PASSTHROUGH;
	server->input.grabbed_view = NULL;
	server->input.touch_mode = IL_TOUCH_IDLE;
	server->input.touch_grabbed_view = NULL;
	server->input.active_slider = IL_CTRL_NONE;
	server->input.edge_pan_mask = 0;
	if (server->seat) {
		wlr_seat_pointer_clear_focus(server->seat);
		wlr_seat_keyboard_clear_focus(server->seat);
	}

	ls->locked = true;
	ls->curtain_open = false;
	ls->enrolling = false;
	ls->enroll_kind = 0;
	ls->enroll_first[0] = '\0';
	ls->dragging = false;
	ls->drag_swiped = false;
	ls->last_quad = -1;
	ls->last_dir = 0;
	ls->status_msg[0] = '\0';
	ls->status_is_err = false;
	secure_wipe(ls->pass_buf, sizeof(ls->pass_buf));
	ls->pass_len = 0;
	clear_touch_buffers(ls);

	int kind = effective_touch_kind(ls);
	if (ls->must_password || kind == 0) {
		ls->view = IL_LOCK_VIEW_PASSWORD;
	} else {
		ls->view = IL_LOCK_VIEW_TOUCH;
	}
	il_outputs_damage_all(server);
}

void il_lockscreen_unlock(struct il_server *server)
{
	struct il_lockscreen *ls = &server->lockscreen;
	il_osk_builtin_close(server);
	ls->locked = false;
	ls->curtain_open = false;
	ls->enrolling = false;
	ls->enroll_kind = 0;
	ls->enroll_first[0] = '\0';
	ls->fail_count = 0;
	ls->must_password = false;
	ls->auth_busy = false;
	ls->status_msg[0] = '\0';
	ls->status_is_err = false;
	secure_wipe(ls->pass_buf, sizeof(ls->pass_buf));
	ls->pass_len = 0;
	clear_touch_buffers(ls);
	il_system_notify_activity(server, false);
	il_outputs_damage_all(server);
}

void il_lockscreen_start_enroll(struct il_server *server, int kind)
{
	struct il_lockscreen *ls = &server->lockscreen;
	if (!ls->locked) {
		il_lockscreen_lock(server);
	}
	ls->curtain_open = true;
	ls->view = IL_LOCK_VIEW_TOUCH;
	ls->enrolling = true;
	ls->enroll_kind = (kind == 2) ? 2 : 1;
	ls->enroll_first[0] = '\0';
	clear_touch_buffers(ls);
	snprintf(ls->status_msg, sizeof(ls->status_msg),
			(ls->enroll_kind == 2)
				? "Tap 4–10 quadrants, then tap OK"
				: "Swipe 4–10 directions, then tap OK");
	ls->status_is_err = false;
	il_outputs_damage_all(server);
}

/* ---- Geometry helpers ---- */

static void card_rect(int vp_w, int vp_h, double *cx, double *cy, double *cw, double *ch)
{
	double w = fmin(420.0, (double)vp_w - 40.0);
	double h = fmin(300.0, (double)vp_h - 100.0);
	*cw = w;
	*ch = h;
	*cx = ((double)vp_w - w) * 0.5;
	*cy = fmax(24.0, ((double)vp_h - h) * 0.5 + 50.0);
}

static bool hit_rect(double sx, double sy, double rx, double ry, double rw, double rh)
{
	return sx >= rx && sx <= rx + rw && sy >= ry && sy <= ry + rh;
}

/* ---- Verify / enroll logic ---- */

static void finish_enroll_step(struct il_lockscreen *ls)
{
	const char *buf = (ls->enroll_kind == 2) ? ls->knock_buf : ls->swipe_buf;
	int len = (ls->enroll_kind == 2) ? ls->knock_len : ls->swipe_len;
	if (len < LOCK_MIN_CODE_LEN) {
		snprintf(ls->status_msg, sizeof(ls->status_msg),
				"Need at least %d steps", LOCK_MIN_CODE_LEN);
		ls->status_is_err = true;
		clear_touch_buffers(ls);
		return;
	}
	if (ls->enroll_first[0] == '\0') {
		snprintf(ls->enroll_first, sizeof(ls->enroll_first), "%s", buf);
		clear_touch_buffers(ls);
		snprintf(ls->status_msg, sizeof(ls->status_msg), "Repeat sequence to confirm");
		ls->status_is_err = false;
		return;
	}
	if (strcmp(ls->enroll_first, buf) != 0) {
		ls->enroll_first[0] = '\0';
		clear_touch_buffers(ls);
		snprintf(ls->status_msg, sizeof(ls->status_msg), "Did not match — try again");
		ls->status_is_err = true;
		return;
	}

	/* Confirmed — save salted hash */
	if (ls->enroll_kind == 2) {
		random_salt(ls->knock_salt);
		compute_salted_hash(ls->knock_salt, buf, ls->knock_hash);
		ls->knock_target_len = len;
		ls->has_knock = true;
		ls->server->config.lock_method = IL_LOCK_METHOD_KNOCK;
	} else {
		random_salt(ls->swipe_salt);
		compute_salted_hash(ls->swipe_salt, buf, ls->swipe_hash);
		ls->swipe_target_len = len;
		ls->has_swipe = true;
		ls->server->config.lock_method = IL_LOCK_METHOD_SWIPE;
	}
	save_secrets(ls);
	il_config_save(&ls->server->config);
	ls->enrolling = false;
	ls->enroll_kind = 0;
	ls->enroll_first[0] = '\0';
	clear_touch_buffers(ls);
	snprintf(ls->status_msg, sizeof(ls->status_msg), "Code saved! Enter it to unlock");
	ls->status_is_err = false;
}

static void verify_touch_code(struct il_lockscreen *ls, int kind)
{
	const char *buf = (kind == 2) ? ls->knock_buf : ls->swipe_buf;
	const char *salt = (kind == 2) ? ls->knock_salt : ls->swipe_salt;
	const char *expected = (kind == 2) ? ls->knock_hash : ls->swipe_hash;
	bool has = (kind == 2) ? ls->has_knock : ls->has_swipe;
	if (!has) {
		clear_touch_buffers(ls);
		return;
	}
	char got[65];
	compute_salted_hash(salt, buf, got);
	if (consttime_eq(got, expected)) {
		il_lockscreen_unlock(ls->server);
		return;
	}
	ls->fail_count++;
	clear_touch_buffers(ls);
	if (ls->fail_count >= LOCK_MAX_TOUCH_FAILS) {
		ls->must_password = true;
		ls->view = IL_LOCK_VIEW_PASSWORD;
		snprintf(ls->status_msg, sizeof(ls->status_msg),
				"Too many attempts — enter password");
	} else {
		snprintf(ls->status_msg, sizeof(ls->status_msg),
				"Wrong code (%d/%d)", ls->fail_count, LOCK_MAX_TOUCH_FAILS);
	}
	ls->status_is_err = true;
}

static void push_swipe_dir(struct il_lockscreen *ls, char dir)
{
	if (ls->swipe_len >= LOCK_MAX_CODE_LEN) {
		return;
	}
	ls->swipe_buf[ls->swipe_len++] = dir;
	ls->swipe_buf[ls->swipe_len] = '\0';
	ls->last_dir = dir;
	trigger_flash(ls);
	if (!ls->enrolling && ls->has_swipe && ls->swipe_len == ls->swipe_target_len) {
		verify_touch_code(ls, 1);
	} else {
		bump_clear_timer(ls);
	}
	il_outputs_damage_all(ls->server);
}

static void push_knock_quad(struct il_lockscreen *ls, int quad)
{
	if (ls->knock_len >= LOCK_MAX_CODE_LEN) {
		return;
	}
	ls->knock_buf[ls->knock_len++] = (char)('0' + quad);
	ls->knock_buf[ls->knock_len] = '\0';
	ls->last_quad = quad;
	trigger_flash(ls);
	if (!ls->enrolling && ls->has_knock && ls->knock_len == ls->knock_target_len) {
		verify_touch_code(ls, 2);
	} else {
		bump_clear_timer(ls);
	}
	il_outputs_damage_all(ls->server);
}

/* ---- Keyboard & OSK handlers ---- */

bool il_lockscreen_handle_key(struct il_server *server, uint32_t linux_keycode,
		uint32_t keysym, const char *utf8, size_t utf8_len)
{
	struct il_lockscreen *ls = &server->lockscreen;
	if (!ls->locked) {
		return false;
	}
	if (ls->enrolling) {
		/* Ignore stray keystrokes while enrolling a touch unlock code */
		return true;
	}
	if (!ls->curtain_open) {
		ls->curtain_open = true;
	}
	ls->view = IL_LOCK_VIEW_PASSWORD;

	if (linux_keycode == KEY_ESC || keysym == XKB_KEY_Escape) {
		secure_wipe(ls->pass_buf, sizeof(ls->pass_buf));
		ls->pass_len = 0;
		ls->status_msg[0] = '\0';
		ls->status_is_err = false;
		il_outputs_damage_all(server);
		return true;
	}
	if (linux_keycode == KEY_BACKSPACE || keysym == XKB_KEY_BackSpace) {
		while (ls->pass_len > 0 && ((unsigned char)ls->pass_buf[ls->pass_len - 1] & 0xC0) == 0x80) {
			ls->pass_len--;
		}
		if (ls->pass_len > 0) {
			ls->pass_len--;
		}
		ls->pass_buf[ls->pass_len] = '\0';
		il_outputs_damage_all(server);
		return true;
	}
	if (linux_keycode == KEY_ENTER || linux_keycode == KEY_KPENTER ||
	    keysym == XKB_KEY_Return || keysym == XKB_KEY_KP_Enter) {
		submit_pam_password(ls);
		return true;
	}
	if (utf8 && utf8_len > 0 && (unsigned char)utf8[0] >= 0x20) {
		if (ls->pass_len + utf8_len < sizeof(ls->pass_buf) - 1) {
			memcpy(ls->pass_buf + ls->pass_len, utf8, utf8_len);
			ls->pass_len += utf8_len;
			ls->pass_buf[ls->pass_len] = '\0';
			ls->status_msg[0] = '\0';
			ls->status_is_err = false;
			il_outputs_damage_all(server);
		}
	}
	return true;
}

void il_lockscreen_handle_osk_key(struct il_server *server, const char *label,
		uint32_t linux_keycode)
{
	if (linux_keycode == KEY_SPACE) {
		il_lockscreen_handle_key(server, linux_keycode, 0, " ", 1);
		return;
	}
	if (linux_keycode == KEY_BACKSPACE || linux_keycode == KEY_ENTER ||
	    linux_keycode == KEY_ESC) {
		il_lockscreen_handle_key(server, linux_keycode, 0, NULL, 0);
		return;
	}
	if (label && label[0]) {
		il_lockscreen_handle_key(server, linux_keycode, 0, label, strlen(label));
	}
}

/* ---- Touch handlers ---- */

void il_lockscreen_handle_touch_down(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy)
{
	struct il_lockscreen *ls = &server->lockscreen;
	(void)vp_w; (void)vp_h;
	ls->dragging = true;
	ls->drag_swiped = false;
	ls->drag_x0 = ls->drag_cur_x = sx;
	ls->drag_y0 = ls->drag_cur_y = sy;
}

void il_lockscreen_handle_touch_motion(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy)
{
	struct il_lockscreen *ls = &server->lockscreen;
	if (!ls->dragging) {
		return;
	}
	ls->drag_cur_x = sx;
	ls->drag_cur_y = sy;

	double dx = sx - ls->drag_x0;
	double dy = sy - ls->drag_y0;
	if (!ls->curtain_open) {
		if (dy < -70.0) {
			ls->curtain_open = true;
			ls->drag_swiped = true;
			il_outputs_damage_all(server);
		}
		return;
	}

	int active_kind = ls->enrolling ? ls->enroll_kind : effective_touch_kind(ls);
	if (ls->view == IL_LOCK_VIEW_TOUCH && active_kind == 1 && !ls->drag_swiped) {
		if (hypot(dx, dy) >= LOCK_SWIPE_THRESH) {
			char dir = (fabs(dx) >= fabs(dy))
				? (dx > 0.0 ? 'R' : 'L')
				: (dy > 0.0 ? 'D' : 'U');
			ls->drag_swiped = true;
			bool has = ls->enrolling || ls->has_swipe;
			if (has) {
				push_swipe_dir(ls, dir);
			}
		}
	}
	(void)vp_w; (void)vp_h;
}

void il_lockscreen_handle_touch_up(struct il_server *server, int vp_w, int vp_h,
		double sx, double sy)
{
	struct il_lockscreen *ls = &server->lockscreen;
	if (!ls->dragging) {
		return;
	}
	ls->dragging = false;
	bool was_swipe = ls->drag_swiped;
	ls->drag_swiped = false;

	if (!ls->curtain_open) {
		/* Tap anywhere on clock curtain to reveal unlock screen */
		ls->curtain_open = true;
		il_outputs_damage_all(server);
		return;
	}
	if (was_swipe) {
		return;
	}

	int active_kind = ls->enrolling ? ls->enroll_kind : effective_touch_kind(ls);

	/* Bottom mode-switch pills (Password / Touch / OSK / Set Code / OK / Clear) */
	double btn_h = 40.0;
	double btn_y = (double)vp_h - 62.0;

	if (ls->view == IL_LOCK_VIEW_PASSWORD) {
		double cx, cy, cw, ch;
		card_rect(vp_w, vp_h, &cx, &cy, &cw, &ch);
		/* Unlock button inside card */
		if (hit_rect(sx, sy, cx + 22.0, cy + 168.0, cw - 44.0, 44.0)) {
			submit_pam_password(ls);
			return;
		}
		/* OSK toggle pill */
		double osk_w = 110.0, sw_w = 136.0;
		double row_x = ((double)vp_w - (osk_w + 12.0 + (active_kind > 0 && !ls->must_password ? sw_w : 0.0))) * 0.5;
		if (hit_rect(sx, sy, row_x, btn_y, osk_w, btn_h)) {
			il_osk_builtin_toggle(server);
			return;
		}
		if (active_kind > 0 && !ls->must_password &&
		    hit_rect(sx, sy, row_x + osk_w + 12.0, btn_y, sw_w, btn_h)) {
			il_osk_builtin_close(server);
			ls->view = IL_LOCK_VIEW_TOUCH;
			ls->status_msg[0] = '\0';
			ls->status_is_err = false;
			il_outputs_damage_all(server);
			return;
		}
		return;
	}

	/* Touch view controls */
	if (ls->enrolling) {
		double total_w = 100.0 + 10.0 + 100.0 + 10.0 + 100.0;
		double rx = ((double)vp_w - total_w) * 0.5;
		if (hit_rect(sx, sy, rx, btn_y, 100.0, btn_h)) {
			ls->enrolling = false;
			ls->enroll_first[0] = '\0';
			clear_touch_buffers(ls);
			ls->status_msg[0] = '\0';
			il_outputs_damage_all(server);
			return;
		}
		if (hit_rect(sx, sy, rx + 110.0, btn_y, 100.0, btn_h)) {
			clear_touch_buffers(ls);
			il_outputs_damage_all(server);
			return;
		}
		if (hit_rect(sx, sy, rx + 220.0, btn_y, 100.0, btn_h)) {
			finish_enroll_step(ls);
			il_outputs_damage_all(server);
			return;
		}
	} else {
		bool has_code = (active_kind == 2) ? ls->has_knock : ls->has_swipe;
		if (!has_code) {
			double pw_w = 156.0;
			double rx = ((double)vp_w - pw_w) * 0.5;
			if (hit_rect(sx, sy, rx, btn_y, pw_w, btn_h)) {
				ls->view = IL_LOCK_VIEW_PASSWORD;
				il_outputs_damage_all(server);
				return;
			}
			return;
		}
		double pw_w = 132.0, clr_w = 96.0;
		double total_w = clr_w + 12.0 + pw_w;
		double rx = ((double)vp_w - total_w) * 0.5;
		if (hit_rect(sx, sy, rx, btn_y, clr_w, btn_h)) {
			clear_touch_buffers(ls);
			ls->status_msg[0] = '\0';
			il_outputs_damage_all(server);
			return;
		}
		if (hit_rect(sx, sy, rx + clr_w + 12.0, btn_y, pw_w, btn_h)) {
			ls->view = IL_LOCK_VIEW_PASSWORD;
			ls->status_msg[0] = '\0';
			il_outputs_damage_all(server);
			return;
		}
	}

	/* Knock code 2x2 blind quadrant tap */
	if (active_kind == 2 && (ls->enrolling || ls->has_knock)) {
		int q = (sy >= (double)vp_h * 0.5 ? 2 : 0) + (sx >= (double)vp_w * 0.5 ? 1 : 0);
		push_knock_quad(ls, q);
	}
}

/* ---- Rendering ---- */

static void draw_centered_text(struct wlr_render_pass *pass, struct wlr_output *out,
		const char *txt, double y, double fpx, double max_w, bool bold,
		struct wlr_render_color col)
{
	double tw = il_font_measure_width(txt, fpx);
	int vp_w = 1280, vp_h = 800;
	struct il_output *il_out = out->data;
	il_output_logical_size(il_out, &vp_w, &vp_h);
	double x = ((double)vp_w - fmin(tw, max_w)) * 0.5;
	if (bold) {
		il_font_draw_bold(pass, out, txt, x, y, fpx, max_w, col);
	} else {
		il_font_draw(pass, out, txt, x, y, fpx, max_w, col);
	}
}

static void draw_action_pill(struct wlr_render_pass *pass, struct wlr_output *out,
		double x, double y, double w, double h, const char *lbl,
		const struct il_theme *th, bool primary)
{
	double r = fmin(10.0, h * 0.45);
	struct wlr_render_color bg = primary ? il_wlr_col(th->accent) : il_wlr_col(th->surface);
	struct wlr_render_color bc = primary ? il_wlr_col(th->accent_border) : il_wlr_col(th->border_strong);
	struct wlr_render_color fg = primary ? il_wlr_col(th->accent_fg) : il_wlr_col(th->fg);
	il_render_add_shadow(pass, out, x, y, w, h, r, 0.55f);
	il_render_add_rounded_rect(pass, out, x, y, w, h, r, bg);
	il_render_add_rounded_outline(pass, out, x, y, w, h, r, 1.2, bc);
	double fpx = 1.45;
	double tw = il_font_measure_width(lbl, fpx);
	double lh = il_font_line_height(fpx);
	il_font_draw_bold(pass, out, lbl,
			x + (w - tw) * 0.5, y + (h - lh) * 0.5 + 1.0, fpx, w - 12.0, fg);
}

void il_lockscreen_render(struct wlr_render_pass *pass, struct il_output *output,
		int vp_w, int vp_h)
{
	struct il_server *server = output->server;
	struct il_lockscreen *ls = &server->lockscreen;
	if (!ls->locked) {
		return;
	}
	const struct il_theme *th = &server->config.theme;
	struct wlr_output *wo = output->wlr_output;

	/* Solid themed backdrop + layered vignette scrim over live background */
	il_render_add_rect(pass, wo, 0.0, 0.0, (double)vp_w, (double)vp_h,
			il_wlr_col_a(th->bg, 0.86f));
	il_render_add_rect(pass, wo, 0.0, 0.0, (double)vp_w, (double)vp_h,
			il_wlr_col_a(th->scrim, ls->curtain_open ? 0.62f : 0.28f));

	/* Live clock & battery strings */
	time_t t = time(NULL);
	struct tm tm_now;
	localtime_r(&t, &tm_now);
	char time_str[16], date_str[48];
	strftime(time_str, sizeof(time_str), "%H:%M", &tm_now);
	strftime(date_str, sizeof(date_str), "%A, %B %d", &tm_now);

	/* Subtle top-right battery pill */
	const struct il_battery_state *bat = &server->system.battery;
	if (bat->available) {
		char btxt[32];
		if (bat->power_available) {
			snprintf(btxt, sizeof(btxt), "%d%%  %s%.1fW", bat->capacity,
					bat->power_watts >= 0.0 ? "+" : "-", fabs(bat->power_watts));
		} else {
			snprintf(btxt, sizeof(btxt), "%d%%", bat->capacity);
		}
		double bw = il_font_measure_width(btxt, 1.55) + 28.0;
		double bx = (double)vp_w - bw - 20.0;
		il_render_add_shadow(pass, wo, bx, 16.0, bw, 32.0, 12.0, 0.45f);
		il_render_add_rounded_rect(pass, wo, bx, 16.0, bw, 32.0, 12.0,
				il_wlr_col_a(th->surface, 0.82f));
		il_render_add_rounded_outline(pass, wo, bx, 16.0, bw, 32.0, 12.0, 1.0,
				il_wlr_col(th->border));
		il_font_draw_bold(pass, wo, btxt, bx + 14.0, 24.0, 1.55, bw - 20.0,
				bat->charging ? il_wlr_col(th->success) : il_wlr_col(th->fg));
	}

	/* Curtain view: dramatic large clock, clean accent bar, subtle pill hint */
	if (!ls->curtain_open) {
		double t_px = fmin(16.0, fmax(9.0, (double)vp_h * 0.022));
		double t_lh = il_font_line_height(t_px);
		double d_px = fmax(2.2, t_px * 0.19);
		double cy = ((double)vp_h - (t_lh + 52.0)) * 0.36;
		if (cy < 48.0) cy = 48.0;

		draw_centered_text(pass, wo, time_str, cy, t_px, (double)vp_w - 40.0,
				true, il_wlr_col(th->fg));
		/* Subtle centered accent underline divider */
		double div_w = 72.0;
		il_render_add_rounded_rect(pass, wo,
				((double)vp_w - div_w) * 0.5, cy + t_lh + 4.0, div_w, 3.5, 1.75,
				il_wlr_col_a(th->accent, 0.85f));
		draw_centered_text(pass, wo, date_str, cy + t_lh + 18.0, d_px, (double)vp_w - 40.0,
				false, il_wlr_col(th->fg_muted));

		const char *hint = "Tap or swipe up to unlock";
		double hw = il_font_measure_width(hint, 1.55) + 34.0;
		double hx = ((double)vp_w - hw) * 0.5;
		double hy = (double)vp_h - 82.0;
		il_render_add_shadow(pass, wo, hx, hy, hw, 36.0, 18.0, 0.45f);
		il_render_add_rounded_rect(pass, wo, hx, hy, hw, 36.0, 18.0,
				il_wlr_col_a(th->surface, 0.72f));
		il_render_add_rounded_outline(pass, wo, hx, hy, hw, 36.0, 18.0, 1.0,
				il_wlr_col_a(th->accent_border, 0.65f));
		draw_centered_text(pass, wo, hint, hy + 10.5, 1.55, hw - 16.0,
				false, il_wlr_col(th->fg));
		return;
	}

	/* Larger, cleaner clock header above unlock area */
	draw_centered_text(pass, wo, time_str, 18.0, 6.2, (double)vp_w - 40.0,
			true, il_wlr_col(th->fg));
	draw_centered_text(pass, wo, date_str, 86.0, 1.75, (double)vp_w - 40.0,
			false, il_wlr_col(th->fg_muted));

	int active_kind = ls->enrolling ? ls->enroll_kind : effective_touch_kind(ls);
	double btn_h = 40.0;
	double btn_y = (double)vp_h - 62.0;

	/* Password view */
	if (ls->view == IL_LOCK_VIEW_PASSWORD) {
		double cx, cy, cw, ch;
		card_rect(vp_w, vp_h, &cx, &cy, &cw, &ch);
		double cr = fmin(server->config.corner_radius + 6.0, 20.0);
		il_render_add_shadow(pass, wo, cx, cy, cw, ch, cr, 1.1f);
		il_render_add_rounded_rect(pass, wo, cx, cy, cw, ch, cr,
				il_wlr_col_a(th->surface, 0.94f));
		il_render_add_rounded_outline(pass, wo, cx, cy, cw, ch, cr, 1.5,
				il_wlr_col(th->border_strong));

		const char *user = ls->username[0] ? ls->username : "User";
		draw_centered_text(pass, wo, user, cy + 24.0, 2.2, cw - 40.0,
				true, il_wlr_col(th->fg));
		draw_centered_text(pass, wo, "Enter Linux password", cy + 56.0, 1.4, cw - 40.0,
				false, il_wlr_col(th->fg_muted));

		/* Password field */
		double fx = cx + 22.0, fy = cy + 92.0, fw = cw - 44.0, fh = 48.0;
		il_render_add_rounded_rect(pass, wo, fx, fy, fw, fh, 12.0,
				il_wlr_col(th->surface_alt));
		il_render_add_rounded_outline(pass, wo, fx, fy, fw, fh, 12.0, 1.5,
				il_wlr_col(th->accent_border));

		char dots[40];
		size_t dn = (ls->pass_len > 24) ? 24 : ls->pass_len;
		for (size_t i = 0; i < dn; i++) dots[i] = '*';
		dots[dn] = '\0';
		const char *ftxt = (dn > 0) ? dots : "Password";
		draw_centered_text(pass, wo, ftxt, fy + 14.0, 1.9, fw - 24.0, false,
				(dn > 0) ? il_wlr_col(th->fg) : il_wlr_col(th->fg_muted));

		draw_action_pill(pass, wo, cx + 22.0, cy + 168.0, cw - 44.0, 44.0,
				ls->auth_busy ? "CHECKING..." : "UNLOCK", th, true);

		if (ls->status_msg[0]) {
			draw_centered_text(pass, wo, ls->status_msg, cy + 228.0, 1.45, cw - 32.0,
					false, ls->status_is_err ? il_wlr_col(th->danger) : il_wlr_col(th->accent));
		}

		double osk_w = 110.0, sw_w = 136.0;
		bool can_touch = (active_kind > 0 && !ls->must_password);
		double row_x = ((double)vp_w - (osk_w + (can_touch ? 12.0 + sw_w : 0.0))) * 0.5;
		draw_action_pill(pass, wo, row_x, btn_y, osk_w, btn_h, "KEYBOARD", th, false);
		if (can_touch) {
			draw_action_pill(pass, wo, row_x + osk_w + 12.0, btn_y, sw_w, btn_h,
					(active_kind == 2) ? "KNOCK CODE" : "SWIPE CODE", th, false);
		}
		return;
	}

	/* Knock Code 2x2 subtle quadrant overlay */
	if (active_kind == 2 && (ls->enrolling || ls->has_knock)) {
		double hx = (double)vp_w * 0.5;
		double hy = (double)vp_h * 0.5;
		il_render_add_rect(pass, wo, hx - 0.75, 110.0, 1.5, (double)vp_h - 190.0,
				il_wlr_col_a(th->border, 0.35f));
		il_render_add_rect(pass, wo, 40.0, hy - 0.75, (double)vp_w - 80.0, 1.5,
				il_wlr_col_a(th->border, 0.35f));
		if (ls->last_quad >= 0 && now_ms() < ls->flash_until_ms) {
			double qx = (ls->last_quad & 1) ? hx : 0.0;
			double qy = (ls->last_quad & 2) ? hy : 0.0;
			il_render_add_rect(pass, wo, qx, qy, hx, hy,
					il_wlr_col_a(th->accent, 0.14f));
		}
	}

	/* Center status + step dot indicator */
	bool has_code = (active_kind == 2) ? ls->has_knock : ls->has_swipe;
	const char *heading = ls->enrolling
		? (ls->enroll_first[0]
			? "CONFIRM NEW CODE"
			: (active_kind == 2 ? "SET KNOCK CODE" : "SET SWIPE CODE"))
		: (has_code
			? (active_kind == 2 ? "TAP YOUR KNOCK CODE" : "SWIPE YOUR SEQUENCE")
			: (active_kind == 2 ? "NO KNOCK CODE SET" : "NO SWIPE CODE SET"));

	draw_centered_text(pass, wo, heading, (double)vp_h * 0.40, 2.0, (double)vp_w - 60.0,
			true, il_wlr_col(th->fg));

	if (ls->enrolling || has_code) {
		int cur_len = (active_kind == 2) ? ls->knock_len : ls->swipe_len;
		int tgt_len = ls->enrolling
			? (cur_len > 0 ? cur_len : LOCK_MIN_CODE_LEN)
			: ((active_kind == 2) ? ls->knock_target_len : ls->swipe_target_len);
		if (tgt_len < cur_len) tgt_len = cur_len;
		if (tgt_len > LOCK_MAX_CODE_LEN) tgt_len = LOCK_MAX_CODE_LEN;

		double dot = 18.0, gap = 14.0;
		double total_w = (double)tgt_len * dot + (double)(tgt_len - 1) * gap;
		double dx = ((double)vp_w - total_w) * 0.5;
		double dy = (double)vp_h * 0.48;
		for (int i = 0; i < tgt_len; i++) {
			bool filled = (i < cur_len);
			il_render_add_rounded_rect(pass, wo, dx + i * (dot + gap), dy, dot, dot, dot * 0.5,
					filled ? il_wlr_col(th->accent) : il_wlr_col_a(th->surface, 0.72f));
			il_render_add_rounded_outline(pass, wo, dx + i * (dot + gap), dy, dot, dot, dot * 0.5, 1.5,
					filled ? il_wlr_col(th->accent_border) : il_wlr_col(th->border_strong));
		}

		/* Flash last swipe direction arrow */
		if (active_kind == 1 && ls->last_dir != 0 && now_ms() < ls->flash_until_ms) {
			const char *arr = (ls->last_dir == 'U') ? "↑"
				: (ls->last_dir == 'D') ? "↓"
				: (ls->last_dir == 'L') ? "←" : "→";
			draw_centered_text(pass, wo, arr, (double)vp_h * 0.25, 5.2, 120.0,
					true, il_wlr_col(th->accent));
		}
	}

	if (ls->status_msg[0]) {
		draw_centered_text(pass, wo, ls->status_msg, (double)vp_h * 0.56, 1.5,
				(double)vp_w - 60.0, false,
				ls->status_is_err ? il_wlr_col(th->danger) : il_wlr_col(th->accent));
	}

	/* Bottom action pills */
	if (ls->enrolling) {
		double total_w = 100.0 + 10.0 + 100.0 + 10.0 + 100.0;
		double rx = ((double)vp_w - total_w) * 0.5;
		draw_action_pill(pass, wo, rx, btn_y, 100.0, btn_h, "CANCEL", th, false);
		draw_action_pill(pass, wo, rx + 110.0, btn_y, 100.0, btn_h, "CLEAR", th, false);
		draw_action_pill(pass, wo, rx + 220.0, btn_y, 100.0, btn_h, "OK", th, true);
	} else if (!has_code) {
		double pw_w = 156.0;
		double rx = ((double)vp_w - pw_w) * 0.5;
		draw_action_pill(pass, wo, rx, btn_y, pw_w, btn_h, "PASSWORD", th, true);
	} else {
		double pw_w = 132.0, clr_w = 96.0;
		double total_w = clr_w + 12.0 + pw_w;
		double rx = ((double)vp_w - total_w) * 0.5;
		draw_action_pill(pass, wo, rx, btn_y, clr_w, btn_h, "CLEAR", th, false);
		draw_action_pill(pass, wo, rx + clr_w + 12.0, btn_y, pw_w, btn_h, "PASSWORD", th, false);
	}
}
