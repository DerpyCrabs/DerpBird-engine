// Integration target: upstream .crate omits its unit-test sources.

    use adblock::{Engine, FilterSet, lists::ParseOptions, request::Request, ip_address::IpAddressEngine};
    #[test]
    fn shared_predicate_survives_header_modifier_and_badfilter_paths() {
        let mut filters = FilterSet::new(true);
        filters.add_filter_list("*$script,ipaddress=10.*\n*$script,ipaddress=192.168.*\n*$script,ipaddress=10.*,badfilter".to_owned(), ParseOptions::default());
        let engine = Engine::new_with_filter_set_no_optimize(filters);
        let request = Request::new("https://ads.example/a", "https://page.example/", "script", "GET").unwrap();
        assert!(!engine.check_network_request(&request).should_block());
        assert!(!engine.check_network_request(&request.clone().with_ip_addresses("10.1.2.3")).should_block());
        assert!(engine.check_network_request(&request.clone().with_ip_addresses("192.168.1.2")).should_block());
        let headers = adblock::response_headers::ResponseHeaderEngine::new(
            r"*$script,ipaddress=/^192\.168\.[0-9]{1,3}\./,header=x-ad:yes");
        let response = vec![("x-ad".to_owned(), "yes".to_owned())];
        assert!(!headers.should_block(&request, &response, false));
        assert!(headers.should_block(&request.clone().with_ip_addresses("192.168.1.2"), &response, false));
        assert!(!headers.should_block(&request.with_ip_addresses("203.0.113.1"), &response, false));
    }

    #[test]
    fn address_rules_keep_url_scope_exceptions_priority_and_original_attribution() {
        let rules = "*$script,ipaddress=192.168.*\n@@||allowed.example^$script,ipaddress=192.168.*\n||important.example^$script,important,ipaddress=lan\n@@||important.example^$script,ipaddress=lan\n*$image,ipaddress=/^203\\.0\\.113\\.[0-9]{1,3}$/";
        let engine = IpAddressEngine::new_for_sources(std::iter::once((rules, "Address fixture")));
        let request = |url, kind| Request::new(url, "https://page.example/", kind, "GET").unwrap();
        let blocked = engine.check(&request("https://ads.example/a", "script"), "192.168.1.2", false);
        assert!(blocked.0);
        assert!(blocked.1.contains("ipaddress=192.168.*"));
        assert!(blocked.1.contains("Address fixture · line 1"));
        assert!(!engine.check(&request("https://allowed.example/a", "script"), "192.168.1.2", false).0);
        assert!(engine.check(&request("https://important.example/a", "script"), "192.168.1.2", true).0);
        assert!(!engine.check(&request("https://ads.example/a", "script"), "192.168.1.2", true).0);
        assert!(!engine.check(&request("https://ads.example/a", "script"), "", false).0);
        assert!(!engine.check(&request("https://ads.example/a", "script"), "not-an-address", false).0);
        assert!(engine.check(&request("https://ads.example/a", "image"), "203.0.113.12", false).0);
        assert!(!engine.check(&request("https://ads.example/a", "image"), "203.0.112.12", false).0);
    }
    #[test]
    fn address_classes_and_badfilter_preserve_native_boundaries() {
        let rules = "*$script,ipaddress=lan\n*$image,ipaddress=loopback\n*$xhr,ipaddress=203.0.113.1\n*$xhr,ipaddress=203.0.113.1,badfilter";
        let engine = IpAddressEngine::new_for_sources(std::iter::once((rules, "")));
        let request = |kind| Request::new("https://ads.example/", "https://page.example/", kind, "GET").unwrap();
        for address in ["10.0.0.1", "172.16.0.1", "192.168.0.1", "169.254.0.1", "::1", "::", "fc00::1", "fd00::2", "::ffff:192.168.1.1"] {
            assert!(engine.check(&request("script"), address, false).0, "{address}");
        }
        for address in ["8.8.8.8", "172.32.0.1", "2001:4860:4860::8888"] {
            assert!(!engine.check(&request("script"), address, false).0, "{address}");
        }
        assert!(engine.check(&request("image"), "127.0.0.1", false).0);
        assert!(!engine.check(&request("image"), "127.0.0.2", false).0);
        assert!(!engine.check(&request("xmlhttprequest"), "203.0.113.1", false).0);
    }

