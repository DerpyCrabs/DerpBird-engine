/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "RuneLanguage.h"

#include <AK/Array.h>
#include <AK/ByteString.h>
#include <AK/CharacterTypes.h>
#include <AK/HashTable.h>
#include <AK/StringBuilder.h>
#include <AK/UnicodeUtils.h>
#include <AK/Utf16View.h>
#include <LibCore/Environment.h>
#include <LibCore/EventLoop.h>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

#if defined(AK_OS_LINUX)
#    include <dlfcn.h>
#endif

namespace Ladybird {

namespace {

#if defined(AK_OS_LINUX)

struct EnchantBroker;
struct EnchantDict;

using EnchantDictDescribeFn = void (*)(char const* lang_tag, char const* provider_name, char const* provider_desc, char const* provider_file, void* user_data);

struct EnchantLibrary {
    AK_ALLOC_WITH_KMALLOC;

    void* handle { nullptr };
    EnchantBroker* (*broker_init)() { nullptr };
    void (*broker_free)(EnchantBroker*) { nullptr };
    int (*broker_dict_exists)(EnchantBroker*, char const*) { nullptr };
    EnchantDict* (*broker_request_dict)(EnchantBroker*, char const*) { nullptr };
    void (*broker_free_dict)(EnchantBroker*, EnchantDict*) { nullptr };
    void (*broker_list_dicts)(EnchantBroker*, EnchantDictDescribeFn, void*) { nullptr };
    int (*dict_check)(EnchantDict*, char const*, ssize_t) { nullptr };
    char** (*dict_suggest)(EnchantDict*, char const*, ssize_t, size_t*) { nullptr };
    void (*dict_add)(EnchantDict*, char const*, ssize_t) { nullptr };
    void (*dict_free_string_list)(EnchantDict*, char**) { nullptr };
    int (*dict_is_word_character)(EnchantDict*, u32, size_t) { nullptr };

    ~EnchantLibrary()
    {
        if (handle)
            dlclose(handle);
    }

