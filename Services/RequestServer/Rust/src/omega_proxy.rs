/*
 * Copyright (c) 2026-present, the DerpBird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! ZeroOmega schema 2 proxy routing for RequestServer, matching `Libraries/LibHTTP/OmegaProxy.h`.

use std::cell::OnceCell;
use std::collections::{HashMap, HashSet};
use std::net::{Ipv4Addr, Ipv6Addr};
use std::ptr;

use libhttp_rust::proxy::{Proxy, ProxyConfiguration, ProxyType};
use liburl_rust::url::ExcludeFragment;
use liburl_rust::{BasicParseOptions, Url};
use serde_json::{Map, Value};

#[repr(C)]
struct RustRegex {
    _opaque: [u8; 0],
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
struct RustRegexFlags {
    global: bool,
    ignore_case: bool,
    multiline: bool,
    dot_all: bool,
    unicode: bool,
    unicode_sets: bool,
    sticky: bool,
    has_indices: bool,
}

unsafe extern "C" {
    fn rust_regex_compile(
        pattern: *const u16,
        pattern_len: usize,
        flags: RustRegexFlags,
        error_out: *mut *const u8,
        error_len_out: *mut usize,
    ) -> *mut RustRegex;
    fn rust_regex_free_error(error: *mut u8, len: usize);
    fn rust_regex_free(regex: *mut RustRegex);
    fn rust_regex_test(regex: *const RustRegex, input: *const u16, input_len: usize, start_pos: usize) -> i32;
}

struct CompiledEcmaRegex {
    handle: *mut RustRegex,
}

impl CompiledEcmaRegex {
    fn compile(pattern: &str) -> Result<Self, &'static str> {
        let utf16: Vec<u16> = pattern.encode_utf16().collect();
        let mut error_ptr: *const u8 = ptr::null();
        let mut error_len: usize = 0;
        // SAFETY: `utf16` is valid for `utf16.len()` u16s, and error out pointers point to locals.
        let handle = unsafe {
            rust_regex_compile(
                utf16.as_ptr(),
                utf16.len(),
                RustRegexFlags::default(),
                &raw mut error_ptr,
                &raw mut error_len,
            )
        };
        if !error_ptr.is_null() {
            // SAFETY: `error_ptr` was returned by `rust_regex_compile`.
            unsafe { rust_regex_free_error(error_ptr.cast_mut(), error_len) };
        }
        if handle.is_null() {
            return Err("Invalid proxy regular expression");
        }
        Ok(Self { handle })
    }

    fn test(&self, input_utf16: &[u16]) -> bool {
        // SAFETY: `self.handle` is a valid compiled regex and `input_utf16` is valid for its length.
        unsafe { rust_regex_test(self.handle, input_utf16.as_ptr(), input_utf16.len(), 0) == 1 }
    }
}

impl Drop for CompiledEcmaRegex {
    fn drop(&mut self) {
        // SAFETY: `self.handle` was created by `rust_regex_compile` and is freed once here.
        unsafe { rust_regex_free(self.handle) };
    }
}

fn omega_glob(text: &[u8], pattern: &[u8]) -> bool {
    let mut t = 0;
    let mut p = 0;
    let mut star = 0;
    let mut retry = 0;
    let mut has_star = false;
    while t < text.len() {
        if p < pattern.len() && (pattern[p] == b'?' || pattern[p] == text[t]) {
            p += 1;
            t += 1;
        } else if p < pattern.len() && pattern[p] == b'*' {
            has_star = true;
            p += 1;
            star = p;
            retry = t;
        } else if has_star {
            p = star;
            retry += 1;
            t = retry;
        } else {
            return false;
        }
    }
    while p < pattern.len() && pattern[p] == b'*' {
        p += 1;
    }
    p == pattern.len()
}

fn split_prefix_length(entry: &str, maximum_prefix_length: u32) -> Option<(&str, u32)> {
    match entry.split_once('/') {
        Some((network, length)) => {
            if length.is_empty() || !length.bytes().all(|byte| byte.is_ascii_digit()) {
                return None;
            }
            let length = length.parse().ok().filter(|&length| length <= maximum_prefix_length)?;
            Some((network, length))
        }
        None => Some((entry, maximum_prefix_length)),
    }
}

fn ipv4_address_matches(address: Ipv4Addr, entry: &str) -> bool {
    let Some((network, prefix_length)) = split_prefix_length(entry, 32) else {
        return false;
    };
    let Ok(network_address) = network.parse::<Ipv4Addr>() else {
        return false;
    };
    let mask = if prefix_length == 0 {
        0
    } else {
        u32::MAX << (32 - prefix_length)
    };
    u32::from(address) & mask == u32::from(network_address) & mask
}

fn ipv6_address_matches(address: Ipv6Addr, entry: &str) -> bool {
    let Some((network, prefix_length)) = split_prefix_length(entry, 128) else {
        return false;
    };
    let network = network
        .strip_prefix('[')
        .and_then(|network| network.strip_suffix(']'))
        .unwrap_or(network);
    let Ok(network_address) = network.parse::<Ipv6Addr>() else {
        return false;
    };
    let mask = if prefix_length == 0 {
        0
    } else {
        u128::MAX << (128 - prefix_length)
    };
    u128::from(address) & mask == u128::from(network_address) & mask
}

struct OmegaMatchContext<'a> {
    url: &'a Url,
    host: String,
    address: OnceCell<String>,
    host_utf16: OnceCell<Vec<u16>>,
    address_utf16: OnceCell<Vec<u16>>,
    ipv4: OnceCell<Option<Ipv4Addr>>,
    ipv6: OnceCell<Option<Ipv6Addr>>,
}

impl<'a> OmegaMatchContext<'a> {
    fn new(url: &'a Url) -> Self {
        let mut host = url.serialized_host().unwrap_or_default().to_ascii_lowercase();
        if host.starts_with('[') && host.ends_with(']') && host.len() >= 2 {
            host = host[1..host.len() - 1].to_owned();
        }
        Self {
            url,
            host,
            address: OnceCell::new(),
            host_utf16: OnceCell::new(),
            address_utf16: OnceCell::new(),
            ipv4: OnceCell::new(),
            ipv6: OnceCell::new(),
        }
    }

    fn url_address(&self) -> &str {
        self.address
            .get_or_init(|| self.url.serialize(ExcludeFragment::No).to_owned())
    }

    fn host_utf16_value(&self) -> &[u16] {
        self.host_utf16.get_or_init(|| self.host.encode_utf16().collect())
    }

    fn url_address_utf16(&self) -> &[u16] {
        self.address_utf16
            .get_or_init(|| self.url_address().encode_utf16().collect())
    }

    fn host_ipv4(&self) -> Option<Ipv4Addr> {
        *self.ipv4.get_or_init(|| self.host.parse::<Ipv4Addr>().ok())
    }

    fn host_ipv6(&self) -> Option<Ipv6Addr> {
        *self.ipv6.get_or_init(|| self.host.parse::<Ipv6Addr>().ok())
    }
}

enum CompiledCondition {
    True,
    False,
    Keyword(String),
    HostRegex(Option<CompiledEcmaRegex>),
    UrlRegex(Option<CompiledEcmaRegex>),
    Ip(String),
    Bypass {
        pattern: String,
        scheme: Option<String>,
        port: Option<u16>,
        is_local: bool,
        is_cidr: bool,
        invalid_port: bool,
        leading_dot: bool,
    },
    HostWildcard(Vec<String>),
    UrlWildcard(Vec<String>),
}

impl CompiledCondition {
    fn matches(&self, ctx: &OmegaMatchContext<'_>) -> bool {
        match self {
            Self::True => true,
            Self::False => false,
            Self::Keyword(pattern) => ctx.url.scheme() == "http" && ctx.url_address().contains(pattern.as_str()),
            Self::HostRegex(regex) => regex.as_ref().is_some_and(|regex| regex.test(ctx.host_utf16_value())),
            Self::UrlRegex(regex) => regex.as_ref().is_some_and(|regex| regex.test(ctx.url_address_utf16())),
            Self::Ip(pattern) => {
                if let Some(v4) = ctx.host_ipv4() {
                    return ipv4_address_matches(v4, pattern);
                }
                if let Some(v6) = ctx.host_ipv6() {
                    return ipv6_address_matches(v6, pattern);
                }
                false
            }
            Self::Bypass {
                pattern,
                scheme,
                port,
                is_local,
                is_cidr,
                invalid_port,
                leading_dot,
            } => {
                if *is_local {
                    return !ctx.host.contains('.') || ctx.host == "127.0.0.1";
                }
                if let Some(scheme) = scheme
                    && ctx.url.scheme() != scheme
                {
                    return false;
                }
                if *is_cidr {
                    if let Some(v4) = ctx.host_ipv4() {
                        return ipv4_address_matches(v4, pattern);
                    }
                    if let Some(v6) = ctx.host_ipv6() {
                        return ipv6_address_matches(v6, pattern);
                    }
                    return false;
                }
                if *invalid_port {
                    return false;
                }
                if let Some(expected_port) = port {
                    let actual = ctx
                        .url
                        .port()
                        .unwrap_or(if matches!(ctx.url.scheme(), "https" | "wss") { 443 } else { 80 });
                    if *expected_port != actual {
                        return false;
                    }
                }
                if *leading_dot {
                    return ctx.host.ends_with(pattern.as_str());
                }
                omega_glob(ctx.host.as_bytes(), pattern.as_bytes())
            }
            Self::UrlWildcard(alternatives) => {
                let address = ctx.url_address().as_bytes();
                alternatives.iter().any(|alt| omega_glob(address, alt.as_bytes()))
            }
            Self::HostWildcard(alternatives) => {
                let host = ctx.host.as_bytes();
                for alt in alternatives {
                    if let Some(rest) = alt.strip_prefix("**.") {
                        let pattern = format!("*.{rest}");
                        if omega_glob(host, pattern.as_bytes()) {
                            return true;
                        }
                    } else if let Some(suffix) = alt.strip_prefix("*.").or_else(|| alt.strip_prefix('.')) {
                        let suffix = suffix.as_bytes();
                        if omega_glob(host, suffix) {
                            return true;
                        }
                        for (index, &byte) in host.iter().enumerate() {
                            if byte == b'.' && omega_glob(&host[index + 1..], suffix) {
                                return true;
                            }
                        }
                    } else if omega_glob(host, alt.as_bytes()) {
                        return true;
                    }
                }
                false
            }
        }
    }
}

fn compile_condition(condition: &Map<String, Value>) -> CompiledCondition {
    let condition_type = condition
        .get("conditionType")
        .and_then(Value::as_str)
        .unwrap_or_default();
    match condition_type {
        "TrueCondition" => CompiledCondition::True,
        "FalseCondition" => CompiledCondition::False,
        "IpCondition" => {
            let ip = condition.get("ip").and_then(Value::as_str).unwrap_or_default();
            let prefix = condition.get("prefixLength").and_then(Value::as_u64).unwrap_or(0) as u32;
            CompiledCondition::Ip(format!("{ip}/{prefix}"))
        }
        "KeywordCondition" => {
            let pattern = condition.get("pattern").and_then(Value::as_str).unwrap_or_default();
            CompiledCondition::Keyword(pattern.to_owned())
        }
        "HostRegexCondition" => {
            let pattern = condition.get("pattern").and_then(Value::as_str).unwrap_or_default();
            CompiledCondition::HostRegex(CompiledEcmaRegex::compile(pattern).ok())
        }
        "UrlRegexCondition" => {
            let pattern = condition.get("pattern").and_then(Value::as_str).unwrap_or_default();
            CompiledCondition::UrlRegex(CompiledEcmaRegex::compile(pattern).ok())
        }
        "BypassCondition" => {
            let mut pattern = condition.get("pattern").and_then(Value::as_str).unwrap_or_default();
            if pattern == "<local>" {
                return CompiledCondition::Bypass {
                    pattern: String::new(),
                    scheme: None,
                    port: None,
                    is_local: true,
                    is_cidr: false,
                    invalid_port: false,
                    leading_dot: false,
                };
            }
            let mut scheme = None;
            if let Some((s, rest)) = pattern.split_once("://") {
                scheme = Some(s.to_owned());
                pattern = rest;
            }
            if pattern.contains('/') {
                return CompiledCondition::Bypass {
                    pattern: pattern.to_owned(),
                    scheme,
                    port: None,
                    is_local: false,
                    is_cidr: true,
                    invalid_port: false,
                    leading_dot: false,
                };
            }
            let mut port = None;
            let mut invalid_port = false;
            if pattern.parse::<Ipv6Addr>().is_err() {
                let colon = pattern.rfind(':');
                let bracket = pattern.find(']');
                if let Some(colon) = colon
                    && bracket.is_none_or(|bracket| colon > bracket)
                {
                    if let Ok(parsed_port) = pattern[colon + 1..].parse::<u16>() {
                        port = Some(parsed_port);
                        pattern = &pattern[..colon];
                    } else {
                        invalid_port = true;
                    }
                }
            }
            if !invalid_port
                && let Some(inner) = pattern.strip_prefix('[').and_then(|s| s.strip_suffix(']'))
            {
                pattern = inner;
            }
            let leading_dot = pattern.starts_with('.');
            CompiledCondition::Bypass {
                pattern: pattern.to_owned(),
                scheme,
                port,
                is_local: false,
                is_cidr: false,
                invalid_port,
                leading_dot,
            }
        }
        "UrlWildcardCondition" => {
            let pattern = condition.get("pattern").and_then(Value::as_str).unwrap_or_default();
            CompiledCondition::UrlWildcard(pattern.split('|').map(str::to_owned).collect())
        }
        _ => {
            let pattern = condition.get("pattern").and_then(Value::as_str).unwrap_or_default();
            CompiledCondition::HostWildcard(pattern.split('|').map(str::to_owned).collect())
        }
    }
}

fn validate_condition(value: &Value) -> Result<(), &'static str> {
    let Some(condition) = value.as_object() else {
        return Err("Invalid proxy condition");
    };
    let condition_type = condition
        .get("conditionType")
        .and_then(Value::as_str)
        .unwrap_or_default();
    if matches!(condition_type, "TrueCondition" | "FalseCondition") {
        return Ok(());
    }
    if condition_type == "IpCondition" {
        let Some(ip) = condition.get("ip").and_then(Value::as_str) else {
            return Err("Invalid IP condition");
        };
        let Some(prefix) = condition.get("prefixLength").and_then(Value::as_u64) else {
            return Err("Invalid IP condition");
        };
        if ip.parse::<Ipv4Addr>().is_ok() && prefix <= 32 {
            return Ok(());
        }
        if ip.parse::<Ipv6Addr>().is_ok() && prefix <= 128 {
            return Ok(());
        }
        return Err("Invalid IP condition");
    }
    if !matches!(
        condition_type,
        "HostWildcardCondition"
            | "UrlWildcardCondition"
            | "HostRegexCondition"
            | "UrlRegexCondition"
            | "KeywordCondition"
            | "BypassCondition"
    ) {
        return Err("Unsupported ZeroOmega condition type");
    }
    let Some(pattern) = condition.get("pattern").and_then(Value::as_str) else {
        return Err("Invalid proxy condition pattern");
    };
    if pattern.is_empty() || pattern.len() > 4096 {
        return Err("Invalid proxy condition pattern");
    }
    if matches!(condition_type, "HostRegexCondition" | "UrlRegexCondition") {
        CompiledEcmaRegex::compile(pattern)?;
    }
    Ok(())
}

struct LinearRule {
    rule_index: usize,
    condition: CompiledCondition,
}

enum CompiledProfileKind {
    Direct,
    System,
    Switch {
        default_profile: usize,
        rule_targets: Vec<usize>,
        exact_host_rules: HashMap<String, usize>,
        suffix_host_rules: HashMap<String, usize>,
        linear_rules: Vec<LinearRule>,
    },
    Fixed {
        bypass_list: Vec<CompiledCondition>,
        proxy_for_http: Option<Proxy>,
        proxy_for_https: Option<Proxy>,
        fallback_proxy: Option<Proxy>,
        has_proxy_for_http: bool,
        has_proxy_for_https: bool,
    },
}

const DIRECT_PROFILE: usize = usize::MAX;
const SYSTEM_PROFILE: usize = usize::MAX - 1;

struct CompiledOmega {
    active_profile_index: usize,
    active_profile_name: String,
    profiles: Vec<CompiledProfileKind>,
    domain_rules: HashMap<String, usize>,
}

fn percent_encode_userinfo_component(text: &str, output: &mut Vec<u8>) {
    for &byte in text.as_bytes() {
        if byte.is_ascii_alphanumeric() || matches!(byte, b'-' | b'_' | b'.' | b'~') {
            output.push(byte);
        } else {
            output.extend_from_slice(format!("%{byte:02X}").as_bytes());
        }
    }
}

impl CompiledOmega {
    fn compile(options: &Map<String, Value>, active: &str) -> Result<Self, &'static str> {
        if options.get("schemaVersion").and_then(Value::as_u64) != Some(2) {
            return Err("Expected a ZeroOmega schema 2 backup");
        }

        let mut endpoints: HashMap<String, Proxy> = HashMap::new();
        let mut names: HashSet<String> = HashSet::new();
        let mut ordered_names: Vec<String> = Vec::new();

        for (key, value) in options {
            if !key.starts_with('+') {
                continue;
            }
            let Some(profile) = value.as_object() else {
                return Err("Invalid proxy profile");
            };
            let Some(name) = profile.get("name").and_then(Value::as_str) else {
                return Err("Invalid or reserved proxy profile name");
            };
            let Some(profile_type) = profile.get("profileType").and_then(Value::as_str) else {
                return Err("Unsupported ZeroOmega profile: PAC scripts and subscription lists are not supported");
            };
            if name.is_empty()
                || name.len() > 256
                || *key != format!("+{name}")
                || matches!(name, "direct" | "system")
            {
                return Err("Invalid or reserved proxy profile name");
            }
            if !matches!(
                profile_type,
                "FixedProfile" | "SwitchProfile" | "VirtualProfile" | "DirectProfile" | "SystemProfile"
            ) {
                return Err("Unsupported ZeroOmega profile: PAC scripts and subscription lists are not supported");
            }
            if names.insert(name.to_owned()) {
                ordered_names.push(name.to_owned());
            }
            if names.len() > 128 {
                return Err("Too many proxy profiles");
            }
            if matches!(profile_type, "SwitchProfile" | "VirtualProfile") {
                let rules = profile.get("rules").and_then(Value::as_array);
                if profile_type == "SwitchProfile" && rules.is_none() {
                    return Err("Missing proxy rules");
                }
                if let Some(rules) = rules {
                    if rules.len() > 20000 {
                        return Err("Too many proxy rules");
                    }
                    for rule in rules {
                        let Some(condition) = rule.as_object().and_then(|rule| rule.get("condition")) else {
                            return Err("Invalid proxy rule");
                        };
                        validate_condition(condition)?;
                    }
                }
            }
            if profile_type != "FixedProfile" {
                continue;
            }
            if let Some(bypass_value) = profile.get("bypassList") {
                let Some(bypass) = bypass_value.as_array() else {
                    return Err("Invalid proxy bypass list");
                };
                if bypass.len() > 20000 {
                    return Err("Invalid proxy bypass list");
                }
                for condition in bypass {
                    validate_condition(condition)?;
                }
            }
            for field in ["fallbackProxy", "proxyForHttp", "proxyForHttps", "proxyForFtp"] {
                let Some(endpoint_value) = profile.get(field) else {
                    continue;
                };
                let Some(endpoint) = endpoint_value.as_object() else {
                    return Err("Invalid proxy endpoint");
                };
                let Some(scheme) = endpoint.get("scheme").and_then(Value::as_str) else {
                    return Err("Invalid proxy server, scheme or port");
                };
                if scheme == "direct" {
                    continue;
                }
                let kind = match scheme {
                    "http" => ProxyType::Http,
                    "https" => ProxyType::Https,
                    "socks4" => ProxyType::Socks4,
                    "socks5" => ProxyType::Socks5Hostname,
                    _ => return Err("Invalid proxy server, scheme or port"),
                };
                let Some(host) = endpoint.get("host").and_then(Value::as_str) else {
                    return Err("Invalid proxy server, scheme or port");
                };
                let Some(port) = endpoint.get("port").and_then(Value::as_u64) else {
                    return Err("Invalid proxy server, scheme or port");
                };
                if host.is_empty() || port == 0 || port > 65535 {
                    return Err("Invalid proxy server, scheme or port");
                }
                if host
                    .bytes()
                    .any(|byte| byte.is_ascii_whitespace() || matches!(byte, b'/' | b'@' | b'?' | b'#' | b'\\'))
                {
                    return Err("Invalid proxy hostname");
                }
                let bare_host = host
                    .strip_prefix('[')
                    .and_then(|s| s.strip_suffix(']'))
                    .unwrap_or(host);
                let normalized_host = if bare_host.contains(':') {
                    format!("[{bare_host}]")
                } else {
                    bare_host.to_owned()
                };
                // Validate host via URL parser just like C++ Proxy::parse.
                let check_url = format!("http://{normalized_host}:{port}/");
                if liburl_rust::basic_parse(&check_url, BasicParseOptions::new()).is_none() {
                    return Err("Invalid proxy server");
                }

                let mut userinfo = Vec::new();
                if let Some(auth) = profile.get("auth").and_then(Value::as_object) {
                    let credentials = auth
                        .get(field)
                        .and_then(Value::as_object)
                        .or_else(|| auth.get("all").and_then(Value::as_object));
                    if let Some(credentials) = credentials {
                        let Some(user) = credentials.get("username").and_then(Value::as_str) else {
                            return Err("Invalid proxy credentials");
                        };
                        let Some(password) = credentials.get("password").and_then(Value::as_str) else {
                            return Err("Invalid proxy credentials");
                        };
                        percent_encode_userinfo_component(user, &mut userinfo);
                        userinfo.push(b':');
                        percent_encode_userinfo_component(password, &mut userinfo);
                    }
                }

                endpoints.insert(
                    format!("{name}:{field}"),
                    Proxy {
                        kind,
                        host: bare_host.as_bytes().to_vec(),
                        port: port as u16,
                        userinfo,
                    },
                );
            }
        }

        let exists = |name: &str| matches!(name, "direct" | "system") || names.contains(name);
        if !exists(active) {
            return Err("Unknown active proxy profile");
        }

        let mut visiting = HashSet::new();
        let mut visited = HashSet::new();
        fn visit(
            name: &str,
            depth: usize,
            options: &Map<String, Value>,
            names: &HashSet<String>,
            visiting: &mut HashSet<String>,
            visited: &mut HashSet<String>,
        ) -> Result<(), &'static str> {
            if !matches!(name, "direct" | "system") && !names.contains(name) {
                return Err("Proxy rule references an unknown profile");
            }
            if visiting.contains(name) || depth > 128 {
                return Err("Proxy profiles contain a cycle");
            }
            if matches!(name, "direct" | "system") || visited.contains(name) {
                return Ok(());
            }
            visiting.insert(name.to_owned());
            let profile = options
                .get(&format!("+{name}"))
                .and_then(Value::as_object)
                .ok_or("Invalid proxy profile")?;
            let profile_type = profile
                .get("profileType")
                .and_then(Value::as_str)
                .unwrap_or_default();
            if matches!(profile_type, "SwitchProfile" | "VirtualProfile") {
                let fallback = profile
                    .get("defaultProfileName")
                    .and_then(Value::as_str)
                    .ok_or("Missing default proxy profile")?;
                visit(fallback, depth + 1, options, names, visiting, visited)?;
                if let Some(rules) = profile.get("rules").and_then(Value::as_array) {
                    for rule in rules {
                        let target = rule
                            .as_object()
                            .and_then(|r| r.get("profileName"))
                            .and_then(Value::as_str)
                            .ok_or("Missing rule target")?;
                        visit(target, depth + 1, options, names, visiting, visited)?;
                    }
                }
            }
            visiting.remove(name);
            visited.insert(name.to_owned());
            Ok(())
        }
        for name in &ordered_names {
            visit(name, 0, options, &names, &mut visiting, &mut visited)?;
        }

        if let Some(domain_rules_value) = options.get("-derpbirdDomainRules") {
            let Some(rules) = domain_rules_value.as_object() else {
                return Err("Invalid domain proxy rules");
            };
            if rules.len() > 20000 {
                return Err("Invalid domain proxy rules");
            }
            for (host, target) in rules {
                let parsed = liburl_rust::basic_parse(&format!("https://{host}/"), BasicParseOptions::new());
                let Some(target_name) = target.as_str() else {
                    return Err("Invalid domain proxy rule");
                };
                if host.contains('*')
                    || host.contains('|')
                    || host.len() > 253
                    || parsed.as_ref().and_then(Url::serialized_host) != Some(host.as_str())
                    || !exists(target_name)
                {
                    return Err("Invalid domain proxy rule");
                }
            }
        }

        let mut profile_indices = HashMap::with_capacity(ordered_names.len());
        for (index, name) in ordered_names.iter().enumerate() {
            profile_indices.insert(name.clone(), index);
        }
        let resolve_index = |name: &str| -> usize {
            match name {
                "direct" => DIRECT_PROFILE,
                "system" => SYSTEM_PROFILE,
                other => profile_indices.get(other).copied().unwrap_or(DIRECT_PROFILE),
            }
        };

        let mut profiles = Vec::with_capacity(ordered_names.len());
        for name in &ordered_names {
            let profile = options[&format!("+{name}")].as_object().unwrap();
            let profile_type = profile["profileType"].as_str().unwrap();
            let entry = match profile_type {
                "DirectProfile" => CompiledProfileKind::Direct,
                "SystemProfile" => CompiledProfileKind::System,
                "SwitchProfile" | "VirtualProfile" => {
                    let default_profile = resolve_index(profile["defaultProfileName"].as_str().unwrap());
                    let mut rule_targets = Vec::new();
                    let mut exact_host_rules = HashMap::new();
                    let mut suffix_host_rules = HashMap::new();
                    let mut linear_rules = Vec::new();

                    if let Some(rules) = profile.get("rules").and_then(Value::as_array) {
                        rule_targets.reserve(rules.len());
                        for (rule_index, rule) in rules.iter().enumerate() {
                            let rule = rule.as_object().unwrap();
                            rule_targets.push(resolve_index(rule["profileName"].as_str().unwrap()));
                            let condition = rule["condition"].as_object().unwrap();
                            let cond_type = condition
                                .get("conditionType")
                                .and_then(Value::as_str)
                                .unwrap_or_default();
                            if cond_type == "HostWildcardCondition" {
                                let pattern = condition.get("pattern").and_then(Value::as_str).unwrap_or_default();
                                let mut fallback_alternatives = Vec::new();
                                for alt in pattern.split('|') {
                                    if alt.starts_with("**.") {
                                        fallback_alternatives.push(alt.to_owned());
                                    } else if let Some(suffix) = alt.strip_prefix("*.").or_else(|| alt.strip_prefix('.')) {
                                        if !suffix.is_empty() && !suffix.contains('*') && !suffix.contains('?') {
                                            suffix_host_rules.entry(suffix.to_owned()).or_insert(rule_index);
                                        } else {
                                            fallback_alternatives.push(alt.to_owned());
                                        }
                                    } else if !alt.is_empty() && !alt.contains('*') && !alt.contains('?') {
                                        exact_host_rules.entry(alt.to_owned()).or_insert(rule_index);
                                    } else {
                                        fallback_alternatives.push(alt.to_owned());
                                    }
                                }
                                if !fallback_alternatives.is_empty() {
                                    linear_rules.push(LinearRule {
                                        rule_index,
                                        condition: CompiledCondition::HostWildcard(fallback_alternatives),
                                    });
                                }
                            } else {
                                linear_rules.push(LinearRule {
                                    rule_index,
                                    condition: compile_condition(condition),
                                });
                            }
                        }
                    }
                    CompiledProfileKind::Switch {
                        default_profile,
                        rule_targets,
                        exact_host_rules,
                        suffix_host_rules,
                        linear_rules,
                    }
                }
                _ => {
                    let bypass_list = profile
                        .get("bypassList")
                        .and_then(Value::as_array)
                        .map(|bypass| {
                            bypass
                                .iter()
                                .map(|condition| compile_condition(condition.as_object().unwrap()))
                                .collect()
                        })
                        .unwrap_or_default();
                    CompiledProfileKind::Fixed {
                        bypass_list,
                        has_proxy_for_http: profile.contains_key("proxyForHttp"),
                        has_proxy_for_https: profile.contains_key("proxyForHttps"),
                        proxy_for_http: endpoints.get(&format!("{name}:proxyForHttp")).cloned(),
                        proxy_for_https: endpoints.get(&format!("{name}:proxyForHttps")).cloned(),
                        fallback_proxy: endpoints.get(&format!("{name}:fallbackProxy")).cloned(),
                    }
                }
            };
            profiles.push(entry);
        }

        let mut domain_rules = HashMap::new();
        if let Some(rules) = options.get("-derpbirdDomainRules").and_then(Value::as_object) {
            for (host, target) in rules {
                if let Some(target_name) = target.as_str() {
                    domain_rules.insert(host.clone(), resolve_index(target_name));
                }
            }
        }

        Ok(Self {
            active_profile_index: resolve_index(active),
            active_profile_name: active.to_owned(),
            profiles,
            domain_rules,
        })
    }

    fn resolve<'a>(&'a self, base: &'a ProxyConfiguration, url: &Url, mut current: usize) -> Option<&'a Proxy> {
        if !matches!(url.scheme(), "http" | "https" | "ws" | "wss") {
            return None;
        }
        let mut match_context = None;

        for _ in 0..=128 {
            if current == DIRECT_PROFILE {
                return None;
            }
            if current == SYSTEM_PROFILE {
                return base.proxy_for(url.scheme(), url.serialized_host());
            }
            let profile = self.profiles.get(current)?;
            match profile {
                CompiledProfileKind::Direct => return None,
                CompiledProfileKind::System => {
                    current = SYSTEM_PROFILE;
                }
                CompiledProfileKind::Switch {
                    default_profile,
                    rule_targets,
                    exact_host_rules,
                    suffix_host_rules,
                    linear_rules,
                } => {
                    let mut best_rule = rule_targets.len();
                    if !exact_host_rules.is_empty() || !suffix_host_rules.is_empty() || !linear_rules.is_empty() {
                        let ctx = match_context.get_or_insert_with(|| OmegaMatchContext::new(url));
                        if let Some(&found) = exact_host_rules.get(&ctx.host) {
                            best_rule = best_rule.min(found);
                        }
                        if !suffix_host_rules.is_empty() {
                            if let Some(&found) = suffix_host_rules.get(&ctx.host) {
                                best_rule = best_rule.min(found);
                            }
                            for (index, byte) in ctx.host.bytes().enumerate() {
                                if byte == b'.'
                                    && let Some(&found) = suffix_host_rules.get(&ctx.host[index + 1..])
                                {
                                    best_rule = best_rule.min(found);
                                }
                            }
                        }
                        for rule in linear_rules {
                            if rule.rule_index >= best_rule {
                                break;
                            }
                            if rule.condition.matches(ctx) {
                                best_rule = rule.rule_index;
                                break;
                            }
                        }
                    }
                    current = rule_targets.get(best_rule).copied().unwrap_or(*default_profile);
                }
                CompiledProfileKind::Fixed {
                    bypass_list,
                    proxy_for_http,
                    proxy_for_https,
                    fallback_proxy,
                    has_proxy_for_http,
                    has_proxy_for_https,
                } => {
                    if !bypass_list.is_empty() {
                        let ctx = match_context.get_or_insert_with(|| OmegaMatchContext::new(url));
                        if bypass_list.iter().any(|condition| condition.matches(ctx)) {
                            return None;
                        }
                    }
                    let is_https = matches!(url.scheme(), "https" | "wss");
                    let selected = if is_https {
                        if *has_proxy_for_https {
                            proxy_for_https
                        } else {
                            fallback_proxy
                        }
                    } else if *has_proxy_for_http {
                        proxy_for_http
                    } else {
                        fallback_proxy
                    };
                    return selected.as_ref();
                }
            }
        }
        None
    }
}

#[derive(Default)]
pub struct RoutingProxyConfiguration {
    base: ProxyConfiguration,
    omega: Option<CompiledOmega>,
}

impl RoutingProxyConfiguration {
    pub fn from_wire(
        base: ProxyConfiguration,
        omega_options_json: &[u8],
        active_profile: &str,
    ) -> Result<Self, &'static str> {
        let mut omega = None;
        if !omega_options_json.is_empty() {
            let value: Value = serde_json::from_slice(omega_options_json).map_err(|_| "Invalid proxy options")?;
            let Some(object) = value.as_object() else {
                return Err("Invalid proxy options");
            };
            if !object.is_empty() {
                omega = Some(CompiledOmega::compile(object, active_profile)?);
            }
        }
        Ok(Self { base, omega })
    }

    pub fn is_empty(&self) -> bool {
        self.omega.is_none() && self.base.is_empty()
    }

    pub fn proxy_for(&self, url: &Url) -> Option<&Proxy> {
        if let Some(omega) = &self.omega {
            if matches!(url.scheme(), "http" | "https" | "ws" | "wss")
                && !omega.domain_rules.is_empty()
                && let Some(host) = url.serialized_host()
                && let Some(&target) = omega.domain_rules.get(host)
            {
                return omega.resolve(&self.base, url, target);
            }
            if omega.active_profile_name != "system" {
                return omega.resolve(&self.base, url, omega.active_profile_index);
            }
        }
        self.base.proxy_for(url.scheme(), url.serialized_host())
    }
}
