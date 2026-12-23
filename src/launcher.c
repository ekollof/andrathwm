/* AndrathWM - Application Launcher
 * See LICENSE file for copyright and license details.
 *
 * rofi-style launcher that reads .desktop files and falls back to PATH.
 * GTK backend: GtkWindow (undecorated, POPUP_MENU) + GtkSearchEntry +
 * GtkScrolledWindow + GtkListBox.
 *
 * Everything related to item discovery, icon loading, history, and launching
 * is identical to the original implementation.  Only the UI layer has
 * changed: XCB windows / drw_* calls are replaced with GTK widgets driven
 * by the GLib main loop that already runs in awm.c.
 */

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <gtk/gtk.h>
#include <gdk/gdkx.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#include "icon.h"
#include "launcher.h"
#include "log.h"
#include "ui_proto.h"
#include "util.h"

/* -------------------------------------------------------------------------
 * DPI scaling
 * ---------------------------------------------------------------------- */

/* Resolved screen DPI — updated by launcher_update_theme().
 * All pixel geometry constants are base-96 values multiplied by this. */
static double launcher_dpi = 96.0;

#define LAUNCHER_SCALE(px) ((int) ((px) * launcher_dpi / 96.0 + 0.5))

/* -------------------------------------------------------------------------
 * Desktop file scanning (unchanged from original)
 * ---------------------------------------------------------------------- */

static const char *desktop_paths[] = {
	"/usr/share/applications", "/usr/local/share/applications",
	NULL, /* replaced at runtime with ~/.local/share/applications */
	NULL, /* replaced at runtime with flatpak path */
};

static const char *skip_prefixes[] = {
	"gnome-",
	"kde-",
	"org.freedesktop.",
	"MIMEType",
	"Encoding",
};

/* -------------------------------------------------------------------------
 * Icon alias table (unchanged)
 * ---------------------------------------------------------------------- */

typedef struct IconAlias {
	char             *short_lower;
	char             *full_name;
	struct IconAlias *next;
} IconAlias;

#define ICON_ALIAS_BUCKETS 256
static IconAlias *icon_alias_table[ICON_ALIAS_BUCKETS];
static int        icon_alias_built = 0;

static unsigned int
icon_alias_hash(const char *s)
{
	unsigned int h = 5381;
	int          c;
	while ((c = *s++))
		h = ((h << 5) + h) + (unsigned char) tolower((unsigned char) c);
	return h % ICON_ALIAS_BUCKETS;
}

static void
icon_alias_build(void)
{
	GtkIconTheme *theme;
	GList        *all, *l;

	if (icon_alias_built)
		return;
	icon_alias_built = 1;

	theme = gtk_icon_theme_get_default();
	if (!theme)
		return;

	all = gtk_icon_theme_list_icons(theme, NULL);
	for (l = all; l; l = l->next) {
		const char *name = (const char *) l->data;
		const char *dot  = strrchr(name, '.');
		if (!dot)
			continue;
		const char *last = dot + 1;
		char        lower[128];
		size_t      i;
		for (i = 0; last[i] && i < sizeof(lower) - 1; i++)
			lower[i] = (char) tolower((unsigned char) last[i]);
		lower[i] = '\0';

		unsigned int bucket = icon_alias_hash(lower);
		IconAlias   *a      = malloc(sizeof(IconAlias));
		if (!a)
			continue;
		a->short_lower           = strdup(lower);
		a->full_name             = strdup(name);
		a->next                  = icon_alias_table[bucket];
		icon_alias_table[bucket] = a;
	}
	g_list_free_full(all, g_free);
}

static void
icon_alias_free(void)
{
	int        i;
	IconAlias *a, *next;

	for (i = 0; i < ICON_ALIAS_BUCKETS; i++) {
		for (a = icon_alias_table[i]; a; a = next) {
			next = a->next;
			free(a->short_lower);
			free(a->full_name);
			free(a);
		}
		icon_alias_table[i] = NULL;
	}
	icon_alias_built = 0;
}

static const char *
icon_alias_lookup(const char *short_name)
{
	char         lower[128];
	size_t       i;
	unsigned int bucket;
	IconAlias   *a;

	for (i = 0; short_name[i] && i < sizeof(lower) - 1; i++)
		lower[i] = (char) tolower((unsigned char) short_name[i]);
	lower[i] = '\0';

	bucket = icon_alias_hash(lower);
	for (a = icon_alias_table[bucket]; a; a = a->next) {
		if (strcmp(a->short_lower, lower) == 0)
			return a->full_name;
	}
	return NULL;
}

static cairo_surface_t *
launcher_load_icon(const char *icon_name, int size)
{
	cairo_surface_t *surface;
	const char      *resolved;

	if (!icon_name || !*icon_name)
		return NULL;

	surface = icon_load(icon_name, size);
	if (surface)
		return surface;

	icon_alias_build();
	resolved = icon_alias_lookup(icon_name);
	if (!resolved)
		return NULL;

	return icon_load(resolved, size);
}

/* -------------------------------------------------------------------------
 * Item matching / sorting (unchanged)
 * ---------------------------------------------------------------------- */

