#pragma once

#include "RuneFilePicker.h"
#include "RuneProxyDraft.h"
#include <AK/Random.h>
#include <AK/ScopeGuard.h>
#include <AK/Weakable.h>
#include <LibCore/File.h>
#include <LibCore/System.h>

namespace Ladybird {

// A window-local copy. Only Apply replaces the Hub's revisioned settings.
// The editor (including proxy authentication) never enters automation snapshots.
class RuneProxyEditor : public Weakable<RuneProxyEditor> {
public:
    explicit RuneProxyEditor(RuneFilePicker& picker)
        : m_picker(picker)
    {
    }

    ~RuneProxyEditor()
    {
        clear_dialog_credentials();
        m_draft = {};
    }

    Function<void(String, JsonValue, Function<void(ErrorOr<JsonValue>)>)> request;
    Function<void()> changed;
    Function<void()> applied;

    bool is_open() const { return !m_id.is_empty(); }
    JsonObject const& state() const { return m_dialog; }
    bool command(JsonObject const& cmd, bool unavailable)
    {
        auto type = cmd.get_string("type"sv).value_or(String {});
        if (type == "proxy.manage"sv) {
            if (unavailable || is_open())
                return true;
            m_page = Page::List;
            m_busy = true;
            render("Loading settings…"_string);
            request("proxy.state"_string, JsonObject {}, [weak = make_weak_ptr(), id = m_id](auto result) {
                if (weak && weak->m_id == id)
                    weak->received(move(result), false);
            });
            return true;
        }
        if (!is_open() || cmd.get_string("id"sv) != m_id || !type.is_one_of("proxy.editor"sv, "dialog.answer"sv))
            return false;
        if (m_busy)
            return true;
        auto key = cmd.get_string("key"sv).value_or("back"_string);
        auto result = execute(key, cmd.get_object("fields"sv).value_or(JsonObject {}));
        if (result.is_error())
            show_error(result.error());
        return true;
    }

private:
    enum class Page { List, Create, Profile, Server, Bypass, Rule, Default, Rename, Delete, Discard, Export, Failure };
    RuneFilePicker& m_picker;
    RuneProxyDraft m_draft;
    Page m_page { Page::List };
    JsonObject m_dialog;
    String m_id;
    String m_name;
    String m_field;
    Vector<String> m_names;
    u64 m_revision { 0 };
    size_t m_index { 0 };
    size_t m_offset { 0 };
    bool m_dirty { false };
    bool m_busy { false };
    static constexpr size_t page_size = 40;

    void clear_dialog_credentials()
    {
        if (auto rows = m_dialog.get_array("rows"sv); rows.has_value()) {
            for (auto& entry : rows->values()) {
                if (!entry.is_object())
                    continue;
                auto& obj = entry.as_object();
                if (obj.get_bool("secret"sv).value_or(false)
                    || obj.get_string("field"sv).value_or(String {}).is_one_of("username"sv, "password"sv)) {
                    obj.set("value"sv, ""sv);
                }
            }
            m_dialog.set("rows"sv, move(*rows));
        }
        m_dialog = {};
    }

    void show_error(Error const& error)
    {
        m_dialog.set("warning"sv, error.is_errno() ? "Could not access the backup file."_string : MUST(String::formatted("{}", error)));
        if (changed)
            changed();
    }

    void received(ErrorOr<JsonValue> result, bool saving)
    {
        m_busy = false;
        if (result.is_error() || !result.value().is_object()) {
            m_page = saving ? Page::List : Page::Failure;
            render();
            if (result.is_error())
                show_error(result.error());
            return;
        }
        auto const& obj = result.value().as_object();
        m_revision = obj.get_integer<u64>("revision"sv).value_or(0);
        m_draft.active = obj.get_string("active"sv).value_or("direct"_string);
        m_draft.options = obj.get_object("options"sv).value_or(JsonObject {});
        m_dirty = false;
        m_page = Page::List;
        if (saving)
            applied();
        render(saving ? "Settings applied."_string : String {});
    }