#[test]
fn slash_paths_keep_modifier_regex_and_cosmetic_suffix_scopes() {
    let request = Request::new("http://127.0.0.1/body", "http://127.0.0.1/", "xmlhttprequest", "GET").unwrap().with_ip_addresses("127.0.0.1");
    let modifiers = adblock::response_modifiers::ResponseModifiers::new(std::iter::once(("/body$xhr,ipaddress=loopback,replace=/advert/clean/g", true, "fixture")));
    assert_eq!(modifiers.replacements(&request).len(), 1);
    let mut filters = FilterSet::new(true);
    filters.add_filter_list("example,~/^private\\./##.mixed\nexample##.ordinary".to_owned(), ParseOptions::default());
    let engine = Engine::new_with_filter_set_no_optimize(filters);
    let public = engine.url_cosmetic_resources_without_scriptlets("https://news1.example/");
    assert!(public.hide_selectors.contains(".mixed"));
    assert!(public.hide_selectors.contains(".ordinary"));
    let private = engine.url_cosmetic_resources_without_scriptlets("https://private.example/");
    assert!(!private.hide_selectors.contains(".mixed"));
    assert!(private.hide_selectors.contains(".ordinary"));
}

#[test]
fn urlskip_index_preserves_group_order_source_scope_and_exceptions() {
    use adblock::url_skip::UrlSkipEngine;
    let url = "https://jump.test/path?a=https%3A%2F%2Fone.test%2F&b=https%3A%2F%2Ftwo.test%2F";
    let check = |rules: &str, source: &str, blocked: bool| {
        let engine = UrlSkipEngine::new(std::iter::once((rules, true)));
        let request = Request::new(url, source, "document", "GET").unwrap();
        engine.rewrite(&request, url, blocked)
    };
    let source = "https://reader.test/";
    let rules = "||jump.test^$urlskip=?b\n*$document,from=reader.test,urlskip=?a";
    let (to, rule) = check(rules, source, false).unwrap();
    assert_eq!(to, "https://one.test/");
    assert_eq!(rule, "*$document,from=reader.test,urlskip=?a");
    assert_eq!(check(rules, "https://else.test/", false).unwrap().0, "https://two.test/");
    assert!(check(rules, source, true).is_none());
    assert_eq!(check("*$document,urlskip=?a -blocked", source, true).unwrap().0, "https://one.test/");
    let scoped = format!("{rules}\n@@||jump.test^$urlskip=?a");
    assert_eq!(check(&scoped, source, false).unwrap().0, "https://two.test/");
    assert!(check(&format!("{rules}\n@@*$document,from=reader.test,urlskip"), source, false).is_none());
    assert!(check(&format!("{rules}\n@@||jump.test^$urlskip"), source, false).is_none());

    assert!(check("||jump.test/other$urlskip=?a", source, false).is_none());
}

#[test]
fn uri_transform_index_keeps_source_only_matches_and_exceptions() {
    use adblock::response_modifiers::ResponseModifiers;

    let rules = "||jump.test^$uritransform=/tracking/clear/\n\
        *$document,from=reader.test,uritransform=/click/read/\n\
        @@||jump.test/allow$uritransform=/tracking/clear/\n\
        @@*$document,from=private.test,uritransform";
    let modifiers = ResponseModifiers::new(std::iter::once((rules, true, "example")));
    let matches = |url: &str, from: &str| {
        let request = Request::new(url, from, "document", "GET").unwrap();
        modifiers.transforms(&request).into_iter().map(|op| op.replacement).collect::<Vec<_>>()
    };
    let url = "https://jump.test/click/tracking";
    assert_eq!(matches(url, "https://reader.test/"), ["read", "clear"]);
    assert_eq!(matches(url, "https://else.test/"), ["clear"]);
    assert_eq!(matches("https://jump.test/allow/click/tracking", "https://reader.test/"), ["read"]);
    assert_eq!(matches("https://else.test/click", "https://reader.test/"), ["read"]);
    assert!(matches(url, "https://private.test/").is_empty());
}

#[test]
fn removeparam_defaults_to_network_and_document_but_respects_type_restrictions() {
    let mut filters = FilterSet::new(true);
    filters.add_filter_list(
        "||ads.example^$removeparam=general\n||ads.example^$script,removeparam=script\n||ads.example^$~script,removeparam=except".into(),
        ParseOptions::default(),
    );
    let engine = Engine::new_with_filter_set_no_optimize(filters);
    for kind in ["document", "subdocument", "xmlhttprequest", "script", "image", "font", "stylesheet", "media", "object", "ping", "other"] {
        let request = Request::new(
            "https://ads.example/script?general=1&script=2&except=3&keep=4",
            "https://www.example.net/", kind, "GET",
        ).unwrap();
        let result = engine.check_network_request(&request);
        let expected = if kind == "script" { "except=3" } else { "script=2" };
        assert_eq!(result.rewritten_url, Some(format!("https://ads.example/script?{expected}&keep=4")), "{kind}");
        assert_eq!(engine.check_request_actions(&request).rewritten_url, result.rewritten_url);
    }
}

