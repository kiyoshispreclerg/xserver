/*
 * Copyright © 2014 Intel Corporation
 *
 * Permission to use, copy, modify, distribute, and sell this software and its
 * documentation for any purpose is hereby granted without fee, provided that
 * the above copyright notice appear in all copies and that both that copyright
 * notice and this permission notice appear in supporting documentation, and
 * that the name of the copyright holders not be used in advertising or
 * publicity pertaining to distribution of the software without specific,
 * written prior permission.  The copyright holders make no representations
 * about the suitability of this software for any purpose.  It is provided "as
 * is" without express or implied warranty.
 *
 * THE COPYRIGHT HOLDERS DISCLAIM ALL WARRANTIES WITH REGARD TO THIS SOFTWARE,
 * INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS, IN NO
 * EVENT SHALL THE COPYRIGHT HOLDERS BE LIABLE FOR ANY SPECIAL, INDIRECT OR
 * CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE,
 * DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER
 * TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR PERFORMANCE
 * OF THIS SOFTWARE.
 */

#include "dix-config.h"

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>

#include "include/present.h"

#include <xf86.h>
#include <xf86Crtc.h>
#include <xf86drm.h>
#include <xf86str.h>

#include "driver.h"
#include "drmmode_bo.h"
#include "drmmode_display.h"

#if 0
#define DebugPresent(x) ErrorF x
#else
#define DebugPresent(x)
#endif

struct ms_present_vblank_event {
    uint64_t        event_id;
    Bool            unflip;
};

static RRCrtcPtr
ms_present_get_crtc(WindowPtr window)
{
    return ms_randr_crtc_covering_drawable(&window->drawable);
}

static int
ms_present_get_ust_msc(RRCrtcPtr crtc, CARD64 *ust, CARD64 *msc)
{
    xf86CrtcPtr xf86_crtc = crtc->devPrivate;

    return ms_get_crtc_ust_msc(xf86_crtc, ust, msc);
}

/*
 * Changes the variable refresh state for every CRTC on the screen.
 */
void
ms_present_set_screen_vrr(ScrnInfoPtr scrn, Bool vrr_enabled)
{
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(scrn);
    xf86CrtcPtr crtc;
    int i;

    for (i = 0; i < config->num_crtc; i++) {
        crtc = config->crtc[i];
        drmmode_crtc_set_vrr(crtc, vrr_enabled);
    }
}

/*
 * Called when the queued vblank event has occurred
 */
static void
ms_present_vblank_handler(uint64_t msc, uint64_t usec, void *data)
{
    struct ms_present_vblank_event *event = data;

    DebugPresent(("\t\tmh %lld msc %llu\n",
                 (long long) event->event_id, (long long) msc));

    present_event_notify(event->event_id, usec, msc);
    free(event);
}

/*
 * Called when the queued vblank is aborted
 */
static void
ms_present_vblank_abort(void *data)
{
    struct ms_present_vblank_event *event = data;

    DebugPresent(("\t\tma %lld\n", (long long) event->event_id));

    free(event);
}

/*
 * Queue an event to report back to the Present extension when the specified
 * MSC has past
 */
static int
ms_present_queue_vblank(RRCrtcPtr crtc,
                        uint64_t event_id,
                        uint64_t msc)
{
    xf86CrtcPtr xf86_crtc = crtc->devPrivate;
    struct ms_present_vblank_event *event;
    uint32_t seq;

    event = calloc(1, sizeof(struct ms_present_vblank_event));
    if (!event)
        return BadAlloc;
    event->event_id = event_id;
    seq = ms_drm_queue_alloc(xf86_crtc, event,
                             ms_present_vblank_handler,
                             ms_present_vblank_abort);
    if (!seq) {
        free(event);
        return BadAlloc;
    }

    if (!ms_queue_vblank(xf86_crtc, MS_QUEUE_ABSOLUTE, msc, NULL, seq))
        return BadAlloc;

    DebugPresent(("\t\tmq %lld seq %u msc %llu\n",
                 (long long) event_id, seq, (long long) msc));
    return Success;
}

static Bool
ms_present_event_match(void *data, void *match_data)
{
    struct ms_present_vblank_event *event = data;
    uint64_t *match = match_data;

    return *match == event->event_id;
}

/*
 * Remove a pending vblank event from the DRM queue so that it is not reported
 * to the extension
 */
