/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 SpaghettiFork
 */

#ifdef HAVE_DIX_CONFIG_H
#include <dix-config.h>
#endif

#include <X11/Xatom.h>
#include <X11/extensions/composite.h>
#include <X11/extensions/shapeconst.h>

#ifdef COMPOSITX_ENABLE_DEBUG
#include <X11/fonts/fontstruct.h>
#endif

#include "compositeext.h"
#include "damage.h"
#include "dixstruct.h"
#include "extnsionst.h"
#include "gcstruct.h"
#include "globals.h"
#include "os.h"
#include "picturestr.h"
#include "propertyst.h"
#include "selection.h"
#include "shadow.h"
#include "windowstr.h"
#include "xf86Module.h"
#include "xf86Opt.h"

#ifdef PANORAMIX
#include "panoramiXsrv.h"
#endif

/* Retry a frame if an intermediate allocation fails. */
#define COMPOSITX_RETRY_DELAY 100
#ifdef COMPOSITX_ENABLE_DEBUG
#define COMPOSITX_DEBUG_FLASH_MS 120
#define COMPOSITX_DEBUG_REPORT_US 1000000
#define COMPOSITX_DEBUG_HUD_MARGIN 8
#define COMPOSITX_DEBUG_HUD_LENGTH 96
#define COMPOSITX_DEBUG_GRAPH_SAMPLES 60
#define COMPOSITX_DEBUG_GRAPH_WIDTH 320
#define COMPOSITX_DEBUG_GRAPH_HEIGHT 48
#define COMPOSITX_DEBUG_GRAPH_MIN_US 1000
#endif

typedef struct {
    CloseScreenProcPtr CloseScreen;
    ChangeWindowAttributesProcPtr ChangeWindowAttributes;
    ClipNotifyProcPtr ClipNotify;
    PositionWindowProcPtr PositionWindow;
    RestackWindowProcPtr RestackWindow;
    UnrealizeWindowProcPtr UnrealizeWindow;

    Atom selection;
    Window overlay;
    XID overlayResource;
    Bool dirty;
    PicturePtr frame;
    CompositXShadowRec shadow;

#ifdef COMPOSITX_ENABLE_DEBUG
    RegionRec debugDamage;
    Bool debugFullDamage;
    Bool debugFlashing;
    CARD32 debugFlashStart;
    CARD64 debugReportStart;
    CARD64 debugRepaintTime;
    unsigned int debugFrames;
    double debugDamagedPercent;
    GCPtr debugHUDGC;
    PicturePtr debugHUDPicture;
    Bool debugHUDDirty;
    char debugHUD[COMPOSITX_DEBUG_HUD_LENGTH];
    CARD64 debugRepaintHistory[COMPOSITX_DEBUG_GRAPH_SAMPLES];
    unsigned int debugHistoryNext;
    unsigned int debugHistoryCount;
#endif
} CompositXScreenRec, *CompositXScreenPtr;

typedef struct {
    DamagePtr damage;
    PictFormatPtr format;
    CARD32 opacity;
    Bool shadow;
    Bool culled;
} CompositXWindowRec, *CompositXWindowPtr;

static DevPrivateKeyRec compositXScreenKey;
static DevPrivateKeyRec compositXWindowKey;
static Bool compositXStarting;
#ifdef COMPOSITX_ENABLE_DEBUG
enum CompositXDebugMode {
    CompositXDebugDisabled = 0,
    CompositXDebugVisual = 1 << 0,
    CompositXDebugLogged = 1 << 1,
    CompositXDebugDamage = 1 << 2,
    CompositXDebugMetrics = CompositXDebugVisual | CompositXDebugLogged,
    CompositXDebugAll = CompositXDebugMetrics | CompositXDebugDamage,
};

static int compositXDebug;
#endif
static Bool compositXShadows;
static Atom compositXManager;
static Atom compositXOpacity;
static Atom compositXShadow;
static Atom compositXWindowType;
static Atom compositXNormalType;
static Atom compositXWMState;

#define GetCompositXScreen(s) \
    ((CompositXScreenPtr) dixLookupPrivate(&(s)->devPrivates, &compositXScreenKey))

#define GetCompositXWindow(w) \
    ((CompositXWindowPtr) dixLookupPrivate(&(w)->devPrivates, &compositXWindowKey))

#define Wrap(priv, screen, hook, callback) do { \
    (priv)->hook = (screen)->hook;              \
    (screen)->hook = (callback);                \
} while (0)

#define Unwrap(priv, screen, hook) ((screen)->hook = (priv)->hook)

static void
compositXInvalidate(CompositXScreenPtr cs)
{
    cs->dirty = TRUE;
#ifdef COMPOSITX_ENABLE_DEBUG
    if (compositXDebug)
        cs->debugFullDamage = TRUE;
#endif
}

static void
compositXDamageReport(DamagePtr damage, RegionPtr region, void *closure)
{
    WindowPtr window = closure;
    CompositXScreenPtr cs = GetCompositXScreen(window->drawable.pScreen);

    cs->dirty = TRUE;
#ifdef COMPOSITX_ENABLE_DEBUG
    if (compositXDebug && !cs->debugFullDamage) {
        RegionRec screenDamage;

        RegionNull(&screenDamage);
        if (RegionCopy(&screenDamage, region)) {
            RegionTranslate(&screenDamage, window->drawable.x,
                            window->drawable.y);
            if (!RegionUnion(&cs->debugDamage, &cs->debugDamage, &screenDamage))
                cs->debugFullDamage = TRUE;
        }
        else
            cs->debugFullDamage = TRUE;

        RegionUninit(&screenDamage);
    }
#endif
    DamageEmpty(damage);
}

