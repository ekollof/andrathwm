/* compositor.c — compositor core for awm
 *
 * Architecture:
 *   - XCompositeRedirectSubwindows(g_plat.root, CompositeRedirectManual)
 * captures all root children into server-side pixmaps.
 *   - An overlay window (XCompositeGetOverlayWindow) is used as the render
 *     surface.  The active backend (EGL/GL or XRender) draws into it.
 *   - Each window's XCompositeNameWindowPixmap is handed to the backend
 *     via bind_pixmap() so the backend can build whatever resource it needs
 *     (EGLImageKHR+texture for the GL path; XRenderPicture for XRender).
 *   - XDamage tracks which windows have changed since the last repaint.
 *   - Border rectangles for managed clients are drawn by the active backend
 *     in the same repaint pass.
 *
 * Backend selection:
 *   EGL/GL (comp_backend_egl) is tried first.  If EGL_KHR_image_pixmap is
 *   unavailable the compositor falls back to XRender (comp_backend_xrender)
 *   so the WM still works on software-only X servers.
 *
 * Compile-time guard: the entire file is dead code unless -DCOMPOSITOR.
 */

#ifdef COMPOSITOR

#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include <xcb/xcb.h>
#include <xcb/composite.h>
#include <xcb/damage.h>
#include <xcb/render.h>
#include <xcb/xfixes.h>
#include <xcb/shape.h>
#include <xcb/xcb_renderutil.h>
#include <xcb/present.h>

#include <glib.h>
#include <cairo/cairo.h>

#include "awm.h"
#include "wmstate.h"
#include "log.h"
#include "compositor.h"
#include "compositor_backend.h"
#include "ui_proto.h"

/* -------------------------------------------------------------------------
 * Shared compositor state — single instance, accessed by all backend files
 * ---------------------------------------------------------------------- */

CompShared comp;

/* ---- compositor compile-time invariants ---- */
_Static_assert(sizeof(unsigned short) == 2,
    "unsigned short must be 16 bits for xcb_render_color_t alpha/channel "
    "field scaling");
_Static_assert(sizeof(short) == 2,
    "short must be 16 bits to match xcb_rectangle_t x and y field types");
_Static_assert(sizeof(xcb_pixmap_t) == sizeof(uint32_t),
    "xcb_pixmap_t must be 32 bits for format-32 property reads");

/* -------------------------------------------------------------------------
 * Forward declarations (internal)
 * ---------------------------------------------------------------------- */

static void     comp_add_by_xid(xcb_window_t w);
static CompWin *comp_find_by_xid(xcb_window_t w);
static CompWin *comp_find_by_client(Client *c);
static void     comp_free_win(CompWin *cw);
static void     comp_refresh_pixmap(CompWin *cw);
static void     comp_update_wallpaper(void);
static void     comp_update_overlay_shape(void);
static void     schedule_repaint(void);
static void     comp_do_repaint(void);
static void     comp_arm_vblank(void);
static gboolean comp_repaint_idle(gpointer data);

/* -------------------------------------------------------------------------
 * CPU-side dirty bbox helpers
 *
 * comp_dirty_add_rect(x,y,w,h)  — union a rectangle into comp.dirty (server)
 *                                  and extend the CPU bbox.
 * comp_dirty_full()              — mark the whole screen dirty.
 * comp_dirty_clear()             — reset to empty after a repaint.
 *                                  (defined as static inline in
 * compositor_backend.h so it is also visible in the backend files)
 * ---------------------------------------------------------------------- */

static void
comp_dirty_add_rect(int x, int y, int w, int h)
{
	xcb_rectangle_t     r;
	xcb_xfixes_region_t sr;

	if (w <= 0 || h <= 0)
		return;

	r.x      = (short) x;
	r.y      = (short) y;
	r.width  = (uint16_t) w;
	r.height = (uint16_t) h;
	sr       = xcb_generate_id(g_plat.xc);
	xcb_xfixes_create_region(g_plat.xc, sr, 1, &r);
	xcb_xfixes_union_region(g_plat.xc, comp.dirty, sr, comp.dirty);
	xcb_xfixes_destroy_region(g_plat.xc, sr);

	if (!comp.dirty_bbox_valid) {
		comp.dirty_x1         = x;
		comp.dirty_y1         = y;
		comp.dirty_x2         = x + w;
		comp.dirty_y2         = y + h;
		comp.dirty_bbox_valid = 1;
	} else {
		if (x < comp.dirty_x1)
			comp.dirty_x1 = x;
		if (y < comp.dirty_y1)
			comp.dirty_y1 = y;
		if (x + w > comp.dirty_x2)
			comp.dirty_x2 = x + w;
		if (y + h > comp.dirty_y2)
			comp.dirty_y2 = y + h;
	}
}

static void
comp_dirty_full(void)
{
	xcb_rectangle_t full = { 0, 0, (uint16_t) g_plat.sw,
		(uint16_t) g_plat.sh };
	xcb_xfixes_set_region(g_plat.xc, comp.dirty, 1, &full);
	comp.dirty_x1         = 0;
	comp.dirty_y1         = 0;
	comp.dirty_x2         = g_plat.sw;
	comp.dirty_y2         = g_plat.sh;
	comp.dirty_bbox_valid = 1;
}

/* -------------------------------------------------------------------------
 * compositor_init
 * ---------------------------------------------------------------------- */