static int
launcher_item_matches(LauncherItem *item, const char *input)
{
	char name_lower[256];
	char input_lower[256];

	if (!input || !*input)
		return 1;

	strncpy(name_lower, item->name, sizeof(name_lower) - 1);
	name_lower[sizeof(name_lower) - 1] = '\0';
	strncpy(input_lower, input, sizeof(input_lower) - 1);
	input_lower[sizeof(input_lower) - 1] = '\0';

	char *p = name_lower;
	while (*p) {
		*p = (char) tolower((unsigned char) *p);
		p++;
	}
	p = input_lower;
	while (*p) {
		*p = (char) tolower((unsigned char) *p);
		p++;
	}

	return strstr(name_lower, input_lower) != NULL;
}

static int
launcher_item_cmp(const void *a, const void *b)
{
	const LauncherItem *ia = *(const LauncherItem *const *) a;
	const LauncherItem *ib = *(const LauncherItem *const *) b;
	int                 ca = ia->launch_count > 0 ? ia->launch_count : 0;
	int                 cb = ib->launch_count > 0 ? ib->launch_count : 0;

	if (ca > 0 && cb > 0)
		return (cb > ca) - (ca > cb);
	if (ca > 0)
		return -1;
	if (cb > 0)
		return 1;

	return strcasecmp(ia->name, ib->name);
}

/* -------------------------------------------------------------------------
 * Desktop file parsing helpers (unchanged)
 * ---------------------------------------------------------------------- */

static int
launcher_is_executable(const char *path)
{
	struct stat st;
	return stat(path, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0111);
}

static int
launcher_is_desktop_entry(const char *filename)
{
	size_t len = strlen(filename);
	return len > 8 && strcmp(filename + len - 8, ".desktop") == 0;
}

static void
exec_strip_field_codes(char *s)
{
	char *r = s, *w = s;

	while (*r) {
		if (*r == '%' && *(r + 1) != '\0') {
			char code = *(r + 1);
			if (code == '%') {
				*w++ = '%';
				r += 2;
			} else if (code == 'u' || code == 'U' || code == 'f' ||
			    code == 'F' || code == 'd' || code == 'D' || code == 'n' ||
			    code == 'N' || code == 'v' || code == 'm' || code == 'k' ||
			    code == 'c' || code == 'i') {
				r += 2;
				if (*r == ' ')
					r++;
			} else {
				*w++ = *r++;
			}
		} else {
			*w++ = *r++;
		}
	}
	while (w > s && *(w - 1) == ' ')
		w--;
	*w = '\0';
}

static char *
launcher_get_value(char *line, const char *key)
{
	size_t keylen = strlen(key);
	if (strncmp(line, key, keylen) == 0 && line[keylen] == '=') {
		char  *val  = line + keylen + 1;
		size_t vlen = strlen(val);
		while (vlen > 0 && (val[vlen - 1] == '\n' || val[vlen - 1] == '\r'))
			val[--vlen] = '\0';
		return val;
	}
	return NULL;
}

static int
launcher_should_skip_entry(const char *name)
{
	size_t i;
	for (i = 0; i < sizeof(skip_prefixes) / sizeof(skip_prefixes[0]); i++) {
		if (strncmp(name, skip_prefixes[i], strlen(skip_prefixes[i])) == 0)
			return 1;
	}
	return 0;
}

static LauncherItem *
launcher_parse_desktop_file(const char *path)
{
	const char *basename = strrchr(path, '/');
	basename             = basename ? basename + 1 : path;

	if (launcher_should_skip_entry(basename))
		return NULL;

	FILE         *fp;
	char         *line = NULL;
	size_t        len  = 0;
	ssize_t       nread;
	char         *name       = NULL;
	char         *exec_cmd   = NULL;
	char         *icon       = NULL;
	int           no_display = 0;
	int           terminal   = 0;
	LauncherItem *item       = NULL;

	fp = fopen(path, "r");
	if (!fp)
		return NULL;

	while ((nread = getline(&line, &len, fp)) != -1) {
		if (line[0] == '[') {
			if (name && exec_cmd && strcmp(line, "[Desktop Entry]\n") != 0)
				break;
			continue;
		}

		if (!name) {
			char *v = launcher_get_value(line, "Name");
			if (v)
				name = strdup(v);
		}
		if (!exec_cmd) {
			char *v = launcher_get_value(line, "Exec");
			if (v) {
				exec_cmd = strdup(v);
				if (exec_cmd)
					exec_strip_field_codes(exec_cmd);
			}
		}
		if (!icon) {
			char *v = launcher_get_value(line, "Icon");
			if (v)
				icon = strdup(v);
		}
		char *v = launcher_get_value(line, "NoDisplay");
		if (v && strcmp(v, "true") == 0)
			no_display = 1;
		v = launcher_get_value(line, "Hidden");
		if (v && strcmp(v, "true") == 0)
			no_display = 1;
		v = launcher_get_value(line, "Terminal");
		if (v && strcmp(v, "true") == 0)
			terminal = 1;
	}

	free(line);
	fclose(fp);

	if (!name || !exec_cmd || no_display) {
		free(name);
		free(exec_cmd);
		free(icon);
		return NULL;
	}

	item            = ecalloc(1, sizeof(LauncherItem));
	item->name      = name;
	item->exec      = exec_cmd;
	item->icon_name = icon;
	item->icon      = icon
	         ? launcher_load_icon(icon, LAUNCHER_SCALE(LAUNCHER_ICON_SIZE))
	         : NULL;
	if (icon && !item->icon)
		awm_debug("Launcher: failed to load icon '%s'", icon);
	item->is_desktop = 1;
	item->terminal   = terminal;

	return item;
}

