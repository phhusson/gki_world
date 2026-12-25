// SPDX-License-Identifier: GPL-2.0-only
/*
 * sock-exec.c - Minimal Android init-style UNIX socket activator.
 *
 * Creates /dev/socket/<name> (AF_UNIX, SOCK_STREAM), exports its descriptor
 * number in ANDROID_SOCKET_<name>, and execs the target daemon (such as
 * Sony's Trim Area daemon `tad`).
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	struct sockaddr_un un;
	char envname[128], envval[32];
	const char *name;
	int fd, n;

	if (argc < 3) {
		fprintf(stderr, "usage: %s <socket-name> <cmd> [args...]\n",
			argv[0]);
		return 1;
	}

	name = argv[1];
	if (mkdir("/dev/socket", 0755) < 0 && errno != EEXIST) {
		perror("mkdir(/dev/socket)");
		return 1;
	}

	memset(&un, 0, sizeof(un));
	un.sun_family = AF_UNIX;
	n = snprintf(un.sun_path, sizeof(un.sun_path), "/dev/socket/%s", name);
	if (n < 0 || (size_t)n >= sizeof(un.sun_path)) {
		fprintf(stderr, "socket name too long: %s\n", name);
		return 1;
	}
	unlink(un.sun_path);

	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) {
		perror("socket");
		return 1;
	}

	if (bind(fd, (struct sockaddr *)&un, sizeof(un)) < 0) {
		perror("bind");
		close(fd);
		return 1;
	}
	chmod(un.sun_path, 0666);

	snprintf(envname, sizeof(envname), "ANDROID_SOCKET_%s", name);
	snprintf(envval, sizeof(envval), "%d", fd);
	setenv(envname, envval, 1);

	execv(argv[2], &argv[2]);
	perror("execv");
	return 1;
}
