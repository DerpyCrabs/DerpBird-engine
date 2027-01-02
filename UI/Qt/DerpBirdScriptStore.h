#pragma once

#include "DerpBirdJsonStore.h"
#include <AK/ByteBuffer.h>
#include <AK/ByteString.h>
#include <AK/HashMap.h>
#include <AK/HashTable.h>
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/NumericLimits.h>
#include <AK/String.h>
#include <AK/Vector.h>
#include <AK/kmalloc.h>
#include <LibWeb/Page/DerpBirdScriptRegistry.h>

namespace Ladybird {

// One instance per profile, shared by windows. Callers publish changes only
// after replace() succeeds; neither validation nor I/O failure changes state.
class DerpBirdScriptStore {
public:
    AK_ALLOC_WITH_KMALLOC;
    struct CompiledScript {
        String id;
        String name;
        bool enabled { false };
        bool file_access_granted { false };
        Web::DerpBirdScriptRunAt run_at { Web::DerpBirdScriptRunAt::DocumentEnd };
        u8 run_contexts { 3 };
        Web::DerpBirdScriptURLPolicy url_policy;
        bool runs_in(bool is_private) const { return run_contexts & (is_private ? 2 : 1); }
    };

    explicit DerpBirdScriptStore(String path)
        : m_path(move(path))
    {
    }

    ~DerpBirdScriptStore() { flush(); }

    JsonArray const& items() const { return m_items; }
    u64 revision() const { return m_revision; }

    void set_async_persistence(bool enabled) { m_async_persistence = enabled; }
    void flush() const { m_writer.flush(); }

    // Cache lightweight matchers without transcoding multi-MiB source bodies,
    // copying cachedResources, or serializing full script configurations.
    ErrorOr<ReadonlySpan<CompiledScript>> compiled_matchers() const
    {
        if (m_compiled_revision == m_revision)
            return m_compiled_scripts.span();
        Vector<CompiledScript> compiled;
        TRY(compiled.try_ensure_capacity(m_items.size()));
        for (auto const& raw : m_items.values()) {
            auto const& object = raw.as_object();
            auto const& metadata = *object.get_object("metadata"sv);
            auto run_at_text = *metadata.get_string("runAt"sv);
            Web::DerpBirdScriptRunAt run_at = Web::DerpBirdScriptRunAt::DocumentEnd;
            if (run_at_text == "document-start"sv)
                run_at = Web::DerpBirdScriptRunAt::DocumentStart;
            else if (run_at_text == "document-body"sv)
                run_at = Web::DerpBirdScriptRunAt::DocumentBody;
            else if (run_at_text == "document-end"sv)
                run_at = Web::DerpBirdScriptRunAt::DocumentEnd;
            else if (run_at_text == "document-idle"sv)
                run_at = Web::DerpBirdScriptRunAt::DocumentIdle;
            else if (run_at_text == "context-menu"sv)
                run_at = Web::DerpBirdScriptRunAt::ContextMenu;
            else
                return Error::from_string_literal("Unknown userscript run-at");

            auto extract_strings = [&](StringView key) -> ErrorOr<Vector<String>> {
                auto array = metadata.get_array(key);
                if (!array.has_value())
                    return Error::from_string_literal("Missing userscript metadata array");
                Vector<String> values;
                TRY(values.try_ensure_capacity(array->size()));
                for (auto const& entry : array->values())
                    values.append(entry.as_string());
                return values;
            };
            auto matches = TRY(extract_strings("matches"sv));
            auto includes = TRY(extract_strings("includes"sv));
            auto exclusions = TRY(extract_strings("excludeMatches"sv));
            auto excludes = TRY(extract_strings("excludes"sv));
            bool no_frames = *metadata.get_bool("noFrames"sv);
            auto policy = TRY(Web::DerpBirdScriptURLPolicy::create(
                matches, exclusions, no_frames, includes, excludes, run_at == Web::DerpBirdScriptRunAt::ContextMenu));
            compiled.append(CompiledScript {
                *object.get_string("id"sv),
                *object.get_string("name"sv),
                *object.get_bool("enabled"sv),
                *object.get_bool("fileAccessGranted"sv),
                run_at,
                Web::derpbird_script_contexts(metadata),
                move(policy),
            });
        }
        m_compiled_scripts = move(compiled);
        m_compiled_revision = m_revision;
        return m_compiled_scripts.span();
    }

    ErrorOr<void> load()
    {
        flush();
        auto items = TRY(DerpBirdJsonStore::read_versioned_items(
            m_path.bytes_as_string_view(), max_file_bytes,
            "Cannot read userscripts"sv,
            "Userscript file exceeds 16 MiB"sv,
            "Unsupported userscript file version"sv,
            "Missing userscripts"sv));
        if (!items.has_value())
            return {};
        TRY(validate(*items));
        m_items = items.release_value();
        ++m_revision;
        return {};
    }