static void
compositXDamageDestroy(DamagePtr damage, void *closure)
{
    WindowPtr window = closure;

    GetCompositXWindow(window)->damage = NULL;
}

#ifdef COMPOSITX_ENABLE_DEBUG
static void
compositXFreeDebugHUD(CompositXScreenPtr cs)
{
    if (cs->debugHUDGC) {
        FreeGC(cs->debugHUDGC, None);
        cs->debugHUDGC = NULL;
    }
    if (cs->debugHUDPicture) {
        FreePicture(cs->debugHUDPicture, None);
        cs->debugHUDPicture = NULL;
    }
}
#endif

static Bool
compositXCloseScreen(ScreenPtr screen)
{
    CompositXScreenPtr cs = GetCompositXScreen(screen);

    if (cs->frame)
        FreePicture(cs->frame, None);

#ifdef COMPOSITX_ENABLE_DEBUG
    if (compositXDebug)
        RegionUninit(&cs->debugDamage);
    compositXFreeDebugHUD(cs);
#endif

    if (compositXShadows)
        compositXShadowFini(&cs->shadow);

    Unwrap(cs, screen, CloseScreen);
    Unwrap(cs, screen, ChangeWindowAttributes);
    Unwrap(cs, screen, ClipNotify);
    Unwrap(cs, screen, PositionWindow);
    Unwrap(cs, screen, RestackWindow);
    Unwrap(cs, screen, UnrealizeWindow);
    return (*screen->CloseScreen) (screen);
}

static Bool
compositXChangeWindowAttributes(WindowPtr window, unsigned long mask)
{
    ScreenPtr screen = window->drawable.pScreen;
    CompositXScreenPtr cs = GetCompositXScreen(screen);
    Bool ret;

    Unwrap(cs, screen, ChangeWindowAttributes);
    ret = (*screen->ChangeWindowAttributes) (window, mask);
    Wrap(cs, screen, ChangeWindowAttributes, compositXChangeWindowAttributes);

    if (window == screen->root && (mask & (CWBackPixel | CWBackPixmap)))
        compositXInvalidate(cs);
    return ret;
}

static void
compositXClipNotify(WindowPtr window, int dx, int dy)
{
    ScreenPtr screen = window->drawable.pScreen;
    CompositXScreenPtr cs = GetCompositXScreen(screen);

    if (cs->ClipNotify) {
        Unwrap(cs, screen, ClipNotify);
        (*screen->ClipNotify) (window, dx, dy);
        Wrap(cs, screen, ClipNotify, compositXClipNotify);
    }

    if (window->parent == screen->root)
        compositXInvalidate(cs);
}

static Bool
compositXPositionWindow(WindowPtr window, int x, int y)
{
    ScreenPtr screen = window->drawable.pScreen;
    CompositXScreenPtr cs = GetCompositXScreen(screen);
    Bool ret;

    Unwrap(cs, screen, PositionWindow);
    ret = (*screen->PositionWindow) (window, x, y);
    Wrap(cs, screen, PositionWindow, compositXPositionWindow);

    if (window == screen->root || window->parent == screen->root)
        compositXInvalidate(cs);
    return ret;
}

static void
compositXRestackWindow(WindowPtr window, WindowPtr oldNext)
{
    ScreenPtr screen = window->drawable.pScreen;
    CompositXScreenPtr cs = GetCompositXScreen(screen);

    if (cs->RestackWindow) {
        Unwrap(cs, screen, RestackWindow);
        (*screen->RestackWindow) (window, oldNext);
        Wrap(cs, screen, RestackWindow, compositXRestackWindow);
    }

    if (window->parent == screen->root)
        compositXInvalidate(cs);
}

static Bool
compositXUnrealizeWindow(WindowPtr window)
{
    ScreenPtr screen = window->drawable.pScreen;
    CompositXScreenPtr cs = GetCompositXScreen(screen);
    DamagePtr damage = GetCompositXWindow(window)->damage;
    Bool ret;

    /* Unregister before Composite switches the window back to its parent's pixmap. */
    if (damage)
        DamageDestroy(damage);

    Unwrap(cs, screen, UnrealizeWindow);
    ret = (*screen->UnrealizeWindow) (window);
    Wrap(cs, screen, UnrealizeWindow, compositXUnrealizeWindow);

    if (window->parent == screen->root)
        compositXInvalidate(cs);
    return ret;
}

static void
compositXStop(ScreenPtr screen, WindowPtr overlay)
{
    CompositXScreenPtr cs = GetCompositXScreen(screen);
    WindowPtr root = screen->root;

    cs->overlay = None;
    for (WindowPtr window = root->firstChild; window; window = window->nextSib) {
        DamagePtr damage = GetCompositXWindow(window)->damage;

        if (damage)
            DamageDestroy(damage);
    }

    if (overlay)
        overlay->unhittable = FALSE;
    FreeResource(cs->overlayResource, X11_RESTYPE_NONE);
    compUnredirectSubwindows(serverClient, root, CompositeRedirectManual);
    if (compositXShadows)
        compositXShadowFini(&cs->shadow);

    if (cs->frame) {
        FreePicture(cs->frame, None);
        cs->frame = NULL;
    }
#ifdef COMPOSITX_ENABLE_DEBUG
    compositXFreeDebugHUD(cs);
#endif
}

