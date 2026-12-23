/* See LICENSE file for copyright and license details.
 *
 * StatusNotifier implementation for awm
 * Provides D-Bus based system tray support via StatusNotifier/AppIndicator
 * protocol
 */

#ifdef STATUSNOTIFIER

#include <cairo/cairo-xcb.h>
#include <errno.h>
#include <sys/socket.h>
#include <xcb/xcb.h>
#include <xcb/render.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <gtk/gtk.h>
#include <gdk/gdkx.h>

#include "dbus.h"
#include "icon.h"
#include "log.h"
#include "menu.h"
#include "sni.h"
#include "ui_proto.h"

/* globals from awm.c needed here */
#include "awm.h"
static inline uint8_t
xcb_screen_root_depth_sni(xcb_connection_t *conn, xcb_window_t root)
{
	xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(conn));

	while (it.rem) {
		if (it.data->root == root)
			return it.data->root_depth;
		xcb_screen_next(&it);
	}

	/* Fallback: first screen depth if root lookup failed. */
	it = xcb_setup_roots_iterator(xcb_get_setup(conn));
	if (it.data)
		return it.data->root_depth;

	return 0;
}

/* Forward declaration for awm integration */
#ifdef BACKEND_X11
extern void addsniiconsystray(xcb_window_t w, int width, int height);
extern void removesniiconsystray(xcb_window_t w);
#endif /* BACKEND_X11 */
/* Schedule a D-Bus reconnect from the awm main loop (defined in awm.c). */
extern void sni_schedule_reconnect(void);

/* D-Bus interface names */
#define WATCHER_BUS_NAME "org.kde.StatusNotifierWatcher"
#define WATCHER_OBJECT_PATH "/StatusNotifierWatcher"
#define WATCHER_INTERFACE "org.kde.StatusNotifierWatcher"
#define ITEM_INTERFACE "org.kde.StatusNotifierItem"
#define PROPERTIES_INTERFACE "org.freedesktop.DBus.Properties"
#define DBUSMENU_INTERFACE "com.canonical.dbusmenu"

/* Maximum SNI items to prevent memory exhaustion from malicious apps */
#define SNI_MAX_ITEMS 64

/* Context struct for async GetAll calls — guards against use-after-free when
 * an SNIItem is removed while a GetAll reply is still in flight. */
typedef struct {
	SNIItem *item;
	uint32_t generation;
} SNIGetAllCtx;

/* Global state */
SNIWatcher            *sni_watcher    = NULL;
static DBusDispatcher *sni_dispatcher = NULL;

/* Monotonic generation source: every new item gets a fresh generation so a
 * stale async context can never match a recycled allocation (calloc would
 * otherwise restart every item at generation 0). */
static uint32_t sni_next_generation = 0;

/* awm globals - set during sni_init() */
static xcb_connection_t *sni_xc = NULL; /* WM connection: window management */
static xcb_connection_t *sni_cairo_xcb =
    NULL; /* dedicated XCB conn for cairo */
static xcb_visualtype_t *sni_xcb_visual =
    NULL; /* default visual for cairo surfaces */
static xcb_window_t sni_root     = 0;
static AwmSurface  *sni_drw      = NULL;
static Clr        **sni_scheme   = NULL;
static unsigned int sni_iconsize = 22; /* Set during sni_init() */

/* Permanent 1×1 OR input-only GdkWindow used as the grab_win for
 * gtk_menu_popup_at_pointer().  Created in sni_init(), stays mapped. */
static GdkWindow *sni_grab_win = NULL;

/* Persistent Menu instance for SNI context menus — created in sni_init() */
static Menu *sni_menu = NULL;

/* SNI item that triggered the most recent menu show.
 * Set in sni_get_layout_notify, read in sni_menu_item_activate(). */
static SNIItem *sni_current_menu_item = NULL;

/* Set to 1 from the moment we start a GetLayout D-Bus call until the menu is
 * dismissed (UI_MSG_DISMISSED from awm-ui).  Used to drop duplicate
 * right-click events that arrive while a menu is pending or already visible —
 * firing a second gtk_menu_popup while the first is still active corrupts
 * GTK's internal seat-grab stack and causes all subsequent gdk_seat_grab calls
 * (e.g. in launcher_show) to return GDK_GRAB_STATUS_INVALID_TIME. */
static int sni_menu_pending = 0;

/* Forward declarations for internal functions */
static void sni_menu_item_activated(int item_id, SNIItem *item);

/* MenuCallback adaptor: bridges menu.c's (int, void*) signature to
 * sni_menu_item_activated(int, SNIItem*). */
static void
sni_menu_item_activated_cb(int item_id, void *data)
{
	SNIItem *item = (SNIItem *) data;
	SNIItem *p;

	/* The item may have been removed (and freed) while the menu was open;
	 * only activate if it is still on the live list. */
	if (item && sni_watcher) {
		for (p = sni_watcher->items; p; p = p->next)
			if (p == item)
				break;
		if (p == item)
			sni_menu_item_activated(item_id, item);
	}
	sni_current_menu_item = NULL;
	sni_menu_pending      = 0;
}

/* MenuDismissCallback: called whenever the GTK menu is deactivated,
 * whether or not an item was activated.  Clears the pending flag so the
 * next right-click is accepted. */
static void
sni_menu_dismiss_cb(void *data)
{
	(void) data;
	sni_current_menu_item = NULL;
	sni_menu_pending      = 0;
}

static void sni_register_host(void);
static void sni_queue_icon_load(SNIItem *item);

/* Forward declarations for DBus handlers */
static DBusHandlerResult sni_handle_register_item(
    DBusConnection *conn, DBusMessage *msg, void *data);
static DBusHandlerResult sni_handle_register_host(
    DBusConnection *conn, DBusMessage *msg, void *data);
static DBusHandlerResult sni_handle_properties_get(
    DBusConnection *conn, DBusMessage *msg, void *data);
static DBusHandlerResult sni_handle_properties_changed(
    DBusConnection *conn, DBusMessage *msg, void *data);
static DBusHandlerResult sni_handle_item_signal(
    DBusConnection *conn, DBusMessage *msg, void *data);
static DBusHandlerResult sni_handle_name_owner_changed(
    DBusConnection *conn, DBusMessage *msg, void *data);

static void sni_fetch_item_properties(SNIItem *item);

/* ============================================================================
 * Initialization and Cleanup
 * ============================================================================
 */

int
sni_init(xcb_connection_t *xc_in, xcb_connection_t *cairo_xcb,
    xcb_visualtype_t *xcb_visual, xcb_window_t rootwin, AwmSurface *drw,
    Clr **scheme, unsigned int icon_size)
{
	DBusError err;

	if (!xc_in)
		return 0;

	sni_xc         = xc_in;
	sni_cairo_xcb  = cairo_xcb;
	sni_xcb_visual = xcb_visual;
	sni_root       = rootwin;
	sni_drw        = drw;
	sni_scheme     = scheme;
	sni_iconsize   = icon_size;

	/* Disable glycin loaders - they use subprocesses which can deadlock
	 * with async operations and window manager event loops */
	setenv("GDK_PIXBUF_DISABLE_GLYCIN", "1", 1);

	sni_watcher = calloc(1, sizeof(SNIWatcher));
	if (!sni_watcher)
		return 0;

	/* Create message dispatcher */
	sni_dispatcher = dbus_dispatcher_new();
	if (!sni_dispatcher) {
		free(sni_watcher);
		sni_watcher = NULL;
		return 0;
	}

	/* Register method handlers */
	dbus_dispatcher_register_method(sni_dispatcher, WATCHER_INTERFACE,
	    "RegisterStatusNotifierItem", sni_handle_register_item, NULL);
	dbus_dispatcher_register_method(sni_dispatcher, WATCHER_INTERFACE,
	    "RegisterStatusNotifierHost", sni_handle_register_host, NULL);
	dbus_dispatcher_register_method(sni_dispatcher, PROPERTIES_INTERFACE,
	    "Get", sni_handle_properties_get, NULL);

	/* Register signal handlers */
	dbus_dispatcher_register_signal(sni_dispatcher,
	    "org.freedesktop.DBus.Properties", "PropertiesChanged",
	    sni_handle_properties_changed, NULL);
	dbus_dispatcher_register_signal(sni_dispatcher, ITEM_INTERFACE, "NewIcon",
	    sni_handle_item_signal, NULL);
	dbus_dispatcher_register_signal(sni_dispatcher, ITEM_INTERFACE,
	    "NewAttentionIcon", sni_handle_item_signal, NULL);
	dbus_dispatcher_register_signal(sni_dispatcher, ITEM_INTERFACE,
	    "NewStatus", sni_handle_item_signal, NULL);
	dbus_dispatcher_register_signal(sni_dispatcher, ITEM_INTERFACE,
	    "NewToolTip", sni_handle_item_signal, NULL);
	dbus_dispatcher_register_signal(sni_dispatcher, "org.freedesktop.DBus",
	    "NameOwnerChanged", sni_handle_name_owner_changed, NULL);

	/* Connect to session bus and register as StatusNotifierWatcher */
	sni_watcher->conn = dbus_helper_session_connect_dispatcher(
	    WATCHER_BUS_NAME, sni_dispatcher, &sni_watcher->unique_name);
	if (!sni_watcher->conn) {
		dbus_dispatcher_free(sni_dispatcher);
		sni_dispatcher = NULL;
		free(sni_watcher);
		sni_watcher = NULL;
		return 0;
	}

	/* Subscribe to NameOwnerChanged signals to detect when apps exit */
	dbus_error_init(&err);
	dbus_bus_add_match(sni_watcher->conn,
	    "type='signal',sender='org.freedesktop.DBus',"
	    "interface='org.freedesktop.DBus',member='NameOwnerChanged'",
	    &err);
	if (dbus_error_is_set(&err)) {
		awm_error("Failed to subscribe to NameOwnerChanged: %s", err.message);
		dbus_error_free(&err);
	}

	/* Register host */
	sni_register_host();

	awm_debug("SNI: StatusNotifier support initialized (service: %s)",
	    sni_watcher->unique_name);

	/* Create a permanent 1×1 OR input-only GdkWindow for grab_win.
	 * Must be done after gtk_init() (called in awm.c:main() before setup()).
	 */
	{
		GdkDisplay   *dpy      = gdk_display_get_default();
		GdkScreen    *gscr     = gdk_display_get_default_screen(dpy);
		GdkWindow    *root_win = gdk_screen_get_root_window(gscr);
		GdkWindowAttr attr;
		attr.window_type       = GDK_WINDOW_CHILD;
		attr.wclass            = GDK_INPUT_ONLY;
		attr.x                 = 0;
		attr.y                 = 0;
		attr.width             = 1;
		attr.height            = 1;
		attr.override_redirect = TRUE;
		attr.event_mask        = 0;
		sni_grab_win           = gdk_window_new(
            root_win, &attr, GDK_WA_X | GDK_WA_Y | GDK_WA_NOREDIR);
		gdk_window_show(sni_grab_win);
		gdk_display_flush(dpy);
		awm_debug("SNI: grab_win created and mapped");
	}

	/* Create persistent Menu instance. */
	sni_menu = menu_create();
	if (sni_menu) {
		sni_menu->timing_win       = sni_grab_win;
		sni_menu->grab_win         = sni_grab_win;
		sni_menu->dismiss_callback = sni_menu_dismiss_cb;
		sni_menu->dismiss_data     = NULL;
	}

	return 1;
}

