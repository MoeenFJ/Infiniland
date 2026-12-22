#ifndef INFINILAND_UTIL_H
#define INFINILAND_UTIL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Monotonic clock in milliseconds. */
int64_t il_now_ms(void);

/* NaN-safe numeric clamps. */
double il_clampd(double v, double lo, double hi);
float il_clampf(float v, float lo, float hi);
float il_clampf01(float v);
int il_clampi(int v, int lo, int hi);

/* 64-bit and 32-bit FNV-1a hashes. */
uint64_t il_fnv1a64(const void *data, size_t len);
uint32_t il_fnv1a32(const void *data, size_t len);

/* String helpers. */
char *il_trim_ws(char *s);
bool il_contains_icase(const char *haystack, const char *needle);
size_t il_utf8_pop_char(char *buf, size_t len);

/* Filesystem & XDG directory helpers. */
bool il_mkdir_p(const char *path, unsigned int mode);
bool il_xdg_dir(const char *env_name, const char *fallback_suffix,
		char *out, size_t out_sz);
bool il_atomic_write_file(const char *path, const void *data, size_t len,
		unsigned int mode);

/* Non-blocking CLOEXEC pipe creation. */
int il_pipe_nonblock_cloexec(int fds[2]);

/* Secure memory wipe (not optimized out by compiler). */
void il_secure_wipe(void *ptr, size_t len);

/* Double-fork daemon spawn (prevents zombie processes, no shell). */
bool il_spawn_detached_argv(char *const argv[]);

#endif