int
compositor_init(GMainContext *ctx)
{
	const xcb_query_extension_reply_t *ext;

	memset(&comp, 0, sizeof(comp));
	comp.ctx = ctx;

	/* --- Query/cache XRender picture formats (needed for all format lookups)
	 */
	comp.render_formats = xcb_render_util_query_formats(g_plat.xc);
	if (!comp.render_formats) {
		awm_warn("compositor: xcb_render_util_query_formats failed");
		return -1;
	}

/* Free render_formats and return -1; used on all early error paths below. */
#define INIT_FAIL(msg)                      \
	do {                                    \
		awm_warn(msg);                      \
		free((void *) comp.render_formats); \
		comp.render_formats = NULL;         \
		return -1;                          \
	} while (0)

	/* --- Check required extensions ----------------------------------------
	 */

	ext = xcb_get_extension_data(g_plat.xc, &xcb_composite_id);
	if (!ext || !ext->present)
		INIT_FAIL("compositor: XComposite extension not available");
	{
		xcb_composite_query_version_cookie_t vck;
		xcb_composite_query_version_reply_t *vr;
		vck = xcb_composite_query_version(g_plat.xc, 0, 2);
		vr  = xcb_composite_query_version_reply(g_plat.xc, vck, NULL);
		if (!vr || (vr->major_version == 0 && vr->minor_version < 2)) {
			awm_warn("compositor: XComposite >= 0.2 required (got %d.%d)",
			    vr ? (int) vr->major_version : 0,
			    vr ? (int) vr->minor_version : 0);
			free(vr);
			INIT_FAIL("compositor: XComposite version check failed");
		}
		free(vr);
	}

	ext = xcb_get_extension_data(g_plat.xc, &xcb_damage_id);
	if (!ext || !ext->present)
		INIT_FAIL("compositor: XDamage extension not available");
	comp.damage_ev_base  = ext->first_event;
	comp.damage_err_base = ext->first_error;
	comp.damage_req_base = ext->major_opcode;
	{
		xcb_damage_query_version_cookie_t dvck;
		xcb_damage_query_version_reply_t *dvr;
		dvck = xcb_damage_query_version(g_plat.xc, 1, 1);
		dvr  = xcb_damage_query_version_reply(g_plat.xc, dvck, NULL);
		free(dvr);
	}

	ext = xcb_get_extension_data(g_plat.xc, &xcb_xfixes_id);
	if (!ext || !ext->present)
		INIT_FAIL("compositor: XFixes extension not available");
	comp.xfixes_ev_base  = ext->first_event;
	comp.xfixes_err_base = ext->first_error;
	{
		xcb_xfixes_query_version_cookie_t fvck;
		xcb_xfixes_query_version_reply_t *fvr;
		fvck = xcb_xfixes_query_version(g_plat.xc, 2, 0);
		fvr  = xcb_xfixes_query_version_reply(g_plat.xc, fvck, NULL);
		free(fvr);
	}

	ext = xcb_get_extension_data(g_plat.xc, &xcb_render_id);
	if (!ext || !ext->present)
		INIT_FAIL("compositor: XRender extension not available");
	comp.render_err_base     = ext->first_error;
	comp.render_request_base = ext->major_opcode;

	/* Query GLX extension opcode for error whitelisting — EGL has no X
	 * request codes, but the glx_errors stub in compositor.h still exists
	 * to avoid changing events.c; it will always return -1 after this. */

	ext = xcb_get_extension_data(g_plat.xc, &xcb_shape_id);
	if (ext && ext->present) {
		comp.has_xshape     = 1;
		comp.shape_ev_base  = ext->first_event;
		comp.shape_err_base = ext->first_error;
	}

	/* --- Query X Present extension (optional) ----------------------------
	 */
	{
		const xcb_query_extension_reply_t *pext =
		    xcb_get_extension_data(g_plat.xc, &xcb_present_id);
		if (pext && pext->present) {
			comp.has_present      = 1;
			comp.present_opcode   = pext->major_opcode;
			comp.present_eid_next = 1;
			awm_debug("compositor: X Present extension available "
			          "(opcode=%d)",
			    comp.present_opcode);
		}
	}

	/* Reserve event id 0 as "unset"; per-window ids start at 1. */

	/* --- Redirect all root children ---------------------------------------
	 */
	xcb_composite_redirect_subwindows(
	    g_plat.xc, (xcb_window_t) g_plat.root, XCB_COMPOSITE_REDIRECT_MANUAL);
	xcb_flush(g_plat.xc);

	/* --- Overlay window ---------------------------------------------------
	 */
	{
		xcb_composite_get_overlay_window_cookie_t owck;
		xcb_composite_get_overlay_window_reply_t *owr;
		owck = xcb_composite_get_overlay_window(
		    g_plat.xc, (xcb_window_t) g_plat.root);
		owr = xcb_composite_get_overlay_window_reply(g_plat.xc, owck, NULL);
		comp.overlay = owr ? owr->overlay_win : 0;
		free(owr);
	}
	if (!comp.overlay) {
		awm_warn("compositor: failed to get overlay window");
		xcb_composite_unredirect_subwindows(g_plat.xc,
		    (xcb_window_t) g_plat.root, XCB_COMPOSITE_REDIRECT_MANUAL);
		free((void *) comp.render_formats);
		comp.render_formats = NULL;
		return -1;
	}

	/* Make the overlay click-through */
	{
		xcb_xfixes_region_t empty = xcb_generate_id(g_plat.xc);
		xcb_xfixes_create_region(g_plat.xc, empty, 0, NULL);
		xcb_xfixes_set_window_shape_region(g_plat.xc,
		    (xcb_window_t) comp.overlay, XCB_SHAPE_SK_INPUT, 0, 0, empty);
		xcb_xfixes_destroy_region(g_plat.xc, empty);
	}

	/* --- Initialise backend -----------------------------------------------
	 * Try EGL first; fall back to XRender.
	 */
	if (comp_backend_egl.init() == 0) {
		comp.backend = &comp_backend_egl;
		awm_debug("compositor: using EGL/GL backend");
	} else if (comp_backend_xrender.init() == 0) {
		comp.backend = &comp_backend_xrender;
		awm_debug("compositor: using XRender fallback backend");
	} else {
		awm_warn("compositor: all backends failed — compositor disabled");
		xcb_composite_release_overlay_window(
		    g_plat.xc, (xcb_window_t) g_plat.root);
		xcb_composite_unredirect_subwindows(g_plat.xc,
		    (xcb_window_t) g_plat.root, XCB_COMPOSITE_REDIRECT_MANUAL);
		free((void *) comp.render_formats);
		comp.render_formats = NULL;
		return -1;
	}

	/* --- Dirty region (starts as full g_plat.screen)
	 * -----------------------------
	 */
	{
		comp.dirty = xcb_generate_id(g_plat.xc);
		xcb_xfixes_create_region(g_plat.xc, comp.dirty, 0, NULL);
		/* Use comp_dirty_full() so the CPU bbox is also initialised. */
		comp_dirty_full();
	}

	/* --- Bypass region (starts empty — no monitors bypassed) ----------- */
	{
		comp.bypass_region = xcb_generate_id(g_plat.xc);
		xcb_xfixes_create_region(g_plat.xc, comp.bypass_region, 0, NULL);
	}

	/* --- Subscribe overlay to Present for vsync vblank notifications -----
	 * We use a dedicated event id distinct from per-window ids.
	 * Event id 0 is reserved as "overlay vblank channel" so we allocate
	 * it first; per-window Present ids start at 1.
	 */
	if (comp.has_present) {
		xcb_void_cookie_t    pck;
		xcb_generic_error_t *perr;

		comp.vblank_eid       = 0; /* overlay uses eid=0 */
		comp.present_eid_next = 1; /* per-window ids start at 1 */
		pck = xcb_present_select_input_checked(g_plat.xc, comp.vblank_eid,
		    (xcb_window_t) comp.overlay,
		    XCB_PRESENT_EVENT_MASK_COMPLETE_NOTIFY);
		xcb_flush(g_plat.xc);
		perr = xcb_request_check(g_plat.xc, pck);
		if (perr) {
			awm_warn("compositor: xcb_present_select_input failed "
			         "(error %d) — falling back to idle repaint",
			    (int) perr->error_code);
			free(perr);
			comp.has_present = 0;
		} else {
			awm_debug("compositor: subscribed overlay to Present "
			          "CompleteNotify (eid=0)");
		}
	}

	/* --- Claim _NET_WM_CM_S<n> composite manager selection ---------------
	 */
	{
		char                     sel_name[32];
		xcb_intern_atom_cookie_t ck;
		xcb_intern_atom_reply_t *r;
		snprintf(sel_name, sizeof(sel_name), "_NET_WM_CM_S%d", g_plat.screen);
		ck = xcb_intern_atom(
		    g_plat.xc, 0, (uint16_t) strlen(sel_name), sel_name);
		r               = xcb_intern_atom_reply(g_plat.xc, ck, NULL);
		comp.atom_cm_sn = r ? r->atom : XCB_ATOM_NONE;
		free(r);

		{
			xcb_window_t win = xcb_generate_id(g_plat.xc);
			xcb_create_window(g_plat.xc, XCB_COPY_FROM_PARENT, win,
			    (xcb_window_t) g_plat.root, -1, -1, 1, 1, 0,
			    XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT, 0, NULL);
			comp.cm_owner_win = win;
		}

		xcb_set_selection_owner(g_plat.xc, comp.cm_owner_win,
		    (xcb_atom_t) comp.atom_cm_sn, XCB_CURRENT_TIME);

		{
			xcb_get_selection_owner_cookie_t gck;
			xcb_get_selection_owner_reply_t *gr;
			gck = xcb_get_selection_owner(
			    g_plat.xc, (xcb_atom_t) comp.atom_cm_sn);
			gr = xcb_get_selection_owner_reply(g_plat.xc, gck, NULL);
			if (!gr || gr->owner != comp.cm_owner_win) {
				awm_warn("compositor: could not claim _NET_WM_CM_S%d — "
				         "another compositor may be running",
				    g_plat.screen);
			} else {
				awm_debug("compositor: claimed _NET_WM_CM_S%d selection",
				    g_plat.screen);
			}
			free(gr);
		}

		{
			uint32_t evmask = XCB_EVENT_MASK_STRUCTURE_NOTIFY;
			xcb_change_window_attributes(
			    g_plat.xc, comp.cm_owner_win, XCB_CW_EVENT_MASK, &evmask);
		}
	}

	/* --- Scan existing windows --------------------------------------------
	 */
	{
		xcb_query_tree_cookie_t qtck;
		xcb_query_tree_reply_t *qtr;
		uint32_t                j;

		qtck = xcb_query_tree(g_plat.xc, g_plat.root);
		qtr  = xcb_query_tree_reply(g_plat.xc, qtck, NULL);
		if (qtr) {
			xcb_window_t *ch = xcb_query_tree_children(qtr);
			int           nc = xcb_query_tree_children_length(qtr);
			for (j = 0; j < (uint32_t) nc; j++)
				comp_add_by_xid(ch[j]);
			free(qtr);
		} else {
			awm_warn("compositor: xcb_query_tree failed on root during scan");
		}
	}

	/* --- Intern wallpaper atoms and read initial wallpaper ---------------
	 */
	{
		xcb_intern_atom_cookie_t ck0 =
		    xcb_intern_atom(g_plat.xc, 0, 13, "_XROOTPMAP_ID");
		xcb_intern_atom_cookie_t ck1 =
		    xcb_intern_atom(g_plat.xc, 0, 16, "ESETROOT_PMAP_ID");
		xcb_intern_atom_cookie_t ck2 =
		    xcb_intern_atom(g_plat.xc, 0, 24, "_NET_WM_WINDOW_OPACITY");
		xcb_intern_atom_reply_t *r0 =
		    xcb_intern_atom_reply(g_plat.xc, ck0, NULL);
		xcb_intern_atom_reply_t *r1 =
		    xcb_intern_atom_reply(g_plat.xc, ck1, NULL);
		xcb_intern_atom_reply_t *r2 =
		    xcb_intern_atom_reply(g_plat.xc, ck2, NULL);
		comp.atom_rootpmap       = r0 ? r0->atom : XCB_ATOM_NONE;
		comp.atom_esetroot       = r1 ? r1->atom : XCB_ATOM_NONE;
		comp.atom_net_wm_opacity = r2 ? r2->atom : XCB_ATOM_NONE;
		free(r0);
		free(r1);
		free(r2);
	}
	comp_update_wallpaper();

	comp.active = 1;

	/* Raise overlay so it sits above all windows */
	{
		uint32_t stack = XCB_STACK_MODE_ABOVE;
		xcb_configure_window(
		    g_plat.xc, comp.overlay, XCB_CONFIG_WINDOW_STACK_MODE, &stack);
		xcb_map_window(g_plat.xc, comp.overlay);
	}

	schedule_repaint();

	awm_debug("compositor: initialised (backend=%s damage_ev_base=%d)",
	    (comp.backend == &comp_backend_egl) ? "egl" : "xrender",
	    comp.damage_ev_base);
	return 0;
}

/* -------------------------------------------------------------------------
 * compositor_cleanup
 * ---------------------------------------------------------------------- */