static void
compositXSelectionChanged(CallbackListPtr *callbacks, void *closure,
                          void *data)
{
    SelectionInfoRec *info = data;

    if (info->kind != SelectionSetOwner || info->client == serverClient)
        return;

    for (int i = 0; i < screenInfo.numScreens; i++) {
        ScreenPtr pScreen = screenInfo.screens[i];
        CompositXScreenPtr cs = GetCompositXScreen(pScreen);

        if (cs->overlay && cs->selection == info->selection->selection) {
            WindowPtr overlay;

            dixLookupWindow(&overlay, cs->overlay, serverClient, DixGetAttrAccess);
            compositXStop(pScreen, overlay);
        }
    }
}

static void
compositXPropertyChanged(CallbackListPtr *callbacks, void *closure,
                         void *data)
{
    PropertyStateRec *info = data;
    WindowPtr window = info->win;
    ScreenPtr screen = window->drawable.pScreen;

    Atom atom = info->prop->propertyName;

    if (!window->viewable || !window->parent)
        return;

    if ((atom == compositXOpacity && window->parent == screen->root) ||
        (compositXShadows && (atom == compositXShadow ||
                              atom == compositXWindowType ||
                              atom == compositXWMState)))
        compositXInvalidate(GetCompositXScreen(screen));
}

static Bool
compositXStart(ScreenPtr pScreen)
{
    CompositXScreenPtr cs = GetCompositXScreen(pScreen);
    Selection *selection;
    WindowPtr overlay;
    RegionPtr input;
    char name[sizeof("_NET_WM_CM_S") + 3 * sizeof(int)];
    int len;

    len = snprintf(name, sizeof(name), "_NET_WM_CM_S%d", pScreen->myNum);
    cs->selection = MakeAtom(name, len, TRUE);
    if (!cs->selection)
        return FALSE;
    if (dixLookupSelection(&selection, cs->selection, serverClient,
                           DixGetAttrAccess) == Success && selection->window)
        return FALSE;

    if (CompositeAcquireOverlayWindow(pScreen, serverClient, &overlay,
                                      &cs->overlayResource) != Success)
        return FALSE;

    if (!PictureWindowFormat(overlay) || !MakeWindowOptional(overlay))
        goto fail_overlay;
    input = RegionCreate(NULL, 0);
    if (RegionBroken(input)) {
        RegionDestroy(input);
        goto fail_overlay;
    }

    if (compRedirectSubwindows(serverClient, pScreen->root,
                               CompositeRedirectManual) != Success)
        goto fail_redirect;

    UpdateCurrentTimeIf();
    if (dixSetSelectionOwner(serverClient, cs->selection,
                             overlay->drawable.id, currentTime) != Success) {
        compUnredirectSubwindows(serverClient, pScreen->root,
                                 CompositeRedirectManual);
        goto fail_redirect;
    }

    if (wInputShape(overlay))
        RegionDestroy(wInputShape(overlay));
    overlay->optional->inputShape = input;
    overlay->unhittable = TRUE;
    (*pScreen->SetShape) (overlay, ShapeInput);
    SendShapeNotify(overlay, ShapeInput);
    cs->overlay = overlay->drawable.id;
#ifdef COMPOSITX_ENABLE_DEBUG
    if (compositXDebug) {
        RegionNull(&cs->debugDamage);
        if (compositXDebug & CompositXDebugMetrics)
            cs->debugReportStart = GetTimeInMicros();
        if (compositXDebug & CompositXDebugVisual)
            snprintf(cs->debugHUD, sizeof(cs->debugHUD), "Collecting repaint metrics");
    }
#endif
    if (compositXShadows && !compositXShadowInit(&cs->shadow))
        LogMessage(X_WARNING, "compositX: could not initialize shadows on screen %d\n",
                   pScreen->myNum);

    compositXInvalidate(cs);

    Wrap(cs, pScreen, CloseScreen, compositXCloseScreen);
    Wrap(cs, pScreen, ChangeWindowAttributes, compositXChangeWindowAttributes);
    Wrap(cs, pScreen, ClipNotify, compositXClipNotify);
    Wrap(cs, pScreen, PositionWindow, compositXPositionWindow);
    Wrap(cs, pScreen, RestackWindow, compositXRestackWindow);
    Wrap(cs, pScreen, UnrealizeWindow, compositXUnrealizeWindow);

    xEvent event = {
        .u.clientMessage.window = pScreen->root->drawable.id,
        .u.clientMessage.u.l.type = compositXManager,
        .u.clientMessage.u.l.longs0 = currentTime.milliseconds,
        .u.clientMessage.u.l.longs1 = cs->selection,
        .u.clientMessage.u.l.longs2 = overlay->drawable.id
    };

    event.u.u.type = ClientMessage;
    event.u.u.detail = 32;
    DeliverEventsToWindow(NULL, pScreen->root, &event, 1,
                          StructureNotifyMask, NULL);
    return TRUE;

fail_redirect:
    RegionDestroy(input);
fail_overlay:
    FreeResource(cs->overlayResource, X11_RESTYPE_NONE);
    return FALSE;
}

