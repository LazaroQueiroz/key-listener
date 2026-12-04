#define _GNU_SOURCE
#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <libgen.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include "key_listener.h"

/* For "repeat" shortcuts, like a keyboard's own auto-repeat. */
#define REPEAT_DELAY_MS    400
#define REPEAT_INTERVAL_MS 80

static const char *config_path;
static char *forced_devices[MAX_DEVICES];
static int n_forced;

static void usage(FILE *out)
{
	fprintf(out,
		"usage: key_listener [-c FILE] [-d DEVICE]...   run the shortcut daemon\n"
		"       key_listener --record                  print each key combination you press\n"
		"       key_listener --add 'COMMAND'           press a combination, bind it to COMMAND\n"
		"       key_listener --check                   validate the config and list shortcuts\n"
		"       key_listener --list-devices            list keyboards that would be used\n"
		"\n"
		"  -c, --config FILE   config file (default: ~/.config/key_listener/shortcuts.txt)\n"
		"  -d, --device PATH   only listen on PATH (repeatable; default: all keyboards)\n"
		"\n"
		"Config lines look like `SUPER+SHIFT+S: grim -g \"$(slurp)\" - | wl-copy`,\n"
		"`LID_CLOSE: swaylock -f` or `repeat BRIGHTNESSUP: brightnessctl set 5%%+`.\n"
		"Reading /dev/input needs root or membership in the 'input' group.\n");
}

/* ---- running commands ------------------------------------------------ */

static void setenv_default(const char *name, const char *value)
{
	if (value && !getenv(name))
		setenv(name, value, 1);
}

/*
 * Newest socket in dir whose name starts with prefix (and has no '.lock' suffix).
 * With numbered, the rest of the name must be digits: other programs put their
 * own sockets next to the compositor's (wayland-1-awww-daemon.sock beside
 * wayland-1), and Wayland clients sent to one of those fail and can crash it.
 */
static char *newest_entry(const char *dir, const char *prefix, const char *must_contain, bool numbered)
{
	DIR *d = opendir(dir);
	if (!d)
		return NULL;
	char *best = NULL;
	time_t best_time = 0;
	struct dirent *de;
	while ((de = readdir(d))) {
		size_t len = strlen(de->d_name);
		if (strncmp(de->d_name, prefix, strlen(prefix)) != 0 || de->d_name[0] == '.' ||
		    (len > 5 && strcmp(de->d_name + len - 5, ".lock") == 0))
			continue;
		const char *rest = de->d_name + strlen(prefix);
		if (numbered && (!*rest || strspn(rest, "0123456789") != strlen(rest)))
			continue;
		char path[512];
		struct stat st;
		snprintf(path, sizeof(path), "%s/%s%s", dir, de->d_name, must_contain ? must_contain : "");
		if (stat(path, &st) < 0 || !S_ISSOCK(st.st_mode) || (best && st.st_mtime <= best_time))
			continue;
		free(best);
		best = strdup(de->d_name);
		best_time = st.st_mtime;
	}
	closedir(d);
	return best;
}

/*
 * Fill in the graphical-session variables a system service doesn't have, so
 * scripts don't need to hard-code WAYLAND_DISPLAY & co. Values already in the
 * environment (e.g. from Environment= in the unit) win.
 */
static void export_session_env(void)
{
	char buf[512];
	if (!getenv("XDG_RUNTIME_DIR")) {
		snprintf(buf, sizeof(buf), "/run/user/%u", getuid());
		setenv("XDG_RUNTIME_DIR", buf, 1);
	}
	const char *rt = getenv("XDG_RUNTIME_DIR");

	char *wayland = newest_entry(rt, "wayland-", NULL, true);
	setenv_default("WAYLAND_DISPLAY", wayland);
	free(wayland);

	snprintf(buf, sizeof(buf), "%s/bus", rt);
	if (access(buf, F_OK) == 0) {
		snprintf(buf, sizeof(buf), "unix:path=%s/bus", rt);
		setenv_default("DBUS_SESSION_BUS_ADDRESS", buf);
	}

	snprintf(buf, sizeof(buf), "%s/hypr", rt);
	char *hypr = newest_entry(buf, "", "/.socket.sock", false);
	setenv_default("HYPRLAND_INSTANCE_SIGNATURE", hypr);
	free(hypr);

	char *x11 = newest_entry("/tmp/.X11-unix", "X", NULL, true);
	if (x11) {
		snprintf(buf, sizeof(buf), ":%s", x11 + 1);
		setenv_default("DISPLAY", buf);
		free(x11);
	}
}

