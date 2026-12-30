// SPDX-License-Identifier: GPL-2.0
// Emulator test for keymap.ko: fake buttons (uinput) and torch LEDs (uleds).
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define UP 115
#define DN 114
#define PW 116

static int gpio, pon, led[3], ev[3] = { -1, -1, -1 }, lst = -1;
static const char *tag = "gpv";
static char got[8192];
static int fails, passes;
static const char *up_name = "test-up", *dn_name = "test-down";

static void ms(double t) { struct timespec s = { t / 1000, (long)(t * 1e6) % 1000000000L }; nanosleep(&s, 0); }
static double now(void) { struct timespec s; clock_gettime(CLOCK_MONOTONIC, &s); return s.tv_sec * 1e3 + s.tv_nsec / 1e6; }

static int mkdev(const char *name, const int *keys, int n)
{
	struct uinput_user_dev u = { 0 };
	int fd = open("/dev/uinput", O_RDWR | O_NONBLOCK), i;
	if (fd < 0) { perror("uinput"); exit(1); }
	strcpy(u.name, name); u.id.bustype = BUS_HOST;
	ioctl(fd, UI_SET_EVBIT, EV_KEY);
	for (i = 0; i < n; i++) ioctl(fd, UI_SET_KEYBIT, keys[i]);
	write(fd, &u, sizeof u);
	if (ioctl(fd, UI_DEV_CREATE)) { perror("create"); exit(1); }
	return fd;
}
static int mkled(const char *name)
{
	struct { char name[64]; int max; } u = { "", 500 };
	int fd = open("/dev/uleds", O_RDWR | O_NONBLOCK);
	strcpy(u.name, name);
	if (fd < 0 || write(fd, &u, sizeof u) != sizeof u) { perror("uleds"); exit(1); }
	return fd;
}
static int openev(const char *want)
{
	char p[64], name[64]; int i, fd;
	for (i = 31; i >= 0; i--) {	/* newest first: ours, not a real one */
		sprintf(p, "/dev/input/event%d", i);
		fd = open(p, O_RDONLY | O_NONBLOCK);
		if (fd < 0) continue;
		name[0] = 0; ioctl(fd, EVIOCGNAME(64), name);
		if (!strcmp(name, want)) return fd;
		close(fd);
	}
	return -1;
}
static void key(int code, int v)
{
	struct input_event e[2] = { { .type = EV_KEY, .code = code, .value = v }, { .type = EV_SYN } };
	write(code == UP ? gpio : pon, e, sizeof e);
}
static int wr(const char *s) { int fd = open("/dev/keymap", O_WRONLY), r; if (fd < 0) return -errno; r = write(fd, s, strlen(s)); r = r < 0 ? -errno : 0; close(fd); return r; }
static void add(const char *f, ...) { va_list a; size_t n = strlen(got); va_start(a, f); vsnprintf(got + n, sizeof got - n, f, a); va_end(a); }