void
compositor_cleanup(void)
{
	CompWin *cw, *next;

	if (!comp.active)
		return;

	if (comp.repaint_id) {
		g_source_remove(comp.repaint_id);
		comp.repaint_id = 0;
	}

	/* Unsubscribe the overlay from Present vblank notifications */
	if (comp.has_present && comp.overlay) {
		xcb_present_select_input(g_plat.xc, comp.vblank_eid,
		    (xcb_window_t) comp.overlay, XCB_PRESENT_EVENT_MASK_NO_EVENT);
	}
	comp.vblank_armed    = 0;
	comp.repaint_pending = 0;

	/* Free all tracked windows — release backend resources first */
	for (cw = comp.windows; cw; cw = next) {
		next = cw->next;
		comp.backend->release_pixmap(cw);
		comp_free_win(cw);
		free(cw);
	}
	comp.windows = NULL;

	/* Tear down backend */
	comp.backend->release_wallpaper();
	comp.backend->cleanup();
	comp.backend = NULL;

	if (comp.overlay)
		xcb_composite_release_overlay_window(
		    g_plat.xc, (xcb_window_t) g_plat.root);

	/* Release _NET_WM_CM_Sn selection */
	if (comp.cm_owner_win) {
		xcb_destroy_window(g_plat.xc, comp.cm_owner_win);
		comp.cm_owner_win = 0;
	}

	if (comp.dirty)
		xcb_xfixes_destroy_region(g_plat.xc, comp.dirty);
	if (comp.bypass_region)
		xcb_xfixes_destroy_region(g_plat.xc, comp.bypass_region);

	xcb_composite_unredirect_subwindows(
	    g_plat.xc, (xcb_window_t) g_plat.root, XCB_COMPOSITE_REDIRECT_MANUAL);

	xcb_render_util_disconnect(g_plat.xc);

	xcb_flush(g_plat.xc);

	comp.active = 0;
}

/* -------------------------------------------------------------------------
 * Window tracking — internal helpers
 * ---------------------------------------------------------------------- */

static CompWin *
comp_find_by_xid(xcb_window_t w)
{
	CompWin *cw;
	for (cw = comp.windows; cw; cw = cw->next)
		if (cw->win == w)
			return cw;
	return NULL;
}

static CompWin *
comp_find_by_client(Client *c)
{
	return c ? c->cw : NULL;
}

/* Subscribe cw to XPresent CompleteNotify events. */
static void
comp_subscribe_present(CompWin *cw)
{
	if (!comp.has_present || cw->present_eid)
		return;

	cw->present_eid = comp.present_eid_next++;
	/* eid=0 is reserved for the overlay vblank channel — skip it */
	if (comp.present_eid_next == comp.vblank_eid)
		comp.present_eid_next++;

	xcb_present_select_input(g_plat.xc, cw->present_eid,
	    (xcb_window_t) cw->win, XCB_PRESENT_EVENT_MASK_COMPLETE_NOTIFY);
	xcb_flush(g_plat.xc);

	awm_debug("compositor: subscribed Present CompleteNotify for "
	          "window 0x%lx (eid=%u)",
	    cw->win, cw->present_eid);
}

/* Unsubscribe from Present events for cw. */
static void
comp_unsubscribe_present(CompWin *cw)
{
	if (!comp.has_present || !cw->present_eid)
		return;

	xcb_present_select_input(g_plat.xc, cw->present_eid,
	    (xcb_window_t) cw->win, XCB_PRESENT_EVENT_MASK_NO_EVENT);
	xcb_flush(g_plat.xc);
	cw->present_eid = 0;
}

static void
comp_free_win(CompWin *cw)
{
	if (comp.has_xshape) {
		xcb_void_cookie_t    ck;
		xcb_generic_error_t *err;

		ck = xcb_shape_select_input_checked(
		    g_plat.xc, (xcb_window_t) cw->win, 0);
		xcb_flush(g_plat.xc);
		err = xcb_request_check(g_plat.xc, ck);
		free(err);
	}

	comp_unsubscribe_present(cw);

	if (cw->damage) {
		xcb_void_cookie_t    ck;
		xcb_generic_error_t *err;

		ck = xcb_damage_destroy_checked(g_plat.xc, cw->damage);
		xcb_flush(g_plat.xc);
		err = xcb_request_check(g_plat.xc, ck);
		free(err);
		cw->damage = 0;
	}
	/* picture is owned by the XRender backend; it is freed and zeroed by
	 * release_pixmap() (a vtable contract requirement — every backend's
	 * release_pixmap must zero cw->picture before returning).  For the EGL
	 * backend cw->picture is always 0.  This block is a defensive last-resort
	 * for windows that were never fully initialised (no prior release_pixmap
	 * call), but must NOT fire in normal operation. */
	if (cw->picture) {
		awm_warn("compositor: comp_free_win: cw->picture non-zero without "
		         "prior release_pixmap — freeing defensively (window 0x%x)",
		    (unsigned) cw->win);
		xcb_render_free_picture(g_plat.xc, cw->picture);
		cw->picture = 0;
	}
	if (cw->pixmap) {
		xcb_free_pixmap(g_plat.xc, cw->pixmap);
		cw->pixmap = 0;
	}
}

static void
comp_refresh_pixmap(CompWin *cw)
{
	/* Release backend resources before freeing the pixmap */
	comp.backend->release_pixmap(cw);

	if (cw->pixmap) {
		xcb_free_pixmap(g_plat.xc, cw->pixmap);
		cw->pixmap = 0;
	}

	{
		xcb_pixmap_t         pix = xcb_generate_id(g_plat.xc);
		xcb_void_cookie_t    ck;
		xcb_generic_error_t *err;

		ck = xcb_composite_name_window_pixmap_checked(
		    g_plat.xc, (xcb_window_t) cw->win, pix);
		xcb_flush(g_plat.xc);
		err = xcb_request_check(g_plat.xc, ck);
		if (err) {
			/* NameWindowPixmap failed (window unmapped/destroyed);
			 * do not assign pix — it was never created on the server. */
			free(err);
			return;
		}
		cw->pixmap = pix;
	}

	if (!cw->pixmap)
		return;

	{
		xcb_get_geometry_cookie_t gck;
		xcb_get_geometry_reply_t *gr;
		gck = xcb_get_geometry(g_plat.xc, (xcb_drawable_t) cw->pixmap);
		gr  = xcb_get_geometry_reply(g_plat.xc, gck, NULL);
		if (!gr) {
			awm_warn("compositor: pixmap geometry query failed — "
			         "releasing stale pixmap");
			xcb_free_pixmap(g_plat.xc, cw->pixmap);
			cw->pixmap = 0;
			return;
		}
		free(gr);
	}

	comp.backend->bind_pixmap(cw);

	/* The new pixmap needs a full repaint regardless of whether the app
	 * sends damage — dirty the whole window now so the vblank loop does
	 * not stall waiting for an XDamage event that may never arrive (e.g.
	 * idle app that has not redrawn after a resize). */
	cw->ever_damaged = 1;
	comp_dirty_add_rect(cw->x, cw->y, cw->w + 2 * cw->bw, cw->h + 2 * cw->bw);
}

/* Read _XROOTPMAP_ID (or ESETROOT_PMAP_ID fallback) and rebuild wallpaper. */
static void
comp_update_wallpaper(void)
{
	xcb_pixmap_t              pmap = 0;
	xcb_atom_t                atoms[2];
	int                       i;
	xcb_get_property_cookie_t ck;
	xcb_get_property_reply_t *r;

	/* Release previous wallpaper resources in the backend */
	comp.backend->release_wallpaper();
	comp.wallpaper_pixmap = 0;

	atoms[0] = comp.atom_rootpmap;
	atoms[1] = comp.atom_esetroot;

	for (i = 0; i < 2 && pmap == 0; i++) {
		ck = xcb_get_property(g_plat.xc, 0, (xcb_window_t) g_plat.root,
		    (xcb_atom_t) atoms[i], XCB_ATOM_PIXMAP, 0, 1);
		r  = xcb_get_property_reply(g_plat.xc, ck, NULL);
		if (r &&
		    xcb_get_property_value_length(r) >= (int) sizeof(xcb_pixmap_t))
			pmap = (xcb_pixmap_t) * (xcb_pixmap_t *) xcb_get_property_value(r);
		free(r);
	}

	if (pmap == 0)
		return;

	comp.wallpaper_pixmap = pmap;
	comp.backend->update_wallpaper();
}

static void
comp_restack_above(CompWin *cw, xcb_window_t above_xid)
{
	CompWin *prev = NULL, *cur;
	CompWin *above_cw;
	CompWin *ins_prev;

	for (cur = comp.windows; cur; cur = cur->next) {
		if (cur == cw) {
			if (prev)
				prev->next = cw->next;
			else
				comp.windows = cw->next;
			cw->next = NULL;
			break;
		}
		prev = cur;
	}

	if (above_xid == 0) {
		cw->next     = comp.windows;
		comp.windows = cw;
		return;
	}

	above_cw = comp_find_by_xid(above_xid);
	if (!above_cw) {
		ins_prev = NULL;
		for (cur = comp.windows; cur; cur = cur->next)
			ins_prev = cur;
		if (ins_prev) {
			cw->next       = ins_prev->next;
			ins_prev->next = cw;
		} else {
			cw->next     = comp.windows;
			comp.windows = cw;
		}
		return;
	}

	cw->next       = above_cw->next;
	above_cw->next = cw;
}

