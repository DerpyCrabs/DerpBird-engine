/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

use std::ffi::CString;
use std::sync::Arc;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::time::Duration;

use libhttp_rust::cache::CacheMode;

use super::certificate_exceptions::{CA_CERTIFICATE, DEVICE_NAME_CERTIFICATE, DEVICE_NAME_KEY};
use super::harness::{TemporaryDirectory, TestService, default_options, header, run_test, start_request};
use super::scripted_http_server::{AfterLastPiece, ScriptedHttpServer, ServerResponse};
use super::tls_server::{ApplicationProtocol, TlsServer, TlsStream};
use crate::ipc_types::{
    HTTP_CacheMode, HTTP_Cookie_IncludeCredentials, RequestServer_SiteBinding, Requests_NetworkError, request_server,
};
use crate::server::Options;

const CLIENT_PREFACE: &[u8] = b"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
const FRAME_HEADER_SIZE: usize = 9;
const FRAME_TYPE_DATA: u8 = 0x0;
const FRAME_TYPE_HEADERS: u8 = 0x1;
const FRAME_TYPE_SETTINGS: u8 = 0x4;
const FLAG_END_STREAM: u8 = 0x1;
const FLAG_ACK: u8 = 0x1;
const FLAG_END_HEADERS: u8 = 0x4;

fn append_frame(buffer: &mut Vec<u8>, frame_type: u8, flags: u8, stream_id: u32, payload: &[u8]) {
    buffer.extend_from_slice(&(payload.len() as u32).to_be_bytes()[1..]);
    buffer.extend_from_slice(&[frame_type, flags]);
    buffer.extend_from_slice(&stream_id.to_be_bytes());
    buffer.extend_from_slice(payload);
}

fn append_literal_field(block: &mut Vec<u8>, name: &str, value: &str) {
    block.push(0x00);
    block.push(name.len() as u8);
    block.extend_from_slice(name.as_bytes());
    block.push(value.len() as u8);
    block.extend_from_slice(value.as_bytes());
}

fn send_h2_response(stream: &mut TlsStream, stream_id: u32, body: &[u8]) -> bool {
    let mut response = Vec::new();
    let mut block = vec![0x88]; // ":status: 200"
    let len_str = body.len().to_string();
    append_literal_field(&mut block, "content-length", &len_str);
    append_literal_field(&mut block, "content-type", "application/octet-stream");
    append_frame(&mut response, FRAME_TYPE_HEADERS, FLAG_END_HEADERS, stream_id, &block);
    append_frame(&mut response, FRAME_TYPE_DATA, FLAG_END_STREAM, stream_id, body);
    stream.write_all(&response)
}

/// Reads HTTP/2 client frames, answering the first `answer_count` HEADERS frames and blackholing the rest until EOF.
fn serve_h2_then_blackhole(stream: &mut TlsStream, answer_count: usize, body: &[u8]) {
    let mut received = Vec::new();
    let mut offset = 0;
    let mut sent_settings = false;
    let mut answered = 0;
    let mut chunk = [0u8; 4096];

    loop {
        let Some(count) = stream.read(&mut chunk) else {
            return;
        };
        received.extend_from_slice(&chunk[..count]);
        if offset == 0 {
            if received.len() < CLIENT_PREFACE.len() {
                continue;
            }
            offset = CLIENT_PREFACE.len();
            if !sent_settings {
                let mut settings = Vec::new();
                append_frame(&mut settings, FRAME_TYPE_SETTINGS, 0, 0, &[]);
                append_frame(&mut settings, FRAME_TYPE_SETTINGS, FLAG_ACK, 0, &[]);
                if !stream.write_all(&settings) {
                    return;
                }
                sent_settings = true;
            }
        }
        while received.len() >= offset + FRAME_HEADER_SIZE {
            let length = usize::from(received[offset]) << 16
                | usize::from(received[offset + 1]) << 8
                | usize::from(received[offset + 2]);
            if received.len() < offset + FRAME_HEADER_SIZE + length {
                break;
            }
            let frame_type = received[offset + 3];
            let stream_id = u32::from_be_bytes([
                received[offset + 5] & 0x7f,
                received[offset + 6],
                received[offset + 7],
                received[offset + 8],
            ]);
            offset += FRAME_HEADER_SIZE + length;

            if frame_type == FRAME_TYPE_HEADERS && stream_id > 0 && answered < answer_count {
                if !send_h2_response(stream, stream_id, body) {
                    return;
                }
                answered += 1;
            }
        }
    }
}

