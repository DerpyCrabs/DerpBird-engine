/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "RuneBookmarks.h"

#include <AK/AnyOf.h>
#include <AK/Atomic.h>
#include <AK/Base64.h>
#include <AK/Enumerate.h>
#include <AK/JsonArray.h>
#include <AK/LexicalPath.h>
#include <AK/Mutex.h>
#include <AK/NumericLimits.h>
#include <AK/Random.h>
#include <AK/RefCounted.h>
#include <AK/ScopeGuard.h>
#include <LibCore/Directory.h>
#include <LibCore/EventLoop.h>
#include <LibCore/File.h>
#include <LibCore/System.h>
#include <LibCore/Timer.h>
#include <LibDatabase/Database.h>
#include <LibFileSystem/FileSystem.h>
#include <LibGfx/ImageFormats/PNGWriter.h>
#include <LibHTTP/HeaderList.h>
#include <LibURL/Parser.h>
#include <LibWebView/AutocompleteRanker.h>
#include <LibWebView/ExtensionPlaces.h>
#include <LibWebView/URL.h>
#include <LibWebView/Utilities.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>

namespace Ladybird {

static constexpr auto VERSION_KEY = "version"sv;
static constexpr auto ITEMS_KEY = "items"sv;
static constexpr auto TYPE_KEY = "type"sv;
static constexpr auto ID_KEY = "id"sv;
static constexpr auto URL_KEY = "url"sv;
static constexpr auto TITLE_KEY = "title"sv;
static constexpr auto FAVICON_KEY = "favicon"sv;
static constexpr auto FAVICON_HASH_KEY = "faviconHash"sv;
static constexpr auto FAVICON_IS_SITE_FALLBACK_KEY = "faviconIsSiteFallback"sv;
static constexpr auto CHILDREN_KEY = "children"sv;
static constexpr auto DATE_ADDED_KEY = "dateAdded"sv;
static constexpr auto LAST_MODIFIED_KEY = "lastModified"sv;

static constexpr auto TYPE_BOOKMARK = "bookmark"sv;
static constexpr auto TYPE_FOLDER = "folder"sv;

static constexpr size_t DEFAULT_HISTORY_PAGE_SIZE = 50;
static constexpr size_t MAX_HISTORY_PAGE_SIZE = 100;
static constexpr size_t MAX_BOOKMARK_FOLDER_DEPTH = 64;
static constexpr i64 BOOKMARK_PERSIST_DEBOUNCE_MS = 500;

static Atomic<u64> s_next_request_id { 1 };

struct BookmarkStoreKey {
    ByteString config_directory;
    ByteString data_directory;
    bool uses_sql_database { false };

    bool operator==(BookmarkStoreKey const&) const = default;
};

}

namespace AK {

template<>
struct Traits<Ladybird::BookmarkStoreKey> : public DefaultTraits<Ladybird::BookmarkStoreKey> {
    static unsigned hash(Ladybird::BookmarkStoreKey const& key)
    {
        unsigned h = pair_int_hash(key.config_directory.hash(), key.data_directory.hash());
        return pair_int_hash(h, key.uses_sql_database ? 1u : 0u);
    }
};

}