static void
ms_present_abort_vblank(RRCrtcPtr crtc, uint64_t event_id, uint64_t msc)
{
    ScreenPtr screen = crtc->pScreen;
    ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
#ifdef GLAMOR
    xf86CrtcPtr xf86_crtc = crtc->devPrivate;

    /* Check if this is a fake flip routed through TearFree and abort it */
    if (ms_tearfree_dri_abort(xf86_crtc, ms_present_event_match, &event_id))
        return;
#endif

    ms_drm_abort(scrn, ms_present_event_match, &event_id);
}

/*
 * Flush our batch buffer when requested by the Present extension.
 */
static void
ms_present_flush(WindowPtr window)
{
#ifdef GLAMOR
    ScreenPtr screen = window->drawable.pScreen;
    ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
    modesettingPtr ms = modesettingPTR(scrn);

    if (ms->drmmode.glamor)
        ms->glamor.block_handler(screen);
#endif
}

#ifdef GLAMOR
/*
 * Flush rendering for an explicitly synchronized copy. Returns a sync_file
 * fd that signals when it completes, or -1 once it has completed.
 */
static int
ms_present_flush_fenced(WindowPtr window)
{
    ScreenPtr screen = window->drawable.pScreen;
    ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
    modesettingPtr ms = modesettingPTR(scrn);
    int fd = -1;

    if (!ms->drmmode.glamor)
        return -1;

    if (ms->glamor.egl_flush_fence_fd)
        fd = ms->glamor.egl_flush_fence_fd(screen);
    if (fd < 0)
        glamor_finish(screen);

    return fd;
}
#endif

#ifdef GLAMOR

/**
 * Callback for the DRM event queue when a flip has completed on all pipes
 *
 * Notify the extension code
 */
static void
ms_present_flip_handler(modesettingPtr ms, uint64_t msc,
                        uint64_t ust, void *data)
{
    struct ms_present_vblank_event *event = data;

    DebugPresent(("\t\tms:fc %lld msc %llu ust %llu\n",
                  (long long) event->event_id,
                  (long long) msc, (long long) ust));

    if (event->unflip)
        ms->drmmode.present_flipping = FALSE;

    ms_present_vblank_handler(msc, ust, event);
}

/*
 * Callback for the DRM queue abort code.  A flip has been aborted.
 */
static void
ms_present_flip_abort(modesettingPtr ms, void *data)
{
    struct ms_present_vblank_event *event = data;

    DebugPresent(("\t\tms:fa %lld\n", (long long) event->event_id));

    free(event);
}

/*
 * A per-CRTC flip presents a buffer covering exactly one CRTC rather than the
 * whole screen. We detect that by the pixmap being a different size than the
 * screen pixmap (for a single-CRTC-== -screen setup they match and the
 * whole-screen path is used, which is correct).
 */
static Bool
ms_flip_is_per_crtc(ScreenPtr screen, PixmapPtr pixmap)
{
    PixmapPtr screen_pixmap = screen->GetScreenPixmap(screen);

    return pixmap->drawable.width != screen_pixmap->drawable.width ||
           pixmap->drawable.height != screen_pixmap->drawable.height;
}

/*
 * Test to see if page flipping is possible on the target crtc
 *
 * We ignore sw-cursors when *disabling* flipping, we may very well be
 * returning to scanning out the normal framebuffer *because* we just
 * switched to sw-cursor mode and check_flip just failed because of that.
 */
