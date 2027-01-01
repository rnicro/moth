/* See LICENSE file for copyright and license details. */
#include <errno.h>
#include <ctype.h>
#include <dirent.h>
#include <locale.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#define MAX(A, B)             ((A) > (B) ? (A) : (B))
#define MIN(A, B)             ((A) < (B) ? (A) : (B))
#define BETWEEN(X, A, B)      ((A) <= (X) && (X) <= (B))
#define LENGTH(X)             (sizeof (X) / sizeof (X)[0])

#include "drwl.h"
#include "bufpool.h"
#include "xdg-activation-v1-protocol.h"
#include "wlr-layer-shell-unstable-v1-protocol.h"

#define TEXTW(X)              (drwl_font_getwidth(drw, (X)) + lrpad)

enum { SchemeNorm, SchemeSel }; /* color schemes */

struct item {
	char *text;
	char *matchtext;
	char *id;
	char **argv;
	struct item *left, *right;
};

static struct {
	struct wl_keyboard *wl_keyboard;
	struct xkb_context *xkb_context;
	struct xkb_keymap *xkb_keymap;
	struct xkb_state *xkb_state;

	struct {
		int delay;
		int period;
		int timer;
		enum wl_keyboard_key_state key_state;
		xkb_keysym_t sym;
	} repeat;

	int ctrl, alt;
} kbd = { .repeat.timer = -1, .repeat.period = -1 };

static char text[BUFSIZ] = "";
static int bh, mw, mh;
static int inputw = 0, promptw;
static int32_t scale = 1;
static int lrpad; /* sum of left and right padding */
static size_t cursor;
static struct item *items = NULL;
static size_t item_count, item_capacity;
static char **seen_ids;
static size_t seen_count, seen_capacity;
static struct item *matches, *matchend;
static struct item *prev, *curr, *next, *sel;
static int running = 0;

static struct wl_display *display;
static struct wl_compositor *compositor;
static struct wl_seat *seat;
static struct wl_shm *shm;
static struct wl_data_device_manager *data_device_manager;
static struct wl_data_device *data_device;
static struct wl_data_offer *data_offer;
static struct zwlr_layer_shell_v1 *layer_shell;
static struct zwlr_layer_surface_v1 *layer_surface;
static struct xdg_activation_v1 *activation;
static struct wl_surface *surface;
static struct wl_registry *registry;
static Drwl *drw;
static BufPool pool;
static struct wl_callback *frame_callback;
/* default output supplied by compositor */
static struct wl_output *output = NULL; 

#include "config.h"

static int case_insensitive;

static void
noop()
{
	/*
	 * meow :3c
	 */
}

static void
die(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);

	if (fmt[0] && fmt[strlen(fmt)-1] == ':') {
		fputc(' ', stderr);
		perror(NULL);
	} else {
		fputc('\n', stderr);
	}

	exit(EXIT_FAILURE);
}

static void
activation_token_handle_done(void *data,
	struct xdg_activation_token_v1 *activation_token, const char *token)
{
	struct item *item = data;

	xdg_activation_token_v1_destroy(activation_token);

	switch (fork()) {
	case -1:
		die("fork:");
	case 0:
		setenv("XDG_ACTIVATION_TOKEN", token, 1);
		execvp(item->argv[0], item->argv);
		die("execvp:");
	}

	running = 0;
}

static const struct xdg_activation_token_v1_listener activation_token_listener = {
	.done = activation_token_handle_done,
};

static int
exec_cmd(struct item *item)
{
	struct xdg_activation_token_v1 *activation_token;

	activation_token = xdg_activation_v1_get_activation_token(activation);
	xdg_activation_token_v1_set_surface(activation_token, surface);
	xdg_activation_token_v1_add_listener(activation_token,
		&activation_token_listener, item);
	xdg_activation_token_v1_commit(activation_token);

	return 0;
}

static void
parse_color(uint32_t *dest, const char *src)
{
	int len;

	if (src[0] == '#')
		src++;
	len = strlen(src);
	if (len != 6 && len != 8)
		die("bad color: %s", src);

	*dest = strtoul(src, NULL, 16);
	if (len == 6)
		*dest = (*dest << 8) | 0xFF;
}

static void
loadfonts(void)
{
	char fontattrs[12];

	drwl_font_destroy(drw->font);
	snprintf(fontattrs, sizeof(fontattrs), "dpi=%d", 96 * scale);
	if (!(drwl_font_create(drw, LENGTH(fonts), fonts, fontattrs)))
		die("no fonts could be loaded");

	lrpad = drw->font->height;
	bh = drw->font->height + 2;
	mh = bh;
	promptw = (prompt && *prompt) ? TEXTW(prompt) - lrpad / 4 : 0;
}

static unsigned int
textw_clamp(const char *str, unsigned int n)
{
	unsigned int w = drwl_font_getwidth_clamp(drw, str, n) + lrpad;
	return MIN(w, n);
}

static void
appenditem(struct item *item, struct item **list, struct item **last)
{
	if (*last)
		(*last)->right = item;
	else
		*list = item;

	item->left = *last;
	item->right = NULL;
	*last = item;
}

static void
calcoffsets(void)
{
	int i, n;

	n = mw - (promptw + inputw + TEXTW("<") + TEXTW(">"));
	/* calculate which items will begin the next page and previous page */
	for (i = 0, next = curr; next; next = next->right)
		if ((i += textw_clamp(next->text, n)) > n)
			break;
	for (i = 0, prev = curr; prev && prev->left; prev = prev->left)
		if ((i += textw_clamp(prev->left->text, n)) > n)
			break;
}