static LauncherItem *
launcher_load_desktop_files(const char *base_path)
{
	DIR           *dir;
	struct dirent *entry;
	LauncherItem  *items = NULL;
	LauncherItem  *last  = NULL;
	char           path[512];

	dir = opendir(base_path);
	if (!dir)
		return items;

	while ((entry = readdir(dir)) != NULL) {
		if (!launcher_is_desktop_entry(entry->d_name))
			continue;

		snprintf(path, sizeof(path), "%s/%s", base_path, entry->d_name);
		LauncherItem *item = launcher_parse_desktop_file(path);
		if (!item)
			continue;

		if (!items)
			items = item;
		else
			last->next = item;
		last = item;
	}

	closedir(dir);
	return items;
}

static LauncherItem *
launcher_find_duplicates(LauncherItem *items, const char *name)
{
	LauncherItem *item;
	for (item = items; item; item = item->next) {
		if (strcmp(item->name, name) == 0)
			return item;
	}
	return NULL;
}

static LauncherItem *
launcher_scan_path(LauncherItem *existing)
{
	DIR           *dir;
	struct dirent *entry;
	LauncherItem  *items = NULL;
	LauncherItem  *last  = NULL;
	char          *path_env;
	char          *path_copy;
	char          *dir_path;
	char           full_path[1024];

	path_env = getenv("PATH");
	if (!path_env)
		return items;

	path_copy = strdup(path_env);
	if (!path_copy)
		return items;

	dir_path = strtok(path_copy, ":");
	while (dir_path) {
		dir = opendir(dir_path);
		if (dir) {
			while ((entry = readdir(dir)) != NULL) {
				if (entry->d_name[0] == '.')
					continue;

				snprintf(full_path, sizeof(full_path), "%s/%s", dir_path,
				    entry->d_name);

				if (!launcher_is_executable(full_path))
					continue;

				if (launcher_find_duplicates(existing, entry->d_name))
					continue;
				if (launcher_find_duplicates(items, entry->d_name))
					continue;

				LauncherItem *item = ecalloc(1, sizeof(LauncherItem));
				item->name         = strdup(entry->d_name);
				item->exec         = strdup(entry->d_name);
				item->is_desktop   = 0;

				if (!items)
					items = item;
				else
					last->next = item;
				last = item;
			}
			closedir(dir);
		}
		dir_path = strtok(NULL, ":");
	}

	free(path_copy);
	return items;
}

/* -------------------------------------------------------------------------
 * History (unchanged)
 * ---------------------------------------------------------------------- */

static void
launcher_history_path(char *out, size_t sz)
{
	const char *state = getenv("XDG_STATE_HOME");
	const char *home  = getenv("HOME");

	if (state && *state)
		snprintf(out, sz, "%s/awm/launcher_history", state);
	else if (home && *home)
		snprintf(out, sz, "%s/.local/state/awm/launcher_history", home);
	else
		snprintf(out, sz, "/tmp/awm_launcher_history");
}

static void
launcher_history_load(Launcher *launcher)
{
	FILE         *f;
	char          line[512];
	char         *tab;
	LauncherItem *item;

	f = fopen(launcher->history_path, "r");
	if (!f)
		return;

	while (fgets(line, sizeof(line), f)) {
		size_t len = strlen(line);
		while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
			line[--len] = '\0';

		tab = strchr(line, '\t');
		if (!tab)
			continue;
		*tab      = '\0';
		int count = atoi(tab + 1);
		if (count <= 0)
			continue;

		for (item = launcher->items; item; item = item->next) {
			if (strcmp(item->name, line) == 0) {
				item->launch_count = count;
				break;
			}
		}
	}
	fclose(f);
}

static void
launcher_history_save(Launcher *launcher)
{
	FILE         *f;
	LauncherItem *item;
	char          tmp[512];
	int           n;

	n = snprintf(tmp, sizeof(tmp), "%s", launcher->history_path);
	while (n > 0 && tmp[n - 1] != '/')
		n--;
	if (n > 0) {
		tmp[n] = '\0';
		for (int i = 1; i <= n; i++) {
			if (tmp[i] == '/' || tmp[i] == '\0') {
				char save = tmp[i];
				tmp[i]    = '\0';
				mkdir(tmp, 0700);
				tmp[i] = save;
			}
		}
	}

	f = fopen(launcher->history_path, "w");
	if (!f)
		return;

	for (item = launcher->items; item; item = item->next) {
		if (item->launch_count > 0)
			fprintf(f, "%s\t%d\n", item->name, item->launch_count);
	}
	fclose(f);
}

/* -------------------------------------------------------------------------
 * Append items helper (unchanged)
 * ---------------------------------------------------------------------- */