    bool load()
    {
        static constexpr Array library_names { "libenchant-2.so.2", "libenchant-2.so" };
        for (auto const* name : library_names) {
            handle = dlopen(name, RTLD_LAZY | RTLD_LOCAL);
            if (handle)
                break;
        }
        if (!handle)
            return false;

        auto load_symbol = [this]<typename Fn>(char const* symbol, Fn& out) -> bool {
            out = reinterpret_cast<Fn>(dlsym(handle, symbol));
            return out != nullptr;
        };

        bool ok = load_symbol("enchant_broker_init", broker_init)
            && load_symbol("enchant_broker_free", broker_free)
            && load_symbol("enchant_broker_dict_exists", broker_dict_exists)
            && load_symbol("enchant_broker_request_dict", broker_request_dict)
            && load_symbol("enchant_broker_free_dict", broker_free_dict)
            && load_symbol("enchant_dict_check", dict_check)
            && load_symbol("enchant_dict_suggest", dict_suggest)
            && load_symbol("enchant_dict_add", dict_add)
            && load_symbol("enchant_dict_free_string_list", dict_free_string_list);

        if (!ok) {
            dlclose(handle);
            handle = nullptr;
            return false;
        }

        // Optional helpers (available in enchant-2 >= 2.2)
        (void)load_symbol("enchant_broker_list_dicts", broker_list_dicts);
        (void)load_symbol("enchant_dict_is_word_character", dict_is_word_character);
        return true;
    }
};

static ByteString primary_language_subtag(StringView tag)
{
    if (auto sep = tag.find_any_of("_-"sv); sep.has_value() && *sep > 0)
        tag = tag.substring_view(0, *sep);
    StringBuilder lower;
    for (auto ch : tag)
        lower.append(static_cast<char>(to_ascii_lowercase(ch)));
    return lower.to_byte_string();
}

static bool has_region_subtag(StringView tag)
{
    return tag.find_any_of("_-"sv).has_value();
}

static void append_unique_tag(Vector<ByteString>& tags, StringView raw)
{
    auto trimmed = raw.trim_whitespace();
    if (trimmed.is_empty())
        return;

    if (auto dot = trimmed.find('.'); dot.has_value())
        trimmed = trimmed.substring_view(0, *dot);
    if (auto at = trimmed.find('@'); at.has_value())
        trimmed = trimmed.substring_view(0, *at);
    if (trimmed.is_empty() || trimmed.equals_ignoring_ascii_case("C"sv) || trimmed.equals_ignoring_ascii_case("POSIX"sv))
        return;

    StringBuilder normalized;
    for (auto ch : trimmed)
        normalized.append(ch == '-' ? '_' : ch);
    auto tag = normalized.to_byte_string();
    if (!tags.contains_slow(tag))
        tags.append(move(tag));

    if (auto sep = trimmed.find_any_of("_-"sv); sep.has_value() && *sep > 0) {
        ByteString primary { trimmed.substring_view(0, *sep) };
        if (!tags.contains_slow(primary))
            tags.append(move(primary));
    }
}

static Vector<ByteString> preferred_enchant_language_tags()
{
    Vector<ByteString> tags;
    if (auto language = Core::Environment::get("LANGUAGE"sv); language.has_value()) {
        for (auto part : language->split_view(':'))
            append_unique_tag(tags, part);
    }
    for (auto variable : Array { "LC_ALL"sv, "LC_CTYPE"sv, "LANG"sv }) {
        if (auto value = Core::Environment::get(variable); value.has_value())
            append_unique_tag(tags, *value);
    }
    append_unique_tag(tags, "en_US"sv);
    append_unique_tag(tags, "en"sv);
    return tags;
}

static bool fallback_is_word_character(u32 code_point, size_t position)
{
    if (is_ascii_alpha(code_point) || is_ascii_digit(code_point))
        return true;
    if (code_point >= 0x80)
        return true;
    if (code_point == '\'' || code_point == 0x2019)
        return position != 2;
    if (code_point == '-')
        return position == 1;
    return false;
}

static bool has_letter_code_point(Utf16View word)
{
    size_t index = 0;
    while (index < word.length_in_code_units()) {
        auto code_point = word.code_point_at(index);
        if (is_ascii_alpha(code_point) || code_point >= 0x80)
            return true;
        index += AK::UnicodeUtils::code_unit_length_for_code_point(code_point);
    }
    return false;
}

class EnchantSpellChecker final : public WebView::SpellChecker {
public:
    static OwnPtr<WebView::SpellChecker> create()
    {
        return adopt_own(*new EnchantSpellChecker());
    }

    virtual ~EnchantSpellChecker() override
    {
        m_alive->store(false, std::memory_order_release);
        {
            std::lock_guard lock(m_queue_mutex);
            m_stop_worker = true;
        }
        m_queue_cv.notify_one();
        if (m_worker.joinable())
            m_worker.join();
    }

    virtual DocumentTag create_document_tag() override
    {
        return m_next_document_tag++;
    }

    virtual void close_document_tag(DocumentTag tag) override
    {
        std::lock_guard lock(m_ignored_mutex);
        m_ignored_words.remove(tag);
    }

    virtual void check(DocumentTag tag, Utf16String const& text, Function<void(Vector<Web::SpellingError>)> on_complete) override
    {
        enqueue_task([this, tag, text, on_complete = move(on_complete), owner_loop = m_owner_loop, alive = m_alive]() mutable {
            Vector<Web::SpellingError> errors;
            if (ensure_enchant_initialized_on_worker() && alive->load(std::memory_order_acquire)) {
                HashTable<Utf16String> ignored_snapshot;
                {
                    std::lock_guard lock(m_ignored_mutex);
                    if (auto ignored = m_ignored_words.get(tag); ignored.has_value())
                        ignored_snapshot = *ignored;
                }

                auto view = text.utf16_view();
                auto const length = view.length_in_code_units();
                size_t index = 0;

                while (index < length) {
                    auto code_point = view.code_point_at(index);
                    auto code_point_length = AK::UnicodeUtils::code_unit_length_for_code_point(code_point);
                    if (!is_word_character_on_worker(code_point, 0)) {
                        index += code_point_length;
                        continue;
                    }

                    auto start = index;
                    index += code_point_length;
                    while (index < length) {
                        auto next_code_point = view.code_point_at(index);
                        if (!is_word_character_on_worker(next_code_point, 1))
                            break;
                        index += AK::UnicodeUtils::code_unit_length_for_code_point(next_code_point);
                    }

                    auto end = index;
                    while (end > start) {
                        auto previous_index = end;
                        auto last_code_point = view.previous_code_point_at(previous_index);
                        if (is_word_character_on_worker(last_code_point, 2))
                            break;
                        end = previous_index;
                    }

                    if (end > start) {
                        auto word = view.substring_view(start, end - start);
                        if (is_misspelled_on_worker(ignored_snapshot, word))
                            errors.append({ static_cast<u32>(start), static_cast<u32>(end - start) });
                    }
                }
            }

            if (!alive->load(std::memory_order_acquire))
                return;

            owner_loop->deferred_invoke([alive = move(alive), on_complete = move(on_complete), errors = move(errors)]() mutable {
                if (alive->load(std::memory_order_acquire) && on_complete)
                    on_complete(move(errors));
            });
        });
    }

