
#include <fcntl.h>
#include <locale.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wchar.h>
#include <xkbcommon/xkbcommon.h>

#include "virtual-keyboard-unstable-v1-client-protocol.h"

#define ARRAY_SIZE(x) (sizeof(x) / sizeof(x[0]))

// Keycodes safe to carry text symbols: printable-position evdev codes only
// (digit row, letter rows, punctuation). Chromium/Electron resolve key
// behavior from the physical position (W3C UI Events DomCode) regardless of
// the uploaded keymap, so control positions (Esc=1, Backspace=14, Tab=15,
// Enter=28, LeftCtrl=29, LeftShift=42, ...) must never be used as text
// slots. Same approach as gamescope src/ime.cpp.
static const unsigned int allow_keycodes[] = {
	2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13,
	16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27,
	30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 43,
	44, 45, 46, 47, 48, 49, 50, 51, 52, 53,
};
#define WTYPE_MAX_SLOTS ARRAY_SIZE(allow_keycodes)


enum wtype_command_type {
	WTYPE_COMMAND_TEXT = 0,
	WTYPE_COMMAND_MOD_PRESS = 1,
	WTYPE_COMMAND_MOD_RELEASE = 2,
	WTYPE_COMMAND_KEY_PRESS = 3,
	WTYPE_COMMAND_KEY_RELEASE = 4,
	WTYPE_COMMAND_SLEEP = 5,
	WTYPE_COMMAND_TEXT_STDIN = 6
};


enum wtype_mod {
	WTYPE_MOD_NONE = 0,
	WTYPE_MOD_SHIFT = 1,
	WTYPE_MOD_CAPSLOCK = 2,
	WTYPE_MOD_CTRL = 4,
	WTYPE_MOD_ALT = 8,
	WTYPE_MOD_LOGO = 64,
	WTYPE_MOD_ALTGR = 128
};


struct wtype_command {
	enum wtype_command_type type;
	union {
		struct {
			unsigned int *key_codes;
			size_t key_codes_len;
			unsigned int delay_ms;
		};
		unsigned int single_key_code;
		enum wtype_mod mod;
		unsigned int sleep_ms;
	};
};


struct keymap_entry {
	xkb_keysym_t xkb;
	wchar_t wchr;
};


struct wtype {
	struct wl_display *display;
	struct wl_registry *registry;
	struct wl_seat *seat;
	struct zwp_virtual_keyboard_manager_v1 *manager;
	struct zwp_virtual_keyboard_v1 *keyboard;

	// Stores a symbol id -> (xkb_keysym_t, wchar_t) mapping
	// Beware that this is one-indexed (as zero-keycodes are sometimes
	// not handled well by clients).
	// That is, keymap[0] is a (xkb_keysym_t, wchar_t) pair with symbol id 1.
	// Symbol ids are NOT keycodes: to type a symbol it must first be
	// assigned to one of the allowlist slots (see slot_syms below), and the
	// evdev keycode actually sent is allow_keycodes[slot].
	// Beware that the wchar_t does not have to be valid (and is 0 in such cases)
	// This is since some keysyms need not have a unicode representation
	// (such as the arrow keys and similar)
	size_t keymap_len;
	struct keymap_entry *keymap;

	// Which symbol id currently occupies each allowlist slot (0 = free).
	unsigned int slot_syms[WTYPE_MAX_SLOTS];
	// LRU timestamps for slot eviction, bumped on every slot use.
	uint64_t slot_last_use[WTYPE_MAX_SLOTS];
	uint64_t use_counter;
	// Slots holding keys currently pressed via -P are pinned: evicting one
	// would make the matching release use a different keycode, leaving the
	// original key stuck (and autorepeating whatever symbol took the slot).
	bool slot_pinned[WTYPE_MAX_SLOTS];
	// Set when slot assignments changed and a keymap upload is pending.
	bool keymap_dirty;

	uint32_t mod_status;
	size_t command_count;
	struct wtype_command *commands;
};


void fail(const char *format, ...)
{
	va_list vas;
	va_start(vas, format);
	vfprintf(stderr, format, vas);
	va_end(vas);
	fprintf(stderr, "\n");
	exit(EXIT_FAILURE);
}

static void upload_keymap(struct wtype *wtype);


