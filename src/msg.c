#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/un.h>

static int connect_socket(void) {
	const char *path = getenv("OXWC_SOCKET");
	char buf[108];
	if (!path) {
		const char *runtime = getenv("XDG_RUNTIME_DIR");
		const char *display = getenv("WAYLAND_DISPLAY");
		if (!runtime || !display) {
			fprintf(stderr, "oxwc-msg: OXWC_SOCKET is not set\n");
			return -1;
		}
		int length = snprintf(buf, sizeof(buf), "%s/oxwc-%s.sock", runtime, display);
		if (length < 0 || (size_t)length >= sizeof(buf)) {
			fprintf(stderr, "oxwc-msg: IPC socket path is too long\n");
			return -1;
		}
		path = buf;
	}

	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) return -1;

	struct sockaddr_un addr;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	size_t length = strlen(path);
	if (length >= sizeof(addr.sun_path)) {
		fprintf(stderr, "oxwc-msg: IPC socket path is too long\n");
		close(fd);
		return -1;
	}
	memcpy(addr.sun_path, path, length + 1);
	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		fprintf(stderr, "oxwc-msg: cannot connect to %s: %s\n", path, strerror(errno));
		close(fd);
		return -1;
	}
	return fd;
}

int main(int argc, char **argv) {
	if (argc < 2) {
		fprintf(stderr, "usage: oxwc-msg <command> [args...]\n"
		                "JSON: get-version, get-state, watch, get-keybinds, control <action> [args...]\n"
		                "      control set-output-mode OUTPUT WIDTHxHEIGHT[@HZ]\n"
		                "      get-output <name> [summary|windows|geometry], watch-output <name> [summary|windows|geometry]\n"
		                "legacy: layout, outputs, windows, keybinds, reload, subscribe, dispatch <action> [arg]\n");
		return 1;
	}

	int fd = connect_socket();
	if (fd < 0) return 1;

	char line[1024];
	size_t length = 0;
	for (int i = 1; i < argc; i++) {
		size_t size = strlen(argv[i]);
		if (strchr(argv[i], '\n') || size + (i > 1) > sizeof(line) - 2 - length) {
			fprintf(stderr, "oxwc-msg: command is too long or contains a newline\n");
			close(fd);
			return 1;
		}
		if (i > 1) line[length++] = ' ';
		memcpy(line + length, argv[i], size);
		length += size;
	}
	line[length++] = '\n';

	for (size_t sent = 0; sent < length;) {
		ssize_t n = send(fd, line + sent, length - sent, MSG_NOSIGNAL);
		if (n < 0 && errno == EINTR) continue;
		if (n <= 0) {
			close(fd);
			return 1;
		}
		sent += (size_t)n;
	}

	char buf[4096];
	ssize_t n;
	while ((n = read(fd, buf, sizeof(buf))) != 0) {
		if (n < 0 && errno == EINTR) continue;
		if (n < 0) break;
		fwrite(buf, 1, (size_t)n, stdout);
		fflush(stdout);
	}
	close(fd);
	return n < 0;
}
