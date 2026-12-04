#define _GNU_SOURCE
#include <ctype.h>
#include <err.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "key_listener.h"

static char *trim(char *s)
{
	while (isspace((unsigned char)*s))
		s++;
	char *end = s + strlen(s);
	while (end > s && isspace((unsigned char)end[-1]))
		*--end = '\0';
	return s;
}

static const char *home_dir(void)
{
	/* Under sudo, keep using the invoking user's config. */
	const char *sudo_user = getenv("SUDO_USER");
	if (geteuid() == 0 && sudo_user) {
		struct passwd *pw = getpwnam(sudo_user);
		if (pw)
			return pw->pw_dir;
	}
	const char *home = getenv("HOME");
	if (home && *home)
		return home;
	struct passwd *pw = getpwuid(getuid());
	return pw ? pw->pw_dir : "/";
}

char *default_config_path(void)
{
	char *path;
	const char *xdg = getenv("XDG_CONFIG_HOME");
	if (xdg && *xdg && !(geteuid() == 0 && getenv("SUDO_USER"))) {
		if (asprintf(&path, "%s/key_listener/shortcuts.txt", xdg) < 0)
			return NULL;
	} else if (asprintf(&path, "%s/.config/key_listener/shortcuts.txt", home_dir()) < 0) {
		return NULL;
	}
	return path;
}

/* "CTRL+ALT+T" -> key/mods. Modifies s. Every token but the last must be a modifier. */
int parse_combo(char *s, int *key, unsigned *mods, const char **err)
{
	*mods = 0;
	*key = -1;
	char *save = NULL;
	char *tok = strtok_r(s, "+", &save);
	if (!tok) {
		*err = "empty key combination";
		return -1;
	}
	while (tok) {
		tok = trim(tok);
		char *next = strtok_r(NULL, "+", &save);
		int code = key_from_name(tok);
		if (code < 0) {
			static char msg[128];
			snprintf(msg, sizeof(msg), "unknown key '%.40s' (`key_listener --record` shows names)", tok);
			*err = msg;
			return -1;
		}
		if (!next) {
			if (IS_SW_TRIGGER(code) && *mods) {
				*err = "switches (LID_CLOSE, SW_...) can't be combined with modifiers";
				return -1;
			}
			*key = code;
			break;
		}
		unsigned mod = mod_from_key(code);
		if (!mod) {
			*err = "only SUPER, CTRL, ALT and SHIFT can come before the last key";
			return -1;
		}
		*mods |= mod;
		tok = next;
	}
	return 0;
}

const struct shortcut *config_match(const struct config *cfg, int key, unsigned mods)
{
	for (size_t i = 0; i < cfg->len; i++)
		if (cfg->items[i].key == key && cfg->items[i].mods == mods)
			return &cfg->items[i];
	return NULL;
}

void config_free(struct config *cfg)
{
	for (size_t i = 0; i < cfg->len; i++)
		free(cfg->items[i].command);
	free(cfg->items);
	*cfg = (struct config){0};
}

/*
 * Format, one per line:   KEYS: command
 * e.g.  SUPER+SHIFT+S: grim -g "$(slurp)" - | wl-copy
 *       99: ~/.scripts/printscreen.sh
 *       LID_CLOSE: swaylock -f
 *       repeat BRIGHTNESSUP: brightnessctl set 5%+
 * "repeat" re-runs the command while the key is held.
 * Lines starting with # are comments.
 *
 * Returns -1 if the file can't be read (cfg untouched), otherwise the number
 * of bad lines (cfg replaced with the valid ones).
 */
int config_load(const char *path, struct config *cfg)
{
	FILE *f = fopen(path, "re");
	if (!f)
		return -1;

	struct config new = {0};
	char *line = NULL;
	size_t cap = 0;
	int lineno = 0, errors = 0;

	while (getline(&line, &cap, f) != -1) {
		lineno++;
		char *s = trim(line);
		if (*s == '\0' || *s == '#')
			continue;

		char *colon = strchr(s, ':');
		if (!colon) {
			warnx("%s:%d: missing ':' (expected `KEYS: command`)", path, lineno);
			errors++;
			continue;
		}
		*colon = '\0';
		char *combo = trim(s), *command = trim(colon + 1);
		bool repeat = strncasecmp(combo, "repeat", 6) == 0 && isspace((unsigned char)combo[6]);
		if (repeat)
			combo = trim(combo + 6);

		int key;
		unsigned mods;
		const char *why;
		if (parse_combo(combo, &key, &mods, &why) < 0) {
			warnx("%s:%d: %s", path, lineno, why);
			errors++;
			continue;
		}
		if (repeat && IS_SW_TRIGGER(key)) {
			warnx("%s:%d: switches can't repeat", path, lineno);
			errors++;
			continue;
		}
		if (*command == '\0') {
			warnx("%s:%d: no command given", path, lineno);
			errors++;
			continue;
		}
		const struct shortcut *dup = config_match(&new, key, mods);
		if (dup) {
			warnx("%s:%d: same keys as line %d, ignoring", path, lineno, dup->line);
			errors++;
			continue;
		}

		if (new.len == new.cap) {
			new.cap = new.cap ? new.cap * 2 : 16;
			new.items = realloc(new.items, new.cap * sizeof(*new.items));
			if (!new.items)
				err(1, "realloc");
		}
		new.items[new.len++] = (struct shortcut){
			.key = key,
			.mods = mods,
			.repeat = repeat,
			.command = strdup(command),
			.line = lineno,
		};
	}

	free(line);
	fclose(f);
	config_free(cfg);
	*cfg = new;
	return errors;
}