static void handle_wl_event(void *data, struct wl_registry *registry,
							uint32_t name, const char *interface,
							uint32_t version)
{
	struct wtype *wtype = data;
	if (!strcmp(interface, wl_seat_interface.name)) {
		wtype->seat = wl_registry_bind(
			registry, name, &wl_seat_interface, version <= 7 ? version : 7
		);
	} else if (!strcmp(interface, zwp_virtual_keyboard_manager_v1_interface.name)) {
		wtype->manager = wl_registry_bind(
			registry, name, &zwp_virtual_keyboard_manager_v1_interface, 1
		);
	}
}

static void handle_wl_event_remove(void *data, struct wl_registry *registry,
								   uint32_t name)
{
}


static const struct wl_registry_listener registry_listener = {
	.global = handle_wl_event,
	.global_remove = handle_wl_event_remove,
};


static const struct { const char *name; enum wtype_mod mod; } mod_names[] = {
	{"shift", WTYPE_MOD_SHIFT},
	{"capslock", WTYPE_MOD_CAPSLOCK},
	{"ctrl", WTYPE_MOD_CTRL},
	{"logo", WTYPE_MOD_LOGO},
	{"win", WTYPE_MOD_LOGO},
	{"alt", WTYPE_MOD_ALT},
	{"altgr", WTYPE_MOD_ALTGR},
};


enum wtype_mod name_to_mod(const char *name)
{
	for (unsigned int i = 0; i < ARRAY_SIZE(mod_names); i++) {
		if (!strcasecmp(mod_names[i].name, name)) {
			return mod_names[i].mod;
		}
	}
	return WTYPE_MOD_NONE;
}


static unsigned int append_keymap_entry(struct wtype *wtype, wchar_t ch, xkb_keysym_t xkb)
{
	wtype->keymap = realloc(
		wtype->keymap, ++wtype->keymap_len * sizeof(wtype->keymap[0])
	);
	wtype->keymap[wtype->keymap_len - 1].wchr = ch;
	wtype->keymap[wtype->keymap_len - 1].xkb = xkb;
	return wtype->keymap_len;
}


unsigned int get_key_code_by_wchar(struct wtype *wtype, wchar_t ch)
{
	const struct {
		wchar_t from;
		xkb_keysym_t to;
	} remap_table[] = {
		{ L'\n', XKB_KEY_Return },
		{ L'\t', XKB_KEY_Tab },
		{ L'\e', XKB_KEY_Escape },
	};
	for (unsigned int i = 0; i < wtype->keymap_len; i++) {
		if (wtype->keymap[i].wchr == ch) {
			return i + 1;
		}
	}

	// TODO: Maybe warn if this actually ends up being XKB_KEY_NoSymbol or something?
	xkb_keysym_t xkb = xkb_utf32_to_keysym(ch);
	for (size_t i = 0; i < ARRAY_SIZE(remap_table); i++) {
		if (remap_table[i].from == ch) {
			// This overwrites whatever xkb gave us before.
			xkb = remap_table[i].to;
			break;
		}
	}

	return append_keymap_entry(wtype, ch, xkb);
}

unsigned int get_key_code_by_xkb(struct wtype *wtype, xkb_keysym_t xkb)
{
	for (unsigned int i = 0; i < wtype->keymap_len; i++) {
		if (wtype->keymap[i].xkb == xkb) {
			return i + 1;
		}
	}

	return append_keymap_entry(wtype, 0, xkb);
}


