/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Function.h>
#include <AK/Optional.h>
#include <AK/String.h>
#include <AK/StringView.h>

class QWindow;

namespace Ladybird {

#if defined(LADYBIRD_HAS_WAYLAND_ACTIVATION)
void activate_external_url_window(QWindow&, ByteString const&);
#endif

void request_external_url_activation_token(StringView desktop_id, Function<void(Optional<String>)>);

}