static void
launcher_append_items(Launcher *launcher, LauncherItem *new_items)
{
	LauncherItem *last;

	if (!new_items)
		return;

	launcher->item_count = 0;
	for (LauncherItem *i = launcher->items; i; i = i->next)
		launcher->item_count++;
	for (LauncherItem *i = new_items; i; i = i->next)
		launcher->item_count++;

	last = launcher->items;
	if (!last) {
		launcher->items = new_items;
	} else {
		while (last->next)
			last = last->next;
		last->next = new_items;
	}
}

/* -------------------------------------------------------------------------
 * GTK UI helpers
 * ---------------------------------------------------------------------- */

/* Retrieve the LauncherItem* stored on a GtkListBoxRow */
static LauncherItem *
row_get_item(GtkListBoxRow *row)
{
	return (LauncherItem *) g_object_get_data(G_OBJECT(row), "launcher-item");
}

static GtkListBoxRow *
launcher_first_visible_row(GtkListBox *lb)
{
	GtkListBoxRow *row;
	int            i = 0;

	while ((row = gtk_list_box_get_row_at_index(lb, i++))) {
		if (gtk_widget_get_child_visible(GTK_WIDGET(row)))
			return row;
	}
	return NULL;
}

/* Build all rows for the listbox from the full item list.
 * Sorting: build a temporary pointer array, qsort it with launcher_item_cmp,
 * then append rows in that order.  Filtering is done via
 * gtk_list_box_set_filter_func — GTK calls it on every row automatically. */
static void
launcher_populate_listbox(Launcher *launcher)
{
	/* Count items */
	int           count = 0;
	LauncherItem *it;

	for (it = launcher->items; it; it = it->next)
		count++;

	if (count == 0)
		return;

	/* Build sorted pointer array */
	LauncherItem **arr = ecalloc(count, sizeof(LauncherItem *));
	int            idx = 0;
	for (it = launcher->items; it; it = it->next)
		arr[idx++] = it;
	qsort(arr, count, sizeof(LauncherItem *), launcher_item_cmp);

	/* Add rows */
	for (int i = 0; i < count; i++) {
		LauncherItem *item = arr[i];

		GtkWidget *row_box =
		    gtk_box_new(GTK_ORIENTATION_HORIZONTAL, LAUNCHER_SCALE(4));

		/* Icon */
		if (item->icon) {
			int        icon_px = LAUNCHER_SCALE(LAUNCHER_ICON_SIZE);
			GdkPixbuf *pb      = gdk_pixbuf_get_from_surface(
                item->icon, 0, 0, icon_px, icon_px);
			if (pb) {
				GtkWidget *img = gtk_image_new_from_pixbuf(pb);
				g_object_unref(pb);
				gtk_box_pack_start(
				    GTK_BOX(row_box), img, FALSE, FALSE, LAUNCHER_SCALE(2));
			}
		}

		/* Label */
		GtkWidget *lbl = gtk_label_new(item->name);
		gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
		gtk_box_pack_start(GTK_BOX(row_box), lbl, TRUE, TRUE, 0);

		GtkWidget *row = gtk_list_box_row_new();
		gtk_container_add(GTK_CONTAINER(row), row_box);
		g_object_set_data(G_OBJECT(row), "launcher-item", item);

		gtk_list_box_insert(GTK_LIST_BOX(launcher->listbox), row, -1);
	}

	free(arr);
	gtk_widget_show_all(launcher->listbox);
}

/* GtkListBoxFilterFunc — called by GTK for every row on invalidation */
static gboolean
launcher_filter_func(GtkListBoxRow *row, gpointer user_data)
{
	Launcher     *launcher = (Launcher *) user_data;
	LauncherItem *item     = row_get_item(row);
	const char   *text     = gtk_entry_get_text(GTK_ENTRY(launcher->search));

	if (!item)
		return FALSE;
	return launcher_item_matches(item, text);
}

/* GtkListBoxSortFunc */
static gint
launcher_sort_func(GtkListBoxRow *a, GtkListBoxRow *b, gpointer user_data)
{
	(void) user_data;
	LauncherItem *ia = row_get_item(a);
	LauncherItem *ib = row_get_item(b);

	if (!ia || !ib)
		return 0;

	/* Wrap in pointer so we can reuse launcher_item_cmp */
	const LauncherItem *pa = ia;
	const LauncherItem *pb = ib;
	return launcher_item_cmp(&pa, &pb);
}