static Bool
ms_present_check_unflip(RRCrtcPtr crtc,
                        WindowPtr window,
                        PixmapPtr pixmap,
                        Bool sync_flip,
                        PresentFlipReason *reason)
{
    ScreenPtr screen = window->drawable.pScreen;
    ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
    modesettingPtr ms = modesettingPTR(scrn);
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(scrn);
    int num_crtcs_on = 0;
    int i;
    struct gbm_bo *gbm;
    /* A per-CRTC flip touches only its target CRTC; a whole-screen flip (or an
     * unflip check, crtc == NULL) touches every CRTC through the shared fb. */
    Bool per_crtc = crtc && ms_flip_is_per_crtc(screen, pixmap);
    xf86CrtcPtr target = crtc ? crtc->devPrivate : NULL;

    if (!ms->drmmode.pageflip)
        return FALSE;

    if (ms->drmmode.dri2_flipping)
        return FALSE;

    if (!scrn->vtSema)
        return FALSE;

    for (i = 0; i < config->num_crtc; i++) {
        /* Don't page-flip a rotated CRTC (it scans out of a rotation shadow BO,
         * or of TearFree buffers rendered through its transform, not the flip
         * fb). For a per-CRTC flip only the target CRTC matters -- a rotated
         * *other* CRTC is untouched, so it must not veto the flip. For a
         * whole-screen flip every CRTC shares the fb, so any rotated one does. */
        if (drmmode_crtc_is_transformed(config->crtc[i]) &&
            (!per_crtc || config->crtc[i] == target))
            return FALSE;

        if (xf86_crtc_on(config->crtc[i]))
            num_crtcs_on++;
    }

    /* We can't do pageflipping if all the CRTCs are off. */
    if (num_crtcs_on == 0)
        return FALSE;

    /*
     * Check stride, can't change that reliably on flip on some drivers, unless
     * the kms driver is atomic_modeset_capable. A per-CRTC flip switches to a
     * framebuffer of the CRTC's own size (a different stride than the shared
     * screen framebuffer by design), which is only reliable under atomic KMS.
     */
    if (!ms->atomic_modeset_capable) {
        if (ms_flip_is_per_crtc(screen, pixmap))
            return FALSE;
        if (pixmap->devKind != drmmode_bo_get_stride(ms->drmmode.front_bo))
            return FALSE;
    }

    if (!ms->drmmode.glamor)
        return FALSE;

#ifdef GBM_BO_WITH_MODIFIERS
    /* Check if buffer format/modifier is supported by all active CRTCs */
    gbm = ms->glamor.gbm_bo_from_pixmap(screen, pixmap);
    if (gbm) {
        uint32_t format;
        uint64_t modifier;

        format = gbm_bo_get_format(gbm);
        modifier = gbm_bo_get_modifier(gbm);
        gbm_bo_destroy(gbm);

        if (!drmmode_is_format_supported(scrn, format, modifier, !sync_flip)) {
            if (reason)
                *reason = PRESENT_FLIP_REASON_BUFFER_FORMAT;
            return FALSE;
        }
    }
#endif

    /* Make sure there's a bo we can get to */
    /* XXX: actually do this.  also...is it sufficient?
     * if (!glamor_get_pixmap_private(pixmap))
     *     return FALSE;
     */

    return TRUE;
}

