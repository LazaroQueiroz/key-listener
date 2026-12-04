#ifndef KEY_LISTENER_H
#define KEY_LISTENER_H

#include <stdbool.h>
#include <stddef.h>
#include <linux/input.h>

#define MAX_DEVICES 32
#define NLONGS(bits) (((bits) + 8 * sizeof(long) - 1) / (8 * sizeof(long)))

/* Modifiers are matched regardless of side (LEFTCTRL == RIGHTCTRL). */
enum {
	MOD_CTRL  = 1 << 0,
	MOD_SHIFT = 1 << 1,
	MOD_ALT   = 1 << 2,
	MOD_SUPER = 1 << 3,
};

/*
 * Triggers are KEY_* codes, plus switch edges (lid closed/opened, tablet
 * mode...) encoded above KEY_CNT so they share one namespace.
 */
#define SW_TRIGGER(sw, on) (KEY_CNT + 2 * (sw) + !!(on))
#define TRIGGER_CNT        (KEY_CNT + 2 * SW_CNT)
#define IS_SW_TRIGGER(t)   ((t) >= KEY_CNT)

enum event_kind { EVT_NONE, EVT_PRESS, EVT_RELEASE, EVT_SWITCH };

struct shortcut {
	int key;        /* trigger (KEY_* or SW_TRIGGER) */
	unsigned mods;  /* MOD_* that must be held, exactly */
	bool repeat;    /* re-run every REPEAT_INTERVAL_MS while held */
	char *command;  /* run with /bin/sh -c */
	int line;
};

struct config {
	struct shortcut *items;
	size_t len, cap;
};

struct device {
	int fd;
	char path[256];
	char name[256];
	unsigned long keys[NLONGS(KEY_CNT)]; /* keys currently held */
	bool dropping;                       /* skipping events after SYN_DROPPED */
};

struct devices {
	struct device items[MAX_DEVICES];
	int len;
};

/* keys.c */
int key_from_name(const char *name);
const char *key_name(int code);
unsigned mod_from_key(int code);
void format_combo(char *buf, size_t size, unsigned mods, int key);

/* config.c */
char *default_config_path(void);
int config_load(const char *path, struct config *cfg);
void config_free(struct config *cfg);
const struct shortcut *config_match(const struct config *cfg, int key, unsigned mods);
int parse_combo(char *s, int *key, unsigned *mods, const char **err);

/* input.c */
int device_open(struct devices *devs, const char *path, bool force);
void device_close(struct device *dev);
void devices_compact(struct devices *devs);
int devices_scan(struct devices *devs);
struct device *device_find(struct devices *devs, const char *path);
unsigned devices_mods(const struct devices *devs);
void device_resync(struct device *dev);
bool device_idle(const struct device *dev);
enum event_kind device_handle_event(struct device *dev, const struct input_event *ev, int *trigger);

static inline bool test_bit(const unsigned long *a, int bit)
{
	return a[bit / (8 * sizeof(long))] >> (bit % (8 * sizeof(long))) & 1;
}

#endif