/* Runs command in the background; the listener never waits for it. */
static void run_command(const char *command)
{
	pid_t pid = fork();
	if (pid < 0) {
		warn("fork");
		return;
	}
	if (pid > 0)
		return;

	setsid();
	sigset_t none;
	sigemptyset(&none);
	sigprocmask(SIG_SETMASK, &none, NULL);
	signal(SIGCHLD, SIG_DFL); /* SIG_IGN would be inherited across exec */
	int devnull = open("/dev/null", O_RDONLY);
	if (devnull >= 0)
		dup2(devnull, STDIN_FILENO);
	export_session_env();
	execl("/bin/sh", "sh", "-c", command, (char *)NULL);
	_exit(127);
}

/* ---- daemon ------------------------------------------------------------ */

static void fire(const struct shortcut *sc, unsigned mods, int key)
{
	char combo[128];
	format_combo(combo, sizeof(combo), mods, key);
	warnx("%s -> %s", combo, sc->command);
	run_command(sc->command);
}

/* The held "repeat" shortcut, if any. */
static struct {
	bool active;
	int key;
	unsigned mods;
} held;

static void repeat_arm(int tfd, bool on)
{
	struct itimerspec its = {0};
	if (on) {
		its.it_value.tv_nsec = REPEAT_DELAY_MS * 1000000L;
		its.it_interval.tv_nsec = REPEAT_INTERVAL_MS * 1000000L;
	}
	timerfd_settime(tfd, 0, &its, NULL);
	held.active = on;
}

static void reload_config(struct config *cfg)
{
	int errors = config_load(config_path, cfg);
	if (errors < 0)
		warn("can't read %s; keeping %zu shortcut(s)", config_path, cfg->len);
	else
		warnx("loaded %zu shortcut(s) from %s%s", cfg->len, config_path,
		      errors ? " (some lines were skipped, see above)" : "");
}

/* Opens newly appeared devices (hotplug, or udev finishing permissions). */
static void open_new_devices(struct devices *devs, const char *name)
{
	if (n_forced) {
		for (int i = 0; i < n_forced; i++)
			if (device_open(devs, forced_devices[i], true) == 1)
				warnx("listening on %s (%s)", forced_devices[i], devs->items[devs->len - 1].name);
		return;
	}
	if (strncmp(name, "event", 5) != 0)
		return;
	char path[NAME_MAX + 16];
	snprintf(path, sizeof(path), "/dev/input/%s", name);
	if (device_open(devs, path, false) == 1)
		warnx("listening on %s (%s)", path, devs->items[devs->len - 1].name);
}

static void handle_inotify(int fd, int input_wd, int config_wd, struct devices *devs, struct config *cfg)
{
	char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
	char *cfg_copy = strdup(config_path);
	const char *cfg_name = basename(cfg_copy);
	bool reload = false;
	ssize_t n;

	while ((n = read(fd, buf, sizeof(buf))) > 0) {
		for (char *p = buf; p < buf + n;) {
			struct inotify_event *ev = (struct inotify_event *)p;
			if (ev->wd == input_wd && ev->len)
				open_new_devices(devs, ev->name);
			else if (ev->wd == config_wd && ev->len && strcmp(ev->name, cfg_name) == 0)
				reload = true;
			p += sizeof(*ev) + ev->len;
		}
	}
	free(cfg_copy);
	if (reload)
		reload_config(cfg);
}