namespace Ladybird {

static ErrorOr<void> write_json_file_atomically(ByteString const& path, JsonValue const& value)
{
    auto directory = LexicalPath { path }.parent();
    TRY(Core::Directory::create(directory, Core::Directory::CreateDirectories::Yes));

    auto temp_path = ByteString::formatted("{}.{}.tmp", path, generate_random_uuid());
    auto cleanup = ArmedScopeGuard([&] {
        (void)FileSystem::remove(temp_path, FileSystem::RecursionMode::Disallowed);
    });

    {
        auto file = TRY(Core::File::open(temp_path, Core::File::OpenMode::Write));
        TRY(file->write_until_depleted(value.serialized()));
        if (::fsync(file->fd()) < 0)
            return Error::from_syscall("fsync"sv, errno);
    }

    TRY(Core::System::rename(temp_path, path));
    cleanup.disarm();
    return {};
}

template<typename ItemList>
static Optional<CopyConst<ItemList, typename ItemList::ValueType>&> find_bookmark_by_url_impl(ItemList& items, URL::URL const& url)
{
    for (auto& item : items) {
        if (item.is_bookmark() && item.bookmark().url == url)
            return item;
        if (item.is_folder()) {
            if (auto found = find_bookmark_by_url_impl(item.folder().children, url); found.has_value())
                return found;
        }
    }
    return {};
}

template<typename ItemList>
static Optional<CopyConst<ItemList, typename ItemList::ValueType>&> find_item_by_id_impl(ItemList& items, StringView id)
{
    for (auto& item : items) {
        if (item.id == id)
            return item;
        if (item.is_folder()) {
            if (auto found = find_item_by_id_impl(item.folder().children, id); found.has_value())
                return found;
        }
    }
    return {};
}

static Vector<RuneBookmarks::BookmarkItem>& find_target_folder(Vector<RuneBookmarks::BookmarkItem>& items, Optional<String const&> target_folder_id)
{
    if (target_folder_id.has_value()) {
        if (auto target = find_item_by_id_impl(items, *target_folder_id); target.has_value() && target->is_folder())
            return target->folder().children;
    }
    return items;
}

static Optional<Vector<RuneBookmarks::BookmarkItem>&> find_containing_item_list_impl(Vector<RuneBookmarks::BookmarkItem>& items, StringView id)
{
    for (auto& item : items) {
        if (!item.is_folder())
            continue;
        auto& children = item.folder().children;
        for (auto const& child : children) {
            if (child.id == id)
                return children;
        }
        if (auto found = find_containing_item_list_impl(children, id); found.has_value())
            return found;
    }
    return {};
}

static Optional<Optional<String>> find_parent_folder_id_impl(ReadonlySpan<RuneBookmarks::BookmarkItem> items, StringView id, Optional<String> current_parent)
{
    for (auto const& item : items) {
        if (item.id == id)
            return current_parent;
        if (item.is_folder()) {
            if (auto found = find_parent_folder_id_impl(item.folder().children, id, item.id); found.has_value())
                return found;
        }
    }
    return {};
}

static bool is_descendant_of(RuneBookmarks::BookmarkItem const& ancestor, StringView descendant_id)
{
    if (!ancestor.is_folder())
        return false;
    for (auto const& child : ancestor.folder().children) {
        if (child.id == descendant_id || is_descendant_of(child, descendant_id))
            return true;
    }
    return false;
}

static void for_each_bookmark_mutable(Vector<RuneBookmarks::BookmarkItem>& items, auto const& callback)
{
    for (auto& item : items) {
        if (item.is_folder())
            for_each_bookmark_mutable(item.folder().children, callback);
        else
            callback(item);
    }
}

static void collect_hashes_impl(ReadonlySpan<RuneBookmarks::BookmarkItem> items, HashTable<String>& hashes)
{
    for (auto const& item : items) {
        if (item.is_bookmark()) {
            if (item.bookmark().favicon_hash.has_value())
                hashes.set(*item.bookmark().favicon_hash);
        } else if (item.is_folder()) {
            collect_hashes_impl(item.folder().children, hashes);
        }
    }
}

static void append_autocomplete_bookmarks_impl(
    Vector<WebView::AutocompleteBookmark>& out,
    ReadonlySpan<RuneBookmarks::BookmarkItem> items,
    Optional<String> const& parent_folder,
    Function<Optional<ByteBuffer>(String const&)> const& read_favicon)
{
    for (auto const& item : items) {
        if (item.is_bookmark()) {
            auto const& bookmark = item.bookmark();
            out.append({
                .url = bookmark.url.serialize(URL::ExcludeFragment::Yes),
                .title = bookmark.title,
                .folder = parent_folder,
                .favicon_png = bookmark.favicon_hash.has_value() ? read_favicon(*bookmark.favicon_hash) : OptionalNone {},
            });
            continue;
        }

        auto folder = parent_folder;
        if (item.folder().title.has_value() && !item.folder().title->is_empty()) {
            folder = parent_folder.has_value()
                ? MUST(String::formatted("{} / {}", *parent_folder, *item.folder().title))
                : *item.folder().title;
        }
        append_autocomplete_bookmarks_impl(out, item.folder().children, folder, read_favicon);
    }
}

static Vector<RuneBookmarks::BookmarkItem> parse_items(JsonArray const& array, bool regenerate_ids = false, size_t depth = 0)
{
    Vector<RuneBookmarks::BookmarkItem> items;
    if (depth >= MAX_BOOKMARK_FOLDER_DEPTH)
        return items;
    items.ensure_capacity(array.size());

    array.for_each([&](JsonValue const& value) {
        if (!value.is_object())
            return;
        auto const& object = value.as_object();

        String item_id;
        if (regenerate_ids) {
            item_id = generate_random_uuid();
        } else {
            auto id = object.get_string(ID_KEY);
            if (!id.has_value())
                return;
            item_id = id.release_value();
        }

        auto type = object.get_string(TYPE_KEY);
        auto title = object.get_string(TITLE_KEY);

        auto date_added = UnixDateTime {};
        if (auto date_added_ms = object.get_integer<i64>(DATE_ADDED_KEY); date_added_ms.has_value())
            date_added = UnixDateTime::from_milliseconds_since_epoch(*date_added_ms);

        auto last_modified = UnixDateTime {};
        if (auto last_modified_ms = object.get_integer<i64>(LAST_MODIFIED_KEY); last_modified_ms.has_value())
            last_modified = UnixDateTime::from_milliseconds_since_epoch(*last_modified_ms);

        if (type == TYPE_BOOKMARK) {
            auto url_string = object.get_string(URL_KEY);
            if (!url_string.has_value())
                return;

            auto url = URL::Parser::basic_parse(*url_string);
            if (!url.has_value())
                return;

            auto favicon_hash = object.get_string(FAVICON_HASH_KEY).copy();
            items.empend(
                move(item_id),
                date_added,
                last_modified,
                RuneBookmarks::BookmarkItem::Bookmark {
                    .url = url.release_value(),
                    .title = title.copy(),
                    .favicon_hash = move(favicon_hash),
                    .favicon_is_site_fallback = object.get_bool(FAVICON_IS_SITE_FALLBACK_KEY).value_or(false),
                });
        } else if (type == TYPE_FOLDER) {
            Vector<RuneBookmarks::BookmarkItem> children;
            if (auto children_array = object.get_array(CHILDREN_KEY); children_array.has_value())
                children = parse_items(*children_array, regenerate_ids, depth + 1);

            items.empend(
                move(item_id),
                date_added,
                last_modified,
                RuneBookmarks::BookmarkItem::Folder {
                    .title = title.copy(),
                    .children = move(children),
                });
        }
    });

    return items;
}

static Vector<RuneBookmarks::BookmarkItem> create_default_bookmarks()
{
    auto now = UnixDateTime::now();
    return {
        {
            .id = generate_random_uuid(),
            .date_added = now,
            .last_modified = now,
            .data = RuneBookmarks::BookmarkItem::Bookmark {
                .url = URL::Parser::basic_parse("https://ladybird.org/"sv).release_value(),
                .title = "Ladybird"_string,
                .favicon_hash = {},
                .favicon_is_site_fallback = false,
            },
        },
        {
            .id = generate_random_uuid(),
            .date_added = now,
            .last_modified = now,
            .data = RuneBookmarks::BookmarkItem::Bookmark {
                .url = URL::Parser::basic_parse("https://github.com/LadybirdBrowser/ladybird"sv).release_value(),
                .title = "Ladybird GitHub"_string,
                .favicon_hash = {},
                .favicon_is_site_fallback = false,
            },
        },
        {
            .id = generate_random_uuid(),
            .date_added = now,
            .last_modified = now,
            .data = RuneBookmarks::BookmarkItem::Bookmark {
                .url = URL::Parser::basic_parse("https://discord.com/invite/nvfjVJ4Svh"sv).release_value(),
                .title = "Ladybird Discord"_string,
                .favicon_hash = {},
                .favicon_is_site_fallback = false,
            },
        },
    };
}

struct RuneBookmarks::SharedStore final
    : public RefCounted<SharedStore>
    , public Weakable<SharedStore> {
    AK_MAKE_NONCOPYABLE(SharedStore);
    AK_MAKE_NONMOVABLE(SharedStore);

public:
    AK_ALLOC_WITH_KMALLOC;

    struct Registry {
        Mutex mutex;
        HashMap<BookmarkStoreKey, WeakPtr<SharedStore>> stores;
    };

    static Registry& registry()
    {
        static Registry instance;
        return instance;
    }

    static NonnullRefPtr<SharedStore> obtain(Hub::InitialState const& state)
    {
        BookmarkStoreKey key {
            .config_directory = state.config_directory,
            .data_directory = state.data_directory,
            .uses_sql_database = state.uses_sql_database,
        };

        auto& reg = registry();
        MutexLocker locker(reg.mutex);
        if (auto it = reg.stores.find(key); it != reg.stores.end()) {
            if (auto existing = it->value.strong_ref())
                return existing.release_nonnull();
        }

        auto store = adopt_ref(*new SharedStore(key));
        store->initialize(state);
        reg.stores.set(move(key), store->make_weak_ptr());
        return store;
    }

    ~SharedStore()
    {
        {
            MutexLocker locker(mutex);
            flush_bookmarks_locked();
        }
        auto& reg = registry();
        MutexLocker locker(reg.mutex);
        if (auto it = reg.stores.find(key); it != reg.stores.end() && it->value.unsafe_ptr() == this)
            reg.stores.remove(it);
    }

    void add_observer(RuneBookmarks& observer)
    {
        MutexLocker locker(mutex);
        observers.remove_all_matching([&](auto const& weak) {
            return !weak || weak.ptr() == &observer;
        });
        observers.append(observer.make_weak_ptr());
    }

    void remove_observer(RuneBookmarks& observer)
    {
        MutexLocker locker(mutex);
        observers.remove_all_matching([&](auto const& weak) {
            return !weak || weak.ptr() == &observer;
        });
    }

    RuneBookmarks* any_live_observer()
    {
        MutexLocker locker(mutex);
        observers.remove_all_matching([](auto const& weak) { return !weak; });
        for (auto const& weak : observers) {
            if (weak && weak->m_started)
                return weak.ptr();
        }
        return nullptr;
    }

    Optional<ByteBuffer> cached_favicon_png_locked(String const& favicon_hash) const
    {
        if (auto favicon = favicons.get(favicon_hash); favicon.has_value())
            return *favicon;
        return {};
    }

    bool cache_favicon_locked(String const& favicon_hash)
    {
        if (favicons.contains(favicon_hash) || !favicon_store)
            return false;

        auto favicon = favicon_store->favicon_png(favicon_hash);
        if (!favicon.has_value())
            return false;

        favicons.set(favicon_hash, favicon.release_value());
        return true;
    }

    void read_missing_favicons_locked()
    {
        HashTable<String> hashes;
        collect_hashes_impl(items, hashes);
        for (auto const& hash : hashes)
            cache_favicon_locked(hash);
    }

    void prune_unused_favicons_locked()
    {
        HashTable<String> referenced;
        collect_hashes_impl(items, referenced);
        favicons.remove_all_matching([&](String const& hash, ByteBuffer const&) {
            return !referenced.contains(hash);
        });
    }

    static JsonObject serialize_item_locked(BookmarkItem const& item, SharedStore const* favicon_owner)
    {
        JsonObject object;
        object.set(ID_KEY, item.id);
        object.set(DATE_ADDED_KEY, item.date_added.milliseconds_since_epoch());
        object.set(LAST_MODIFIED_KEY, item.last_modified.milliseconds_since_epoch());

        item.data.visit(
            [&](BookmarkItem::Bookmark const& bookmark) {
                object.set(TYPE_KEY, TYPE_BOOKMARK);
                object.set(URL_KEY, bookmark.url.serialize());

                if (bookmark.title.has_value())
                    object.set(TITLE_KEY, *bookmark.title);

                if (bookmark.favicon_hash.has_value()) {
                    object.set(FAVICON_HASH_KEY, *bookmark.favicon_hash);
                    if (bookmark.favicon_is_site_fallback)
                        object.set(FAVICON_IS_SITE_FALLBACK_KEY, true);

                    if (favicon_owner) {
                        if (auto favicon_png = favicon_owner->cached_favicon_png_locked(*bookmark.favicon_hash); favicon_png.has_value()) {
                            if (auto encoded = encode_base64(favicon_png->bytes()); !encoded.is_error())
                                object.set(FAVICON_KEY, encoded.release_value());
                        }
                    }
                }
            },
            [&](BookmarkItem::Folder const& folder) {
                object.set(TYPE_KEY, TYPE_FOLDER);

                if (folder.title.has_value())
                    object.set(TITLE_KEY, *folder.title);

                JsonArray children;
                children.ensure_capacity(folder.children.size());
                for (auto const& child : folder.children)
                    children.must_append(serialize_item_locked(child, favicon_owner));

                object.set(CHILDREN_KEY, move(children));
            });

        return object;
    }

    JsonValue serialize_items_locked(bool include_favicons) const
    {
        JsonArray result;
        result.ensure_capacity(items.size());
        auto const* owner = include_favicons ? this : nullptr;
        for (auto const& item : items)
            result.must_append(serialize_item_locked(item, owner));
        return result;
    }

    JsonValue serialize_items(bool include_favicons) const
    {
        MutexLocker locker(mutex);
        return serialize_items_locked(include_favicons);
    }

    JsonValue serialize_store_locked() const
    {
        JsonObject root;
        root.set(VERSION_KEY, 2);
        root.set(ITEMS_KEY, serialize_items_locked(false));
        return root;
    }

    void persist_bookmarks_locked()
    {
        if (bookmarks_path.is_empty())
            return;
        bookmarks_dirty = true;
        if (!persist_timer->is_active())
            persist_timer->start(AK::Duration::from_milliseconds(BOOKMARK_PERSIST_DEBOUNCE_MS));
    }

    void flush_bookmarks_locked()
    {
        persist_timer->stop();
        if (!bookmarks_dirty || bookmarks_path.is_empty())
            return;

        auto root = serialize_store_locked();
        if (auto result = write_json_file_atomically(bookmarks_path, root); result.is_error())
            warnln("Unable to persist Ladybird bookmarks: {}", result.error());
        else
            bookmarks_dirty = false;
    }

    void flush_bookmarks()
    {
        MutexLocker locker(mutex);
        flush_bookmarks_locked();
    }

    void rebuild_autocomplete_bookmarks_locked()
    {
        autocomplete_bookmarks.clear();
        append_autocomplete_bookmarks_impl(autocomplete_bookmarks, items, {}, [this](String const& hash) {
            return cached_favicon_png_locked(hash);
        });
    }

    bool is_bookmarked_locked(URL::URL const& url) const
    {
        return find_bookmark_by_url_impl(items, url).has_value();
    }

    Optional<BookmarkItem const&> find_bookmark_by_url_locked(URL::URL const& url) const
    {
        return find_bookmark_by_url_impl(items, url);
    }

    Optional<BookmarkItem const&> find_item_by_id_locked(StringView id) const
    {
        return find_item_by_id_impl(items, id);
    }

    Optional<BookmarkItem&> find_mutable_item_by_id_locked(StringView id)
    {
        return find_item_by_id_impl(items, id);
    }

    Optional<Vector<BookmarkItem>&> find_containing_item_list_locked(StringView id)
    {
        for (auto const& item : items) {
            if (item.id == id)
                return items;
        }
        return find_containing_item_list_impl(items, id);
    }

    Optional<String> find_parent_folder_id_locked(StringView id) const
    {
        auto found = find_parent_folder_id_impl(items, id, {});
        return found.value_or(Optional<String> {});
    }

    void load_cached_favicon_locked(BookmarkItem::Bookmark& bookmark, Optional<ViewFavicon> const& view_favicon)
    {
        if (bookmark.favicon_hash.has_value() && !bookmark.favicon_is_site_fallback)
            return;

        auto find_page_favicon = [this](URL::URL const& url) -> Optional<ByteBuffer> {
            if (auto entry = history_store->entry_for_url(url); entry.has_value() && !entry->favicon_root_site.has_value())
                return move(entry->favicon_png);
            return {};
        };

        auto page_url = WebView::favicon_page_url(bookmark.url);
        auto page_favicon = find_page_favicon(bookmark.url);
        if (!page_favicon.has_value() && bookmark.url.includes_credentials())
            page_favicon = find_page_favicon(page_url);
        if (page_favicon.has_value()) {
            if (auto hash = favicon_store->add_favicon(page_favicon.release_value()); hash.has_value()) {
                bookmark.favicon_hash = move(hash);
                bookmark.favicon_is_site_fallback = false;
                return;
            }
        }

        if (bookmark.favicon_hash.has_value())
            return;

        if (auto favicon = history_store->root_favicon_for_url(bookmark.url); favicon.has_value()) {
            bookmark.favicon_hash = favicon_store->add_favicon(favicon.release_value());
            bookmark.favicon_is_site_fallback = bookmark.favicon_hash.has_value();
            return;
        }

        if (view_favicon.has_value() && view_favicon->url.has_value() && view_favicon->hash.has_value()) {
            if (WebView::favicon_page_url(*view_favicon->url).equals(page_url, URL::ExcludeFragment::Yes)) {
                bookmark.favicon_hash = view_favicon->hash;
                bookmark.favicon_is_site_fallback = view_favicon->is_root;
            }
        }
    }

    void add_bookmark_locked(URL::URL url, Optional<String> title, Optional<String> favicon_hash, Optional<String const&> target_folder_id, bool favicon_is_site_fallback, Optional<ViewFavicon> const& view_favicon)
    {
        BookmarkItem::Bookmark data {
            .url = move(url),
            .title = move(title),
            .favicon_hash = move(favicon_hash),
            .favicon_is_site_fallback = favicon_is_site_fallback,
        };
        load_cached_favicon_locked(data, view_favicon);

        if (data.favicon_hash.has_value())
            cache_favicon_locked(*data.favicon_hash);

        auto now = UnixDateTime::now();
        BookmarkItem item {
            .id = generate_random_uuid(),
            .date_added = now,
            .last_modified = now,
            .data = move(data),
        };

        find_target_folder(items, target_folder_id).append(move(item));
    }

    String add_folder_locked(Optional<String> title, Optional<String const&> target_folder_id)
    {
        auto now = UnixDateTime::now();
        BookmarkItem item {
            .id = generate_random_uuid(),
            .date_added = now,
            .last_modified = now,
            .data = BookmarkItem::Folder {
                .title = move(title),
                .children = {},
            },
        };

        auto id = item.id;
        find_target_folder(items, target_folder_id).append(move(item));
        return id;
    }

    bool edit_bookmark_locked(StringView id, URL::URL url, Optional<String> title, Optional<String> favicon_hash, bool favicon_is_site_fallback)
    {
        auto item = find_mutable_item_by_id_locked(id);
        if (!item.has_value() || !item->is_bookmark())
            return false;

        auto& bookmark = item->bookmark();
        bool favicon_changed = false;
        if (!bookmark.url.equals(url, URL::ExcludeFragment::Yes)) {
            if (favicon_hash.has_value())
                cache_favicon_locked(*favicon_hash);
            favicon_changed = bookmark.favicon_hash != favicon_hash;
            bookmark.favicon_hash = move(favicon_hash);
            bookmark.favicon_is_site_fallback = favicon_is_site_fallback;
        }

        bookmark.url = move(url);
        bookmark.title = move(title);
        item->last_modified = UnixDateTime::now();
        if (favicon_changed)
            prune_unused_favicons_locked();
        return true;
    }

    bool edit_folder_locked(StringView id, Optional<String> title)
    {
        auto item = find_mutable_item_by_id_locked(id);
        if (!item.has_value() || !item->is_folder())
            return false;

        item->folder().title = move(title);
        item->last_modified = UnixDateTime::now();
        return true;
    }

    bool move_item_locked(StringView id, Optional<String const&> target_folder_id, size_t index)
    {
        if (target_folder_id.has_value()) {
            if (id == *target_folder_id)
                return false;
            auto item = find_item_by_id_locked(id);
            if (!item.has_value())
                return false;
            if (is_descendant_of(*item, *target_folder_id))
                return false;
        }

        auto source_list = find_containing_item_list_locked(id);
        if (!source_list.has_value())
            return false;

        bool same_list = &source_list.value() == &find_target_folder(items, target_folder_id);

        Optional<BookmarkItem> moved_item;
        Optional<size_t> item_index;
        for (auto [i, item] : enumerate(*source_list)) {
            if (item.id == id) {
                moved_item = move(item);
                item_index = i;
                source_list->remove(i);
                break;
            }
        }
        if (!moved_item.has_value())
            return false;

        if (same_list && *item_index < index && index > 0)
            --index;

        auto& target_list = find_target_folder(items, target_folder_id);
        index = min(index, target_list.size());
        target_list.insert(index, moved_item.release_value());
        target_list[index].last_modified = UnixDateTime::now();
        return true;
    }

    bool remove_item_locked(StringView id)
    {
        auto containing = find_containing_item_list_locked(id);
        if (!containing.has_value())
            return false;

        bool removed = containing->remove_all_matching([&](auto const& item) { return item.id == id; });
        if (removed)
            prune_unused_favicons_locked();
        return removed;
    }

    bool import_items_locked(JsonArray const& items_array)
    {
        auto imported = parse_items(items_array, true, 1);
        if (imported.is_empty())
            return false;

        auto now = UnixDateTime::now();
        items.append({
            .id = generate_random_uuid(),
            .date_added = now,
            .last_modified = now,
            .data = BookmarkItem::Folder {
                .title = "Imported Bookmarks"_string,
                .children = move(imported),
            },
        });

        read_missing_favicons_locked();
        return true;
    }

    bool update_bookmark_favicon_locked(URL::URL const& page_url, String const& favicon_hash, Optional<URL::URL const&> icon_url, ReadonlySpan<URL::URL> redirect_sources)
    {
        auto normalized_page_url = WebView::favicon_page_url(page_url);
        Optional<String> root_site;
        if (icon_url.has_value() && WebView::is_root_favicon(page_url, *icon_url))
            root_site = WebView::favicon_site_key(page_url);

        bool favicon_is_referenced = false;
        bool changed = false;
        for_each_bookmark_mutable(items, [&](BookmarkItem& item) {
            auto& bookmark = item.bookmark();
            favicon_is_referenced |= bookmark.favicon_hash == favicon_hash;

            auto normalized_bookmark_url = WebView::favicon_page_url(bookmark.url);
            auto matches_page = normalized_bookmark_url.equals(normalized_page_url, URL::ExcludeFragment::Yes)
                || any_of(redirect_sources, [&](auto const& source) {
                       return normalized_bookmark_url.equals(WebView::favicon_page_url(source), URL::ExcludeFragment::Yes);
                   });
            auto matches_site = root_site.has_value() && root_site == WebView::favicon_site_key(bookmark.url);
            if (!matches_page) {
                if (!matches_site)
                    return;
                if (!bookmark.favicon_is_site_fallback && bookmark.favicon_hash.has_value() && favicons.contains(*bookmark.favicon_hash))
                    return;
            }

            favicon_is_referenced = true;
            if (bookmark.favicon_hash == favicon_hash && bookmark.favicon_is_site_fallback == matches_site)
                return;

            bookmark.favicon_hash = favicon_hash;
            bookmark.favicon_is_site_fallback = matches_site;
            item.last_modified = UnixDateTime::now();
            changed = true;
        });

        if (!favicon_is_referenced)
            return false;

        auto became_available = cache_favicon_locked(favicon_hash);
        if (changed)
            persist_bookmarks_locked();
        return changed || became_available;
    }

    void notify_bookmarks_changed(WeakPtr<RuneBookmarks> preferred_sender = {})
    {
        NonnullRefPtr<SharedStore> self_guard { *this };

        struct BookmarkPageTarget {
            u64 web_ui_id { 0 };
            WebView::IsPrivate is_private { WebView::IsPrivate::No };
        };

        Vector<WeakPtr<RuneBookmarks>> live_observers;
        Vector<BookmarkPageTarget> bookmark_pages;
        {
            MutexLocker locker(mutex);
            rebuild_autocomplete_bookmarks_locked();

            observers.remove_all_matching([](auto const& weak) { return !weak; });
            live_observers.ensure_capacity(observers.size());
            for (auto const& weak : observers)
                live_observers.unchecked_append(weak);

            for (auto const& [web_ui_id, page] : web_ui_pages) {
                if (page.kind == WebUIPage::Kind::Bookmarks)
                    bookmark_pages.append({ web_ui_id, page.is_private });
            }
        }

        if (!bookmark_pages.is_empty()) {
            auto* sender = (preferred_sender && preferred_sender->m_started) ? preferred_sender.ptr() : any_live_observer();
            if (sender) {
                for (auto const& target : bookmark_pages)
                    sender->send_bookmarks_page_state(target.web_ui_id, target.is_private);
            }
        }

        for (auto const& weak : live_observers) {
            if (weak && weak->m_started)
                weak->handle_shared_bookmarks_changed();
        }
    }

    BookmarkStoreKey key;
    mutable RecursiveMutex mutex;

    OwnPtr<WebView::FaviconStore> favicon_store;
    OwnPtr<WebView::HistoryStore> history_store;
    OwnPtr<WebView::AutocompleteService> autocomplete_service;

    ByteString bookmarks_path;
    bool bookmarks_dirty { false };
    NonnullRefPtr<Core::Timer> persist_timer { Core::Timer::create() };
    Vector<BookmarkItem> items;
    HashMap<String, ByteBuffer> favicons;
    Vector<WebView::AutocompleteBookmark> autocomplete_bookmarks;
    HashMap<u64, WebUIPage> web_ui_pages;
    Vector<WeakPtr<RuneBookmarks>> observers;

private:
    explicit SharedStore(BookmarkStoreKey store_key)
        : key(move(store_key))
    {
        persist_timer->set_single_shot(true);
        persist_timer->on_timeout = [this] {
            MutexLocker locker(mutex);
            flush_bookmarks_locked();
        };
    }

    void initialize(Hub::InitialState const& state)
    {
        MutexLocker locker(mutex);
        init_history_store_locked(state.data_directory, state.uses_sql_database);

        ByteString path;
        if (!state.config_directory.is_empty())
            path = LexicalPath::join(state.config_directory, "Bookmarks.json"sv).string();
        load_bookmarks_locked(move(path));
        rebuild_autocomplete_bookmarks_locked();
    }

    void init_history_store_locked(ByteString const& data_directory, bool uses_sql_database)
    {
        auto create_autocomplete_service = [&](Optional<ByteString> history_database_directory) {
            autocomplete_service = make<WebView::AutocompleteService>(Core::EventLoop::current(), move(history_database_directory));
        };

        if (!uses_sql_database || data_directory.is_empty()) {
            favicon_store = WebView::FaviconStore::create();
            history_store = WebView::HistoryStore::create_disabled();
            create_autocomplete_service({});
            return;
        }

        auto created = [&]() -> ErrorOr<bool> {
            auto database = TRY(Database::Database::create(data_directory, "History"sv));
            auto favicons_outcome = TRY(WebView::FaviconStore::migrate_schema(database, Database::MigrationMode::CheckOnly));
            auto history_outcome = TRY(WebView::HistoryStore::migrate_schema(database, Database::MigrationMode::CheckOnly));
            if (favicons_outcome != Database::MigrationOutcome::Success || history_outcome != Database::MigrationOutcome::Success)
                return false;
            if (TRY(WebView::FaviconStore::migrate_schema(database)) != Database::MigrationOutcome::Success)
                return false;
            if (TRY(WebView::HistoryStore::migrate_schema(database)) != Database::MigrationOutcome::Success)
                return false;
            favicon_store = TRY(WebView::FaviconStore::create(database));
            history_store = TRY(WebView::HistoryStore::create(database));
            return true;
        }();

        if (!created.is_error() && created.value()) {
            create_autocomplete_service(data_directory);
            return;
        }

        if (created.is_error())
            dbgln("RuneBookmarks: unable to open History database: {}", created.error());
        else
            dbgln("RuneBookmarks: History database has newer schema; favicons and history will not be persisted this session");

        favicon_store = WebView::FaviconStore::create();
        history_store = WebView::HistoryStore::create(*favicon_store);
        create_autocomplete_service({});
    }

    void load_bookmarks_locked(ByteString path)
    {
        bookmarks_path = move(path);
        items.clear();

        if (bookmarks_path.is_empty()) {
            items = create_default_bookmarks();
            return;
        }

        if (!FileSystem::exists(bookmarks_path)) {
            items = create_default_bookmarks();
            read_missing_favicons_locked();
            bookmarks_dirty = true;
            flush_bookmarks_locked();
            return;
        }

        auto bookmarks_json = WebView::read_json_file(bookmarks_path);
        if (bookmarks_json.is_error()) {
            warnln("Unable to read Ladybird bookmarks: {}", bookmarks_json.error());
            auto st = Core::System::stat(bookmarks_path);
            if (!st.is_error() && st.value().st_size > 0) {
                auto backup_path = ByteString::formatted("{}.corrupt", bookmarks_path);
                if (auto res = Core::System::rename(bookmarks_path, backup_path); res.is_error())
                    warnln("Unable to back up corrupt Ladybird bookmarks: {}", res.error());
            }
            return;
        }

        if (auto parsed_items = bookmarks_json.value().get_array(ITEMS_KEY); parsed_items.has_value())
            items = parse_items(*parsed_items);

        read_missing_favicons_locked();
    }
};

RuneBookmarks::RuneBookmarks(HubServerEndpoint::Proxy& hub)
    : m_hub(hub)
{
}

RuneBookmarks::~RuneBookmarks()
{
    teardown(true);
}

void RuneBookmarks::teardown(bool clear_on_change)
{
    m_started = false;
    if (clear_on_change)
        on_change = nullptr;
    close_dialog();

    // Destroy Autocomplete while m_pending_requests, m_autocomplete_host,
    // m_settings, and m_shared (owning AutocompleteService) are still alive.
    m_autocomplete.clear();

    auto pending = move(m_pending_requests);
    for (auto const& [request_id, _] : pending)
        m_hub.async_stop_request(request_id);

    m_autocomplete_host.clear();
    m_view_favicons.clear();
    m_address_suggestions = JsonValue {};

    if (m_shared) {
        if (!m_is_private)
            m_shared->flush_bookmarks();
        m_shared->remove_observer(*this);
        m_shared.clear();
    }

    m_private_favicon_store.clear();
    m_settings.clear();
}

WebView::AutocompleteService& RuneBookmarks::AutocompleteHostImpl::autocomplete_service()
{
    return *m_owner.m_shared->autocomplete_service;
}

Function<void()> RuneBookmarks::AutocompleteHostImpl::fetch_remote_suggestions(
    WebView::SearchEngine const& engine,
    String const& query,
    WebView::IsPrivate is_private,
    Function<void(RemoteResponse)> on_response)
{
    auto request_id = s_next_request_id.fetch_add(1, MemoryOrder::memory_order_relaxed);
    m_owner.m_pending_requests.set(request_id, move(on_response));
    m_owner.m_hub.async_fetch_search_suggestions(request_id, engine.name, query, is_private);
    return [weak = m_owner.make_weak_ptr(), request_id] {
        if (weak && weak->m_pending_requests.remove(request_id))
            weak->m_hub.async_stop_request(request_id);
    };
}

WebView::FaviconStore& RuneBookmarks::active_favicon_store()
{
    return m_is_private ? *m_private_favicon_store : *m_shared->favicon_store;
}

void RuneBookmarks::start(Hub::InitialState const& state, bool is_private)
{
    if (m_started || m_shared || m_autocomplete)
        teardown(false);

    m_is_private = is_private;

    auto parsed_settings = JsonValue::from_string(state.settings_json);
    if (!parsed_settings.is_error() && parsed_settings.value().is_object())
        m_settings = make<WebView::Settings>(WebView::Settings::create_from_json(parsed_settings.value()));
    else
        m_settings = make<WebView::Settings>(WebView::Settings::create_from_json(JsonObject {}));

    m_shared = SharedStore::obtain(state);
    m_shared->add_observer(*this);
    m_private_favicon_store = WebView::FaviconStore::create();

    m_autocomplete_host = make<AutocompleteHostImpl>(*this);
    m_autocomplete = make<WebView::Autocomplete>(*m_autocomplete_host, is_private ? WebView::IsPrivate::Yes : WebView::IsPrivate::No);
    m_autocomplete->on_autocomplete_query_complete = [weak = make_weak_ptr()](u64 query, Vector<WebView::AutocompleteSuggestion> suggestions, WebView::AutocompleteResultKind) {
        if (!weak || !weak->m_started || query != weak->m_suggestion_query)
            return;

        JsonArray items;
        for (auto const& suggestion : suggestions) {
            if (suggestion.text == "about:derpbird"sv)
                continue;
            if (items.size() >= 8)
                break;

            JsonObject item;
            item.set("text"sv, suggestion.text);
            item.set("title"sv, suggestion.title.value_or(suggestion.text));
            if (suggestion.favicon_png.has_value()) {
                if (auto encoded = encode_base64(suggestion.favicon_png->bytes()); !encoded.is_error())
                    item.set("favicon"sv, MUST(String::formatted("data:image/png;base64,{}", encoded.value())));
            }
            if (suggestion.subtitle.has_value())
                item.set("subtitle"sv, *suggestion.subtitle);
            if (suggestion.can_be_automatically_selected)
                item.set("autoSelect"sv, true);
            if (suggestion.can_be_inline_completed)
                item.set("inlineComplete"sv, true);
            if (suggestion.is_verbatim)
                item.set("verbatim"sv, true);

            using Source = WebView::AutocompleteSuggestionSource;
            switch (suggestion.source) {
            case Source::Search:
                item.set("source"sv, "search"sv);
                break;
            case Source::History:
            case Source::Adaptive:
                item.set("source"sv, "history"sv);
                break;
            case Source::Bookmark:
                item.set("source"sv, "bookmark"sv);
                break;
            case Source::ChooseSearchEngine:
                item.set("source"sv, "settings"sv);
                break;
            default:
                item.set("source"sv, "page"sv);
                break;
            }
            items.must_append(move(item));
        }

        JsonObject result;
        result.set("query"sv, query);
        result.set("items"sv, move(items));
        weak->m_address_suggestions = JsonValue { move(result) };
        weak->notify_change();
    };

    m_hub.async_add_web_ui_page("bookmarks"_string, "Bookmarks"_string);
    m_hub.async_add_web_ui_page("history"_string, "History"_string);
    m_started = true;
}

bool RuneBookmarks::command(JsonObject const& data, u64 view_id, JsonObject const& tab_info)
{
    if (!m_started || !m_shared)
        return false;

    auto type = data.get_string("type"sv).value_or(String {});

    if (type == "tab.bookmark"sv) {
        open_bookmark_dialog(view_id, tab_info);
        return true;
    }

    if (type == "dialog.answer"sv)
        return handle_dialog_answer(data);

    if (type == "browser.suggest"sv) {
        auto input = data.get_string("input"sv);
        auto query = data.get_integer<u64>("query"sv);
        if (!input.has_value() || input->bytes().size() > 4096 || !query.has_value())
            return true;

        m_suggestion_query = *query;
        if (input->is_empty()) {
            m_autocomplete->cancel_pending_query();
            JsonObject empty_result;
            empty_result.set("query"sv, *query);
            empty_result.set("items"sv, JsonArray {});
            m_address_suggestions = JsonValue { move(empty_result) };
            notify_change();
        } else {
            auto bookmarks = bookmark_suggestions_for(*input, 8);
            m_autocomplete->query_autocomplete_engine(*query, *input, 8, move(bookmarks));
        }
        return true;
    }

    // Observe omnibox navigation commands to record engagement and transition without consuming them.
    if (type.is_one_of("tab.navigate-input"sv, "tab.create-input"sv, "tab.navigate"sv)) {
        if (m_autocomplete) {
            m_autocomplete->cancel_pending_query();
            ++m_suggestion_query;
            m_address_suggestions = JsonValue {};
        }
        if (type.is_one_of("tab.navigate-input"sv, "tab.create-input"sv)) {
            if (auto url = data.get_string("url"sv); url.has_value() && !url->is_empty()) {
                auto parsed = WebView::sanitize_url(*url, m_settings->search_engine_settings().engine);
                if (parsed.has_value() && !m_is_private)
                    record_address_engagement(data, *url, *parsed);
            }
        }
        if (type.is_one_of("tab.navigate"sv, "tab.navigate-input"sv) && view_id != 0)
            m_hub.async_view_set_next_history_visit_transition(view_id, WebView::HistoryVisitTransition::Omnibox);
        return false;
    }

    return false;
}

void RuneBookmarks::append_snapshot(JsonObject& state, u64 view_id, JsonObject const&)
{
    if (!m_started)
        return;

    if (!m_dialog_id.is_empty() && (m_dialog_view_id == 0 || m_dialog_view_id == view_id) && !state.has("dialog"sv))
        state.set("dialog"sv, m_dialog_state);

    state.set("addressSuggestions"sv, m_address_suggestions);
}

void RuneBookmarks::request_finished(u64 request_id, bool had_network_error, Optional<u32> response_code, Vector<HTTP::Header> response_headers, ByteString body)
{
    if (!m_started)
        return;

    auto on_response = m_pending_requests.take(request_id);
    if (!on_response.has_value())
        return;

    auto content_type = HTTP::HeaderList::create(move(response_headers))->get("Content-Type"sv);
    auto copied_body = ByteBuffer::copy(body.bytes());
    (*on_response)({
        .had_network_error = had_network_error,
        .response_code = response_code,
        .content_type = move(content_type),
        .body = copied_body.is_error() ? ByteBuffer {} : copied_body.release_value(),
    });
}

void RuneBookmarks::view_visited_page(u64 view_id, URL::URL const& url, Optional<String> const& title, WebView::HistoryVisitTransition transition)
{
    if (!m_started || !m_shared)
        return;

    m_view_favicons.ensure(view_id).url = url;
    if (m_is_private)
        return;

    Optional<WebView::HistoryEntry> entry;
    {
        MutexLocker locker(m_shared->mutex);
        m_shared->history_store->record_visit(url, title, UnixDateTime::now(), transition);
        entry = m_shared->history_store->entry_for_url(url);
    }

    if (entry.has_value()) {
        m_hub.async_history_page_visited({
            .url = entry->url,
            .title = entry->title,
            .visit_count = entry->visit_count,
            .last_visit_time = entry->last_visited_time,
        });
    }
}

void RuneBookmarks::view_visited_page_title_change(u64, URL::URL const& url, String const& title)
{
    if (!m_started || m_is_private || !m_shared)
        return;

    MutexLocker locker(m_shared->mutex);
    m_shared->history_store->update_title(url, title);
}

void RuneBookmarks::view_favicon_change(u64 view_id, Optional<Gfx::ShareableBitmap> const& favicon, Optional<URL::URL> const& icon_url, ReadonlySpan<URL::URL> redirect_sources, Optional<URL::URL> const& page_url)
{
    if (!m_started || !m_shared)
        return;

    auto& entry = m_view_favicons.ensure(view_id);
    if (page_url.has_value())
        entry.url = *page_url;

    if (!favicon.has_value() || !favicon->is_valid() || !favicon->bitmap()) {
        entry.hash.clear();
        entry.last_bitmap.clear();
        entry.is_root = false;
        return;
    }

    auto const* next_bitmap = favicon->bitmap();
    auto same_bitmap = [](Gfx::Bitmap const* a, Gfx::Bitmap const* b) -> bool {
        if (!a || !b)
            return false;
        if (a == b)
            return true;
        if (a->size() != b->size() || a->format() != b->format() || a->pitch() != b->pitch())
            return false;
        return memcmp(a->scanline_u8(0), b->scanline_u8(0), a->size_in_bytes()) == 0;
    };

    bool unchanged_bitmap = entry.hash.has_value() && same_bitmap(entry.last_bitmap.ptr(), next_bitmap);
    Optional<ByteBuffer> encoded_png;
    if (!unchanged_bitmap) {
        auto favicon_png = Gfx::PNGWriter::encode(*next_bitmap);
        if (favicon_png.is_error()) {
            entry.hash.clear();
            entry.last_bitmap.clear();
            entry.is_root = false;
            return;
        }
        encoded_png = favicon_png.release_value();
        entry.last_bitmap = next_bitmap;
    }

    if (m_is_private) {
        if (encoded_png.has_value())
            entry.hash = active_favicon_store().add_favicon(encoded_png.release_value());
        entry.is_root = entry.hash.has_value() && entry.url.has_value() && icon_url.has_value() && WebView::is_root_favicon(*entry.url, *icon_url);
        return;
    }

    bool bookmarks_updated = false;
    {
        MutexLocker locker(m_shared->mutex);
        if (encoded_png.has_value())
            entry.hash = active_favicon_store().add_favicon(encoded_png.release_value());
        if (!entry.hash.has_value() || !entry.url.has_value()) {
            entry.is_root = false;
            return;
        }

        entry.is_root = icon_url.has_value() && WebView::is_root_favicon(*entry.url, *icon_url);
        m_shared->history_store->update_favicon(*entry.url, *entry.hash, entry.is_root);
        bookmarks_updated = m_shared->update_bookmark_favicon_locked(*entry.url, *entry.hash, icon_url.has_value() ? Optional<URL::URL const&> { *icon_url } : Optional<URL::URL const&> {}, redirect_sources);
    }

    if (bookmarks_updated)
        m_shared->notify_bookmarks_changed(make_weak_ptr());
}

void RuneBookmarks::view_load_finish(u64 view_id, URL::URL const& url)
{
    if (!m_started || !m_shared)
        return;

    auto& entry = m_view_favicons.ensure(view_id);
    entry.url = url;
    if (!m_is_private && entry.hash.has_value()) {
        MutexLocker locker(m_shared->mutex);
        m_shared->history_store->update_favicon(url, *entry.hash, entry.is_root);
    }
}

void RuneBookmarks::app_did_clear_history_since(UnixDateTime since)
{
    if (!m_started || !m_shared)
        return;

    Vector<WebView::HistoryEntry> removed;
    {
        MutexLocker locker(m_shared->mutex);
        if (!m_shared->history_store)
            return;
        removed = m_shared->history_store->list_entries({}, 0, WebView::ExtensionPlaces::max_removed_history_urls + 1, { .visited_since = since, .with_favicons = false });
        m_shared->history_store->remove_entries_accessed_since(since);
    }

    if (removed.size() > WebView::ExtensionPlaces::max_removed_history_urls) {
        m_hub.async_history_pages_removed(true, {});
    } else if (!removed.is_empty()) {
        Vector<String> removed_urls;
        removed_urls.ensure_capacity(removed.size());
        for (auto& entry : removed)
            removed_urls.unchecked_append(move(entry.url));
        m_hub.async_history_pages_removed(false, removed_urls);
    }
}

void RuneBookmarks::extension_bookmarks_read(u64 request_id)
{
    if (!m_started || !m_shared) {
        m_hub.async_extension_bookmarks_read(request_id, "[]"sv);
        return;
    }
    m_hub.async_extension_bookmarks_read(request_id, m_shared->serialize_items(false).serialized());
}

void RuneBookmarks::extension_history_search(WebView::ExtensionHistorySearch search)
{
    auto search_id = search.id;
    if (!m_started || !m_shared || !m_shared->autocomplete_service) {
        m_hub.async_extension_history_search_done(search_id, {});
        return;
    }

    auto weak_self = make_weak_ptr();
    auto weak_shared = m_shared->make_weak_ptr();
    m_shared->autocomplete_service->search_history(search, [weak_self = move(weak_self), weak_shared = move(weak_shared), search, search_id](Optional<Vector<WebView::HistoryEntry>> entries) mutable {
        auto shared = weak_shared.strong_ref();
        if (!shared)
            return;

        auto* target = (weak_self && weak_self->m_started) ? weak_self.ptr() : shared->any_live_observer();
        if (!target)
            return;

        if (!entries.has_value()) {
            MutexLocker locker(shared->mutex);
            if (shared->history_store) {
                entries = shared->history_store->list_entries(search.text, 0, search.max_results, {
                    .visited_since = search.visited_since,
                    .visited_until = search.visited_until,
                    .with_favicons = false,
                    .match_each_word = true,
                });
            } else {
                entries = Vector<WebView::HistoryEntry> {};
            }
        }

        Vector<WebView::ExtensionHistoryPage> pages;
        pages.ensure_capacity(entries->size());
        for (auto& entry : *entries) {
            pages.unchecked_append({
                .url = move(entry.url),
                .title = move(entry.title),
                .visit_count = entry.visit_count,
                .last_visit_time = entry.last_visited_time,
            });
        }
        target->m_hub.async_extension_history_search_done(search_id, pages);
    });
}

void RuneBookmarks::settings_changed(ByteString const& settings_json)
{
    if (!m_started || !m_settings)
        return;

    auto parsed = JsonValue::from_string(settings_json);
    if (parsed.is_error() || !parsed.value().is_object())
        return;

    m_settings->replace_with_json(parsed.value(), WebView::Settings::PersistChange::No);
}

void RuneBookmarks::web_ui_opened(u64 web_ui_id, String const& host, WebView::IsPrivate is_private)
{
    if (!m_shared)
        return;

    MutexLocker locker(m_shared->mutex);
    if (host == "bookmarks"sv)
        m_shared->web_ui_pages.set(web_ui_id, { WebUIPage::Kind::Bookmarks, is_private });
    else if (host == "history"sv)
        m_shared->web_ui_pages.set(web_ui_id, { WebUIPage::Kind::History, is_private });
}

void RuneBookmarks::web_ui_message(u64 web_ui_id, String const& name, JsonValue const& data)
{
    if (!m_started || !m_shared)
        return;

    Optional<WebUIPage> page;
    {
        MutexLocker locker(m_shared->mutex);
        page = m_shared->web_ui_pages.get(web_ui_id).copy();
    }
    if (!page.has_value())
        return;

    if (page->kind == WebUIPage::Kind::Bookmarks)
        handle_bookmarks_web_ui_message(web_ui_id, page->is_private, name, data);
    else
        handle_history_web_ui_message(web_ui_id, page->is_private, name, data);
}

void RuneBookmarks::web_ui_closed(u64 web_ui_id)
{
    if (!m_shared)
        return;

    MutexLocker locker(m_shared->mutex);
    m_shared->web_ui_pages.remove(web_ui_id);
}

Optional<String> RuneBookmarks::history_title(URL::URL const& url) const
{
    if (!m_shared || m_is_private)
        return {};
    MutexLocker locker(m_shared->mutex);
    if (auto entry = m_shared->history_store->entry_for_url(url); entry.has_value())
        return entry->title;
    return {};
}

void RuneBookmarks::handle_view_closed(u64 view_id)
{
    m_view_favicons.remove(view_id);
    if (!m_dialog_id.is_empty() && m_dialog_view_id == view_id) {
        close_dialog();
        notify_change();
    }
}

void RuneBookmarks::handle_shared_bookmarks_changed()
{
    if (!m_started || !m_shared)
        return;

    if (!m_dialog_id.is_empty() && !m_dialog_bookmark_id.is_empty()) {
        MutexLocker locker(m_shared->mutex);
        if (!m_shared->find_item_by_id_locked(m_dialog_bookmark_id).has_value())
            close_dialog();
    }

    notify_change();
}

Vector<WebView::AutocompleteSuggestion> RuneBookmarks::bookmark_suggestions_for(StringView query, size_t max_suggestions) const
{
    if (!m_shared)
        return {};
    MutexLocker locker(m_shared->mutex);
    return WebView::rank_bookmark_suggestions(query.trim_whitespace(), m_shared->autocomplete_bookmarks, WebView::autocomplete_preliminary_limit(max_suggestions));
}

void RuneBookmarks::record_address_engagement(JsonObject const& data, String const& committed_text, URL::URL const& parsed)
{
    if (!m_autocomplete)
        return;

    auto destination_url = parsed.serialize();
    if (destination_url == "about:settings#search"sv || destination_url == "about:derpbird"sv)
        return;

    auto kind_str = data.get_string("destinationKind"sv);
    WebView::OmniboxDestinationKind destination_kind;
    if (kind_str == "search"sv)
        destination_kind = WebView::OmniboxDestinationKind::Search;
    else if (kind_str == "url"sv)
        destination_kind = WebView::OmniboxDestinationKind::URL;
    else
        destination_kind = WebView::classify_user_input(committed_text).classification == WebView::UserInputClassification::Search
            ? WebView::OmniboxDestinationKind::Search
            : WebView::OmniboxDestinationKind::URL;

    auto query = data.get_string("query"sv);
    auto input = (query.has_value() && !query->bytes_as_string_view().trim_whitespace().is_empty()) ? *query : committed_text;
    auto destination = destination_kind == WebView::OmniboxDestinationKind::URL ? destination_url : committed_text;
    m_autocomplete->record_engagement({
        .input = move(input),
        .destination_kind = destination_kind,
        .destination = move(destination),
        .was_explicit = data.get_bool("explicit"sv).value_or(false),
    });
}

void RuneBookmarks::open_bookmark_dialog(u64 view_id, JsonObject const& tab_info)
{
    if (!m_shared)
        return;

    auto url_str = tab_info.get_string("url"sv);
    if (!url_str.has_value() || url_str->is_empty())
        return;
    auto url = URL::Parser::basic_parse(*url_str);
    if (!url.has_value())
        return;

    Optional<ViewFavicon> view_favicon;
    if (!m_is_private && view_id != 0)
        view_favicon = m_view_favicons.get(view_id).copy();

    bool just_added = false;
    String bookmark_id;
    String bookmark_title;
    String bookmark_url;
    Optional<String> initial_folder;
    JsonArray folders;

    {
        MutexLocker locker(m_shared->mutex);
        auto bookmark = m_shared->find_bookmark_by_url_locked(*url);
        if (!bookmark.has_value()) {
            Optional<String> title;
            if (auto page_title = tab_info.get_string("title"sv); page_title.has_value() && !page_title->is_empty())
                title = *page_title;
            Optional<String> favicon_hash;
            bool favicon_is_root = false;
            if (view_favicon.has_value()) {
                favicon_hash = view_favicon->hash;
                favicon_is_root = view_favicon->is_root;
            }
            m_shared->add_bookmark_locked(*url, move(title), move(favicon_hash), {}, favicon_is_root, view_favicon);
            m_shared->persist_bookmarks_locked();
            bookmark = m_shared->find_bookmark_by_url_locked(*url);
            just_added = true;
        }
        if (!bookmark.has_value())
            return;

        bookmark_id = bookmark->id;
        bookmark_title = bookmark->bookmark().title.value_or(String {});
        bookmark_url = bookmark->bookmark().url.serialize();
        initial_folder = m_shared->find_parent_folder_id_locked(bookmark->id);

        auto append_folders = [&](auto& self, ReadonlySpan<BookmarkItem> items, String const& prefix) -> void {
            for (auto const& item : items) {
                if (!item.is_folder())
                    continue;
                auto title = item.folder().title.value_or("(no title)"_string);
                auto path = prefix.is_empty() ? title : MUST(String::formatted("{} / {}", prefix, title));
                JsonObject choice;
                choice.set("id"sv, item.id);
                choice.set("name"sv, path);
                folders.must_append(move(choice));
                self(self, item.folder().children, path);
            }
        };
        append_folders(append_folders, m_shared->items, {});
    }

    m_dialog_view_id = view_id;
    m_dialog_id = generate_random_uuid();
    m_dialog_bookmark_id = move(bookmark_id);
    m_dialog_initial_folder = move(initial_folder);

    JsonObject dialog;
    dialog.set("id"sv, m_dialog_id);
    dialog.set("kind"sv, "bookmark"sv);
    dialog.set("title"sv, just_added ? "Bookmark added"sv : "Edit bookmark"sv);
    dialog.set("message"sv, ""sv);
    dialog.set("action"sv, "Save"sv);
    dialog.set("value"sv, move(bookmark_title));
    dialog.set("url"sv, move(bookmark_url));
    dialog.set("folder"sv, m_dialog_initial_folder.value_or(String {}));
    dialog.set("removable"sv, true);
    dialog.set("folders"sv, move(folders));
    m_dialog_state = move(dialog);

    if (just_added)
        m_shared->notify_bookmarks_changed(make_weak_ptr());
    else
        notify_change();
}

bool RuneBookmarks::handle_dialog_answer(JsonObject const& data)
{
    if (m_dialog_id.is_empty() || !m_shared)
        return false;

    auto id = data.get_string("id"sv);
    if (!id.has_value() || *id != m_dialog_id)
        return false;

    auto bookmark_id = move(m_dialog_bookmark_id);
    auto initial_folder = move(m_dialog_initial_folder);
    close_dialog();

    bool changed = false;
    bool accepted = data.get_bool("accepted"sv).value_or(false);
    if (accepted) {
        auto value = data.get_string("value"sv).value_or(String {});
        auto parsed = JsonValue::from_string(value);
        if (!parsed.is_error() && parsed.value().is_object()) {
            auto const& fields = parsed.value().as_object();
            MutexLocker locker(m_shared->mutex);
            if (m_shared->find_item_by_id_locked(bookmark_id).has_value()) {
                if (fields.get_bool("remove"sv).value_or(false)) {
                    changed = m_shared->remove_item_locked(bookmark_id);
                } else {
                    auto url = WebView::sanitize_url(fields.get_string("url"sv).value_or(String {}));
                    if (url.has_value()) {
                        auto name = fields.get_string("name"sv).value_or(String {});
                        changed |= m_shared->edit_bookmark_locked(bookmark_id, url.release_value(), name.is_empty() ? Optional<String> {} : Optional<String> { move(name) }, {}, false);

                        Optional<String> target_folder;
                        if (auto folder = fields.get_string("folder"sv); folder.has_value() && !folder->is_empty())
                            target_folder = *folder;
                        if (fields.get_bool("moved"sv).value_or(false) || target_folder != initial_folder)
                            changed |= m_shared->move_item_locked(bookmark_id, target_folder.has_value() ? Optional<String const&> { *target_folder } : Optional<String const&> {}, NumericLimits<size_t>::max());
                    }
                }
                if (changed)
                    m_shared->persist_bookmarks_locked();
            }
        }
    }

    if (changed)
        m_shared->notify_bookmarks_changed(make_weak_ptr());
    else
        notify_change();
    return true;
}

void RuneBookmarks::close_dialog()
{
    m_dialog_view_id = 0;
    m_dialog_id = {};
    m_dialog_bookmark_id = {};
    m_dialog_initial_folder = {};
    m_dialog_state = {};
}

void RuneBookmarks::send_bookmarks_page_state(u64 web_ui_id, WebView::IsPrivate is_private)
{
    if (!m_shared || !m_settings)
        return;

    auto bar = m_settings->appearance().show_bookmarks_bar;
    auto const& tabs = m_settings->tab_settings();
    JsonObject options;
    options.set("mode"sv, bar == WebView::ShowBookmarksBar::Always ? "Always"sv : bar == WebView::ShowBookmarksBar::OnHover ? "On hover"sv : "Never"sv);
    options.set("available"sv, !tabs.vertical_tabs_enabled || !tabs.everything_in_sidebar);
    options.set("private"sv, is_private == WebView::IsPrivate::Yes);
    m_hub.async_send_web_ui_message(web_ui_id, "bookmarkBar"sv, move(options));
    m_hub.async_send_web_ui_message(web_ui_id, "loadBookmarks"sv, m_shared->serialize_items(true));
}

void RuneBookmarks::handle_bookmarks_web_ui_message(u64 web_ui_id, WebView::IsPrivate is_private, String const& name, JsonValue const& data)
{
    if (!m_shared)
        return;

    if (name == "loadBookmarks"sv) {
        send_bookmarks_page_state(web_ui_id, is_private);
    } else if (name == "moveItem"sv && data.is_object()) {
        auto const& object = data.as_object();
        auto id = object.get_string("id"sv);
        auto index = object.get_integer<size_t>("index"sv);
        if (!id.has_value() || !index.has_value())
            return;
        auto target_folder_id = object.get_string("targetFolderId"sv);
        bool changed = false;
        {
            MutexLocker locker(m_shared->mutex);
            changed = m_shared->move_item_locked(*id, target_folder_id.has_value() ? Optional<String const&> { *target_folder_id } : Optional<String const&> {}, *index);
            if (changed)
                m_shared->persist_bookmarks_locked();
        }
        if (changed)
            m_shared->notify_bookmarks_changed(make_weak_ptr());
    } else if (name == "saveBookmark"sv && data.is_object()) {
        auto const& values = data.as_object();
        auto id = values.get_string("id"sv);
        auto title = values.get_string("title"sv);
        auto type = values.get_string("type"sv);
        auto parent = values.get_string("targetFolderId"sv);
        if (!title.has_value() || title->is_empty() || !type.has_value() || !type->is_one_of("bookmark"sv, "folder"sv))
            return;

        bool changed = false;
        {
            MutexLocker locker(m_shared->mutex);
            if (parent.has_value()) {
                auto folder = m_shared->find_item_by_id_locked(*parent);
                if (!folder.has_value() || !folder->is_folder())
                    return;
            }
            if (id.has_value()) {
                auto item = m_shared->find_item_by_id_locked(*id);
                if (!item.has_value() || item->is_folder() != (*type == "folder"sv))
                    return;
            }
            Optional<String const&> parent_ref = parent.has_value() ? Optional<String const&> { *parent } : Optional<String const&> {};
            if (*type == "folder"sv) {
                if (id.has_value()) {
                    changed |= m_shared->edit_folder_locked(*id, *title);
                } else {
                    (void)m_shared->add_folder_locked(*title, parent_ref);
                    changed = true;
                }
            } else {
                auto url = URL::Parser::basic_parse(values.get_string("url"sv).value_or(String {}));
                if (!url.has_value())
                    return;
                if (id.has_value()) {
                    changed |= m_shared->edit_bookmark_locked(*id, *url, *title, {}, false);
                } else {
                    m_shared->add_bookmark_locked(*url, *title, {}, parent_ref, false, {});
                    changed = true;
                }
            }
            if (id.has_value() && values.get_bool("move"sv).value_or(false))
                changed |= m_shared->move_item_locked(*id, parent_ref, NumericLimits<size_t>::max());
            if (changed)
                m_shared->persist_bookmarks_locked();
        }
        if (changed)
            m_shared->notify_bookmarks_changed(make_weak_ptr());
    } else if (name == "removeBookmark"sv && data.is_object()) {
        if (auto id = data.as_object().get_string("id"sv); id.has_value()) {
            bool changed = false;
            {
                MutexLocker locker(m_shared->mutex);
                changed = m_shared->remove_item_locked(*id);
                if (changed)
                    m_shared->persist_bookmarks_locked();
            }
            if (changed)
                m_shared->notify_bookmarks_changed(make_weak_ptr());
        }
    } else if (name == "importBookmarks"sv && data.is_array()) {
        bool changed = false;
        {
            MutexLocker locker(m_shared->mutex);
            changed = m_shared->import_items_locked(data.as_array());
            if (changed)
                m_shared->persist_bookmarks_locked();
        }
        if (changed)
            m_shared->notify_bookmarks_changed(make_weak_ptr());
    }
}

static Optional<String> site_key_for_history_entry(WebView::HistoryEntry const& entry)
{
    auto parsed_url = URL::Parser::basic_parse(entry.url);
    if (!parsed_url.has_value() || !parsed_url->host().has_value() || parsed_url->host()->is_empty_host())
        return {};
    if (auto domain = parsed_url->host()->registrable_domain(); domain.has_value())
        return domain.release_value();
    return MUST(String::from_utf8(parsed_url->serialized_host()));
}

void RuneBookmarks::handle_history_web_ui_message(u64 web_ui_id, WebView::IsPrivate is_private, String const& name, JsonValue const& data)
{
    if (!m_shared || !data.is_object())
        return;
    auto const& object = data.as_object();

    if (name == "loadHistoryEntries"sv) {
        auto offset = object.get_integer<size_t>("offset"sv).value_or(0);
        auto limit = object.get_integer<size_t>("limit"sv);
        auto request_id = object.get_integer<i64>("requestId"sv).value_or(0);
        auto query = object.get_string("query"sv).value_or(String {});
        size_t effective_limit = limit.has_value() ? min(*limit, MAX_HISTORY_PAGE_SIZE) : DEFAULT_HISTORY_PAGE_SIZE;

        Vector<WebView::HistoryEntry> entries;
        if (is_private == WebView::IsPrivate::No) {
            MutexLocker locker(m_shared->mutex);
            entries = m_shared->history_store->list_entries(query, offset, effective_limit + 1);
        }
        bool has_more = entries.size() > effective_limit;
        if (has_more)
            entries.resize(effective_limit);

        JsonArray serialized;
        serialized.ensure_capacity(entries.size());
        for (auto const& entry : entries) {
            String favicon_base64_png;
            if (entry.favicon_png.has_value()) {
                if (auto encoded = encode_base64(entry.favicon_png->bytes()); !encoded.is_error())
                    favicon_base64_png = encoded.release_value();
            }
            JsonObject row;
            row.set("url"sv, entry.url);
            row.set("title"sv, entry.title.value_or(String {}));
            row.set("faviconBase64Png"sv, move(favicon_base64_png));
            row.set("visitCount"sv, entry.visit_count);
            row.set("lastVisitedTime"sv, entry.last_visited_time.milliseconds_since_epoch());
            row.set("siteKey"sv, site_key_for_history_entry(entry).value_or(String {}));
            serialized.must_append(move(row));
        }

        JsonObject result;
        result.set("requestId"sv, request_id);
        result.set("query"sv, query);
        result.set("offset"sv, offset);
        result.set("hasMore"sv, has_more);
        result.set("entries"sv, move(serialized));
        m_hub.async_send_web_ui_message(web_ui_id, "loadHistoryEntries"sv, move(result));
    } else if (name == "removeHistoryEntry"sv && is_private == WebView::IsPrivate::No) {
        auto url = object.get_string("url"sv);
        if (!url.has_value())
            return;
        auto parsed = URL::Parser::basic_parse(*url);
        if (!parsed.has_value())
            return;
        Optional<WebView::HistoryEntry> entry;
        {
            MutexLocker locker(m_shared->mutex);
            auto remove_engagements = m_shared->is_bookmarked_locked(*parsed) ? WebView::RemoveHistoryEntryEngagements::No : WebView::RemoveHistoryEntryEngagements::Yes;
            entry = m_shared->history_store->entry_for_url(*parsed);
            m_shared->history_store->remove_entry_for_url(*parsed, remove_engagements);
        }
        if (entry.has_value())
            m_hub.async_history_pages_removed(false, Vector<String> { entry->url });
    } else if (name == "forgetHistorySite"sv && is_private == WebView::IsPrivate::No) {
        auto url = object.get_string("url"sv);
        if (!url.has_value())
            return;
        auto parsed = URL::Parser::basic_parse(*url);
        if (!parsed.has_value())
            return;
        Vector<String> removed_urls;
        {
            MutexLocker locker(m_shared->mutex);
            removed_urls = m_shared->history_store->remove_entries_for_same_site(*parsed);
        }
        if (removed_urls.is_empty())
            return;
        if (removed_urls.size() > WebView::ExtensionPlaces::max_removed_history_urls)
            m_hub.async_history_pages_removed(true, {});
        else
            m_hub.async_history_pages_removed(false, removed_urls);
    }
}

void RuneBookmarks::notify_change()
{
    if (on_change)
        on_change();
}

}
