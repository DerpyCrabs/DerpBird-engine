/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

use core::ffi::c_void;
use core::ptr::NonNull;

use ak::Utf16String;

use crate::dom::element::CppElement;
use crate::fetch::infrastructure::http::requests::{CppRequest, ParserMetadata};
use crate::fetch::request::{ReferrerPolicy, RequestCredentials, RequestPriority};

unsafe extern "C" {
    fn web_html_derpbird_insertion_authority_ref(authority: NonNull<c_void>);
    fn web_html_derpbird_insertion_authority_unref(authority: NonNull<c_void>);
    fn web_html_derpbird_insertion_authority_is_active(authority: NonNull<c_void>) -> bool;
    fn web_html_derpbird_insertion_authority_identity(authority: NonNull<c_void>) -> u64;
    fn web_html_element_derpbird_insertion_authority(element: *mut c_void) -> *mut c_void;
    fn web_html_request_set_derpbird_insertion_authority(request: *mut c_void, authority: NonNull<c_void>);
}

/// Owned reference to a C++ `Web::DerpBirdInsertionAuthority`, or null for none.
#[repr(transparent)]
pub struct DerpBirdInsertionAuthorityRef(Option<NonNull<c_void>>);

impl DerpBirdInsertionAuthorityRef {
    pub(crate) fn none() -> Self {
        Self(None)
    }

    pub(crate) fn of_element(element: &CppElement) -> Self {
        // SAFETY: The element is live and C++ hands over a reference (or null).
        Self(NonNull::new(unsafe {
            web_html_element_derpbird_insertion_authority(element.as_ptr())
        }))
    }

    pub(crate) fn is_active(&self) -> bool {
        self.0
            .is_none_or(|ptr| unsafe { web_html_derpbird_insertion_authority_is_active(ptr) })
    }

    pub(crate) fn identity(&self) -> u64 {
        self.0
            .map_or(0, |ptr| unsafe { web_html_derpbird_insertion_authority_identity(ptr) })
    }

    pub(crate) fn as_ptr(&self) -> *mut c_void {
        self.0.map_or(core::ptr::null_mut(), NonNull::as_ptr)
    }

    pub(crate) fn apply_to_request(&self, request: &CppRequest) {
        if let Some(ptr) = self.0 {
            // SAFETY: Both the request and the authority are live.
            unsafe { web_html_request_set_derpbird_insertion_authority(request.as_ptr(), ptr) };
        }
    }
}

impl Default for DerpBirdInsertionAuthorityRef {
    fn default() -> Self {
        Self::none()
    }
}

impl Clone for DerpBirdInsertionAuthorityRef {
    fn clone(&self) -> Self {
        if let Some(ptr) = self.0 {
            // SAFETY: This holds a live reference to the authority.
            unsafe { web_html_derpbird_insertion_authority_ref(ptr) };
        }
        Self(self.0)
    }
}

impl Drop for DerpBirdInsertionAuthorityRef {
    fn drop(&mut self) {
        if let Some(ptr) = self.0 {
            // SAFETY: This holds a live reference to the authority.
            unsafe { web_html_derpbird_insertion_authority_unref(ptr) };
        }
    }
}

/// https://html.spec.whatwg.org/multipage/webappapis.html#script-fetch-options
///
/// NB: Laid out as RawScriptFetchOptions in HTML/Scripting/ScriptFetchOptions.h.
#[derive(Clone)]
#[repr(C)]
pub struct ScriptFetchOptions {
    pub(crate) derpbird_insertion_authority: DerpBirdInsertionAuthorityRef,

    /// https://html.spec.whatwg.org/multipage/webappapis.html#concept-script-fetch-options-nonce
    pub(crate) cryptographic_nonce: Utf16String,

    /// https://html.spec.whatwg.org/multipage/webappapis.html#concept-script-fetch-options-integrity
    pub(crate) integrity_metadata: Utf16String,

    /// https://html.spec.whatwg.org/multipage/webappapis.html#concept-script-fetch-options-parser
    pub(crate) parser_metadata: ParserMetadata,

    /// https://html.spec.whatwg.org/multipage/webappapis.html#concept-script-fetch-options-credentials
    pub(crate) credentials_mode: RequestCredentials,

    /// https://html.spec.whatwg.org/multipage/webappapis.html#concept-script-fetch-options-referrer-policy
    pub(crate) referrer_policy: ReferrerPolicy,

    /// https://html.spec.whatwg.org/multipage/webappapis.html#concept-script-fetch-options-render-blocking
    pub(crate) render_blocking: bool,

    /// https://html.spec.whatwg.org/multipage/webappapis.html#concept-script-fetch-options-fetch-priority
    pub(crate) fetch_priority: RequestPriority,
}

/// https://html.spec.whatwg.org/multipage/webappapis.html#default-script-fetch-options
impl Default for ScriptFetchOptions {
    fn default() -> Self {
        // The default script fetch options are a script fetch options whose cryptographic nonce is the empty string,
        // integrity metadata is the empty string, parser metadata is "not-parser-inserted", credentials mode is
        // "same-origin", referrer policy is the empty string, and fetch priority is "auto".
        Self {
            derpbird_insertion_authority: DerpBirdInsertionAuthorityRef::none(),
            cryptographic_nonce: Utf16String::default(),
            integrity_metadata: Utf16String::default(),
            parser_metadata: ParserMetadata::NotParserInserted,
            credentials_mode: RequestCredentials::SameOrigin,
            referrer_policy: ReferrerPolicy::Empty,
            render_blocking: false,
            fetch_priority: RequestPriority::Auto,
        }
    }
}
