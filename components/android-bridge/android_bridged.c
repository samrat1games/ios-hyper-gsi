/*
 * components/android-bridge/android_bridged.c: iOS-side Android API Bridge client.
 *
 * Connects over lightweight POSIX TCP sockets to the host Android API bridge
 * (http://10.0.2.2:8098 in QEMU user-NAT, or http://127.0.0.1:8098 if local)
 * and syncs real host battery, network, and device info into /var/run/android-bridge/.
 * Zero ObjC/Foundation overhead so CPU & RAM footprint stays tiny (<1 MB).
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#define BRIDGE_HOST "10.0.2.2"
#define BRIDGE_PORT 8098
#define STATE_DIR "/var/run/android-bridge"

static volatile sig_atomic_t g_stop = 0;

static void
on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

static int
http_get_json(const char *host, int port, const char *path, char *out, size_t out_cap)
{
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		return -1;
	}
	struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	struct sockaddr_in sa;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons((uint16_t)port);
	if (inet_pton(AF_INET, host, &sa.sin_addr) != 1) {
		close(fd);
		return -1;
	}
	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
		close(fd);
		return -1;
	}

	char req[256];
	int req_len = snprintf(req, sizeof(req),
	    "GET %s HTTP/1.0\r\nHost: %s:%d\r\nConnection: close\r\n\r\n",
	    path, host, port);
	if (req_len <= 0 || send(fd, req, (size_t)req_len, 0) != req_len) {
		close(fd);
		return -1;
	}

	char buf[4096];
	size_t total = 0;
	while (total < sizeof(buf) - 1) {
		ssize_t n = recv(fd, buf + total, sizeof(buf) - 1 - total, 0);
		if (n <= 0) {
			break;
		}
		total += (size_t)n;
	}
	close(fd);
	buf[total] = '\0';

	if (strncmp(buf, "HTTP/1.", 7) != 0 || strstr(buf, " 200 ") == NULL) {
		return -1;
	}
	char *body = strstr(buf, "\r\n\r\n");
	if (!body) {
		return -1;
	}
	body += 4;
	size_t blen = strlen(body);
	if (blen >= out_cap) {
		blen = out_cap - 1;
	}
	memcpy(out, body, blen);
	out[blen] = '\0';
	return (int)blen;
}

static void
write_state_file(const char *name, const char *data)
{
	char path[128];
	snprintf(path, sizeof(path), "%s/%s", STATE_DIR, name);
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd >= 0) {
		(void)write(fd, data, strlen(data));
		(void)write(fd, "\n", 1);
		close(fd);
	}
}

int
main(void)
{
	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);
	mkdir(STATE_DIR, 0755);

	printf("android_bridged: started (target %s:%d -> %s)\n",
	       BRIDGE_HOST, BRIDGE_PORT, STATE_DIR);
	fflush(stdout);

	bool announced = false;
	char buf[2048];
	while (!g_stop) {
		if (http_get_json(BRIDGE_HOST, BRIDGE_PORT, "/v1/device", buf, sizeof(buf)) > 0) {
			write_state_file("device.json", buf);
			if (!announced) {
				printf("android_bridged: connected to host Android API bridge: %s\n", buf);
				fflush(stdout);
				announced = true;
			}
		}
		if (http_get_json(BRIDGE_HOST, BRIDGE_PORT, "/v1/battery", buf, sizeof(buf)) > 0) {
			write_state_file("battery.json", buf);
		}
		if (http_get_json(BRIDGE_HOST, BRIDGE_PORT, "/v1/network", buf, sizeof(buf)) > 0) {
			write_state_file("network.json", buf);
		}
		sleep(10);
	}
	return 0;
}