static int run_daemon(void)
{
	if (geteuid() == 0)
		warnx("running as root: shortcut commands will run as root too. "
		      "Prefer User=<you> + SupplementaryGroups=input in the service.");

	struct config cfg = {0};
	if (config_load(config_path, &cfg) < 0)
		warnx("no config at %s yet; will load it when it appears", config_path);
	else
		warnx("loaded %zu shortcut(s) from %s", cfg.len, config_path);

	struct devices devs = {0};
	if (n_forced) {
		for (int i = 0; i < n_forced; i++)
			if (device_open(&devs, forced_devices[i], true) < 0)
				warn("%s", forced_devices[i]);
	} else {
		devices_scan(&devs);
	}
	for (int i = 0; i < devs.len; i++)
		warnx("listening on %s (%s)", devs.items[i].path, devs.items[i].name);
	if (devs.len == 0)
		warnx("no keyboard readable yet (permissions?); waiting for devices");

	/* Reap children automatically. */
	signal(SIGCHLD, SIG_IGN);

	sigset_t mask;
	sigemptyset(&mask);
	sigaddset(&mask, SIGHUP);
	sigaddset(&mask, SIGINT);
	sigaddset(&mask, SIGTERM);
	sigprocmask(SIG_BLOCK, &mask, NULL);
	int sfd = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);

	int ifd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
	int input_wd = inotify_add_watch(ifd, "/dev/input", IN_CREATE | IN_ATTRIB);
	char *dir_copy = strdup(config_path);
	int config_wd = inotify_add_watch(ifd, dirname(dir_copy),
					  IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE);
	if (config_wd < 0)
		warn("can't watch %s for changes (send SIGHUP to reload)", dir_copy);
	free(dir_copy);

	int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);

	for (;;) {
		struct pollfd pfds[3 + MAX_DEVICES];
		pfds[0] = (struct pollfd){.fd = sfd, .events = POLLIN};
		pfds[1] = (struct pollfd){.fd = ifd, .events = POLLIN};
		pfds[2] = (struct pollfd){.fd = tfd, .events = POLLIN};
		int ndev = devs.len;
		for (int i = 0; i < ndev; i++)
			pfds[3 + i] = (struct pollfd){.fd = devs.items[i].fd, .events = POLLIN};

		if (poll(pfds, 3 + ndev, -1) < 0) {
			if (errno == EINTR)
				continue;
			err(1, "poll");
		}

		if (pfds[0].revents & POLLIN) {
			struct signalfd_siginfo si;
			while (read(sfd, &si, sizeof(si)) == sizeof(si)) {
				if (si.ssi_signo == SIGHUP) {
					reload_config(&cfg);
				} else {
					config_free(&cfg);
					return 0;
				}
			}
		}

		if (pfds[2].revents & POLLIN) {
			uint64_t ticks;
			if (read(tfd, &ticks, sizeof(ticks)) == sizeof(ticks) && held.active) {
				/* Re-match in case the config was reloaded meanwhile. */
				const struct shortcut *sc = config_match(&cfg, held.key, held.mods);
				if (sc && sc->repeat)
					run_command(sc->command);
				else
					repeat_arm(tfd, false);
			}
		}

		for (int i = 0; i < ndev; i++) {
			struct device *dev = &devs.items[i];
			if (!pfds[3 + i].revents)
				continue;
			struct input_event evs[64];
			ssize_t n = read(dev->fd, evs, sizeof(evs));
			if (n <= 0) {
				if (n < 0 && (errno == EAGAIN || errno == EINTR))
					continue;
				warnx("lost %s (%s)", dev->path, dev->name);
				device_close(dev);
				repeat_arm(tfd, false);
				continue;
			}
			for (size_t e = 0; e < (size_t)n / sizeof(*evs); e++) {
				unsigned mods = devices_mods(&devs);
				int trigger;
				const struct shortcut *sc;

				switch (device_handle_event(dev, &evs[e], &trigger)) {
				case EVT_PRESS:
					repeat_arm(tfd, false);
					if ((sc = config_match(&cfg, trigger, mods))) {
						fire(sc, mods, trigger);
						if (sc->repeat) {
							held.key = trigger;
							held.mods = mods;
							repeat_arm(tfd, true);
						}
					}
					break;
				case EVT_RELEASE:
					if (held.active && trigger == held.key)
						repeat_arm(tfd, false);
					break;
				case EVT_SWITCH:
					if ((sc = config_match(&cfg, trigger, 0)))
						fire(sc, 0, trigger);
					break;
				case EVT_NONE:
					break;
				}
			}
		}
		devices_compact(&devs);

		if (pfds[1].revents & POLLIN)
			handle_inotify(ifd, input_wd, config_wd, &devs, &cfg);
	}
}

/* ---- --record / --add ------------------------------------------------- */

static int open_for_capture(struct devices *devs)
{
	if (n_forced) {
		for (int i = 0; i < n_forced; i++)
			if (device_open(devs, forced_devices[i], true) < 0)
				warn("%s", forced_devices[i]);
	} else {
		devices_scan(devs);
	}
	if (devs->len == 0) {
		warnx("no readable keyboard found in /dev/input.\n"
		      "Run with sudo, or add yourself to the input group: sudo usermod -aG input $USER");
		return -1;
	}
	return 0;
}