    virtual void guesses(DocumentTag, Utf16String const& word, Function<void(Vector<Utf16String>)> on_complete) override
    {
        enqueue_task([this, word, on_complete = move(on_complete), owner_loop = m_owner_loop, alive = m_alive]() mutable {
            Vector<Utf16String> results;
            if (ensure_enchant_initialized_on_worker() && alive->load(std::memory_order_acquire)) {
                auto utf8_or_error = word.utf16_view().to_byte_string(AllowLonelySurrogates::No);
                if (!utf8_or_error.is_error() && !utf8_or_error.value().is_empty()) {
                    auto const& utf8 = utf8_or_error.value();
                    for (auto* dict : m_dicts) {
                        size_t suggestion_count = 0;
                        char** suggestions = m_library->dict_suggest(dict, utf8.characters(), static_cast<ssize_t>(utf8.length()), &suggestion_count);
                        if (!suggestions)
                            continue;
                        for (size_t i = 0; i < suggestion_count; ++i) {
                            if (!suggestions[i])
                                continue;
                            auto guess = Utf16String::from_utf8_with_replacement_character({ suggestions[i], strlen(suggestions[i]) }, Utf16String::WithBOMHandling::No);
                            if (!results.contains_slow(guess))
                                results.append(move(guess));
                        }
                        m_library->dict_free_string_list(dict, suggestions);
                    }
                }
            }

            if (!alive->load(std::memory_order_acquire))
                return;

            owner_loop->deferred_invoke([alive = move(alive), on_complete = move(on_complete), results = move(results)]() mutable {
                if (alive->load(std::memory_order_acquire) && on_complete)
                    on_complete(move(results));
            });
        });
    }

    virtual void ignore(DocumentTag tag, Utf16String const& word) override
    {
        std::lock_guard lock(m_ignored_mutex);
        m_ignored_words.ensure(tag).set(word);
    }

    virtual void learn(DocumentTag, Utf16String const& word) override
    {
        enqueue_task([this, word, alive = m_alive]() {
            if (!alive->load(std::memory_order_acquire) || !ensure_enchant_initialized_on_worker())
                return;
            auto utf8_or_error = word.utf16_view().to_byte_string(AllowLonelySurrogates::No);
            if (utf8_or_error.is_error() || utf8_or_error.value().is_empty())
                return;
            auto const& utf8 = utf8_or_error.value();
            for (auto* dict : m_dicts)
                m_library->dict_add(dict, utf8.characters(), static_cast<ssize_t>(utf8.length()));
        });
    }

    virtual bool learns_for_every_tag() const override { return true; }
    virtual bool can_suggest() const override { return false; }

private:
    EnchantSpellChecker()
        : m_owner_loop(Core::EventLoop::current_weak())
        , m_preferred_tags(preferred_enchant_language_tags())
    {
    }

    void ensure_worker_started()
    {
        if (m_worker.joinable())
            return;
        m_worker = std::thread([this] { worker_main(); });
    }

    void enqueue_task(Function<void()> task)
    {
        ensure_worker_started();
        {
            std::lock_guard lock(m_queue_mutex);
            if (m_stop_worker)
                return;
            m_tasks.push_back(move(task));
        }
        m_queue_cv.notify_one();
    }

    void worker_main()
    {
        for (;;) {
            Function<void()> task;
            {
                std::unique_lock lock(m_queue_mutex);
                m_queue_cv.wait(lock, [this] { return m_stop_worker || !m_tasks.empty(); });
                if (m_stop_worker)
                    break;
                task = move(m_tasks.front());
                m_tasks.pop_front();
            }
            if (task)
                task();
        }
        teardown_enchant_on_worker();
    }