    ErrorOr<void> transfer(ByteString const& path, bool exporting)
    {
        if (exporting) {
            auto tmp = ByteString::formatted("{}.{}", path, generate_random_uuid());
            auto file = TRY(Core::File::open(tmp, Core::File::OpenMode::Write | Core::File::OpenMode::MustBeNew, 0600));
            ArmedScopeGuard cleanup = [&] { (void)Core::System::unlink(tmp); };
            auto data = m_draft.options.serialized();
            TRY(file->write_until_depleted(data.bytes()));
            if (::fsync(file->fd()) < 0)
                return Error::from_errno(errno);
            file->close();
            TRY(Core::System::rename(tmp, path));
            cleanup.disarm();
        } else {
            auto file = TRY(Core::File::open(path, Core::File::OpenMode::Read | Core::File::OpenMode::Nonblocking));
            auto st = TRY(file->stat());
            if (!S_ISREG(st.st_mode) || st.st_size <= 0 || static_cast<size_t>(st.st_size) > 16 * MiB)
                return Error::from_string_literal("Choose a ZeroOmega backup up to 16 MB.");
            auto bytes = TRY(ByteBuffer::create_uninitialized(st.st_size));
            TRY(file->read_until_filled(bytes));
            auto options = TRY(JsonValue::from_string(bytes));
            if (!options.is_object() || options.as_object().get_u32("schemaVersion"sv) != 2u)
                return Error::from_string_literal("Expected a ZeroOmega version 2 backup.");
            auto const& obj = options.as_object();
            auto active = obj.get_string("-startupProfileName"sv).value_or("direct"_string);
            HTTP::ProxyConfiguration config;
            TRY(config.set_omega(obj, active));
            m_draft.options = obj;
            m_draft.active = active;
            m_dirty = true;
        }
        return {};
    }

    void choose_file(bool exporting)
    {
        m_busy = true;
        m_page = Page::List;
        render("Waiting for file selection…"_string);
        auto callback = [weak = make_weak_ptr(), exporting, id = m_id](Optional<ByteString> path) {
            if (!weak || weak->m_id != id)
                return;
            weak->m_busy = false;
            if (!path.has_value())
                return weak->render();
            auto result = weak->transfer(*path, exporting);
            weak->render(exporting && !result.is_error() ? "Backup exported."_string : String {});
            if (result.is_error())
                weak->show_error(result.error());
        };
        if (exporting)
            m_picker.choose_proxy_export(move(callback));
        else
            m_picker.choose_proxy_import(move(callback));
    }

    JsonObject profile() const
    {
        return m_draft.options.get_object(MUST(String::formatted("+{}", m_name))).value_or(JsonObject {});
    }

    ErrorOr<void> execute(StringView key, JsonObject fields)
    {
        auto const previous_page = m_page;
        if (key == "close"sv || key == "back"sv || key == "discard"sv) {
            if (m_page == Page::Failure || key == "discard"sv || (m_page == Page::List && !m_dirty)) {
                m_id = {};
                clear_dialog_credentials();
                m_draft = {};
                m_names.clear();
                m_name = {};
                m_field = {};
                if (changed)
                    changed();
                return {};
            }
            if (m_page == Page::List)
                m_page = Page::Discard;
            else if (m_page == Page::Create || m_page == Page::Profile || m_page == Page::Discard || m_page == Page::Export)
                m_page = Page::List;
            else
                m_page = Page::Profile;
            if (previous_page == Page::Server && m_page != Page::Server) {
                clear_dialog_credentials();
                m_field = {};
            }
        } else if (key == "apply"sv && m_dirty) {
            JsonObject data;
            data.set("revision"sv, m_revision);
            data.set("active"sv, m_draft.active);
            data.set("options"sv, m_draft.options);
            m_busy = true;
            render("Applying settings…"_string);
            request("proxy.replace"_string, move(data), [weak = make_weak_ptr(), id = m_id](auto result) {
                if (weak && weak->m_id == id)
                    weak->received(move(result), true);
            });
            return {};
        } else if (key == "import"sv || key == "save-file"sv) {
            choose_file(key == "save-file"sv);
            return {};
        } else if (key == "export"sv) {
            m_page = Page::Export;
        } else if (key == "new"sv) {
            m_page = Page::Create;
        } else if (key.starts_with("profile:"sv) || key.starts_with("use:"sv)) {
            auto index = key.substring_view(*key.find(':') + 1).to_number<size_t>();
            if (!index.has_value() || *index >= m_names.size())
                return Error::from_string_literal("Profile unavailable.");
            m_name = m_names[*index];
            m_offset = 0;
            if (key.starts_with("use:"sv)) {
                m_draft.active = m_name;
                m_dirty = true;
            } else {
                m_page = Page::Profile;
            }
        } else if (key == "next"sv || key == "prev"sv) {
            if (key == "next"sv)
                m_offset += page_size;
            else if (m_offset >= page_size)
                m_offset -= page_size;
        } else if (key.starts_with("server:"sv)) {
            m_field = TRY(String::from_utf8(key.substring_view(7)));
            m_page = Page::Server;
        } else if (key == "bypass"sv) {
            m_page = Page::Bypass;
        } else if (key == "default"sv) {
            m_page = Page::Default;
        } else if (key == "rename"sv) {
            m_page = Page::Rename;
        } else if (key == "delete"sv) {
            m_page = Page::Delete;
        } else if (key.starts_with("rule:"sv)) {
            m_index = key.substring_view(5).to_number<size_t>().value_or(0);
            m_page = Page::Rule;
        } else {
            if (m_page != Page::Create)
                fields.set("name"sv, m_name);
            fields.set("field"sv, m_field);
            fields.set("index"sv, m_index);
            if (key == "up"sv || key == "down"sv) {
                fields.set("destination"sv, key == "up"sv ? m_index - 1 : m_index + 1);
                key = "move-rule"sv;
            }
            if (!key.starts_with("save-"sv) && key != "remove-rule"sv && key != "move-rule"sv)
                return Error::from_string_literal("Unknown proxy action.");
            fields.set("action"sv, key.starts_with("save-"sv) ? key.substring_view(5) : key);
            if (key == "save-server"sv && fields.get_string("scheme"sv) == "Default"sv)
                fields.set("scheme"sv, ""sv);
            TRY(m_draft.edit(fields));
            m_dirty = true;
            if (m_page == Page::Create || m_page == Page::Rename) {
                m_name = fields.get_string(m_page == Page::Create ? "name"sv : "value"sv).value_or(String {});
                m_offset = 0;
            } else if (m_page == Page::Rule) {
                m_offset = fields.get_integer<size_t>("destination"sv).value_or(m_index) / page_size * page_size;
            }
            m_page = m_page == Page::Delete ? Page::List : Page::Profile;
            if (previous_page == Page::Server && m_page != Page::Server) {
                clear_dialog_credentials();
                m_field = {};
            }
        }
        render();
        return {};
    }