static void
comp_add_by_xid(xcb_window_t w)
{
	CompWin *cw;

	if (comp_find_by_xid(w))
		return;

	if (w == comp.overlay)
		return;

	{
		xcb_get_window_attributes_cookie_t wac =
		    xcb_get_window_attributes(g_plat.xc, (xcb_window_t) w);
		xcb_get_geometry_cookie_t gc =
		    xcb_get_geometry(g_plat.xc, (xcb_drawable_t) w);
		xcb_get_window_attributes_reply_t *war =
		    xcb_get_window_attributes_reply(g_plat.xc, wac, NULL);
		xcb_get_geometry_reply_t *gr =
		    xcb_get_geometry_reply(g_plat.xc, gc, NULL);

		if (!war || !gr) {
			free(war);
			free(gr);
			return;
		}
		if (war->_class == XCB_WINDOW_CLASS_INPUT_ONLY) {
			free(war);
			free(gr);
			return;
		}
		if (war->map_state != XCB_MAP_STATE_VIEWABLE) {
			free(war);
			free(gr);
			return;
		}

		cw = (CompWin *) calloc(1, sizeof(CompWin));
		if (!cw) {
			free(war);
			free(gr);
			return;
		}

		cw->win   = w;
		cw->x     = gr->x;
		cw->y     = gr->y;
		cw->w     = gr->width;
		cw->h     = gr->height;
		cw->bw    = gr->border_width;
		cw->depth = gr->depth;
		cw->argb  = (gr->depth == 32);
		free(war);
		free(gr);
	}
	cw->opacity    = 1.0;
	cw->redirected = 1;
	cw->egl_image  = EGL_NO_IMAGE_KHR;

	{
		Client *c;
		cw->client = NULL;
		for (c = g_awm.clients_head; c; c = c->next)
			if (c->win == w) {
				cw->client = c;
				break;
			}
		if (cw->client) {
			cw->opacity    = cw->client->opacity;
			cw->client->cw = cw; /* install back-pointer */
		}
	}

	comp_refresh_pixmap(cw);

	if (cw->pixmap) {
		xcb_void_cookie_t    ck;
		xcb_generic_error_t *err;

		cw->damage = xcb_generate_id(g_plat.xc);
		ck         = xcb_damage_create_checked(g_plat.xc, cw->damage,
		            (xcb_drawable_t) w, XCB_DAMAGE_REPORT_LEVEL_NON_EMPTY);
		xcb_flush(g_plat.xc);
		err = xcb_request_check(g_plat.xc, ck);
		if (err) {
			awm_warn("compositor: xcb_damage_create failed (error %d) "
			         "for window 0x%08x",
			    (int) err->error_code, (unsigned) w);
			free(err);
			cw->damage = 0;
		}
	}

	comp_subscribe_present(cw);

	if (comp.has_xshape)
		xcb_shape_select_input(g_plat.xc, (xcb_window_t) w, 1);

	if (!comp.windows) {
		cw->next     = NULL;
		comp.windows = cw;
	} else {
		CompWin *tail = comp.windows;
		while (tail->next)
			tail = tail->next;
		tail->next = cw;
		cw->next   = NULL;
	}
}

/* -------------------------------------------------------------------------
 * Public API — called from WM core
 * ---------------------------------------------------------------------- */

void
compositor_add_window(Client *c)
{
	CompWin *cw;

	if (!comp.active || !c)
		return;

	cw = comp_find_by_xid(c->win);
	if (cw) {
		cw->client  = c;
		cw->opacity = c->opacity;
		c->cw       = cw;
		return;
	}

	comp_add_by_xid(c->win);

	cw = comp_find_by_xid(c->win);
	if (cw) {
		cw->client  = c;
		cw->opacity = c->opacity;
		c->cw       = cw;
	}

	schedule_repaint();
}

void
compositor_remove_window(Client *c)
{
	CompWin *cw, *prev;

	if (!comp.active || !c)
		return;

	prev = NULL;
	for (cw = comp.windows; cw; cw = cw->next) {
		if (cw->client == c || cw->win == c->win) {
			comp_dirty_add_rect(
			    cw->x, cw->y, cw->w + 2 * cw->bw, cw->h + 2 * cw->bw);
			if (cw->client)
				cw->client->cw = NULL; /* clear back-pointer before free */
			if (prev)
				prev->next = cw->next;
			else
				comp.windows = cw->next;
			comp.backend->release_pixmap(cw);
			comp_free_win(cw);
			free(cw);
			schedule_repaint();
			return;
		}
		prev = cw;
	}
}

void
compositor_configure_window(Client *c, int actual_bw)
{
	CompWin *cw;
	int      resized;

	if (!comp.active || !c)
		return;

	cw = comp_find_by_client(c);
	if (!cw)
		return;

	/* Dirty old position */
	comp_dirty_add_rect(cw->x, cw->y, cw->w + 2 * cw->bw, cw->h + 2 * cw->bw);

	resized = (c->w != cw->w || c->h != cw->h);

	cw->x  = c->x - actual_bw;
	cw->y  = c->y - actual_bw;
	cw->w  = c->w;
	cw->h  = c->h;
	cw->bw = actual_bw;

	/* Dirty new position */
	comp_dirty_add_rect(cw->x, cw->y, cw->w + 2 * cw->bw, cw->h + 2 * cw->bw);

	if (cw->redirected && resized)
		comp_refresh_pixmap(cw);

	schedule_repaint();
}

void
compositor_bypass_window(Client *c, int bypass)
{
	CompWin *cw;

	if (!comp.active || !c)
		return;

	cw = comp_find_by_client(c);
	if (!cw)
		return;

	if (bypass == !cw->redirected)
		return;

	if (bypass) {
		xcb_void_cookie_t    ck;
		xcb_generic_error_t *err;

		ck = xcb_composite_unredirect_window_checked(
		    g_plat.xc, (xcb_window_t) c->win, XCB_COMPOSITE_REDIRECT_MANUAL);
		err = xcb_request_check(g_plat.xc, ck);
		free(err);
		cw->redirected = 0;
		comp.backend->release_pixmap(cw);
		comp_free_win(cw);
	} else {
		xcb_void_cookie_t    ck;
		xcb_generic_error_t *err;

		ck = xcb_composite_redirect_window_checked(
		    g_plat.xc, (xcb_window_t) c->win, XCB_COMPOSITE_REDIRECT_MANUAL);
		err = xcb_request_check(g_plat.xc, ck);
		free(err);
		cw->redirected = 1;
		comp_refresh_pixmap(cw);
		if (cw->pixmap && !cw->damage) {
			cw->damage = xcb_generate_id(g_plat.xc);
			xcb_damage_create(g_plat.xc, cw->damage, (xcb_drawable_t) c->win,
			    XCB_DAMAGE_REPORT_LEVEL_NON_EMPTY);
		}
		comp_subscribe_present(cw);
	}

	schedule_repaint();
}

/*
 * State for the deferred fullscreen bypass callback.
 */
static xcb_window_t comp_pending_bypass_win = XCB_NONE;
static guint        comp_pending_bypass_id  = 0;

/* Watchdog timer — fires every 5 s while any bypass is active.
 * Calls compositor_check_unredirect() unconditionally so it can recompute
 * the mask from scratch.  If a fullscreen window disappeared without
 * triggering the normal resume path this will catch it within 5 s. */
static guint comp_pause_watchdog_id = 0;

static gboolean
comp_pause_watchdog_cb(gpointer data)
{
	uint32_t expected_mask;
	Monitor *m;
	(void) data;

	if (!comp.active || comp.paused_mask == 0) {
		comp_pause_watchdog_id = 0;
		return G_SOURCE_REMOVE;
	}

	/* Recompute what the mask should be right now */
	expected_mask = 0;
	FOR_EACH_MON(m)
	{
		Client *c;
		if (m->num >= 32)
			continue;
		for (c = g_awm.clients_head; c; c = c->next) {
			if (!ISVISIBLE(c, m))
				continue;
			if (c->isfullscreen && c->opacity >= 1.0 && c->x == m->mx &&
			    c->y == m->my && c->w == m->mw && c->h == m->mh) {
				expected_mask |= (1u << (unsigned) m->num);
				break;
			}
		}
	}

	if (expected_mask != comp.paused_mask) {
		awm_warn("compositor: watchdog: paused_mask=0x%x but expected 0x%x "
		         "— forcing recheck",
		    comp.paused_mask, expected_mask);
		comp_pause_watchdog_id = 0;
		compositor_check_unredirect();
		return G_SOURCE_REMOVE;
	}

	awm_debug("compositor: watchdog: paused_mask=0x%x still justified",
	    comp.paused_mask);
	return G_SOURCE_CONTINUE;
}

static gboolean
comp_fullscreen_bypass_cb(gpointer data)
{
	xcb_window_t win = (xcb_window_t) (uintptr_t) data;
	Client      *c   = NULL;
	Monitor     *m;

	comp_pending_bypass_id  = 0;
	comp_pending_bypass_win = XCB_NONE;

	if (!comp.active)
		return G_SOURCE_REMOVE;

	FOR_EACH_MON(m)
	{
		Client *tc;
		for (tc = g_awm.clients_head; tc; tc = tc->next) {
			if (tc->win == win) {
				c = tc;
				break;
			}
		}
		if (c)
			break;
	}

	if (!c || !c->isfullscreen)
		return G_SOURCE_REMOVE;

	awm_debug("comp_fullscreen_bypass_cb: firing for win 0x%lx mon=%d", c->win,
	    c->mon ? c->mon->num : -1);
	compositor_bypass_window(c, 1);

	{
		uint32_t vals[2] = { (uint32_t) c->mon->barwin, XCB_STACK_MODE_ABOVE };
		xcb_configure_window(g_plat.xc, c->win,
		    XCB_CONFIG_WINDOW_SIBLING | XCB_CONFIG_WINDOW_STACK_MODE, vals);
	}

	compositor_check_unredirect();
	xcb_clear_area(g_plat.xc, 1, (xcb_window_t) c->win, 0, 0, 0, 0);
	xcb_flush(g_plat.xc);

	return G_SOURCE_REMOVE;
}

