/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 SpaghettiFork
 */

#ifdef HAVE_DIX_CONFIG_H
#include <dix-config.h>
#endif

#include "pixmapstr.h"
#include "shadow.h"

#define SHADOW_RADIUS 12
#define SHADOW_ALPHA 0x6000

void
compositXShadowFini(CompositXShadowRec *shadow)
{
    for (int i = 0; i < CompositXShadowParts; i++) {
        if (shadow->pictures[i]) {
            FreePicture(shadow->pictures[i], None);
            shadow->pictures[i] = NULL;
        }
    }
}

Bool
compositXShadowInit(CompositXShadowRec *shadow)
{
    xFixed radius = IntToxFixed(SHADOW_RADIUS);
    xFixed stops[] = { 0, IntToxFixed(1) };
    xRenderColor colors[] = { { .alpha = SHADOW_ALPHA }, { 0 } };
    xPointFixed center = { 0, 0 };
    xPointFixed ends[] = {
        [CompositXShadowLeft] = { -radius, 0 },
        [CompositXShadowRight] = { radius, 0 },
        [CompositXShadowTop] = { 0, -radius },
        [CompositXShadowBottom] = { 0, radius },
    };
    int error = Success;

    for (int i = 0; i < ARRAY_SIZE(ends); i++) {
        shadow->pictures[i] = CreateLinearGradientPicture(None, &center, &ends[i],
                                                          ARRAY_SIZE(stops),
                                                          stops, colors, &error);
        if (!shadow->pictures[i])
            goto fail;
    }

    shadow->pictures[CompositXShadowCorner] =
        CreateRadialGradientPicture(None, &center, &center, 0, radius,
                                    ARRAY_SIZE(stops), stops, colors, &error);
    if (shadow->pictures[CompositXShadowCorner])
        return TRUE;

fail:
    compositXShadowFini(shadow);
    return FALSE;
}

void
compositXPaintShadow(const CompositXShadowRec *shadow, PixmapPtr window,
                     PicturePtr frame)
{
    int x1 = window->screen_x, y1 = window->screen_y;
    int x2 = x1 + window->drawable.width, y2 = y1 + window->drawable.height;
    int left = x1 - SHADOW_RADIUS, right = x2 + SHADOW_RADIUS;
    int top = y1 - SHADOW_RADIUS, bottom = y2 + SHADOW_RADIUS;
    const struct {
        enum CompositXShadowPart part;
        int x1, y1, x2, y2;
        int originX, originY;
    } tiles[] = {
        { CompositXShadowLeft, left, y1, x1, y2, x1, y1 },
        { CompositXShadowRight, x2, y1, right, y2, x2, y1 },
        { CompositXShadowTop, x1, top, x2, y1, x1, y1 },
        { CompositXShadowBottom, x1, y2, x2, bottom, x1, y2 },
        { CompositXShadowCorner, left, top, x1, y1, x1, y1 },
        { CompositXShadowCorner, x2, top, right, y1, x2, y1 },
        { CompositXShadowCorner, left, y2, x1, bottom, x1, y2 },
        { CompositXShadowCorner, x2, y2, right, bottom, x2, y2 },
    };

    for (int i = 0; i < ARRAY_SIZE(tiles); i++) {
        int x = max(tiles[i].x1, 0), y = max(tiles[i].y1, 0);
        int width = min(tiles[i].x2, frame->pDrawable->width) - x;
        int height = min(tiles[i].y2, frame->pDrawable->height) - y;

        if (width > 0 && height > 0)
            CompositePicture(PictOpOver, shadow->pictures[tiles[i].part], NULL,
                             frame, x - tiles[i].originX, y - tiles[i].originY,
                             0, 0, x, y, width, height);
    }
}
