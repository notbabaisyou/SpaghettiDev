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
#include "windowstr.h"
#include "xf86Module.h"

#ifdef PANORAMIX
#include "panoramiXsrv.h"
#endif

/* Retry a frame if an intermediate allocation fails. */
#define COMPOSITX_RETRY_DELAY 100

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
} CompositXScreenRec, *CompositXScreenPtr;

static DevPrivateKeyRec compositXScreenKey;
static DevPrivateKeyRec compositXDamageKey;
static Bool compositXStarting;
static Atom compositXManager;
static Atom compositXOpacity;

#define GetCompositXScreen(s) \
    ((CompositXScreenPtr) dixLookupPrivate(&(s)->devPrivates, &compositXScreenKey))

#define Wrap(priv, screen, hook, callback) do { \
    (priv)->hook = (screen)->hook;              \
    (screen)->hook = (callback);                \
} while (0)

#define Unwrap(priv, screen, hook) ((screen)->hook = (priv)->hook)

static void
compositXDamageReport(DamagePtr damage, RegionPtr region, void *closure)
{
    WindowPtr window = closure;
    CompositXScreenPtr cs = GetCompositXScreen(window->drawable.pScreen);

    cs->dirty = TRUE;
    DamageEmpty(damage);
}

static void
compositXDamageDestroy(DamagePtr damage, void *closure)
{
    WindowPtr window = closure;

    dixSetPrivate(&window->devPrivates, &compositXDamageKey, NULL);
}

static Bool
compositXCloseScreen(ScreenPtr screen)
{
    CompositXScreenPtr cs = GetCompositXScreen(screen);

    if (cs->frame)
        FreePicture(cs->frame, None);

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
        cs->dirty = TRUE;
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
        cs->dirty = TRUE;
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
        cs->dirty = TRUE;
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
        cs->dirty = TRUE;
}

static Bool
compositXUnrealizeWindow(WindowPtr window)
{
    ScreenPtr screen = window->drawable.pScreen;
    CompositXScreenPtr cs = GetCompositXScreen(screen);
    DamagePtr damage = dixGetPrivate(&window->devPrivates, &compositXDamageKey);
    Bool ret;

    /* Unregister before Composite switches the window back to its parent's pixmap. */
    if (damage)
        DamageDestroy(damage);

    Unwrap(cs, screen, UnrealizeWindow);
    ret = (*screen->UnrealizeWindow) (window);
    Wrap(cs, screen, UnrealizeWindow, compositXUnrealizeWindow);

    if (window->parent == screen->root)
        cs->dirty = TRUE;
    return ret;
}

static void
compositXStop(ScreenPtr screen, WindowPtr overlay)
{
    CompositXScreenPtr cs = GetCompositXScreen(screen);
    WindowPtr root = screen->root;

    cs->overlay = None;
    for (WindowPtr window = root->firstChild; window; window = window->nextSib) {
        DamagePtr damage = dixGetPrivate(&window->devPrivates, &compositXDamageKey);

        if (damage)
            DamageDestroy(damage);
    }

    if (overlay)
        overlay->unhittable = FALSE;
    FreeResource(cs->overlayResource, X11_RESTYPE_NONE);
    compUnredirectSubwindows(serverClient, root, CompositeRedirectManual);

    if (cs->frame) {
        FreePicture(cs->frame, None);
        cs->frame = NULL;
    }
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

    if (info->prop->propertyName == compositXOpacity &&
        window->parent == screen->root && window->viewable)
        GetCompositXScreen(screen)->dirty = TRUE;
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
    cs->dirty = TRUE;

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
compositXWindowOpacity(WindowPtr window)
{
    PropertyPtr property;
    CARD32 opacity = UINT32_MAX;

    if (dixLookupProperty(&property, window, compositXOpacity, serverClient,
                          DixReadAccess) == Success &&
        property->type == XA_CARDINAL && property->format == 32 &&
        property->size == 1)
        memcpy(&opacity, property->data, sizeof(opacity));

    return opacity;
}

static Bool
compositXPaintWindow(WindowPtr window, PicturePtr frame)
{
    ScreenPtr pScreen = window->drawable.pScreen;
    PictFormatPtr format = PictureWindowFormat(window);
    PixmapPtr pixmap = (*pScreen->GetWindowPixmap) (window);
    PicturePtr source, mask = NULL;
    CARD32 opacity;
    int error;

    if (!dixGetPrivate(&window->devPrivates, &compositXDamageKey)) {
        DamagePtr damage = DamageCreate(compositXDamageReport,
                                        compositXDamageDestroy,
                                        DamageReportNonEmpty, TRUE,
                                        pScreen, window);
        if (!damage)
            return FALSE;

        DamageRegister(&window->drawable, damage);
        dixSetPrivate(&window->devPrivates, &compositXDamageKey, damage);
    }

    opacity = compositXWindowOpacity(window);
    if (!format || !opacity)
        return TRUE;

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

static Bool
compositXRepaint(ScreenPtr pScreen, WindowPtr overlay)
{
    CompositXScreenPtr cs = GetCompositXScreen(pScreen);
    DrawablePtr target = &overlay->drawable;
    PictFormatPtr format = PictureWindowFormat(overlay);
    PicturePtr frame = cs->frame;
    PicturePtr dest;
    int error;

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

    for (WindowPtr window = pScreen->root->lastChild; window;
         window = window->prevSib) {
        if (window->viewable && window->redirectDraw == RedirectDrawManual &&
            !compositXPaintWindow(window, frame))
            return FALSE;
    }

    dest = CreatePicture(None, target, format, 0, NULL, serverClient, &error);
    if (!dest)
        return FALSE;

    CompositePicture(PictOpSrc, frame, NULL, dest, 0, 0, 0, 0, 0, 0,
                     target->width, target->height);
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
            }
        }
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
        !dixRegisterPrivateKey(&compositXDamageKey, PRIVATE_WINDOW, 0)) {
        LogMessage(X_WARNING, "compositX: could not register private keys\n");
        return;
    }

    compositXManager = MakeAtom("MANAGER", strlen("MANAGER"), TRUE);
    compositXOpacity = MakeAtom("_NET_WM_WINDOW_OPACITY",
                                strlen("_NET_WM_WINDOW_OPACITY"), TRUE);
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
