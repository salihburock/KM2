// SPDX-License-Identifier: GPL-2.0
/*
 * keymapd - userspace half of keymap. One process, asleep unless
 *  - the driver reports a "run" bind or a vibration (/dev/keymap), or
 *  - Android's display state changes, which is passed on to the driver.
 *
 * The display state is read straight from the system property's shared memory
 * and waited for with a futex, exactly as Android's own libc does it.
 *
 * usage: keymapd DIR [DEVICE [PROPERTY]]
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/futex.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PROP_DIR	"/dev/__properties__"
#define PROP_MAGIC	0x504f5250
#define PROP_VALUE_MAX	92
#define RECHECK_SECONDS	600

static const char *dir, *device = "/dev/keymap", *property = "debug.tracing.screen_state";

/* ---- property area, layout from bionic/libc/system_properties ----------- */

struct prop_area {
	uint32_t bytes_used, serial, magic, version, reserved[28];
	char data[];
};
struct prop_node {
	uint32_t namelen, prop, left, right, children;
	char name[];
};
struct prop_info {
	uint32_t serial;
	char value[PROP_VALUE_MAX];
	char name[];
};
struct area {
	const struct prop_area *map;
	size_t size;	/* of data[] */
};

static const void *at(const struct area *a, uint32_t off, size_t len)
{
	return off < a->size && len <= a->size - off ? a->map->data + off : NULL;
}

static const struct prop_node *node_at(const struct area *a, uint32_t off)
{
	const struct prop_node *n = at(a, off, sizeof(*n));

	return n && at(a, off, sizeof(*n) + n->namelen + 1) ? n : NULL;
}

/* A trie of name parts; the parts on one level form a binary tree. */
static const struct prop_info *find_in(const struct area *a, const char *name)
{
	const struct prop_node *n = node_at(a, 0);
	const char *part = name;
	int steps = 0;

	while (n) {
		size_t len = strcspn(part, ".");
		uint32_t off = n->children;

		for (n = off ? node_at(a, off) : NULL; n; n = off ? node_at(a, off) : NULL) {
			int c = len != n->namelen ? (len < n->namelen ? -1 : 1)
						  : strncmp(part, n->name, len);

			if (!c)
				break;
			if (++steps > 10000)
				return NULL;
			off = c < 0 ? n->left : n->right;
		}
		if (!n)
			return NULL;
		if (!part[len]) {
			const struct prop_info *pi = n->prop ? at(a, n->prop, sizeof(*pi) + strlen(name) + 1) : NULL;

			return pi && !strcmp(pi->name, name) ? pi : NULL;
		}
		part += len + 1;
	}
	return NULL;
}

static const struct prop_info *find_prop(struct area *found)
{
	const struct prop_info *pi = NULL;
	struct dirent *e;
	DIR *d = opendir(PROP_DIR);

	while (d && !pi && (e = readdir(d))) {
		int fd = openat(dirfd(d), e->d_name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
		struct stat st;
		struct area a;

		if (fd < 0)
			continue;
		if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > (off_t)sizeof(struct prop_area)) {
			a.map = mmap(NULL, st.st_size, PROT_READ, MAP_SHARED, fd, 0);
			a.size = st.st_size - sizeof(struct prop_area);
			if (a.map != MAP_FAILED) {
				if (a.map->magic == PROP_MAGIC)
					pi = find_in(&a, property);
				if (pi)
					*found = a;
				else
					munmap((void *)a.map, st.st_size);
			}
		}
		close(fd);
	}
	if (d)
		closedir(d);
	return pi;
}

static void send_screen(const char *value)
{
	char line[32];
	int n = snprintf(line, sizeof(line), "screen %u", (unsigned)atoi(value));
	int fd = open(device, O_WRONLY | O_CLOEXEC);

	if (fd < 0)
		return;
	if (write(fd, line, n) < 0)
		perror("screen state");
	close(fd);
}