static void parse_args(struct wtype *wtype, int argc, const char *argv[])
{
	wtype->commands = calloc(argc, sizeof(wtype->commands[0])); // Upper bound
	wtype->command_count = 0;
	bool raw_text = false;
	bool prefix_with_space = false;
	bool use_stdin = false;
	unsigned int delay_ms = 0;
	for (int i = 1; i < argc; i++) {
		struct wtype_command *cmd = &wtype->commands[wtype->command_count];
		if (!raw_text && !strcmp("--", argv[i])) {
			raw_text = true;
		} else if (!raw_text && !strcmp("-", argv[i])) {
			// Output text from stdin
			if (use_stdin) {
				fail("Stdin place-holder can only appear once");
			}
			use_stdin = true;
			cmd->type = WTYPE_COMMAND_TEXT_STDIN;
			cmd->delay_ms = delay_ms;
			wtype->command_count++;
		} else if (!raw_text && argv[i][0] == '-'){
			if (i == argc - 1) {
				fail("Missing argument to %s", argv[i]);
			}
			if (!strcmp("-M", argv[i])) {
				// Press modifier
				cmd->type = WTYPE_COMMAND_MOD_PRESS;
				cmd->mod = name_to_mod(argv[i + 1]);
				if (cmd->mod == WTYPE_MOD_NONE) {
					fail("Invalid modifier name '%s'", argv[i + 1]);
				}
			} else if (!strcmp("-m", argv[i])) {
				// Release modifier
				cmd->type = WTYPE_COMMAND_MOD_RELEASE;
				cmd->mod = name_to_mod(argv[i + 1]);
				if (cmd->mod == WTYPE_MOD_NONE) {
					fail("Invalid modifier name '%s'", argv[i + 1]);
				}
			} else if (!strcmp("-s", argv[i])) {
				// Sleep
				cmd->type = WTYPE_COMMAND_SLEEP;
				cmd->sleep_ms = atoi(argv[i + 1]);
				if (cmd->sleep_ms <= 0) {
					fail("Invalid sleep time");
				}
			} else if (!strcmp("-d", argv[i])) {
				// Set delay between type keystrokes
				delay_ms = atoi(argv[i + 1]);
				if (delay_ms <= 0) {
					fail("Invalid sleep time");
				}
			} else if (!strcmp("-k", argv[i])) {
				//size_t k;
				xkb_keysym_t ks = xkb_keysym_from_name(argv[i + 1], XKB_KEYSYM_CASE_INSENSITIVE);
				if (ks == XKB_KEY_NoSymbol) {
					fail("Unknown key '%s'", argv[i + 1]);
				}
				cmd->type = WTYPE_COMMAND_TEXT;
				cmd->key_codes = malloc(sizeof(cmd->key_codes[0]));
				cmd->key_codes_len = 1;
				cmd->key_codes[0] = get_key_code_by_xkb(wtype, ks);
				cmd->delay_ms = delay_ms;
			} else if (!strcmp("-P", argv[i]) || !strcmp("-p", argv[i])) {
				// Press/release a key
				xkb_keysym_t ks = xkb_keysym_from_name(argv[i + 1], XKB_KEYSYM_CASE_INSENSITIVE);
				if (ks == XKB_KEY_NoSymbol) {
					fail("Unknown key '%s'", argv[i + 1]);
				}
				cmd->type = argv[i][1] == 'P' ? WTYPE_COMMAND_KEY_PRESS : WTYPE_COMMAND_KEY_RELEASE;
				cmd->single_key_code = get_key_code_by_xkb(wtype, ks);
			} else {
				fail("Unknown parameter %s", argv[i]);
			}
			prefix_with_space = false;
			i++;
			wtype->command_count++;
		} else {
			// Text
			cmd->type = WTYPE_COMMAND_TEXT;
			cmd->delay_ms = delay_ms;
			wtype->command_count++;

			size_t raw_len = strlen(argv[i]) + 2; // NULL byte and the potential space
			wchar_t text[raw_len];  // Upper bound on size
			memset(text, 0, sizeof(text));
			setlocale(LC_CTYPE, "");
			ssize_t ret = mbstowcs(
				prefix_with_space ? &text[1] : text,
				argv[i],
				prefix_with_space ? ARRAY_SIZE(text) - 1 : ARRAY_SIZE(text)
			);
			if (ret < 0) {
				fail("Failed to deencode input argv");
			}
			if (prefix_with_space) {
				text[0] = L' ';
				ret++;
			}
			cmd->key_codes = calloc(ret, sizeof(cmd->key_codes[0]));
			cmd->key_codes_len = ret;
			for (ssize_t k = 0; k < ret; k++) {
				cmd->key_codes[k] = get_key_code_by_wchar(wtype, text[k]);
			}
			prefix_with_space = true;
		}
	}
}


static void run_sleep(struct wtype *wtype, struct wtype_command *cmd)
{
	usleep(cmd->sleep_ms * 1000);
}


static void run_mod(struct wtype *wtype, struct wtype_command *cmd)
{
	if (cmd->type == WTYPE_COMMAND_MOD_PRESS) {
		wtype->mod_status |= cmd->mod;
	} else {
		wtype->mod_status &= ~cmd->mod;
	}

	zwp_virtual_keyboard_v1_modifiers(
		wtype->keyboard, wtype->mod_status & ~WTYPE_MOD_CAPSLOCK, 0,
		wtype->mod_status & WTYPE_MOD_CAPSLOCK, 0
	);

	wl_display_roundtrip(wtype->display);
}


