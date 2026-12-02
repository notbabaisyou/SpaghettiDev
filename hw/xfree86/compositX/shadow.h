/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 SpaghettiFork
 */

#ifndef COMPOSITX_SHADOW_H
#define COMPOSITX_SHADOW_H

#include "picturestr.h"

#define COMPOSITX_SHADOW_RADIUS 12

enum CompositXShadowPart {
    CompositXShadowLeft,
    CompositXShadowRight,
    CompositXShadowTop,
    CompositXShadowBottom,
    CompositXShadowCorner,
    CompositXShadowParts,
};

typedef struct {
    PicturePtr pictures[CompositXShadowParts];
} CompositXShadowRec;

Bool compositXShadowInit(CompositXShadowRec *shadow);
void compositXShadowFini(CompositXShadowRec *shadow);
void compositXPaintShadow(const CompositXShadowRec *shadow, const BoxRec *bounds,
                          PicturePtr frame);

#endif
