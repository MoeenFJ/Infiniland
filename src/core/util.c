#define _GNU_SOURCE
#include "infiniland/util.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

int64_t il_now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

double il_clampd(double v, double lo, double hi)
{
	if (!isfinite(v)) return lo;
	if (v < lo) return lo;
	if (v > hi) return hi;
	return v;
}

float il_clampf(float v, float lo, float hi)
{
	if (!isfinite(v)) return lo;
	if (v < lo) return lo;
	if (v > hi) return hi;
	return v;
}

float il_clampf01(float v)
{
	return il_clampf(v, 0.0f, 1.0f);
}

int il_clampi(int v, int lo, int hi)
{
	if (v < lo) return lo;
	if (v > hi) return hi;
	return v;
}

uint64_t il_fnv1a64(const void *data, size_t len)
{
	const uint8_t *p = data;
	uint64_t h = 14695981039346656037ULL;
	for (size_t i = 0; i < len; i++) {
		h ^= p[i];
		h *= 1099511628211ULL;
	}
	return h;
}

uint32_t il_fnv1a32(const void *data, size_t len)
{
	const uint8_t *p = data;
	uint32_t h = 2166136261u;
	for (size_t i = 0; i < len; i++) {
		h ^= p[i];
		h *= 16777619u;
	}
	return h;
}

char *il_trim_ws(char *s)
{
	if (!s) return s;
	while (*s && isspace((unsigned char)*s)) s++;
	size_t n = strlen(s);
	while (n > 0 && isspace((unsigned char)s[n - 1])) s[--n] = '\0';
	return s;
}

bool il_contains_icase(const char *haystack, const char *needle)
{
	if (!needle || !needle[0]) return true;
	if (!haystack || !haystack[0]) return false;
	size_t nlen = strlen(needle);
	for (const char *p = haystack; *p; p++) {
		size_t i = 0;
		while (i < nlen && p[i] &&
		       tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
			i++;
		}
		if (i == nlen) return true;
	}
	return false;
}

size_t il_utf8_pop_char(char *buf, size_t len)
{
	if (!buf || len == 0) return 0;
	size_t pos = len - 1;
	while (pos > 0 && ((unsigned char)buf[pos] & 0xC0) == 0x80) {
		pos--;
	}
	buf[pos] = '\0';
	return pos;
}

bool il_mkdir_p(const char *path, unsigned int mode)
{
	if (!path || !path[0]) return false;
	char tmp[600];
	int n = snprintf(tmp, sizeof(tmp), "%s", path);
	if (n <= 0 || (size_t)n >= sizeof(tmp)) return false;

	size_t len = (size_t)n;
	if (len > 1 && tmp[len - 1] == '/') tmp[len - 1] = '\0';

	for (char *p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			if (mkdir(tmp, (mode_t)mode) != 0 && errno != EEXIST) {
				return false;
			}
			*p = '/';
		}
	}
	return mkdir(tmp, (mode_t)mode) == 0 || errno == EEXIST;
}

bool il_xdg_dir(const char *env_name, const char *fallback_suffix,
		char *out, size_t out_sz)
{
	if (!out || out_sz == 0) return false;
	out[0] = '\0';
	const char *base = env_name ? getenv(env_name) : NULL;
	int n;
	if (base && base[0] == '/') {
		n = snprintf(out, out_sz, "%s/infiniland", base);
	} else {
		const char *home = getenv("HOME");
		if (!home || !home[0]) return false;
		n = snprintf(out, out_sz, "%s/%s/infiniland", home, fallback_suffix);
	}
	return n > 0 && (size_t)n < out_sz;
}

bool il_atomic_write_file(const char *path, const void *data, size_t len,
		unsigned int mode)
{
	if (!path || !path[0]) return false;
	char tmp[640];
	int n = snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	if (n <= 0 || (size_t)n >= sizeof(tmp)) return false;

	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, (mode_t)mode);
	if (fd < 0) return false;

	const uint8_t *p = data;
	size_t left = len;
	while (left > 0) {
		ssize_t w = write(fd, p, left);
		if (w < 0) {
			if (errno == EINTR) continue;
			close(fd);
			unlink(tmp);
			return false;
		}
		p += (size_t)w;
		left -= (size_t)w;
	}
	if (close(fd) != 0) {
		unlink(tmp);
		return false;
	}
	if (rename(tmp, path) != 0) {
		unlink(tmp);
		return false;
	}
	return true;
}

int il_pipe_nonblock_cloexec(int fds[2])
{
	return pipe2(fds, O_NONBLOCK | O_CLOEXEC);
}

void il_secure_wipe(void *ptr, size_t len)
{
	if (!ptr || len == 0) return;
	volatile uint8_t *p = ptr;
	while (len-- > 0) {
		*p++ = 0;
	}
}

bool il_spawn_detached_argv(char *const argv[])
{
	if (!argv || !argv[0]) return false;
	pid_t pid = fork();
	if (pid < 0) return false;
	if (pid == 0) {
		setsid();
		pid_t pid2 = fork();
		if (pid2 < 0) _exit(127);
		if (pid2 == 0) {
			execvp(argv[0], argv);
			_exit(127);
		}
		_exit(0);
	}
	int status = 0;
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
	}
	return true;
}
