/* compositor_none.c — no-op compositor backend for non-X11 builds
 *
 * Every component sits behind a retargetable backend: this file is the
 * "none" implementation of the compositor public API (compositor.h),
 * compiled instead of compositor.c/compositor_egl.c/
 * compositor_xrender.c when BACKEND != X11.  Core WM code calls the
 * same compositor_*() functions on every backend; here they all no-op
 * and the WM runs uncomposited (direct rendering, no thumbnails).
 * A future Wayland compositor plugs in behind this same API.
 *
 * Compile-time guard: the entire file is dead code unless -DCOMPOSITOR
 * (defined for every backend in config.mk; only the implementation
 * differs).
 */

#ifdef COMPOSITOR

#include "awm.h" /* Client typedef + XCB types via platform.h */
#include "compositor.h"
#include "compositor_backend.h"

/* Shared state (defined here instead of compositor.c): zero-initialised,
 * so comp.active == 0 at all times, exactly like a failed init. */
CompShared comp;

int
compositor_init(GMainContext *ctx)
{
	(void) ctx;
	return -1; /* caller logs "running without compositing" */
}

void
compositor_cleanup(void)
{
}

void
compositor_add_window(Client *c)
{
	(void) c;
}

void
compositor_remove_window(Client *c)
{
	(void) c;
}

void
compositor_configure_window(Client *c, int actual_bw)
{
	(void) c;
	(void) actual_bw;
}

void
compositor_bypass_window(Client *c, int bypass)
{
	(void) c;
	(void) bypass;
}

void
compositor_defer_fullscreen_bypass(Client *c)
{
	(void) c;
}

void
compositor_set_opacity(Client *c, unsigned long raw)
{
	(void) c;
	(void) raw;
}

void
compositor_handle_event(xcb_generic_event_t *ev)
{
	(void) ev;
}

void
compositor_damage_all(void)
{
}

void
compositor_focus_window(Client *c)
{
	(void) c;
}

void
compositor_raise_overlay(void)
{
}

void
compositor_raise_client(Client *c)
{
	(void) c;
}

void
compositor_xrender_errors(int *req_base, int *err_base)
{
	*req_base = -1;
	*err_base = -1;
}

void
compositor_damage_errors(int *req_base, int *err_base)
{
	*req_base = 0;
	*err_base = 0;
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
	*req_base = 0;
}

void
compositor_repaint_now(void)
{
}

void
compositor_set_hidden(Client *c, int hidden)
{
	(void) c;
	(void) hidden;
}

void
compositor_check_unredirect(void)
{
}

void
compositor_notify_screen_resize(void)
{
}

cairo_surface_t *
comp_capture_thumb(Client *c, int max_w, int max_h)
{
	(void) c;
	(void) max_w;
	(void) max_h;
	return NULL;
}

UiPreviewEntry *
comp_snapshot_pixmaps(unsigned int *count_out)
{
	if (count_out)
		*count_out = 0;
	return NULL;
}

int
compositor_is_active(void)
{
	return 0;
}

int
compositor_is_paused(void)
{
	return 0;
}

uint32_t
compositor_paused_mask(void)
{
	return 0;
}

void
compositor_for_each_window(CompWinVisitor cb, void *ud)
{
	(void) cb;
	(void) ud;
}

#endif /* COMPOSITOR */