// Returns the slot already mapped to the given symbol id, or WTYPE_MAX_SLOTS.
static size_t find_slot_for_sym(struct wtype *wtype, unsigned int sym)
{
	for (size_t i = 0; i < WTYPE_MAX_SLOTS; i++) {
		if (wtype->slot_syms[i] == sym) {
			return i;
		}
	}
	return WTYPE_MAX_SLOTS;
}

// Assigns the symbol to a free or least-recently-used unpinned slot without
// uploading the keymap (marks it pending instead). Returns the slot index.
static size_t assign_slot_for_sym(struct wtype *wtype, unsigned int sym)
{
	size_t lru_slot = WTYPE_MAX_SLOTS;
	for (size_t i = 0; i < WTYPE_MAX_SLOTS; i++) {
		if (wtype->slot_pinned[i]) {
			continue;
		}
		if (lru_slot == WTYPE_MAX_SLOTS
				|| wtype->slot_last_use[i] < wtype->slot_last_use[lru_slot]) {
			lru_slot = i;
		}
	}
	if (lru_slot == WTYPE_MAX_SLOTS) {
		fail("Out of keymap slots (too many keys held at once)");
	}
	wtype->slot_syms[lru_slot] = sym;
	wtype->slot_last_use[lru_slot] = ++wtype->use_counter;
	wtype->keymap_dirty = true;
	return lru_slot;
}

// Returns the slot to send the given symbol id from, assigning the symbol
// to a slot (and re-uploading the keymap) if needed.
static size_t slot_for_sym(struct wtype *wtype, unsigned int sym)
{
	if (sym == 0) {
		fail("Internal error: symbol id 0 is not typeable");
	}
	size_t slot = find_slot_for_sym(wtype, sym);
	if (slot != WTYPE_MAX_SLOTS) {
		wtype->slot_last_use[slot] = ++wtype->use_counter;
		return slot;
	}

	slot = assign_slot_for_sym(wtype, sym);
	upload_keymap(wtype);
	// Give slower clients a chance to apply the new keymap before the key
	// event referencing it arrives.
	usleep(10000);
	return slot;
}


static void run_key(struct wtype *wtype, struct wtype_command *cmd)
{
	size_t slot = slot_for_sym(wtype, cmd->single_key_code);
	// Pin the slot while the key is held (see slot_pinned).
	wtype->slot_pinned[slot] = cmd->type == WTYPE_COMMAND_KEY_PRESS;
	zwp_virtual_keyboard_v1_key(
		wtype->keyboard, 0, allow_keycodes[slot],
		cmd->type == WTYPE_COMMAND_KEY_PRESS ?
			WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED
	);
	wl_display_roundtrip(wtype->display);
}

static void type_keycode(struct wtype *wtype, unsigned int sym)
{
	unsigned int key_code = allow_keycodes[slot_for_sym(wtype, sym)];
	zwp_virtual_keyboard_v1_key(
			wtype->keyboard, 0, key_code, WL_KEYBOARD_KEY_STATE_PRESSED
	);
	wl_display_roundtrip(wtype->display);
	usleep(2000);
	zwp_virtual_keyboard_v1_key(
		wtype->keyboard, 0, key_code, WL_KEYBOARD_KEY_STATE_RELEASED
	);
	wl_display_roundtrip(wtype->display);
	usleep(2000);
}