fn run_tls_test_with_timeouts<Test: Future<Output = ()>>(
    pre_header_timeout: Duration,
    body_timeout: Duration,
    test: impl FnOnce(TestService) -> Test,
) {
    let directory = TemporaryDirectory::new("stalled-connection-recovery");
    let certificate_file = directory.path().join("ca.pem");
    std::fs::write(&certificate_file, CA_CERTIFICATE.as_bytes()).expect("writes CA cert");
    let certificate_path = CString::new(certificate_file.to_str().expect("UTF-8 test path")).expect("no NUL");
    run_test(
        Options {
            certificate_path: Some(certificate_path),
            is_test_mode: true,
            curl_wakes_all_pending_transfers: true,
            fetch_pre_header_stall_timeout: pre_header_timeout,
            fetch_body_stall_timeout: body_timeout,
            ..default_options()
        },
        test,
    );
}

#[test]
fn stalled_http2_pooled_connection_recovers_on_fresh_connection() {
    run_tls_test_with_timeouts(Duration::from_millis(250), Duration::from_secs(5), async |mut service| {
        let connections = Arc::new(AtomicUsize::new(0));
        let connections_for_server = connections.clone();
        let server = TlsServer::start(
            DEVICE_NAME_CERTIFICATE,
            DEVICE_NAME_KEY,
            ApplicationProtocol::Http2,
            move |stream| {
                let conn_index = connections_for_server.fetch_add(1, Ordering::SeqCst);
                if conn_index == 0 {
                    // Answer the warmup request, then blackhole the pooled subresource request.
                    serve_h2_then_blackhole(stream, 1, b"warmup-image");
                } else {
                    serve_h2_then_blackhole(stream, 10, b"recovered-image");
                }
            },
        );

        let mut client = service.connect_client(RequestServer_SiteBinding::Unrestricted).await;
        let base_url = format!("https://device.test:{}", server.port());

        // 1. Warm up and pool an HTTP/2 connection.
        client.post(request_server::messages::StartRequest {
            cache_mode: HTTP_CacheMode(CacheMode::NoStore),
            include_credentials: HTTP_Cookie_IncludeCredentials::No,
            request_headers: vec![header("Sec-Fetch-Dest", "image")],
            ..start_request(1, &format!("{base_url}/warmup.jpg"))
        });
        let warmup = client.wait_for_request_to_finish(1).await;
        assert_eq!(warmup.network_error, None);
        assert_eq!(client.read_whole_body(1).await, b"warmup-image");
        assert_eq!(connections.load(Ordering::SeqCst), 1);

        // 2. Send an image request that lands on the pooled H2 connection and stalls silently.
        client.post(request_server::messages::StartRequest {
            cache_mode: HTTP_CacheMode(CacheMode::NoStore),
            include_credentials: HTTP_Cookie_IncludeCredentials::No,
            request_headers: vec![header("Sec-Fetch-Dest", "image")],
            ..start_request(2, &format!("{base_url}/photo.jpg"))
        });
        let recovered = client.wait_for_request_to_finish(2).await;
        assert_eq!(recovered.network_error, None);
        assert_eq!(client.read_whole_body(2).await, b"recovered-image");
        assert_eq!(connections.load(Ordering::SeqCst), 2);
    });
}

#[test]
fn stalled_http2_multi_stream_api_requests_recover_together() {
    run_tls_test_with_timeouts(Duration::from_millis(250), Duration::from_secs(5), async |mut service| {
        let connections = Arc::new(AtomicUsize::new(0));
        let connections_for_server = connections.clone();
        let server = TlsServer::start(
            DEVICE_NAME_CERTIFICATE,
            DEVICE_NAME_KEY,
            ApplicationProtocol::Http2,
            move |stream| {
                let conn_index = connections_for_server.fetch_add(1, Ordering::SeqCst);
                if conn_index == 0 {
                    serve_h2_then_blackhole(stream, 1, b"warmup");
                } else {
                    serve_h2_then_blackhole(stream, 10, b"api-ok");
                }
            },
        );

        let mut client = service.connect_client(RequestServer_SiteBinding::Unrestricted).await;
        let base_url = format!("https://device.test:{}", server.port());

        client.post(request_server::messages::StartRequest {
            cache_mode: HTTP_CacheMode(CacheMode::NoStore),
            include_credentials: HTTP_Cookie_IncludeCredentials::No,
            request_headers: vec![header("Sec-Fetch-Dest", "empty")],
            ..start_request(1, &format!("{base_url}/api/warmup"))
        });
        let warmup = client.wait_for_request_to_finish(1).await;
        assert_eq!(warmup.network_error, None);

        // Start two concurrent non-static API requests on the now-blackholed H2 connection.
        for id in [2u64, 3u64] {
            client.post(request_server::messages::StartRequest {
                cache_mode: HTTP_CacheMode(CacheMode::NoStore),
                include_credentials: HTTP_Cookie_IncludeCredentials::No,
                request_headers: vec![header("Sec-Fetch-Dest", "empty")],
                ..start_request(id, &format!("{base_url}/api/feed/{id}"))
            });
        }
        let first = client.wait_for_request_to_finish(2).await;
        let second = client.wait_for_request_to_finish(3).await;
        assert_eq!(first.network_error, None);
        assert_eq!(client.read_whole_body(2).await, b"api-ok");
        assert_eq!(second.network_error, None);
        assert_eq!(client.read_whole_body(3).await, b"api-ok");
        assert_eq!(connections.load(Ordering::SeqCst), 2);
    });
}