/* Launch the currently selected row — sends UI_MSG_LAUNCHER_EXEC to awm */
static void
launcher_launch_row(Launcher *launcher, LauncherItem *item)
{
	ssize_t n;

	if (!item || !item->exec)
		return;

	/* Build the command string.  For terminal apps prefix with the
	 * configured terminal emulator so awm can exec it unchanged. */
	char cmd[2048];
	if (item->terminal) {
		const char *term = launcher->terminal;
		if (!term || !*term)
			term = "st";
		snprintf(cmd, sizeof(cmd), "%s -e sh -c %s", term, item->exec);
	} else {
		snprintf(cmd, sizeof(cmd), "%s", item->exec);
	}

	/* Send command to awm */
	size_t       len = strlen(cmd) + 1; /* include NUL */
	uint8_t      buf[sizeof(UiMsgHeader) + 2048];
	UiMsgHeader *hdr = (UiMsgHeader *) buf;
	hdr->type        = (uint32_t) UI_MSG_LAUNCHER_EXEC;
	hdr->payload_len = (uint32_t) len;
	memcpy(buf + sizeof(UiMsgHeader), cmd, len);

	awm_debug("launcher: sending exec command: %s", cmd);
	do {
		n = send(launcher->ui_fd, buf, sizeof(UiMsgHeader) + len,
		    MSG_NOSIGNAL);
	} while (n < 0 && errno == EINTR);
	if (n < 0) {
		awm_error("launcher: send EXEC failed: %s", strerror(errno));
		return;
	}
	if ((size_t) n != sizeof(UiMsgHeader) + len) {
		awm_warn("launcher: partial send (%zd/%zu bytes)", n,
		    sizeof(UiMsgHeader) + len);
		return;
	}

	/* On successful EXEC send, update launcher state locally and hide without
	 * emitting LAUNCHER_DISMISSED.  EXEC already implies dismissal on the awm
	 * side, and avoiding a second packet prevents EXEC from being stranded if
	 * only one queued packet is drained in a loop iteration. */
	item->launch_count++;
	launcher_history_save(launcher);
	if (launcher->visible) {
		gtk_widget_hide(launcher->window);
		launcher->visible = 0;
	}
}

/* Signal: row activated (double-click or Enter on a row) */
static void
on_row_activated(GtkListBox *listbox, GtkListBoxRow *row, gpointer user_data)
{
	Launcher     *launcher = (Launcher *) user_data;
	LauncherItem *item     = row_get_item(row);
	(void) listbox;

	launcher_launch_row(launcher, item);
}

/* Idle callback: select the first visible row after the filter has been
 * applied by GTK.  gtk_list_box_invalidate_filter schedules a relayout;
 * row visibility is not updated synchronously, so we must defer the
 * selection until the next idle pass when GTK has re-run the filter. */
static gboolean
select_first_visible_idle(gpointer user_data)
{
	Launcher      *launcher = (Launcher *) user_data;
	GtkListBox    *lb       = GTK_LIST_BOX(launcher->listbox);
	GtkListBoxRow *row      = launcher_first_visible_row(lb);

	if (row)
		gtk_list_box_select_row(lb, row);
	return G_SOURCE_REMOVE; /* one-shot */
}

/* Signal: search text changed — re-filter and re-sort rows */
static void
on_search_changed(GtkSearchEntry *entry, gpointer user_data)
{
	Launcher *launcher = (Launcher *) user_data;
	(void) entry;

	gtk_list_box_invalidate_filter(GTK_LIST_BOX(launcher->listbox));
	gtk_list_box_invalidate_sort(GTK_LIST_BOX(launcher->listbox));

	/* Defer selection until GTK has re-run the filter function and updated
	 * row visibility.  Checking gtk_widget_get_visible immediately after
	 * invalidate_filter reads stale state (filter runs asynchronously). */
	g_idle_add(select_first_visible_idle, launcher);
}

/* Signal: realize — notify awm of our X window ID.  The window is managed
 * by awm via its normal MapRequest/manage() path; awm's applyrules() will
 * match the "awm-launcher" WM_CLASS and apply isfloating+iscentered, then
 * setfocus() gives us keyboard focus without any cross-process ordering
 * race. */
static void
on_window_realize(GtkWidget *widget, gpointer user_data)
{
	Launcher  *launcher = (Launcher *) user_data;
	GdkWindow *gdk_win  = gtk_widget_get_window(widget);
	if (!gdk_win)
		return;

	/* Set override-redirect so awm never manages this window.
	 * Must be done after realize (GdkWindow exists) but before the first
	 * map.  This prevents awm's manage() from placing the window according
	 * to tiling rules and overwriting the position we pre-set. */
	gdk_window_set_override_redirect(gdk_win, TRUE);

	if (launcher) {
		/* Tell awm our X window ID so it can focus us directly. */
		struct {
			UiMsgHeader            hdr;
			UiLauncherReadyPayload pay;
		} msg;
		msg.hdr.type        = (uint32_t) UI_MSG_LAUNCHER_READY;
		msg.hdr.payload_len = sizeof(msg.pay);
		msg.pay.xwin        = (uint32_t) gdk_x11_window_get_xid(gdk_win);
		awm_debug("launcher: realize xwin=0x%x, sending LAUNCHER_READY",
		    msg.pay.xwin);
		send(launcher->ui_fd, &msg, sizeof(msg), MSG_NOSIGNAL);
	}
}

/* Signal: delete-event — hide instead of destroying the window */
static gboolean
on_delete_event(GtkWidget *widget, GdkEvent *event, gpointer user_data)
{
	Launcher *launcher = (Launcher *) user_data;
	(void) widget;
	(void) event;

	launcher_hide(launcher);
	return TRUE; /* prevent GTK from destroying the window */
}

/* Signal: search entry activate (Enter pressed while typing in search box).
 * GtkSearchEntry can consume Return before it reaches the toplevel key-press
 * handler, so launch explicitly here. */