static Bool
compositXPaintBackground(WindowPtr root, DrawablePtr drawable)
{
    GCPtr gc = GetScratchGC(drawable->depth, drawable->pScreen);
    xRectangle rect = { 0, 0, drawable->width, drawable->height };
    ChangeGCVal values[2];
    Mask mask;
    int status;

    if (!gc)
        return FALSE;

    if (root->backgroundState == BackgroundPixmap) {
        values[0].val = FillTiled;
        values[1].ptr = root->background.pixmap;
        mask = GCFillStyle | GCTile;
    }
    else {
        values[0].val = root->backgroundState == BackgroundPixel ?
            root->background.pixel : drawable->pScreen->blackPixel;
        values[1].val = FillSolid;
        mask = GCForeground | GCFillStyle;
    }

    status = ChangeGC(serverClient, gc, mask, values);
    if (status == Success) {
        ValidateGC(drawable, gc);
        (*gc->ops->PolyFillRect) (drawable, gc, 1, &rect);
    }
    FreeScratchGC(gc);
    return status == Success;
}

static CARD32
compositXCardinal(WindowPtr window, Atom atom, CARD32 value)
{
    PropertyPtr property;

    if (dixLookupProperty(&property, window, atom, serverClient,
                          DixReadAccess) == Success &&
        property->type == XA_CARDINAL && property->format == 32 &&
        property->size == 1)
        memcpy(&value, property->data, sizeof(value));

    return value;
}

/* A reparenting window manager can keep the type and shadow hint on the client. */
static int
compositXFindManagedWindow(WindowPtr window, void *data)
{
    WindowPtr *client = data;
    PropertyPtr property;

    if (!window->viewable)
        return WT_DONTWALKCHILDREN;

    if (!window->overrideRedirect &&
        dixLookupProperty(&property, window, compositXWMState, serverClient,
                          DixReadAccess) == Success) {
        *client = window;
        return WT_STOPWALKING;
    }

    return WT_WALKCHILDREN;
}

static Bool
compositXNormalWindowType(WindowPtr window)
{
    PropertyPtr property;
    CARD32 type;

    if (dixLookupProperty(&property, window, compositXWindowType, serverClient,
                          DixReadAccess) != Success ||
        property->type != XA_ATOM || property->format != 32 || !property->size)
        return TRUE;

    memcpy(&type, property->data, sizeof(type));
    return type == compositXNormalType;
}

static Bool
compositXWindowHasShadow(WindowPtr window)
{
    WindowPtr client = window;

    if (RegionNumRects(&window->borderSize) != 1 ||
        !compositXCardinal(window, compositXShadow, TRUE) ||
        !compositXNormalWindowType(window))
        return FALSE;

    if (window->firstChild)
        TraverseTree(window, compositXFindManagedWindow, &client);

    if (client == window)
        return !window->overrideRedirect;

    return compositXCardinal(client, compositXShadow, TRUE) &&
        compositXNormalWindowType(client);
}

static BoxRec
compositXClipBox(DrawablePtr target, int x1, int y1, int x2, int y2)
{
    return (BoxRec) {
        min(max(x1, 0), target->width),
        min(max(y1, 0), target->height),
        min(max(x2, 0), target->width),
        min(max(y2, 0), target->height),
    };
}

/* Walk from top to bottom so coverage only contains higher opaque windows. */
static void
compositXFindOccludedWindows(ScreenPtr screen, DrawablePtr target)
{
    const CompositXShadowRec *shadow = &GetCompositXScreen(screen)->shadow;
    Bool shadowsAvailable = compositXShadows && shadow->pictures[CompositXShadowCorner];
    Bool trackCoverage = target->width <= INT16_MAX && target->height <= INT16_MAX;
    RegionRec covered;

    RegionNull(&covered);
    for (WindowPtr window = screen->root->firstChild; window;
         window = window->nextSib) {
        if (!window->viewable || window->redirectDraw != RedirectDrawManual)
            continue;

        CompositXWindowPtr cw = GetCompositXWindow(window);

        cw->format = PictureWindowFormat(window);
        cw->opacity = compositXCardinal(window, compositXOpacity, UINT32_MAX);
        cw->shadow = shadowsAvailable && cw->format && !cw->format->direct.alphaMask &&
            cw->opacity == UINT32_MAX && compositXWindowHasShadow(window);
        cw->culled = FALSE;

        if (!trackCoverage || !cw->format || !cw->opacity)
            continue;

        PixmapPtr pixmap = (*screen->GetWindowPixmap) (window);
        BoxRec bounds = compositXClipBox(target, pixmap->screen_x, pixmap->screen_y,
                                         pixmap->screen_x + pixmap->drawable.width,
                                         pixmap->screen_y + pixmap->drawable.height);
        RegionRec content;
        Bool contentCovered = TRUE;

        if (bounds.x1 < bounds.x2 && bounds.y1 < bounds.y2)
            RegionInit(&content, &bounds, 1);
        else
            RegionNull(&content);

        if (wBoundingShape(window) &&
            !RegionIntersect(&content, &content, &window->borderSize)) {
            RegionUninit(&content);
            continue;
        }

        BoxPtr rects = RegionRects(&content);

        for (int i = 0; i < RegionNumRects(&content); i++) {
            if (RegionContainsRect(&covered, &rects[i]) != rgnIN) {
                contentCovered = FALSE;
                break;
            }
        }

        cw->culled = contentCovered;
        if (contentCovered && cw->shadow) {
            BoxPtr border = RegionExtents(&window->borderSize);
            BoxRec footprint = compositXClipBox(target,
                                                 border->x1 - COMPOSITX_SHADOW_RADIUS,
                                                 border->y1 - COMPOSITX_SHADOW_RADIUS,
                                                 border->x2 + COMPOSITX_SHADOW_RADIUS,
                                                 border->y2 + COMPOSITX_SHADOW_RADIUS);

            /* Use a bounding rectangle to cover the full reach of the shadow. */
            cw->culled = footprint.x1 >= footprint.x2 || footprint.y1 >= footprint.y2 ||
                RegionContainsRect(&covered, &footprint) == rgnIN;
        }

        if (!contentCovered && cw->opacity == UINT32_MAX &&
            cw->format->type == PictTypeDirect && !cw->format->direct.alphaMask)
            trackCoverage = RegionUnion(&covered, &covered, &content);

        RegionUninit(&content);
    }
    RegionUninit(&covered);
}

