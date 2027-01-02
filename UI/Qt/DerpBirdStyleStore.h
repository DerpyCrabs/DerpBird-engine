#pragma once

#include "DerpBirdJsonStore.h"
#include <AK/ByteBuffer.h>
#include <AK/ByteString.h>
#include <AK/HashTable.h>
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/NumericLimits.h>
#include <AK/String.h>
#include <AK/Vector.h>
#include <AK/kmalloc.h>
#include <LibURL/Parser.h>
#include <LibWeb/Page/DerpBirdStyleRule.h>

namespace Ladybird {

// One instance per profile, shared by windows. Callers publish changes only
// after replace() succeeds; neither validation nor I/O failure changes state.
class DerpBirdStyleStore {
public:
    AK_ALLOC_WITH_KMALLOC;
    struct CompiledSection {
        Vector<Web::DerpBirdStyleCondition> conditions;
        Vector<Vector<Web::DerpBirdStyleCondition>> condition_groups;

        bool matches(Web::DerpBirdUrlMatchContext& context, Web::DerpBirdStyleMatchBudget& budget) const
        {
            if (!context.allowed)
                return false;
            auto matches_group = [&](Vector<Web::DerpBirdStyleCondition> const& group) {
                if (group.is_empty())
                    return true;
                for (auto const& condition : group) {
                    if (condition.matches(context, budget))
                        return true;
                }
                return false;
            };
            if (!matches_group(conditions))
                return false;
            for (auto const& group : condition_groups) {
                if (!matches_group(group))
                    return false;
            }
            return true;
        }
    };

    struct CompiledStyle {
        String id;
        String name;
        bool enabled { false };
        Vector<CompiledSection> sections;
    };

    explicit DerpBirdStyleStore(String path)
        : m_path(move(path))
    {
    }

    ~DerpBirdStyleStore() { flush(); }

    JsonArray const& items() const { return m_items; }
    u64 revision() const { return m_revision; }

    void set_async_persistence(bool enabled) { m_async_persistence = enabled; }
    void flush() const { m_writer.flush(); }

    ErrorOr<ReadonlySpan<CompiledStyle>> compiled_matchers() const
    {
        if (m_compiled_revision == m_revision)
            return m_compiled_styles.span();
        Vector<CompiledStyle> compiled;
        TRY(compiled.try_ensure_capacity(m_items.size()));
        auto decode_conditions = [](JsonArray const& entries, Vector<Web::DerpBirdStyleCondition>& destination) -> ErrorOr<void> {
            TRY(destination.try_ensure_capacity(entries.size()));
            for (auto const& entry : entries.values()) {
                if (!entry.is_object())
                    return Error::from_string_literal("Invalid user style condition");
                auto type = entry.as_object().get_string("type"sv);
                auto pattern = entry.as_object().get_string("value"sv);
                if (!type.has_value() || !pattern.has_value())
                    return Error::from_string_literal("Missing user style condition type or value");
                destination.append(TRY(Web::DerpBirdStyleCondition::create(type->bytes_as_string_view(), *pattern)));
            }
            return {};
        };
        for (auto const& raw : m_items.values()) {
            auto const& item = raw.as_object();
            CompiledStyle style;
            style.id = *item.get_string("id"sv);
            style.name = *item.get_string("name"sv);
            style.enabled = *item.get_bool("enabled"sv);
            auto const& sections = *item.get_array("sections"sv);
            TRY(style.sections.try_ensure_capacity(sections.size()));
            for (auto const& section_value : sections.values()) {
                auto const& section_obj = section_value.as_object();
                CompiledSection section;
                TRY(decode_conditions(*section_obj.get_array("conditions"sv), section.conditions));
                if (auto groups = section_obj.get("conditionGroups"sv); groups.has_value() && groups->is_array()) {
                    TRY(section.condition_groups.try_ensure_capacity(groups->as_array().size()));
                    for (auto const& group : groups->as_array().values()) {
                        Vector<Web::DerpBirdStyleCondition> decoded;
                        TRY(decode_conditions(group.as_array(), decoded));
                        section.condition_groups.append(move(decoded));
                    }
                }
                style.sections.append(move(section));
            }
            compiled.append(move(style));
        }
        m_compiled_styles = move(compiled);
        m_compiled_revision = m_revision;
        return m_compiled_styles.span();
    }

    ErrorOr<void> load()
    {
        flush();
        auto items = TRY(DerpBirdJsonStore::read_versioned_items(
            m_path.bytes_as_string_view(), max_file_bytes,
            "Cannot read user styles"sv,
            "User style file exceeds 8 MiB"sv,
            "Unsupported user style file version"sv,
            "Missing user styles"sv));
        if (!items.has_value())
            return {};
        TRY(validate(*items));
        m_items = items.release_value();
        ++m_revision;
        return {};
    }

    ErrorOr<void> replace(JsonArray items)
    {
        if (m_async_persistence)
            return replace_async(move(items));
        TRY(validate(items));
        JsonObject root;
        root.set("version"sv, 1);
        root.set("items"sv, items);
        auto data = JsonValue(move(root)).serialized();
        if (data.bytes().size() > max_file_bytes)
            return Error::from_string_literal("User style file exceeds 8 MiB");
        flush();
        TRY(DerpBirdJsonStore::write_file_atomic(
            m_path.bytes_as_string_view(), data.bytes(),
            "Cannot create user style directory"sv,
            "Cannot save user styles"sv,
            "Cannot set user style file permissions"sv,
            "Cannot write user styles"sv,
            "Cannot commit user styles"sv));
        m_items = move(items);
        ++m_revision;
        return {};
    }