void
compositor_defer_fullscreen_bypass(Client *c)
{
	if (!comp.active || !c)
		return;

	if (comp_pending_bypass_id) {
		g_source_remove(comp_pending_bypass_id);
		comp_pending_bypass_id  = 0;
		comp_pending_bypass_win = XCB_NONE;
	}

	comp_pending_bypass_win = c->win;
	comp_pending_bypass_id  = g_timeout_add(
        40, comp_fullscreen_bypass_cb, (gpointer) (uintptr_t) c->win);
}

void
compositor_set_opacity(Client *c, unsigned long raw)
{
	CompWin *cw;

	if (!comp.active || !c)
		return;

	cw = comp_find_by_client(c);
	if (!cw)
		return;

	cw->opacity = (raw == 0) ? 0.0 : (double) raw / (double) 0xFFFFFFFFUL;
	c->opacity  = cw->opacity;
	schedule_repaint();
}

void
compositor_focus_window(Client *c)
{
	CompWin *cw;

	if (!comp.active || !c)
		return;

	cw = comp_find_by_client(c);
	if (!cw || cw->bw <= 0)
		return;

	comp_dirty_add_rect(cw->x, cw->y, cw->w + 2 * cw->bw, cw->h + 2 * cw->bw);
	schedule_repaint();
}

void
compositor_set_hidden(Client *c, int hidden)
{
	CompWin *cw;

	if (!comp.active || !c)
		return;

	cw = comp_find_by_client(c);
	if (!cw)
		return;

	if (cw->hidden == hidden)
		return;

	cw->hidden = hidden;
	comp_dirty_add_rect(cw->x, cw->y, cw->w + 2 * cw->bw, cw->h + 2 * cw->bw);
	schedule_repaint();
}

void
compositor_damage_all(void)
{
	if (!comp.active)
		return;

	comp_dirty_full();
	schedule_repaint();
}

void
compositor_notify_screen_resize(void)
{
	if (!comp.active)
		return;

	/* Resize the overlay window to cover the new virtual screen dimensions.
	 * This must happen before notify_resize() so the EGL surface and XRender
	 * back-buffer are recreated against the correct drawable size. */
	{
		uint32_t vals[2] = { (uint32_t) g_plat.sw, (uint32_t) g_plat.sh };
		xcb_configure_window(g_plat.xc, (xcb_window_t) comp.overlay,
		    XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, vals);
		xcb_flush(g_plat.xc);
	}

	comp.backend->notify_resize();
	if (!comp.active)
		return; /* backend failed on resize and tore down (unredirected) */
	comp_update_overlay_shape();
	compositor_damage_all();
}

void
compositor_raise_overlay(void)
{
	if (!comp.active)
		return;
	{
		uint32_t stack = XCB_STACK_MODE_ABOVE;
		xcb_configure_window(
		    g_plat.xc, comp.overlay, XCB_CONFIG_WINDOW_STACK_MODE, &stack);
	}
}

void
compositor_raise_client(Client *c)
{
	CompWin *cw, *prev = NULL, *cur, *tail;

	if (!comp.active || !c)
		return;
	cw = comp_find_by_client(c);
	if (!cw)
		return;

	/* Unlink cw from wherever it currently is. */
	for (cur = comp.windows; cur; cur = cur->next) {
		if (cur == cw) {
			if (prev)
				prev->next = cw->next;
			else
				comp.windows = cw->next;
			cw->next = NULL;
			break;
		}
		prev = cur;
	}

	/* Append to tail — tail is painted last = visually on top. */
	if (!comp.windows) {
		comp.windows = cw;
		return;
	}
	tail = comp.windows;
	while (tail->next)
		tail = tail->next;
	tail->next = cw;
}

/* Update the overlay window's bounding shape to punch holes for every
 * bypassed monitor.  Called whenever paused_mask changes.
 *
 * When paused_mask == 0: restore the overlay to a full-screen rectangle
 * (no holes — the compositor covers everything).
 *
 * When paused_mask != 0: build a region that is the full screen minus the
 * union of all bypassed monitor rectangles, then set that as the bounding
 * shape.  This lets direct-scanout windows on bypassed monitors reach the
 * display unobstructed while the overlay keeps compositing every other
 * monitor.
 *
 * When ALL monitors are bypassed (comp.paused) we lower the overlay below
 * all windows instead, and the shape is irrelevant.
 */
static void
comp_update_overlay_shape(void)
{
	Monitor        *m;
	xcb_rectangle_t full;

	if (!comp.active || !comp.has_xshape)
		return;

	if (comp.paused_mask == 0) {
		/* No bypass — restore bounding shape to full screen rectangle */
		full.x      = 0;
		full.y      = 0;
		full.width  = (uint16_t) g_plat.sw;
		full.height = (uint16_t) g_plat.sh;
		xcb_xfixes_set_window_shape_region(g_plat.xc,
		    (xcb_window_t) comp.overlay, XCB_SHAPE_SK_BOUNDING, 0, 0,
		    XCB_NONE);
		/* XCB_NONE resets to the default (entire window) */
		return;
	}

	if (comp.paused) {
		/* All monitors bypassed — overlay is lowered, shape irrelevant */
		return;
	}

	/* Partial bypass: start with full-screen region, subtract each
	 * bypassed monitor's rectangle. */
	{
		xcb_xfixes_region_t full_rgn, hole_rgn, result_rgn;

		full.x      = 0;
		full.y      = 0;
		full.width  = (uint16_t) g_plat.sw;
		full.height = (uint16_t) g_plat.sh;

		full_rgn   = xcb_generate_id(g_plat.xc);
		hole_rgn   = xcb_generate_id(g_plat.xc);
		result_rgn = xcb_generate_id(g_plat.xc);

		xcb_xfixes_create_region(g_plat.xc, full_rgn, 1, &full);
		xcb_xfixes_create_region(g_plat.xc, hole_rgn, 0, NULL);
		xcb_xfixes_create_region(g_plat.xc, result_rgn, 0, NULL);

		FOR_EACH_MON(m)
		{
			if (m->num >= 32)
				continue;
			if (!(comp.paused_mask & (1u << (unsigned) m->num)))
				continue;
			{
				xcb_rectangle_t mr = { (int16_t) m->mx, (int16_t) m->my,
					(uint16_t) m->mw, (uint16_t) m->mh };
				/* Add this monitor's rect to hole_rgn */
				xcb_xfixes_set_region(g_plat.xc, result_rgn, 1, &mr);
				xcb_xfixes_union_region(
				    g_plat.xc, hole_rgn, result_rgn, hole_rgn);
			}
		}

		/* result = full - holes */
		xcb_xfixes_subtract_region(g_plat.xc, full_rgn, hole_rgn, result_rgn);

		xcb_xfixes_set_window_shape_region(g_plat.xc,
		    (xcb_window_t) comp.overlay, XCB_SHAPE_SK_BOUNDING, 0, 0,
		    result_rgn);

		/* Also update comp.bypass_region for potential backend use */
		xcb_xfixes_copy_region(g_plat.xc, hole_rgn, comp.bypass_region);

		xcb_xfixes_destroy_region(g_plat.xc, full_rgn);
		xcb_xfixes_destroy_region(g_plat.xc, hole_rgn);
		xcb_xfixes_destroy_region(g_plat.xc, result_rgn);
	}
	xcb_flush(g_plat.xc);
}