static Bool
ms_present_check_flip(RRCrtcPtr crtc,
                      WindowPtr window,
                      PixmapPtr pixmap,
                      Bool sync_flip,
                      PresentFlipReason *reason)
{
    ScreenPtr screen = window->drawable.pScreen;
    ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
    modesettingPtr ms = modesettingPTR(scrn);
    Bool async_flip = !sync_flip;
    Bool per_crtc = crtc && ms_flip_is_per_crtc(screen, pixmap);
    int target_x = 0, target_y = 0;

    if (reason)
        *reason = PRESENT_FLIP_REASON_UNKNOWN;

    if (ms->drmmode.sprites_visible > 0)
        goto no_flip;

    if (ms->drmmode.pending_modeset)
        goto no_flip;

    /* Per-CRTC flips are opt-in per CRTC (Option "PerCRTCFlip" and the
     * per-output "PerCRTCFlip" RandR property), and stay off for the session
     * once the kernel refused one (see ms_do_pageflip_crtc).
     *
     * Return directly instead of going through no_flip: this skips
     * ms_present_check_unflip(), so the pixmap is unverified and must not be
     * reported as a TearFree flip (see the geometry check below). */
    if (per_crtc && (ms->drmmode.per_crtc_flip_failed ||
                     !drmmode_crtc_per_crtc_flip_wanted(crtc->devPrivate)))
        return FALSE;

    /* A CRTC with a rotation or a transform (xrandr --scale/--scale-from)
     * scans out of a shadow or of TearFree buffers rendered through the
     * transform, so a per-CRTC flip can never land on it. Bail out the same
     * direct way: through no_flip, a CRTC-sized window there would be
     * reported as a TearFree flip, and those fake flips were seen to never
     * complete on such a CRTC, wedging GLX clients (one frame per VT
     * switch). A plain copy completed at the next vblank is what every
     * other window on that CRTC already gets. */
    if (per_crtc && drmmode_crtc_is_transformed(crtc->devPrivate))
        return FALSE;

    /**
     * Does the window match the pixmap exactly?
     *
     * We need to check here too, despite also
     * checking in the generic present check_flip,
     * because we need to be able to give info
     * about tearfree, even if we can't flip.
     *
     * A whole-screen flip covers the root from (0,0); a per-CRTC flip covers
     * exactly the target CRTC, so the window sits at that CRTC's origin.
     *
     * See: https://github.com/X11Libre/xserver/issues/1812
     * See: https://github.com/X11Libre/xserver/issues/1754
     */
    if (per_crtc) {
        xf86CrtcPtr xf86_crtc = crtc->devPrivate;
        target_x = xf86_crtc->bounds.x1;
        target_y = xf86_crtc->bounds.y1;
    }
    /* A per-CRTC flip reads a standalone CRTC-sized buffer from its own origin,
     * so pixmap->screen_x/y don't track the window position and aren't compared. */
    if (window->drawable.x != target_x || window->drawable.y != target_y ||
        (!per_crtc && (window->drawable.x != pixmap->screen_x ||
                       window->drawable.y != pixmap->screen_y)) ||
        window->drawable.width != pixmap->drawable.width ||
        window->drawable.height != pixmap->drawable.height) {
        /*
         * This skips ms_present_check_unflip(), so the pixmap itself is
         * unverified: don't claim a TearFree flip for it below
         */
        return FALSE;
    }

    if (!ms_present_check_unflip(crtc, window, pixmap, sync_flip, reason)) {
        if (reason && *reason == PRESENT_FLIP_REASON_BUFFER_FORMAT)
            ms_window_update_async_flip(window, async_flip);
        goto no_flip;
    }

    ms_window_update_async_flip(window, async_flip);

    /*
     * Force a format renegotiation when switching between sync and async,
     * otherwise we may end up with a working but suboptimal modifier.
     */
    if (reason && async_flip != ms_window_has_async_flip_modifiers(window)) {
        *reason = PRESENT_FLIP_REASON_BUFFER_FORMAT;
        goto no_flip;
    }

    ms->flip_window = window;
    if (crtc) {
        xf86CrtcPtr xf86_crtc = crtc->devPrivate;
        drmmode_crtc_private_ptr drmmode_crtc = xf86_crtc->driver_private;
        drmmode_crtc->present_flip_window = window;
    }

    return TRUE;

no_flip:
    /* Export some info about TearFree if Present can't flip anyway */
    if (reason && *reason == PRESENT_FLIP_REASON_UNKNOWN) {
        xf86CrtcPtr xf86_crtc = crtc->devPrivate;
        drmmode_crtc_private_ptr drmmode_crtc = xf86_crtc->driver_private;
        drmmode_tearfree_ptr trf = &drmmode_crtc->tearfree;

        if (ms_tearfree_is_active_on_crtc(xf86_crtc)) {
            if (trf->flip_seq)
                /* The driver has a TearFree flip pending */
                *reason = PRESENT_FLIP_REASON_DRIVER_TEARFREE_FLIPPING;
            else
                /* The driver uses TearFree flips and there's no flip pending */
                *reason = PRESENT_FLIP_REASON_DRIVER_TEARFREE;
        }
    }
    return FALSE;
}

/*
 * Queue a flip on 'crtc' to 'pixmap' at 'target_msc'. If 'sync_flip' is true,
 * then wait for vblank. Otherwise, flip immediately
 */
