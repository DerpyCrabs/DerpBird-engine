#pragma once

#include <AK/Weakable.h>
#include <LibGfx/Rect.h>
#include <UI/Qt/DerpBirdCredentialProposal.h>
#include <LibCore/EventLoop.h>
#include <LibWebView/Profile.h>
#include <UI/Qt/DerpBirdCredentialManager.h>

namespace Ladybird {

// Only the local Rune command queue may call this controller. Neither the Hub
// nor automation receives the catalog or the contents of the editor.
class RunePasswordDialog : public Weakable<RunePasswordDialog> {
public:
    using Manager = DerpBirdCredentialManager;
    explicit RunePasswordDialog(OwnPtr<Manager>& manager)
        : m_manager(manager)
    {
    }

    Function<void(u32, String const&)> on_push;
    Function<bool()> focused;
    Function<u64()> clipboard_epoch;
    Function<bool(String const&, u64)> copy;
    Function<void(String, JsonValue, Manager::Completion)> request;
    Function<u64()> active_view;

    bool is_open() const { return m_open; }

    Function<void()> on_accounts_changed;
    Function<void(String const&, String const&)> on_sign_in;

    bool has_challenge() const { return !m_challenge.is_empty(); }

    // Only decorate the local render state. Never publish account metadata on
    // the automation socket or send the password to the Rune editor.
    void append_accounts(JsonObject& state, String const& directory, ByteString const& identity, bool restricted)
    {
        auto dialog = state.get_object("dialog"sv);
        bool eligible = !restricted && !directory.is_empty() && !identity.is_empty()
            && dialog.has_value() && dialog->get_string("kind"sv) == "http-auth"sv;
        auto id = eligible ? dialog->get_string("id"sv).value_or(String {}) : String {};
        auto origin = eligible ? dialog->get_string("title"sv).value_or(String {}) : String {};
        if (m_challenge != id || m_origin != origin || m_auth_view != active_view()) {
            ++m_auth_generation;
            m_challenge = id;
            m_origin = origin;
            m_auth_view = active_view();
            m_accounts = {};
            m_auth_pending = false;
            m_auth_failed = false;
            if (id.is_empty() || origin.is_empty())
                return;
            ensure_manager(directory, identity);
            JsonObject query;
            query.set("type"sv, "credentials.for-origin"sv);
            query.set("id"sv, ""sv);
            query.set("revision"sv, "0"sv);
            query.set("origin"sv, origin);
            Manager::Completion listed = [this, weak = make_weak_ptr(), generation = m_auth_generation](ErrorOr<JsonValue> result) {
                if (!weak || m_auth_generation != generation || result.is_error() || !result.value().is_object())
                    return;
                auto items = result.value().as_object().get_array("items"sv);
                if (!items.has_value())
                    return;
                for (auto const& item : items->values()) {
                    if (item.is_object() && item.as_object().get_string("origin"sv) == m_origin)
                        m_accounts.must_append(item);
                }
                if (!m_accounts.is_empty())
                    on_accounts_changed();
            };
            // Failure to list saved logins must leave manual sign-in usable.
            (void)m_manager->dispatch(move(query), false, listed);
        }
        if (!id.is_empty()) {
            dialog->set("accounts"sv, m_accounts);
            if (m_auth_failed)
                dialog->set("message"sv, "Saved login unavailable. Enter your password."sv);
        }
    }