static Bool
compositXPaintWindow(WindowPtr window, PicturePtr frame)
{
    ScreenPtr pScreen = window->drawable.pScreen;
    CompositXWindowPtr cw = GetCompositXWindow(window);
    PictFormatPtr format = cw->format;
    CARD32 opacity = cw->opacity;
    PixmapPtr pixmap;
    PicturePtr source, mask = NULL;
    int error;

    if (!cw->damage) {
        DamageReportLevel level = DamageReportNonEmpty;
        DamagePtr damage;

#ifdef COMPOSITX_ENABLE_DEBUG
        if (compositXDebug)
            level = DamageReportRawRegion;
#endif
        damage = DamageCreate(compositXDamageReport, compositXDamageDestroy,
                              level, TRUE, pScreen, window);
        if (!damage)
            return FALSE;

        DamageRegister(&window->drawable, damage);
        cw->damage = damage;
    }

    if (cw->culled || !format || !opacity)
        return TRUE;

    pixmap = (*pScreen->GetWindowPixmap) (window);
    source = CreatePicture(None, &pixmap->drawable, format, 0, NULL,
                           serverClient, &error);
    if (!source)
        return FALSE;

    if (opacity != UINT32_MAX) {
        xRenderColor color = { .alpha = opacity >> 16 };

        mask = CreateSolidPicture(None, &color, &error);
        if (!mask) {
            FreePicture(source, None);
            return FALSE;
        }
    }

    if (cw->shadow)
        compositXPaintShadow(&GetCompositXScreen(pScreen)->shadow,
                             RegionExtents(&window->borderSize), frame);

    if (wBoundingShape(window))
        error = SetPictureClipRegion(frame, 0, 0, &window->borderSize);

    if (error == Success)
        CompositePicture(mask || format->direct.alphaMask ?
                         PictOpOver : PictOpSrc,
                         source, mask, frame, 0, 0, 0, 0,
                         pixmap->screen_x, pixmap->screen_y,
                         pixmap->drawable.width, pixmap->drawable.height);

    FreePicture(source, None);
    if (mask)
        FreePicture(mask, None);
    if (wBoundingShape(window))
        SetPictureClipRegion(frame, 0, 0, NULL);
    return error == Success;
}

static PicturePtr
compositXPresent(WindowPtr overlay, PicturePtr frame)
{
    DrawablePtr target = &overlay->drawable;
    PicturePtr dest;
    int error;

    dest = CreatePicture(None, target, frame->pFormat, 0, NULL,
                         serverClient, &error);
    if (!dest)
        return NULL;

    CompositePicture(PictOpSrc, frame, NULL, dest, 0, 0, 0, 0, 0, 0,
                     target->width, target->height);
    return dest;
}

#ifdef COMPOSITX_ENABLE_DEBUG
static void
compositXPaintDebugGraph(CompositXScreenPtr cs, DrawablePtr target, GCPtr gc,
                         int captionY)
{
    int top = captionY + gc->font->info.fontDescent;
    int width = target->width;
    int height = target->height - top;
    unsigned int count = cs->debugHistoryCount;
    unsigned int first = (cs->debugHistoryNext + COMPOSITX_DEBUG_GRAPH_SAMPLES -
                          count) % COMPOSITX_DEBUG_GRAPH_SAMPLES;
    DDXPointRec points[COMPOSITX_DEBUG_GRAPH_SAMPLES];
    CARD64 peak = 0, scale;
    char caption[COMPOSITX_DEBUG_HUD_LENGTH];

    if (!count || width < 2 || height < 2)
        return;

    for (unsigned int i = 0; i < count; i++) {
        CARD64 time = cs->debugRepaintHistory[(first + i) % COMPOSITX_DEBUG_GRAPH_SAMPLES];

        peak = max(peak, time);
    }
    scale = max(peak, COMPOSITX_DEBUG_GRAPH_MIN_US);

    for (unsigned int i = 0; i < count; i++) {
        unsigned int column = COMPOSITX_DEBUG_GRAPH_SAMPLES - count + i;
        CARD64 time = cs->debugRepaintHistory[(first + i) % COMPOSITX_DEBUG_GRAPH_SAMPLES];

        points[i].x = column * (width - 1) /
            (COMPOSITX_DEBUG_GRAPH_SAMPLES - 1);
        points[i].y = top + height - 1 - (double) time * (height - 1) / scale;
    }

    if (count == 1)
        (*gc->ops->PolyPoint) (target, gc, CoordModeOrigin, count, points);
    else
        (*gc->ops->Polylines) (target, gc, CoordModeOrigin, count, points);

    snprintf(caption, sizeof(caption), "Last %u repaints | peak %.2f ms | scale 0-%.2f ms",
             count, peak / 1000.0, scale / 1000.0);
    (*gc->ops->ImageText8) (target, gc, 0, captionY, strlen(caption), caption);
}

