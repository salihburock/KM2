// SPDX-License-Identifier: GPL-2.0
// Emulator test: press a fake button. usage: kmpress CODE HOLD_MS [COUNT GAP_MS]
#include <fcntl.h>
#include <linux/uinput.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	struct uinput_user_dev u = { .name = "test-down" };
	struct input_event e[2] = { { .type = EV_KEY }, { .type = EV_SYN } };
	int fd = open("/dev/uinput", O_RDWR), n = argc > 3 ? atoi(argv[3]) : 1;

	if (argc < 3 || fd < 0)
		return 1;
	e[0].code = atoi(argv[1]);
	ioctl(fd, UI_SET_EVBIT, EV_KEY);
	ioctl(fd, UI_SET_KEYBIT, e[0].code);
	write(fd, &u, sizeof(u));
	ioctl(fd, UI_DEV_CREATE);
	usleep(200000);
	while (n--) {
		e[0].value = 1;
		write(fd, e, sizeof(e));
		usleep(atoi(argv[2]) * 1000);
		e[0].value = 0;
		write(fd, e, sizeof(e));
		usleep(argc > 4 ? atoi(argv[4]) * 1000 : 50000);
	}
	return 0;
}