// Collect everything that happens during t ms.
static void collect(double t)
{
	double end = now() + t;
	while (now() < end) {
		struct pollfd p[7]; int i, n = 0, src[7];
		for (i = 0; i < 3; i++) if (ev[i] >= 0) { p[n].fd = ev[i]; p[n].events = POLLIN; src[n++] = i; }
		for (i = 0; i < 3; i++) { p[n].fd = led[i]; p[n].events = POLLIN; src[n++] = 3 + i; }
		if (lst >= 0) { p[n].fd = lst; p[n].events = POLLIN; src[n++] = 6; }
		int left = end - now(); if (left < 0) left = 0;
		if (poll(p, n, left) <= 0) continue;
		for (i = 0; i < n; i++) if (p[i].revents & POLLIN) {
			if (src[i] < 3) {
				struct input_event e;
				while (read(p[i].fd, &e, sizeof e) == sizeof e)
					if (e.type == EV_KEY) add("%c%d%c ", tag[src[i]], e.code, "-+r"[e.value]);
			} else if (src[i] < 6) {
				int b; if (read(p[i].fd, &b, 4) == 4) add("L%d=%d ", src[i] - 3, b);
			} else {
				char b[65]; int r = read(p[i].fd, b, 64), j;
				if (r > 0) { b[r] = 0; for (j = 0; j < r; j++) if (b[j] == '\n') b[j] = ','; add("R%s ", b); }
			}
		}
	}
}
// The helper's events and the rest arrive independently, so put them first.
static void helper_first(void)
{
	char h[sizeof got] = "", r[sizeof got] = "", *t;
	for (t = strtok(got, " "); t; t = strtok(0, " ")) { strcat(*t == 'R' ? h : r, t); strcat(*t == 'R' ? h : r, " "); }
	snprintf(got, sizeof got, "%s%s", h, r);
}
static void expect(const char *name, const char *want)
{
	int ok; size_t n = strlen(got);
	helper_first();
	if (n) got[n - 1] = 0;
	ok = !strcmp(got, want);
	printf("%s  %-46s %s%s%s\n", ok ? "PASS" : "FAIL", name, got, ok ? "" : "   WANTED ", ok ? "" : want);
	if (ok) passes++; else fails++;
	got[0] = 0;
}
static void check(const char *name, int ok) { printf("%s  %s\n", ok ? "PASS" : "FAIL", name); if (ok) passes++; else fails++; }
static void listen_on(int on) { if (on) lst = open("/dev/keymap", O_RDONLY | O_NONBLOCK); else { close(lst); lst = -1; } }
static const char *params = "allow_virtual=1 buttons=test-up,test-down";
static int insmod(void) { int fd = open("/keymap.ko", O_RDONLY), r = syscall(SYS_finit_module, fd, params, 0); if (r) perror("insmod"); close(fd); return r; }
static int rmmod(void) { int r = syscall(SYS_delete_module, "keymap", O_NONBLOCK); return r ? -errno : 0; }
static long stat_of(const char *name)
{
	char b[1100], *p; int fd = open("/sys/class/misc/keymap/stats", O_RDONLY), r = read(fd, b, sizeof b - 1);
	close(fd); b[r > 0 ? r : 0] = 0; p = strstr(b, name);
	return p ? atol(p + strlen(name)) : -1;
}
static int held(int fd) { unsigned char k[KEY_MAX / 8 + 1] = { 0 }; int i, n = 0; ioctl(fd, EVIOCGKEY(sizeof k), k); for (i = 0; i < KEY_MAX; i++) n += k[i / 8] >> (i % 8) & 1; return n; }

#define CFG "config\nhold_ms 400\ndouble_ms 300\ntorch 50 200\nvibrate 1\n"

static volatile int stop;
static void *storm(void *a)
{
	int code = (long)a; unsigned s = code;
	/* Any other key or config change rightly cancels a pending press, so
	 * power and volume down come only now and then. */
	while (!stop) {
		if (code == UP && rand_r(&s) % 3 == 0) {	/* quick double tap */
			key(code, 1); ms(15); key(code, 0); ms(25);
			key(code, 1); ms(15); key(code, 0); ms(120);
			continue;
		}
		if (code == UP && rand_r(&s) % 2) {		/* clear hold */
			key(code, 1); ms(130); key(code, 0); ms(20);
			continue;
		}
		key(code, 1); ms(code == PW ? 20 : rand_r(&s) % 1000 / 6.0);
		key(code, 0); ms(rand_r(&s) % 1000 / (code == PW ? 0.5 : code == DN ? 1.5 : 10.0));
	}
	return 0;
}
static void *fiddle(void *a)
{
	unsigned s = 7;
	(void)a;
	while (!stop) {
		switch (rand_r(&s) % 7) {
		case 0: wr("enable 0"); break;
		case 1: case 2: wr("enable 1"); break;
		case 3: wr("screen 2"); break;
		case 4: wr("screen 3"); break;
		case 5: wr("screen 2"); wr("enable 1"); wr("config\nhold_ms 100\ndouble_ms 100\nvibrate 1\nmap 115 hold any torch\nmap 114 hold any run 7\nmap 114 double any key 164\nmap 115 double any key 163\n"); break;
		case 6: wr("enable 1"); wr("config\nhold_ms 100\nmap 115 tap any run 3\nmap 114 hold on torch\n"); break;
		}
		/* bursts, then a pause */
		ms(rand_r(&s) % 4 ? rand_r(&s) % 20 : rand_r(&s) % 900);
	}
	return 0;
}
static void *reader(void *a)
{
	(void)a;
	while (!stop) { int fd = open("/dev/keymap", O_RDONLY | O_NONBLOCK), i; char b[7];
		for (i = 0; fd >= 0 && i < 40 && !stop; i++) { read(fd, b, sizeof b); ms(3); }
		if (fd >= 0) close(fd);
		ms(20); }
	return 0;
}