void
sni_cleanup(void)
{
	SNIItem *item, *next;

	if (!sni_watcher)
		return;

	/* Clean up all items */
	for (item = sni_watcher->items; item; item = next) {
		next = item->next;
		sni_remove_item(item);
	}

	/* Clean up icon module */
	icon_cleanup();

	/* Free persistent menu */
	if (sni_menu) {
		sni_menu->timing_win = NULL; /* owned by grab_win, freed below */
		sni_menu->grab_win   = NULL;
		menu_free(sni_menu);
		sni_menu = NULL;
	}

	/* Destroy the grab window */
	if (sni_grab_win) {
		gdk_window_destroy(sni_grab_win);
		sni_grab_win = NULL;
	}

	/* Release D-Bus name and close the private connection.
	 * dbus_connection_close() flushes pending outgoing messages and signals
	 * the daemon that the connection is gone (name released).  The subsequent
	 * unref drops our last reference and frees the connection object. */
	if (sni_watcher->conn) {
		dbus_bus_release_name(sni_watcher->conn, WATCHER_BUS_NAME, NULL);
		dbus_connection_close(sni_watcher->conn);
		dbus_connection_unref(sni_watcher->conn);
	}

	/* Free dispatcher */
	if (sni_dispatcher) {
		dbus_dispatcher_free(sni_dispatcher);
		sni_dispatcher = NULL;
	}

	free(sni_watcher->unique_name);
	free(sni_watcher);
	sni_watcher = NULL;
}

/* ============================================================================
 * D-Bus Event Handling
 * ============================================================================
 */

/* Re-connect to D-Bus after a HUP/ERR disconnect.
 * Preserves the awm globals (display, root, drw, scheme, icon size) that were
 * set by the original sni_init() call and are never changed at runtime. */
int
sni_reconnect(void)
{
	xcb_connection_t *xc_saved   = sni_xc;
	xcb_connection_t *cairo_xcb  = sni_cairo_xcb;
	xcb_visualtype_t *xcb_visual = sni_xcb_visual;
	xcb_window_t      root       = sni_root;
	AwmSurface       *drw        = sni_drw;
	Clr             **scheme     = sni_scheme;
	unsigned int      sz         = sni_iconsize;

	if (!xc_saved)
		return 0; /* never successfully initialised — cannot reconnect */

	sni_cleanup();
	return sni_init(xc_saved, cairo_xcb, xcb_visual, root, drw, scheme, sz);
}

int
sni_get_fd(void)
{
	int fd;

	if (!sni_watcher || !sni_watcher->conn)
		return -1;

	if (!dbus_connection_get_unix_fd(sni_watcher->conn, &fd))
		return -1;

	return fd;
}

void
sni_handle_dbus(void)
{
	SNIItem *item;

	if (!sni_watcher || !sni_watcher->conn)
		return;

	/* Read data from socket into D-Bus internal buffers */
	dbus_connection_read_write(sni_watcher->conn, 0);

	/* Process pending D-Bus messages */
	while (dbus_connection_dispatch(sni_watcher->conn) ==
	    DBUS_DISPATCH_DATA_REMAINS)
		;

	/* After handling messages, fetch properties for items that need them.
	 * Guard with properties_fetching to prevent multiple in-flight GetAll
	 * requests for the same item (this function is called on every D-Bus
	 * readable event, which can fire many times before the reply arrives). */
	for (item = sni_watcher->items; item; item = item->next) {
		if (!item->properties_fetched && !item->properties_fetching) {
			sni_fetch_item_properties(item);
			/* Properties will be fetched async, render happens in callback */
		}
	}
}

static void
sni_register_host(void)
{
	DBusMessage    *msg;
	DBusMessageIter args;
	const char     *service;

	if (!sni_watcher || !sni_watcher->conn)
		return;

	service = sni_watcher->unique_name;

	msg = dbus_message_new_method_call(WATCHER_BUS_NAME, WATCHER_OBJECT_PATH,
	    WATCHER_INTERFACE, "RegisterStatusNotifierHost");
	if (!msg)
		return;

	dbus_message_iter_init_append(msg, &args);
	dbus_message_iter_append_basic(&args, DBUS_TYPE_STRING, &service);

	dbus_connection_send(sni_watcher->conn, msg, NULL);
	dbus_connection_flush(sni_watcher->conn);
	dbus_message_unref(msg);

	sni_watcher->host_registered = 1;
}

/* ============================================================================
 * D-Bus Message Handlers (used by dispatcher)
 * ============================================================================
 */

/* Emit a watcher signal with a single string (service) argument. */
static void
sni_emit_watcher_signal(const char *name, const char *service)
{
	DBusMessage *signal;

	if (!sni_watcher || !sni_watcher->conn || !name || !service)
		return;

	signal = dbus_helper_create_signal(
	    WATCHER_OBJECT_PATH, WATCHER_INTERFACE, name);
	if (!signal)
		return;

	{
		DBusMessageIter args;
		dbus_message_iter_init_append(signal, &args);
		dbus_message_iter_append_basic(
		    &args, DBUS_TYPE_STRING, &service);
	}
	dbus_connection_send(sni_watcher->conn, signal, NULL);
	dbus_connection_flush(sni_watcher->conn);
	dbus_message_unref(signal);
}