// Types a batch of symbol ids in chunks whose unique symbols fit into the
// slots all at once, so that each chunk needs at most one keymap upload
// instead of one per new symbol.
static void type_batch(struct wtype *wtype, const unsigned int *syms, size_t len,
					   unsigned int delay_ms)
{
	size_t start = 0;
	while (start < len) {
		size_t capacity = 0;
		for (size_t i = 0; i < WTYPE_MAX_SLOTS; i++) {
			capacity += wtype->slot_pinned[i] ? 0 : 1;
		}

		// Grow the chunk while its unique symbols fit into the unpinned
		// slots all at once. Both assigning a symbol and bumping the LRU
		// stamp of an already-resident one lift the slot above everything
		// outside the chunk, so the chunk's assignments can never evict
		// each other.
		unsigned int chunk_syms[WTYPE_MAX_SLOTS];
		size_t chunk_unique = 0;
		size_t end = start;
		for (; end < len; end++) {
			bool counted = false;
			for (size_t i = 0; i < chunk_unique; i++) {
				if (chunk_syms[i] == syms[end]) {
					counted = true;
					break;
				}
			}
			if (counted) {
				continue;
			}
			size_t slot = find_slot_for_sym(wtype, syms[end]);
			if (slot != WTYPE_MAX_SLOTS && wtype->slot_pinned[slot]) {
				continue; // Resident and never evicted
			}
			if (chunk_unique == capacity) {
				break;
			}
			if (slot == WTYPE_MAX_SLOTS) {
				assign_slot_for_sym(wtype, syms[end]);
			} else {
				wtype->slot_last_use[slot] = ++wtype->use_counter;
			}
			chunk_syms[chunk_unique++] = syms[end];
		}
		if (end == start) {
			// No unpinned slot available; let slot_for_sym report it.
			end = start + 1;
		}

		if (wtype->keymap_dirty) {
			upload_keymap(wtype);
			usleep(10000);
		}
		for (size_t i = start; i < end; i++) {
			type_keycode(wtype, syms[i]);
			usleep(delay_ms * 1000);
		}
		start = end;
	}
}

static void run_text(struct wtype *wtype, struct wtype_command *cmd)
{
	type_batch(wtype, cmd->key_codes, cmd->key_codes_len, cmd->delay_ms);
}

static void run_text_stdin(struct wtype *wtype, struct wtype_command *cmd)
{
	char kbuf[8];
	size_t k = 0;
	wchar_t text_char;
	const size_t buf_size = 100;

	cmd->key_codes = calloc(buf_size, sizeof(cmd->key_codes[0]));
	cmd->key_codes_len = 0;

	setlocale(LC_CTYPE, "");
	while (1) {
		if ((kbuf[k] = fgetc(stdin)) == EOF) {
			break;
		}

		kbuf[k+1] = '\0';
		size_t ret = mbstowcs(&text_char, kbuf, 1);
		if (ret == -1) {
			k++;
			if (k >= ARRAY_SIZE(kbuf) - 1) {
				break;
			}
			continue;
		} else if (ret == 0) {
			k = 0;
			continue;
		}
		k = 0;

		unsigned int key_code = get_key_code_by_wchar(wtype, text_char);
		cmd->key_codes[cmd->key_codes_len++] = key_code;

		if (cmd->key_codes_len == buf_size) {
			type_batch(wtype, cmd->key_codes, cmd->key_codes_len, cmd->delay_ms);
			cmd->key_codes_len = 0;
		}
	}

	if (cmd->key_codes_len != 0) {
		type_batch(wtype, cmd->key_codes, cmd->key_codes_len, cmd->delay_ms);
	}

	free(cmd->key_codes);
}

static void run_commands(struct wtype *wtype)
{
	void (*handlers[])(struct wtype *, struct wtype_command *) = {
		[WTYPE_COMMAND_SLEEP] = run_sleep,
		[WTYPE_COMMAND_MOD_PRESS] = run_mod,
		[WTYPE_COMMAND_MOD_RELEASE] = run_mod,
		[WTYPE_COMMAND_KEY_PRESS] = run_key,
		[WTYPE_COMMAND_KEY_RELEASE] = run_key,
		[WTYPE_COMMAND_TEXT] = run_text,
		[WTYPE_COMMAND_TEXT_STDIN] = run_text_stdin,
	};
	for (unsigned int i = 0; i < wtype->command_count; i++) {
		handlers[wtype->commands[i].type](wtype, &wtype->commands[i]);
	}
}


static void print_keysym_name(xkb_keysym_t keysym, FILE *f)
{
	char sym_name[256];

	int ret = xkb_keysym_get_name(keysym, sym_name, sizeof(sym_name));
	if (ret <= 0) {
		fail("Unable to get XKB symbol name for keysym %04x\n", keysym);
		return;
	}

	fprintf(f, "%s", sym_name);
}