void
compositor_check_unredirect(void)
{
	Monitor *m;
	uint32_t new_mask, old_mask, added, removed;

	if (!comp.active)
		return;

	/* Build a new paused_mask by scanning all monitors.
	 * For each monitor: set its bit if it has a visible, opaque,
	 * monitor-covering fullscreen window; clear it otherwise.
	 * We scan all visible clients, not just m->sel, so that focus
	 * changes (notifications, launcher) don't falsely resume bypass. */
	new_mask = 0;
	FOR_EACH_MON(m)
	{
		Client *c;
		if (m->num >= 32)
			continue;
		for (c = g_awm.clients_head; c; c = c->next) {
			if (!ISVISIBLE(c, m))
				continue;
			awm_debug("check_unredirect: mon%d client 0x%lx"
			          " fs=%d op=%.2f cx=%d cy=%d cw=%d ch=%d"
			          " mx=%d my=%d mw=%d mh=%d",
			    m->num, c->win, c->isfullscreen, c->opacity, c->x, c->y, c->w,
			    c->h, m->mx, m->my, m->mw, m->mh);
			if (c->isfullscreen && c->opacity >= 1.0 && c->x == m->mx &&
			    c->y == m->my && c->w == m->mw && c->h == m->mh) {
				new_mask |= (1u << (unsigned) m->num);
				break;
			}
		}
	}

	old_mask = comp.paused_mask;

	awm_debug("compositor_check_unredirect: old_mask=0x%x new_mask=0x%x",
	    old_mask, new_mask);

	if (new_mask == old_mask)
		return;

	comp.paused_mask = new_mask;

	/* comp.paused = 1 only when every monitor is bypassed — this keeps
	 * schedule_repaint/comp_arm_vblank fast-paths correct for the
	 * single-monitor and all-monitors-bypassed cases. */
	{
		uint32_t full_mask = 0;
		FOR_EACH_MON(m)
		if (m->num < 32)
			full_mask |= (1u << (unsigned) m->num);
		comp.paused = (new_mask == full_mask && full_mask != 0);
	}

	/* --- Handle monitors that just became bypassed (bit 0→1) ----------- */
	added = new_mask & ~old_mask;
	if (added) {
		/* Cancel any deferred bypass timer — we take over inline. */
		if (comp_pending_bypass_id) {
			awm_debug("compositor: cancelling pending bypass timer for "
			          "window 0x%x — taking over inline",
			    (unsigned) comp_pending_bypass_win);
			g_source_remove(comp_pending_bypass_id);
			comp_pending_bypass_id  = 0;
			comp_pending_bypass_win = XCB_NONE;
		}

		/* Unredirect fullscreen windows on newly bypassed monitors. */
		{
			CompWin *cw;
			for (cw = comp.windows; cw; cw = cw->next) {
				Monitor *cm;
				if (!cw->client || !cw->client->isfullscreen ||
				    !cw->redirected)
					continue;
				cm = cw->client->mon;
				if (!cm || cm->num >= 32)
					continue;
				if (!(added & (1u << (unsigned) cm->num)))
					continue;
				{
					xcb_void_cookie_t    ck;
					xcb_generic_error_t *err;

					ck  = xcb_composite_unredirect_window_checked(g_plat.xc,
					     (xcb_window_t) cw->win, XCB_COMPOSITE_REDIRECT_MANUAL);
					err = xcb_request_check(g_plat.xc, ck);
					free(err);
					cw->redirected = 0;
					comp.backend->release_pixmap(cw);
					comp_free_win(cw);
					awm_debug("compositor: unredirect fullscreen "
					          "window 0x%lx (mon %d)",
					    cw->win, cm->num);

					/* Raise above bar and kick DRI scanout. */
					{
						uint32_t vals[2] = { (uint32_t) cm->barwin,
							XCB_STACK_MODE_ABOVE };
						xcb_configure_window(g_plat.xc, (xcb_window_t) cw->win,
						    XCB_CONFIG_WINDOW_SIBLING |
						        XCB_CONFIG_WINDOW_STACK_MODE,
						    vals);
					}
					xcb_clear_area(
					    g_plat.xc, 1, (xcb_window_t) cw->win, 0, 0, 0, 0);
				}
			}
		}
	}

	/* --- Handle monitors that just resumed (bit 1→0) ------------------- */
	removed = old_mask & ~new_mask;
	if (removed) {
		CompWin *cw;
		for (cw = comp.windows; cw; cw = cw->next) {
			Monitor *cm;
			int      on_removed;
			if (!cw->client || cw->redirected)
				continue;
			if (cw->client->bypass_compositor == 1)
				continue;
			/*
			 * Do NOT rely on cw->client->mon here: attachclients()
			 * reassigns c->mon before arrange()/focus() calls us, so
			 * ->mon may already point to the destination monitor while
			 * the window is still physically on the resumed one.
			 * Instead, determine which monitor the window sits on by
			 * comparing its position against every monitor's rectangle.
			 * Re-redirect whenever any of those monitors appear in the
			 * removed set.
			 */
			on_removed = 0;
			FOR_EACH_MON(cm)
			{
				if (cm->num >= 32)
					continue;
				if (!(removed & (1u << (unsigned) cm->num)))
					continue;
				/* centre-point test: window centre inside monitor rect */
				{
					int cx = cw->x + cw->w / 2;
					int cy = cw->y + cw->h / 2;
					if (cx >= cm->mx && cx < cm->mx + cm->mw && cy >= cm->my &&
					    cy < cm->my + cm->mh) {
						on_removed = 1;
						break;
					}
				}
			}
			if (!on_removed)
				continue;
			{
				xcb_void_cookie_t    ck;
				xcb_generic_error_t *err;

				ck  = xcb_composite_redirect_window_checked(g_plat.xc,
				     (xcb_window_t) cw->win, XCB_COMPOSITE_REDIRECT_MANUAL);
				err = xcb_request_check(g_plat.xc, ck);
				free(err);
				cw->redirected = 1;
				comp_refresh_pixmap(cw);
				if (cw->pixmap && !cw->damage) {
					cw->damage = xcb_generate_id(g_plat.xc);
					xcb_damage_create(g_plat.xc, cw->damage,
					    (xcb_drawable_t) cw->win,
					    XCB_DAMAGE_REPORT_LEVEL_NON_EMPTY);
				}
				comp_subscribe_present(cw);
				awm_debug("compositor: re-redirected window 0x%lx "
				          "on resume",
				    cw->win);
			}
		}
	}

	/* --- Update overlay stack order and shape -------------------------- */
	if (new_mask == 0) {
		/* All monitors composited — overlay goes above everything, full shape
		 */
		uint32_t stack = XCB_STACK_MODE_ABOVE;
		xcb_configure_window(
		    g_plat.xc, comp.overlay, XCB_CONFIG_WINDOW_STACK_MODE, &stack);
		comp_update_overlay_shape();
		/* Cancel the watchdog — we resumed completely. */
		if (comp_pause_watchdog_id) {
			g_source_remove(comp_pause_watchdog_id);
			comp_pause_watchdog_id = 0;
		}
		compositor_damage_all();
		awm_debug("compositor: fully resumed (all monitors composited)");
	} else if (comp.paused) {
		/* ALL monitors bypassed — lower the overlay so it doesn't obstruct
		 * direct scanout.  Stop the repaint loop entirely. */
		if (comp.repaint_id) {
			g_source_remove(comp.repaint_id);
			comp.repaint_id = 0;
		}
		comp.vblank_armed    = 0;
		comp.repaint_pending = 0;
		{
			uint32_t stack = XCB_STACK_MODE_BELOW;
			xcb_configure_window(
			    g_plat.xc, comp.overlay, XCB_CONFIG_WINDOW_STACK_MODE, &stack);
		}
		xcb_flush(g_plat.xc);
		awm_debug("compositor: fully suspended (all monitors bypassed)");
		if (!comp_pause_watchdog_id)
			comp_pause_watchdog_id =
			    g_timeout_add(5000, comp_pause_watchdog_cb, NULL);
	} else {
		/* Partial bypass: overlay stays ABOVE, punch holes for bypassed
		 * monitors, keep compositing the rest.  Start watchdog if this
		 * is the first bypass transition. */
		comp_update_overlay_shape();
		xcb_flush(g_plat.xc);
		if (removed || added) {
			/* Overlay shape changed — repaint non-bypassed monitors.
			 * This is needed both when monitors resume (removed) and
			 * when monitors first enter bypass (added): in the latter
			 * case the overlay just gained a hole and the surrounding
			 * non-bypassed areas must be redrawn or they will freeze. */
			compositor_damage_all();
		}
		if (!comp_pause_watchdog_id)
			comp_pause_watchdog_id =
			    g_timeout_add(5000, comp_pause_watchdog_cb, NULL);
		awm_debug("compositor: partial bypass (mask=0x%x -> 0x%x)", old_mask,
		    new_mask);
	}
}

void
compositor_xrender_errors(int *req_base, int *err_base)
{
	if (!comp.active) {
		*req_base = -1;
		*err_base = -1;
		return;
	}
	*req_base = comp.render_request_base;
	*err_base = comp.render_err_base;
}

void
compositor_damage_errors(int *req_base, int *err_base)
{
	if (!comp.active) {
		*req_base = 0;
		*err_base = 0;
		return;
	}
	*req_base = comp.damage_req_base;
	*err_base = comp.damage_err_base;
}

void
compositor_glx_errors(int *req_base, int *err_base)
{
	*req_base = -1;
	*err_base = -1;
}

void
compositor_present_errors(int *req_base)
{
	*req_base = (int) (uint8_t) comp.present_opcode;
}

void
compositor_repaint_now(void)
{
	if (!comp.active)
		return;
	/* Cancel any pending idle repaint — we are about to repaint
	 * synchronously. */
	if (comp.repaint_id) {
		g_source_remove(comp.repaint_id);
		comp.repaint_id = 0;
	}
	/* Clear the pending flag before painting so any damage that arrives
	 * during comp_do_repaint() will correctly re-arm the vblank loop. */
	comp.repaint_pending = 0;
	comp_do_repaint();
	/* If dirty state remains after the repaint (swap was skipped, or new
	 * damage arrived while eglSwapBuffers was presenting), schedule one
	 * more repaint so the vblank loop stays alive and the pending content
	 * reaches the screen. */
	if (comp.dirty_bbox_valid)
		schedule_repaint();
}

/* -------------------------------------------------------------------------
 * Event handler
 * ---------------------------------------------------------------------- */

