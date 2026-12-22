#include "infiniland/util.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(void)
{
	/* Monotonic clock */
	int64_t t0 = il_now_ms();
	assert(t0 > 0);

	/* NaN-safe clamps */
	assert(il_clampd(NAN, 1.0, 5.0) == 1.0);
	assert(il_clampd(INFINITY, 1.0, 5.0) == 1.0);
	assert(il_clampd(0.5, 1.0, 5.0) == 1.0);
	assert(il_clampd(9.0, 1.0, 5.0) == 5.0);
	assert(il_clampd(3.2, 1.0, 5.0) == 3.2);
	assert(il_clampf01(NAN) == 0.0f);
	assert(il_clampf01(-0.5f) == 0.0f);
	assert(il_clampf01(1.5f) == 1.0f);
	assert(il_clampi(10, 0, 4) == 4);

	/* FNV-1a */
	assert(il_fnv1a64("hello", 5) == 0xa430d84680aabd0bULL);
	assert(il_fnv1a32("hello", 5) == 0x4f9f2cabu);

	/* String trimming */
	char s1[] = "  \t infiniland \r\n ";
	assert(strcmp(il_trim_ws(s1), "infiniland") == 0);

	/* Case-insensitive substring */
	assert(il_contains_icase("Infiniland Compositor", "comp"));
	assert(!il_contains_icase("Infiniland", "wayland"));

	/* UTF-8 pop (ASCII + multi-byte Persian character 'س' = D8 B3) */
	char u[16] = "a\xd8\xb3";
	size_t n = il_utf8_pop_char(u, strlen(u));
	assert(n == 1 && strcmp(u, "a") == 0);
	n = il_utf8_pop_char(u, n);
	assert(n == 0 && strcmp(u, "") == 0);

	/* Atomic file write + mkdir_p */
	char dir[] = "/tmp/infiniland-test-util/sub";
	assert(il_mkdir_p(dir, 0700));
	const char *path = "/tmp/infiniland-test-util/sub/test.conf";
	const char *payload = "widget.clock=1,12.5,16.0\n";
	assert(il_atomic_write_file(path, payload, strlen(payload), 0600));
	FILE *fp = fopen(path, "r");
	assert(fp != NULL);
	char buf[64] = {0};
	assert(fgets(buf, sizeof(buf), fp) != NULL);
	fclose(fp);
	assert(strcmp(buf, payload) == 0);
	unlink(path);
	rmdir(dir);
	rmdir("/tmp/infiniland-test-util");

	printf("test_util: all assertions passed\n");
	return 0;
}