static void
compositXPaintDebugHUD(CompositXScreenPtr cs, PicturePtr dest)
{
    DrawablePtr target = dest->pDrawable;

    if (!cs->debugHUDGC) {
        PictFormatPtr format = dest->pFormat;
        XID white = target->pScreen->whitePixel;
        XID pixels[2];
        int error;

        if (format->type == PictTypeDirect)
            white = ((CARD32) format->direct.redMask << format->direct.red) |
                ((CARD32) format->direct.greenMask << format->direct.green) |
                ((CARD32) format->direct.blueMask << format->direct.blue);
        pixels[0] = white;
        pixels[1] = target->pScreen->blackPixel;
        cs->debugHUDGC = CreateGC(target, GCForeground | GCBackground, pixels,
                                  &error, None, serverClient);
    }

    GCPtr gc = cs->debugHUDGC;

    if (!gc || !gc->font)
        return;

    int margin = COMPOSITX_DEBUG_HUD_MARGIN;
    int baseline = gc->font->info.fontAscent;
    int lineHeight = baseline + gc->font->info.fontDescent;
    int width = min(COMPOSITX_DEBUG_GRAPH_WIDTH, target->width - 2 * margin);
    int height = min(2 * lineHeight + COMPOSITX_DEBUG_GRAPH_HEIGHT,
                     target->height - 2 * margin);
    PicturePtr hud = cs->debugHUDPicture;

    if (width <= 0 || height <= 0)
        return;

    if (!hud || hud->pDrawable->width != width ||
        hud->pDrawable->height != height || hud->pFormat != dest->pFormat) {
        ScreenPtr screen = target->pScreen;
        PixmapPtr pixmap = (*screen->CreatePixmap) (screen, width, height,
                                                   target->depth, 0);
        int error;

        if (!pixmap)
            return;

        hud = CreatePicture(None, &pixmap->drawable, dest->pFormat, 0, NULL,
                            serverClient, &error);
        (*screen->DestroyPixmap) (pixmap);
        if (!hud)
            return;

        if (cs->debugHUDPicture)
            FreePicture(cs->debugHUDPicture, None);
        cs->debugHUDPicture = hud;
        cs->debugHUDDirty = TRUE;
    }

    /* Regenerate the cached panel only for a new report or geometry. */
    if (cs->debugHUDDirty) {
        DrawablePtr panel = hud->pDrawable;
        xRectangle rect = { 0, 0, width, height };
        xRenderColor background = { .alpha = UINT16_MAX };

        CompositeRects(PictOpSrc, hud, &background, 1, &rect);
        ValidateGC(panel, gc);
        (*gc->ops->ImageText8) (panel, gc, 0, baseline,
                               strlen(cs->debugHUD), cs->debugHUD);
        compositXPaintDebugGraph(cs, panel, gc, baseline + lineHeight);
        cs->debugHUDDirty = FALSE;
    }

    if (dest->clientClip && SetPictureClipRegion(dest, 0, 0, NULL) != Success)
        return;

    CompositePicture(PictOpSrc, hud, NULL, dest, 0, 0, 0, 0, margin, margin,
                     width, height);
}