void
compositor_handle_event(xcb_generic_event_t *ev)
{
	if (!comp.active)
		return;

	if ((ev->response_type & ~0x80) ==
	    (uint8_t) (comp.damage_ev_base + XCB_DAMAGE_NOTIFY)) {
		xcb_damage_notify_event_t *dev =
		    (xcb_damage_notify_event_t *) (void *) ev;
		CompWin *dcw = comp_find_by_xid(dev->drawable);

		if (!dcw) {
			xcb_void_cookie_t    ck;
			xcb_generic_error_t *err;

			ck = xcb_damage_subtract_checked(
			    g_plat.xc, dev->damage, XCB_NONE, XCB_NONE);
			err = xcb_request_check(g_plat.xc, ck);
			free(err);
			schedule_repaint();
			return;
		}

		if (!dcw->ever_damaged) {
			xcb_void_cookie_t    ck;
			xcb_generic_error_t *err;

			dcw->ever_damaged = 1;
			ck                = xcb_damage_subtract_checked(
                g_plat.xc, dev->damage, XCB_NONE, XCB_NONE);
			err = xcb_request_check(g_plat.xc, ck);
			free(err);
			comp_dirty_add_rect(
			    dcw->x, dcw->y, dcw->w + 2 * dcw->bw, dcw->h + 2 * dcw->bw);
		} else {
			xcb_xfixes_region_t  dmg_region = xcb_generate_id(g_plat.xc);
			xcb_void_cookie_t    ck;
			xcb_generic_error_t *err;

			xcb_xfixes_create_region(g_plat.xc, dmg_region, 0, NULL);
			ck = xcb_damage_subtract_checked(
			    g_plat.xc, dev->damage, XCB_NONE, dmg_region);
			err = xcb_request_check(g_plat.xc, ck);
			free(err);
			/* Translate damage region to screen coords and union into
			 * comp.dirty (server-side).  The CPU bbox will be conservatively
			 * expanded to the whole window below — precise per-damage bbox
			 * tracking would require another round-trip. */
			xcb_xfixes_translate_region(
			    g_plat.xc, dmg_region, (int16_t) dcw->x, (int16_t) dcw->y);
			xcb_xfixes_union_region(
			    g_plat.xc, comp.dirty, dmg_region, comp.dirty);
			xcb_xfixes_destroy_region(g_plat.xc, dmg_region);
			/* Extend CPU bbox by the window rect (conservative) */
			comp_dirty_add_rect(
			    dcw->x, dcw->y, dcw->w + 2 * dcw->bw, dcw->h + 2 * dcw->bw);
		}

		/* Re-sync the backend texture from the updated pixmap contents.
		 * The EGL backend requires this; XRender leaves the pointer NULL. */
		if (comp.backend->notify_damage)
			comp.backend->notify_damage(dcw);

		schedule_repaint();
		return;
	}

	{
		uint8_t type = ev->response_type & ~0x80;

		if (type == XCB_MAP_NOTIFY) {
			xcb_map_notify_event_t *mev = (xcb_map_notify_event_t *) ev;
			if (mev->event == g_plat.root)
				comp_add_by_xid(mev->window);
			schedule_repaint();
			return;
		}

		if (type == XCB_UNMAP_NOTIFY) {
			xcb_unmap_notify_event_t *uev = (xcb_unmap_notify_event_t *) ev;
			CompWin                  *cw  = comp_find_by_xid(uev->window);
			if (cw && !cw->client) {
				CompWin *prev = NULL, *cur;
				comp_dirty_add_rect(
				    cw->x, cw->y, cw->w + 2 * cw->bw, cw->h + 2 * cw->bw);
				for (cur = comp.windows; cur; cur = cur->next) {
					if (cur == cw) {
						if (prev)
							prev->next = cw->next;
						else
							comp.windows = cw->next;
						comp.backend->release_pixmap(cw);
						comp_free_win(cw);
						free(cw);
						break;
					}
					prev = cur;
				}
			}
			schedule_repaint();
			return;
		}

		if (type == XCB_CONFIGURE_NOTIFY) {
			xcb_configure_notify_event_t *cev =
			    (xcb_configure_notify_event_t *) ev;
			CompWin *cw = comp_find_by_xid(cev->window);
			if (cw) {
				if (cw->client) {
					/* For managed client windows awm owns the
					 * compositor Z-order exclusively via restack()
					 * and compositor_raise_client().  A geometry-only
					 * xcb_configure_window (X|Y|W|H) generates a
					 * ConfigureNotify that carries the X server's
					 * current above_sibling — which for a floating
					 * window being dragged is often 0 (bottom of the
					 * X stack), and would spuriously bury it.  Never
					 * let ConfigureNotify alter the compositor paint
					 * order for client windows.
					 *
					 * Geometry must still be synced: clients can
					 * move/resize themselves via ConfigureRequest
					 * (events.c applies it directly, bypassing
					 * resizeclient → compositor_configure_window),
					 * and repaint would otherwise keep drawing the
					 * pixmap at the stale rect. */
					int resized =
					    (cev->width != cw->w || cev->height != cw->h);

					comp_dirty_add_rect(cw->x, cw->y,
					    cw->w + 2 * cw->bw, cw->h + 2 * cw->bw);
					cw->x  = cev->x;
					cw->y  = cev->y;
					cw->w  = cev->width;
					cw->h  = cev->height;
					cw->bw = cev->border_width;

					if (cw->redirected && resized)
						comp_refresh_pixmap(cw);

					schedule_repaint();
					return;
				}

				int resized = (cev->width != cw->w || cev->height != cw->h);

				comp_dirty_add_rect(
				    cw->x, cw->y, cw->w + 2 * cw->bw, cw->h + 2 * cw->bw);

				cw->x  = cev->x;
				cw->y  = cev->y;
				cw->w  = cev->width;
				cw->h  = cev->height;
				cw->bw = cev->border_width;

				comp_restack_above(cw, cev->above_sibling);

				if (cw->redirected && resized)
					comp_refresh_pixmap(cw);

				schedule_repaint();
			}
			return;
		}

		if (type == XCB_DESTROY_NOTIFY) {
			xcb_destroy_notify_event_t *dev =
			    (xcb_destroy_notify_event_t *) ev;
			CompWin *prev = NULL, *cw;
			for (cw = comp.windows; cw; cw = cw->next) {
				if (cw->win == dev->window) {
					int was_bypassed = !cw->redirected;

					/* Clear back-pointer before free (as in
					 * compositor_remove_window): during a mouse grab
					 * the deferred unmanage() has not run yet, so
					 * c->cw would otherwise dangle into this freed
					 * CompWin on the next motion event. */
					if (cw->client)
						cw->client->cw = NULL;
					comp_dirty_add_rect(
					    cw->x, cw->y, cw->w + 2 * cw->bw, cw->h + 2 * cw->bw);
					if (prev)
						prev->next = cw->next;
					else
						comp.windows = cw->next;
					comp.backend->release_pixmap(cw);
					comp_free_win(cw);
					free(cw);

					/* Belt-and-suspenders: if the destroyed window was in
					 * compositor-bypass state (unredirected), re-evaluate
					 * whether the compositor should resume.  The normal path
					 * goes through unmanage→focus→compositor_check_unredirect,
					 * but if that chain fails (e.g. DestroyNotify arrives
					 * before UnmapNotify, or the client is already gone from
					 * the managed list) we must not leave the compositor
					 * permanently frozen. */
					if (was_bypassed)
						compositor_check_unredirect();

					schedule_repaint();
					return;
				}
				prev = cw;
			}
			return;
		}

		if (type == XCB_PROPERTY_NOTIFY) {
			xcb_property_notify_event_t *pev =
			    (xcb_property_notify_event_t *) ev;
			if (pev->window == g_plat.root &&
			    (pev->atom == comp.atom_rootpmap ||
			        pev->atom == comp.atom_esetroot)) {
				comp_update_wallpaper();
				compositor_damage_all();
			} else if (pev->atom == comp.atom_net_wm_opacity &&
			    pev->window != g_plat.root) {
				CompWin *cw = comp_find_by_xid(pev->window);
				if (cw && cw->client) {
					xcb_get_property_cookie_t ck2;
					xcb_get_property_reply_t *r2;

					ck2 = xcb_get_property(g_plat.xc, 0,
					    (xcb_window_t) pev->window,
					    (xcb_atom_t) comp.atom_net_wm_opacity,
					    XCB_ATOM_CARDINAL, 0, 1);
					r2  = xcb_get_property_reply(g_plat.xc, ck2, NULL);
					if (r2 &&
					    xcb_get_property_value_length(r2) >=
					        (int) sizeof(uint32_t)) {
						unsigned long raw =
						    *(uint32_t *) xcb_get_property_value(r2);
						compositor_set_opacity(cw->client, raw);
					} else {
						compositor_set_opacity(cw->client, 0xFFFFFFFFUL);
					}
					free(r2);
				}
			}
			return;
		}

		if (comp.has_xshape &&
		    type == (uint8_t) (comp.shape_ev_base + XCB_SHAPE_NOTIFY)) {
			xcb_shape_notify_event_t *sev =
			    (xcb_shape_notify_event_t *) (void *) ev;
			if (sev->shape_kind == XCB_SHAPE_SK_BOUNDING) {
				CompWin *cw = comp_find_by_xid(sev->affected_window);
				if (cw) {
					if (comp.backend == &comp_backend_egl) {
						/* GL path: re-acquire pixmap so TFP reflects
						 * the new shape. */
						if (cw->redirected)
							comp_refresh_pixmap(cw);
					} else if (comp.backend->apply_shape) {
						comp.backend->apply_shape(cw);
					}
					schedule_repaint();
				}
			}
			return;
		}

		if (type == XCB_SELECTION_CLEAR) {
			xcb_selection_clear_event_t *sce =
			    (xcb_selection_clear_event_t *) ev;
			if (sce->selection == comp.atom_cm_sn) {
				awm_warn(
				    "compositor: lost _NET_WM_CM_S%d selection to another "
				    "compositor; disabling compositing",
				    g_plat.screen);
				compositor_cleanup();
			}
			return;
		}

		if (comp.has_present && type == XCB_GE_GENERIC) {
			xcb_ge_generic_event_t *ge = (xcb_ge_generic_event_t *) ev;
			if (ge->extension == (uint8_t) comp.present_opcode &&
			    ge->event_type == XCB_PRESENT_COMPLETE_NOTIFY) {
				xcb_present_complete_notify_event_t *pev =
				    (xcb_present_complete_notify_event_t *) ev;

				/* --- Overlay vblank notification (eid=0) ----------------
				 * The vblank just fired.  If there is pending damage, paint
				 * now and re-arm.  Otherwise stop the vblank loop — it will
				 * restart when schedule_repaint() is next called.
				 */
				if (pev->event == comp.vblank_eid) {
					comp.vblank_armed = 0;
					if (!comp.paused && comp.repaint_pending) {
						comp.repaint_pending = 0;
						comp_do_repaint();
						/* Re-arm immediately for the next vblank so any
						 * damage that arrived during rendering is caught. */
						comp_arm_vblank();
					} else {
						/* Loop stops — restarts on next schedule_repaint()
						 * call */
					}
					return;
				}

				/* --- Per-window Present CompleteNotify (TFP refresh) ---- */
				if (pev->kind == XCB_PRESENT_COMPLETE_KIND_PIXMAP) {
					CompWin *cw = comp_find_by_xid(pev->window);
					if (cw && cw->redirected && !comp.paused) {
						comp_refresh_pixmap(cw);
						/* Dirty only this window's bounding rect, not the
						 * whole g_plat.screen.  compositor_damage_all() here
						 * would force a full-screen repaint on every pixmap
						 * refresh event (e.g. every frame of a video player).
						 */
						comp_dirty_add_rect(cw->x, cw->y, cw->w + 2 * cw->bw,
						    cw->h + 2 * cw->bw);
						schedule_repaint();
						awm_debug("compositor: Present CompleteNotify on "
						          "window 0x%lx — refreshed pixmap",
						    cw->win);
					}
				}
			}
			return;
		}

	} /* end type switch block */
}