#[test]
fn shared_rules_skip_only_unrestricted_domain_checks() {
    let request = Request::new("https://ads.test/file", "https://frame.test/", "script", "GET")
        .unwrap()
        .with_top_url("https://top.test/");
    for (condition, expected) in [
        ("", true),
        (",domain=other.test", false),
        (",domain=~frame.test", false),
        (",to=other.test", false),
        (",to=~ads.test", false),
        (",top=other.test", false),
        (",top=~top.test", false),
        (",domain=/other/", false),
        (",top=top.test,to=ads.test,domain=frame.test", true),
    ] {
        let mut filters = FilterSet::new(true);
        filters.add_filter_list(format!("||ads.test^$script{condition}"), ParseOptions::default());
        let engine = Engine::new_with_filter_set(filters);
        let shared = Engine::from_compiled_rules(engine.compiled_rules().to_vec()).unwrap();
        assert_eq!(shared.check_request_actions(&request).should_block(), expected, "{condition}");
    }
}

#[test]
fn effective_actions_skip_unusable_modifiers_and_keep_top_context_separate() {
    let mut filters = FilterSet::new(true);
    filters.add_filter_list(
        "||ads.example^$script,top=reader.test\n||ads.example^$script,removeparam=tracking\n@@||ads.example/ok$script".into(),
        ParseOptions::default(),
    );
    let engine = Engine::new_with_filter_set_no_optimize(filters);
    let source = "https://frame.test/";
    let request = |path: &str| Request::new(
        &format!("https://ads.example/{path}?tracking=x&keep=yes"), source, "script", "GET",
    ).unwrap();
    let same = request("ad").with_top_context(source, source);
    let nested = request("ad").with_top_context(source, "https://reader.test/");
    let allowed = request("ok").with_top_context(source, "https://reader.test/");
    assert!(!engine.check_request_actions(&same).should_block());
    assert!(engine.check_network_request(&nested).rewritten_url.is_some());
    let action = engine.check_request_actions(&nested);
    assert!(action.should_block());
    assert!(action.rewritten_url.is_none());
    assert!(engine.match_request_rules(&allowed, true).exception.is_some());
    assert_eq!(engine.check_request_actions(&allowed).rewritten_url.as_deref(), Some("https://ads.example/ok?keep=yes"));
}

#[test]
fn from_compiled_rules_rejects_short_network_rules_vector() {
    use adblock::engine::DeserializationError;

    let mut bytes = Engine::default().compiled_rules().to_vec();
    let root_offset = u32::from_le_bytes(bytes[0..4].try_into().unwrap()) as usize;
    let vtable_soffset = i32::from_le_bytes(bytes[root_offset..root_offset + 4].try_into().unwrap());
    let vtable_pos = (root_offset as isize - vtable_soffset as isize) as usize;
    let field_offset = u16::from_le_bytes(bytes[vtable_pos + 4..vtable_pos + 6].try_into().unwrap()) as usize;
    let vec_ref_pos = root_offset + field_offset;
    let vec_pos = vec_ref_pos + u32::from_le_bytes(bytes[vec_ref_pos..vec_ref_pos + 4].try_into().unwrap()) as usize;
    assert_eq!(u32::from_le_bytes(bytes[vec_pos..vec_pos + 4].try_into().unwrap()), 8);

    // Patch vector length to 3 (< NetworkFilterListId::Size) while keeping the flatbuffer structurally valid.
    bytes[vec_pos..vec_pos + 4].copy_from_slice(&3u32.to_le_bytes());

    // Aligned path (VerifiedFlatbufferMemory::from_owner).
    assert_eq!(
        Engine::from_compiled_rules(bytes.clone()).err(),
        Some(DeserializationError::InvalidFlatbuffer),
    );

    // Unaligned path (falls back to VerifiedFlatbufferMemory::from_raw).
    struct Unaligned(Vec<u8>);
    impl AsRef<[u8]> for Unaligned {
        fn as_ref(&self) -> &[u8] {
            &self.0[1..]
        }
    }
    let mut padded = Vec::with_capacity(bytes.len() + 1);
    padded.push(0);
    padded.extend_from_slice(&bytes);
    assert_eq!(
        Engine::from_compiled_rules(Unaligned(padded)).err(),
        Some(DeserializationError::InvalidFlatbuffer),
    );
}