static void
cleanup(void)
{
	size_t i, j;

	for (i = 0; i < item_count; i++) {
		free(items[i].text);
		free(items[i].matchtext);
		free(items[i].id);
		for (j = 0; items[i].argv && items[i].argv[j]; j++)
			free(items[i].argv[j]);
		free(items[i].argv);
	}
	free(items);
	for (i = 0; i < seen_count; i++)
		free(seen_ids[i]);
	free(seen_ids);

	if (kbd.wl_keyboard)
		wl_keyboard_destroy(kbd.wl_keyboard);
	if (kbd.xkb_state)
		xkb_state_unref(kbd.xkb_state);
	if (kbd.xkb_keymap)
		xkb_keymap_unref(kbd.xkb_keymap);
	if (kbd.xkb_context)
		xkb_context_unref(kbd.xkb_context);
	if (kbd.repeat.timer >= 0)
		close(kbd.repeat.timer);

	bufpool_cleanup(&pool);
	drwl_setimage(drw, NULL);
	drwl_destroy(drw);
	drwl_fini();

	wl_data_device_release(data_device);
	zwlr_layer_shell_v1_destroy(layer_shell);
	xdg_activation_v1_destroy(activation);
	wl_shm_destroy(shm);
	wl_compositor_destroy(compositor);
	wl_registry_destroy(registry);
	wl_display_disconnect(display);
}

static int
drawitem(struct item *item, int x, int y, int w)
{
	if (item == sel)
		drwl_setscheme(drw, colors[SchemeSel]);
	else
		drwl_setscheme(drw, colors[SchemeNorm]);

	return drwl_text(drw, x, y, w, bh, lrpad / 2, item->text, 0);
}

static void
drawmenu(void)
{
	unsigned int curpos;
	struct item *item;
	int x = 0, w;
	DrwBuf *buf;

	errno = 0;
	if (!(buf = bufpool_getbuf(&pool, shm, mw, mh)))
		die(errno ? "bufpool_getbuf:" : "no buffer available");
	drwl_setimage(drw, buf->image);

	drwl_setscheme(drw, colors[SchemeNorm]);
	drwl_rect(drw, 0, 0, mw, mh, 1, 1);

	if (prompt && *prompt) {
		drwl_setscheme(drw, colors[SchemeSel]);
		x = drwl_text(drw, x, 0, promptw, bh, lrpad / 2, prompt, 0);
	}
	/* draw input field */
	w = !matches ? mw - x : inputw;
	drwl_setscheme(drw, colors[SchemeNorm]);
	drwl_text(drw, x, 0, w, bh, lrpad / 2, text, 0);

	curpos = TEXTW(text) - TEXTW(&text[cursor]);
	if ((curpos += lrpad / 2 - 1) < w) {
		drwl_setscheme(drw, colors[SchemeNorm]);
		drwl_rect(drw, x + curpos, (bh - drw->font->height) / 2 + 1,
			2, drw->font->height - 2, 1, 0);
	}

	if (matches) {
		/* draw horizontal list */
		x += inputw;
		w = TEXTW("<");
		if (curr->left) {
			drwl_setscheme(drw, colors[SchemeNorm]);
			drwl_text(drw, x, 0, w, bh, lrpad / 2, "<", 0);
		}
		x += w;
		for (item = curr; item != next; item = item->right)
			x = drawitem(item, x, 0, textw_clamp(item->text, mw - x - TEXTW(">")));
		if (next) {
			w = TEXTW(">");
			drwl_setscheme(drw, colors[SchemeNorm]);
			drwl_text(drw, mw - w, 0, w, bh, lrpad / 2, ">", 0);
		}
	}

	drwl_setimage(drw, NULL);
	wl_surface_set_buffer_scale(surface, scale);
	wl_surface_attach(surface, buf->wl_buf, 0, 0);
	wl_surface_damage_buffer(surface, 0, 0, mw, mh);
	wl_surface_commit(surface);
}

static void
frame_callback_handle_done(void *data, struct wl_callback *callback,
		uint32_t time)
{
	wl_callback_destroy(frame_callback);
	frame_callback = NULL;
	drawmenu();
}

static const struct wl_callback_listener frame_callback_listener = {
	.done = frame_callback_handle_done,
};

static void
redraw()
{
	if (frame_callback)
		return;
	frame_callback = wl_surface_frame(surface);
	wl_callback_add_listener(frame_callback, &frame_callback_listener, NULL);
	wl_surface_commit(surface);
}

static void
match(void)
{
	static char **tokv = NULL;
	static int tokn = 0;

	char buf[sizeof text], query[sizeof text], *s;
	int i, tokc = 0;
	size_t n, len, textsize;
	struct item *item, *lprefix, *lsubstr, *prefixend, *substrend;

	strcpy(buf, text);
	if (case_insensitive)
		for (s = buf; *s; s++)
			*s = tolower((unsigned char)*s);
	strcpy(query, buf);
	/* separate input text into tokens to be matched individually */
	for (s = strtok(buf, " "); s; tokv[tokc - 1] = s, s = strtok(NULL, " "))
		if (++tokc > tokn && !(tokv = realloc(tokv, ++tokn * sizeof *tokv)))
			die("cannot realloc %zu bytes:", tokn * sizeof *tokv);
	len = tokc ? strlen(tokv[0]) : 0;

	matches = lprefix = lsubstr = matchend = prefixend = substrend = NULL;
	textsize = strlen(text) + 1;
	for (n = 0; n < item_count; n++) {
		item = &items[n];
		const char *matchtext = item->matchtext ? item->matchtext : item->text;

		for (i = 0; i < tokc; i++)
			if (!strstr(matchtext, tokv[i]))
				break;
		if (i != tokc) /* not all tokens match */
			continue;
		/* exact matches go first, then prefixes, then substrings */
		if (!tokc || !strncmp(query, matchtext, textsize))
			appenditem(item, &matches, &matchend);
		else if (!strncmp(tokv[0], matchtext, len))
			appenditem(item, &lprefix, &prefixend);
		else
			appenditem(item, &lsubstr, &substrend);
	}
	if (lprefix) {
		if (matches) {
			matchend->right = lprefix;
			lprefix->left = matchend;
		} else
			matches = lprefix;
		matchend = prefixend;
	}
	if (lsubstr) {
		if (matches) {
			matchend->right = lsubstr;
			lsubstr->left = matchend;
		} else
			matches = lsubstr;
		matchend = substrend;
	}
	curr = sel = matches;
	calcoffsets();
}