/* Draw over the presented picture so the saved frame stays clean. */
static void
compositXDebugPresent(CompositXScreenPtr cs, PicturePtr dest, CARD64 start)
{
    DrawablePtr target = dest->pDrawable;
    BoxRec bounds = { 0, 0, target->width, target->height };
    RegionRec flash;
    Bool metrics = compositXDebug & CompositXDebugMetrics;
    CARD64 area = 0;
    CARD64 now = metrics ? GetTimeInMicros() : 0;

    RegionInit(&flash, &bounds, 1);
    if (!cs->debugFullDamage &&
        !RegionIntersect(&flash, &flash, &cs->debugDamage))
        RegionReset(&flash, &bounds);

    cs->debugFlashing = (compositXDebug & CompositXDebugDamage) &&
        RegionNotEmpty(&flash) &&
        SetPictureClipRegion(dest, 0, 0, &flash) == Success;
    if (cs->debugFlashing) {
        xRectangle rect = { 0, 0, target->width, target->height };
        xRenderColor tint = { .red = 0x5000, .green = 0x3000, .alpha = 0x5000 };

        CompositeRects(PictOpOver, dest, &tint, 1, &rect);
        cs->debugFlashStart = GetTimeInMillis();
    }

    if (metrics) {
        BoxPtr rects = RegionRects(&flash);

        for (int i = 0; i < RegionNumRects(&flash); i++)
            area += (CARD64) (rects[i].x2 - rects[i].x1) *
                (rects[i].y2 - rects[i].y1);
    }
    RegionUninit(&flash);
    cs->debugFullDamage = FALSE;
    RegionEmpty(&cs->debugDamage);
    if (!metrics)
        return;

    CARD64 elapsed = now - cs->debugReportStart;
    CARD64 repaintTime = now - start;

    cs->debugFrames++;
    cs->debugRepaintTime += repaintTime;
    cs->debugDamagedPercent += 100.0 * area /
        ((CARD64) target->width * target->height);

    if (elapsed >= COMPOSITX_DEBUG_REPORT_US) {
        double rate = (double) cs->debugFrames * COMPOSITX_DEBUG_REPORT_US / elapsed;
        double meanTime = cs->debugRepaintTime / (1000.0 * cs->debugFrames);
        double meanDamage = cs->debugDamagedPercent / cs->debugFrames;

        if (compositXDebug & CompositXDebugVisual) {
            snprintf(cs->debugHUD, sizeof(cs->debugHUD),
                     "%.1f repaints/s | %.2f ms repaint | %.1f%% damaged",
                     rate, meanTime, meanDamage);
            cs->debugHUDDirty = TRUE;
        }

        if (compositXDebug & CompositXDebugLogged)
            LogMessage(X_INFO, "compositX: screen %d: %.1f repaints/s, "
                       "%.2f ms mean repaint, %.1f%% mean damage, full-screen repaint\n",
                       target->pScreen->myNum, rate, meanTime, meanDamage);
        cs->debugReportStart = now;
        cs->debugFrames = 0;
        cs->debugRepaintTime = 0;
        cs->debugDamagedPercent = 0;
    }

    if (compositXDebug & CompositXDebugVisual) {
        cs->debugRepaintHistory[cs->debugHistoryNext] = repaintTime;
        cs->debugHistoryNext = (cs->debugHistoryNext + 1) % COMPOSITX_DEBUG_GRAPH_SAMPLES;
        if (cs->debugHistoryCount < COMPOSITX_DEBUG_GRAPH_SAMPLES)
            cs->debugHistoryCount++;
        compositXPaintDebugHUD(cs, dest);
    }
}
#endif

static Bool
compositXRepaint(ScreenPtr pScreen, WindowPtr overlay)
{
    CompositXScreenPtr cs = GetCompositXScreen(pScreen);
    DrawablePtr target = &overlay->drawable;
    PictFormatPtr format = PictureWindowFormat(overlay);
    PicturePtr frame = cs->frame;
    PicturePtr dest;
    int error;
#ifdef COMPOSITX_ENABLE_DEBUG
    CARD64 start = (compositXDebug & CompositXDebugMetrics) ?
        GetTimeInMicros() : 0;
#endif

    if (!format)
        return FALSE;

    if (!frame || frame->pDrawable->width != target->width ||
        frame->pDrawable->height != target->height) {
        PixmapPtr pixmap = (*pScreen->CreatePixmap) (pScreen, target->width,
                                                   target->height, target->depth,
                                                   CREATE_PIXMAP_USAGE_BACKING_PIXMAP);
        if (!pixmap)
            return FALSE;

        frame = CreatePicture(None, &pixmap->drawable, format, 0, NULL,
                              serverClient, &error);
        (*pScreen->DestroyPixmap) (pixmap);
        if (!frame)
            return FALSE;

        if (cs->frame)
            FreePicture(cs->frame, None);
        cs->frame = frame;
    }

    if (!compositXPaintBackground(pScreen->root, frame->pDrawable))
        return FALSE;

    compositXFindOccludedWindows(pScreen, target);
    for (WindowPtr window = pScreen->root->lastChild; window;
         window = window->prevSib) {
        if (window->viewable && window->redirectDraw == RedirectDrawManual &&
            !compositXPaintWindow(window, frame))
            return FALSE;
    }

    dest = compositXPresent(overlay, frame);
    if (!dest)
        return FALSE;

#ifdef COMPOSITX_ENABLE_DEBUG
    if (compositXDebug)
        compositXDebugPresent(cs, dest, start);
#endif
    FreePicture(dest, None);
    return TRUE;
}

