/* Hotkey Daemon, originally by aaronamk
 * Copyright (c) 2021 Aaron Klein
 * Copyright (c) 2026 The Silver Age
 */
#define _GNU_SOURCE
#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/major.h>
#include <linux/vt.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>
#include <libevdev/libevdev-uinput.h>

#define VERSION "v1.0.1"
#define LENGTH(a) (sizeof(a) / sizeof((a)[0]))
#define ACTIVE_VT "/sys/class/tty/tty0/active"
typedef char modifier_mask_fits[LENGTH(mods) <= sizeof(unsigned) * CHAR_BIT ? 1 : -1];

struct keyboard {
	struct libevdev *input;
	struct libevdev_uinput *output;
	bool grabbed;
	bool waiting;
	unsigned busy;
	int64_t retry_at;
	const struct binding *consumed[KEY_CNT];
};

static struct keyboard keyboards[MAX_DEVICES];
static struct keyboard *tap;
static key_code tap_key;
enum { VT, OWNER, STOP, FIRST_KEYBOARD };
static struct pollfd fds[FIRST_KEYBOARD + MAX_DEVICES] = {
	[VT] = { .fd = -1, .events = POLLPRI },
	[OWNER] = { .fd = -1, .events = POLLIN },
	[STOP] = { .fd = -1, .events = POLLIN },
};
static sigset_t original_mask;

static int number(const char *s, int max) {
	char *end;
	if (!s || *s < '0' || *s > '9') return 0;
	errno = 0;
	long n = strtol(s, &end, 10);
	return !errno && !*end && n > 0 && n <= max ? (int)n : 0;
}

static int detect_vt(void) {
	int vt = number(getenv("XDG_VTNR"), MAX_NR_CONSOLES);
	if (vt) return vt;
	/* Resolve the controlling terminal even when stdin is redirected. */
	int fd = open("/dev/tty", O_RDONLY | O_NOCTTY | O_CLOEXEC);
	if (fd < 0) return 0;
	unsigned dev;
	if (ioctl(fd, TIOCGDEV, &dev) == 0 && major(dev) == TTY_MAJOR &&
	    minor(dev) <= MAX_NR_CONSOLES) vt = minor(dev);
	close(fd);
	return vt;
}

static int active_vt(void) {
	char buf[32];
	ssize_t n = pread(fds[VT].fd, buf, sizeof buf - 1, 0);
	if (n < 0) return -errno;
	buf[n] = '\0';
	buf[strcspn(buf, "\n")] = '\0';
	int vt = strncmp(buf, "tty", 3) ? 0 : number(buf + 3, MAX_NR_CONSOLES);
	return vt ? vt : -EINVAL;
}

static bool launch(const struct binding *binding) {
	/* A switch or exit may have arrived while draining keyboard events. */
	if (poll(fds, FIRST_KEYBOARD, 0) != 0) return false;
	posix_spawnattr_t attr;
	pid_t pid;
	int rc = posix_spawnattr_init(&attr);
	if (!rc) {
		rc = posix_spawnattr_setsigmask(&attr, &original_mask);
		if (!rc) rc = posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID |
		                                      POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_RESETIDS);
		if (!rc) rc = posix_spawnp(&pid, binding->cmd[0], NULL, &attr,
		                           (char *const *)binding->cmd, environ);
		posix_spawnattr_destroy(&attr);
	}
	if (rc) fprintf(stderr, "%s: %s\n", binding->cmd[0], strerror(rc));
	return rc == 0;
}

/* libevdev tracks each physical key, including changes during resync. */
static bool pressed(key_code key) {
	for (size_t i = 0; i < LENGTH(keyboards); i++) {
		struct keyboard *kb = &keyboards[i];
		if (kb->grabbed && libevdev_get_event_value(kb->input, EV_KEY, key))
			return true;
	}
	return false;
}

static unsigned modifiers(void) {
	unsigned mask = 0;
	for (size_t i = 0; i < LENGTH(mods); i++)
		for (size_t j = 0; j < LENGTH(mods[i]); j++)
			if (pressed(mods[i][j])) mask |= 1u << (LENGTH(mods) - 1 - i);
	return mask;
}