    bool sign_in(JsonObject const& data)
    {
        if (data.get_string("type"sv) != "dialog.auth-fill"sv)
            return false;
        if (!has_challenge() || data.get_string("id"sv) != m_challenge || m_auth_pending
            || !focused() || active_view() != m_auth_view || m_open)
            return true;
        auto account = data.get_string("account"sv);
        for (auto const& item : m_accounts.values()) {
            auto entry = item.as_object();
            if (!account.has_value() || entry.get_string("id"sv) != account || entry.get_string("origin"sv) != m_origin)
                continue;
            entry.set("type"sv, "credentials.for-fill"sv);
            m_auth_pending = true;
            Manager::Completion filled = [this, weak = make_weak_ptr(), generation = m_auth_generation, entry](ErrorOr<JsonValue> result) {
                if (!weak || generation != m_auth_generation)
                    return;
                m_auth_pending = false;
                if (!focused() || active_view() != m_auth_view || m_open)
                    return;
                if (!result.is_error() && result.value().is_object()) {
                    auto const& login = result.value().as_object();
                    auto user = login.get_string("username"sv);
                    auto password = login.get_string("password"sv);
                    if (user.has_value() && !user->contains(':') && password.has_value()
                        && login.get_string("origin"sv) == m_origin
                        && login.get_string("id"sv) == entry.get_string("id"sv)
                        && login.get_string("revision"sv) == entry.get_string("revision"sv)) {
                        on_sign_in(m_challenge, MUST(String::formatted("{}:{}", *user, *password)));
                        return;
                    }
                }
                m_auth_failed = true;
                on_accounts_changed();
            };
            auto result = m_manager->dispatch(move(entry), false, filled);
            if (result.is_error())
                filled(result.release_error());
            break;
        }
        return true;
    }

    bool suggesting() const { return !m_suggestions.is_empty(); }

    void dismiss_suggestions()
    {
        ++m_focus_generation;
        if (m_fill_from_popup) {
            ++m_generation;
            m_fill_from_popup = false;
        }
        m_document = {};
        if (suggesting()) {
            m_suggestions.clear();
            Core::deferred_invoke([weak = make_weak_ptr()] {
                if (weak && weak->on_accounts_changed)
                    weak->on_accounts_changed();
            });
        }
    }

    void field_focused(JsonObject const& event, String const& directory, ByteString const& identity)
    {
        dismiss_suggestions();
        if (!event.get_bool("available"sv).value_or(false) || !focused() || m_open || has_challenge()
            || directory.is_empty() || identity.is_empty())
            return;
        auto bounds = event.get_object("bounds"sv);
        auto origin = event.get_string("origin"sv).value_or({});
        auto document = event.get_string("document"sv).value_or({});
        if (!bounds.has_value() || origin.is_empty() || document.is_empty())
            return;
        m_field = { bounds->get_integer<int>("x"sv).value_or(0), bounds->get_integer<int>("y"sv).value_or(0),
            bounds->get_integer<int>("width"sv).value_or(0), bounds->get_integer<int>("height"sv).value_or(0) };
        if (m_field.is_empty())
            return;
        m_document = document;
        ensure_manager(directory, identity);
        auto valid = [this, weak = make_weak_ptr(), generation = m_focus_generation, view = active_view()] {
            return weak && generation == m_focus_generation && active_view() == view && focused() && !m_open && !has_challenge();
        };
        JsonObject query;
        query.set("type"sv, "credentials.for-origin"sv);
        query.set("id"sv, ""sv);
        query.set("revision"sv, "0"sv);
        query.set("origin"sv, origin);
        Manager::Completion listed = [this, valid, origin, document](ErrorOr<JsonValue> result) {
            if (!valid() || result.is_error() || !result.value().is_object())
                return;
            auto entries = result.value().as_object().get_array("items"sv);
            if (!entries.has_value() || entries->is_empty())
                return;
            JsonArray matches;
            for (auto const& entry : entries->values()) {
                if (entry.is_object() && entry.as_object().get_string("origin"sv) == origin)
                    matches.must_append(entry);
            }
            if (matches.is_empty())
                return;
            JsonObject check;
            check.set("document"sv, document);
            check.set("origin"sv, origin);
            request("credential.current"_string, move(check), [this, valid, matches = move(matches)](ErrorOr<JsonValue> current) mutable {
                if (!valid() || current.is_error() || !current.value().is_bool() || !current.value().as_bool())
                    return;
                m_suggestions = move(matches);
                on_accounts_changed();
            });
        };
        (void)m_manager->dispatch(move(query), false, listed);
    }