static Bool
ms_present_flip(RRCrtcPtr crtc,
                uint64_t event_id,
                uint64_t target_msc,
                PixmapPtr pixmap,
                Bool sync_flip)
{
    ScreenPtr screen = crtc->pScreen;
    ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
    modesettingPtr ms = modesettingPTR(scrn);
    xf86CrtcPtr xf86_crtc = crtc->devPrivate;
    drmmode_crtc_private_ptr drmmode_crtc = xf86_crtc->driver_private;
    WindowPtr flip_window = drmmode_crtc->present_flip_window;
    Bool ret;
    struct ms_present_vblank_event *event;

    /* A NULL pixmap means this is a fake flip to be routed through TearFree.
     * Use this CRTC's own flip window (set by ms_present_check_flip) rather than
     * a global, so concurrent per-CRTC flips don't clobber each other. */
    if (pixmap &&
        (!flip_window ||
         !ms_present_check_flip(crtc, flip_window, pixmap, sync_flip, NULL)))
        return FALSE;

    event = calloc(1, sizeof(struct ms_present_vblank_event));
    if (!event)
        return FALSE;

    DebugPresent(("\t\tms:pf %lld msc %llu\n",
                  (long long) event_id, (long long) target_msc));

    event->event_id = event_id;
    event->unflip = FALSE;

    /* Register the fake flip (indicated by a NULL pixmap) with TearFree */
    if (!pixmap)
        return ms_do_pageflip(screen, NULL, event, xf86_crtc, FALSE,
                              ms_present_flip_handler, ms_present_flip_abort,
                              "Present-TearFree-flip");

    /* A per-CRTC flip presents a CRTC-sized buffer to this one CRTC only,
     * leaving the other CRTCs untouched. A whole-screen flip presents a
     * screen-sized buffer to every CRTC at once.
     *
     * Note: the global present_flipping (whole-screen ownership of scanout) is
     * deliberately not set here. Per-CRTC ownership is tracked per CRTC by
     * drmmode_crtc->present_flip_fb_id, so TearFree/dirty updates keep running
     * on the other CRTCs while this one is flipped. */
    if (ms_flip_is_per_crtc(screen, pixmap)) {
        return ms_do_pageflip_crtc(screen, pixmap, event, xf86_crtc, !sync_flip,
                                   ms_present_flip_handler, ms_present_flip_abort,
                                   "Present-flip-crtc");
    }

    /* A window can only flip if it covers the entire X screen.
     * Only one window can flip at a time.
     *
     * If the window also has the variable refresh property then
     * variable refresh supported can be enabled on every CRTC.
     */
    if (ms->vrr_support && ms->is_connector_vrr_capable &&
          ms_window_has_variable_refresh(ms, flip_window)) {
        ms_present_set_screen_vrr(scrn, TRUE);
    }

    ret = ms_do_pageflip(screen, pixmap, event, xf86_crtc, !sync_flip,
                         ms_present_flip_handler, ms_present_flip_abort,
                         "Present-flip");
    if (ret)
        ms->drmmode.present_flipping = TRUE;

    return ret;
}

/*
 * Queue a flip back to the normal frame buffer
 */
static void
ms_present_unflip(ScreenPtr screen, uint64_t event_id)
{
    ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
    modesettingPtr ms = modesettingPTR(scrn);
    PixmapPtr pixmap = screen->GetScreenPixmap(screen);
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(scrn);
    int i;

    ms_present_set_screen_vrr(scrn, FALSE);

    if (ms_present_check_unflip(NULL, screen->root, pixmap, TRUE, NULL)) {
        struct ms_present_vblank_event *event;

        event = calloc(1, sizeof(struct ms_present_vblank_event));
        if (!event)
            return;

        event->event_id = event_id;
        event->unflip = TRUE;

        if (ms_do_pageflip(screen, pixmap, event, NULL, FALSE,
                           ms_present_flip_handler, ms_present_flip_abort,
                           "Present-unflip")) {
            return;
        }
    }

    ms->drmmode.present_flipping = FALSE;

    for (i = 0; i < config->num_crtc; i++) {
        xf86CrtcPtr crtc = config->crtc[i];
        drmmode_crtc_private_ptr drmmode_crtc = crtc->driver_private;

        if (!crtc->enabled)
            continue;

        /* info->drmmode.fb_id still points to the FB for the last flipped BO.
         * Clear it, drmmode_set_mode_major will re-create it
         */
        if (drmmode_crtc->drmmode->fb_id) {
            drmModeRmFB(drmmode_crtc->drmmode->fd, drmmode_crtc->drmmode->fb_id);
            drmmode_crtc->drmmode->fb_id = 0;
        }

        if (drmmode_crtc->dpms_mode == DPMSModeOn)
            crtc->funcs->set_mode_major(crtc, &crtc->mode, crtc->rotation,
                                        crtc->x, crtc->y);
        else
            drmmode_crtc->need_modeset = TRUE;
    }

    present_event_notify(event_id, 0, 0);
}

/*
 * End a per-CRTC flip by flipping just 'crtc' back to its normal scanout,
 * leaving every other CRTC (and their independent flips, and rotated CRTCs)
 * untouched. Present calls this instead of the whole-screen ms_present_unflip()
 * for per-CRTC flips.
 */
static void
ms_present_unflip_crtc(ScreenPtr screen, RRCrtcPtr crtc, uint64_t event_id)
{
    xf86CrtcPtr xf86_crtc = crtc->devPrivate;
    struct ms_present_vblank_event *event;

    event = calloc(1, sizeof(*event));
    if (!event) {
        /* Can't track the unflip; notify now so Present doesn't wait forever. */
        present_event_notify(event_id, 0, 0);
        return;
    }
    event->event_id = event_id;
    event->unflip = TRUE;

    /* On failure ms_do_unflip_crtc() has freed the event; still notify Present
     * so the unflip completes (event_id is decoupled from the freed struct). */
    if (!ms_do_unflip_crtc(screen, event, xf86_crtc,
                           ms_present_flip_handler, ms_present_flip_abort,
                           "Present-unflip-crtc"))
        present_event_notify(event_id, 0, 0);
}
#endif