static DBusHandlerResult
sni_handle_register_item(DBusConnection *conn, DBusMessage *msg, void *data)
{
	const char     *param     = NULL;
	const char     *service   = NULL;
	const char     *item_path = NULL;
	DBusMessageIter args;

	/* Get the parameter - could be service name or object path */
	if (dbus_message_iter_init(msg, &args) &&
	    dbus_message_iter_get_arg_type(&args) == DBUS_TYPE_STRING) {
		dbus_message_iter_get_basic(&args, &param);
	}

	/* Determine service and path.  The sender's unique bus name is kept
	 * separately: signal handlers look items up by sender (unique name),
	 * which differs from a well-known service name passed as parameter. */
	const char *sender = dbus_message_get_sender(msg);
	if (!param || param[0] == '/') {
		/* Parameter is a path (or empty) - use sender as service */
		service   = sender;
		item_path = param ? param : "/StatusNotifierItem";
	} else {
		/* Parameter is a service name */
		service   = param;
		item_path = "/StatusNotifierItem";
	}

	if (service) {
		/* Send reply FIRST before doing any D-Bus calls */
		dbus_helper_send_reply(conn, msg);

		/* Now add the item (which will make D-Bus calls).  Only announce
		 * items that were actually added (not duplicates/rejections). */
		if (sni_add_item(service, item_path, sender))
			sni_emit_watcher_signal(
			    "StatusNotifierItemRegistered", service);

		return DBUS_HANDLER_RESULT_HANDLED;
	}

	return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

static DBusHandlerResult
sni_handle_register_host(DBusConnection *conn, DBusMessage *msg, void *data)
{
	const char     *service = NULL;
	DBusMessageIter args;

	if (dbus_message_iter_init(msg, &args) &&
	    dbus_message_iter_get_arg_type(&args) == DBUS_TYPE_STRING)
		dbus_message_iter_get_basic(&args, &service);
	if (!service)
		service = dbus_message_get_sender(msg);

	dbus_helper_send_reply(conn, msg);

	if (service) {
		sni_watcher->host_registered = 1;
		sni_emit_watcher_signal("StatusNotifierHostRegistered", service);
	}
	return DBUS_HANDLER_RESULT_HANDLED;
}

static DBusHandlerResult
sni_handle_properties_get(DBusConnection *conn, DBusMessage *msg, void *data)
{
	const char     *path  = dbus_message_get_path(msg);
	const char     *iface = NULL, *property = NULL;
	DBusMessageIter args;
	DBusMessage    *reply;

	/* Only handle requests for our watcher object */
	if (!path || strcmp(path, WATCHER_OBJECT_PATH) != 0)
		return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;

	if (dbus_message_iter_init(msg, &args) &&
	    dbus_message_iter_get_arg_type(&args) == DBUS_TYPE_STRING) {
		dbus_message_iter_get_basic(&args, &iface);
		dbus_message_iter_next(&args);
		if (dbus_message_iter_get_arg_type(&args) == DBUS_TYPE_STRING) {
			dbus_message_iter_get_basic(&args, &property);
		}
	}

	if (!iface || strcmp(iface, WATCHER_INTERFACE) != 0 || !property)
		return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;

	reply = dbus_message_new_method_return(msg);
	if (reply) {
		DBusMessageIter iter, variant;
		int             handled = 0;
		dbus_message_iter_init_append(reply, &iter);

		if (strcmp(property, "RegisteredStatusNotifierItems") == 0) {
			handled = 1;
			/* Return array of registered items */
			dbus_message_iter_open_container(
			    &iter, DBUS_TYPE_VARIANT, "as", &variant);
			DBusMessageIter array;
			dbus_message_iter_open_container(
			    &variant, DBUS_TYPE_ARRAY, "s", &array);

			SNIItem *item;
			for (item = sni_watcher->items; item; item = item->next) {
				if (item->service)
					dbus_message_iter_append_basic(
					    &array, DBUS_TYPE_STRING, &item->service);
			}

			dbus_message_iter_close_container(&variant, &array);
			dbus_message_iter_close_container(&iter, &variant);
		} else if (strcmp(property, "IsStatusNotifierHostRegistered") == 0) {
			handled = 1;
			dbus_message_iter_open_container(
			    &iter, DBUS_TYPE_VARIANT, "b", &variant);
			dbus_message_iter_append_basic(
			    &variant, DBUS_TYPE_BOOLEAN, &sni_watcher->host_registered);
			dbus_message_iter_close_container(&iter, &variant);
		} else if (strcmp(property, "ProtocolVersion") == 0) {
			handled = 1;
			int version = 0;
			dbus_message_iter_open_container(
			    &iter, DBUS_TYPE_VARIANT, "i", &variant);
			dbus_message_iter_append_basic(
			    &variant, DBUS_TYPE_INT32, &version);
			dbus_message_iter_close_container(&iter, &variant);
		}

		if (!handled) {
			DBusMessage *err = dbus_message_new_error(msg,
			    "org.freedesktop.DBus.Properties.UnknownProperty",
			    "No such property");
			dbus_message_unref(reply);
			if (err) {
				dbus_connection_send(conn, err, NULL);
				dbus_connection_flush(conn);
				dbus_message_unref(err);
			}
			return DBUS_HANDLER_RESULT_HANDLED;
		}

		dbus_connection_send(conn, reply, NULL);
		dbus_connection_flush(conn);
		dbus_message_unref(reply);
	}
	return DBUS_HANDLER_RESULT_HANDLED;
}

static DBusHandlerResult
sni_handle_properties_changed(
    DBusConnection *conn, DBusMessage *msg, void *data)
{
	const char *sender = dbus_message_get_sender(msg);
	SNIItem    *item   = sni_find_item(sender);

	if (item) {
		/* Properties changed, update the item */
		sni_update_item(item);
		return DBUS_HANDLER_RESULT_HANDLED;
	}
	return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

static DBusHandlerResult
sni_handle_item_signal(DBusConnection *conn, DBusMessage *msg, void *data)
{
	const char *sender = dbus_message_get_sender(msg);
	SNIItem    *item   = sni_find_item(sender);

	if (item) {
		sni_update_item(item);
		return DBUS_HANDLER_RESULT_HANDLED;
	}
	return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

static DBusHandlerResult
sni_handle_name_owner_changed(
    DBusConnection *conn, DBusMessage *msg, void *data)
{
	const char     *name = NULL, *old_owner = NULL, *new_owner = NULL;
	DBusMessageIter args;

	if (dbus_message_iter_init(msg, &args) &&
	    dbus_message_iter_get_arg_type(&args) == DBUS_TYPE_STRING) {
		dbus_message_iter_get_basic(&args, &name);
		dbus_message_iter_next(&args);
		if (dbus_message_iter_get_arg_type(&args) == DBUS_TYPE_STRING) {
			dbus_message_iter_get_basic(&args, &old_owner);
			dbus_message_iter_next(&args);
			if (dbus_message_iter_get_arg_type(&args) == DBUS_TYPE_STRING) {
				dbus_message_iter_get_basic(&args, &new_owner);
			}
		}
	}

	/* If new_owner is empty, the name was released (app exited) */
	if (name && new_owner && strlen(new_owner) == 0) {
		SNIItem *item = sni_find_item(name);
		if (item) {
			awm_debug("SNI: Item %s disappeared, removing", name);
			sni_remove_item(item);
			return DBUS_HANDLER_RESULT_HANDLED;
		}
	}

	/* Detect when our own watcher name is stolen by another process.
	 * NameOwnerChanged fires with old_owner == our unique name and a
	 * non-empty new_owner when someone else takes the well-known name.
	 * Schedule a reconnect so we reclaim it. */
	if (name && strcmp(name, WATCHER_BUS_NAME) == 0 && old_owner &&
	    new_owner && strlen(new_owner) > 0 && sni_watcher &&
	    sni_watcher->unique_name &&
	    strcmp(old_owner, sni_watcher->unique_name) == 0) {
		awm_warn("SNI: watcher name '%s' stolen by %s — scheduling reconnect",
		    WATCHER_BUS_NAME, new_owner);
		sni_schedule_reconnect();
		return DBUS_HANDLER_RESULT_HANDLED;
	}

	return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

/* ============================================================================
 * Item Management
 * ============================================================================
 */

SNIItem *
sni_find_item(const char *service)
{
	SNIItem *item;

	if (!sni_watcher || !service)
		return NULL;

	for (item = sni_watcher->items; item; item = item->next) {
		/* Match either the registered service name or the sender's
		 * unique bus name (signal handlers look up by sender). */
		if ((item->service && strcmp(item->service, service) == 0) ||
		    (item->bus_name && strcmp(item->bus_name, service) == 0))
			return item;
	}

	return NULL;
}

int
sni_add_item(const char *service, const char *path, const char *bus_name)
{
	SNIItem *item;

	if (!sni_watcher || !service)
		return 0;

	if (sni_find_item(service))
		return 0;

	if (sni_watcher->item_count >= SNI_MAX_ITEMS) {
		awm_error("SNI: Maximum items reached (%d), rejecting %s",
		    SNI_MAX_ITEMS, service);
		return 0;
	}

	item = calloc(1, sizeof(SNIItem));
	if (!item)
		return 0;

	item->service    = strdup(service);
	item->bus_name   = strdup(bus_name ? bus_name : service);
	item->path       = strdup(path ? path : "/StatusNotifierItem");
	item->status     = SNI_STATUS_PASSIVE;
	item->generation = ++sni_next_generation;

	item->next         = sni_watcher->items;
	sni_watcher->items = item;
	sni_watcher->item_count++;

	awm_info(
	    "SNI: StatusNotifier item registered: %s at %s (properties pending)",
	    service, item->path);
	return 1;
}

void
sni_remove_item(SNIItem *item)
{
	SNIItem **p;
	int       found = 0;

	if (!sni_watcher || !item)
		return;

	/* Remove from list */
	for (p = &sni_watcher->items; *p; p = &(*p)->next) {
		if (*p == item) {
			*p    = item->next;
			found = 1;
			sni_watcher->item_count--;
			break;
		}
	}

	/* If a menu was open for this item, pop it down first: its activation
	 * callback data points at this item, which is about to be freed.
	 * menu_hide() runs the dismiss callback, clearing the globals. */
	if (sni_current_menu_item == item) {
		if (sni_menu)
			menu_hide(sni_menu);
		sni_current_menu_item = NULL;
		sni_menu_pending      = 0;
	}

	if (found)
		sni_emit_watcher_signal(
		    "StatusNotifierItemUnregistered", item->service);

	/* Clean up item */
	free(item->service);
	free(item->bus_name);
	free(item->path);
	free(item->icon_name);
	free(item->menu_path);

	if (item->icon_pixmap)
		sni_free_icons(item->icon_pixmap, item->icon_pixmap_count);

	if (item->menu)
		sni_free_menu(item->menu);

	if (item->win) {
#ifdef BACKEND_X11
		removesniiconsystray(item->win);
#endif
		xcb_destroy_window(sni_xc, item->win);
	}

	free(item);
}

/* ============================================================================
 * D-Bus Helper Functions
 * ============================================================================
 */

/* Wrapper around generic dbus helper */
DBusMessage *
sni_call_method(const char *service, const char *path, const char *interface,
    const char *method)
{
	if (!sni_watcher || !sni_watcher->conn)
		return NULL;

	return dbus_helper_call_method(
	    sni_watcher->conn, service, path, interface, method);
}

/* Wrapper around generic dbus helper */
int
sni_get_property_string(const char *service, const char *path,
    const char *interface, const char *property, char **value)
{
	if (!sni_watcher || !sni_watcher->conn)
		return 0;

	return dbus_helper_get_property_string(
	    sni_watcher->conn, service, path, interface, property, value);
}

/* Wrapper around generic dbus helper */
int
sni_get_property_int(const char *service, const char *path,
    const char *interface, const char *property, int *value)
{
	if (!sni_watcher || !sni_watcher->conn)
		return 0;

	return dbus_helper_get_property_int(
	    sni_watcher->conn, service, path, interface, property, value);
}

/* Forward declaration: defined below sni_properties_received(). */
static void sni_fetch_item_properties(SNIItem *item);

/* Terminal GetAll handling: clear the in-flight flag on every path (error
 * replies included, otherwise the item wedges with fetching=1 forever) and
 * honour an update that arrived while the fetch was in flight. */
static void
sni_properties_fetch_done(SNIItem *item)
{
	item->properties_fetching = 0;
	if (item->properties_dirty) {
		item->properties_dirty   = 0;
		item->properties_fetched = 0;
		sni_fetch_item_properties(item);
	}
}

/* Callback for async GetAll properties */
static void
sni_properties_received(DBusMessage *reply, void *user_data)
{
	SNIGetAllCtx   *ctx = (SNIGetAllCtx *) user_data;
	SNIItem        *item;
	uint32_t        generation;
	DBusMessageIter args, dict_iter, entry, variant;
	const char     *key;

	if (!ctx)
		return;
	item       = ctx->item;
	generation = ctx->generation;
	free(ctx);
	ctx = NULL; /* prevent accidental use */

	if (!item || !sni_watcher)
		return;

	/* Walk the live list by pointer identity before dereferencing item:
	 * it may have been freed while GetAll was in flight.  The generation
	 * check then rejects contexts for a recycled allocation. */
	{
		SNIItem *p;
		for (p = sni_watcher->items; p; p = p->next)
			if (p == item)
				break;
		if (!p || p->generation != generation)
			return;
	}

	/* Reply is a{sv} - dict of string->variant */
	if (!reply || !dbus_message_iter_init(reply, &args) ||
	    dbus_message_iter_get_arg_type(&args) != DBUS_TYPE_ARRAY) {
		awm_error("SNI: Invalid GetAll reply for %s", item->service);
		/* Attempt complete (a later signal retries via sni_update_item);
		 * clear fetching so the item is not wedged forever. */
		item->properties_fetched = 1;
		sni_properties_fetch_done(item);
		return;
	}

	/* Iterate over dictionary entries */
	dbus_message_iter_recurse(&args, &dict_iter);
	while (
	    dbus_message_iter_get_arg_type(&dict_iter) == DBUS_TYPE_DICT_ENTRY) {
		dbus_message_iter_recurse(&dict_iter, &entry);

		/* Get key */
		if (dbus_message_iter_get_arg_type(&entry) != DBUS_TYPE_STRING)
			goto next_entry;
		dbus_message_iter_get_basic(&entry, &key);
		dbus_message_iter_next(&entry);

		/* Get variant */
		if (dbus_message_iter_get_arg_type(&entry) != DBUS_TYPE_VARIANT)
			goto next_entry;
		dbus_message_iter_recurse(&entry, &variant);

		/* Parse known properties */
		if (strcmp(key, "IconName") == 0) {
			char *val = dbus_iter_get_variant_string(&variant);
			if (val) {
				free(item->icon_name);
				item->icon_name = val;
			}
		} else if (strcmp(key, "Menu") == 0) {
			/* Menu can be STRING or OBJECT_PATH */
			int type = dbus_message_iter_get_arg_type(&variant);
			if (type == DBUS_TYPE_STRING || type == DBUS_TYPE_OBJECT_PATH) {
				const char *val;
				dbus_message_iter_get_basic(&variant, &val);
				free(item->menu_path);
				item->menu_path = strdup(val);
			}
		} else if (strcmp(key, "ItemIsMenu") == 0) {
			if (dbus_message_iter_get_arg_type(&variant) ==
			    DBUS_TYPE_BOOLEAN) {
				dbus_bool_t val;
				dbus_message_iter_get_basic(&variant, &val);
				item->item_is_menu = val ? 1 : 0;
			}
		} else if (strcmp(key, "Status") == 0) {
			char *val = dbus_iter_get_variant_string(&variant);
			if (val) {
				if (strcmp(val, "Passive") == 0)
					item->status = SNI_STATUS_PASSIVE;
				else if (strcmp(val, "Active") == 0)
					item->status = SNI_STATUS_ACTIVE;
				else if (strcmp(val, "NeedsAttention") == 0)
					item->status = SNI_STATUS_NEEDSATTENTION;
				free(val);
			}
		} else if (strcmp(key, "IconPixmap") == 0) {
			/* Parse IconPixmap: array of (int32, int32, array of bytes) */
			if (dbus_message_iter_get_arg_type(&variant) == DBUS_TYPE_ARRAY) {
				DBusMessageIter array_iter, struct_iter, data_iter;
				int             icon_count = 0;
				SNIIcon        *icons      = NULL;

				/* Count icons first */
				DBusMessageIter tmp = variant;
				dbus_message_iter_recurse(&tmp, &struct_iter);
				while (dbus_message_iter_get_arg_type(&struct_iter) ==
				    DBUS_TYPE_STRUCT) {
					icon_count++;
					dbus_message_iter_next(&struct_iter);
				}

				if (icon_count > 0) {
					icons = calloc(icon_count, sizeof(SNIIcon));
					if (icons) {
						int i = 0;
						dbus_message_iter_recurse(&variant, &array_iter);
						while (dbus_message_iter_get_arg_type(&array_iter) ==
						        DBUS_TYPE_STRUCT &&
						    i < icon_count) {
							DBusMessageIter inner;
							dbus_int32_t    width, height;

							dbus_message_iter_recurse(&array_iter, &inner);

							/* Get width */
							if (dbus_message_iter_get_arg_type(&inner) ==
							    DBUS_TYPE_INT32) {
								dbus_message_iter_get_basic(&inner, &width);
								dbus_message_iter_next(&inner);
							} else {
								break;
							}

							/* Get height */
							if (dbus_message_iter_get_arg_type(&inner) ==
							    DBUS_TYPE_INT32) {
								dbus_message_iter_get_basic(&inner, &height);
								dbus_message_iter_next(&inner);
							} else {
								break;
							}

							icons[i].width  = width;
							icons[i].height = height;

							/* Get pixel data */
							if (dbus_message_iter_get_arg_type(&inner) ==
							    DBUS_TYPE_ARRAY) {
								dbus_message_iter_recurse(&inner, &data_iter);
								int            n_elements = 0;
								unsigned char *data       = NULL;

								dbus_message_iter_get_fixed_array(
								    &data_iter, &data, &n_elements);

								/* width/height are peer-controlled:
								 * validate in 64-bit (signed 32-bit
								 * w*h*4 can overflow before the
								 * comparison). */
								if (data && width > 0 && height > 0 &&
								    dbus_message_iter_get_element_type(
								        &data_iter) == DBUS_TYPE_BYTE &&
								    (int64_t) n_elements ==
								        (int64_t) width * height * 4) {
									icons[i].pixels = malloc(n_elements);
									if (icons[i].pixels)
										memcpy(
										    icons[i].pixels, data, n_elements);
								}
							}

							i++;
							dbus_message_iter_next(&array_iter);
						}

						if (item->icon_pixmap)
							sni_free_icons(item->icon_pixmap,
							    item->icon_pixmap_count);
						item->icon_pixmap       = icons;
						item->icon_pixmap_count = i;
						awm_debug("SNI: Parsed %d IconPixmap icons for %s", i,
						    item->service);
					}
				}
			}
		}

	next_entry:
		dbus_message_iter_next(&dict_iter);
	}

	/* Debug output */
	if (item->menu_path)
		awm_debug(
		    "SNI: Item %s has menu at %s", item->service, item->menu_path);
	else
		awm_debug("SNI: Item %s has no menu", item->service);

	awm_debug("SNI: Properties fetched for %s (Icon: %s)", item->service,
	    item->icon_name ? item->icon_name : "none");

	/* Mark properties as fetched (fetching cleared at function end) */
	item->properties_fetched = 1;

	/* Render icon now that we have properties */
	sni_render_item(item);
	/* Note: systray will update automatically when window is mapped */

	/* Drain any click that arrived before properties were ready */
	if (item->pending_click) {
		awm_debug("SNI: Draining pending click (button %d) for %s",
		    item->pending_button, item->service);
		item->pending_click = 0;
		sni_handle_click(item->win, item->pending_button, item->pending_x,
		    item->pending_y, item->pending_time);
	}

	sni_properties_fetch_done(item);
}

static void
sni_fetch_item_properties(SNIItem *item)
{
	char          match[512];
	SNIGetAllCtx *ctx;

	if (!item || !item->service || !item->path)
		return;

	/* Allocate context to guard against use-after-free in the callback */
	ctx = malloc(sizeof(SNIGetAllCtx));
	if (!ctx) {
		awm_error("SNI: OOM allocating GetAll ctx for %s", item->service);
		return;
	}
	ctx->item       = item;
	ctx->generation = item->generation;

	/* Fetch all properties in one async call */
	if (!dbus_helper_get_all_properties_async(sni_watcher->conn, item->service,
	        item->path, ITEM_INTERFACE, sni_properties_received, ctx)) {
		awm_error("SNI: Failed to start GetAll for %s", item->service);
		free(ctx);
		return;
	}

	/* Mark in-flight so sni_handle_dbus() won't queue another GetAll
	 * before this reply arrives */
	item->properties_fetching = 1;

	/* Subscribe to property changes — add match rules only once per item.
	 * sni_fetch_item_properties() is also called from sni_update_item()
	 * (on every NewIcon/PropertiesChanged signal), so without the guard
	 * the match rule table grows unboundedly. */
	if (!item->matches_added) {
		const char *sender_name =
		    item->bus_name ? item->bus_name : item->service;
		item->matches_added = 1;

		/* Subscribe to property changes (sender matched by unique name) */
		snprintf(match, sizeof(match),
		    "type='signal',sender='%s',interface='org.freedesktop.DBus."
		    "Properties'",
		    sender_name);
		if (!dbus_helper_add_match(sni_watcher->conn, match))
			awm_warn(
			    "SNI: Failed to add Properties match for %s", item->service);

		/* Also subscribe to item-specific signals */
		snprintf(match, sizeof(match),
		    "type='signal',sender='%s',interface='%s'", sender_name,
		    ITEM_INTERFACE);
		if (!dbus_helper_add_match(sni_watcher->conn, match))
			awm_warn(
			    "SNI: Failed to add item signal match for %s", item->service);
	}
}

void
sni_update_item(SNIItem *item)
{
	if (!item)
		return;

	/* Free old data */
	free(item->icon_name);
	item->icon_name = NULL;

	if (item->icon_pixmap) {
		sni_free_icons(item->icon_pixmap, item->icon_pixmap_count);
		item->icon_pixmap       = NULL;
		item->icon_pixmap_count = 0;
	}

	/* A fetch is already in flight: don't queue a second GetAll (a chatty
	 * item could pile up unbounded pending calls with stale replies).
	 * Mark dirty instead; sni_properties_fetch_done() re-fetches when the
	 * in-flight reply arrives. */
	if (item->properties_fetching) {
		item->properties_dirty = 1;
		return;
	}

	/* Reset fetch guards so sni_fetch_item_properties() is allowed to send
	 * a new GetAll request. */
	item->properties_fetched = 0;

	/* Re-fetch properties */
	sni_fetch_item_properties(item);
	/* Render will happen in async callback */
}

/* ============================================================================
 * Utility Functions
 * ============================================================================
 */

void
sni_free_icon(SNIIcon *icon)
{
	if (icon) {
		free(icon->pixels);
		icon->pixels = NULL;
	}
}

void
sni_free_icons(SNIIcon *icons, int count)
{
	int i;

	if (!icons)
		return;

	for (i = 0; i < count; i++)
		sni_free_icon(&icons[i]);

	free(icons);
}

/* ============================================================================
 * Async Icon Loading with GIO/GdkPixbuf
 * ============================================================================
 */

/* Render a placeholder icon into the item's X window while the real
 * icon loads asynchronously, then hand off to icon.c for the real render.
 * Called from sni_properties_received() once properties have been fetched. */
void
sni_render_item(SNIItem *item)
{
	cairo_t         *cr;
	xcb_pixmap_t     pixmap;
	cairo_surface_t *pixmap_surface;

	if (!item || !sni_xc)
		return;

	awm_debug("SNI: Rendering item %s (icon_name=%s)", item->service,
	    item->icon_name ? item->icon_name : "NULL");

	/* Create window if needed */
	if (!item->win) {
		xcb_connection_t *xc   = sni_xc;
		xcb_window_t      win  = xcb_generate_id(xc);
		uint32_t          mask = XCB_CW_BACK_PIXMAP | XCB_CW_BORDER_PIXEL |
		    XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK;
		uint32_t vals[4];

		vals[0] = XCB_BACK_PIXMAP_NONE;
		vals[1] = 0;
		vals[2] = 1;
		vals[3] = XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_EXPOSURE |
		    XCB_EVENT_MASK_STRUCTURE_NOTIFY;
		xcb_create_window(xc, XCB_COPY_FROM_PARENT, win,
		    (xcb_window_t) sni_root, 0, 0, (uint16_t) sni_iconsize,
		    (uint16_t) sni_iconsize, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT,
		    XCB_COPY_FROM_PARENT, mask, vals);
		item->win = win;

		if (!item->win) {
			awm_error("SNI: Failed to create window for %s", item->service);
			return;
		}

		awm_debug("SNI: Created window 0x%x for %s", item->win, item->service);

		item->w = sni_iconsize;
		item->h = sni_iconsize;

		/* Add to systray BEFORE rendering so it's in the right parent */
		awm_debug("SNI: Adding window to systray before rendering");
#ifdef BACKEND_X11
		addsniiconsystray(item->win, item->w, item->h);
#endif
		item->mapped = 1;
	}

	/* Render placeholder immediately (non-blocking).
	 * Use sni_cairo_xcb for all cairo operations — see comment below
	 * for rationale. */
	if (!sni_cairo_xcb || !sni_xcb_visual) {
		awm_error(
		    "SNI: No XCB cairo connection for placeholder %s", item->service);
		return;
	}

	{
		xcb_pixmap_t xcb_pm = xcb_generate_id(sni_cairo_xcb);
		uint8_t depth = (uint8_t) xcb_screen_root_depth_sni(sni_xc, sni_root);
		xcb_create_pixmap(sni_cairo_xcb, depth, xcb_pm,
		    (xcb_drawable_t) item->win, (uint16_t) sni_iconsize,
		    (uint16_t) sni_iconsize);
		pixmap = xcb_pm;
	}

	pixmap_surface =
	    cairo_xcb_surface_create(sni_cairo_xcb, (xcb_drawable_t) pixmap,
	        sni_xcb_visual, (int) sni_iconsize, (int) sni_iconsize);

	if (cairo_surface_status(pixmap_surface) != CAIRO_STATUS_SUCCESS) {
		awm_error(
		    "SNI: Failed to create pixmap surface for %s", item->service);
		cairo_surface_destroy(pixmap_surface);
		xcb_free_pixmap(sni_cairo_xcb, pixmap);
		return;
	}

	cr = cairo_create(pixmap_surface);

	/* Fill with bar background colour as base */
	if (sni_scheme) {
		Clr bg = sni_scheme[0][ColBg];
		cairo_set_source_rgb(
		    cr, bg.r / 65535.0, bg.g / 65535.0, bg.b / 65535.0);
	} else {
		cairo_set_source_rgb(cr, 0.0, 0.0, 0.0);
	}
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_paint(cr);

	/* Draw a subtle loading indicator circle on top */
	cairo_set_source_rgba(cr, 0.7, 0.7, 0.7, 0.5);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
	cairo_arc(cr, sni_iconsize / 2, sni_iconsize / 2, sni_iconsize / 4, 0,
	    2 * 3.14159);
	cairo_fill(cr);

	cairo_destroy(cr);
	cairo_surface_flush(pixmap_surface);
	cairo_surface_destroy(pixmap_surface);

	/* Use sni_cairo_xcb for pixmap lifecycle to avoid ordering hazards with
	 * the primary WM connection's Xlib sequence counter. */
	{
		const uint32_t xcb_pm = (uint32_t) pixmap;
		xcb_change_window_attributes(sni_cairo_xcb, (xcb_window_t) item->win,
		    XCB_CW_BACK_PIXMAP, &xcb_pm);
		xcb_clear_area(sni_cairo_xcb, 0, (xcb_window_t) item->win, 0, 0, 0, 0);
		xcb_free_pixmap(sni_cairo_xcb, pixmap);
	}

	awm_debug("SNI: Placeholder rendered for %s", item->service);

	/* Queue the real icon load now that the window exists. */
	sni_queue_icon_load(item);
}

/* ============================================================================
 * Real Icon Loading
 * ============================================================================
 */

/* Context for async icon load — mirrors SNIGetAllCtx pattern. */
typedef struct {
	SNIItem *item;
	uint32_t generation; /* snapshot of item->generation at dispatch time */
} SNIIconLoadData;

/* Paint a cairo surface onto item->win as its background pixmap. */
static void
sni_icon_render(SNIItem *item, cairo_surface_t *surface)
{
	xcb_pixmap_t     pixmap;
	cairo_surface_t *pixmap_surface;
	cairo_t         *cr;
	uint8_t          depth;

	if (!item || !item->win || !surface || !sni_cairo_xcb || !sni_xcb_visual)
		return;

	depth = (uint8_t) xcb_screen_root_depth_sni(sni_xc, sni_root);

	pixmap = xcb_generate_id(sni_cairo_xcb);
	xcb_create_pixmap(sni_cairo_xcb, depth, pixmap, (xcb_drawable_t) item->win,
	    (uint16_t) sni_iconsize, (uint16_t) sni_iconsize);

	pixmap_surface =
	    cairo_xcb_surface_create(sni_cairo_xcb, (xcb_drawable_t) pixmap,
	        sni_xcb_visual, (int) sni_iconsize, (int) sni_iconsize);

	if (cairo_surface_status(pixmap_surface) != CAIRO_STATUS_SUCCESS) {
		awm_error(
		    "SNI: sni_icon_render: failed to create pixmap surface for %s",
		    item->service);
		cairo_surface_destroy(pixmap_surface);
		xcb_free_pixmap(sni_cairo_xcb, pixmap);
		return;
	}

	cr = cairo_create(pixmap_surface);

	/* Fill background */
	if (sni_scheme) {
		Clr bg = sni_scheme[0][ColBg];
		cairo_set_source_rgb(
		    cr, bg.r / 65535.0, bg.g / 65535.0, bg.b / 65535.0);
	} else {
		cairo_set_source_rgb(cr, 0.0, 0.0, 0.0);
	}
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_paint(cr);

	/* Scale and paint the real icon on top */
	{
		double iw = cairo_image_surface_get_width(surface);
		double ih = cairo_image_surface_get_height(surface);
		if (iw > 0 && ih > 0) {
			cairo_scale(cr, sni_iconsize / iw, sni_iconsize / ih);
		}
	}
	cairo_set_source_surface(cr, surface, 0, 0);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
	cairo_paint(cr);

	cairo_destroy(cr);
	cairo_surface_flush(pixmap_surface);
	cairo_surface_destroy(pixmap_surface);

	{
		const uint32_t xcb_pm = (uint32_t) pixmap;
		xcb_change_window_attributes(sni_cairo_xcb, (xcb_window_t) item->win,
		    XCB_CW_BACK_PIXMAP, &xcb_pm);
		xcb_clear_area(sni_cairo_xcb, 0, (xcb_window_t) item->win, 0, 0, 0, 0);
		xcb_free_pixmap(sni_cairo_xcb, pixmap);
	}
	xcb_flush(sni_cairo_xcb);

	awm_debug("SNI: Icon rendered for %s", item->service);
}

/* Callback from icon_load_async() — called on the GLib main loop. */
static void
sni_icon_loaded_cb(cairo_surface_t *surface, void *userdata)
{
	SNIIconLoadData *data = (SNIIconLoadData *) userdata;
	SNIItem         *item;

	if (!data)
		return;

	item = data->item;

	/* Guard against use-after-free: walk the live list first to confirm the
	 * item pointer is still valid, THEN check the generation.  Reading
	 * item->generation before the list walk would dereference a potentially
	 * freed pointer. */
	if (item && sni_watcher) {
		SNIItem *p;
		for (p = sni_watcher->items; p; p = p->next) {
			if (p == item)
				break;
		}
		if (p == item && p->generation == data->generation && surface &&
		    cairo_surface_status(surface) == CAIRO_STATUS_SUCCESS) {
			sni_icon_render(item, surface);
		}
	}

	if (surface)
		cairo_surface_destroy(surface);
	free(data);
}

/* Determine the best icon source and kick off the load. */
static void
sni_queue_icon_load(SNIItem *item)
{
	if (!item)
		return;

	if (item->icon_pixmap_count > 0 && item->icon_pixmap) {
		/* Inline ARGB pixmap — convert synchronously (fast, no I/O). */
		cairo_surface_t *surface =
		    icon_pixmap_to_surface((Icon *) item->icon_pixmap,
		        item->icon_pixmap_count, (int) sni_iconsize);
		if (surface) {
			sni_icon_render(item, surface);
			cairo_surface_destroy(surface);
		}
	} else if (item->icon_name && item->icon_name[0] != '\0') {
		if (item->icon_name[0] == '/') {
			const char *n = item->icon_name;
			int         is_svg =
			    (strstr(n, ".svg") != NULL || strstr(n, ".SVG") != NULL);
			if (is_svg) {
				/* SVG: rasterize synchronously via librsvg (no gdk-pixbuf
				 * SVG loader required, and it's fast at icon sizes). */
				cairo_surface_t *surface =
				    icon_load(item->icon_name, (int) sni_iconsize);
				if (surface) {
					sni_icon_render(item, surface);
					cairo_surface_destroy(surface);
				}
			} else {
				/* Non-SVG absolute path — async load via gdk-pixbuf. */
				SNIIconLoadData *data = malloc(sizeof(SNIIconLoadData));
				if (!data)
					return;
				data->item       = item;
				data->generation = item->generation;
				icon_load_async(item->icon_name, (int) sni_iconsize,
				    sni_icon_loaded_cb, data);
			}
		} else {
			/* Theme name — icon_load() handles GTK theme lookup + caching. */
			cairo_surface_t *surface =
			    icon_load(item->icon_name, (int) sni_iconsize);
			if (surface) {
				sni_icon_render(item, surface);
				cairo_surface_destroy(surface);
			}
		}
	}
	/* If neither pixmap nor name is available, the placeholder stays. */
}

void
sni_scroll(SNIItem *item, int delta, const char *orientation)
{
	DBusMessage    *msg;
	DBusMessageIter args;
	dbus_int32_t    d = delta;

	if (!item || !sni_watcher || !sni_watcher->conn || !orientation)
		return;

	msg = dbus_message_new_method_call(
	    item->service, item->path, ITEM_INTERFACE, "Scroll");
	if (!msg)
		return;

	dbus_message_iter_init_append(msg, &args);
	dbus_message_iter_append_basic(&args, DBUS_TYPE_INT32, &d);
	dbus_message_iter_append_basic(&args, DBUS_TYPE_STRING, &orientation);

	dbus_connection_send(sni_watcher->conn, msg, NULL);
	dbus_connection_flush(sni_watcher->conn);
	dbus_message_unref(msg);
}

void
sni_free_menu(SNIMenuItem *menu)
{
	SNIMenuItem *item, *next;

	for (item = menu; item; item = next) {
		next = item->next;
		free(item->label);
		if (item->submenu)
			sni_free_menu(item->submenu);
		free(item);
	}
}

/* ============================================================================
 * Event Handling
 * ============================================================================
 */

/* Find SNI item by window ID */
SNIItem *
sni_find_item_by_window(xcb_window_t win)
{
	SNIItem *item;

	if (!sni_watcher)
		return NULL;

	for (item = sni_watcher->items; item; item = item->next) {
		if (item->win == win)
			return item;
	}

	return NULL;
}

/* Handle click events on SNI icons */
void
sni_handle_click(
    xcb_window_t win, int button, int x, int y, xcb_timestamp_t event_time)
{
	SNIItem     *item;
	DBusMessage *msg;
	const char  *method;

	item = sni_find_item_by_window(win);
	if (!item || !item->service || !item->path) {
		awm_debug("SNI: Click on unknown window 0x%lx", win);
		return;
	}

	/* Properties not yet fetched: queue the click and dispatch once ready */
	if (!item->properties_fetched) {
		awm_debug("SNI: Queuing click (button %d) for %s — properties pending",
		    button, item->service);
		item->pending_click  = 1;
		item->pending_button = button;
		item->pending_x      = x;
		item->pending_y      = y;
		item->pending_time   = event_time;
		return;
	}

	/* Determine which D-Bus method to call based on button */
	switch (button) {
	case 1: /* Button1 - Left click - Activate */
		method = "Activate";
		break;
	case 2: /* Button2 - Middle click - SecondaryActivate */
		method = "SecondaryActivate";
		break;
	case 3: /* Button3 - Right click - ContextMenu */
		method = "ContextMenu";
		break;
	default:
		return;
	}

	awm_debug("SNI: %s on %s at (%d,%d)", method, item->service, x, y);

	/* For right-click: show our DBusMenu if the app provides one,
	 * otherwise send ContextMenu and let the app render its own menu. */
	if (button == 3) {
		if (item->menu_path) {
			/* Ignore a second right-click while a menu is already
			 * pending (D-Bus reply in flight) or visible.  Firing
			 * gtk_menu_popup twice in quick succession corrupts
			 * GTK's internal seat-grab stack and causes the next
			 * gdk_seat_grab (e.g. launcher_show) to receive
			 * GDK_GRAB_STATUS_INVALID_TIME. */
			if (sni_menu_pending) {
				awm_debug("SNI: menu already pending/visible, ignoring click");
				return;
			}
			awm_debug("SNI: Showing DBusMenu for %s", item->service);
			/* Explicitly release any active XCB pointer grab before
			 * handing over to GTK's seat-grab inside menu_show().
			 * xcb_allow_events(ASYNC_POINTER) was already called above
			 * to unfreeze the pointer, but the passive grab may still
			 * be "active" (button physically held).  xcb_ungrab_pointer
			 * forces it gone so gdk_seat_grab() succeeds. */
			xcb_ungrab_pointer(sni_xc, event_time);
			xcb_flush(sni_xc);
			sni_show_menu(item, x, y, event_time);
			return;
		}
		awm_debug(
		    "SNI: No DBusMenu, sending ContextMenu to %s", item->service);
	}

	/* Send D-Bus method call for Activate/SecondaryActivate/ContextMenu */
	msg = dbus_message_new_method_call(item->service, /* destination */
	    item->path,                                   /* object path */
	    ITEM_INTERFACE,                               /* interface */
	    method);                                      /* method */

	if (!msg) {
		awm_error("SNI: Failed to create method call");
		return;
	}

	/* Append x, y coordinates as Int32 */
	dbus_message_append_args(
	    msg, DBUS_TYPE_INT32, &x, DBUS_TYPE_INT32, &y, DBUS_TYPE_INVALID);

	/* Send the message (no reply expected) */
	if (!dbus_connection_send(sni_watcher->conn, msg, NULL)) {
		awm_error("SNI: Failed to send %s", method);
	}

	dbus_connection_flush(sni_watcher->conn);
	dbus_message_unref(msg);
}

/* ============================================================================
 * DBusMenu Support
 * ============================================================================
 */

/* Callback for menu item activation */
static void
sni_menu_item_activated(int item_id, SNIItem *item)
{
	DBusMessage    *msg;
	const char     *event_type = "clicked";
	DBusMessageIter iter, variant_iter;
	dbus_uint32_t   timestamp;
	dbus_int32_t    data_dummy = 0; /* event data: empty INT32 variant */

	if (!item || !item->service || !item->menu_path)
		return;

	awm_debug("DBusMenu: Item %d clicked on %s", item_id, item->service);

	/* Call Event method on DBusMenu */
	msg = dbus_message_new_method_call(
	    item->service, item->menu_path, DBUSMENU_INTERFACE, "Event");
	if (!msg)
		return;

	/* DBusMenu Event signature: (id: INT32, eventId: STRING,
	 * data: VARIANT, timestamp: UINT32).  timestamp must be UINT32. */
	timestamp = (dbus_uint32_t) XCB_CURRENT_TIME;

	dbus_message_iter_init_append(msg, &iter);
	dbus_message_iter_append_basic(&iter, DBUS_TYPE_INT32, &item_id);
	dbus_message_iter_append_basic(&iter, DBUS_TYPE_STRING, &event_type);

	/* data variant: conventionally an empty INT32(0) for "clicked" */
	dbus_message_iter_open_container(
	    &iter, DBUS_TYPE_VARIANT, DBUS_TYPE_INT32_AS_STRING, &variant_iter);
	dbus_message_iter_append_basic(
	    &variant_iter, DBUS_TYPE_INT32, &data_dummy);
	dbus_message_iter_close_container(&iter, &variant_iter);

	dbus_message_iter_append_basic(&iter, DBUS_TYPE_UINT32, &timestamp);

	dbus_connection_send(sni_watcher->conn, msg, NULL);
	dbus_connection_flush(sni_watcher->conn);
	dbus_message_unref(msg);
}

/* Build menu structure from DBusMenu layout - returns MenuItem list */

/* Helper structure for parsing menu item properties */
struct MenuItemProperties {
	char          *label;
	int            enabled;
	int            visible;
	MenuToggleType toggle_type;
	int            toggle_state;
};

/*
 * Strip DBusMenu mnemonic underscores from a label in-place.
 * Per spec: "_X" -> "X" (mnemonic), "__" -> "_" (literal underscore).
 * The result is always <= the input length so no reallocation is needed.
 */
static void
sni_strip_mnemonics(char *s)
{
	char *r = s, *w = s;
	while (*r) {
		if (*r == '_') {
			r++;
			if (*r == '\0')
				break; /* trailing lone underscore: drop it */
			/* "__" -> "_", "_X" -> "X" */
			*w++ = (*r == '_') ? '_' : *r;
			r++;
		} else {
			*w++ = *r++;
		}
	}
	*w = '\0';
}

/* Callback for parsing menu item property dict */
static void
sni_parse_menu_property(
    const char *key, DBusMessageIter *value, void *user_data)
{
	struct MenuItemProperties *props = user_data;

	if (strcmp(key, "label") == 0) {
		props->label = dbus_iter_get_variant_string(value);
		if (props->label)
			sni_strip_mnemonics(props->label);
	} else if (strcmp(key, "enabled") == 0) {
		dbus_iter_get_variant_bool(value, &props->enabled);
	} else if (strcmp(key, "visible") == 0) {
		dbus_iter_get_variant_bool(value, &props->visible);
	} else if (strcmp(key, "toggle-type") == 0) {
		char *s = dbus_iter_get_variant_string(value);
		if (s) {
			if (strcmp(s, "checkmark") == 0)
				props->toggle_type = MENU_TOGGLE_CHECKMARK;
			else if (strcmp(s, "radio") == 0)
				props->toggle_type = MENU_TOGGLE_RADIO;
			free(s);
		}
	} else if (strcmp(key, "toggle-state") == 0) {
		/* toggle-state is an INT32: 0=off, 1=on, -1=indeterminate */
		DBusMessageIter inner = *value;
		if (dbus_message_iter_get_arg_type(&inner) == DBUS_TYPE_VARIANT)
			dbus_message_iter_recurse(&inner, &inner);
		if (dbus_message_iter_get_arg_type(&inner) == DBUS_TYPE_INT32) {
			dbus_int32_t v = 0;
			dbus_message_iter_get_basic(&inner, &v);
			props->toggle_state = (v == 1) ? 1 : 0;
		}
	}
}

static MenuItem *
sni_build_menu_from_layout(SNIItem *item, DBusMessageIter *iter, int depth)
{
	MenuItem       *head = NULL, *tail = NULL;
	DBusMessageIter array_iter, struct_iter;

	if (depth > 10) {
		awm_debug("DBusMenu: Max depth reached");
		return NULL; /* Prevent infinite recursion */
	}

	if (dbus_message_iter_get_arg_type(iter) != DBUS_TYPE_ARRAY) {
		awm_debug("DBusMenu: Expected ARRAY, got type %c at depth %d",
		    dbus_message_iter_get_arg_type(iter), depth);
		return NULL;
	}

	dbus_message_iter_recurse(iter, &array_iter);

	while (dbus_message_iter_get_arg_type(&array_iter) != DBUS_TYPE_INVALID) {
		dbus_int32_t    id;
		char           *label   = NULL;
		int             enabled = 1;
		int             visible = 1;
		MenuItem       *mi;
		DBusMessageIter item_iter;

		/* Check if we need to unwrap a variant */
		if (dbus_message_iter_get_arg_type(&array_iter) == DBUS_TYPE_VARIANT) {
			dbus_message_iter_recurse(&array_iter, &item_iter);
		} else if (dbus_message_iter_get_arg_type(&array_iter) ==
		    DBUS_TYPE_STRUCT) {
			item_iter = array_iter;
		} else {
			dbus_message_iter_next(&array_iter);
			continue;
		}

		/* Now item_iter should point to a struct */
		if (dbus_message_iter_get_arg_type(&item_iter) != DBUS_TYPE_STRUCT) {
			dbus_message_iter_next(&array_iter);
			continue;
		}

		dbus_message_iter_recurse(&item_iter, &struct_iter);

		/* Get item ID */
		if (dbus_message_iter_get_arg_type(&struct_iter) == DBUS_TYPE_INT32) {
			dbus_message_iter_get_basic(&struct_iter, &id);
			dbus_message_iter_next(&struct_iter);
		} else {
			dbus_message_iter_next(&array_iter);
			continue;
		}

		/* Parse properties dictionary using helper */
		struct MenuItemProperties props = { NULL, 1, 1, MENU_TOGGLE_NONE, 0 };
		if (dbus_message_iter_get_arg_type(&struct_iter) == DBUS_TYPE_ARRAY) {
			DBusMessageIter dict_iter;
			dbus_message_iter_recurse(&struct_iter, &dict_iter);
			dbus_iter_parse_dict(&dict_iter, sni_parse_menu_property, &props);
			dbus_message_iter_next(&struct_iter);
		}

		label   = props.label;
		enabled = props.enabled;
		visible = props.visible;

		/* Skip if not visible */
		if (!visible) {
			free(label);
			dbus_message_iter_next(&array_iter);
			continue;
		}

		/* Create menu item - separator if no label */
		if (!label || strcmp(label, "") == 0) {
			mi = menu_separator_create();
		} else {
			mi = menu_item_create(id, label, enabled);
			if (mi) {
				mi->toggle_type  = props.toggle_type;
				mi->toggle_state = props.toggle_state;
			}
		}

		/* Free the label string now that menu_item_create has copied it */
		free(label);

		if (!mi) {
			dbus_message_iter_next(&array_iter);
			continue;
		}

		/* Check for submenu (children) */
		if (dbus_message_iter_get_arg_type(&struct_iter) == DBUS_TYPE_ARRAY) {
			mi->submenu =
			    sni_build_menu_from_layout(item, &struct_iter, depth + 1);
		}

		/* Add to linked list */
		if (!head) {
			head = tail = mi;
		} else {
			tail->next = mi;
			tail       = mi;
		}

		dbus_message_iter_next(&array_iter);
	}

	return head;
}

/* Context passed to the async GetLayout reply callback.
 * generation mirrors item->generation at call time so the callback can
 * detect if the item was freed before the reply arrived. */
typedef struct {
	SNIItem        *item;
	uint32_t        generation;
	int             x;
	int             y;
	xcb_timestamp_t event_time;
} SNIMenuContext;

/* DBusPendingCall notify function for GetLayout reply */
static void
sni_get_layout_notify(DBusPendingCall *pending, void *user_data)
{
	SNIMenuContext *ctx = (SNIMenuContext *) user_data;
	SNIItem        *item;
	int             x, y;
	xcb_timestamp_t event_time;
	DBusMessage    *reply;
	DBusMessageIter iter, struct_iter;
	MenuItem       *menu_items;

	reply = dbus_pending_call_steal_reply(pending);
	dbus_pending_call_unref(pending);

	if (!ctx) {
		/* Should never happen, but be safe. */
		sni_menu_pending = 0;
		goto done;
	}

	item       = ctx->item;
	x          = ctx->x;
	y          = ctx->y;
	event_time = ctx->event_time;

	/* Guard against use-after-free: walk the live list and verify the item
	 * pointer is still valid and has not been recycled (generation check).
	 * Same pattern as SNIGetAllCtx in sni_properties_received(). */
	{
		SNIItem *p;
		int      still_alive = 0;
		if (sni_watcher) {
			for (p = sni_watcher->items; p; p = p->next) {
				if (p == item && p->generation == ctx->generation) {
					still_alive = 1;
					break;
				}
			}
		}
		if (!still_alive) {
			awm_debug("DBusMenu: item gone before GetLayout reply arrived");
			free(ctx);
			sni_menu_pending = 0;
			goto done;
		}
	}
	free(ctx);

	if (!reply) {
		awm_error("DBusMenu: No reply to GetLayout");
		sni_menu_pending = 0;
		return;
	}

	if (dbus_message_get_type(reply) == DBUS_MESSAGE_TYPE_ERROR) {
		awm_error("DBusMenu: GetLayout failed: %s",
		    dbus_message_get_error_name(reply));
		sni_menu_pending = 0;
		goto done;
	}

	/* Parse reply: (uint revision, (id, props, children)) */
	dbus_message_iter_init(reply, &iter);

	/* Skip revision number */
	if (dbus_message_iter_get_arg_type(&iter) == DBUS_TYPE_UINT32)
		dbus_message_iter_next(&iter);

	/* Get root menu structure */
	if (dbus_message_iter_get_arg_type(&iter) == DBUS_TYPE_STRUCT) {
		dbus_message_iter_recurse(&iter, &struct_iter);

		/* Skip root ID and properties */
		dbus_message_iter_next(&struct_iter);
		dbus_message_iter_next(&struct_iter);

		/* Get children array */
		if (dbus_message_iter_get_arg_type(&struct_iter) == DBUS_TYPE_ARRAY) {
			awm_debug("DBusMenu: Parsing menu items");
			menu_items = sni_build_menu_from_layout(item, &struct_iter, 0);

			if (menu_items) {
#ifdef AWM_DEBUG
				int count = menu_items_count(menu_items);
				awm_debug("DBusMenu: Built menu with %d items", count);
#endif
				/* Track which item triggered this menu for the
				 * activation callback */
				sni_current_menu_item = item;

				if (sni_menu) {
					/* Callback wrapper: call sni_menu_item_activated
					 * directly instead of round-tripping over the socket. */
					menu_set_items(sni_menu, menu_items);
					menu_show(sni_menu, x, y,
					    (MenuCallback) sni_menu_item_activated_cb, item,
					    (xcb_timestamp_t) event_time);
				} else {
					awm_warn("DBusMenu: sni_menu not initialised");
					sni_menu_pending = 0;
					menu_items_free(menu_items);
				}

				awm_debug("DBusMenu: Menu shown");
			} else {
				awm_debug("DBusMenu: No menu items parsed");
				sni_menu_pending = 0;
			}
		} else {
			awm_debug("DBusMenu: Children is not an array (type=%c)",
			    dbus_message_iter_get_arg_type(&struct_iter));
			sni_menu_pending = 0;
		}
	} else {
		awm_debug("DBusMenu: Root layout is not a struct (type=%c)",
		    dbus_message_iter_get_arg_type(&iter));
		sni_menu_pending = 0;
	}

done:
	if (reply)
		dbus_message_unref(reply);
}

/* Show DBusMenu for an item — fully async, does not block the WM */
void
sni_show_menu(SNIItem *item, int x, int y, xcb_timestamp_t event_time)
{
	DBusMessage     *msg;
	DBusPendingCall *pending;
	SNIMenuContext  *ctx;
	dbus_int32_t     parent_id       = 0;
	dbus_int32_t     recursion_depth = -1; /* -1 = all levels */

	if (!item || !item->service || !item->menu_path || !sni_menu)
		return;

	/* Mark a menu as in-flight immediately so duplicate right-clicks are
	 * dropped in sni_handle_click while the async D-Bus reply is pending. */
	sni_menu_pending = 1;

	awm_debug(
	    "DBusMenu: Fetching menu from %s%s", item->service, item->menu_path);

	/* Fire AboutToShow — fire-and-forget, no reply needed */
	msg = dbus_message_new_method_call(
	    item->service, item->menu_path, DBUSMENU_INTERFACE, "AboutToShow");
	if (msg) {
		dbus_message_append_args(
		    msg, DBUS_TYPE_INT32, &parent_id, DBUS_TYPE_INVALID);
		dbus_connection_send(sni_watcher->conn, msg, NULL);
		dbus_message_unref(msg);
	}

	/* Build GetLayout message with arguments */
	msg = dbus_message_new_method_call(
	    item->service, item->menu_path, DBUSMENU_INTERFACE, "GetLayout");
	if (!msg) {
		awm_debug("DBusMenu: Failed to create GetLayout message");
		sni_menu_pending = 0;
		return;
	}

	/* Arguments: parent_id (0 = root), recursion_depth (-1 = all),
	 * propertyNames (empty array) */
	{
		DBusMessageIter args, array_iter;

		dbus_message_iter_init_append(msg, &args);
		dbus_message_iter_append_basic(&args, DBUS_TYPE_INT32, &parent_id);
		dbus_message_iter_append_basic(
		    &args, DBUS_TYPE_INT32, &recursion_depth);

		/* Empty array of strings means "all properties" */
		dbus_message_iter_open_container(
		    &args, DBUS_TYPE_ARRAY, "s", &array_iter);
		dbus_message_iter_close_container(&args, &array_iter);
	}

	ctx = malloc(sizeof(SNIMenuContext));
	if (!ctx) {
		dbus_message_unref(msg);
		sni_menu_pending = 0;
		return;
	}
	ctx->item       = item;
	ctx->generation = item->generation;
	ctx->x          = x;
	ctx->y          = y;
	ctx->event_time = event_time;

	/* Send with async reply — the pending call is dispatched via the D-Bus fd
	 * source already registered on the GLib main loop in awm.c:run().
	 * Finite timeout: a peer that never replies must not wedge
	 * sni_menu_pending forever. */
	if (!dbus_connection_send_with_reply(
	        sni_watcher->conn, msg, &pending, 5000)) {
		dbus_message_unref(msg);
		free(ctx);
		sni_menu_pending = 0;
		return;
	}
	dbus_message_unref(msg);

	if (!pending) {
		free(ctx);
		sni_menu_pending = 0;
		return;
	}

	if (!dbus_pending_call_set_notify(
	        pending, sni_get_layout_notify, ctx, NULL)) {
		dbus_pending_call_cancel(pending);
		dbus_pending_call_unref(pending);
		free(ctx);
		sni_menu_pending = 0;
	}
	/* pending is unref'd inside sni_get_layout_notify when reply arrives */
}

#else
int sni_stub_translation_unit;
#endif /* STATUSNOTIFIER */
