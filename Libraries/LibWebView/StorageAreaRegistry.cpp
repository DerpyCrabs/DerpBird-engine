/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <LibWebView/StorageAreaRegistry.h>

namespace WebView {

StorageAreaRegistry& StorageAreaRegistry::the()
{
    // Outlives the process, rather than running a destructor at exit.
    static auto* registry = new StorageAreaRegistry;
    return *registry;
}

void StorageAreaRegistry::remove_areas_of(Badge<StorageJar>, StorageJar& jar)
{
    auto areas = m_areas.take(&jar);
    if (!areas.has_value())
        return;
    for (auto const& entry : *areas) {
        for (auto const& listener_id : entry.value.listener_ids)
            m_live_connections.remove(listener_id.value);
    }
}

StorageAreaRegistry::Area* StorageAreaRegistry::area_for(StorageJar& jar, StorageBottleLocation const& location)
{
    auto areas = m_areas.get(&jar);
    if (!areas.has_value())
        return nullptr;
    auto area = areas->get(location);
    if (!area.has_value())
        return nullptr;
    return &*area;
}

Optional<StorageAreaRegistry::Connection> StorageAreaRegistry::connect(StorageAreaListener& listener, StorageJar& jar, StorageEndpointType storage_endpoint, String const& storage_key)
{
    if (storage_endpoint != StorageEndpointType::LocalStorage && storage_endpoint != StorageEndpointType::SessionStorage)
        return {};

    // NB: A bottle that cannot be read is unavailable, as one that the jar cannot resolve is, rather than empty.
    jar.mark_accessed(storage_endpoint, storage_key);
    auto data_version = jar.data_version({});
    auto items = jar.get_all_items(storage_endpoint, storage_key);
    if (items.is_error())
        return {};

    StorageBottleLocation location { storage_endpoint, storage_key };
    auto& area = m_areas.ensure(&jar).ensure(location, [&] { return Area { &jar, storage_endpoint, storage_key, 0, {}, {}, {} }; });

    // A listener that connects again to an area it already mirrors has let its old mirror go; anything still
    // addressed to that one is dropped from here on.
    if (auto previous = area.listener_ids.get(&listener); previous.has_value())
        m_live_connections.remove(*previous);

    Web::StorageAPI::StorageAreaId id { m_next_id++ };
    area.listener_ids.set(&listener, id);
    m_live_connections.set(id, LiveConnection { &jar, location, &listener });
    m_issued_ids.ensure(&listener).set(id);

    auto resolved_items = items.release_value();
    area.load_sizes(resolved_items);
    area.data_version = data_version;
    return Connection { id, move(resolved_items), area.usage };
}

void StorageAreaRegistry::disconnect(StorageAreaListener& listener, Web::StorageAPI::StorageAreaId id)
{
    auto live = m_live_connections.get(id);
    if (!live.has_value() || live->listener != &listener)
        return;
    auto connection = *live;
    m_live_connections.remove(id);

    auto* area = area_for(*connection.jar, connection.location);
    if (!area)
        return;
    if (auto current = area->listener_ids.get(&listener); current.has_value() && *current == id)
        area->listener_ids.remove(&listener);
    if (!area->listener_ids.is_empty())
        return;

    // An area lives as long as something mirrors it.
    auto areas = m_areas.get(connection.jar);
    areas->remove(connection.location);
    if (areas->is_empty())
        m_areas.remove(connection.jar);
}

void StorageAreaRegistry::remove_listener(StorageAreaListener& listener)
{
    auto ids = m_issued_ids.take(&listener);
    if (!ids.has_value())
        return;
    for (auto id : *ids)
        disconnect(listener, id);
}

bool StorageAreaRegistry::was_issued_to(StorageAreaListener const& listener, Web::StorageAPI::StorageAreaId id) const
{
    auto ids = m_issued_ids.get(&listener);
    return ids.has_value() && ids->contains(id);
}

StorageAreaRegistry::Area* StorageAreaRegistry::connected_area(StorageAreaListener& listener, Web::StorageAPI::StorageAreaId id)
{
    auto live = m_live_connections.get(id);
    if (!live.has_value() || live->listener != &listener)
        return nullptr;
    return area_for(*live->jar, live->location);
}

// NB: When the bottle cannot be read either, the writer takes back the one write rather than be told the bottle is
//     empty.
void StorageAreaRegistry::refuse_write(StorageAreaListener& listener, Web::StorageAPI::StorageAreaId id, Area const& area)
{
    auto items = area.jar->get_all_items(area.storage_endpoint, area.storage_key);
    if (items.is_error())
        listener.storage_area_write_failed(id);
    else
        listener.storage_area_write_refused(id, items.release_value());
}

void StorageAreaRegistry::set_item(StorageAreaListener& listener, Web::StorageAPI::StorageAreaId id, Utf16String const& key, Utf16String const& value, String const& url)
{
    auto* area = connected_area(listener, id);
    if (!area)
        return;

    m_current_write = CurrentWrite { &listener, url };
    auto result = area->jar->set_item(area->storage_endpoint, area->storage_key, key, value);
    m_current_write.clear();

    // The writer applied the write to its mirror before sending it, on the strength of the same quota rule — so a
    // refusal means another process filled the bottle in between, and the writer has to reload it to agree again.
    if (result.has<StorageOperationError>())
        refuse_write(listener, id, *area);
    else
        listener.storage_area_write_acknowledged(id);
}

void StorageAreaRegistry::remove_item(StorageAreaListener& listener, Web::StorageAPI::StorageAreaId id, Utf16String const& key, String const& url)
{
    auto* area = connected_area(listener, id);
    if (!area)
        return;

    m_current_write = CurrentWrite { &listener, url };
    auto succeeded = area->jar->remove_item(area->storage_endpoint, area->storage_key, key);
    m_current_write.clear();

    // NB: A write that the database could not take is undone in the writer's mirror, as a refused set is.
    if (!succeeded)
        refuse_write(listener, id, *area);
    else
        listener.storage_area_write_acknowledged(id);
}

void StorageAreaRegistry::clear(StorageAreaListener& listener, Web::StorageAPI::StorageAreaId id, String const& url)
{
    auto* area = connected_area(listener, id);
    if (!area)
        return;

    m_current_write = CurrentWrite { &listener, url };
    auto succeeded = area->jar->clear_storage_key(area->storage_endpoint, area->storage_key);
    m_current_write.clear();

    // NB: A write that the database could not take is undone in the writer's mirror, as a refused set is.
    if (!succeeded)
        refuse_write(listener, id, *area);
    else
        listener.storage_area_write_acknowledged(id);
}

void StorageAreaRegistry::Area::load_sizes(Vector<StorageItem> const& items)
{
    usage = 0;
    item_sizes.clear();
    for (auto const& item : items) {
        auto size = Web::StorageAPI::storage_quota_size(item.key) + Web::StorageAPI::storage_quota_size(item.value);
        item_sizes.set(item.key, size);
        usage += size;
    }
}

Optional<u64> StorageAreaRegistry::usage_excluding_key(Badge<StorageJar>, StorageJar& jar, StorageLocation const& key)
{
    // did_change keeps the sizes current for writes through this jar. A commit
    // from a different SQLite connection requires a fresh measurement instead.
    auto* area = area_for(jar, { key.storage_endpoint, key.storage_key });
    if (!area)
        return {};
    auto version = jar.data_version({});
    if (!version.has_value())
        return {};
    if (area->data_version != version) {
        // Refresh once per external commit. Otherwise the rest of the site's
        // writes would fall back to a SQL sum until a new listener connected.
        auto items = jar.get_all_items(key.storage_endpoint, key.storage_key);
        if (items.is_error())
            return {};
        area->load_sizes(items.value());
        area->data_version = version;
    }
    return area->usage - area->item_sizes.get(key.bottle_key).value_or(0);
}

void StorageAreaRegistry::did_change(Badge<StorageJar>, StorageJar& jar, StorageChange const& change)
{
    Optional<String> writer_url;
    StorageAreaListener* writer = nullptr;
    if (m_current_write.has_value()) {
        writer = m_current_write->writer;
        writer_url = m_current_write->url;
    }

    if (auto* area = area_for(jar, { change.storage_endpoint, change.storage_key })) {
        Optional<Vector<StorageItem>> reset_items;
        if (change.type == StorageChange::Type::Reset) {
            area->data_version.clear();
            auto version = jar.data_version({});
            if (auto items = jar.get_all_items(change.storage_endpoint, change.storage_key); !items.is_error()) {
                reset_items = items.release_value();
                area->load_sizes(*reset_items);
                area->data_version = version;
            }
        } else if (change.type == StorageChange::Type::Cleared) {
            area->item_sizes.clear();
            area->usage = 0;
        } else {
            area->usage -= area->item_sizes.take(*change.key).value_or(0);
            if (change.new_value.has_value()) {
                auto size = Web::StorageAPI::storage_quota_size(*change.key) + Web::StorageAPI::storage_quota_size(*change.new_value);
                area->item_sizes.set(*change.key, size);
                area->usage += size;
            }
        }

        // The writer already applied its own change; everyone else learns of it here, each under its own id.
        for (auto const& listener_id : area->listener_ids) {
            auto* listener = listener_id.key;
            if (listener == writer)
                continue;
            if (change.type == StorageChange::Type::Reset) {
                // NB: A mirror whose bottle cannot be read keeps what it shows rather than be told the bottle is empty.
                if (reset_items.has_value())
                    listener->storage_area_reset(listener_id.value, *reset_items);
            } else {
                listener->storage_area_changed(listener_id.value, change.key, change.old_value, change.new_value, writer_url.value_or(change.storage_key));
            }
        }
    }

    if (on_change_for_devtools)
        on_change_for_devtools(jar, change);
}

}
