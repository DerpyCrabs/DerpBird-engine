#pragma once

#include <AK/ByteBuffer.h>
#include <LibGfx/Bitmap.h>
extern "C" {
#include <UI/Rune/derpbird_ui.h>
}

namespace Ladybird {

inline u64 fnv1a_64(StringView s)
{
    u64 h = 14695981039346656037ULL;
    for (size_t i = 0; i < s.length(); ++i)
        h = (h ^ static_cast<u8>(s[i])) * 1099511628211ULL;
    return h == 0ULL ? 1ULL : h;
}

// Rune identifies dynamic images by the FNV-1a hash of their JSON key.
inline ErrorOr<u64> upload_image(u8* ui, StringView id, Gfx::Bitmap const& bitmap)
{
    auto key = fnv1a_64(id);
    auto rgba = TRY(ByteBuffer::create_uninitialized(static_cast<size_t>(bitmap.width()) * bitmap.height() * 4));
    auto* dst = rgba.data();
    for (int y = 0; y < bitmap.height(); ++y) {
        for (int x = 0; x < bitmap.width(); ++x) {
            auto color = bitmap.get_pixel(x, y);
            *dst++ = color.red();
            *dst++ = color.green();
            *dst++ = color.blue();
            *dst++ = color.alpha();
        }
    }
    if (derpbird_ui_set_image(ui, key, bitmap.width(), bitmap.height(), rgba.data(), rgba.size()) != 0)
        return Error::from_string_literal("Rune image upload failed");
    return key;
}

}
