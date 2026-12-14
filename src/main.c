#include "infiniland/server.h"

#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <wlr/util/log.h>

static void print_usage(const char *argv0)
{
	printf("Usage: %s [-s <startup command>] [-d] [-v] [-h]\n", argv0);
}

int main(int argc, char *argv[])
{
	enum wlr_log_importance log_level = WLR_INFO;
	const char *startup_cmd = NULL;

	int opt;
	while ((opt = getopt(argc, argv, "s:dvh")) != -1) {
		switch (opt) {
		case 's':
			startup_cmd = optarg;
			break;
		case 'd':
			log_level = WLR_DEBUG;
			break;
		case 'v':
			printf("infiniland %s\n", INFINILAND_VERSION);
			return EXIT_SUCCESS;
		case 'h':
			print_usage(argv[0]);
			return EXIT_SUCCESS;
		default:
			print_usage(argv[0]);
			return EXIT_FAILURE;
		}
	}

	wlr_log_init(log_level, NULL);

	struct il_server server = {0};
	if (!il_server_init(&server)) {
		wlr_log(WLR_ERROR, "Failed to initialize Infiniland server");
		return EXIT_FAILURE;
	}

	il_server_run(&server, startup_cmd);
	bool do_restart = server.restart_requested;
	il_server_fini(&server);

	if (do_restart) {
		wlr_log(WLR_INFO, "Restarting Infiniland...");
		unsetenv("WAYLAND_DISPLAY");
		execvp(argv[0], argv);
		wlr_log(WLR_ERROR, "Failed to execvp %s on restart", argv[0]);
		return EXIT_FAILURE;
	}
	return EXIT_SUCCESS;
}