static void
compositXBlockHandler(void *data, void *timeout)
{
    if (compositXStarting) {
        compositXStarting = FALSE;
#ifdef PANORAMIX
        if (!noPanoramiXExtension) {
            LogMessage(X_WARNING, "compositX: Xinerama is active\n");
            return;
        }
#endif
        for (int i = 0; i < screenInfo.numScreens; i++) {
            if (!compositXStart(screenInfo.screens[i]))
                LogMessage(X_WARNING, "compositX: could not start on screen %d\n", i);
        }

        /* Composite may have queued automatic updates while redirecting. */
        AdjustWaitForDelay(timeout, 0);
    }

    for (int i = 0; i < screenInfo.numScreens; i++) {
        ScreenPtr pScreen = screenInfo.screens[i];
        CompositXScreenPtr cs = GetCompositXScreen(pScreen);
        WindowPtr overlay;

        if (!cs->overlay)
            continue;
        if (dixLookupWindow(&overlay, cs->overlay, serverClient,
                            DixGetAttrAccess) != Success) {
            compositXStop(pScreen, NULL);
            continue;
        }
        if (cs->dirty) {
            cs->dirty = FALSE;
            if (!compositXRepaint(pScreen, overlay)) {
                cs->dirty = TRUE;
                AdjustWaitForDelay(timeout, COMPOSITX_RETRY_DELAY);
                continue;
            }
        }

#ifdef COMPOSITX_ENABLE_DEBUG
        if (cs->debugFlashing) {
            CARD32 elapsed = GetTimeInMillis() - cs->debugFlashStart;

            if (elapsed < COMPOSITX_DEBUG_FLASH_MS) {
                AdjustWaitForDelay(timeout, COMPOSITX_DEBUG_FLASH_MS - elapsed);
            }
            else {
                PicturePtr dest = compositXPresent(overlay, cs->frame);

                if (dest) {
                    if (compositXDebug & CompositXDebugVisual)
                        compositXPaintDebugHUD(cs, dest);
                    FreePicture(dest, None);
                    cs->debugFlashing = FALSE;
                }
                else
                    AdjustWaitForDelay(timeout, COMPOSITX_RETRY_DELAY);
            }
        }
#endif
    }
}

static void
compositXWakeupHandler(void *data, int result)
{
}

static void
compositXInit(void)
{
    if (!CheckExtension(COMPOSITE_NAME)) {
        LogMessage(X_WARNING, "compositX: the Composite extension is unavailable\n");
        return;
    }

    if (!dixRegisterPrivateKey(&compositXScreenKey, PRIVATE_SCREEN,
                               sizeof(CompositXScreenRec)) ||
        !dixRegisterPrivateKey(&compositXWindowKey, PRIVATE_WINDOW,
                               sizeof(CompositXWindowRec))) {
        LogMessage(X_WARNING, "compositX: could not register private keys\n");
        return;
    }

    compositXManager = MakeAtom("MANAGER", strlen("MANAGER"), TRUE);
    compositXOpacity = MakeAtom("_NET_WM_WINDOW_OPACITY",
                                strlen("_NET_WM_WINDOW_OPACITY"), TRUE);
    if (compositXShadows) {
        compositXShadow = MakeAtom("_COMPOSITX_SHADOW",
                                   strlen("_COMPOSITX_SHADOW"), TRUE);
        compositXWindowType = MakeAtom("_NET_WM_WINDOW_TYPE",
                                       strlen("_NET_WM_WINDOW_TYPE"), TRUE);
        compositXNormalType = MakeAtom("_NET_WM_WINDOW_TYPE_NORMAL",
                                       strlen("_NET_WM_WINDOW_TYPE_NORMAL"), TRUE);
        compositXWMState = MakeAtom("WM_STATE", strlen("WM_STATE"), TRUE);
        if (!compositXShadow || !compositXWindowType || !compositXNormalType ||
            !compositXWMState)
            return;
    }

    if (!compositXManager || !compositXOpacity ||
        !AddCallback(&PropertyStateCallback, compositXPropertyChanged, NULL))
        return;

    if (!AddCallback(&SelectionCallback, compositXSelectionChanged, NULL))
        goto fail_property;

    if (!RegisterBlockAndWakeupHandlers(compositXBlockHandler,
                                        compositXWakeupHandler, NULL)) {
        DeleteCallback(&SelectionCallback, compositXSelectionChanged, NULL);
        goto fail_property;
    }
    compositXStarting = TRUE;
    return;

fail_property:
    DeleteCallback(&PropertyStateCallback, compositXPropertyChanged, NULL);
}

static const ExtensionModule compositXExtension = {
    .initFunc = compositXInit,
    .name = "compositX",
};

static void *
compositXSetup(void *module, void *opts, int *errmaj, int *errmin)
{
    static Bool setupDone;

    if (setupDone) {
        if (errmaj)
            *errmaj = LDR_ONCEONLY;
        return NULL;
    }

#ifdef COMPOSITX_ENABLE_DEBUG
    compositXDebug = xf86SetIntOption(opts, "Debug", CompositXDebugDisabled);
    if (compositXDebug & ~CompositXDebugAll) {
        LogMessage(X_WARNING, "compositX: Debug must be a bitmask from %d to %d\n",
                   CompositXDebugDisabled, CompositXDebugAll);
        compositXDebug = CompositXDebugDisabled;
    }
#endif
    compositXShadows = xf86SetBoolOption(opts, "Shadows", FALSE);
    LoadExtensionList(&compositXExtension, 1, FALSE);
    setupDone = TRUE;
    return module;
}

static XF86ModuleVersionInfo compositXVersion = {
    .modname = "compositx",
    .vendor = "Spaghetti Fork",
    ._modinfo1_ = MODINFOSTRING1,
    ._modinfo2_ = MODINFOSTRING2,
    .xf86version = XORG_VERSION_CURRENT,
    .majorversion = 1,
    .abiclass = ABI_CLASS_EXTENSION,
    .abiversion = ABI_EXTENSION_VERSION,
    .moduleclass = MOD_CLASS_EXTENSION,
};

_X_EXPORT XF86ModuleData compositxModuleData = {
    .vers = &compositXVersion,
    .setup = compositXSetup,
};