static void
insert(const char *str, ssize_t n)
{
	if (strlen(text) + n > sizeof text - 1)
		return;
	/* move existing text out of the way, insert new text, and update cursor */
	memmove(&text[cursor + n], &text[cursor], sizeof text - cursor - MAX(n, 0));
	if (str)
		memcpy(&text[cursor], str, n);
	cursor += n;
	match();
}

static size_t
nextrune(int inc)
{
	ssize_t n;

	/* return location of next utf8 rune in the given direction (+1 or -1) */
	for (n = cursor + inc; n + inc >= 0 && (text[n] & 0xc0) == 0x80; n += inc)
		;
	return n;
}

static void
movewordedge(int dir)
{
	if (dir < 0) { /* move cursor to the start of the word*/
		while (cursor > 0 && strchr(worddelimiters, text[nextrune(-1)]))
			cursor = nextrune(-1);
		while (cursor > 0 && !strchr(worddelimiters, text[nextrune(-1)]))
			cursor = nextrune(-1);
	} else { /* move cursor to the end of the word */
		while (text[cursor] && strchr(worddelimiters, text[cursor]))
			cursor = nextrune(+1);
		while (text[cursor] && !strchr(worddelimiters, text[cursor]))
			cursor = nextrune(+1);
	}
}

static void
paste(void)
{
	int fds[2];
	ssize_t n;
	char buf[1024];

	if (!data_offer)
		return;

	if (pipe(fds) < 0)
		die("pipe");

	wl_data_offer_receive(data_offer, "text/plain", fds[1]);
	close(fds[1]);

	wl_display_roundtrip(display);

	for (;;) {
		n = read(fds[0], buf, sizeof(buf));
		if (n <= 0)
			break;
		insert(buf, n);
	}
	close(fds[0]);

	wl_data_offer_destroy(data_offer);
	data_offer = NULL;
}

static void
keyboard_keypress(enum wl_keyboard_key_state state, xkb_keysym_t sym)
{
	char buf[8];

	if (state != WL_KEYBOARD_KEY_STATE_PRESSED)
		return;

	if (kbd.ctrl) {
		switch (xkb_keysym_to_lower(sym)) {
		case XKB_KEY_b: sym = XKB_KEY_Left; break;
		case XKB_KEY_c: sym = XKB_KEY_Escape; break;
		case XKB_KEY_d: sym = XKB_KEY_Delete; break;
		case XKB_KEY_f: sym = XKB_KEY_BackSpace; break;
		case XKB_KEY_g: sym = XKB_KEY_Escape; break;
		case XKB_KEY_h: sym = XKB_KEY_BackSpace; break;
		case XKB_KEY_j: /* fallthrough */
		case XKB_KEY_J: /* fallthrough */
		case XKB_KEY_m: /* fallthrough */
		case XKB_KEY_M: sym = XKB_KEY_Return; break;
		case XKB_KEY_n: sym = XKB_KEY_Down; break;
		case XKB_KEY_p: sym = XKB_KEY_Up; break;

		case XKB_KEY_v: /* paste from clipboard */
			paste();
			goto draw;
		case XKB_KEY_Left:
		case XKB_KEY_KP_Left:
			movewordedge(-1);
			goto draw;
		case XKB_KEY_Right:
		case XKB_KEY_KP_Right:
			movewordedge(+1);
			goto draw;
		case XKB_KEY_Return:
		case XKB_KEY_KP_Enter:
			break;
		case XKB_KEY_bracketleft:
			cleanup();
			exit(EXIT_FAILURE);
		default:
			return;
		}
	} else if (kbd.alt) {
		switch(sym) {
		case XKB_KEY_b:
			movewordedge(-1);
			goto draw;
		case XKB_KEY_f:
			movewordedge(+1);
			goto draw;
		case XKB_KEY_g: sym = XKB_KEY_Home;  break;
		case XKB_KEY_G: sym = XKB_KEY_End;   break;
		case XKB_KEY_h: sym = XKB_KEY_Up;    break;
		case XKB_KEY_j: sym = XKB_KEY_Next;  break;
		case XKB_KEY_k: sym = XKB_KEY_Prior; break;
		case XKB_KEY_l: sym = XKB_KEY_Down;  break;
		default:
			return;
		}
	}

	switch (sym) {
	case XKB_KEY_Delete:
	case XKB_KEY_KP_Delete:
		if (text[cursor] == '\0')
			return;
		cursor = nextrune(+1);
		/* fallthrough */
	case XKB_KEY_BackSpace:
		if (cursor == 0)
			return;
		insert(NULL, nextrune(-1) - cursor);
		break;
	case XKB_KEY_End:
	case XKB_KEY_KP_End:
		if (text[cursor] != '\0') {
			cursor = strlen(text);
			break;
		}
		if (next) {
			/* jump to end of list and position items in reverse */
			curr = matchend;
			calcoffsets();
			curr = prev;
			calcoffsets();
			while (next && (curr = curr->right))
				calcoffsets();
		}
		sel = matchend;
		break;
	case XKB_KEY_Escape:
		cleanup();
		exit(EXIT_FAILURE);
	case XKB_KEY_Home:
	case XKB_KEY_KP_Home:
		if (sel == matches) {
			cursor = 0;
			break;
		}
		sel = curr = matches;
		calcoffsets();
		break;
	case XKB_KEY_Left:
	case XKB_KEY_KP_Left:
		if (cursor > 0 && (!sel || !sel->left)) {
			cursor = nextrune(-1);
			break;
		}
		/* fallthrough */
	case XKB_KEY_Up:
	case XKB_KEY_KP_Up:
		if (sel && sel->left && (sel = sel->left)->right == curr) {
			curr = prev;
			calcoffsets();
		}
		break;
	case XKB_KEY_Next:
	case XKB_KEY_KP_Next:
		if (!next)
			return;
		sel = curr = next;
		calcoffsets();
		break;
	case XKB_KEY_Prior:
	case XKB_KEY_KP_Prior:
		if (!prev)
			return;
		sel = curr = prev;
		calcoffsets();
		break;
	case XKB_KEY_Return:
	case XKB_KEY_KP_Enter:
		if (sel)
			exec_cmd(sel);
		break;
	case XKB_KEY_Right:
	case XKB_KEY_KP_Right:
		if (text[cursor] != '\0') {
			cursor = nextrune(+1);
			break;
		}
		/* fallthrough */
	case XKB_KEY_Down:
	case XKB_KEY_KP_Down:
		if (sel && sel->right && (sel = sel->right) == next) {
			curr = next;
			calcoffsets();
		}
		break;
	default:
		if (xkb_keysym_to_utf8(sym, buf, 8))
			insert(buf, strnlen(buf, 8));
	}
draw:
	redraw();
}