int main(int argc, char **argv)
{
	int part = argc > 1 ? atoi(argv[1]) : 0; /* 0 = all, 1 = behaviour, 2 = random input, 3 = load/unload, 5 = timer race, 6 = impostor buttons */
	int k1[] = { UP }, k2[] = { PW, DN }, i, r;
	pthread_t t[6]; char s[1100]; double t0;
	int hold = 0, tap = 0, bad = 0; long down = 0, up = 0;

	setbuf(stdout, 0);
	if (part == 6) { up_name = "gpio-keys"; dn_name = "qpnp_pon"; params = ""; }
	gpio = mkdev(up_name, k1, 1); pon = mkdev(dn_name, k2, 2);
	led[0] = mkled("led:torch_0"); led[1] = mkled("led:torch_1"); led[2] = mkled("led:switch_2");
	ms(200);
	if (insmod()) return 1;
	ms(300);
	ev[0] = openev(up_name); ev[1] = openev(dn_name); ev[2] = openev("keymap-virtual");
	check("devices and /dev/keymap exist", ev[0] >= 0 && ev[1] >= 0 && ev[2] >= 0 && !access("/dev/keymap", F_OK));

	collect(50); got[0] = 0; /* the LEDs report their initial 0 once */
	if (part == 6) {
		/* Same names as the real buttons, but made in software. */
		check("config accepted", !wr("config\nhold_ms 100\nmap 115 hold any torch\nmap 114 hold any run 1\nmap 115 tap any run 2\n"));
		listen_on(1);
		key(UP, 1); collect(200); key(UP, 0); collect(50); expect("impostor volume up: untouched, no torch", "g115+ g115-");
		key(DN, 1); collect(200); key(DN, 0); collect(50); expect("impostor volume down: nothing run", "p114+ p114-");
		key(UP, 1); collect(20); key(UP, 0); collect(50); expect("impostor tap: nothing run", "g115+ g115-");
		check("driver saw none of it", stat_of("events ") == 0);
		listen_on(0);
		goto done;
	}
	if (part && part != 1) goto races;
	key(UP, 1); collect(50); key(UP, 0); collect(50); expect("no config: buttons untouched", "g115+ g115-");

	check("config accepted", !wr(CFG "map 115 hold on torch\nmap 114 hold on run 1\n"));
	listen_on(1);
	key(UP, 1); collect(100); expect("tap: nothing sent while undecided", "");
	key(UP, 0); collect(50); expect("tap: original sent on release", "v115+ v115-");
	key(UP, 1); collect(380); expect("hold: nothing before 400 ms", "");
	collect(120); expect("hold: torch on at 400 ms", "R0, L0=50 L1=200 L2=255");
	key(UP, 0); collect(50); expect("hold: release swallowed", "");
	key(UP, 1); collect(500); key(UP, 0); collect(30); expect("hold again: torch off", "R0, L2=0");
	key(DN, 1); collect(500); key(DN, 0); collect(30); expect("voldown hold: vibrate + run 1", "R0,1,");
	key(DN, 1); collect(50); key(DN, 0); collect(30); expect("voldown tap", "v114+ v114-");

	key(PW, 1); collect(30); key(DN, 1); collect(500); key(DN, 0); key(PW, 0); collect(30);
	expect("power then voldown (screenshot): native", "p116+ p114+ p114- p116-");
	key(DN, 1); collect(50); key(PW, 1); collect(40); expect("voldown then power: voldown sent at once", "p116+ v114+");
	collect(500); key(DN, 0); collect(20); key(PW, 0); collect(30); expect("  ... and held until release", "v114- p116-");
	key(UP, 1); collect(50); key(DN, 1); collect(500); expect("both volume keys: both held", "p114+ v115+");
	key(UP, 0); collect(20); key(DN, 0); collect(30); expect("  ... both released", "v115- p114-");

	wr("screen 3"); key(UP, 1); collect(500); key(UP, 0); collect(30); expect("always-on display: 'on' bind inactive", "g115+ g115-");
	wr("screen 1"); key(UP, 1); collect(500); key(UP, 0); collect(30); expect("screen off: 'on' bind inactive", "g115+ g115-");
	wr("screen 2");
	listen_on(0); key(DN, 1); collect(500); key(DN, 0); collect(30); expect("helper missing: run bind is a normal key", "p114+ p114-");
	key(UP, 1); collect(500); key(UP, 0); collect(30); expect("helper missing: torch still works", "L2=255");
	key(UP, 1); collect(500); key(UP, 0); collect(30); expect("  ... and off", "L2=0");
	listen_on(1);

	wr(CFG "map 115 hold any torch\nmap 115 hold on none\nmap 115 double any key 164\nmap 114 double on run 12\n");
	wr("screen 3"); key(UP, 1); collect(500); key(UP, 0); collect(30); expect("'any' + 'on': torch with screen off", "R0, L2=255");
	wr("screen 2"); key(UP, 1); collect(500); key(UP, 0); collect(30); expect("'any' + 'on': none with screen on", "");
	key(UP, 1); collect(40); key(UP, 0); collect(80); key(UP, 1); collect(30); expect("double tap: play/pause", "R0, v164+ v164-");
	collect(500); key(UP, 0); collect(350); expect("  ... second release swallowed", "");
	key(UP, 1); collect(40); key(UP, 0); collect(270); expect("single tap waits for a second one", "");
	collect(80); expect("  ... then arrives", "v115+ v115-");
	key(UP, 1); collect(40); key(UP, 0); collect(40); key(PW, 1); collect(20); key(PW, 0); collect(20); expect("tap then power: tap sent at once", "p116+ v115+ v115- p116-");
	key(DN, 1); collect(500); expect("hold without hold bind: key held down", "v114+");
	key(DN, 0); collect(350); expect("  ... until release", "v114-");
	wr("screen 3"); collect(1);
	key(UP, 1); collect(500); key(UP, 0); collect(30); expect("torch off again", "R0, L2=0"); wr("screen 2");

	wr(CFG "map 115 hold on torch\n");
	key(UP, 1); collect(100); wr("enable 0"); collect(20); expect("switched off mid-press: key sent", "v115+");
	collect(400); key(UP, 0); collect(20); expect("  ... and released", "v115-");
	key(UP, 1); collect(500); key(UP, 0); collect(20); expect("switched off: native", "g115+ g115-"); wr("enable 1");
	key(UP, 1); collect(100); wr(CFG "map 114 hold on none\n"); collect(20); expect("new config mid-press: key sent", "v115+");
	key(UP, 0); collect(20); expect("  ... and released", "v115-");
	wr(CFG "map 115 hold on torch\n");

	{
		const char *bad[] = { "", "x", "config\nhold_ms 5\n", "config\nhold_ms -1\n", "config\nmap 116 hold on torch\n", "config\nmap 115 hold on key 116\n",
			"config\nmap 115 hold on key 30\n", "config\nmap 115 hold on run\n", "config\nmap 115 hold on run 0\n", "config\nmap 115 hold on run 1000\n",
			"config\nmap 115 hold on\n", "config\nmap 115 hold on fire\n", "config\nmap 115 long on torch\n", "config\nmap 115 hold maybe torch\n",
			"config\ntorch 50 999\n", "config\nvibrate 2\n", "config\nfoo\n", "enable 5", "config\nmap 115 holdholdholdhold on torch\n" };
		int okbad = 1;
		for (i = 1; i < (int)(sizeof bad / sizeof *bad); i++) if (wr(bad[i]) != -EINVAL) { printf("  accepted: %s\n", bad[i]); okbad = 0; }
		char *big = malloc(5000); memset(big, 'a', 4999); big[4999] = 0; if (wr(big) != -EINVAL) okbad = 0;
		check("18 broken configs and an oversized one refused", okbad);
		listen_on(0); key(UP, 1); collect(500); key(UP, 0); collect(20); expect("old config still active after that", "L2=255");
	}
	listen_on(1); check("second reader refused", open("/dev/keymap", O_RDONLY) < 0 && errno == EBUSY);
	check("unload refused while helper runs", rmmod() == -EWOULDBLOCK || rmmod() == -EBUSY); listen_on(0);

	if (part == 1) goto done;
races:
	if (part == 3) goto reload;
	if (part == 2) goto storm;
	// Release right around the moment the hold timer fires.
	wr("config\nhold_ms 100\nmap 115 hold on key 164\n");

	for (i = 0; i < 300; i++) {
		key(UP, 1); ms(97 + i % 60 / 10.0); key(UP, 0); collect(12);
		if (!strcmp(got, "v164+ v164- ")) hold++; else if (!strcmp(got, "v115+ v115- ")) tap++; else { bad++; printf("  odd: %s\n", got); }
		got[0] = 0;
	}
	printf("      release/timer race: %d hold, %d tap, %d odd\n", hold, tap, bad);
	check("release/timer race: always exactly one result", !bad && hold && tap);

	if (part == 5) goto done;
storm:
	printf("      storm: random keys, configs, readers for 25 s\n");
	srand(1);
	pthread_create(&t[0], 0, storm, (void *)UP); pthread_create(&t[1], 0, storm, (void *)DN); pthread_create(&t[2], 0, storm, (void *)PW);
	pthread_create(&t[3], 0, fiddle, 0); pthread_create(&t[4], 0, reader, 0);
	t0 = now();
	while (now() - t0 < 25000) { char *c; got[0] = 0; collect(20); for (c = got; *c; c++) { if (*c == '+') down++; if (*c == '-') up++; } }
	stop = 1; for (i = 0; i < 5; i++) pthread_join(t[i], 0);
	got[0] = 0; collect(500); for (char *c = got; *c; c++) { if (*c == '+') down++; if (*c == '-') up++; }
	got[0] = 0;
	printf("      %ld presses, %ld releases seen\n", down, up);
	check("storm: every press released, nothing stuck", down == up && down > 100 && !held(ev[0]) && !held(ev[1]) && !held(ev[2]));

	printf("      during the storm: %ld taps, %ld doubles, %ld holds, %ld torch toggles, %ld dropped\n", stat_of("tap_actions "),
	       stat_of("double_actions "), stat_of("hold_actions ") - hold, stat_of("torch_toggles "), stat_of("dropped "));
	check("storm: really used taps, doubles, holds and torch", stat_of("tap_actions ") > 5 && stat_of("double_actions ") > 5 &&
	      stat_of("hold_actions ") - hold > 5 && stat_of("torch_toggles ") > 5);
	if (part == 2) goto done;
reload:
	stop = 0;
	pthread_create(&t[0], 0, storm, (void *)UP); pthread_create(&t[1], 0, storm, (void *)DN); pthread_create(&t[2], 0, storm, (void *)PW);
	close(ev[2]); ev[2] = -1; r = 0;
	long acts = 0;
	for (i = 0; i < 25; i++) { ms(400); acts += stat_of("hold_actions "); int q = rmmod(); if (q) { r++; printf("  rmmod %d\n", q); break; } ms(20); if (insmod()) { r++; break; } wr("config\nhold_ms 100\nmap 115 hold any torch\nmap 114 double any key 164\n"); }
	stop = 1; for (i = 0; i < 3; i++) pthread_join(t[i], 0);
	printf("      %ld hold actions during the cycles, %d failed load/unload\n", acts, r);
	check("25 unload/load cycles while keys are pressed", !r && acts >= 3);

	key(UP, 1); ms(20); ioctl(gpio, UI_DEV_DESTROY); ms(300);
	check("button device removed mid-press", access("/dev/keymap", F_OK) == 0);
	close(gpio); gpio = mkdev(up_name, k1, 1); ms(300);
	ev[2] = openev("keymap-virtual"); got[0] = 0; collect(20); got[0] = 0;
	wr(CFG "map 115 hold on key 164\n");
	key(UP, 1); collect(500); key(UP, 0); collect(20);
	{ close(ev[0]); ev[0] = -1; }
	expect("button device back: works again", "v164+ v164-");

done:
	i = open("/sys/class/misc/keymap/stats", O_RDONLY); r = read(i, s, sizeof s - 1); s[r > 0 ? r : 0] = 0; close(i);
	printf("--- stats\n%s", s);
	close(ev[2]);
	check("final unload", !rmmod());
	printf("RESULT %d passed, %d failed\n", passes, fails);
	return !!fails;
}
