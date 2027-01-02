#pragma once
#include <AK/JsonArray.h>
#include <LibWebView/Application.h>
#include <LibWebView/Profile.h>

#include <AK/Random.h>
#include <AK/ScopeGuard.h>
#include <LibCore/Directory.h>
#include <LibCore/File.h>
#include <LibCore/System.h>
#include <errno.h>
#if !defined(AK_OS_WINDOWS)
#    include <unistd.h>
#endif

namespace Ladybird {
class DerpBirdProxy {
public:
    static ByteString path() { return ByteString::formatted("{}/DerpBirdProxy.json", WebView::Application::profile().paths().config); }
    static ErrorOr<JsonObject> state()
    {
        auto opened = Core::File::open(path(), Core::File::OpenMode::Read);
        if (opened.is_error()) {
            if (opened.error().code() != ENOENT)
                return opened.release_error();
            JsonObject options;
            options.set("schemaVersion"sv, 2);
            JsonObject result;
            result.set("options"sv, move(options));
            result.set("active"sv, "system"sv);
            result.set("revision"sv, 0);
            return result;
        }
        auto file = opened.release_value();
        if (TRY(file->size()) > 16 * MiB)
            return Error::from_string_literal("Could not read proxy settings");
        auto bytes = TRY(file->read_until_eof());
        auto value = TRY(JsonValue::from_string(StringView { bytes.bytes() }));
        if (!value.is_object()) return Error::from_string_literal("Invalid proxy settings");
        return value.as_object();
    }
    static ErrorOr<JsonValue> replace(JsonObject const& request)
    {
        auto previous = TRY(state());
        auto revision = request.get_u32("revision"sv);
        if (!revision.has_value() || revision != previous.get_u32("revision"sv)) return Error::from_string_literal("Proxy settings changed in another window. Reopen the editor.");
        auto options = request.get_object("options"sv);
        auto active = request.get_string("active"sv);
        if (!options.has_value() || !active.has_value()) return Error::from_string_literal("Invalid proxy settings");
        auto configuration = WebView::Application::request_server_options().proxy_configuration;
        TRY(configuration.set_omega(*options, *active));
        JsonObject next;
        next.set("options"sv, *options);
        next.set("active"sv, *active);
        next.set("revision"sv, *revision + 1);
        auto bytes = JsonValue(next).serialized().to_byte_string();
        if (bytes.length() > 16 * 1024 * 1024) return Error::from_string_literal("Proxy settings are too large");
        TRY(Core::Directory::create(WebView::Application::profile().paths().config, Core::Directory::CreateDirectories::Yes, 0700));
        auto destination = path();
        auto temporary = ByteString::formatted("{}.{}", destination, generate_random_uuid());
        auto file = TRY(Core::File::open(temporary, Core::File::OpenMode::Write | Core::File::OpenMode::MustBeNew, 0600));
        ArmedScopeGuard cleanup = [&] { (void)Core::System::unlink(temporary); };
        TRY(file->write_until_depleted(bytes.bytes()));
#if !defined(AK_OS_WINDOWS)
        if (::fsync(file->fd()) < 0 && errno != EINVAL)
            return Error::from_errno(errno);
#endif
        file->close();
        TRY(Core::System::rename(temporary, destination));
        cleanup.disarm();
        WebView::Application::the().set_proxy_configuration(move(configuration));
        return JsonValue(move(next));
    }
};
}