static bool is_modifier(key_code key) {
	for (size_t i = 0; i < LENGTH(mods); i++)
		for (size_t j = 0; j < LENGTH(mods[i]); j++)
			if (mods[i][j] == key) return true;
	return false;
}

/* A press owns its repeats and release, even if the modifiers change. */
static bool handle_key(struct keyboard *kb, key_code key, int value, bool sync) {
	if (key >= KEY_CNT) return false;
	if (tap != kb || tap_key != key) tap = NULL;
	const struct binding *held = kb->consumed[key];
	if (held) {
		if (!value) kb->consumed[key] = NULL;
		if (!sync && value == 2 && held->repeat && modifiers() == held->mod_mask)
			launch(held);
		return true;
	}
	if (sync || value == 2) return false;

	if (value == 1) {
		if (is_modifier(key)) {
			tap = kb;
			tap_key = key;
			return false;
		}
	} else {
		if (!tap) return false;
		tap = NULL;
	}

	unsigned mask = modifiers();
	for (size_t i = 0; i < LENGTH(bindings); i++) {
		const struct binding *b = &bindings[i];
		if (b->key != key || b->mod_mask != mask) continue;
		if (!launch(b) || !value) return false;
		kb->consumed[key] = b;
		return true;
	}
	return false;
}

static int drain(struct keyboard *kb) {
	struct input_event ev;
	unsigned flags = LIBEVDEV_READ_FLAG_NORMAL;
	for (;;) {
		int rc = libevdev_next_event(kb->input, flags, &ev);
		if (rc == -EAGAIN) {
			if (flags == LIBEVDEV_READ_FLAG_NORMAL) return 0;
			flags = LIBEVDEV_READ_FLAG_NORMAL;
			continue;
		}
		if (rc < 0) return rc;
		if (rc == LIBEVDEV_READ_STATUS_SYNC && flags == LIBEVDEV_READ_FLAG_NORMAL) {
			if (kb->grabbed) tap = NULL;
			flags = LIBEVDEV_READ_FLAG_SYNC;
			continue;
		}
		if (!kb->grabbed) continue;
		if (ev.type == EV_KEY && handle_key(kb, ev.code, ev.value, flags == LIBEVDEV_READ_FLAG_SYNC))
			continue;
		rc = libevdev_uinput_write_event(kb->output, ev.type, ev.code, ev.value);
		if (rc < 0) return rc;
	}
}

/* Seed the clone from the drained input state, before forwarding new events. */
static int copy_state(struct keyboard *kb) {
	static const struct { unsigned type, count; } inputs[] = {
		{ EV_KEY, KEY_CNT }, { EV_SW, SW_CNT }, { EV_ABS, ABS_MT_SLOT },
	};
	int rc, value;
	for (size_t i = 0; i < LENGTH(inputs); i++) {
		for (unsigned code = 0; code < inputs[i].count; code++) {
			if (!libevdev_fetch_event_value(kb->input, inputs[i].type, code, &value)) continue;
			rc = libevdev_uinput_write_event(kb->output, inputs[i].type, code, value);
			if (rc < 0) return rc;
		}
	}

	/* Slot-based multitouch has per-slot state. Restore the selected slot last. */
	int slots = libevdev_get_num_slots(kb->input);
	for (int slot = 0; slot < slots; slot++) {
		rc = libevdev_uinput_write_event(kb->output, EV_ABS, ABS_MT_SLOT, slot);
		if (rc < 0) return rc;
		if (libevdev_fetch_slot_value(kb->input, slot, ABS_MT_TRACKING_ID, &value)) {
			rc = libevdev_uinput_write_event(kb->output, EV_ABS, ABS_MT_TRACKING_ID, value);
			if (rc < 0) return rc;
		}
		for (unsigned code = ABS_MT_SLOT + 1; code <= ABS_MAX; code++) {
			if (code == ABS_MT_TRACKING_ID || !libevdev_fetch_slot_value(kb->input, slot, code, &value))
				continue;
			rc = libevdev_uinput_write_event(kb->output, EV_ABS, code, value);
			if (rc < 0) return rc;
		}
	}
	if (slots > 0) {
		rc = libevdev_uinput_write_event(kb->output, EV_ABS, ABS_MT_SLOT,
		                                libevdev_get_current_slot(kb->input));
		if (rc < 0) return rc;
	}
	return libevdev_uinput_write_event(kb->output, EV_SYN, SYN_REPORT, 0);
}