static void
keyboard_handle_keymap(void *data, struct wl_keyboard *wl_keyboard,
		uint32_t format, int32_t fd, uint32_t size)
{
	char *map_shm;

	if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1)
		die("unknown keymap");

	map_shm = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
	if (map_shm == MAP_FAILED)
		die("mmap:");
	
	kbd.xkb_keymap = xkb_keymap_new_from_string(kbd.xkb_context, map_shm,
		XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
	munmap(map_shm, size);
	close(fd);

	kbd.xkb_state = xkb_state_new(kbd.xkb_keymap);
}

static void
keyboard_handle_leave(void *data, struct wl_keyboard *wl_keyboard,
		uint32_t serial, struct wl_surface *surface)
{
	/*
	 * In dmenu(1), if the keyboard cannot be grabbed, it will
	 * immediately exit. This is done before dmenu is initialized,
	 * but can't be the same for Wayland. If a new layer surface
	 * wants keyboard, it will get keyboard, set_exclusivity doesn't
	 * seem to work.
	 */
	 die("lost keyboard");
}

static void
keyboard_handle_key(void *data, struct wl_keyboard *wl_keyboard,
		uint32_t serial, uint32_t time, uint32_t key, uint32_t _key_state)
{
	struct itimerspec spec = { 0 };
	enum wl_keyboard_key_state key_state = _key_state;
	xkb_keysym_t sym = xkb_state_key_get_one_sym(kbd.xkb_state, key + 8);

	keyboard_keypress(key_state, sym);

	if (key_state == WL_KEYBOARD_KEY_STATE_PRESSED && kbd.repeat.period >= 0) {
		kbd.repeat.key_state = key_state;
		kbd.repeat.sym = sym;
		spec.it_value.tv_sec = kbd.repeat.delay / 1000;
		spec.it_value.tv_nsec = (kbd.repeat.delay % 1000) * 1000000l;
	} 
	timerfd_settime(kbd.repeat.timer, 0, &spec, NULL);
}

static void
keyboard_handle_modifiers(void *data, struct wl_keyboard *wl_keyboard,
		uint32_t serial, uint32_t mods_depressed,
		uint32_t mods_latched, uint32_t mods_locked, uint32_t group)
{
	/* 'modifiers' event may handle before 'keymap' event,
	 * but kbd.xkb_state needs 'keymap' event to get,
	 * so check the state and skip it when NULL. */
	if (!kbd.xkb_state)
		return;

	xkb_state_update_mask(kbd.xkb_state,
		mods_depressed, mods_latched, mods_locked, 0, 0, group);
	kbd.ctrl = xkb_state_mod_name_is_active(kbd.xkb_state,
		XKB_MOD_NAME_CTRL,
		XKB_STATE_MODS_DEPRESSED | XKB_STATE_MODS_LATCHED);
	kbd.alt = xkb_state_mod_name_is_active(kbd.xkb_state,
		XKB_MOD_NAME_ALT,
		XKB_STATE_MODS_DEPRESSED | XKB_STATE_MODS_LATCHED);
}

static void
keyboard_repeat(void)
{
	struct itimerspec spec = { 0 };

	keyboard_keypress(kbd.repeat.key_state, kbd.repeat.sym);

	spec.it_value.tv_sec = kbd.repeat.period / 1000;
	spec.it_value.tv_nsec = (kbd.repeat.period % 1000) * 1000000l;
	timerfd_settime(kbd.repeat.timer, 0, &spec, NULL);
}

static void
keyboard_handle_repeat_info(void *data, struct wl_keyboard *wl_keyboard,
		int32_t rate, int32_t delay)
{
	kbd.repeat.delay = delay;
	kbd.repeat.period = rate > 0 ? MAX(1, 1000 / rate) : -1;
}