static void upload_keymap(struct wtype *wtype)
{
	char filename[] = "/tmp/wtype-XXXXXX";
	int fd = mkstemp(filename);
	if (fd < 0) {
		fail("Failed to create the temporary keymap file");
	}
	unlink(filename);
	FILE *f = fdopen(fd, "w");

	fprintf(f, "xkb_keymap {\n");

	unsigned int max_keycode = 0;
	for (size_t i = 0; i < WTYPE_MAX_SLOTS; i++) {
		if (allow_keycodes[i] > max_keycode) {
			max_keycode = allow_keycodes[i];
		}
	}
	fprintf(
		f,
		"xkb_keycodes \"(unnamed)\" {\n"
		"minimum = 8;\n"
		"maximum = %u;\n",
		max_keycode + 8 + 1
	);
	for (size_t i = 0; i < WTYPE_MAX_SLOTS; i++) {
		if (wtype->slot_syms[i] == 0) {
			continue;
		}
		fprintf(f, "<K%zu> = %u;\n", i + 1, allow_keycodes[i] + 8);
	}
	fprintf(f, "};\n");

	// TODO: Is including "complete" here really a good idea?
	fprintf(f, "xkb_types \"(unnamed)\" { include \"complete\" };\n");
	fprintf(f, "xkb_compatibility \"(unnamed)\" { include \"complete\" };\n");

	fprintf(f, "xkb_symbols \"(unnamed)\" {\n");
	for (size_t i = 0; i < WTYPE_MAX_SLOTS; i++) {
		if (wtype->slot_syms[i] == 0) {
			continue;
		}
		fprintf(f, "key <K%zu> {[", i + 1);
		print_keysym_name(wtype->keymap[wtype->slot_syms[i] - 1].xkb, f);
		fprintf(f, "]};\n");
	}
	fprintf(f, "};\n");

	fprintf(f, "};\n");
	fputc('\0', f);
	fflush(f);
	size_t keymap_size = ftell(f);

	zwp_virtual_keyboard_v1_keymap(
		wtype->keyboard, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fileno(f), keymap_size
	);

	wl_display_roundtrip(wtype->display);

	fclose(f);
	wtype->keymap_dirty = false;

	// Compositors may reset the xkb state on a keymap change, dropping
	// virtually-set modifiers (e.g. wlroots replays only physically held
	// keys). Restore them so -M state survives mid-typing re-uploads.
	if (wtype->mod_status != 0) {
		zwp_virtual_keyboard_v1_modifiers(
			wtype->keyboard, wtype->mod_status & ~WTYPE_MOD_CAPSLOCK, 0,
			wtype->mod_status & WTYPE_MOD_CAPSLOCK, 0
		);
		wl_display_roundtrip(wtype->display);
	}
}


int main(int argc, const char *argv[])
{
	if (argc < 2) {
		fail("Usage: %s <text-to-type>", argv[0]);
	}

	struct wtype wtype;
	memset(&wtype, 0, sizeof(wtype));

	parse_args(&wtype, argc, argv);

	// Pre-assign the first symbols to allowlist slots so that texts with up
	// to WTYPE_MAX_SLOTS unique symbols are covered by the initial keymap
	// upload and need no mid-typing re-uploads.
	for (size_t i = 0; i < wtype.keymap_len && i < WTYPE_MAX_SLOTS; i++) {
		wtype.slot_syms[i] = i + 1;
		wtype.slot_last_use[i] = ++wtype.use_counter;
	}

	wtype.display = wl_display_connect(NULL);
	if (wtype.display == NULL) {
		fail("Wayland connection failed");
	}
	wtype.registry = wl_display_get_registry(wtype.display);
	wl_registry_add_listener(wtype.registry, &registry_listener, &wtype);
	wl_display_dispatch(wtype.display);
	wl_display_roundtrip(wtype.display);

	if (wtype.manager == NULL) {
		fail("Compositor does not support the virtual keyboard protocol");
	}
	if (wtype.seat == NULL) {
		fail("No seat found");
	}

	wtype.keyboard = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(
		wtype.manager, wtype.seat
	);

	upload_keymap(&wtype);
	run_commands(&wtype);

	for (unsigned int i = 0; i < wtype.command_count; i++) {
		if (wtype.commands[i].type == WTYPE_COMMAND_TEXT) {
			free(wtype.commands[i].key_codes);
		}
	}
	free(wtype.commands);
	free(wtype.keymap);
	zwp_virtual_keyboard_v1_destroy(wtype.keyboard);
	zwp_virtual_keyboard_manager_v1_destroy(wtype.manager);
	wl_registry_destroy(wtype.registry);
	wl_display_disconnect(wtype.display);
}