static void disconnect_keyboard(struct keyboard *kb, struct pollfd *p) {
	if (tap == kb) tap = NULL;
	if (p->fd >= 0) close(p->fd); /* releases the exclusive grab */
	*p = (struct pollfd){ .fd = -1, .events = POLLIN };
	if (kb->input) libevdev_free(kb->input);
	if (kb->output) libevdev_uinput_destroy(kb->output);
	*kb = (struct keyboard){0};
}

/* Return a retry delay in milliseconds, zero on success, or a negative errno. */
static int connect_keyboard(struct keyboard *kb, struct pollfd *p, const char *path) {
	if (p->fd < 0) {
		p->fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (p->fd < 0) {
			if (errno != ENOENT) return -errno;
			if (!kb->waiting) fprintf(stderr, "Waiting for %s\n", path);
			kb->waiting = true;
			return 1000;
		}
		int rc = libevdev_new_from_fd(p->fd, &kb->input);
		if (rc < 0) return rc;
		if (!libevdev_has_event_type(kb->input, EV_KEY)) return -EINVAL;
		rc = libevdev_uinput_create_from_device(kb->input, LIBEVDEV_UINPUT_OPEN_MANAGED,
		                                       &kb->output);
		if (rc < 0) return rc;
		if (fcntl(libevdev_uinput_get_fd(kb->output), F_SETFD, FD_CLOEXEC) < 0)
			return -errno;
		/* Give consumers time to discover the virtual keyboard before grabbing. */
		return 1000;
	}

	/* Another grab may have hidden releases since we opened the device. */
	struct input_event ev;
	int rc = libevdev_next_event(kb->input, LIBEVDEV_READ_FLAG_FORCE_SYNC, &ev);
	if (rc < 0) return rc;
	rc = drain(kb);
	if (rc < 0) return rc;
	for (int key = 0; key < KEY_CNT; key++)
		if (libevdev_get_event_value(kb->input, EV_KEY, key)) return 50;
	rc = libevdev_has_event_pending(kb->input);
	if (rc != 0) return rc < 0 ? rc : 50;
	rc = libevdev_grab(kb->input, LIBEVDEV_GRAB);
	if (rc == -EBUSY) {
		if (++kb->busy == 3) fprintf(stderr, "%s: busy, retrying\n", path);
		return kb->busy < 3 ? 50 : 1000;
	}
	if (rc < 0) return rc;
	kb->grabbed = true;
	return copy_state(kb);
}