/* -------------------------------------------------------------------------
 * Repaint scheduler and vblank loop
 * ---------------------------------------------------------------------- */

/*
 * Arm one vblank notification via xcb_present_notify_msc.
 *
 * We request the very next MSC (target_msc=0, divisor=0, remainder=0 means
 * "fire at the next vblank").  When the server sends PresentCompleteNotify
 * with event_id == comp.vblank_eid, we paint and re-arm if needed.
 *
 * Falls back to the legacy g_idle_add path if X Present is unavailable.
 */
static void
comp_arm_vblank(void)
{
	if (!comp.active || comp.paused)
		return;

	if (comp.has_present && !comp.vblank_armed) {
		xcb_present_notify_msc(g_plat.xc, (xcb_window_t) comp.overlay,
		    comp.vblank_eid,
		    /* target_msc */ 0,
		    /* divisor    */ 0,
		    /* remainder  */ 0);
		xcb_flush(g_plat.xc);
		comp.vblank_armed = 1;
		return;
	}

	/* No Present: fall back to an immediate idle repaint */
	if (!comp.repaint_id) {
		comp.repaint_id = g_idle_add_full(
		    G_PRIORITY_HIGH_IDLE, comp_repaint_idle, NULL, NULL);
	}
}

static void
schedule_repaint(void)
{
	if (!comp.active || comp.paused)
		return;

	assert(comp.backend != NULL);
	comp.repaint_pending = 1;
	comp_arm_vblank();
}

/* -------------------------------------------------------------------------
 * Repaint — fallback idle callback (used only when Present is unavailable)
 * ---------------------------------------------------------------------- */

static gboolean
comp_repaint_idle(gpointer data)
{
	(void) data;
	comp.repaint_id      = 0;
	comp.repaint_pending = 0;

	if (!comp.active || comp.paused)
		return G_SOURCE_REMOVE;

	comp_do_repaint();
	return G_SOURCE_REMOVE;
}

static void
comp_do_repaint(void)
{
	if (!comp.active || comp.paused)
		return;

	assert(comp.backend != NULL);
	assert(comp.backend->repaint != NULL);
	comp.backend->repaint();
}

/* -------------------------------------------------------------------------
 * comp_capture_thumb — public entry point, dispatches to the active backend.
 * ---------------------------------------------------------------------- */

cairo_surface_t *
comp_capture_thumb(Client *c, int max_w, int max_h)
{
	CompWin *cw;

	assert(c != NULL);
	if (!comp.active || !comp.backend->capture_thumb)
		return NULL;

	for (cw = comp.windows; cw; cw = cw->next)
		if (cw->client == c)
			break;
	if (!cw)
		return NULL;

	return comp.backend->capture_thumb(cw, max_w, max_h);
}

/* -------------------------------------------------------------------------
 * comp_snapshot_pixmaps — acquire dedicated snapshot pixmaps for all
 * visible managed windows on selmon and fill UiPreviewEntry array.
 *
 * Returns a malloc'd array of *count_out entries on success; the caller
 * owns each entry's pixmap_xid and must free them via UI_MSG_PREVIEW_DONE.
 * Returns NULL (and sets *count_out = 0) if the compositor is inactive or
 * there are no visible clients.
 *
 * The caller is responsible for free()ing the returned array.
 * ---------------------------------------------------------------------- */

UiPreviewEntry *
comp_snapshot_pixmaps(unsigned int *count_out)
{
	UiPreviewEntry *entries;
	unsigned int    n, i;
	Client         *c;
	Monitor        *m;

	*count_out = 0;

	if (!comp.active || g_awm.selmon_num < 0)
		return NULL;

	/* Count visible managed clients on selmon */
	m = g_awm_selmon;
	n = 0;
	for (c = g_awm.clients_head; c; c = c->next)
		if (ISVISIBLE(c, m) && !c->ishidden)
			n++;
	if (n == 0)
		return NULL;

	entries = calloc(n, sizeof(UiPreviewEntry));
	if (!entries)
		return NULL;

	i = 0;
	for (c = g_awm.clients_head; c; c = c->next) {
		UiPreviewEntry *e;
		CompWin        *cw;
		xcb_pixmap_t    snap;

		if (!ISVISIBLE(c, m) || c->ishidden)
			continue;
		if (i >= n)
			break;

		e = &entries[i++];

		/* Window geometry */
		e->xwin     = (uint32_t) c->win;
		e->w        = (int32_t) c->w;
		e->h        = (int32_t) c->h;
		e->selected = (c == m->sel) ? 1 : 0;

		/* Title */
		strncpy(e->title, c->name, sizeof(e->title) - 1);
		e->title[sizeof(e->title) - 1] = '\0';

		/* icon_name: use WM_CLASS instance (res_name) if available */
		{
			xcb_get_property_cookie_t pck = xcb_get_property(g_plat.xc, 0,
			    c->win, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 0, 128);
			xcb_get_property_reply_t *pr =
			    xcb_get_property_reply(g_plat.xc, pck, NULL);
			if (pr && xcb_get_property_value_length(pr) > 0) {
				const char *val = (const char *) xcb_get_property_value(pr);
				int         len = xcb_get_property_value_length(pr);
				int         sl  = (int) strnlen(val, (size_t) len);
				if (sl > 0) {
					strncpy(e->icon_name, val, sizeof(e->icon_name) - 1);
					e->icon_name[sizeof(e->icon_name) - 1] = '\0';
				}
			}
			free(pr);
		}

		/* Depth from CompWin if available */
		cw = NULL;
		{
			CompWin *cw2;
			for (cw2 = comp.windows; cw2; cw2 = cw2->next) {
				if (cw2->client == c) {
					cw = cw2;
					break;
				}
			}
		}
		e->depth = cw ? (uint8_t) cw->depth : 24;

		/* Acquire a fresh snapshot pixmap for this window */
		snap = xcb_generate_id(g_plat.xc);
		{
			xcb_void_cookie_t    vck;
			xcb_generic_error_t *err;
			vck = xcb_composite_name_window_pixmap_checked(
			    g_plat.xc, (xcb_window_t) c->win, snap);
			xcb_flush(g_plat.xc);
			err = xcb_request_check(g_plat.xc, vck);
			if (err) {
				free(err);
				e->pixmap_xid = 0;
				continue;
			}
		}
		e->pixmap_xid = (uint32_t) snap;
	}

	/* Actual count may be lower if some NameWindowPixmap calls failed */
	*count_out = i;
	if (i == 0) {
		free(entries);
		return NULL;
	}
	return entries;
}

/* -------------------------------------------------------------------------
 * State accessors for wmstate — keeps compositor_backend.h internal.
 * ---------------------------------------------------------------------- */

int
compositor_is_active(void)
{
	return comp.active;
}

int
compositor_is_paused(void)
{
	return comp.paused;
}

uint32_t
compositor_paused_mask(void)
{
	return comp.paused_mask;
}

void
compositor_for_each_window(CompWinVisitor cb, void *ud)
{
	CompWin *cw;

	if (!comp.active)
		return;
	for (cw = comp.windows; cw; cw = cw->next)
		cb(cw->win, cw->redirected, cw->hidden, ud);
}

#endif /* COMPOSITOR */

/* Satisfy ISO C99: a translation unit must contain at least one declaration */
typedef int compositor_translation_unit_nonempty;