/*
 * Grab the keyboards so the combination doesn't also trigger the compositor
 * (e.g. SUPER+L locking the screen while you record it). Wait for every key
 * to be up first, or the compositor would never see e.g. Enter's release.
 */
static void grab_all(struct devices *devs)
{
	for (int tries = 0; tries < 300; tries++) {
		bool idle = true;
		for (int i = 0; i < devs->len; i++)
			idle &= device_idle(&devs->items[i]);
		if (idle)
			break;
		usleep(10000);
	}
	for (int i = 0; i < devs->len; i++) {
		ioctl(devs->items[i].fd, EVIOCGRAB, 1);
		device_resync(&devs->items[i]);
	}
}

/* Appends "combo: command" to the config, creating it if needed. */
static int add_to_config(const char *combo, const char *command)
{
	char *dir_copy = strdup(config_path);
	char *dir = dirname(dir_copy);
	bool created = access(config_path, F_OK) != 0;
	if (created && mkdir(dir, 0755) < 0 && errno != EEXIST) {
		warn("%s", dir);
		free(dir_copy);
		return -1;
	}

	FILE *f = fopen(config_path, "a+e");
	if (!f) {
		warn("%s", config_path);
		free(dir_copy);
		return -1;
	}
	/* Make sure we start on a fresh line. */
	if (fseek(f, -1, SEEK_END) == 0 && fgetc(f) != '\n')
		fputc('\n', f);
	fprintf(f, "%s: %s\n", combo, command);
	fclose(f);

	/* Under sudo, hand the new file back to the real user. */
	const char *uid = getenv("SUDO_UID"), *gid = getenv("SUDO_GID");
	if (created && geteuid() == 0 && uid && gid) {
		if (chown(dir, atoi(uid), atoi(gid)) < 0 || chown(config_path, atoi(uid), atoi(gid)) < 0)
			warn("chown %s", config_path);
	}
	free(dir_copy);
	return 0;
}

static int run_capture(const char *add_command)
{
	struct config cfg = {0};
	config_load(config_path, &cfg);

	struct devices devs = {0};
	if (open_for_capture(&devs) < 0)
		return 1;
	setvbuf(stdout, NULL, _IOLBF, 0);

	if (add_command)
		printf("Press the shortcut for: %s\n(CTRL+C cancels, gives up after 30s)\n", add_command);
	else
		printf("Press key combinations; each is printed in config syntax.\n"
		       "Keyboard input is captured meanwhile. CTRL+C quits (or 60s idle).\n");
	grab_all(&devs);

	int pending = -1; /* a modifier pressed alone, emitted on release (e.g. "SUPER") */
	unsigned pending_mods = 0;
	int timeout_ms = add_command ? 30000 : 60000;
	int status = 1;

	for (;;) {
		struct pollfd pfds[MAX_DEVICES];
		for (int i = 0; i < devs.len; i++)
			pfds[i] = (struct pollfd){.fd = devs.items[i].fd, .events = POLLIN};
		int r = poll(pfds, devs.len, timeout_ms);
		if (r == 0) {
			fprintf(stderr, add_command ? "timed out, nothing added\n" : "idle, quitting\n");
			goto out;
		}
		if (r < 0) {
			if (errno == EINTR)
				continue;
			err(1, "poll");
		}

		for (int i = 0; i < devs.len; i++) {
			if (!pfds[i].revents)
				continue;
			struct device *dev = &devs.items[i];
			struct input_event evs[64];
			ssize_t n = read(dev->fd, evs, sizeof(evs));
			if (n <= 0) {
				if (n < 0 && (errno == EAGAIN || errno == EINTR))
					continue;
				device_close(dev);
				continue;
			}
			for (size_t e = 0; e < (size_t)n / sizeof(*evs); e++) {
				unsigned mods = devices_mods(&devs);
				int trigger, key = -1;

				switch (device_handle_event(dev, &evs[e], &trigger)) {
				case EVT_PRESS:
					if (mod_from_key(trigger)) {
						pending = trigger;
						pending_mods = mods;
						continue;
					}
					pending = -1;
					key = trigger;
					break;
				case EVT_RELEASE:
					if (trigger != pending)
						continue;
					key = pending;
					mods = pending_mods;
					pending = -1;
					break;
				case EVT_SWITCH:
					key = trigger;
					mods = 0;
					break;
				case EVT_NONE:
					continue;
				}

				if (key == KEY_C && mods == MOD_CTRL) {
					fprintf(stderr, "cancelled\n");
					goto out;
				}

				char combo[128];
				format_combo(combo, sizeof(combo), mods, key);
				const struct shortcut *existing = config_match(&cfg, key, mods);

				if (!add_command) {
					if (IS_SW_TRIGGER(key))
						printf("%-28s (switch)", combo);
					else
						printf("%-28s (keycode %d)", combo, key);
					printf("%s%s\n", existing ? "  already bound: " : "",
					       existing ? existing->command : "");
					continue;
				}
				if (existing) {
					printf("%s is already bound (line %d): %s\n"
					       "Edit %s to change it, or press another combination.\n",
					       combo, existing->line, existing->command, config_path);
					continue;
				}
				if (add_to_config(combo, add_command) < 0)
					goto out;
				printf("Added to %s:\n  %s: %s\n", config_path, combo, add_command);
				printf("A running key-listener service picks this up automatically.\n");
				status = 0;
				goto out;
			}
		}
		devices_compact(&devs);
		if (devs.len == 0) {
			warnx("all keyboards disappeared");
			goto out;
		}
	}
out:
	if (!add_command && status == 1)
		status = 0;
	config_free(&cfg);
	return status; /* closing the fds releases the grab */
}

