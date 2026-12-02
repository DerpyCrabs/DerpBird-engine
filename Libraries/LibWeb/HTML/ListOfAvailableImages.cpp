/*
 * Copyright (c) 2023, Andreas Kling <andreas@ladybird.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/QuickSort.h>
#include <LibGC/Heap.h>
#include <LibWeb/HTML/DecodedImageData.h>
#include <LibWeb/HTML/ListOfAvailableImages.h>

namespace Web::HTML {

GC_DEFINE_ALLOCATOR(ListOfAvailableImages);

static u64 s_next_available_image_cache_touch_serial;

ListOfAvailableImages::ListOfAvailableImages() = default;
ListOfAvailableImages::~ListOfAvailableImages() = default;

GC::Ref<ListOfAvailableImages> ListOfAvailableImages::create()
{
    return GC::Heap::the().allocate<ListOfAvailableImages>();
}

bool ListOfAvailableImages::Key::operator==(Key const& other) const
{
    return url == other.url && mode == other.mode && origin == other.origin;
}

u32 ListOfAvailableImages::Key::hash() const
{
    return cached_hash.ensure([&] {
        u32 url_hash = url.hash();
        u32 mode_hash = static_cast<u32>(mode);
        u32 origin_hash = 0;
        if (origin.has_value())
            origin_hash = Traits<URL::Origin>::hash(origin.value());
        return pair_int_hash(url_hash, pair_int_hash(mode_hash, origin_hash));
    });
}

void ListOfAvailableImages::visit_edges(JS::Cell::Visitor& visitor)
{
    Base::visit_edges(visitor);
    for (auto& it : m_images)
        visitor.visit(it.value->image_data);
}

void ListOfAvailableImages::add(Key const& key, GC::Ref<DecodedImageData> image_data, bool ignore_higher_layer_caching)
{
    auto cache_touch_serial = ++s_next_available_image_cache_touch_serial;
    m_images.set(key, make<Entry>(image_data, ignore_higher_layer_caching, cache_touch_serial));
}

void ListOfAvailableImages::remove(Key const& key)
{
    m_images.remove(key);
}

void ListOfAvailableImages::prune_to_limits(size_t external_memory_limit, size_t count_limit)
{
    struct Victim {
        Key key;
        u64 touch_serial;
        size_t bytes;
    };
    Vector<Victim> victims;
    size_t bytes = 0;
    // Entries with live clients are excluded from both budgets.
    for (auto const& it : m_images) {
        if (it.value->image_data->has_clients())
            continue;
        auto image_bytes = it.value->image_data->external_memory_size();
        bytes += image_bytes;
        victims.append({ it.key, it.value->cache_touch_serial, image_bytes });
    }

    size_t count = victims.size();
    if (bytes <= external_memory_limit && count <= count_limit)
        return;

    quick_sort(victims, [](auto const& a, auto const& b) { return a.touch_serial < b.touch_serial; });
    for (auto const& victim : victims) {
        m_images.remove(victim.key);
        bytes -= victim.bytes;
        --count;
        if (bytes <= external_memory_limit && count <= count_limit)
            break;
    }
}

ListOfAvailableImages::Entry* ListOfAvailableImages::get(Key const& key)
{
    auto it = m_images.find(key);
    if (it == m_images.end())
        return nullptr;
    it->value->cache_touch_serial = ++s_next_available_image_cache_touch_serial;
    return it->value.ptr();
}

}