static const present_screen_info_rec ms_present_screen_info = {
    .version = PRESENT_SCREEN_INFO_VERSION,

    .get_crtc = ms_present_get_crtc,
    .get_ust_msc = ms_present_get_ust_msc,
    .queue_vblank = ms_present_queue_vblank,
    .abort_vblank = ms_present_abort_vblank,
    .flush = ms_present_flush,

    .capabilities = PresentCapabilityNone,
#ifdef GLAMOR
    .check_flip = NULL,
    .check_flip2 = ms_present_check_flip,
    .flip = ms_present_flip,
    .unflip = ms_present_unflip,
    .unflip_crtc = ms_present_unflip_crtc,
#endif
};

Bool
ms_present_screen_init(ScreenPtr screen)
{
    present_screen_info_rec info = ms_present_screen_info;
    ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
    modesettingPtr ms = modesettingPTR(scrn);
    uint64_t value;
    int ret;

#ifndef DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP
#define DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP 0x15
#endif

    ret = drmGetCap(ms->fd, ms->atomic_modeset ?
                            DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP :
                            DRM_CAP_ASYNC_PAGE_FLIP, &value);
    if (ret == 0 && value == 1) {
        info.capabilities |= PresentCapabilityAsync;
        ms->drmmode.can_async_flip = TRUE;
        xf86DrvMsg(screen->myNum, X_INFO, "Async flip capable\n");
    }

    /* Per-CRTC page flips switch a CRTC to a framebuffer of its own size (a
     * different stride than the shared screen framebuffer), which is only
     * reliable under atomic KMS. The capability itself is static; whether a
     * given CRTC actually takes them is decided at flip time from Option
     * "PerCRTCFlip" (off by default) and the per-output "PerCRTCFlip" RandR
     * property, in ms_present_check_flip() and get_drawable_modifiers(). When
     * no CRTC wants them the whole-screen flip path is used, exactly as
     * before. */
#ifdef GLAMOR
    if (ms->atomic_modeset_capable) {
        info.capable_flip_crtc = TRUE;
        xf86DrvMsg(screen->myNum, X_INFO, "Per-CRTC page flip %s by default "
                   "(Option \"PerCRTCFlip\"; per-output property PerCRTCFlip)\n",
                   ms->drmmode.per_crtc_flip ? "enabled" : "disabled");
    } else
#endif
    if (ms->drmmode.per_crtc_flip) {
        xf86DrvMsg(screen->myNum, X_WARNING,
                   "Per-CRTC page flip requested but needs an atomic-capable "
                   "driver; using whole-screen flips\n");
    }

    /* Without kernel vblank every Present request would fail to queue and run
     * immediately, leaving clients unthrottled. Don't offer a CRTC, so Present
     * falls back to its own 60Hz timer, the way a DDX without vblank gets
     * throttled. */
    if (!ms_probe_kernel_vblank(screen)) {
        xf86DrvMsg(screen->myNum, X_INFO, "Kernel driver has no vblank "
                   "support; Present will use a 60Hz software timer\n");
        info.get_crtc = NULL;
    }

#if defined(GLAMOR) && defined(DRI3)
    {
        const char *reason = NULL;

        if (!ms->drmmode.glamor)
            reason = "no glamor";
        else if (!ms->glamor.egl_flush_fence_fd || !ms->glamor.egl_syncobj_supported)
            reason = "glamor too old";
        else if (!ms->glamor.egl_syncobj_supported(screen))
            reason = "no DRI3 sync objects";

        if (reason) {
            xf86DrvMsg(scrn->scrnIndex, X_INFO,
                       "Present explicit sync: disabled (%s)\n", reason);
        } else {
            info.capabilities |= PresentCapabilitySyncobj;
            xf86DrvMsg(scrn->scrnIndex, X_INFO, "Present explicit sync: enabled\n");
        }
    }
#endif

    if (!present_screen_init(screen, &info))
        return FALSE;

#ifdef GLAMOR
    present_screen_set_flush_fenced(screen, ms_present_flush_fenced);
#endif

    return TRUE;
}