    bool ensure_enchant_initialized_on_worker()
    {
        if (m_initialized)
            return m_broker != nullptr && !m_dicts.is_empty();
        m_initialized = true;

        auto library = make<EnchantLibrary>();
        if (!library->load())
            return false;

        auto* broker = library->broker_init();
        if (!broker)
            return false;

        Vector<EnchantDict*> dicts;
        HashTable<ByteString> loaded_regional_primaries;
        HashTable<ByteString> loaded_tags;

        auto try_request_tag = [&](ByteString const& tag) {
            if (tag.is_empty() || loaded_tags.contains(tag))
                return;
            auto primary = primary_language_subtag(tag.view());
            // Skip bare primary tag (e.g. "en") if a regional tag (e.g. "en_US") already loaded.
            if (!has_region_subtag(tag.view()) && loaded_regional_primaries.contains(primary))
                return;
            if (!library->broker_dict_exists(broker, tag.characters()))
                return;
            if (auto* dict = library->broker_request_dict(broker, tag.characters())) {
                dicts.append(dict);
                loaded_tags.set(tag);
                if (has_region_subtag(tag.view()))
                    loaded_regional_primaries.set(move(primary));
            }
        };

        for (auto const& tag : m_preferred_tags)
            try_request_tag(tag);

        if (dicts.is_empty() && library->broker_list_dicts) {
            Vector<ByteString> available_tags;
            library->broker_list_dicts(
                broker,
                [](char const* lang_tag, char const*, char const*, char const*, void* user_data) {
                    if (!lang_tag || !*lang_tag)
                        return;
                    auto* list = static_cast<Vector<ByteString>*>(user_data);
                    ByteString tag { lang_tag, strlen(lang_tag) };
                    if (!list->contains_slow(tag))
                        list->append(move(tag));
                },
                &available_tags);
            if (!available_tags.is_empty())
                try_request_tag(available_tags.first());
        }

        if (dicts.is_empty()) {
            library->broker_free(broker);
            return false;
        }

        m_library = move(library);
        m_broker = broker;
        m_dicts = move(dicts);
        return true;
    }

    void teardown_enchant_on_worker()
    {
        if (m_library && m_broker) {
            for (auto* dict : m_dicts)
                m_library->broker_free_dict(m_broker, dict);
            m_dicts.clear();
            m_library->broker_free(m_broker);
            m_broker = nullptr;
        }
        m_library.clear();
    }

    bool is_word_character_on_worker(u32 code_point, size_t position) const
    {
        if (m_library && m_library->dict_is_word_character)
            return m_library->dict_is_word_character(nullptr, code_point, position) != 0;
        return fallback_is_word_character(code_point, position);
    }

    bool is_misspelled_on_worker(HashTable<Utf16String> const& ignored_words, Utf16View word) const
    {
        if (word.is_empty() || !has_letter_code_point(word))
            return false;

        if (!ignored_words.is_empty() && ignored_words.contains(Utf16String::from_utf16(word)))
            return false;

        auto utf8_or_error = word.to_byte_string(AllowLonelySurrogates::No);
        if (utf8_or_error.is_error() || utf8_or_error.value().is_empty())
            return false;

        auto const& utf8 = utf8_or_error.value();
        for (auto* dict : m_dicts) {
            if (m_library->dict_check(dict, utf8.characters(), static_cast<ssize_t>(utf8.length())) <= 0)
                return false;
        }
        return !m_dicts.is_empty();
    }

    NonnullRefPtr<Core::WeakEventLoopReference> m_owner_loop;
    std::shared_ptr<std::atomic<bool>> m_alive { std::make_shared<std::atomic<bool>>(true) };
    Vector<ByteString> m_preferred_tags;

    // Worker-owned Enchant state (lazily initialized on worker thread)
    bool m_initialized { false };
    OwnPtr<EnchantLibrary> m_library;
    EnchantBroker* m_broker { nullptr };
    Vector<EnchantDict*> m_dicts;

    DocumentTag m_next_document_tag { 1 };
    std::mutex m_ignored_mutex;
    HashMap<DocumentTag, HashTable<Utf16String>> m_ignored_words;