static const struct wl_keyboard_listener keyboard_listener = {
	.keymap = keyboard_handle_keymap,
	.enter = noop,
	.leave = keyboard_handle_leave,
	.key = keyboard_handle_key,
	.modifiers = keyboard_handle_modifiers,
	.repeat_info = keyboard_handle_repeat_info,
};

static void
layer_surface_handle_configure(void *data, struct zwlr_layer_surface_v1 *layer_surface,
		uint32_t serial, uint32_t width, uint32_t height)
{
	if (mw / scale == width && mh / scale == height)
		return;

	mw = width * scale;
	mh = height * scale;
	inputw = mw / 3; /* input width: ~33% of output width */
	match();
	zwlr_layer_surface_v1_ack_configure(layer_surface, serial);
	drawmenu();
}

static void
layer_surface_handle_closed(void *data, struct zwlr_layer_surface_v1 *surface)
{
	running = 0;
}

static const struct zwlr_layer_surface_v1_listener layer_surface_listener = {
	.configure = layer_surface_handle_configure,
	.closed = layer_surface_handle_closed,
};

static void 
surface_handle_preferred_scale(void *data,
	struct wl_surface *wl_surface, int32_t factor)
{
	if (scale == factor)
		return;
	scale = factor;
	loadfonts();

	/* the scale of the surface is only known after an initial draw, not before :( */
	zwlr_layer_surface_v1_set_size(layer_surface, 0, mh / scale);
	redraw();
}

static const struct wl_surface_listener surface_listener = {
	.enter = noop,
	.leave = noop,
	.preferred_buffer_scale = surface_handle_preferred_scale,
	.preferred_buffer_transform = noop,
};

static void
data_device_handle_selection(void *data, struct wl_data_device *data_device,
		struct wl_data_offer *_data_offer)
{
	if (data_offer)
		wl_data_offer_destroy(data_offer);

	data_offer = _data_offer;
}

static const struct wl_data_device_listener data_device_listener = {
	.data_offer = noop,
	.selection = data_device_handle_selection,
};

static void
output_handle_name(void *data, struct wl_output *wl_output, const char *name)
{
	if (output_name && !strcmp(name, output_name))
		output = wl_output;
	else
		wl_output_destroy(wl_output);
}

static const struct wl_output_listener output_listener = {
	.geometry = noop,
	.mode = noop,
	.done = noop,
	.scale = noop,
	.name = output_handle_name,
	.description = noop,
};

static void
seat_handle_capabilities(void *data, struct wl_seat *wl_seat, enum wl_seat_capability caps)
{
	if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) || kbd.wl_keyboard)
		return;

	kbd.wl_keyboard = wl_seat_get_keyboard(seat);
	if (!(kbd.xkb_context = xkb_context_new(XKB_CONTEXT_NO_FLAGS)))
		die("xkb_context_new failed");
	if ((kbd.repeat.timer = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC)) < 0)
		die("timerfd_create:");
	wl_keyboard_add_listener(kbd.wl_keyboard, &keyboard_listener, NULL);
}

static const struct wl_seat_listener seat_listener = {
	.capabilities = seat_handle_capabilities,
	.name = noop,
};

static void
registry_handle_global(void *data, struct wl_registry *registry,
		uint32_t name, const char *interface, uint32_t version)
{
	if (!strcmp(interface, wl_compositor_interface.name))
		compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 6);
 	else if (!strcmp(interface, wl_shm_interface.name))
		shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
	else if (!strcmp(interface, zwlr_layer_shell_v1_interface.name))
		layer_shell = wl_registry_bind(registry, name,
			&zwlr_layer_shell_v1_interface, 1);
	else if (!strcmp(interface, wl_data_device_manager_interface.name))
		data_device_manager = wl_registry_bind(registry, name,
			&wl_data_device_manager_interface, 3);
	else if (!strcmp(interface, xdg_activation_v1_interface.name))
		activation = wl_registry_bind(registry, name, &xdg_activation_v1_interface, 1);
	else if (!strcmp(interface, wl_output_interface.name)) {
		struct wl_output *output = wl_registry_bind(registry, name,
			&wl_output_interface, 4);
		wl_output_add_listener(output, &output_listener, NULL);
	} else if (!strcmp(interface, wl_seat_interface.name)) {
		seat = wl_registry_bind (registry, name, &wl_seat_interface, 4);
		wl_seat_add_listener(seat, &seat_listener, NULL);
	}
}

static const struct wl_registry_listener registry_listener = {
	.global = registry_handle_global,
	.global_remove = noop,
};

static int
compare_items(const void *a, const void *b)
{
	const struct item *left = a;
	const struct item *right = b;

	return strcmp(left->text, right->text);
}

static void
free_argv(char **argv)
{
	size_t i;

	for (i = 0; argv && argv[i]; i++)
		free(argv[i]);
	free(argv);
}

static int
append_text(char **dst, size_t *len, size_t *capacity, const char *src)
{
	size_t n = strlen(src);
	char *tmp;

	if (*len + n + 1 > *capacity) {
		size_t next = *capacity ? *capacity : 32;
		while (next < *len + n + 1)
			next *= 2;
		if (!(tmp = realloc(*dst, next)))
			return -1;
		*dst = tmp;
		*capacity = next;
	}
	memcpy(*dst + *len, src, n + 1);
	*len += n;
	return 0;
}

static int
append_char(char **dst, size_t *len, size_t *capacity, char ch)
{
	char value[2] = { ch, '\0' };

	return append_text(dst, len, capacity, value);
}

