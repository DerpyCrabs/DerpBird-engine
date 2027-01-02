/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/HashMap.h>
#include <AK/Noncopyable.h>
#include <AK/Optional.h>
#include <AK/OwnPtr.h>
#include <AK/String.h>
#include <AK/Types.h>
#include <AK/Utf16String.h>
#include <AK/Vector.h>
#include <AK/Weakable.h>
#include <AK/kmalloc.h>
#include <Hub/HubClientEndpoint.h>
#include <Hub/HubServerEndpoint.h>
#include <LibWebView/SpellChecker.h>
#include <LibWebView/Translator.h>

namespace Ladybird {

class RuneLanguage final : public Weakable<RuneLanguage> {
    AK_MAKE_NONCOPYABLE(RuneLanguage);
    AK_MAKE_NONMOVABLE(RuneLanguage);

public:
    AK_ALLOC_WITH_KMALLOC;

    explicit RuneLanguage(HubServerEndpoint::Proxy& hub);
    RuneLanguage(HubServerEndpoint::Proxy& hub, OwnPtr<WebView::SpellChecker> spell_checker, OwnPtr<WebView::Translator> translator);
    ~RuneLanguage();

    static OwnPtr<WebView::SpellChecker> create_platform_spell_checker();
    static OwnPtr<WebView::Translator> create_platform_translator();

    void populate_ui_info(Hub::UIInfo& info) const;

    bool has_translator() const { return m_translator != nullptr; }
    bool has_spell_checker() const { return m_spell_checker != nullptr; }
    bool spell_checker_learns_for_every_tag() const { return m_spell_checker && m_spell_checker->learns_for_every_tag(); }
    bool spell_checker_can_suggest() const { return m_spell_checker && m_spell_checker->can_suggest(); }

    WebView::Translator* translator() { return m_translator.ptr(); }
    WebView::SpellChecker* spell_checker() { return m_spell_checker.ptr(); }

    // HubClientEndpoint callbacks (wire from RuneBrowser overrides)
    void translator_detect_language(u64 request_id, Web::TranslationLanguageSample sample);
    void translator_target_languages(u64 request_id, String source_language, Vector<String> candidates);
    void translator_create_session(u64 session_id, String source_language, String target_language, bool prefer_higher_quality);
    void translator_choose_session_model_again(u64 session_id, bool prefer_higher_quality);
    void translator_close_session(u64 session_id);
    void translator_translate(u64 request_id, u64 session_id, Web::TranslationUnit unit);
    void translator_open_language_download_settings();

    void spell_checker_close_document(i64 document_tag);
    void spell_checker_check(u64 request_id, i64 document_tag, Utf16String text);
    void spell_checker_guesses(u64 request_id, i64 document_tag, Utf16String word);
    void spell_checker_ignore(i64 document_tag, Utf16String word);
    void spell_checker_learn(i64 document_tag, Utf16String word);
    void spell_checker_suggest(u64 request_id, i64 document_tag, Utf16String text, u32 caret_offset);
    void spell_checker_find_text_replacement(u64 request_id, i64 document_tag, Utf16String text);

private:
    void wire_translator_callbacks();
    WebView::SpellChecker::DocumentTag spell_document_tag(WebView::SpellChecker& spell_checker, i64 document_tag);

    HubServerEndpoint::Proxy& m_hub;
    OwnPtr<WebView::SpellChecker> m_spell_checker;
    OwnPtr<WebView::Translator> m_translator;
    HashMap<u64, WebView::Translator::SessionId> m_translator_sessions;
    HashMap<i64, WebView::SpellChecker::DocumentTag> m_spell_document_tags;
};

} // namespace Ladybird