#[test]
fn uritransform_empty_pattern_preserves_dollar_and_unescapes_slashes() {
    use adblock::response_modifiers::ResponseModifiers;

    let rules = "/https:\\/\\/jump\\.test\\/end$/$document,uritransform=//done/\n\
        /path/to/ad$document,uritransform=//clean/";
    let modifiers = ResponseModifiers::new(std::iter::once((rules, true, "fixture")));

    let regex_req = Request::new("https://jump.test/end", "https://page.test/", "document", "GET").unwrap();
    let regex_ops = modifiers.transforms(&regex_req);
    assert_eq!(regex_ops.len(), 1);
    assert_eq!(regex_ops[0].pattern, r"https://jump\.test/end$");
    assert_eq!(regex_ops[0].replacement, "done");

    let path_req = Request::new("https://other.test/path/to/ad", "https://page.test/", "document", "GET").unwrap();
    let path_ops = modifiers.transforms(&path_req);
    assert_eq!(path_ops.len(), 1);
    assert_eq!(path_ops[0].pattern, "/path/to/ad");
    assert_eq!(path_ops[0].replacement, "clean");
}

#[test]
fn modifier_index_preserves_permissions_and_replacements_scoping_and_exceptions() {
    use adblock::response_modifiers::ResponseModifiers;

    let rules = "||site.test^$permissions=geolocation=()\n\
        *$document,from=reader.test,permissions=camera=()\n\
        ||vip.test^$permissions=microphone=(),important\n\
        @@*$document,from=private.test,permissions\n\
        ||api.test/feed$xhr,replace=/ad/clean/g\n\
        *$xhr,from=reader.test,replace=/track/ok/g\n\
        ||api.test/must$xhr,replace=/banner/none/g,important\n\
        @@||api.test/feed$xhr,from=private.test,replace=/ad/clean/g\n\
        @@*$xhr,from=bypass.test,replace";
    let modifiers = ResponseModifiers::new(std::iter::once((rules, true, "fixture")));

    let doc = |url: &str, from: &str| Request::new(url, from, "document", "GET").unwrap();
    assert_eq!(modifiers.permissions(&doc("https://site.test/", "https://reader.test/")), "camera=(), geolocation=()");
    assert_eq!(modifiers.permissions(&doc("https://site.test/", "https://else.test/")), "geolocation=()");
    assert_eq!(modifiers.permissions(&doc("https://site.test/", "https://private.test/")), "");
    assert_eq!(modifiers.permissions(&doc("https://vip.test/", "https://private.test/")), "microphone=()");

    let xhr = |url: &str, from: &str| Request::new(url, from, "xmlhttprequest", "GET").unwrap();
    let repls = |url: &str, from: &str| {
        modifiers.replacements(&xhr(url, from)).into_iter().map(|op| op.replacement).collect::<Vec<_>>()
    };
    assert_eq!(repls("https://api.test/feed", "https://reader.test/"), ["clean", "ok"]);
    assert_eq!(repls("https://api.test/feed", "https://else.test/"), ["clean"]);
    assert!(repls("https://api.test/feed", "https://private.test/").is_empty());
    assert!(repls("https://api.test/feed", "https://bypass.test/").is_empty());
    assert_eq!(repls("https://api.test/must", "https://bypass.test/"), ["none"]);
}

#[test]
fn hostname_only_filter_matches_cached_regex_and_plain_patterns() {
    let mut filters = FilterSet::new(false);
    filters.add_filter_list(
        "/ads[0-9]+\\.example/$document\n\
        *track*.example$document\n\
        plain.example$document".to_owned(),
        ParseOptions::default(),
    );
    let engine = Engine::new_with_filter_set(filters);

    let check = |url: &str| {
        let mut req = Request::new(url, "https://opener.test/", "document", "GET").unwrap();
        req.hostname_only_filter = true;
        engine.check_network_request(&req).should_block()
    };

    // Host matches should block (and repeated calls hit the RegexManager cache).
    assert!(check("https://ads42.example/landing"));
    assert!(check("https://ads42.example/other"));
    assert!(check("https://subtrack1.example/landing"));
    assert!(check("https://plain.example/landing"));

    // Path-only matches must not satisfy hostname_only_filter.
    assert!(!check("https://clean.test/ads42.example"));
    assert!(!check("https://clean.test/subtrack1.example"));
    assert!(!check("https://clean.test/plain.example"));
}
