#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "key_listener.h"

static void set_bit(unsigned long *a, int bit, bool on)
{
	unsigned long mask = 1UL << (bit % (8 * sizeof(long)));
	if (on)
		a[bit / (8 * sizeof(long))] |= mask;
	else
		a[bit / (8 * sizeof(long))] &= ~mask;
}

/*
 * True for keyboards, hotkey devices (brightness, volume...) and switches
 * (lid, tablet mode); false for mice/joysticks that only have buttons.
 */
static bool is_wanted(int fd)
{
	unsigned long ev[NLONGS(EV_CNT)] = {0}, keys[NLONGS(KEY_CNT)] = {0};
	if (ioctl(fd, EVIOCGBIT(0, sizeof(ev)), ev) < 0)
		return false;
	if (test_bit(ev, EV_SW))
		return true;
	if (!test_bit(ev, EV_KEY))
		return false;
	if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) < 0)
		return false;
	for (int k = KEY_ESC; k < KEY_CNT; k++) {
		bool button = (k >= BTN_MISC && k < KEY_OK) ||
			      (k >= BTN_DPAD_UP && k <= BTN_DPAD_RIGHT) || k >= BTN_TRIGGER_HAPPY;
		if (!button && test_bit(keys, k))
			return true;
	}
	return false;
}

/*
 * Returns 1 if opened, 0 if skipped (not wanted / already open / full),
 * -1 on error with errno set. force skips the keyboard check.
 */
int device_open(struct devices *devs, const char *path, bool force)
{
	if (device_find(devs, path))
		return 0;
	if (devs->len == MAX_DEVICES)
		return 0;

	int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0)
		return -1;
	if (!force && !is_wanted(fd)) {
		close(fd);
		return 0;
	}

	struct device *dev = &devs->items[devs->len++];
	*dev = (struct device){.fd = fd};
	snprintf(dev->path, sizeof(dev->path), "%s", path);
	if (ioctl(fd, EVIOCGNAME(sizeof(dev->name)), dev->name) < 0)
		snprintf(dev->name, sizeof(dev->name), "?");
	device_resync(dev);
	return 1;
}

/* Marks the slot free; call devices_compact() afterwards. */
void device_close(struct device *dev)
{
	if (dev->fd >= 0)
		close(dev->fd);
	dev->fd = -1;
}

void devices_compact(struct devices *devs)
{
	int j = 0;
	for (int i = 0; i < devs->len; i++)
		if (devs->items[i].fd >= 0)
			devs->items[j++] = devs->items[i];
	devs->len = j;
}

/* Opens every readable keyboard under /dev/input. Returns how many are open. */
int devices_scan(struct devices *devs)
{
	DIR *dir = opendir("/dev/input");
	if (!dir)
		return devs->len;
	struct dirent *de;
	while ((de = readdir(dir))) {
		if (strncmp(de->d_name, "event", 5) != 0)
			continue;
		char path[sizeof(de->d_name) + 16];
		snprintf(path, sizeof(path), "/dev/input/%s", de->d_name);
		device_open(devs, path, false);
	}
	closedir(dir);
	return devs->len;
}

struct device *device_find(struct devices *devs, const char *path)
{
	for (int i = 0; i < devs->len; i++)
		if (devs->items[i].fd >= 0 && strcmp(devs->items[i].path, path) == 0)
			return &devs->items[i];
	return NULL;
}

/* Modifiers held on any device, so Ctrl on one keyboard + key on another works. */
unsigned devices_mods(const struct devices *devs)
{
	static const int mod_keys[] = {
		KEY_LEFTCTRL, KEY_RIGHTCTRL, KEY_LEFTSHIFT, KEY_RIGHTSHIFT,
		KEY_LEFTALT,  KEY_RIGHTALT,  KEY_LEFTMETA,  KEY_RIGHTMETA,
	};
	unsigned mods = 0;
	for (int i = 0; i < devs->len; i++)
		for (size_t k = 0; k < sizeof(mod_keys) / sizeof(*mod_keys); k++)
			if (devs->items[i].fd >= 0 && test_bit(devs->items[i].keys, mod_keys[k]))
				mods |= mod_from_key(mod_keys[k]);
	return mods;
}

/* Re-reads which keys are held from the kernel. */
void device_resync(struct device *dev)
{
	memset(dev->keys, 0, sizeof(dev->keys));
	ioctl(dev->fd, EVIOCGKEY(sizeof(dev->keys)), dev->keys);
}

bool device_idle(const struct device *dev)
{
	unsigned long keys[NLONGS(KEY_CNT)] = {0};
	if (ioctl(dev->fd, EVIOCGKEY(sizeof(keys)), keys) < 0)
		return true;
	for (size_t i = 0; i < NLONGS(KEY_CNT); i++)
		if (keys[i])
			return false;
	return true;
}

/*
 * Updates held-key state and classifies the event; *trigger is set for
 * everything but EVT_NONE. Auto-repeat is EVT_NONE (repeat is done with our
 * own timer, since hotkey devices like the Video Bus don't auto-repeat).
 * Check modifiers with devices_mods() *before* calling this so a pressed
 * key doesn't count itself.
 */
enum event_kind device_handle_event(struct device *dev, const struct input_event *ev, int *trigger)
{
	if (ev->type == EV_SYN) {
		if (ev->code == SYN_DROPPED) {
			dev->dropping = true;
		} else if (ev->code == SYN_REPORT && dev->dropping) {
			dev->dropping = false;
			device_resync(dev);
		}
		return EVT_NONE;
	}
	if (dev->dropping)
		return EVT_NONE;

	if (ev->type == EV_SW && ev->code < SW_CNT) {
		*trigger = SW_TRIGGER(ev->code, ev->value);
		return EVT_SWITCH;
	}
	if (ev->type != EV_KEY || ev->code >= KEY_CNT)
		return EVT_NONE;

	*trigger = ev->code;
	switch (ev->value) {
	case 1:
		set_bit(dev->keys, ev->code, true);
		return EVT_PRESS;
	case 0:
		set_bit(dev->keys, ev->code, false);
		return EVT_RELEASE;
	default: /* 2 = kernel auto-repeat */
		return EVT_NONE;
	}
}