    void append_suggestions(JsonObject& state, Gfx::IntRect page, float scale) const
    {
        if (!suggesting() || state.has("dialog"sv) || scale <= 0)
            return;
        JsonObject popup;
        popup.set("x"sv, page.x() + m_field.x() / scale);
        popup.set("top"sv, page.y() + m_field.y() / scale);
        popup.set("y"sv, page.y() + (float(m_field.y()) + m_field.height()) / scale + 4);
        popup.set("token"sv, String::number(m_focus_generation));
        popup.set("origin"sv, m_suggestions.at(0).as_object().get_string("origin"sv).value());
        popup.set("items"sv, m_suggestions);
        state.set("credentialAutofill"sv, move(popup));
    }

    void reset_offer()
    {
        m_offered_token = {};
        m_proposal.clear();
    }

    bool has_offer() const { return !m_offered_token.is_empty(); }

    void append_offer(JsonObject& state)
    {
        if (has_offer())
            state.set("credentialProposal"sv, m_proposal.metadata());
    }

    // Only Hub's validated form submission and successful HTTP login callbacks
    // reach here. Keep the original site even if login redirects the tab.
    void offer(String origin, String username, String password, String const& directory, ByteString const& identity)
    {
        if (directory.is_empty() || identity.is_empty() || m_open || password.is_empty())
            return;
        reset_offer();
        m_proposal.on_change = [this] {
            m_offered_token = {};
            Core::deferred_invoke([weak = make_weak_ptr()] {
                if (weak && weak->on_accounts_changed)
                    weak->on_accounts_changed();
            });
        };
        auto proposal = m_proposal.propose(origin, username, password, [this, view = active_view()] {
            return view && active_view() == view;
        });
        if (proposal.is_error())
            return;
        auto token = proposal.value().as_object().get_string("token"sv).value();
        ensure_manager(directory, identity);
        JsonObject query;
        query.set("type"sv, "credentials.matches"sv);
        query.set("id"sv, ""sv);
        query.set("revision"sv, "0"sv);
        query.set("origin"sv, move(origin));
        query.set("username"sv, move(username));
        query.set("password"sv, move(password));
        Manager::Completion checked = [this, weak = make_weak_ptr(), token](ErrorOr<JsonValue> reply) {
            if (!weak)
                return;
            auto current = m_proposal.metadata();
            if (!current.is_object() || current.as_object().get_string("token"sv) != token)
                return;
            if (!reply.is_error() && reply.value().is_object()) {
                auto const& result = reply.value().as_object();
                if (result.get_bool("matches"sv).value_or(false) || result.get_bool("blocked"sv).value_or(false))
                    return m_proposal.cancel(token);
            }
            m_offered_token = token;
            on_accounts_changed();
        };
        auto result = m_manager->dispatch(move(query), false, checked);
        if (result.is_error())
            checked(result.release_error());
    }

