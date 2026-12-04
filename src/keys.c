#define _GNU_SOURCE
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "key_listener.h"
#include "keynames.h" /* generated from linux/input-event-codes.h: key_table[] */

/* Friendly names, only consulted when the name has no KEY_ prefix. */
static const struct {
	const char *alias;
	int code;
} aliases[] = {
	{"CTRL", KEY_LEFTCTRL},   {"CONTROL", KEY_LEFTCTRL},
	{"SHIFT", KEY_LEFTSHIFT},
	{"ALT", KEY_LEFTALT},     {"ALTGR", KEY_RIGHTALT},
	{"SUPER", KEY_LEFTMETA},  {"META", KEY_LEFTMETA},
	{"WIN", KEY_LEFTMETA},    {"MOD4", KEY_LEFTMETA},
	{"PRINT", KEY_SYSRQ},     {"PRINTSCREEN", KEY_SYSRQ},
	{"PRTSC", KEY_SYSRQ},     {"RETURN", KEY_ENTER},
	{"DEL", KEY_DELETE},      {"INS", KEY_INSERT},
	{"PGUP", KEY_PAGEUP},     {"PGDN", KEY_PAGEDOWN},
	{"ESCAPE", KEY_ESC},
	{"LID_CLOSE", SW_TRIGGER(SW_LID, 1)},
	{"LID_OPEN", SW_TRIGGER(SW_LID, 0)},
	{"BRIGHTNESS_UP", KEY_BRIGHTNESSUP},
	{"BRIGHTNESS_DOWN", KEY_BRIGHTNESSDOWN},
};

/* "SW_TABLET_MODE_ON" -> SW_TRIGGER(SW_TABLET_MODE, 1); -1 if not a switch. */
static int switch_from_name(const char *name)
{
	size_t len = strlen(name);
	int on;
	if (len > 3 && strcasecmp(name + len - 3, "_ON") == 0)
		on = 1, len -= 3;
	else if (len > 4 && strcasecmp(name + len - 4, "_OFF") == 0)
		on = 0, len -= 4;
	else
		return -1;
	for (size_t i = 0; i < sizeof(sw_table) / sizeof(*sw_table); i++)
		if (strlen(sw_table[i].name) == len && strncasecmp(name, sw_table[i].name, len) == 0)
			return SW_TRIGGER(sw_table[i].code, on);
	return -1;
}

/*
 * Accepts "99", "KEY_SYSRQ", "sysrq", "print", "BTN_LEFT", "LID_CLOSE",
 * "SW_TABLET_MODE_ON". Returns -1 if unknown.
 */
int key_from_name(const char *name)
{
	if (*name == '\0')
		return -1;

	if (isdigit((unsigned char)*name)) {
		char *end;
		long code = strtol(name, &end, 10);
		return (*end == '\0' && code >= 0 && code < KEY_CNT) ? (int)code : -1;
	}

	if (strncasecmp(name, "SW_", 3) == 0)
		return switch_from_name(name);

	bool prefixed = strncasecmp(name, "KEY_", 4) == 0 || strncasecmp(name, "BTN_", 4) == 0;
	if (!prefixed) {
		for (size_t i = 0; i < sizeof(aliases) / sizeof(*aliases); i++)
			if (strcasecmp(name, aliases[i].alias) == 0)
				return aliases[i].code;
	}

	char full[64];
	snprintf(full, sizeof(full), "%s%s", prefixed ? "" : "KEY_", name);
	for (size_t i = 0; i < sizeof(key_table) / sizeof(*key_table); i++)
		if (strcasecmp(full, key_table[i].name) == 0)
			return key_table[i].code;
	return -1;
}

/*
 * "PRINT" for 99, "BTN_LEFT" for 272, "LID_CLOSE", "SW_DOCK_ON"; NULL if
 * unnamed. Parses back with key_from_name().
 */
const char *key_name(int code)
{
	if (code == KEY_SYSRQ)
		return "PRINT";
	if (code == SW_TRIGGER(SW_LID, 1))
		return "LID_CLOSE";
	if (code == SW_TRIGGER(SW_LID, 0))
		return "LID_OPEN";
	if (IS_SW_TRIGGER(code)) {
		static char buf[64];
		int sw = (code - KEY_CNT) / 2;
		for (size_t i = 0; i < sizeof(sw_table) / sizeof(*sw_table); i++)
			if (sw_table[i].code == sw) {
				snprintf(buf, sizeof(buf), "%s_%s", sw_table[i].name, (code - KEY_CNT) % 2 ? "ON" : "OFF");
				return buf;
			}
		return NULL;
	}
	for (size_t i = 0; i < sizeof(key_table) / sizeof(*key_table); i++) {
		if (key_table[i].code != code)
			continue;
		const char *name = key_table[i].name;
		if (strncmp(name, "KEY_", 4) != 0)
			return name;
		/* Keep the prefix if the short name is an alias for another key (KEY_PRINT). */
		for (size_t a = 0; a < sizeof(aliases) / sizeof(*aliases); a++)
			if (strcasecmp(name + 4, aliases[a].alias) == 0 && aliases[a].code != code)
				return name;
		return name + 4;
	}
	return NULL;
}

unsigned mod_from_key(int code)
{
	switch (code) {
	case KEY_LEFTCTRL:  case KEY_RIGHTCTRL:  return MOD_CTRL;
	case KEY_LEFTSHIFT: case KEY_RIGHTSHIFT: return MOD_SHIFT;
	case KEY_LEFTALT:   case KEY_RIGHTALT:   return MOD_ALT;
	case KEY_LEFTMETA:  case KEY_RIGHTMETA:  return MOD_SUPER;
	default:                                 return 0;
	}
}

/* Writes e.g. "CTRL+SHIFT+S"; the result parses back with parse_combo(). */
void format_combo(char *buf, size_t size, unsigned mods, int key)
{
	const char *name = key_name(key);
	char num[16];
	if (!name) {
		snprintf(num, sizeof(num), "%d", key);
		name = num;
	}
	snprintf(buf, size, "%s%s%s%s%s",
		 mods & MOD_SUPER ? "SUPER+" : "",
		 mods & MOD_CTRL ? "CTRL+" : "",
		 mods & MOD_ALT ? "ALT+" : "",
		 mods & MOD_SHIFT ? "SHIFT+" : "",
		 name);
}