static int
push_arg(char ***argv, size_t *argc, size_t *capacity, char *arg)
{
	char **tmp;

	if (*argc == *capacity) {
		size_t next = *capacity ? *capacity * 2 : 8;
		if (!(tmp = realloc(*argv, (next + 1) * sizeof(**argv))))
			return -1;
		*argv = tmp;
		*capacity = next;
	}
	(*argv)[(*argc)++] = arg;
	(*argv)[*argc] = NULL;
	return 0;
}

/* Parse a desktop Exec command without invoking a shell. */
static char **
parse_exec(const char *exec, const char *name, const char *desktopfile)
{
	char **argv = NULL, *word = NULL;
	size_t argc = 0, argcap = 0, wordlen = 0, wordcap = 0;
	int quoted = 0, escaped = 0, started = 0, drop = 0;
	const char *p;

	for (p = exec; *p; p++) {
		if (escaped) {
			if (append_char(&word, &wordlen, &wordcap, *p) < 0)
				goto fail;
			escaped = 0;
			started = 1;
			continue;
		}
		if (*p == '\\') {
			escaped = 1;
			started = 1;
			continue;
		}
		if (*p == '"') {
			quoted = !quoted;
			started = 1;
			continue;
		}
		if (!quoted && isspace((unsigned char)*p)) {
			if (started) {
				if (!drop) {
					char *arg = strdup(word ? word : "");
					if (!arg || push_arg(&argv, &argc, &argcap, arg) < 0) {
						free(arg);
						goto fail;
					}
				}
				wordlen = 0;
				if (word)
					word[0] = '\0';
				started = drop = 0;
			}
			continue;
		}
		if (*p == '%') {
			if (!p[1])
				goto fail;
			switch (*++p) {
			case '%':
				if (append_char(&word, &wordlen, &wordcap, '%') < 0)
					goto fail;
				break;
			case 'c':
				if (append_text(&word, &wordlen, &wordcap, name) < 0)
					goto fail;
				break;
			case 'k':
				if (append_text(&word, &wordlen, &wordcap, desktopfile) < 0)
					goto fail;
				break;
			case 'f': case 'F': case 'u': case 'U':
			case 'd': case 'D': case 'n': case 'N':
			case 'v': case 'm': case 'i':
				/* File, URL, and deprecated codes have no selection payload. */
				drop = 1;
				break;
			default:
				goto fail;
			}
			started = 1;
			continue;
		}
		if (append_char(&word, &wordlen, &wordcap, *p) < 0)
			goto fail;
		started = 1;
	}
	if (quoted || escaped)
		goto fail;
	if (started && !drop) {
		char *arg = strdup(word ? word : "");
		if (!arg || push_arg(&argv, &argc, &argcap, arg) < 0) {
			free(arg);
			goto fail;
		}
	}
	free(word);
	if (!argc)
		goto fail_argv;
	return argv;

fail:
	free(word);
fail_argv:
	free_argv(argv);
	return NULL;
}

static size_t
argv_length(char **argv)
{
	size_t n;

	for (n = 0; argv && argv[n]; n++)
		;
	return n;
}

static char **
wrap_terminal(char **app_argv)
{
	const char *command = getenv("TERMINAL");
	char **terminal_argv, **tmp;
	size_t terminal_count, app_count, i;

	if (!command || !*command)
		command = "foot";
	if (!(terminal_argv = parse_exec(command, "", ""))) {
		free_argv(app_argv);
		return NULL;
	}
	terminal_count = argv_length(terminal_argv);
	app_count = argv_length(app_argv);
	if (!(tmp = realloc(terminal_argv,
	    (terminal_count + app_count + 2) * sizeof(*terminal_argv)))) {
		free_argv(terminal_argv);
		free_argv(app_argv);
		return NULL;
	}
	terminal_argv = tmp;
	if (!(terminal_argv[terminal_count] = strdup("-e"))) {
		free_argv(terminal_argv);
		free_argv(app_argv);
		return NULL;
	}
	terminal_count++;
	for (i = 0; i < app_count; i++)
		terminal_argv[terminal_count++] = app_argv[i];
	terminal_argv[terminal_count] = NULL;
	free(app_argv);
	return terminal_argv;
}

static char *
desktop_unescape(const char *value)
{
	char *result, *out;

	if (!(result = malloc(strlen(value) + 1)))
		return NULL;
	for (out = result; *value; value++) {
		if (*value != '\\') {
			*out++ = *value;
			continue;
		}
		if (!value[1]) {
			free(result);
			return NULL;
		}
		switch (*++value) {
		case 's': *out++ = ' '; break;
		case 'n': *out++ = '\n'; break;
		case 't': *out++ = '\t'; break;
		case 'r': *out++ = '\r'; break;
		case '\\': *out++ = '\\'; break;
		default:
			free(result);
			return NULL;
		}
	}
	*out = '\0';
	return result;
}

static int
executable_exists(const char *command)
{
	char *paths, *cursor, *dir, *candidate;
	int found = 0;

	if (strchr(command, '/'))
		return access(command, X_OK) == 0;
	if (!(paths = strdup(getenv("PATH") ? getenv("PATH") : "")))
		return 0;
	cursor = paths;
	while ((dir = strsep(&cursor, ":"))) {
		if (asprintf(&candidate, "%s/%s", *dir ? dir : ".", command) < 0)
			continue;
		if (access(candidate, X_OK) == 0)
			found = 1;
		free(candidate);
		if (found)
			break;
	}
	free(paths);
	return found;
}

static int
mark_desktop_id(const char *id)
{
	char **tmp;
	size_t i;

	for (i = 0; i < seen_count; i++)
		if (!strcmp(seen_ids[i], id))
			return 0;
	if (seen_count == seen_capacity) {
		seen_capacity = seen_capacity ? seen_capacity * 2 : 128;
		if (!(tmp = realloc(seen_ids, seen_capacity * sizeof(*seen_ids))))
			die("realloc:");
		seen_ids = tmp;
	}
	if (!(seen_ids[seen_count] = strdup(id)))
		die("strdup:");
	seen_count++;
	return 1;
}

