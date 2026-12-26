/*
 * osk-auto -- automatic on-screen keyboard controller for Wayland.
 *
 * Speaks the raw Wayland wire protocol (wl_display, wl_registry, wl_seat,
 * zwp_input_method_manager_v2 / zwp_input_method_v2) with zero external
 * library dependencies.
 *
 * When any Wayland client activates text input (foot terminal, GTK/Qt/browser
 * text fields, etc.), sends SIGUSR2 to wvkbd-mobintl to show it (or launches
 * kbd-toggle if wvkbd-mobintl is not running). When text input deactivates,
 * waits 200 ms (debounce so switching between fields does not flicker) and
 * sends SIGUSR1 to wvkbd-mobintl to hide it.
 *
 * Does NOT call grab_keyboard or commit_string, so wvkbd-mobintl's
 * zwp_virtual_keyboard_v1 typing works undisturbed.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define ID_DISPLAY  1u
#define ID_REGISTRY 2u
#define ID_SYNC     3u
#define ID_SEAT     4u
#define ID_IM_MGR   5u
#define ID_IM       6u

#define HIDE_DEBOUNCE_MS 200

static volatile sig_atomic_t g_quit = 0;

static void on_term(int sig)
{
	(void)sig;
	g_quit = 1;
}

static int64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static int signal_comm(const char *target, int sig)
{
	DIR *d = opendir("/proc");
	struct dirent *e;
	int sent = 0;

	while (d && (e = readdir(d))) {
		char path[300], comm[32] = "";
		int fd, n;

		if (e->d_name[0] < '0' || e->d_name[0] > '9')
			continue;
		snprintf(path, sizeof(path), "/proc/%s/comm", e->d_name);
		fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			continue;
		n = read(fd, comm, sizeof(comm) - 1);
		close(fd);
		if (n > 0 && comm[n - 1] == '\n')
			comm[n - 1] = '\0';
		if (!strcmp(comm, target) && !kill(atoi(e->d_name), sig))
			sent++;
	}
	if (d)
		closedir(d);
	return sent;
}

static void show_osk(void)
{
	if (signal_comm("wvkbd-mobintl", SIGUSR2) > 0)
		return;
	if (access("/usr/local/bin/kbd-toggle", X_OK) == 0) {
		pid_t c = fork();

		if (c == 0) {
			if (fork() == 0) {
				setsid();
				execl("/usr/local/bin/kbd-toggle", "kbd-toggle", (char *)NULL);
			}
			_exit(0);
		}
		if (c > 0)
			waitpid(c, NULL, 0);
	}
}

static void hide_osk(void)
{
	signal_comm("wvkbd-mobintl", SIGUSR1);
}

static int write_all(int fd, const void *buf, size_t len)
{
	const uint8_t *p = buf;

	while (len > 0) {
		ssize_t n = write(fd, p, len);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

static int send_msg(int fd, uint32_t oid, uint16_t op, const uint32_t *words, size_t nwords)
{
	uint32_t msg[64];
	size_t bytes = (2 + nwords) * 4;

	if (nwords + 2 > sizeof(msg) / sizeof(msg[0]))
		return -1;
	msg[0] = oid;
	msg[1] = ((uint32_t)bytes << 16) | op;
	if (nwords > 0)
		memcpy(&msg[2], words, nwords * 4);
	return write_all(fd, msg, bytes);
}

static int send_bind(int fd, uint32_t name, const char *iface, uint32_t ver, uint32_t new_id)
{
	uint32_t words[32];
	size_t slen = strlen(iface) + 1;
	size_t swords = (slen + 3) / 4;
	size_t idx = 0;

	if (swords + 4 > sizeof(words) / sizeof(words[0]))
		return -1;
	memset(words, 0, sizeof(words));
	words[idx++] = name;
	words[idx++] = (uint32_t)slen;
	memcpy(&words[idx], iface, slen);
	idx += swords;
	words[idx++] = ver;
	words[idx++] = new_id;
	return send_msg(fd, ID_REGISTRY, 0, words, idx);
}

static int connect_wayland(void)
{
	const char *xdg = getenv("XDG_RUNTIME_DIR");
	const char *disp = getenv("WAYLAND_DISPLAY");
	struct sockaddr_un sa;
	int fd;

	if (!xdg || !*xdg)
		xdg = "/tmp/xdg-0";
	if (!disp || !*disp)
		disp = "wayland-0";
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	if (disp[0] == '/')
		snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", disp);
	else
		snprintf(sa.sun_path, sizeof(sa.sun_path), "%s/%s", xdg, disp);

	for (int tries = 0; tries < 30 && !g_quit; tries++) {
		fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
		if (fd < 0)
			return -1;
		if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0)
			return fd;
		close(fd);
		usleep(200000);
	}
	return -1;
}

int main(void)
{
	uint8_t buf[8192];
	size_t buflen = 0;
	uint32_t seat_name = 0, im_name = 0;
	int have_seat = 0, have_im = 0, synced = 0, bound = 0;
	int pending_active = -1, is_active = 0;
	int64_t hide_deadline = 0;
	int fd;

	setvbuf(stderr, NULL, _IOLBF, 0);
	signal(SIGTERM, on_term);
	signal(SIGINT, on_term);
	signal(SIGPIPE, SIG_IGN);

	fd = connect_wayland();
	if (fd < 0) {
		fprintf(stderr, "osk-auto: cannot connect to Wayland display\n");
		return 1;
	}

	/* wl_display.get_registry(ID_REGISTRY) + wl_display.sync(ID_SYNC) */
	{
		uint32_t reg_id = ID_REGISTRY;
		uint32_t sync_id = ID_SYNC;

		if (send_msg(fd, ID_DISPLAY, 1, &reg_id, 1) < 0 ||
		    send_msg(fd, ID_DISPLAY, 0, &sync_id, 1) < 0) {
			fprintf(stderr, "osk-auto: handshake send failed\n");
			close(fd);
			return 1;
		}
	}

	while (!g_quit) {
		struct pollfd pfd;
		int timeout = -1, r;
		int64_t now = now_ms();

		if (hide_deadline > 0) {
			int64_t left = hide_deadline - now;
			if (left <= 0) {
				hide_deadline = 0;
				hide_osk();
				fprintf(stderr, "osk-auto: hide keyboard\n");
			} else {
				timeout = (int)left;
			}
		}

		pfd.fd = fd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		r = poll(&pfd, 1, timeout);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			break;
		}

		now = now_ms();
		if (hide_deadline > 0 && now >= hide_deadline) {
			hide_deadline = 0;
			hide_osk();
			fprintf(stderr, "osk-auto: hide keyboard\n");
		}

		if (r == 0)
			continue;
		if (pfd.revents & (POLLERR | POLLHUP))
			break;
		if (!(pfd.revents & POLLIN))
			continue;

		ssize_t n = read(fd, buf + buflen, sizeof(buf) - buflen);
		if (n <= 0) {
			if (n < 0 && (errno == EINTR || errno == EAGAIN))
				continue;
			break;
		}
		buflen += (size_t)n;

		size_t pos = 0;
		while (buflen - pos >= 8) {
			uint32_t oid, sz_op, sz;
			uint16_t op;
			const uint8_t *pay;
			size_t paylen;

			memcpy(&oid, buf + pos, 4);
			memcpy(&sz_op, buf + pos + 4, 4);
			sz = sz_op >> 16;
			op = (uint16_t)(sz_op & 0xFFFFu);
			if (sz < 8 || sz > sizeof(buf)) {
				fprintf(stderr, "osk-auto: corrupt wire size %u\n", sz);
				g_quit = 1;
				break;
			}
			if (buflen - pos < sz)
				break;
			pay = buf + pos + 8;
			paylen = sz - 8;
			pos += sz;

			if (oid == ID_DISPLAY && op == 0 && paylen >= 12) {
				uint32_t err_oid, err_code, slen;
				memcpy(&err_oid, pay, 4);
				memcpy(&err_code, pay + 4, 4);
				memcpy(&slen, pay + 8, 4);
				fprintf(stderr, "osk-auto: wl_display error oid=%u code=%u msg=%.*s\n",
					err_oid, err_code,
					(int)(slen > 0 && 12 + slen <= paylen ? slen - 1 : 0),
					(const char *)(pay + 12));
				g_quit = 1;
				break;
			} else if (oid == ID_REGISTRY && op == 0 && paylen >= 12) {
				uint32_t name, slen;
				memcpy(&name, pay, 4);
				memcpy(&slen, pay + 4, 4);
				if (slen > 0 && 8 + slen <= paylen) {
					const char *iface = (const char *)(pay + 8);
					if (!strcmp(iface, "wl_seat")) {
						seat_name = name;
						have_seat = 1;
					} else if (!strcmp(iface, "zwp_input_method_manager_v2")) {
						im_name = name;
						have_im = 1;
					}
				}
			} else if (oid == ID_SYNC && op == 0 && !synced) {
				synced = 1;
				if (!have_seat || !have_im) {
					fprintf(stderr, "osk-auto: missing globals (seat=%d im=%d)\n",
						have_seat, have_im);
					g_quit = 1;
					break;
				}
				if (send_bind(fd, seat_name, "wl_seat", 1, ID_SEAT) < 0 ||
				    send_bind(fd, im_name, "zwp_input_method_manager_v2", 1, ID_IM_MGR) < 0) {
					g_quit = 1;
					break;
				}
				uint32_t args[2] = { ID_SEAT, ID_IM };
				if (send_msg(fd, ID_IM_MGR, 0, args, 2) < 0) {
					g_quit = 1;
					break;
				}
				bound = 1;
				fprintf(stderr, "osk-auto: bound zwp_input_method_v2 (seat=%u im=%u)\n",
					seat_name, im_name);
			} else if (bound && oid == ID_IM) {
				if (op == 0) {
					/* activate */
					pending_active = 1;
				} else if (op == 1) {
					/* deactivate */
					pending_active = 0;
				} else if (op == 5) {
					/* done */
					if (pending_active == 1) {
						hide_deadline = 0;
						if (!is_active) {
							is_active = 1;
							show_osk();
							fprintf(stderr, "osk-auto: show keyboard\n");
						}
					} else if (pending_active == 0) {
						if (is_active) {
							is_active = 0;
							hide_deadline = now_ms() + HIDE_DEBOUNCE_MS;
						}
					}
					pending_active = -1;
				} else if (op == 6) {
					/* unavailable */
					fprintf(stderr, "osk-auto: input_method_v2 unavailable\n");
					g_quit = 1;
					break;
				}
			}
		}

		if (pos > 0) {
			buflen -= pos;
			if (buflen > 0)
				memmove(buf, buf + pos, buflen);
		}
	}

	close(fd);
	return 0;
}