static int64_t now_ms(void) {
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static void release_all(int count) {
	for (int i = 0; i < count; i++)
		disconnect_keyboard(&keyboards[i], &fds[FIRST_KEYBOARD + i]);
}

static int run(int vt, int count, char **paths) {
	bool active = !vt;
	int timeout = 0;
	for (;;) {
		if (poll(fds, FIRST_KEYBOARD + count, timeout) < 0) {
			if (errno == EINTR) continue;
			perror("poll");
			return EXIT_FAILURE;
		}
		if (fds[STOP].revents || fds[OWNER].revents) return EXIT_SUCCESS;

		/* Read once on startup, then only on sysfs change notifications. */
		if (vt && (timeout == 0 || fds[VT].revents)) {
			int current = active_vt();
			if (current < 0) {
				fprintf(stderr, "%s: %s\n", ACTIVE_VT, strerror(-current));
				return EXIT_FAILURE;
			}
			/* A switch away and back can coalesce into one notification. */
			if (active) release_all(count);
			active = current == vt;
		}
		timeout = -1;
		if (!active) continue;

		int64_t now = now_ms();
		for (int i = 0; i < count; i++) {
			struct keyboard *kb = &keyboards[i];
			struct pollfd *p = &fds[FIRST_KEYBOARD + i];
			int rc = 0;
			if (p->revents & (POLLHUP | POLLERR)) rc = -ENODEV;
			else if (p->revents) rc = drain(kb);
			if (!rc && !kb->grabbed && now >= kb->retry_at)
				rc = connect_keyboard(kb, p, paths[i]);
			if (rc < 0) {
				fprintf(stderr, "%s: %s\n", paths[i], strerror(-rc));
				if (rc != -ENODEV) return EXIT_FAILURE;
				disconnect_keyboard(kb, p);
				rc = 1000;
			}
			if (rc > 0) kb->retry_at = now + rc;
			if (!kb->grabbed && (timeout < 0 || kb->retry_at - now < timeout))
				timeout = kb->retry_at - now;
		}
	}
}

static int usage(const char *name, int status) {
	fprintf(status ? stderr : stdout,
	        "Usage: %s [-a | -t VT] [-p PID] DEVICE...\n"
	        "  -a      Run across all VTs\n"
	        "  -t VT   Set the originating VT (default: detect)\n"
	        "  -p PID  Exit when this process exits\n"
	        "  -h      Show help\n"
	        "  -V      Show version\n", name);
	return status;
}

int main(int argc, char **argv) {
	/* Prevent inspection of a privileged instance by the invoking user. */
	if ((getgid() != getegid() || getuid() != geteuid()) &&
	    prctl(PR_SET_DUMPABLE, 0L, 0L, 0L, 0L) < 0) {
		perror("PR_SET_DUMPABLE");
		return EXIT_FAILURE;
	}

	int opt, vt = 0, pid = 0;
	bool all = false;
	while ((opt = getopt(argc, argv, "at:p:hV")) != -1) {
		switch (opt) {
		case 'a': all = true; break;
		case 't':
			vt = number(optarg, MAX_NR_CONSOLES);
			if (!vt) return usage(argv[0], EXIT_FAILURE);
			break;
		case 'p':
			pid = number(optarg, INT_MAX);
			if (!pid) return usage(argv[0], EXIT_FAILURE);
			break;
		case 'V': printf("%s %s\n", argv[0], VERSION); return EXIT_SUCCESS;
		case 'h': return usage(argv[0], EXIT_SUCCESS);
		default: return usage(argv[0], EXIT_FAILURE);
		}
	}
	int count = argc - optind;
	if ((all && vt) || !count || count > MAX_DEVICES) return usage(argv[0], EXIT_FAILURE);
	if (!all) {
		if (!vt) vt = detect_vt();
		if (!vt) {
			fprintf(stderr, "Cannot determine virtual terminal. Use -t VT or -a.\n");
			return EXIT_FAILURE;
		}
		fds[VT].fd = open(ACTIVE_VT, O_RDONLY | O_CLOEXEC);
		if (fds[VT].fd < 0) {
			perror(ACTIVE_VT);
			return EXIT_FAILURE;
		}
	}
	if (pid) {
		fds[OWNER].fd = syscall(SYS_pidfd_open, pid, 0);
		if (fds[OWNER].fd < 0) {
			perror("pidfd_open");
			return EXIT_FAILURE;
		}
	}

	/* Wait for shutdown in poll even when all keyboards are inactive. */
	sigset_t signals;
	sigemptyset(&signals);
	sigaddset(&signals, SIGINT);
	sigaddset(&signals, SIGTERM);
	sigaddset(&signals, SIGHUP);
	if (sigprocmask(SIG_BLOCK, &signals, &original_mask) < 0 ||
	    (fds[STOP].fd = signalfd(-1, &signals, SFD_CLOEXEC)) < 0) {
		perror("shutdown signals");
		return EXIT_FAILURE;
	}
	struct sigaction reap = { .sa_handler = SIG_DFL, .sa_flags = SA_NOCLDWAIT };
	sigemptyset(&reap.sa_mask);
	if (sigaction(SIGCHLD, &reap, NULL) < 0) {
		perror("sigaction");
		return EXIT_FAILURE;
	}

	for (int i = 0; i < count; i++)
		fds[FIRST_KEYBOARD + i] = (struct pollfd){ .fd = -1, .events = POLLIN };
	int status = run(vt, count, argv + optind);
	release_all(count);
	for (int i = 0; i < FIRST_KEYBOARD; i++)
		if (fds[i].fd >= 0) close(fds[i].fd);
	return status;
}