static void
add_item(char *name, const char *id, char **argv)
{
	struct item *item;
	char *p;

	if (item_count == item_capacity) {
		item_capacity = item_capacity ? item_capacity * 2 : 128;
		if (!(items = realloc(items,
		    (item_capacity + 1) * sizeof(*items))))
			die("realloc:");
	}
	item = &items[item_count++];
	*item = (struct item){0};
	item->text = name;
	if (!(item->id = strdup(id)))
		die("strdup:");
	item->argv = argv;
	if (case_insensitive) {
		if (!(item->matchtext = strdup(name)))
			die("strdup:");
		for (p = item->matchtext; *p; p++)
			*p = tolower((unsigned char)*p);
	}
	items[item_count] = (struct item){0};
}

static void
load_desktop(const char *path, const char *id)
{
	FILE *fp;
	char *line = NULL, *name = NULL, *exec = NULL, *type = NULL;
	char *tryexec = NULL, *value, *key, *decoded;
	size_t n = 0;
	int in_entry = 0, hidden = 0, nodisplay = 0, terminal = 0;
	char **argv = NULL;

	if (!(fp = fopen(path, "r")))
		return;
	if (!mark_desktop_id(id)) {
		fclose(fp);
		return;
	}
	while (getline(&line, &n, fp) >= 0) {
		line[strcspn(line, "\r\n")] = '\0';
		key = line;
		while (isspace((unsigned char)*key))
			key++;
		if (*key == '[') {
			in_entry = !strcmp(key, "[Desktop Entry]");
			continue;
		}
		if (!in_entry || !*key || *key == '#')
			continue;
		value = strchr(key, '=');
		if (!value)
			continue;
		*value++ = '\0';
		while (*value && isspace((unsigned char)*value))
			value++;
		if (!strcmp(key, "Name")) {
			free(name);
			name = strdup(value);
		} else if (!strcmp(key, "Exec")) {
			free(exec);
			exec = strdup(value);
		} else if (!strcmp(key, "Type")) {
			free(type);
			type = strdup(value);
		} else if (!strcmp(key, "TryExec")) {
			free(tryexec);
			tryexec = strdup(value);
		} else if (!strcmp(key, "Hidden")) {
			hidden = !strcmp(value, "true");
		} else if (!strcmp(key, "NoDisplay")) {
			nodisplay = !strcmp(value, "true");
		} else if (!strcmp(key, "Terminal")) {
			terminal = !strcmp(value, "true");
		}
	}
	fclose(fp);
	free(line);

	if (!hidden && !nodisplay && type && !strcmp(type, "Application") &&
	    name && *name && exec && *exec &&
	    (!tryexec || executable_exists(tryexec))) {
		if ((decoded = desktop_unescape(name))) {
			argv = parse_exec(exec, decoded, path);
			if (argv && terminal)
				argv = wrap_terminal(argv);
			if (argv)
				add_item(decoded, id, argv);
			else
				free(decoded);
		}
	}
	free(name);
	free(exec);
	free(type);
	free(tryexec);
}

static void
readappsdir(const char *root, const char *relative, unsigned int depth)
{
	DIR *dp;
	struct dirent *entry;
	char *dirpath, *path, *subpath, *id, *p;
	struct stat st;

	if (depth > 16)
		return;
	if (asprintf(&dirpath, "%s%s%s", root,
	    *relative ? "/" : "", relative) < 0)
		return;
	if (!(dp = opendir(dirpath))) {
		free(dirpath);
		return;
	}
	while ((entry = readdir(dp))) {
		if (entry->d_name[0] == '.')
			continue;
		if (asprintf(&path, "%s/%s", dirpath, entry->d_name) < 0)
			continue;
		if (asprintf(&subpath, "%s%s%s", relative,
		    *relative ? "/" : "", entry->d_name) < 0) {
			free(path);
			continue;
		}
		if (lstat(path, &st) == 0) {
			if (S_ISDIR(st.st_mode)) {
				readappsdir(root, subpath, depth + 1);
			} else if (strlen(entry->d_name) > 8 &&
			    !strcmp(entry->d_name + strlen(entry->d_name) - 8, ".desktop")) {
				if (S_ISLNK(st.st_mode) && stat(path, &st) < 0) {
					/* Ignore broken desktop-file symlinks. */
				} else if (S_ISREG(st.st_mode)) {
					if (!(id = strdup(subpath)))
						die("strdup:");
					for (p = id; *p; p++)
						if (*p == '/')
							*p = '-';
					load_desktop(path, id);
					free(id);
				}
			}
		}
		free(path);
		free(subpath);
	}
	closedir(dp);
	free(dirpath);
}

static void
readapps(void)
{
	const char *data_home = getenv("XDG_DATA_HOME");
	const char *data_dirs = getenv("XDG_DATA_DIRS");
	const char *home = getenv("HOME");
	char *dir, *paths, *cursor, *apps;

	if (data_home && *data_home) {
		if (asprintf(&apps, "%s/applications", data_home) >= 0) {
			readappsdir(apps, "", 0);
			free(apps);
		}
	} else if (home && *home) {
		if (asprintf(&apps, "%s/.local/share/applications", home) >= 0) {
			readappsdir(apps, "", 0);
			free(apps);
		}
	}
	if (!data_dirs || !*data_dirs)
		data_dirs = "/usr/local/share:/usr/share";
	if (!(paths = strdup(data_dirs)))
		die("strdup:");
	cursor = paths;
	while ((dir = strsep(&cursor, ":"))) {
		if (asprintf(&apps, "%s/applications", *dir ? dir : ".") < 0)
			continue;
		readappsdir(apps, "", 0);
		free(apps);
	}
	free(paths);
	if (item_count > 1)
		qsort(items, item_count, sizeof(*items), compare_items);
	if (!items && !(items = calloc(1, sizeof(*items))))
		die("calloc:");
	items[item_count] = (struct item){0};
}