    // Ordinary editing cannot authorize local-file access. Only the separate
    // permission operation grants it; code/dependency changes revoke it.
    ErrorOr<JsonArray> prepare_from_editor(JsonArray items, u64 expected_revision)
    {
        if (expected_revision != m_revision)
            return Error::from_string_literal("Userscript registry changed; reload before saving");
        // Dependency bodies are native-owned. Never accept executable cache data
        // supplied by the editor; restore it only for unchanged installed code.
        for (auto& item : items.values()) {
            if (!item.is_object())
                return Error::from_string_literal("Invalid userscript record");
            item.as_object().remove("requiredSources"sv);
            item.as_object().remove("cachedResources"sv);
        }
        TRY(validate(items));
        HashMap<String, JsonObject const*> previous_by_id;
        TRY(previous_by_id.try_ensure_capacity(m_items.size()));
        for (auto const& previous : m_items.values()) {
            auto const& old = previous.as_object();
            if (auto id = old.get_string("id"sv); id.has_value())
                previous_by_id.set(*id, &old);
        }
        for (auto& item : items.values()) {
            if (!item.is_object())
                return Error::from_string_literal("Invalid userscript record");
            auto& record = item.as_object();
            bool granted = false;
            if (auto id = record.get_string("id"sv); id.has_value()) {
                if (auto found = previous_by_id.get(*id); found.has_value()) {
                    auto const& old = **found;
                    if (old.get_string("source"sv) == record.get_string("source"sv)
                        && old.get_string("dependencyRevision"sv) == record.get_string("dependencyRevision"sv)
                        && old.get("metadata"sv)->serialized() == record.get("metadata"sv).value_or(JsonValue {}).serialized()) {
                        granted = old.get_bool("fileAccessGranted"sv).value_or(false);
                        if (auto cache = old.get("requiredSources"sv); cache.has_value())
                            record.set("requiredSources"sv, *cache);
                        if (auto cache = old.get("cachedResources"sv); cache.has_value())
                            record.set("cachedResources"sv, *cache);
                    }
                }
            }
            record.set("fileAccessGranted"sv, granted);
        }
        return items;
    }

    ErrorOr<void> set_file_access(StringView id, bool granted, u64 expected_revision)
    {
        if (expected_revision != m_revision)
            return Error::from_string_literal("Userscript registry changed; reload before changing permissions");
        auto items = m_items;
        for (auto& item : items.values()) {
            auto& record = item.as_object();
            if (record.get_string("id"sv) != id) continue;
            if (record.get_bool("fileAccessGranted"sv) == granted) return {};
            record.set("fileAccessGranted"sv, granted);
            return replace(move(items), expected_revision);
        }
        return Error::from_string_literal("Userscript no longer exists");
    }

    ErrorOr<void> replace_from_editor(JsonArray items, u64 expected_revision)
    {
        return replace(TRY(prepare_from_editor(move(items), expected_revision)), expected_revision);
    }

    ErrorOr<void> replace(JsonArray items, u64 expected_revision)
    {
        if (m_async_persistence)
            return replace_async(move(items), expected_revision);
        if (expected_revision != m_revision)
            return Error::from_string_literal("Userscript registry changed; reload before saving");
        TRY(validate(items));
        JsonObject root;
        root.set("version"sv, 1);
        root.set("items"sv, items);
        auto data = JsonValue(move(root)).serialized();
        if (data.bytes().size() > max_file_bytes)
            return Error::from_string_literal("Userscript file exceeds 16 MiB");
        flush();
        TRY(DerpBirdJsonStore::write_file_atomic(
            m_path.bytes_as_string_view(), data.bytes(),
            "Cannot create userscript directory"sv,
            "Cannot save userscripts"sv,
            "Cannot set userscript file permissions"sv,
            "Cannot write userscripts"sv,
            "Cannot commit userscripts"sv));
        m_items = move(items);
        ++m_revision;
        return {};
    }

    ErrorOr<void> replace_async(JsonArray items, u64 expected_revision)
    {
        if (expected_revision != m_revision)
            return Error::from_string_literal("Userscript registry changed; reload before saving");
        TRY(validate(items));
        TRY(DerpBirdJsonStore::validate_writable_path(
            m_path.bytes_as_string_view(),
            "Cannot create userscript directory"sv,
            "Cannot save userscripts"sv));
        auto snapshot = items;
        m_items = move(items);
        ++m_revision;
        m_writer.enqueue(ByteString(m_path.bytes_as_string_view()), move(snapshot), max_file_bytes);
        return {};
    }

private:
    static ErrorOr<void> validate(JsonArray const& items)
    {
        Web::DerpBirdScriptRegistry registry;
        return registry.replace(JsonValue { items });
    }

    static constexpr size_t max_file_bytes = 16 * 1024 * 1024;
    String m_path;
    JsonArray m_items;
    u64 m_revision { 0 };
    bool m_async_persistence { false };
    mutable DerpBirdJsonStore::AsyncWriter m_writer;
    mutable u64 m_compiled_revision { NumericLimits<u64>::max() };
    mutable Vector<CompiledScript> m_compiled_scripts;
};

}