static void
on_search_activate(GtkEntry *entry, gpointer user_data)
{
	Launcher      *launcher = (Launcher *) user_data;
	GtkListBox    *lb       = GTK_LIST_BOX(launcher->listbox);
	GtkListBoxRow *sel;
	(void) entry;

	sel = gtk_list_box_get_selected_row(lb);
	if (!sel)
		sel = launcher_first_visible_row(lb);
	if (sel)
		launcher_launch_row(launcher, row_get_item(sel));
	else
		awm_warn("launcher: activate with no visible selection");
}

/* Signal: key press on search entry.
 * Handle Return directly here so execution does not depend on toplevel
 * key event propagation. */
static gboolean
on_search_key_press(GtkWidget *widget, GdkEventKey *event, gpointer user_data)
{
	Launcher      *launcher = (Launcher *) user_data;
	GtkListBox    *lb       = GTK_LIST_BOX(launcher->listbox);
	GtkListBoxRow *sel;
	(void) widget;

	if (event->keyval != GDK_KEY_Return && event->keyval != GDK_KEY_KP_Enter)
		return FALSE;

	sel = gtk_list_box_get_selected_row(lb);
	if (!sel)
		sel = launcher_first_visible_row(lb);
	if (sel)
		launcher_launch_row(launcher, row_get_item(sel));
	else
		awm_warn("launcher: Return with no visible selection");

	return TRUE;
}

/* Signal: key press on the window */
static gboolean
on_key_press(GtkWidget *widget, GdkEventKey *event, gpointer user_data)
{
	Launcher      *launcher = (Launcher *) user_data;
	GtkListBox    *lb       = GTK_LIST_BOX(launcher->listbox);
	GtkListBoxRow *sel;
	int            new_idx;
	(void) widget;

	switch (event->keyval) {
	case GDK_KEY_Escape:
		launcher_hide(launcher);
		return TRUE;

	case GDK_KEY_Return:
	case GDK_KEY_KP_Enter: {
		sel = gtk_list_box_get_selected_row(lb);
		if (!sel)
			sel = launcher_first_visible_row(lb);
		if (sel)
			launcher_launch_row(launcher, row_get_item(sel));
		else
			awm_warn("launcher: Enter pressed with no visible selection");
		return TRUE;
	}

	case GDK_KEY_Up: {
		sel = gtk_list_box_get_selected_row(lb);
		if (!sel) {
			/* select last visible */
			int            i = 0;
			GtkListBoxRow *r, *last_vis = NULL;
			while ((r = gtk_list_box_get_row_at_index(lb, i++))) {
				if (gtk_widget_get_visible(GTK_WIDGET(r)))
					last_vis = r;
			}
			if (last_vis)
				gtk_list_box_select_row(lb, last_vis);
		} else {
			new_idx = gtk_list_box_row_get_index(sel) - 1;
			while (new_idx >= 0) {
				GtkListBoxRow *r = gtk_list_box_get_row_at_index(lb, new_idx);
				if (r && gtk_widget_get_visible(GTK_WIDGET(r))) {
					gtk_list_box_select_row(lb, r);
					GtkWidget *sw = gtk_widget_get_parent(
					    gtk_widget_get_parent(launcher->listbox));
					/* scroll into view */
					GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(
					    GTK_SCROLLED_WINDOW(sw));
					GtkAllocation alloc;
					gtk_widget_get_allocation(GTK_WIDGET(r), &alloc);
					gtk_adjustment_clamp_page(
					    adj, alloc.y, alloc.y + alloc.height);
					break;
				}
				new_idx--;
			}
		}
		return TRUE;
	}

	case GDK_KEY_Down: {
		sel = gtk_list_box_get_selected_row(lb);
		if (!sel) {
			/* select first visible */
			int            i = 0;
			GtkListBoxRow *r;
			while ((r = gtk_list_box_get_row_at_index(lb, i++))) {
				if (gtk_widget_get_visible(GTK_WIDGET(r))) {
					gtk_list_box_select_row(lb, r);
					break;
				}
			}
		} else {
			new_idx = gtk_list_box_row_get_index(sel) + 1;
			while (TRUE) {
				GtkListBoxRow *r = gtk_list_box_get_row_at_index(lb, new_idx);
				if (!r)
					break;
				if (gtk_widget_get_visible(GTK_WIDGET(r))) {
					gtk_list_box_select_row(lb, r);
					GtkWidget *sw = gtk_widget_get_parent(
					    gtk_widget_get_parent(launcher->listbox));
					GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(
					    GTK_SCROLLED_WINDOW(sw));
					GtkAllocation alloc;
					gtk_widget_get_allocation(GTK_WIDGET(r), &alloc);
					gtk_adjustment_clamp_page(
					    adj, alloc.y, alloc.y + alloc.height);
					break;
				}
				new_idx++;
			}
		}
		return TRUE;
	}

	default:
		break;
	}

	return FALSE;
}

/* -------------------------------------------------------------------------
 * Public API
 * ---------------------------------------------------------------------- */

