/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/ByteString.h>
#include <AK/Function.h>
#include <AK/Noncopyable.h>
#include <AK/NonnullRefPtr.h>
#include <AK/Optional.h>
#include <AK/OwnPtr.h>
#include <AK/Types.h>
#include <AK/Vector.h>
#include <AK/Weakable.h>
#include <AK/kmalloc.h>
#include <Hub/HubServerEndpoint.h>
#include <LibWebCommon/HTML/FileFilter.h>
#include <LibWebCommon/HTML/SelectedFile.h>

namespace Ladybird {

class RuneFilePicker final : public Weakable<RuneFilePicker> {
    AK_MAKE_NONCOPYABLE(RuneFilePicker);
    AK_MAKE_NONMOVABLE(RuneFilePicker);

public:
    AK_ALLOC_WITH_KMALLOC;

    explicit RuneFilePicker(HubServerEndpoint::Proxy& hub);
    ~RuneFilePicker();

    // HubClientEndpoint callbacks (wire from RuneBrowser overrides)
    void app_ask_user_for_download_path(u64 request_id, ByteString file, Optional<ByteString> initial_directory);
    void view_request_file_picker(u64 view_id, Web::HTML::FileFilter accepted_file_types, Web::HTML::AllowMultipleFiles allow_multiple_files);

    void choose_extension_to_install();
    void choose_proxy_import(Function<void(Optional<ByteString>)>);
    void choose_proxy_export(Function<void(Optional<ByteString>)>);
    void cancel_view(u64 view_id);

private:
    struct GlibState;

    void open_files(Optional<u64> view_id, Web::HTML::FileFilter, bool allow_multiple, bool installing);
    void with_portal(Optional<u64> view_id, Function<void(bool available)> action);
    ByteString resolve_save_directory(Optional<ByteString> const& initial_directory, Optional<ByteString> const& suggested_file = {}) const;
    void start_open_file_request(Optional<u64> view_id, ByteString title, Web::HTML::FileFilter filter, bool allow_multiple, Function<void(Optional<Vector<ByteString>>, Optional<ByteString> error_message)> on_complete);
    void start_save_file_request(ByteString title, ByteString suggested_name, ByteString directory, Function<void(Optional<ByteString>, Optional<ByteString> error_message)> on_complete);

    HubServerEndpoint::Proxy& m_hub;
    OwnPtr<GlibState> m_glib;
    ByteString m_last_download_directory;
    u64 m_next_token { 1 };
};

} // namespace Ladybird