    bool handle(JsonObject const& data, String const& directory, ByteString const& identity, bool restricted)
    {
        auto type = data.get_string("type"sv).value_or({});
        if (!type.bytes_as_string_view().starts_with("credentials."sv))
            return false;
        if (type == "credentials.autofill-dismiss"sv) {
            dismiss_suggestions();
            return true;
        }
        if (type == "credentials.autofill"sv) {
            if (restricted || !focused() || !suggesting() || data.get_string("token"sv) != String::number(m_focus_generation))
                return true;
            auto id = data.get_string("id"sv).value_or({});
            JsonObject selected;
            for (auto const& entry : m_suggestions.values()) {
                if (!id.is_empty() && entry.as_object().get_string("id"sv) == id) {
                    selected = entry.as_object();
                    break;
                }
            }
            auto document = m_document;
            dismiss_suggestions();
            if (!selected.is_empty()) {
                ++m_generation;
                m_fill_from_popup = true;
                fill(move(selected), move(document));
            }
            return true;
        }
        dismiss_suggestions();
        ++m_generation;
        m_open = !type.is_one_of("credentials.dismiss"sv, "credentials.capture-cancel"sv, "credentials.capture-never"sv, "credentials.capture-save"sv);
        if (!m_open) {
            m_items.clear();
            auto token = data.get_string("token"sv).value_or({});
            if (!has_offer() || token != m_offered_token || restricted || !m_manager)
                return true;
            if (type == "credentials.capture-cancel"sv) {
                m_proposal.cancel(token);
                return true;
            }
            if (!focused())
                return true;
            if (type == "credentials.capture-save"sv) {
                auto payload = m_proposal.take(token, {}, "0"_string);
                if (!payload.is_error())
                    dispatch(payload.value().as_object(), [](JsonValue) { });
            } else if (type == "credentials.capture-never"sv) {
                auto metadata = m_proposal.metadata();
                if (!metadata.is_object())
                    return true;
                JsonObject policy;
                policy.set("type"sv, "credentials.block-origin"sv);
                policy.set("origin"sv, metadata.as_object().get_string("origin"sv).value());
                policy.set("id"sv, ""sv);
                policy.set("revision"sv, "0"sv);
                dispatch(move(policy), [this, token](JsonValue) { m_proposal.cancel(token); });
            }
            return true;
        }
        if (restricted || directory.is_empty() || identity.is_empty()) {
            message("Open a regular profile window to manage passwords."sv);
            return true;
        }
        ensure_manager(directory, identity);
        if (type == "credentials.list"sv) {
            reload();
            return true;
        }
        auto id = data.get_string("id"sv).value_or({});
        JsonObject payload;
        if (type == "credentials.create"sv) {
            payload.set("id"sv, ""sv);
            payload.set("revision"sv, "0"sv);
            payload.set("origin"sv, data.get_string("origin"sv).value_or({}));
        } else {
            for (auto const& item : m_items.values()) {
                if (!id.is_empty() && item.as_object().get_string("id"sv) == id)
                    payload = item.as_object();
            }
            if (payload.is_empty()) {
                message("Reopen Passwords to refresh the list."sv);
                return true;
            }
        }
        if (type.is_one_of("credentials.create"sv, "credentials.update"sv)) {
            if (payload.get_string("origin"sv) != data.get_string("origin"sv) || data.get_string("password"sv).value_or({}).is_empty()) {
                message("Enter a password. To change the site, add a new login."sv);
                return true;
            }
            payload.set("type"sv, "credentials.save"sv);
            payload.set("username"sv, data.get_string("username"sv).value_or({}));
            payload.set("password"sv, data.get_string("password"sv).value());
        } else if (type == "credentials.delete"sv) {
            payload.set("type"sv, "credentials.remove"sv);
        } else if (type.is_one_of("credentials.copy"sv, "credentials.reveal"sv)) {
            payload.set("type"sv, "credentials.reveal"sv);
        } else if (type == "credentials.fill"sv) {
            fill(move(payload));
            return true;
        } else {
            message("This operation is unavailable."sv);
            return true;
        }
        dispatch(move(payload), [this, type, id, epoch = clipboard_epoch()](JsonValue result) {
            if (!type.is_one_of("credentials.copy"sv, "credentials.reveal"sv))
                return reload();
            if (!focused() || !result.is_object())
                return message("Open this window and try again."sv);
            auto password = result.as_object().get_string("password"sv);
            if (!password.has_value())
                return message("Open this window and try again."sv);
            if (type == "credentials.copy"sv) {
                if (!copy(*password, epoch))
                    return message("Clipboard changed. Try copying again."sv);
                return message("Password copied"sv, false);
            }
            result.as_object().set("id"sv, id);
            push(result.as_object(), 8);
        });
        return true;
    }

private:
    String m_challenge;
    String m_origin;
    JsonArray m_accounts;
    u64 m_auth_view { 0 };
    u64 m_auth_generation { 0 };
    bool m_auth_pending { false };
    bool m_auth_failed { false };

    void ensure_manager(String const& directory, ByteString const& identity)
    {
        if (!m_manager) {
            auto profile = WebView::Profile::routing_identifier(identity);
            m_manager = make<Manager>(MUST(String::formatted("{}/Credentials", directory)), MUST(String::from_utf8(profile.view())));
        }
    }