Launcher *
launcher_create(int ui_fd, const char *term)
{
	Launcher *launcher;
	char     *home;
	char      path[512];
	int       i;

	launcher           = ecalloc(1, sizeof(Launcher));
	launcher->ui_fd    = ui_fd;
	launcher->terminal = (term && *term) ? term : "st";

	/* Resolve history path */
	launcher_history_path(
	    launcher->history_path, sizeof(launcher->history_path));

	/* Scan desktop files */
	home = getenv("HOME");
	if (!home)
		home = "/root";

	for (i = 0; i < (int) (sizeof(desktop_paths) / sizeof(desktop_paths[0]));
	     i++) {
		if (desktop_paths[i] == NULL) {
			if (i == 2)
				snprintf(
				    path, sizeof(path), "%s/.local/share/applications", home);
			else if (i == 3)
				snprintf(path, sizeof(path),
				    "%s/.local/share/flatpak/exports/share/applications",
				    home);
			else
				continue;
		} else {
			snprintf(path, sizeof(path), "%s", desktop_paths[i]);
		}

		LauncherItem *items = launcher_load_desktop_files(path);
		launcher_append_items(launcher, items);
	}

	LauncherItem *path_items = launcher_scan_path(launcher->items);
	launcher_append_items(launcher, path_items);

	launcher_history_load(launcher);

	/* ----- Build GTK widget tree ----- */
	launcher->window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
	gtk_window_set_decorated(GTK_WINDOW(launcher->window), FALSE);
	gtk_window_set_skip_taskbar_hint(GTK_WINDOW(launcher->window), TRUE);
	gtk_window_set_skip_pager_hint(GTK_WINDOW(launcher->window), TRUE);
	/* UTILITY avoids the "popup without a parent" GDK warning that
	 * POPUP_MENU triggers, while still suppressing the taskbar entry.
	 * override-redirect is set in on_window_realize() after the GdkWindow
	 * is created, preventing awm from managing the window. */
	gtk_window_set_type_hint(
	    GTK_WINDOW(launcher->window), GDK_WINDOW_TYPE_HINT_UTILITY);
	gtk_window_set_default_size(GTK_WINDOW(launcher->window),
	    LAUNCHER_SCALE(420), LAUNCHER_SCALE(400));
	gtk_window_set_resizable(GTK_WINDOW(launcher->window), FALSE);

	GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_container_add(GTK_CONTAINER(launcher->window), vbox);

	launcher->search = gtk_search_entry_new();
	gtk_box_pack_start(
	    GTK_BOX(vbox), launcher->search, FALSE, FALSE, LAUNCHER_SCALE(4));

	GtkWidget *sw = gtk_scrolled_window_new(NULL, NULL);
	gtk_scrolled_window_set_policy(
	    GTK_SCROLLED_WINDOW(sw), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_widget_set_size_request(sw, -1, LAUNCHER_SCALE(360));
	gtk_box_pack_start(GTK_BOX(vbox), sw, TRUE, TRUE, 0);

	launcher->listbox = gtk_list_box_new();
	gtk_list_box_set_selection_mode(
	    GTK_LIST_BOX(launcher->listbox), GTK_SELECTION_SINGLE);
	gtk_list_box_set_filter_func(
	    GTK_LIST_BOX(launcher->listbox), launcher_filter_func, launcher, NULL);
	gtk_list_box_set_sort_func(
	    GTK_LIST_BOX(launcher->listbox), launcher_sort_func, NULL, NULL);
	gtk_container_add(GTK_CONTAINER(sw), launcher->listbox);

	/* Populate rows once at startup */
	launcher_populate_listbox(launcher);

	/* Signals */
	g_signal_connect(launcher->search, "search-changed",
	    G_CALLBACK(on_search_changed), launcher);
	g_signal_connect(
	    launcher->search, "activate", G_CALLBACK(on_search_activate), launcher);
	g_signal_connect(launcher->search, "key-press-event",
	    G_CALLBACK(on_search_key_press), launcher);
	g_signal_connect(launcher->listbox, "row-activated",
	    G_CALLBACK(on_row_activated), launcher);
	g_signal_connect(
	    launcher->window, "realize", G_CALLBACK(on_window_realize), launcher);
	g_signal_connect(launcher->window, "key-press-event",
	    G_CALLBACK(on_key_press), launcher);
	g_signal_connect(launcher->window, "delete-event",
	    G_CALLBACK(on_delete_event), launcher);

	/* Set WM_CLASS so awm's applyrules() can match this window and apply
	 * isfloating + iscentered.  awm will manage the launcher as a normal
	 * floating window, giving it focus via setfocus() on every MapRequest. */
	gtk_window_set_wmclass(
	    GTK_WINDOW(launcher->window), "awm-launcher", "awm-launcher");

	/* Realize early so the window is ready before the first show. */
	gtk_widget_realize(launcher->window);
	/* Keep window hidden until launcher_show() is called. */
	gtk_widget_hide(launcher->window);

	return launcher;
}

void
launcher_free(Launcher *launcher)
{
	LauncherItem *item, *next;

	if (!launcher)
		return;

	if (launcher->visible)
		launcher_hide(launcher);

	if (launcher->window) {
		gtk_widget_destroy(launcher->window);
		launcher->window  = NULL;
		launcher->search  = NULL;
		launcher->listbox = NULL;
	}

	for (item = launcher->items; item; item = next) {
		next = item->next;
		free(item->name);
		free(item->exec);
		free(item->icon_name);
		if (item->icon)
			cairo_surface_destroy(item->icon);
		free(item);
	}

	free(launcher);
	icon_alias_free();
}

void
launcher_show(Launcher *launcher, int wx, int wy, int ww, int wh)
{
	(void) wx;
	(void) wy;
	(void) ww;
	(void) wh;

	if (!launcher)
		return;

	/* Clear search text — triggers on_search_changed which re-filters */
	gtk_entry_set_text(GTK_ENTRY(launcher->search), "");

	/* Select first visible row */
	GtkListBoxRow *first =
	    gtk_list_box_get_row_at_index(GTK_LIST_BOX(launcher->listbox), 0);
	int fi = 0;
	while (first && !gtk_widget_get_visible(GTK_WIDGET(first)))
		first = gtk_list_box_get_row_at_index(
		    GTK_LIST_BOX(launcher->listbox), ++fi);
	if (first)
		gtk_list_box_select_row(GTK_LIST_BOX(launcher->listbox), first);

	/* Map the window.  awm has already pre-positioned launcher_xwin via
	 * xcb_configure_window + a synchronous round-trip before sending
	 * UI_MSG_LAUNCHER_SHOW, so the compositor will see the correct geometry
	 * in comp_add_by_xid when it handles the MapNotify.  No position work
	 * is needed here. */
	gtk_widget_show_all(launcher->window);
	gdk_display_sync(
	    gdk_window_get_display(gtk_widget_get_window(launcher->window)));

	/* Give keyboard focus to the search entry (GTK-internal widget focus). */
	gtk_widget_grab_focus(launcher->search);

	launcher->visible = 1;

	/* Notify awm: window is now mapped; awm will set X input focus. */
	{
		UiMsgHeader hdr;
		hdr.type        = (uint32_t) UI_MSG_LAUNCHER_SHOWN;
		hdr.payload_len = sizeof(UiLauncherShownPayload);
		/* x/y fields are no longer used by awm (pre-positioned before map)
		 * but the payload struct is kept for protocol compatibility. */
		{
			struct {
				UiMsgHeader            h;
				UiLauncherShownPayload p;
			} msg;
			msg.h   = hdr;
			msg.p.x = 0;
			msg.p.y = 0;
			send(launcher->ui_fd, &msg, sizeof(msg), MSG_NOSIGNAL);
		}
	}
}

void
launcher_hide(Launcher *launcher)
{
	if (!launcher || !launcher->visible)
		return;

	gtk_widget_hide(launcher->window);
	launcher->visible = 0;

	/* Notify awm so it can clear the launcher-visible flag and resume
	 * normal focus-follows-mouse behaviour. */
	{
		UiMsgHeader hdr;
		hdr.type        = (uint32_t) UI_MSG_LAUNCHER_DISMISSED;
		hdr.payload_len = 0;
		send(launcher->ui_fd, &hdr, sizeof(hdr), MSG_NOSIGNAL);
	}
}

void
launcher_update_theme(Launcher *launcher, const UiThemePayload *t)
{
	GdkScreen    *gscreen;
	LauncherItem *item;
	int           icon_px;
	GtkWidget    *sw;

	if (!launcher || !t)
		return;

	if (t->dpi <= 0.0)
		return;

	launcher_dpi = t->dpi;

	/* Tell GDK the real screen DPI so that all GTK Pango-backed widgets
	 * (GtkLabel, GtkSearchEntry) render text at the correct physical size.
	 * gdk_screen_set_resolution() fires "resolution" notify on the GdkScreen
	 * which causes every widget to invalidate its Pango metrics and
	 * re-measure text at the new DPI on the next draw pass. */
	gscreen = gtk_widget_get_screen(launcher->window);
	if (gscreen)
		gdk_screen_set_resolution(gscreen, t->dpi);

	icon_px = LAUNCHER_SCALE(LAUNCHER_ICON_SIZE);

	/* Resize the window and scrolled-window to match new DPI */
	gtk_window_resize(GTK_WINDOW(launcher->window), LAUNCHER_SCALE(420),
	    LAUNCHER_SCALE(400));
	gtk_window_set_default_size(GTK_WINDOW(launcher->window),
	    LAUNCHER_SCALE(420), LAUNCHER_SCALE(400));

	/* scrolled-window is vbox child 1 — walk the children list */
	sw = NULL;
	{
		GList *children = gtk_container_get_children(
		    GTK_CONTAINER(gtk_bin_get_child(GTK_BIN(launcher->window))));
		GList *l;
		int    idx = 0;
		for (l = children; l; l = l->next, idx++) {
			if (idx == 1) {
				sw = GTK_WIDGET(l->data);
				break;
			}
		}
		g_list_free(children);
	}
	if (sw)
		gtk_widget_set_size_request(sw, -1, LAUNCHER_SCALE(360));

	/* Reload icons for every item at the new size */
	for (item = launcher->items; item; item = item->next) {
		if (item->icon) {
			cairo_surface_destroy(item->icon);
			item->icon = NULL;
		}
		if (item->icon_name && *item->icon_name)
			item->icon = launcher_load_icon(item->icon_name, icon_px);
	}

	/* Rebuild listbox rows with new icon size */
	gtk_container_foreach(GTK_CONTAINER(launcher->listbox),
	    (GtkCallback) gtk_widget_destroy, NULL);
	launcher_populate_listbox(launcher);
}

/* end of launcher.c */
