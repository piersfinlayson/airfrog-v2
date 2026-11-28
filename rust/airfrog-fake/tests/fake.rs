// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

//! The fake's own checks, driven by a raw WebSocket client.

use airfrog_fake::awp::{self, CloseCode, MessageType};
use airfrog_fake::{Config, Fake};
use tungstenite::client::IntoClientRequest;
use tungstenite::{Message, WebSocket};

fn message(kind: MessageType, counter: u64) -> Message {
    let mut m = vec![0; awp::HEADER_LEN];
    m[awp::TYPE_OFFSET..][..2].copy_from_slice(&kind.0.to_le_bytes());
    m[awp::COUNTER_OFFSET..awp::HMAC_OFFSET].copy_from_slice(&counter.to_le_bytes());
    Message::binary(m)
}

fn open(host: &str) -> WebSocket<std::net::TcpStream> {
    let mut request = format!("ws://{host}{}", awp::PATH)
        .into_client_request()
        .unwrap();
    request
        .headers_mut()
        .insert("Sec-WebSocket-Protocol", awp::SUBPROTOCOL.parse().unwrap());
    let stream = std::net::TcpStream::connect(host).unwrap();
    // Nagle's algorithm holds a request until the one before is acknowledged,
    // which can be after the fake's 30 ms wait for a request after RELEASE.
    stream.set_nodelay(true).unwrap();
    let (mut ws, _) = tungstenite::client(request, stream).unwrap();
    // HELLO and TARGET.
    ws.read().unwrap();
    ws.read().unwrap();
    ws
}

#[test]
fn a_request_before_the_release_response_is_a_protocol_error() {
    let fake = Fake::start(Config::default());
    let mut ws = open(fake.host());
    ws.send(message(MessageType::CLAIM, 1)).unwrap();
    ws.read().unwrap();
    ws.send(message(MessageType::RELEASE, 2)).unwrap();
    ws.send(message(MessageType::CLAIM, 3)).unwrap();
    while ws.read().is_ok() {}
    assert_eq!(fake.finish().closes, [CloseCode::PROTOCOL_ERROR.0]);
}

#[test]
fn a_counter_out_of_order_is_rejected() {
    let fake = Fake::start(Config::default());
    let mut ws = open(fake.host());
    ws.send(message(MessageType::CLAIM, 2)).unwrap();
    while ws.read().is_ok() {}
    assert_eq!(fake.finish().closes, [CloseCode::BAD_COUNTER_OR_HMAC.0]);
}