/* ---- --check / --list-devices ------------------------------------------ */

static int run_check(void)
{
	struct config cfg = {0};
	int errors = config_load(config_path, &cfg);
	if (errors < 0) {
		warn("%s", config_path);
		return 1;
	}
	printf("%s: %zu shortcut(s)\n", config_path, cfg.len);
	for (size_t i = 0; i < cfg.len; i++) {
		struct shortcut *sc = &cfg.items[i];
		char combo[128];
		format_combo(combo, sizeof(combo), sc->mods, sc->key);
		printf("  %-24s %s%s\n", combo, sc->repeat ? "(repeat) " : "", sc->command);

		/* Warn about scripts that won't run: first word that looks like a path. */
		char first[512];
		snprintf(first, sizeof(first), "%s", sc->command);
		first[strcspn(first, " \t")] = '\0';
		char path[1024];
		const char *home = getenv("HOME");
		if (first[0] == '~' && first[1] == '/' && home)
			snprintf(path, sizeof(path), "%s%s", home, first + 1);
		else
			snprintf(path, sizeof(path), "%s", first);
		if (strchr(path, '/') && access(path, X_OK) != 0) {
			printf("  %-24s ^ warning: %s is not executable (%s)\n", "", path, strerror(errno));
			errors++;
		}
	}
	config_free(&cfg);
	return errors ? 1 : 0;
}

static int run_list_devices(void)
{
	struct devices devs = {0};
	if (open_for_capture(&devs) < 0)
		return 1;
	for (int i = 0; i < devs.len; i++)
		printf("%-20s %s\n", devs.items[i].path, devs.items[i].name);
	return 0;
}

int main(int argc, char **argv)
{
	enum { RUN, RECORD, ADD, CHECK, LIST } mode = RUN;
	const char *add_command = NULL;
	static const struct option opts[] = {
		{"config", required_argument, 0, 'c'},
		{"device", required_argument, 0, 'd'},
		{"record", no_argument, 0, 'r'},
		{"add", required_argument, 0, 'a'},
		{"check", no_argument, 0, 'k'},
		{"list-devices", no_argument, 0, 'l'},
		{"help", no_argument, 0, 'h'},
		{0},
	};

	int opt;
	while ((opt = getopt_long(argc, argv, "c:d:h", opts, NULL)) != -1) {
		switch (opt) {
		case 'c': config_path = optarg; break;
		case 'd':
			if (n_forced == MAX_DEVICES)
				errx(1, "too many devices");
			forced_devices[n_forced++] = optarg;
			break;
		case 'r': mode = RECORD; break;
		case 'a': mode = ADD; add_command = optarg; break;
		case 'k': mode = CHECK; break;
		case 'l': mode = LIST; break;
		case 'h': usage(stdout); return 0;
		default:  usage(stderr); return 2;
		}
	}
	if (optind < argc) {
		usage(stderr);
		return 2;
	}
	if (!config_path && !(config_path = default_config_path()))
		err(1, "config path");

	switch (mode) {
	case RECORD: return run_capture(NULL);
	case ADD:    return run_capture(add_command);
	case CHECK:  return run_check();
	case LIST:   return run_list_devices();
	default:     return run_daemon();
	}
}