    static JsonObject button(StringView key, StringView label, int style = 0)
    {
        JsonObject action;
        action.set("key"sv, key);
        action.set("label"sv, label);
        action.set("style"sv, style);
        return action;
    }

    void render(String message = {})
    {
        clear_dialog_credentials();
        m_id = generate_random_uuid();
        m_dialog.set("id"sv, m_id);
        m_dialog.set("kind"sv, "proxy-editor"sv);
        String title = "Proxy settings"_string;
        JsonArray rows;
        JsonArray footer;
        auto row = [&](StringView label, StringView value, std::initializer_list<JsonObject> buttons) {
            JsonObject item;
            item.set("label"sv, label);
            item.set("value"sv, value);
            JsonArray actions;
            for (auto const& b : buttons)
                actions.must_append(b);
            item.set("actions"sv, move(actions));
            rows.must_append(move(item));
        };
        auto field = [&](StringView key, StringView label, StringView value, JsonArray options = {}) {
            JsonObject item;
            item.set("label"sv, label);
            item.set("field"sv, key);
            item.set("value"sv, value);
            item.set("secret"sv, key == "password"sv);
            item.set("multiline"sv, m_page == Page::Bypass);
            item.set("options"sv, move(options));
            rows.must_append(move(item));
        };
        auto submit = [&](StringView key, StringView label) {
            footer.must_append(button("back"sv, "Cancel"sv));
            footer.must_append(button(key, label, 1));
            if (m_page != Page::Bypass)
                m_dialog.set("defaultAction"sv, key);
        };
        auto choices = [](std::initializer_list<StringView> values) {
            JsonArray options;
            for (auto v : values)
                options.must_append(v);
            return options;
        };
        auto profiles = [&] {
            auto values = choices({ "direct"sv, "system"sv });
            for (auto const& name : m_names) {
                if (name != m_name)
                    values.must_append(name);
            }
            return values;
        };

        auto current = profile();
        auto type = current.get_string("profileType"sv).value_or(String {});
        auto rules = current.get_array("rules"sv).value_or(JsonArray {});
        if (m_busy) {
            // The picker or Hub callback will replace this view.
        } else if (m_page == Page::Failure) {
            footer.must_append(button("close"sv, "Close"sv));
        } else if (m_page == Page::List) {
            m_names.clear();
            size_t count = 0;
            m_draft.options.for_each_member([&](String const& key, JsonValue const& val) {
                if (!key.bytes_as_string_view().starts_with('+') || !val.is_object())
                    return;
                auto const& obj = val.as_object();
                auto name = obj.get_string("name"sv).value_or(String {});
                auto index = m_names.size();
                m_names.append(name);
                auto list = obj.get_array("rules"sv);
                count += list.has_value() ? list->size() : 0;
                auto edit = button(MUST(String::formatted("profile:{}", index)), "Edit"sv);
                auto label = obj.get_string("profileType"sv).value_or(String {});
                auto detail = label == "SwitchProfile"sv ? "Rules"sv : label == "FixedProfile"sv ? "Server"sv : "Profile"sv;
                if (name == m_draft.active)
                    row(name, "Active"sv, { edit });
                else
                    row(name, detail, { button(MUST(String::formatted("use:{}", index)), "Use"sv), edit });
            });
            if (message.is_empty())
                message = m_names.is_empty() ? "Add a proxy server or import a ZeroOmega backup."_string
                    : MUST(String::formatted("{} {} · {} {} · Active: {}", m_names.size(), m_names.size() == 1 ? "profile"sv : "profiles"sv, count, count == 1 ? "rule"sv : "rules"sv, m_draft.active));
            if (m_dirty) {
                row("Unsaved changes"sv, ""sv, { button("new"sv, "New profile"sv) });
                footer.must_append(button("discard"sv, "Discard changes"sv));
                footer.must_append(button("apply"sv, "Apply settings"sv, 1));
            } else {
                footer.must_append(button("import"sv, "Import"sv));
                if (!m_names.is_empty())
                    footer.must_append(button("export"sv, "Export"sv));
                footer.must_append(button("back"sv, "Done"sv));
                footer.must_append(button("new"sv, "New profile"sv, 1));
            }
        } else if (m_page == Page::Create) {
            title = "New proxy profile"_string;
            field("name"sv, "Profile name"sv, ""sv);
            field("profileType"sv, "Type"sv, "FixedProfile"sv, choices({ "FixedProfile"sv, "SwitchProfile"sv, "VirtualProfile"sv }));
            submit("save-create"sv, "Create profile"sv);
        } else if (m_page == Page::Profile) {
            title = m_name;
            if (type == "FixedProfile"sv) {
                for (auto key : { "fallbackProxy"sv, "proxyForHttp"sv, "proxyForHttps"sv, "proxyForFtp"sv }) {
                    auto endpoint = current.get_object(key);
                    String text = "Use default"_string;
                    if (endpoint.has_value())
                        text = endpoint->get_string("scheme"sv) == "direct"sv ? "Direct"_string
                            : MUST(String::formatted("{}://{}:{}", endpoint->get_string("scheme"sv).value_or(String {}), endpoint->get_string("host"sv).value_or(String {}), endpoint->get_u32("port"sv).value_or(0)));
                    auto label = key == "fallbackProxy"sv ? "Default server"sv : key == "proxyForHttp"sv ? "HTTP"sv : key == "proxyForHttps"sv ? "HTTPS"sv : "FTP"sv;
                    row(label, text, { button(MUST(String::formatted("server:{}", key)), "Edit"sv) });
                }
                row("Bypass list"sv, ""sv, { button("bypass"sv, "Edit"sv) });
            }
            if (type == "SwitchProfile"sv || type == "VirtualProfile"sv)
                row("Default profile"sv, current.get_string("defaultProfileName"sv).value_or("direct"_string), { button("default"sv, "Edit"sv) });
            if (type == "SwitchProfile"sv) {
                if (m_offset >= rules.size() && m_offset)
                    m_offset -= page_size;
                auto end = min(m_offset + page_size, rules.size());
                message = MUST(String::formatted("{}–{} of {} rules", rules.is_empty() ? 0 : m_offset + 1, end, rules.size()));
                row("Routing rules"sv, ""sv, { button(MUST(String::formatted("rule:{}", rules.size())), "Add rule"sv) });
                for (size_t i = m_offset; i < end; ++i) {
                    if (!rules[i].is_object())
                        continue;
                    auto const& entry = rules[i].as_object();
                    auto cond = entry.get_object("condition"sv).value_or(JsonObject {});
                    row(cond.get_string("pattern"sv).value_or(cond.get_string("conditionType"sv).value_or(String {})), entry.get_string("profileName"sv).value_or(String {}), { button(MUST(String::formatted("rule:{}", i)), "Edit"sv) });
                }
                if (m_offset)
                    footer.must_append(button("prev"sv, "Previous"sv));
                if (end < rules.size())
                    footer.must_append(button("next"sv, "Next"sv));
            }
            footer.must_append(button("delete"sv, "Delete"sv, 2));
            footer.must_append(button("rename"sv, "Rename"sv));
            footer.must_append(button("back"sv, "Done"sv, 1));
        } else if (m_page == Page::Server) {
            title = "Proxy server"_string;
            auto server = current.get_object(m_field).value_or(JsonObject {});
            auto auth = current.get_object("auth"sv).value_or(JsonObject {});
            auto credentials = server.is_empty() || server.get_string("scheme"sv) == "direct"sv
                ? JsonObject {}
                : auth.get_object(m_field).value_or(auth.get_object("all"sv).value_or(JsonObject {}));
            auto schemes = choices({ "http"sv, "https"sv, "socks4"sv, "socks5"sv, "direct"sv });
            if (m_field != "fallbackProxy"sv)
                schemes.must_append("Default"sv);
            field("scheme"sv, "Protocol"sv, server.get_string("scheme"sv).value_or("Default"_string), move(schemes));
            field("host"sv, "Host"sv, server.get_string("host"sv).value_or(String {}));
            field("port"sv, "Port"sv, server.has("port"sv) ? String::number(server.get_u32("port"sv).value_or(0)) : String {});
            field("username"sv, "Username (optional)"sv, credentials.get_string("username"sv).value_or(String {}));
            field("password"sv, "Password (optional)"sv, credentials.get_string("password"sv).value_or(String {}));
            submit("save-server"sv, "Save server"sv);
        } else if (m_page == Page::Bypass) {
            title = "Bypass list"_string;
            StringBuilder lines;
            if (auto entries = current.get_array("bypassList"sv); entries.has_value()) {
                for (auto const& entry : entries->values()) {
                    if (entry.is_object())
                        lines.appendff("{}\n", entry.as_object().get_string("pattern"sv).value_or(String {}));
                }
            }
            field("value"sv, "One pattern per line"sv, lines.string_view());
            submit("save-bypass"sv, "Save"sv);
        } else if (m_page == Page::Rule) {
            bool editing = m_index < rules.size() && rules[m_index].is_object();
            title = editing ? "Edit routing rule"_string : "New routing rule"_string;
            auto rule = editing ? rules[m_index].as_object() : JsonObject {};
            auto cond = rule.get_object("condition"sv).value_or(JsonObject {});
            auto kind = cond.get_string("conditionType"sv).value_or("HostWildcardCondition"_string);
            auto pattern = cond.get_string("pattern"sv).value_or(String {});
            if (kind == "IpCondition"sv)
                pattern = MUST(String::formatted("{}/{}", cond.get_string("ip"sv).value_or(String {}), cond.get_u32("prefixLength"sv).value_or(0)));
            field("conditionType"sv, "Condition"sv, kind, choices({ "HostWildcardCondition"sv, "UrlWildcardCondition"sv, "HostRegexCondition"sv, "UrlRegexCondition"sv, "KeywordCondition"sv, "IpCondition"sv, "BypassCondition"sv, "TrueCondition"sv, "FalseCondition"sv }));
            field("pattern"sv, "Pattern"sv, pattern);
            field("profileName"sv, "Route through"sv, rule.get_string("profileName"sv).value_or("direct"_string), profiles());
            if (editing) {
                JsonObject item;
                JsonArray actions;
                if (m_index)
                    actions.must_append(button("up"sv, "Move up"sv));
                if (m_index + 1 < rules.size())
                    actions.must_append(button("down"sv, "Move down"sv));
                actions.must_append(button("remove-rule"sv, "Remove"sv));
                item.set("label"sv, "Rule"sv);
                item.set("actions"sv, move(actions));
                rows.must_append(move(item));
            }
            submit("save-rule"sv, "Save rule"sv);
        } else if (m_page == Page::Default) {
            title = "Default profile"_string;
            field("profileName"sv, "Route through"sv, current.get_string("defaultProfileName"sv).value_or("direct"_string), profiles());
            submit("save-default"sv, "Save"sv);
        } else if (m_page == Page::Rename) {
            title = "Rename profile"_string;
            field("value"sv, "Profile name"sv, m_name);
            submit("save-rename"sv, "Rename"sv);
        } else if (m_page == Page::Export) {
            title = "Export backup?"_string;
            message = "The backup includes server addresses and any saved proxy passwords. Keep it in a safe location."_string;
            footer.must_append(button("back"sv, "Cancel"sv));
            footer.must_append(button("save-file"sv, "Export backup"sv, 1));
        } else {
            bool removing = m_page == Page::Delete;
            title = removing ? "Delete profile?"_string : "Discard changes?"_string;
            message = removing ? m_name : "Your edits will be lost."_string;
            footer.must_append(button("back"sv, "Cancel"sv));
            footer.must_append(button(removing ? "save-delete"sv : "discard"sv, removing ? "Delete"sv : "Discard"sv, 2));
        }
        m_dialog.set("title"sv, title);
        m_dialog.set("message"sv, message);
        m_dialog.set("rows"sv, move(rows));
        m_dialog.set("footer"sv, move(footer));
        if (changed)
            changed();
    }
};
}