    void fill(JsonObject identity, String document = {})
    {
        auto origin = identity.get_string("origin"sv);
        if (!origin.has_value())
            return message("Reopen Passwords to refresh the list."sv);
        auto view = active_view();
        JsonObject select;
        select.set("origin"sv, *origin);
        request("credential.select"_string, move(select), [this, weak = make_weak_ptr(), view, generation = m_generation, identity = move(identity), document = move(document)](ErrorOr<JsonValue> result) mutable {
            if (!weak || generation != m_generation)
                return;
            if (!focused() || active_view() != view || result.is_error() || !result.value().is_object())
                return message("Select a login field on the saved site first."sv);
            auto const& selection = result.value().as_object();
            if (!document.is_empty() && selection.get_string("document"sv) != document)
                return;
            if (selection.get_string("kind"sv) != "login"sv || selection.get_string("origin"sv) != identity.get_string("origin"sv) || selection.get_string("ticket"sv).value_or({}).is_empty() || !selection.has("document"sv))
                return message("Select a login field on the saved site first."sv);
            JsonObject fields;
            for (auto key : { "ticket"sv, "document"sv, "origin"sv }) {
                auto val = selection.get_string(key);
                if (!val.has_value())
                    return message("Select a login field on the saved site first."sv);
                fields.set(key, *val);
            }
            identity.set("type"sv, "credentials.for-fill"sv);
            dispatch(identity, [this, weak, view, generation, identity, fields = move(fields)](JsonValue reply) mutable {
                if (!focused() || active_view() != view || !reply.is_object())
                    return message("The page has changed."sv);
                auto const& entry = reply.as_object();
                for (auto key : { "origin"sv, "id"sv, "revision"sv }) {
                    if (entry.get_string(key) != identity.get_string(key))
                        return message("The saved login has changed."sv);
                }
                auto username = entry.get_string("username"sv);
                auto password = entry.get_string("password"sv);
                if (!username.has_value() || !password.has_value())
                    return message("Could not access this login."sv);
                fields.set("username"sv, *username);
                fields.set("password"sv, *password);
                request("credential.fill"_string, move(fields), [this, weak, generation](auto status) {
                    if (weak && generation == m_generation)
                        message(status.is_error() ? "The page has changed."sv : "Login filled"sv, status.is_error());
                });
            });
        });
    }

    void reload()
    {
        JsonObject payload;
        payload.set("type"sv, "credentials.list"sv);
        dispatch(move(payload), [this](JsonValue value) {
            if (!value.is_object())
                return message("Could not load saved logins."sv);
            auto items = value.as_object().get_array("items"sv);
            if (!items.has_value())
                return message("Could not load saved logins."sv);
            push(value.as_object());
            m_items = move(*items);
        });
    }

    void dispatch(JsonObject payload, Function<void(JsonValue)> done)
    {
        Manager::Completion callback = [this, weak = make_weak_ptr(), generation = m_generation, done = move(done)](ErrorOr<JsonValue> reply) {
            if (!weak || generation != m_generation)
                return;
            if (reply.is_error())
                return message("Could not access this login. Check the site address and your system keyring."sv);
            done(reply.release_value());
        };
        auto result = m_manager->dispatch(JsonValue { move(payload) }, false, callback);
        if (result.is_error())
            callback(result.release_error());
    }

    void message(StringView text, bool error = true)
    {
        JsonObject data;
        data.set(error ? "error"sv : "status"sv, text);
        push(data);
    }

    void push(JsonObject const& data, u32 channel = 7)
    {
        Core::deferred_invoke([this, weak = make_weak_ptr(), generation = m_generation, channel, text = data.serialized()] {
            if (!weak || generation != m_generation)
                return;
            if (channel == 8 && !focused())
                return message("Open this window and try again."sv);
            on_push(channel, text);
        });
    }

    OwnPtr<Manager>& m_manager;
    DerpBirdCredentialProposal m_proposal;
    String m_offered_token;
    JsonArray m_items;
    JsonArray m_suggestions;
    Gfx::IntRect m_field;
    String m_document;
    u64 m_focus_generation { 0 };
    bool m_fill_from_popup { false };
    bool m_open { false };
    u64 m_generation { 0 };
};

}