static void
make_status(char *buf, size_t size)
{
	char volume[32] = "N/A", battery[32] = "N/A", clocktext[32] = "";
	char line[128], *p;
	FILE *fp;
	double level;
	int capacity;
	time_t now;
	struct tm tm;

	if ((fp = popen("wpctl get-volume @DEFAULT_AUDIO_SINK@ 2>/dev/null", "r"))) {
		if (fgets(line, sizeof(line), fp)) {
			if (strstr(line, "[MUTED]")) {
				snprintf(volume, sizeof(volume), "muted");
			} else if ((p = strstr(line, "Volume:")) &&
			    sscanf(p + 7, "%lf", &level) == 1) {
				snprintf(volume, sizeof(volume), "%.0f%%", level * 100.0);
			}
		}
		pclose(fp);
	}
	if ((fp = fopen("/sys/class/power_supply/BAT0/capacity", "r"))) {
		if (fscanf(fp, "%d", &capacity) == 1)
			snprintf(battery, sizeof(battery), "%d%%", capacity);
		fclose(fp);
	}
	now = time(NULL);
	if (localtime_r(&now, &tm))
		strftime(clocktext, sizeof(clocktext), "%I:%M %p", &tm);
	snprintf(buf, size, "%s · %s · %s", volume, battery, clocktext);
}
static void
run(void)
{
	struct pollfd pfds[] = { 
		{ wl_display_get_fd(display), POLLIN },
		{ kbd.repeat.timer, POLLIN },
	}; 

	running = 1;
	while (running) { 
		wl_display_flush(display);

		int ret;
		do {
			ret = poll(pfds, LENGTH(pfds), -1);
		} while (ret < 0 && errno == EINTR);
		if (ret < 0)
			die("poll:");

		if (pfds[0].revents & POLLIN)
			if (wl_display_dispatch(display) < 0)
				die("display dispatch failed");

		if (pfds[1].revents & POLLIN)
			keyboard_repeat();
	}
}

static void
setup(void)
{
	if (!(display = wl_display_connect(NULL)))
		die("failed to connect to wayland");

	registry = wl_display_get_registry(display);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	wl_display_roundtrip(display);
	wl_display_roundtrip(display); /* output & seat listeners */
	
	if (!compositor)
		die("wl_compositor not available");
	if (!shm)
		die("wl_shm not available");
	if (!layer_shell)
		die("layer_shell not available");
	if (!data_device_manager)
		die("data_device_manager not available");

	if (output_name && !output)
		die("output %s not found", output_name);

	data_device = wl_data_device_manager_get_data_device(
		data_device_manager, seat);
	wl_data_device_add_listener(data_device, &data_device_listener, NULL);

	drwl_init();
	if (!(drw = drwl_create()))
		die("cannot create drwl drawing context");
	loadfonts();

	surface = wl_compositor_create_surface(compositor);
	wl_surface_add_listener(surface, &surface_listener, NULL);

	layer_surface = zwlr_layer_shell_v1_get_layer_surface(layer_shell,
				surface, output, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "moth");
	zwlr_layer_surface_v1_set_size(layer_surface, 0, mh);
	zwlr_layer_surface_v1_set_anchor(layer_surface,
		ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
		ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
	zwlr_layer_surface_v1_set_exclusive_zone(layer_surface, -1);
	zwlr_layer_surface_v1_set_keyboard_interactivity(layer_surface, 1);
	zwlr_layer_surface_v1_add_listener(layer_surface, &layer_surface_listener, NULL);

	wl_surface_commit(surface);
}

static void
usage(void)
{
	die("usage: moth [-iv] [-p prompt] [-f font] [-o output]\n"
	    "           [-nb color] [-nf color] [-sb color] [-sf color]");
}

int
main(int argc, char *argv[])
{
	int i;

	for (i = 1; i < argc; i++) {
		/* these options take no arguments */
		if (!strcmp(argv[i], "-v")) {
			puts("moth-"VERSION);
			exit(0);
		} else if (!strcmp(argv[i], "-i")) {
			case_insensitive = 1;
		} else if (i + 1 == argc)
			usage();
		else if (!strcmp(argv[i], "-o"))
			output_name = argv[++i];
		else if (!strcmp(argv[i], "-p"))
			prompt = argv[++i];
		else if (!strcmp(argv[i], "-f"))
			fonts[0] = argv[++i];
		else if (!strcmp(argv[i], "-nb"))
			parse_color(&colors[SchemeNorm][ColBg], argv[++i]);
		else if (!strcmp(argv[i], "-nf"))
			parse_color(&colors[SchemeNorm][ColFg], argv[++i]);
		else if (!strcmp(argv[i], "-sb"))
			parse_color(&colors[SchemeSel][ColBg], argv[++i]);
		else if (!strcmp(argv[i], "-sf"))
			parse_color(&colors[SchemeSel][ColFg], argv[++i]);
		else
			usage();
	}

	if (!prompt) {
		static char status[128];
		make_status(status, sizeof(status));
		prompt = status;
	}
	readapps();
#ifdef __OpenBSD__
	if (pledge("stdio rpath", NULL) == -1)
		die("pledge");
#endif
	setup();
	run();
	cleanup();

	return EXIT_SUCCESS;
}