    std::mutex m_queue_mutex;
    std::condition_variable m_queue_cv;
    std::deque<Function<void()>> m_tasks;
    bool m_stop_worker { false };
    std::thread m_worker;
};

#endif // defined(AK_OS_LINUX)

} // namespace

RuneLanguage::RuneLanguage(HubServerEndpoint::Proxy& hub)
    : RuneLanguage(hub, create_platform_spell_checker(), create_platform_translator())
{
}

RuneLanguage::RuneLanguage(HubServerEndpoint::Proxy& hub, OwnPtr<WebView::SpellChecker> spell_checker, OwnPtr<WebView::Translator> translator)
    : m_hub(hub)
    , m_spell_checker(move(spell_checker))
    , m_translator(move(translator))
{
    wire_translator_callbacks();
}

RuneLanguage::~RuneLanguage()
{
    if (m_translator) {
        m_translator->on_languages_changed = nullptr;
        for (auto const& [hub_session_id, native_session] : m_translator_sessions) {
            (void)hub_session_id;
            m_translator->close_session(native_session);
        }
    }
    m_translator_sessions.clear();

    if (m_spell_checker) {
        for (auto const& [hub_tag, native_tag] : m_spell_document_tags) {
            (void)hub_tag;
            m_spell_checker->close_document_tag(native_tag);
        }
    }
    m_spell_document_tags.clear();
}

OwnPtr<WebView::SpellChecker> RuneLanguage::create_platform_spell_checker()
{
#if defined(AK_OS_LINUX)
    return EnchantSpellChecker::create();
#else
    return nullptr;
#endif
}

OwnPtr<WebView::Translator> RuneLanguage::create_platform_translator()
{
    // Linux has no built-in system translation service.
    return nullptr;
}

void RuneLanguage::populate_ui_info(Hub::UIInfo& info) const
{
    info.has_translator = has_translator();
    info.has_spell_checker = has_spell_checker();
    info.spell_checker_learns_for_every_tag = spell_checker_learns_for_every_tag();
    info.spell_checker_can_suggest = spell_checker_can_suggest();
}

void RuneLanguage::wire_translator_callbacks()
{
    if (!m_translator)
        return;

    m_translator->on_languages_changed = [weak = make_weak_ptr()] {
        if (auto* self = weak.ptr())
            self->m_hub.async_translator_languages_changed();
    };
}

void RuneLanguage::translator_detect_language(u64 request_id, Web::TranslationLanguageSample sample)
{
    auto* translator = m_translator.ptr();
    if (!translator) {
        m_hub.async_translator_language_detected(request_id, {});
        return;
    }
    translator->detect_language(sample, [weak = make_weak_ptr(), request_id](Optional<String> language) {
        if (auto* self = weak.ptr())
            self->m_hub.async_translator_language_detected(request_id, move(language));
    });
}

void RuneLanguage::translator_target_languages(u64 request_id, String source_language, Vector<String> candidates)
{
    auto* translator = m_translator.ptr();
    if (!translator) {
        m_hub.async_translator_target_languages_ready(request_id, {});
        return;
    }
    translator->target_languages(source_language, candidates, [weak = make_weak_ptr(), request_id](Vector<WebView::Translator::TargetLanguage> target_languages) {
        if (auto* self = weak.ptr())
            self->m_hub.async_translator_target_languages_ready(request_id, move(target_languages));
    });
}

void RuneLanguage::translator_create_session(u64 session_id, String source_language, String target_language, bool prefer_higher_quality)
{
    if (auto* translator = m_translator.ptr())
        m_translator_sessions.set(session_id, translator->create_session(source_language, target_language, prefer_higher_quality));
}

void RuneLanguage::translator_choose_session_model_again(u64 session_id, bool prefer_higher_quality)
{
    auto* translator = m_translator.ptr();
    if (!translator)
        return;
    if (auto session = m_translator_sessions.get(session_id); session.has_value())
        translator->choose_session_model_again(*session, prefer_higher_quality);
}

void RuneLanguage::translator_close_session(u64 session_id)
{
    auto session = m_translator_sessions.take(session_id);
    if (auto* translator = m_translator.ptr(); translator && session.has_value())
        translator->close_session(*session);
}

void RuneLanguage::translator_translate(u64 request_id, u64 session_id, Web::TranslationUnit unit)
{
    auto* translator = m_translator.ptr();
    auto session = m_translator_sessions.get(session_id);
    if (!translator || !session.has_value()) {
        m_hub.async_translator_translation_finished(request_id, {});
        return;
    }
    translator->translate(*session, move(unit), [weak = make_weak_ptr(), request_id](Optional<Vector<Web::TranslationRun>> runs) {
        if (auto* self = weak.ptr())
            self->m_hub.async_translator_translation_finished(request_id, move(runs));
    });
}

void RuneLanguage::translator_open_language_download_settings()
{
    if (auto* translator = m_translator.ptr())
        translator->open_language_download_settings();
}

// The Hub picks its own tag for each document, and the platform gets a tag of its own the first time one is used.
WebView::SpellChecker::DocumentTag RuneLanguage::spell_document_tag(WebView::SpellChecker& spell_checker, i64 document_tag)
{
    return m_spell_document_tags.ensure(document_tag, [&] { return spell_checker.create_document_tag(); });
}

void RuneLanguage::spell_checker_close_document(i64 document_tag)
{
    auto native_tag = m_spell_document_tags.take(document_tag);
    if (auto* spell_checker = m_spell_checker.ptr(); spell_checker && native_tag.has_value())
        spell_checker->close_document_tag(*native_tag);
}

void RuneLanguage::spell_checker_check(u64 request_id, i64 document_tag, Utf16String text)
{
    auto* spell_checker = m_spell_checker.ptr();
    if (!spell_checker) {
        m_hub.async_spell_checker_checked(request_id, {});
        return;
    }
    spell_checker->check(spell_document_tag(*spell_checker, document_tag), text, [weak = make_weak_ptr(), request_id](Vector<Web::SpellingError> errors) {
        if (auto* self = weak.ptr())
            self->m_hub.async_spell_checker_checked(request_id, move(errors));
    });
}

void RuneLanguage::spell_checker_guesses(u64 request_id, i64 document_tag, Utf16String word)
{
    auto* spell_checker = m_spell_checker.ptr();
    if (!spell_checker) {
        m_hub.async_spell_checker_guessed(request_id, {});
        return;
    }
    spell_checker->guesses(spell_document_tag(*spell_checker, document_tag), word, [weak = make_weak_ptr(), request_id](Vector<Utf16String> guesses) {
        if (auto* self = weak.ptr())
            self->m_hub.async_spell_checker_guessed(request_id, move(guesses));
    });
}

void RuneLanguage::spell_checker_ignore(i64 document_tag, Utf16String word)
{
    if (auto* spell_checker = m_spell_checker.ptr())
        spell_checker->ignore(spell_document_tag(*spell_checker, document_tag), word);
}

void RuneLanguage::spell_checker_learn(i64 document_tag, Utf16String word)
{
    if (auto* spell_checker = m_spell_checker.ptr())
        spell_checker->learn(spell_document_tag(*spell_checker, document_tag), word);
}

void RuneLanguage::spell_checker_suggest(u64 request_id, i64 document_tag, Utf16String text, u32 caret_offset)
{
    auto* spell_checker = m_spell_checker.ptr();
    if (!spell_checker) {
        m_hub.async_spell_checker_suggested(request_id, {});
        return;
    }
    spell_checker->suggest(spell_document_tag(*spell_checker, document_tag), text, caret_offset, [weak = make_weak_ptr(), request_id](Optional<Web::WritingSuggestion> suggestion) {
        if (auto* self = weak.ptr())
            self->m_hub.async_spell_checker_suggested(request_id, move(suggestion));
    });
}

void RuneLanguage::spell_checker_find_text_replacement(u64 request_id, i64 document_tag, Utf16String text)
{
    auto* spell_checker = m_spell_checker.ptr();
    if (!spell_checker) {
        m_hub.async_spell_checker_found_text_replacement(request_id, {});
        return;
    }
    spell_checker->find_text_replacement(spell_document_tag(*spell_checker, document_tag), text, [weak = make_weak_ptr(), request_id](Optional<Web::TextReplacement> replacement) {
        if (auto* self = weak.ptr())
            self->m_hub.async_spell_checker_found_text_replacement(request_id, move(replacement));
    });
}

} // namespace Ladybird
