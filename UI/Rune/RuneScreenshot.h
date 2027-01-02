/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Error.h>
#include <AK/JsonObject.h>
#include <AK/JsonValue.h>
#include <LibGfx/Bitmap.h>
#include <LibGfx/Rect.h>
#include <stdint.h>

namespace Ladybird {

class RunePage;
class RuneWindow;

RefPtr<Gfx::Bitmap> shrink_screenshot(Gfx::Bitmap const&, double scale);

ErrorOr<JsonValue> capture_window(
    RuneWindow& window,
    ReadonlySpan<RunePage*> pages,
    uint8_t* chrome,
    JsonObject const& options,
    uint8_t* tools = nullptr,
    Gfx::IntRect tools_rect = {});

}
