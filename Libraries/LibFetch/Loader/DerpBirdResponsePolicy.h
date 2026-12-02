#pragma once

#include <LibFetch/Fetch/Engine/NetworkLoadRequest.h>
#include <LibFetch/Loader/ContentBlocker.h>
#include <LibRequests/Request.h>

namespace Web {

template<typename Log>
NonnullRefPtr<HTTP::HeaderList const> derpbird_response_headers(Fetch::Engine::NetworkLoadRequest const& request, Requests::Request const& protocol_request, NonnullRefPtr<HTTP::HeaderList const> const& response_headers, bool enabled, Log log)
{
    NonnullRefPtr<HTTP::HeaderList const> effective_headers = response_headers;
    auto type = ContentBlocker::resource_type_from_fetch_metadata(request.destination(), request.initiator_type(), request.request_mode());
    if (request.derpbird_subframe_navigation)
        type = ContentBlocker::ResourceType::Subdocument;
    auto const& ip_addresses = protocol_request.response_policy_ip_addresses();
    auto policy = enabled ? ContentBlocker::the().csp_for_response(*request.url(), request.source_url().value_or(*request.url()), type, request.method(), request.top_level_creation_url(), ip_addresses) : String {};
    auto removals = protocol_request.response_header_policy().value_or_lazy_evaluated([&] {
        return enabled ? ContentBlocker::the().response_header_removals(*request.url(), type) : u8 { 0 };
    });
    auto permissions = enabled ? ContentBlocker::the().response_modifiers(*request.url(), request.source_url().value_or(*request.url()), type, request.method(), true, request.top_level_creation_url(), ip_addresses) : String {};
    if (!policy.is_empty() || !permissions.is_empty() || removals) {
        auto headers = HTTP::HeaderList::create(response_headers->headers());
        headers->set_canonical_host_names(response_headers->canonical_host_names());
        // Derived policy must not survive a later rule change in Fetch cache.
        headers->set({ "Cache-Control"sv, "no-store"sv });
        Array names { "location"sv, "refresh"sv, "report-to"sv, "set-cookie"sv };
        for (size_t i = 0; i < names.size(); ++i)
            if (removals & (1 << i))
                headers->delete_(names[i]);
        if (!policy.is_empty())
            headers->append({ "Content-Security-Policy"sv, policy.bytes_as_string_view() });
        if (!permissions.is_empty())
            headers->append({ "Permissions-Policy"sv, permissions.bytes_as_string_view() });
        effective_headers = move(headers);
        {
            auto log_rules = [&](u8 action, StringView label, String const& fallback) {
                auto rules = ContentBlocker::the().action_rules(*request.url(), request.source_url().value_or(*request.url()), type, request.method(), request.top_level_creation_url(), action, ip_addresses);
                if (rules.is_empty())
                    log(*request.url(), label, fallback);
                else
                    for (auto const& rule : rules)
                        log(*request.url(), label, rule);
            };
            if (!policy.is_empty())
                log_rules(0, "Filter: CSP"sv, policy);
            if (!permissions.is_empty())
                log_rules(1, "Filter: permissions"sv, permissions);
            for (size_t i = 0; i < names.size(); ++i) {
                if ((removals & (1 << i)) && response_headers->contains(names[i]))
                    log_rules(i + 2, "Filter: response"sv, MUST(String::formatted("Removed response header: {}", names[i])));
            }
        }
    }
    return effective_headers;
}

}