    ErrorOr<void> replace_async(JsonArray items)
    {
        TRY(validate(items));
        TRY(DerpBirdJsonStore::validate_writable_path(
            m_path.bytes_as_string_view(),
            "Cannot create user style directory"sv,
            "Cannot save user styles"sv));
        auto snapshot = items;
        m_items = move(items);
        ++m_revision;
        m_writer.enqueue(ByteString(m_path.bytes_as_string_view()), move(snapshot), max_file_bytes);
        return {};
    }

    JsonArray enabled_sections() const
    {
        JsonArray sections;
        for (auto const& item : m_items.values()) {
            auto const& object = item.as_object();
            if (!object.get_bool("enabled"sv).value())
                continue;
            for (auto const& section : object.get_array("sections"sv)->values()) {
                auto identified = section.as_object();
                identified.set("sourceId"sv, object.get_string("id"sv).value());
                sections.must_append(move(identified));
            }
        }
        return sections;
    }

private:
    static ErrorOr<void> validate(JsonArray const& items)
    {
        if (items.size() > 256)
            return Error::from_string_literal("Too many user styles");
        HashTable<String> ids;
        JsonArray all_sections;
        size_t total_source_bytes = 0;
        for (auto const& item : items.values()) {
            if (!item.is_object())
                return Error::from_string_literal("Invalid user style item");
            auto const& object = item.as_object();
            auto id = object.get_string("id"sv);
            auto name = object.get_string("name"sv);
            auto source = object.get_string("source"sv);
            auto enabled = object.get_bool("enabled"sv);
            auto sections = object.get_array("sections"sv);
            if (!id.has_value() || id->is_empty() || id->bytes().size() > 128 || !name.has_value() || name->is_empty() || name->bytes().size() > 512
                || !source.has_value() || !enabled.has_value() || !sections.has_value())
                return Error::from_string_literal("Invalid user style metadata");
            if (auto usercss = object.get("usercss"sv); usercss.has_value()) {
                if (!usercss->is_object()) return Error::from_string_literal("Invalid UserCSS configuration");
                auto values = usercss->as_object().get_object("values"sv);
                if (!values.has_value()) return Error::from_string_literal("Missing UserCSS variable values");
                auto serialized_values = values->serialized();
                if (values->size() > 128 || serialized_values.bytes().size() > 65536)
                    return Error::from_string_literal("Invalid UserCSS variable values");
                bool valid = true;
                values->for_each_member([&](auto const& name, auto const& value) {
                    valid &= !name.is_empty() && name.bytes().size() <= 128 && (value.is_string() || value.is_number());
                    for (auto ch : name.bytes_as_string_view())
                        valid &= is_ascii_alphanumeric(ch) || ch == '_' || ch == '-';
                });
                if (!valid) return Error::from_string_literal("Invalid UserCSS variable value");
            }
            if (ids.set(*id) != AK::HashSetResult::InsertedNewEntry)
                return Error::from_string_literal("Duplicate user style ID");
            if (object.has("sourceBaseURL"sv)) {
                auto base = object.get_string("sourceBaseURL"sv);
                auto url = base.has_value() ? URL::Parser::basic_parse(*base) : Optional<URL::URL> {};
                if (!base.has_value() || base->bytes().size() > 8192 || !url.has_value() || url->scheme() != "https"sv
                    || url->serialized_host() != "derpbird-source.invalid"sv || !url->username().is_empty() || !url->password().is_empty())
                    return Error::from_string_literal("Invalid local style base");
            }
            if (object.has("dependencyRevision"sv)) {
                auto revision = object.get_string("dependencyRevision"sv);
                if (!revision.has_value() || revision->bytes().size() != 64)
                    return Error::from_string_literal("Invalid style dependency revision");
                for (auto ch : revision->bytes_as_string_view())
                    if (!is_ascii_digit(ch) && !(ch >= 'a' && ch <= 'f')) return Error::from_string_literal("Invalid style dependency revision");
            }
            total_source_bytes += source->bytes().size();
            if (object.has("imports"sv)) {
                auto imports = object.get_object("imports"sv);
                if (!imports.has_value() || imports->size() > 32)
                    return Error::from_string_literal("Invalid style imports");
                bool valid = true;
                auto valid_url = [](String const& text) {
                    auto url = URL::Parser::basic_parse(text);
                    return text.bytes().size() <= 8192 && url.has_value() && url->scheme().is_one_of("http"sv, "https"sv)
                        && url->username().is_empty() && url->password().is_empty();
                };
                imports->for_each_member([&](auto const& name, auto const& value) {
                    if (!value.is_object() || !valid_url(name)) { valid = false; return; }
                    auto source = value.as_object().get_string("source"sv);
                    auto url = value.as_object().get_string("url"sv);
                    if (!source.has_value() || !url.has_value() || !valid_url(*url) || source->bytes_as_string_view().contains('\0')) { valid = false; return; }
                    total_source_bytes += source->bytes().size();
                });
                if (!valid) return Error::from_string_literal("Invalid style import source");
            }
            if (total_source_bytes > 2 * 1024 * 1024)
                return Error::from_string_literal("User style source limit exceeded");
            for (auto const& section : sections->values())
                all_sections.must_append(section);
        }
        // Validate disabled entries too: enabling must not reveal malformed data.
        TRY(Web::DerpBirdStyleSection::decode(all_sections));
        return {};
    }

    static constexpr size_t max_file_bytes = 8 * 1024 * 1024;
    String m_path;
    JsonArray m_items;
    u64 m_revision { 0 };
    bool m_async_persistence { false };
    mutable DerpBirdJsonStore::AsyncWriter m_writer;
    mutable u64 m_compiled_revision { NumericLimits<u64>::max() };
    mutable Vector<CompiledStyle> m_compiled_styles;
};

}