static void *watch_screen(void *unused)
{
	char last[PROP_VALUE_MAX] = "", value[PROP_VALUE_MAX];
	struct timespec timeout = { .tv_sec = RECHECK_SECONDS };
	const struct prop_info *pi;
	struct area a;

	(void)unused;
	for (;;) {
		pi = find_prop(&a);
		if (!pi) {
			sleep(30);
			continue;
		}
		for (;;) {
			uint32_t serial = __atomic_load_n(&pi->serial, __ATOMIC_ACQUIRE);

			if (!(serial & 1)) {	/* odd: being written */
				memcpy(value, pi->value, sizeof(value));
				value[sizeof(value) - 1] = 0;
				__atomic_thread_fence(__ATOMIC_ACQUIRE);
				if (__atomic_load_n(&pi->serial, __ATOMIC_RELAXED) != serial)
					continue;
				if (strcmp(value, last)) {
					strcpy(last, value);
					send_screen(value);
				}
			}
			if (syscall(SYS_futex, &pi->serial, FUTEX_WAIT, serial, &timeout, NULL, 0) &&
			    errno == ETIMEDOUT)
				break;	/* look it up again in case the area was replaced */
		}
		munmap((void *)a.map, a.size + sizeof(struct prop_area));
	}
	return NULL;
}

/* ---- actions ------------------------------------------------------------ */

static void spawn(char *const argv[])
{
	sigset_t none;
	pid_t pid = vfork();

	if (!pid) {
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);
		execvp(argv[0], argv);
		_exit(127);
	}
}

static void run(unsigned int id)
{
	char path[PATH_MAX], ms[16] = "";
	int fd, n;

	if (id) {
		snprintf(path, sizeof(path), "%s/active/run/%u", dir, id);
		if (!access(path, R_OK))
			spawn((char *[]){ "sh", path, NULL });
		return;
	}
	snprintf(path, sizeof(path), "%s/active/vibrate_ms", dir);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	n = read(fd, ms, sizeof(ms) - 1);
	close(fd);
	ms[n > 0 ? strspn(ms, "0123456789") : 0] = 0;
	if (atoi(ms) > 0)
		spawn((char *[]){ "cmd", "vibrator_manager", "synced", "-f", "oneshot", ms, NULL });
}

static void on_child(int sig) { (void)sig; }

int main(int argc, char **argv)
{
	struct sigaction sa = { .sa_handler = on_child, .sa_flags = SA_NOCLDSTOP };
	sigset_t chld, none;
	pthread_attr_t attr;
	pthread_t thread;
	char path[PATH_MAX], c;
	unsigned int id = 0;
	int fd, null, digits = 0;
	FILE *f;

	if (argc < 2) {
		fprintf(stderr, "usage: keymapd DIR [DEVICE [PROPERTY]]\n");
		return 2;
	}
	dir = argv[1];
	if (argc > 2)
		device = argv[2];
	if (argc > 3)
		property = argv[3];

	fd = open(device, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0) {
		perror(device);
		return 1;
	}
	setsid();
	umask(022);	/* what scripts usually expect */
	null = open("/dev/null", O_RDWR);
	dup2(null, 0);
	dup2(null, 1);
	dup2(null, 2);
	if (null > 2)
		close(null);
	snprintf(path, sizeof(path), "%s/daemon.pid", dir);
	f = fopen(path, "we");
	if (f) {
		fprintf(f, "%d\n", getpid());
		fclose(f);
	}

	/* SIGCHLD only gets through while the main thread is in ppoll(). */
	sigemptyset(&none);
	sigemptyset(&chld);
	sigaddset(&chld, SIGCHLD);
	pthread_sigmask(SIG_BLOCK, &chld, NULL);
	sigaction(SIGCHLD, &sa, NULL);

	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 65536);
	pthread_create(&thread, &attr, watch_screen, NULL);

	for (;;) {
		struct pollfd p = { .fd = fd, .events = POLLIN };
		int n = ppoll(&p, 1, NULL, &none);
		int interrupted = n < 0 && errno == EINTR;

		/* Changes errno, so only after looking at it. */
		while (waitpid(-1, NULL, WNOHANG) > 0)
			;
		if (interrupted)
			continue;
		/* Device gone: leave instead of spinning. */
		if (n < 0 || !(p.revents & POLLIN))
			return 1;
		while (read(fd, &c, 1) == 1) {
			if (c >= '0' && c <= '9') {
				id = id * 10 + (c - '0');
				digits++;
			} else {
				if (c == '\n' && digits)
					run(id);
				id = digits = 0;
			}
		}
	}
}
