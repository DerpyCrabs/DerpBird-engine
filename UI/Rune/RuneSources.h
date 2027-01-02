#pragma once

#include <AK/Weakable.h>
#include <UI/Qt/DerpBirdPageSources.h>
#include <UI/Qt/DerpBirdScriptInstall.h>
#include <UI/Qt/DerpBirdScriptStore.h>
#include <UI/Qt/DerpBirdStyleStore.h>

namespace Ladybird {

class RuneSources : public Weakable<RuneSources> {
public:
    using Completion = Function<void(ErrorOr<JsonValue>)>;
    Function<u64(String, JsonValue, Completion)> request;
    Function<void(u64)> cancel;

    ~RuneSources()
    {
        m_destroying = true;
        if (m_install) {
            auto install = move(m_install);
            // Destroying the install cancels any active transport request and timer.
        }
    }

    void start(String const& directory)
    {
        m_folder_config = ByteString::formatted("{}/DerpBirdScriptFolders.json", directory);
        m_styles = make<DerpBirdStyleStore>(MUST(String::formatted("{}/DerpBirdStyles.json", directory)));
        m_scripts = make<DerpBirdScriptStore>(MUST(String::formatted("{}/DerpBirdScripts.json", directory)));
        m_styles->set_async_persistence(true);
        m_scripts->set_async_persistence(true);
        auto load = [&](auto& store, bool scripts) {
            if (auto result = store->load(); result.is_error()) {
                warnln("Cannot read user sources: {}", result.error());
                store = nullptr;
                return;
            }
            publish(scripts, [](auto result) {
                if (result.is_error())
                    warnln("Cannot apply user sources: {}", result.error());
            });
        };
        load(m_styles, false);
        load(m_scripts, true);
    }

    ErrorOr<JsonObject> page(URL::URL const& url, String tab, bool is_private, JsonObject const& data)
    {
        if (!m_styles || !m_scripts)
            return Error::from_string_literal("User sources could not be loaded");
        if (data.get_string("type"sv) == "sources.toggle"sv) {
            if (is_private || m_install)
                return Error::from_string_literal("Change sources in a regular window after installation finishes");
            if (data.get_string("tabId"sv) != tab || data.get_string("url"sv) != url.serialize())
                return Error::from_string_literal("The active page changed; reopen the list");
            auto kind = data.get_string("kind"sv);
            auto id = data.get_string("id"sv);
            auto enabled = data.get_bool("enabled"sv);
            if (!kind.has_value() || !kind->is_one_of("styles"sv, "scripts"sv) || !id.has_value() || !enabled.has_value())
                return Error::from_string_literal("Invalid source toggle");
            bool script = *kind == "scripts"sv;
            auto revision = script ? m_scripts->revision() : m_styles->revision();
            if (data.get_integer<u64>("revision"sv) != revision)
                return Error::from_string_literal("Sources changed in another window; reopen the list");
            auto items = script ? m_scripts->items() : m_styles->items();
            auto item = items.values().find_if([&](auto const& row) { return row.as_object().get_string("id"sv) == *id; });
            if (item == items.values().end())
                return Error::from_string_literal("Source no longer exists");
            (*item).as_object().set("enabled"sv, *enabled);
            if (script)
                TRY(m_scripts->replace(move(items), revision));
            else
                TRY(m_styles->replace(move(items)));
            publish(script, [](auto result) {
                if (result.is_error())
                    warnln("Cannot apply page sources: {}", result.error());
            });
        }
        return derpbird_page_sources(url, move(tab), is_private, *m_styles, *m_scripts);
    }

    void dispatch(StringView type, JsonObject const& data, bool is_private, Completion done)
    {
        bool scripts = type.starts_with("scripts."sv);
        if (scripts ? !m_scripts : !m_styles)
            return done(Error::from_string_literal("User sources could not be loaded"));
        if (type.is_one_of("styles.list"sv, "scripts.list"sv))
            return done(snapshot(scripts));
        if (is_private || (scripts && m_install))
            return done(Error::from_string_literal("Edit sources in a regular window after installation finishes"));
        auto revision = data.get_integer<u64>("revision"sv);
        if (!revision.has_value() || *revision != (scripts ? m_scripts->revision() : m_styles->revision()))
            return done(Error::from_string_literal("Sources changed in another window"));
        if (type == "scripts.file-access"sv) {
            auto id = data.get_string("id"sv);
            auto granted = data.get_bool("granted"sv);
            if (!id.has_value() || !granted.has_value())
                return done(Error::from_string_literal("Missing script permission"));
            if (auto result = m_scripts->set_file_access(*id, *granted, *revision); result.is_error())
                return done(result.release_error());
            return publish(true, move(done));
        }
        auto items = data.get_array("items"sv);
        if (!items.has_value())
            return done(Error::from_string_literal("Missing user sources"));
        if (!scripts) {
            if (auto result = m_styles->replace(*items); result.is_error())
                return done(result.release_error());
            return publish(false, move(done));
        }
        auto prepared = m_scripts->prepare_from_editor(*items, *revision);
        if (prepared.is_error())
            return done(prepared.release_error());
        m_install = DerpBirdScriptInstall::construct(
            prepared.release_value(),
            [weak = make_weak_ptr(), revision = *revision, done = move(done)](ErrorOr<JsonArray> result) mutable {
                if (!weak || weak->m_destroying) {
                    if (done)
                        done(result.is_error() ? result.release_error() : Error::from_string_literal("User sources closed"));
                    return;
                }
                weak->m_install = nullptr;
                if (result.is_error())
                    return done(result.release_error());
                if (auto saved = weak->m_scripts->replace(result.release_value(), revision); saved.is_error())
                    return done(saved.release_error());
                weak->publish(true, move(done));
            },
            DerpBirdScriptInstall::Transport {
                .request = [weak = make_weak_ptr()](JsonValue payload, Completion callback) -> u64 {
                    if (!weak || weak->m_destroying || !weak->request) {
                        if (callback)
                            callback(Error::from_string_literal("User sources unavailable"));
                        return 0;
                    }
                    return weak->request("network.fetch"_string, move(payload), move(callback));
                },
                .cancel = [weak = make_weak_ptr()](u64 id) {
                    if (weak && weak->cancel)
                        weak->cancel(id);
                },
            },
            m_folder_config);
        m_install->start();
    }

private:
    JsonValue snapshot(bool scripts) const
    {
        JsonObject state;
        state.set("revision"sv, scripts ? m_scripts->revision() : m_styles->revision());
        state.set("items"sv, scripts ? m_scripts->items() : m_styles->items());
        return state;
    }

    void publish(bool scripts, Completion done)
    {
        request(scripts ? "scripts.set"_string : "styles.set"_string, scripts ? m_scripts->items() : m_styles->enabled_sections(),
            [state = snapshot(scripts), done = move(done)](auto result) mutable {
                if (result.is_error())
                    return done(result.release_error());
                done(move(state));
            });
    }

    ByteString m_folder_config;
    OwnPtr<DerpBirdStyleStore> m_styles;
    OwnPtr<DerpBirdScriptStore> m_scripts;
    RefPtr<DerpBirdScriptInstall> m_install;
    bool m_destroying { false };
};

}
