// SPDX-License-Identifier: GPL-2.0-only
#include <errno.h>
#include <fcntl.h>
#include <linux/if_tun.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "../tap_vdpa_uapi.h"

static void usage(const char *program)
{
	fprintf(stderr,
		"usage: %s [--detach] VDPA_NAME QUEUE_PAIRS\n", program);
}

static int parse_pairs(const char *text, unsigned int *pairs)
{
	char *end;
	unsigned long value;

	errno = 0;
	value = strtoul(text, &end, 10);
	if (errno || *text == '\0' || *end != '\0' || value == 0 ||
	    value > 65535)
		return -1;
	*pairs = value;
	return 0;
}

static int open_tap_queue(const char *name)
{
	struct ifreq ifr = { 0 };
	int fd;

	fd = open("/dev/net/tun", O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0)
		return -1;
	ifr.ifr_flags = IFF_TAP | IFF_NO_PI | IFF_MULTI_QUEUE;
	if (snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", name) >=
	    (int)sizeof(ifr.ifr_name)) {
		errno = ENAMETOOLONG;
		close(fd);
		return -1;
	}
	if (ioctl(fd, TUNSETIFF, &ifr) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static int queue_ioctl(int ctl, unsigned long command, const char *name,
		       unsigned int pair, int tap_fd)
{
	struct tap_vdpa_queue_req req = {
		.queue_pair = pair,
		.tap_fd = tap_fd,
	};

	if (snprintf(req.vdpa_name, sizeof(req.vdpa_name), "%s", name) >=
	    (int)sizeof(req.vdpa_name)) {
		errno = ENAMETOOLONG;
		return -1;
	}
	return ioctl(ctl, command, &req);
}

int main(int argc, char **argv)
{
	bool detach = false;
	const char *name;
	unsigned int pairs, attached = 0, i;
	int ctl, *tap_fds = NULL;
	int status = EXIT_FAILURE;

	if (argc == 4 && !strcmp(argv[1], "--detach")) {
		detach = true;
		argv++;
		argc--;
	}
	if (argc != 3 || parse_pairs(argv[2], &pairs)) {
		usage(argv[0]);
		return EXIT_FAILURE;
	}
	name = argv[1];
	ctl = open(TAP_VDPA_CTL_DEVICE, O_RDWR | O_CLOEXEC);
	if (ctl < 0) {
		perror(TAP_VDPA_CTL_DEVICE);
		return EXIT_FAILURE;
	}

	if (detach) {
		for (i = 0; i < pairs; i++) {
			if (queue_ioctl(ctl, TAP_VDPA_IOC_DETACH_QUEUE,
					name, i, -1) < 0) {
				fprintf(stderr, "detach pair %u: %s\n", i,
					strerror(errno));
				goto out;
			}
		}
		printf("detached %u TAP queue pair(s) from %s\n", pairs, name);
		status = EXIT_SUCCESS;
		goto out;
	}

	tap_fds = calloc(pairs, sizeof(*tap_fds));
	if (!tap_fds) {
		perror("calloc");
		goto out;
	}
	for (i = 0; i < pairs; i++)
		tap_fds[i] = -1;
	for (i = 0; i < pairs; i++) {
		tap_fds[i] = open_tap_queue(name);
		if (tap_fds[i] < 0) {
			fprintf(stderr, "attach TAP queue %u: %s\n", i,
				strerror(errno));
			goto rollback;
		}
		if (queue_ioctl(ctl, TAP_VDPA_IOC_ATTACH_QUEUE, name, i,
				tap_fds[i]) < 0) {
			fprintf(stderr, "attach vDPA pair %u: %s\n", i,
				strerror(errno));
			goto rollback;
		}
		attached++;
	}
	printf("attached %u TAP queue pair(s) to %s\n", pairs, name);
	status = EXIT_SUCCESS;
	goto close_fds;

rollback:
	while (attached > 0) {
		attached--;
		queue_ioctl(ctl, TAP_VDPA_IOC_DETACH_QUEUE, name, attached, -1);
	}
close_fds:
	for (i = 0; i < pairs; i++)
		if (tap_fds[i] >= 0)
			close(tap_fds[i]);
out:
	free(tap_fds);
	close(ctl);
	return status;
}