#[test]
fn delayed_http1_response_is_delivered_once_even_with_a_static_url_and_a_fixed_length() {
    run_test(
        Options {
            fetch_pre_header_stall_timeout: Duration::from_millis(100),
            ..default_options()
        },
        async |mut service| {
            let server = ScriptedHttpServer::start(|_| {
                Some(ServerResponse {
                    pieces: vec![
                        Vec::new(),
                        b"HTTP/1.1 200 OK\r\nContent-Length: 6\r\n\r\nabc".to_vec(),
                        b"def".to_vec(),
                    ],
                    interval: Duration::from_millis(300),
                    after_last_piece: AfterLastPiece::Close,
                })
            });
            let mut client = service.connect_client(RequestServer_SiteBinding::Unrestricted).await;
            assert_eq!(default_options().fetch_body_stall_timeout, Duration::from_secs(180));
            for (id, dest) in [(1, "empty"), (2, "script"), (3, "document")] {
                client.post(request_server::messages::StartRequest {
                    cache_mode: HTTP_CacheMode(CacheMode::NoStore),
                    include_credentials: HTTP_Cookie_IncludeCredentials::No,
                    request_headers: vec![header("Sec-Fetch-Dest", dest)],
                    ..start_request(id, &server.url("/slow.js"))
                });
                assert_eq!(client.wait_for_request_to_finish(id).await.network_error, None);
                assert_eq!(client.read_whole_body(id).await, b"abcdef");
                assert_eq!(server.received_request_count(), id as usize);
            }
        },
    );
}

#[test]
fn explicitly_configured_fixed_length_body_timeout_is_honored() {
    run_test(
        Options {
            fetch_pre_header_stall_timeout: Duration::from_secs(5),
            fetch_body_stall_timeout: Duration::from_millis(250),
            ..default_options()
        },
        async |mut service| {
            let server = ScriptedHttpServer::start(|_| {
                Some(ServerResponse {
                    pieces: vec![
                        b"HTTP/1.1 200 OK\r\nContent-Type: image/jpeg\r\nContent-Length: 1000\r\n\r\npartial".to_vec(),
                    ],
                    interval: Duration::ZERO,
                    after_last_piece: AfterLastPiece::StayOpen,
                })
            });
            let mut client = service.connect_client(RequestServer_SiteBinding::Unrestricted).await;
            client.post(request_server::messages::StartRequest {
                cache_mode: HTTP_CacheMode(CacheMode::NoStore),
                include_credentials: HTTP_Cookie_IncludeCredentials::No,
                ..start_request(1, &server.url("/truncated.jpg"))
            });

            let finished = client.wait_for_request_to_finish(1).await;
            assert_eq!(finished.network_error, Some(Requests_NetworkError::TimeoutReached));
        },
    );
}

#[test]
fn sse_and_chunked_streaming_responses_are_not_aborted_by_stall_watchdog() {
    run_test(
        Options {
            fetch_pre_header_stall_timeout: Duration::from_millis(150),
            fetch_body_stall_timeout: Duration::from_millis(150),
            ..default_options()
        },
        async |mut service| {
            let server = ScriptedHttpServer::start(|_| {
                Some(ServerResponse {
                    pieces: vec![
                        b"HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n\r\n"
                            .to_vec(),
                        b"d\r\ndata: first\n\n\r\n".to_vec(),
                        b"e\r\ndata: second\n\n\r\n0\r\n\r\n".to_vec(),
                    ],
                    // Pause longer than 2x the stall timeouts between SSE events.
                    interval: Duration::from_millis(350),
                    after_last_piece: AfterLastPiece::Close,
                })
            });
            let mut client = service.connect_client(RequestServer_SiteBinding::Unrestricted).await;
            client.post(request_server::messages::StartRequest {
                cache_mode: HTTP_CacheMode(CacheMode::NoStore),
                include_credentials: HTTP_Cookie_IncludeCredentials::No,
                request_headers: vec![header("Accept", "text/event-stream")],
                ..start_request(1, &server.url("/events"))
            });

            let finished = client.wait_for_request_to_finish(1).await;
            assert_eq!(finished.network_error, None);
            assert_eq!(client.read_whole_body(1).await, b"data: first\n\ndata: second\n\n");
        },
    );
}
