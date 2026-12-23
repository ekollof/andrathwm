/* See LICENSE file for copyright and license details. */

#ifndef SNI_H
#define SNI_H

#ifdef STATUSNOTIFIER

#include "render.h"
#include <dbus/dbus.h>
#include <gtk/gtk.h>

/* StatusNotifier item status */
#define SNI_STATUS_PASSIVE 0
#define SNI_STATUS_ACTIVE 1
#define SNI_STATUS_NEEDSATTENTION 2

/* Icon structure for pixmap data */
typedef struct {
	int            width;
	int            height;
	unsigned char *pixels; /* ARGB32 format */
} SNIIcon;

/* DBusMenu item structure */
typedef struct SNIMenuItem {
	int                 id;
	char               *label;
	int                 enabled;
	int                 visible;
	int                 toggle_type; /* 0=none, 1=checkmark, 2=radio */
	int                 toggle_state;
	struct SNIMenuItem *submenu;
	struct SNIMenuItem *next;
} SNIMenuItem;

/* StatusNotifier item structure */
typedef struct SNIItem {
	char *service;  /* D-Bus service name (as registered) */
	char *bus_name; /* sender's unique bus name (signal lookup) */
	char *path;     /* D-Bus object path */
	int   status;  /* Passive, Active, NeedsAttention */

	/* Icon data */
	char    *icon_name;   /* Icon theme name */
	SNIIcon *icon_pixmap; /* Icon pixmap array */
	int      icon_pixmap_count;

	/* Menu */
	char        *menu_path; /* DBusMenu object path */
	SNIMenuItem *menu;      /* Parsed menu structure */
	int item_is_menu;       /* ItemIsMenu=true: icon is a pure menu trigger */

	/* Internal state */
	xcb_window_t win;                /* X11 window for this item */
	int          w, h;               /* Window size */
	int          mapped;             /* Window mapped state */
	int          properties_fetched; /* Set when GetAll reply arrives */
	int properties_fetching; /* In-flight guard: prevents re-sending GetAll */
	int           properties_dirty; /* Update arrived while a fetch was in flight */
	int matches_added; /* D-Bus match rules added (add only once per item) */
	uint32_t
	    generation; /* Incremented when item is freed (use-after-free guard) */

	/* Pending click: queued when click arrives before properties are ready */
	int             pending_click;  /* 1 if a click is waiting */
	int             pending_button; /* button number */
	int             pending_x;      /* root x coordinate */
	int             pending_y;      /* root y coordinate */
	xcb_timestamp_t pending_time;   /* ButtonPress timestamp for grab steal */

	struct SNIItem *next;
} SNIItem;

/* StatusNotifierWatcher state */
typedef struct {
	DBusConnection *conn;
	char           *unique_name;
	SNIItem        *items;
	int             item_count;
	int             host_registered;
} SNIWatcher;

/* Function declarations */

/* Initialization and cleanup */
int  sni_init(xcb_connection_t *xc, xcb_connection_t *cairo_xcb,
     xcb_visualtype_t *xcb_visual, xcb_window_t rootwin, AwmSurface *drw,
     Clr **scheme, unsigned int icon_size);
void sni_cleanup(void);
int  sni_reconnect(void); /* cleanup + re-init preserving awm globals */

/* D-Bus event handling */
void sni_handle_dbus(void);
int  sni_get_fd(void);

/* Item management */
SNIItem *sni_find_item(const char *service);
int      sni_add_item(
         const char *service, const char *path, const char *bus_name);
void     sni_remove_item(SNIItem *item);
void     sni_update_item(SNIItem *item);

/* Icon rendering */
void sni_render_item(SNIItem *item);

/* Event handling */
void sni_handle_click(
    xcb_window_t win, int button, int x, int y, xcb_timestamp_t event_time);
SNIItem *sni_find_item_by_window(xcb_window_t win);

/* Event handling */
void sni_scroll(SNIItem *item, int delta, const char *orientation);

/* Menu support */
void sni_show_menu(SNIItem *item, int x, int y, xcb_timestamp_t event_time);
void sni_free_menu(SNIMenuItem *menu);

/* D-Bus helpers */
DBusMessage *sni_call_method(const char *service, const char *path,
    const char *interface, const char *method);
int          sni_get_property_string(const char *service, const char *path,
             const char *interface, const char *property, char **value);
int          sni_get_property_int(const char *service, const char *path,
             const char *interface, const char *property, int *value);

/* Utility functions */
void sni_free_icon(SNIIcon *icon);
void sni_free_icons(SNIIcon *icons, int count);

/* Global state */
extern SNIWatcher *sni_watcher;

#endif /* STATUSNOTIFIER */

#endif /* SNI_H */
