#![cfg(unix)]
use boundless_media::{
    Error,
    rtsp::{Rtsp, Version},
};
use std::{
    io::{Read, Write},
    os::{fd::AsRawFd, unix::net::UnixStream},
    time::{Duration, Instant},
};
const SECOND: Duration = Duration::from_secs(1);
const URI: &str = "rtsps://never-resolve.invalid/media";
fn request(server: &mut UnixStream) -> Vec<u8> {
    let mut bytes = Vec::new();
    while !bytes.ends_with(b"\r\n\r\n") {
        let mut byte = [0];
        server.read_exact(&mut byte).unwrap();
        bytes.push(byte[0]);
    }
    bytes
}
#[test]
fn stable_setup_check_is_independent_of_request_admission() {
    let (stream, mut peer) = UnixStream::pair().unwrap();
    let mut client = Rtsp::from_stream(stream.into(), URI, Version::V2, 4096).unwrap();
    let ranges = ("Accept-Ranges", "npt");
    let invalid = ("Transport", "not-a-transport");
    let valid = ("Transport", "RTP/AVP/TCP;unicast;interleaved=0-1");
    assert_eq!(client.check_setup(&[ranges, invalid]), Err(Error::INVALID));
    client.check_setup(&[ranges, invalid, valid]).unwrap();
    assert!(client.admits_request());
    client.request("OPTIONS", URI, &[], &[], SECOND).0.unwrap();
    assert!(
        String::from_utf8(request(&mut peer))
            .unwrap()
            .contains("CSeq: 1")
    );
    assert!(!client.admits_request());
    client.check_setup(&[ranges, valid]).unwrap();
}

#[test]
fn opaque_owner_preserves_extensions_binary_and_negative_response() {
    for (version, wire) in [(Version::V1, "1.0"), (Version::V2, "2.0")] {
        let (stream, mut server) = UnixStream::pair().unwrap();
        let mut client = Rtsp::from_stream(stream.into(), URI, version, 4096).unwrap();
        assert!(!client.wait(Duration::from_millis(1)).unwrap());
        let (result, dispatch) = client.request("OPTIONS", URI, &[], &[], SECOND);
        result.unwrap();
        assert_eq!(dispatch.sequence, 1);
        assert!(dispatch.may_have_been_sent);
        let sent = request(&mut server);
        assert!(sent.starts_with(format!("OPTIONS {URI} RTSP/{wire}\r\n").as_bytes()));
        let mut response = format!("RTSP/{wire} 461 Unsupported Transport\r\nCSeq: 1\r\nX-Repeated: first\r\nX-Repeated: second\r\nContent-Length: 3\r\n\r\n").into_bytes();
        response.extend_from_slice(&[0, 255, 1]);
        let frame = [b'$', 3, 0, 3, 1, 0, 255];
        server
            .write_all(&[response.clone(), frame.to_vec()].concat())
            .unwrap();
        assert!(client.wait(SECOND).unwrap());
        let (result, message) = client.receive(SECOND);
        result.unwrap();
        assert_eq!(message.status, 461);
        assert_eq!(message.body, [0, 255, 1]);
        assert_eq!(message.raw, response);
        assert_eq!(message.head_length, response.len() - 3);
        let repeated: Vec<_> = message
            .headers
            .iter()
            .filter(|(k, _)| k.eq_ignore_ascii_case(b"X-Repeated"))
            .map(|(_, v)| v.clone())
            .collect();
        assert_eq!(repeated, [b"first".to_vec(), b"second".to_vec()]);
        assert!(client.wait(SECOND).unwrap());
        let (result, message) = client.receive(SECOND);
        result.unwrap();
        assert_eq!(message.kind, 5);
        assert_eq!(message.channel, 3);
        assert_eq!(message.raw, frame);
        assert_eq!(message.head_length, 4);
        let (result, dispatch) = client.request(
            "OPTIONS",
            URI,
            &[("X-Test", "a\r\nInjected: yes")],
            &[],
            SECOND,
        );
        assert_eq!(result, Err(Error::INVALID));
        assert_eq!(dispatch.sequence, 0);
        assert!(!dispatch.may_have_been_sent);
        drop(client);
        assert_eq!(
            server.read(&mut [0]).unwrap(),
            0,
            "Dropping an owner must not send TEARDOWN"
        );
    }
}
const GUARD: Duration = Duration::from_secs(30);

fn queued(stream: &UnixStream) -> libc::c_int {
    let mut count: libc::c_int = 0;
    // SAFETY: the socket stays open and FIONREAD writes one int.
    assert_eq!(
        unsafe { libc::ioctl(stream.as_raw_fd(), libc::FIONREAD, &mut count) },
        0,
        "{}",
        std::io::Error::last_os_error()
    );
    count
}

#[test]
fn cancellation_interrupts_partial_response_and_preserves_raw_evidence() {
    let head = b"RTSP/2.0 200 OK\r\nCSeq: 1\r\nContent-Length: 50\r\n\r\n";
    let with_body = [head.as_slice(), b"partial"].concat();
    for partial in [&head[..22], with_body.as_slice()] {
        let (stream, mut server) = UnixStream::pair().unwrap();
        let probe = stream.try_clone().unwrap();
        server.set_read_timeout(Some(GUARD)).unwrap();
        let mut client = Rtsp::from_stream(stream.into(), URI, Version::V2, 4096).unwrap();
        client.request("OPTIONS", URI, &[], &[], SECOND).0.unwrap();
        request(&mut server);
        server.write_all(partial).unwrap();
        let cancellation = client.cancellation();
        assert!(queued(&probe) > 0);
        let (done, completion) = std::sync::mpsc::channel();
        let task = std::thread::spawn(move || {
            let result = client.receive(Duration::from_secs(60));
            done.send(()).unwrap();
            result
        });
        let end = Instant::now() + GUARD;
        while queued(&probe) != 0 {
            assert!(Instant::now() < end, "partial response never consumed");
            std::thread::yield_now();
        }
        drop(probe);
        cancellation.cancel();
        completion.recv_timeout(GUARD).unwrap();
        let (result, message) = task.join().unwrap();
        assert_eq!(result, Err(Error::CANCELLED));
        assert_eq!(message.raw, partial);
        assert_eq!(message.head_length, partial.len().min(head.len()));
        drop(cancellation);
        assert_eq!(server.read(&mut [0]).unwrap(), 0);
    }
}

#[test]
fn versioned_transport_view_is_owned_after_next_setup_and_close() {
    for (version, wire, header) in [
        (
            Version::V1,
            "1.0",
            "RTP/AVP/TCP;unicast;interleaved=4-5;ssrc=01020304",
        ),
        (
            Version::V2,
            "2.0",
            "RTP/AVP/UDP;unicast;dest_addr=\":8000\"/\":8001\";src_addr=\"[2001:db8::1]:9000\"/\"media.example:9001\";ssrc=01020304/00000000",
        ),
    ] {
        let (stream, mut server) = UnixStream::pair().unwrap();
        let mut client = Rtsp::from_stream(stream.into(), URI, version, 4096).unwrap();
        assert!(client.transport("s", URI).unwrap().is_none());
        let offer = match version {
            Version::V1 => "RTP/AVP/TCP;unicast;interleaved=4-5",
            Version::V2 => "RTP/AVP/UDP;unicast;dest_addr=\":8000\"/\":8001\"",
        };
        client
            .request(
                "SETUP",
                URI,
                &[("Transport", offer), ("Accept-Ranges", "npt")],
                &[],
                SECOND,
            )
            .0
            .unwrap();
        request(&mut server);
        server
            .write_all(
                format!(
                    "RTSP/{wire} 200 OK\r\nCSeq: 1\r\nSession: s\r\nTransport: {header}\r\n\r\n"
                )
                .as_bytes(),
            )
            .unwrap();
        client.receive(SECOND).0.unwrap();
        let view = client.transport("s", URI).unwrap().unwrap();
        assert_eq!(view.profile, "AVP");
        assert_eq!(view.generation, 1);
        assert_eq!(view.ssrcs[0], 0x01020304);
        match version {
            Version::V1 => assert_eq!(view.interleaved, Some((4, Some(5)))),
            Version::V2 => {
                assert_eq!(view.source_addresses[0].host, "2001:db8::1");
                assert_eq!(view.source_addresses[1].port, 9001);
                assert_eq!(view.destination_addresses[0].host, "");
                assert_eq!(view.ssrcs, [0x01020304, 0]);
            }
        }
        client
            .request(
                "SETUP",
                URI,
                &[
                    ("Transport", "RTP/AVP/TCP;unicast;interleaved=0-1"),
                    ("Accept-Ranges", "npt"),
                    ("Session", "s"),
                ],
                &[],
                SECOND,
            )
            .0
            .unwrap();
        request(&mut server);
        server.write_all(format!("RTSP/{wire} 200 OK\r\nCSeq: 2\r\nSession: s\r\nTransport: RTP/AVP/TCP;unicast;interleaved=8-9\r\n\r\n").as_bytes()).unwrap();
        client.receive(SECOND).0.unwrap();
        assert_eq!(
            client.transport("s", URI).unwrap().unwrap().interleaved,
            Some((8, Some(9)))
        );
        assert_eq!(client.transport("s", URI).unwrap().unwrap().generation, 2);
        drop(client);
        assert_eq!(view.ssrcs[0], 0x01020304);
        assert_eq!(server.read(&mut [0]).unwrap(), 0);
    }
}

#[test]
fn overlapping_interleaved_channels_cannot_bind_a_sibling_track() {
    let (stream, mut server) = UnixStream::pair().unwrap();
    let mut client = Rtsp::from_stream(stream.into(), URI, Version::V2, 4096).unwrap();
    for (sequence, uri) in [(1, URI.to_owned()), (2, format!("{URI}/other"))] {
        let mut headers = vec![
            ("Transport", "RTP/AVP/TCP;unicast;interleaved=0-1"),
            ("Accept-Ranges", "npt"),
        ];
        if sequence != 1 {
            headers.push(("Session", "s"));
        }
        client
            .request("SETUP", &uri, &headers, &[], SECOND)
            .0
            .unwrap();
        request(&mut server);
        server.write_all(format!("RTSP/2.0 200 OK\r\nCSeq: {sequence}\r\nSession: s\r\nTransport: RTP/AVP/TCP;unicast;interleaved=4-5\r\n\r\n").as_bytes()).unwrap();
        let result = client.receive(SECOND).0;
        if sequence == 1 {
            result.unwrap();
        } else {
            assert!(result.is_err());
            assert!(client.transport("s", &uri).unwrap().is_none());
            assert!(client.request("OPTIONS", URI, &[], &[], SECOND).0.is_err());
        }
    }
}

/// A connection that ends leaves each track as its last response confirmed
/// it: an RTSP session is not bound to its connection (RFC 2326 1.1), and a
/// PAUSE that drew no response changed nothing. The ended connection takes
/// no interleaved data and no request.
#[test]
fn a_track_keeps_its_confirmed_state_when_its_connection_ends() {
    use boundless_media::rtsp::TrackState;
    for (version, wire) in [(Version::V1, "1.0"), (Version::V2, "2.0")] {
        let (stream, mut server) = UnixStream::pair().unwrap();
        let mut client = Rtsp::from_stream(stream.into(), URI, version, 4096).unwrap();
        client
            .request(
                "SETUP",
                URI,
                &[
                    ("Transport", "RTP/AVP/TCP;unicast;interleaved=0-1"),
                    ("Accept-Ranges", "npt"),
                ],
                &[],
                SECOND,
            )
            .0
            .unwrap();
        request(&mut server);
        server.write_all(format!("RTSP/{wire} 200 OK\r\nCSeq: 1\r\nSession: s\r\nTransport: RTP/AVP/TCP;unicast;interleaved=4-5\r\n\r\n").as_bytes()).unwrap();
        client.receive(SECOND).0.unwrap();
        client
            .request("PLAY", URI, &[("Session", "s")], &[], SECOND)
            .0
            .unwrap();
        request(&mut server);
        server
            .write_all(format!("RTSP/{wire} 200 OK\r\nCSeq: 2\r\nSession: s\r\n\r\n").as_bytes())
            .unwrap();
        client.receive(SECOND).0.unwrap();
        assert_eq!(client.state("s", URI).unwrap(), Some(TrackState::Playing));
        client
            .request("PAUSE", URI, &[("Session", "s")], &[], SECOND)
            .0
            .unwrap();
        request(&mut server);
        drop(server);
        assert!(client.receive(SECOND).0.is_err());
        assert_eq!(client.state("s", URI).unwrap(), Some(TrackState::Playing));
        assert_eq!(client.send_data_begin(4, &[0, 255, 1]), Err(Error::INVALID));
        assert_eq!(
            client.request_begin("OPTIONS", URI, &[], &[]).0,
            Err(Error::INVALID)
        );
    }
}

#[test]
fn truncated_capture_keeps_the_native_head_boundary() {
    for (wire, payload_len) in [
        (b"RTSP/2.0 200 OK\r\nCSeq: ".as_slice(), 0),
        (b"$\x02\x00\x20\r\n\r\n".as_slice(), 4),
        (
            b"\r\nRTSP/2.0 200 OK\r\nCSeq: 1\r\nContent-Length: 32\r\n\r\n\0\r\n\r\n".as_slice(),
            5,
        ),
    ] {
        let (stream, mut server) = UnixStream::pair().unwrap();
        server.set_read_timeout(Some(GUARD)).unwrap();
        let mut client = Rtsp::from_stream(stream.into(), URI, Version::V2, 4096).unwrap();
        client.request("OPTIONS", URI, &[], &[], SECOND).0.unwrap();
        request(&mut server);
        server.write_all(wire).unwrap();
        server.shutdown(std::net::Shutdown::Write).unwrap();
        let (result, message) = client.receive(SECOND);
        assert!(result.is_err());
        assert_eq!(message.raw, wire);
        assert_eq!(message.head_length, wire.len() - payload_len);
    }
}

#[test]
fn native_incremental_reader_preserves_every_fragment_and_cancel_evidence() {
    let (done, completion) = std::sync::mpsc::channel();
    let task = std::thread::spawn(move || {
        for wire in [
            b"RTSP/2.0 200 OK\r\nCSeq: 1\r\nX-Test: held\r\nContent-Length: 3\r\n\r\n\0\xff\x01"
                .as_slice(),
            b"$\x03\0\x03\0\xff\x01".as_slice(),
        ] {
            let (stream, mut server) = UnixStream::pair().unwrap();
            let mut client = Rtsp::from_stream(stream.into(), URI, Version::V2, 4096).unwrap();
            client.request("OPTIONS", URI, &[], &[], SECOND).0.unwrap();
            request(&mut server);
            for (index, byte) in wire.iter().enumerate() {
                server.write_all(&[*byte]).unwrap();
                let (result, message) = client.receive_step();
                if index + 1 == wire.len() {
                    assert!(result.unwrap());
                    assert_eq!(message.raw, wire);
                    assert_eq!(message.head_length, wire.len() - 3);
                    assert_eq!(message.body, [0, 255, 1]);
                } else {
                    assert!(!result.unwrap());
                    assert!(message.raw.is_empty());
                    assert!(client.state("s", URI).unwrap().is_none());
                }
            }
        }
        let (stream, mut server) = UnixStream::pair().unwrap();
        let mut client = Rtsp::from_stream(stream.into(), URI, Version::V2, 4096).unwrap();
        client.request("OPTIONS", URI, &[], &[], SECOND).0.unwrap();
        request(&mut server);
        let partial = b"RTSP/2.0 200 OK\r\nCSeq: 1\r\nContent-Length: 99\r\n\r\npartial";
        server.write_all(partial).unwrap();
        assert!(!client.receive_step().0.unwrap());
        client.cancellation().cancel();
        let (result, message) = client.receive_step();
        assert_eq!(result, Err(Error::CANCELLED));
        assert_eq!(message.raw, partial);
        assert_eq!(message.head_length, partial.len() - b"partial".len());
        done.send(()).unwrap();
    });
    completion.recv_timeout(GUARD).unwrap();
    task.join().unwrap();
}

#[test]
fn incremental_owned_request_and_declared_data_progress_while_read_is_partial() {
    let (stream, mut server) = UnixStream::pair().unwrap();
    let mut client = Rtsp::from_stream(stream.into(), URI, Version::V2, 4096).unwrap();
    assert!(client.send_data_begin(4, b"no setup").is_err());
    let (result, dispatch) = client.request_begin(
        "SETUP",
        URI,
        &[
            ("Transport", "RTP/AVP/TCP;unicast;interleaved=0-1"),
            ("Accept-Ranges", "npt"),
        ],
        &[],
    );
    assert!(result.unwrap());
    assert!(!dispatch.may_have_been_sent);
    assert!(!client.request_begin("OPTIONS", URI, &[], &[]).0.unwrap());
    let (result, dispatch) = client.write_step();
    assert!(result.unwrap());
    assert!(dispatch.may_have_been_sent);
    request(&mut server);
    server.write_all(b"RTSP/2.0 200 OK\r\nCSeq: 1\r\nSession: s\r\nTransport: RTP/AVP/TCP;unicast;interleaved=4-5\r\n\r\n").unwrap();
    assert!(client.receive_step().0.unwrap());
    assert!(
        client
            .request_begin("GET_PARAMETER", URI, &[("Session", "s")], &[])
            .0
            .unwrap()
    );
    assert!(client.write_step().0.unwrap());
    request(&mut server);
    server
        .write_all(b"RTSP/2.0 200 OK\r\nCSeq: 2\r\nSession: s\r\nContent-Type: text/parameters\r\nContent-Length: 3\r\n\r\na")
        .unwrap();
    assert!(!client.receive_step().0.unwrap());
    assert!(client.send_data_begin(5, &[0, 255, 1]).unwrap());
    assert!(client.write_step().0.unwrap());
    let mut wire = [0; 7];
    server.read_exact(&mut wire).unwrap();
    assert_eq!(wire, [b'$', 5, 0, 3, 0, 255, 1]);
    server.write_all(b"bc").unwrap();
    let (result, message) = client.receive_step();
    assert!(result.unwrap());
    assert_eq!(message.body, b"abc");
    assert!(client.send_data_begin(6, b"wrong channel").is_err());
}

fn digest(client: &mut Rtsp) {
    client
        .configure_authentication_callback(
            Box::new(|| {
                Ok(boundless_media::rtsp::Credential::Digest {
                    username: "user".to_owned().into(),
                    password: "private-password".to_owned().into(),
                })
            }),
            false,
            true,
        )
        .unwrap();
}
fn written(client: &mut Rtsp) {
    let end = Instant::now() + SECOND;
    while !client.write_step().0.unwrap() {
        assert!(Instant::now() < end);
    }
}
fn field<'a>(sent: &'a str, key: &str) -> &'a str {
    let header = sent
        .lines()
        .find_map(|l| l.strip_prefix("Authorization: Digest "))
        .unwrap();
    header
        .split(',')
        .find_map(|field| {
            let (k, v) = field.trim().split_once('=')?;
            (k == key).then(|| v.trim_matches('"'))
        })
        .unwrap()
}
fn sha256(text: String) -> String {
    use sha2::{Digest, Sha256};
    format!("{:x}", Sha256::digest(text.as_bytes()))
}
/// The response and rspauth a holder of the password computes for `sent`.
fn proofs(sent: &str, nonce: &str) -> (String, String) {
    let method = sent.split(' ').next().unwrap();
    let ha1 = sha256("user:camera:private-password".into());
    let digest = |a2: String| {
        sha256(format!(
            "{ha1}:{nonce}:{}:{}:auth:{}",
            field(sent, "nc"),
            field(sent, "cnonce"),
            sha256(a2)
        ))
    };
    (digest(format!("{method}:{URI}")), digest(format!(":{URI}")))
}
/// A 401 is answered once by sending the request again; the connection's
/// later requests answer from the start with the adopted nonce, counted.
#[test]
fn a_digest_challenge_is_answered_once_and_then_from_the_start() {
    for (version, wire) in [(Version::V1, "1.0"), (Version::V2, "2.0")] {
        let (stream, mut server) = UnixStream::pair().unwrap();
        server.set_read_timeout(Some(SECOND)).unwrap();
        let mut client = Rtsp::from_stream(stream.into(), URI, version, 4096).unwrap();
        digest(&mut client);
        client.request("OPTIONS", URI, &[], &[], SECOND).0.unwrap();
        assert!(
            !String::from_utf8(request(&mut server))
                .unwrap()
                .contains("Authorization")
        );
        // RFC 7616 section 3.7: one naming an unknown algorithm is passed over.
        server.write_all(format!("RTSP/{wire} 401 Unauthorized\r\nCSeq: 1\r\nWWW-Authenticate: Digest realm=\"camera\", nonce=\"n0\", algorithm=SHA-999, qop=\"auth\"\r\nWWW-Authenticate: Digest realm=\"camera\",nonce=\"private-nonce\",algorithm=SHA-256,qop=\"auth,auth-int\"\r\n\r\n").as_bytes()).unwrap();
        let (result, message) = client.receive(SECOND);
        result.unwrap();
        assert_eq!(message.status, 401);
        assert!(!message.raw.is_empty());
        assert_eq!(message.authentication.unwrap().answered_by, Some(2));
        let sent = String::from_utf8(request(&mut server)).unwrap();
        assert!(
            sent.starts_with("OPTIONS ") && sent.contains("CSeq: 2\r\n"),
            "{sent}"
        );
        assert!(!sent.contains("private-password"));
        assert_eq!(field(&sent, "nonce"), "private-nonce");
        assert_eq!(field(&sent, "qop"), "auth");
        assert_eq!(field(&sent, "nc"), "00000001");
        let (response, rspauth) = proofs(&sent, "private-nonce");
        assert_eq!(field(&sent, "response"), response);
        server.write_all(format!("RTSP/{wire} 200 OK\r\nCSeq: 2\r\nAuthentication-Info: rspauth=\"{rspauth}\", qop=auth, nc=00000001, cnonce=\"{}\"\r\n\r\n", field(&sent, "cnonce")).as_bytes()).unwrap();
        let (result, message) = client.receive(SECOND);
        result.unwrap();
        assert_eq!(message.authentication.unwrap().server_proof, Some(true));
        // The next request answers before it is asked.
        assert!(client.request_begin("DESCRIBE", URI, &[], &[]).0.unwrap());
        written(&mut client);
        let sent = String::from_utf8(request(&mut server)).unwrap();
        assert!(sent.contains("CSeq: 3\r\n"));
        assert_eq!(field(&sent, "nonce"), "private-nonce");
        assert_eq!(field(&sent, "nc"), "00000002");
        // A 401 to it is answered once; a 401 to that answer is the response.
        for sequence in [3, 4] {
            server.write_all(format!("RTSP/{wire} 401 Unauthorized\r\nCSeq: {sequence}\r\nWWW-Authenticate: Digest realm=\"camera\",nonce=\"n{sequence}\",algorithm=SHA-256,qop=\"auth\"\r\n\r\n").as_bytes()).unwrap();
            let (result, message) = client.receive(SECOND);
            result.unwrap();
            assert_eq!(message.status, 401);
            let answered = message.authentication.and_then(|a| a.answered_by);
            if sequence == 3 {
                assert_eq!(answered, Some(4));
                let sent = String::from_utf8(request(&mut server)).unwrap();
                assert_eq!(field(&sent, "nonce"), "n3");
            } else {
                assert_eq!(answered, None);
            }
        }
        server.set_nonblocking(true).unwrap();
        assert_eq!(
            server.read(&mut [0]).unwrap_err().kind(),
            std::io::ErrorKind::WouldBlock
        );
    }
}
/// A 401 that arrives while interleaved data occupies the writer still names
/// at once the CSeq its request is sent again as; the request waits for the
/// data, goes out as that CSeq, and nothing else is sent before it.
#[test]
fn a_401_answered_while_data_is_written_keeps_the_cseq_it_named() {
    let (stream, mut server) = UnixStream::pair().unwrap();
    server.set_read_timeout(Some(SECOND)).unwrap();
    let mut client = Rtsp::from_stream(stream.into(), URI, Version::V2, 4096).unwrap();
    digest(&mut client);
    assert!(
        client
            .request_begin(
                "SETUP",
                URI,
                &[
                    ("Transport", "RTP/AVP/TCP;unicast;interleaved=0-1"),
                    ("Accept-Ranges", "npt")
                ],
                &[]
            )
            .0
            .unwrap()
    );
    written(&mut client);
    request(&mut server);
    server.write_all(b"RTSP/2.0 200 OK\r\nCSeq: 1\r\nSession: s\r\nTransport: RTP/AVP/TCP;unicast;interleaved=4-5\r\n\r\n").unwrap();
    assert!(client.receive_step().0.unwrap());
    assert!(
        client
            .request_begin("GET_PARAMETER", URI, &[("Session", "s")], &[])
            .0
            .unwrap()
    );
    written(&mut client);
    request(&mut server);
    server.write_all(b"RTSP/2.0 401 Unauthorized\r\nCSeq: 2\r\nWWW-Authenticate: Digest realm=\"camera\",nonce=\"n\",algorithm=SHA-256,qop=\"auth\"\r\n\r\n").unwrap();
    // The writer is occupied when the 401 is read.
    assert!(client.send_data_begin(4, &[0, 255, 1]).unwrap());
    let end = Instant::now() + SECOND;
    let message = loop {
        let (result, message) = client.receive_step();
        if result.unwrap() {
            break message;
        }
        assert!(Instant::now() < end);
    };
    assert_eq!(message.status, 401);
    assert_eq!(message.authentication.unwrap().answered_by, Some(3));
    assert!(client.maintenance_pending() && !client.maintenance_writing());
    assert!(!client.request_begin("OPTIONS", URI, &[], &[]).0.unwrap());
    written(&mut client);
    let mut wire = [0; 7];
    server.read_exact(&mut wire).unwrap();
    assert_eq!(wire, [b'$', 4, 0, 3, 0, 255, 1]);
    while {
        client.maintain(|_| None).unwrap();
        client.maintenance_writing()
    } {
        assert!(Instant::now() < end);
    }
    let sent = String::from_utf8(request(&mut server)).unwrap();
    assert!(
        sent.starts_with("GET_PARAMETER ") && sent.contains("CSeq: 3\r\n"),
        "{sent}"
    );
    assert_eq!(field(&sent, "nonce"), "n");
}
#[test]
fn a_digest_proof_that_does_not_verify_fails_the_connection() {
    let (stream, mut server) = UnixStream::pair().unwrap();
    server.set_read_timeout(Some(SECOND)).unwrap();
    let mut client = Rtsp::from_stream(stream.into(), URI, Version::V2, 4096).unwrap();
    digest(&mut client);
    client
        .request(
            "SETUP",
            URI,
            &[
                ("Transport", "RTP/AVP/TCP;unicast;interleaved=0-1"),
                ("Accept-Ranges", "npt"),
            ],
            &[],
            SECOND,
        )
        .0
        .unwrap();
    request(&mut server);
    server.write_all(b"RTSP/2.0 401 Unauthorized\r\nCSeq: 1\r\nWWW-Authenticate: Digest realm=\"camera\",nonce=\"n\",algorithm=SHA-256,qop=\"auth\"\r\n\r\n").unwrap();
    client.receive(SECOND).0.unwrap();
    request(&mut server);
    server.write_all(b"RTSP/2.0 200 OK\r\nCSeq: 2\r\nSession: s\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1\r\nAuthentication-Info: rspauth=\"wrong\"\r\n\r\n").unwrap();
    let (result, message) = client.receive(SECOND);
    assert_eq!(result, Err(Error::AUTHENTICATION));
    assert!(!message.raw.is_empty());
    assert_eq!(message.authentication.unwrap().server_proof, Some(false));
    // The unproven reply set up nothing.
    assert_eq!(client.state("s", URI).unwrap(), None);
    assert_eq!(
        client.request_begin("OPTIONS", URI, &[], &[]).0,
        Err(Error::INVALID)
    );
}
/// A reply whose proof fails changes no track: the PLAY it answers left the
/// track Ready, as the last reply taken confirmed it.
#[test]
fn a_reply_whose_digest_proof_fails_changes_no_track() {
    use boundless_media::rtsp::TrackState;
    let (stream, mut server) = UnixStream::pair().unwrap();
    server.set_read_timeout(Some(SECOND)).unwrap();
    let mut client = Rtsp::from_stream(stream.into(), URI, Version::V2, 4096).unwrap();
    digest(&mut client);
    client
        .request(
            "SETUP",
            URI,
            &[
                ("Transport", "RTP/AVP/TCP;unicast;interleaved=0-1"),
                ("Accept-Ranges", "npt"),
            ],
            &[],
            SECOND,
        )
        .0
        .unwrap();
    request(&mut server);
    server.write_all(b"RTSP/2.0 401 Unauthorized\r\nCSeq: 1\r\nWWW-Authenticate: Digest realm=\"camera\",nonce=\"n\",algorithm=SHA-256,qop=\"auth\"\r\n\r\n").unwrap();
    client.receive(SECOND).0.unwrap();
    request(&mut server);
    // No proof is taken at the server's word.
    server.write_all(b"RTSP/2.0 200 OK\r\nCSeq: 2\r\nSession: s\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n").unwrap();
    client.receive(SECOND).0.unwrap();
    assert_eq!(client.state("s", URI).unwrap(), Some(TrackState::Ready));
    client
        .request("PLAY", URI, &[("Session", "s")], &[], SECOND)
        .0
        .unwrap();
    request(&mut server);
    server.write_all(b"RTSP/2.0 200 OK\r\nCSeq: 3\r\nSession: s\r\nAuthentication-Info: rspauth=\"wrong\"\r\n\r\n").unwrap();
    let (result, message) = client.receive(SECOND);
    assert_eq!(result, Err(Error::AUTHENTICATION));
    assert_eq!(message.authentication.unwrap().server_proof, Some(false));
    assert_eq!(client.state("s", URI).unwrap(), Some(TrackState::Ready));
}
/// Basic goes with every request, and RTSP 2.0 carries it only over TLS; a
/// 401 to it is the response. The caller cannot set its own Authorization.
#[test]
fn basic_is_sent_with_every_request_and_only_over_tls_on_rtsp2() {
    use boundless_media::rtsp::Credential;
    let basic = || {
        Ok(Credential::Basic(
            "Basic dXNlcjpzZWNyZXQ=".to_owned().into(),
        ))
    };
    let (stream, _server) = UnixStream::pair().unwrap();
    let mut client = Rtsp::from_stream(stream.into(), URI, Version::V2, 4096).unwrap();
    assert_eq!(
        client.configure_authentication_callback(Box::new(basic), true, false),
        Err(Error::AUTHENTICATION)
    );
    for (version, wire, tls) in [(Version::V2, "2.0", true), (Version::V1, "1.0", false)] {
        let (stream, mut server) = UnixStream::pair().unwrap();
        let mut client = Rtsp::from_stream(stream.into(), URI, version, 4096).unwrap();
        client
            .configure_authentication_callback(Box::new(basic), true, tls)
            .unwrap();
        assert_eq!(
            client
                .request_begin("OPTIONS", URI, &[("authorization", "Basic x")], &[])
                .0,
            Err(Error::INVALID)
        );
        client.request("OPTIONS", URI, &[], &[], SECOND).0.unwrap();
        let sent = String::from_utf8(request(&mut server)).unwrap();
        assert!(
            sent.contains("Authorization: Basic dXNlcjpzZWNyZXQ=\r\n"),
            "{sent}"
        );
        server.write_all(format!("RTSP/{wire} 401 Unauthorized\r\nCSeq: 1\r\nWWW-Authenticate: Basic realm=\"camera\"\r\n\r\n").as_bytes()).unwrap();
        let (result, message) = client.receive(SECOND);
        result.unwrap();
        assert_eq!(message.status, 401);
        assert!(message.authentication.is_none());
        server.set_nonblocking(true).unwrap();
        assert_eq!(
            server.read(&mut [0]).unwrap_err().kind(),
            std::io::ErrorKind::WouldBlock
        );
    }
}

#[test]
fn session_timeout_is_lossless_and_explicit_keepalive_preserves_the_track() {
    for (version, wire) in [(Version::V1, "1.0"), (Version::V2, "2.0")] {
        let (stream, mut server) = UnixStream::pair().unwrap();
        let mut client = Rtsp::from_stream(stream.into(), URI, version, 4096).unwrap();
        assert!(client.session_info("retained-session").unwrap().is_none());
        client
            .request(
                "SETUP",
                URI,
                &[
                    ("Transport", "RTP/AVP/TCP;unicast;interleaved=0-1"),
                    ("Accept-Ranges", "npt"),
                ],
                &[],
                SECOND,
            )
            .0
            .unwrap();
        request(&mut server);
        let timeout = u64::MAX;
        server.write_all(format!("RTSP/{wire} 200 OK\r\nCSeq: 1\r\nSession: retained-session;timeout={timeout}\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n").as_bytes()).unwrap();
        client.receive(SECOND).0.unwrap();
        let info = client.session_info("retained-session").unwrap().unwrap();
        assert_eq!(info.timeout_seconds, timeout);
        assert!(info.timeout_explicit);
        client
            .request(
                "GET_PARAMETER",
                URI,
                &[("Session", "retained-session")],
                &[],
                SECOND,
            )
            .0
            .unwrap();
        request(&mut server);
        server
            .write_all(
                format!("RTSP/{wire} 200 OK\r\nCSeq: 2\r\nSession: retained-session\r\n\r\n")
                    .as_bytes(),
            )
            .unwrap();
        client.receive(SECOND).0.unwrap();
        let info = client.session_info("retained-session").unwrap().unwrap();
        assert_eq!(info.timeout_seconds, timeout);
        assert!(info.control_response_age < SECOND);
        assert_eq!(
            client.state("retained-session", URI).unwrap(),
            Some(boundless_media::rtsp::TrackState::Ready)
        );
    }
}

/// Without qop a reply may carry only a nextnonce, which proves nothing and is
/// not adopted; a proof split over two Authentication-Info lines is one list,
/// and the nextnonce it proves is what the next request answers with.
#[test]
fn digest_info_without_qop_proves_nothing_and_its_lines_are_one_list() {
    let rspauth = sha256(format!(
        "{}:n1:{}",
        sha256("user:camera:private-password".into()),
        sha256(format!(":{URI}"))
    ));
    let (stream, mut server) = UnixStream::pair().unwrap();
    server.set_read_timeout(Some(SECOND)).unwrap();
    let mut client = Rtsp::from_stream(stream.into(), URI, Version::V2, 4096).unwrap();
    digest(&mut client);
    client.request("OPTIONS", URI, &[], &[], SECOND).0.unwrap();
    request(&mut server);
    server.write_all(b"RTSP/2.0 401 Unauthorized\r\nCSeq: 1\r\nWWW-Authenticate: Digest realm=\"camera\", nonce=\"n1\", algorithm=SHA-256\r\n\r\n").unwrap();
    client.receive(SECOND).0.unwrap();
    fn reply(
        client: &mut Rtsp,
        server: &mut UnixStream,
        sequence: u32,
        info: &str,
    ) -> (String, Option<bool>) {
        let sent = String::from_utf8(request(server)).unwrap();
        server
            .write_all(format!("RTSP/2.0 200 OK\r\nCSeq: {sequence}\r\n{info}\r\n").as_bytes())
            .unwrap();
        let (result, message) = client.receive(SECOND);
        result.unwrap();
        (sent, message.authentication.unwrap().server_proof)
    }
    let (sent, proof) = reply(
        &mut client,
        &mut server,
        2,
        "Authentication-Info: nextnonce=\"n2\"\r\n",
    );
    assert!(
        sent.contains("nonce=\"n1\"") && !sent.contains("qop="),
        "{sent}"
    );
    assert_eq!(proof, Some(false));
    client.request("OPTIONS", URI, &[], &[], SECOND).0.unwrap();
    let (sent, proof) = reply(
        &mut client,
        &mut server,
        3,
        &format!(
            "Authentication-Info: nextnonce=\"n3\"\r\nAuthentication-Info: rspauth=\"{rspauth}\"\r\n"
        ),
    );
    // The unproven nextnonce was not adopted: this answer kept n1.
    assert!(sent.contains("nonce=\"n1\""), "{sent}");
    assert_eq!(proof, Some(true));
    client.request("OPTIONS", URI, &[], &[], SECOND).0.unwrap();
    let sent = String::from_utf8(request(&mut server)).unwrap();
    assert!(sent.contains("nonce=\"n3\""), "{sent}");
}

/// The native writer admits the exchange before its callback supplies a generation.
#[test]
fn busy_admission_does_not_acquire_an_extra_generation() {
    use boundless_media::rtsp::Credential;
    use std::sync::{
        Arc,
        atomic::{AtomicUsize, Ordering},
    };
    use zeroize::Zeroizing;
    for basic in [true, false] {
        let (stream, _server) = UnixStream::pair().unwrap();
        let mut client = Rtsp::from_stream(stream.into(), URI, Version::V2, 4096).unwrap();
        let reads = Arc::new(AtomicUsize::new(0));
        let acquired = reads.clone();
        client
            .configure_authentication_callback(
                Box::new(move || {
                    acquired.fetch_add(1, Ordering::SeqCst);
                    Ok(if basic {
                        Credential::Basic(Zeroizing::new("Basic first".into()))
                    } else {
                        Credential::Digest {
                            username: Zeroizing::new("user".into()),
                            password: Zeroizing::new("first".into()),
                        }
                    })
                }),
                basic,
                true,
            )
            .unwrap();
        assert_eq!(client.request_begin("OPTIONS", URI, &[], &[]).0, Ok(true));
        for _ in 0..2 {
            assert_eq!(client.request_begin("OPTIONS", URI, &[], &[]).0, Ok(false));
        }
        assert_eq!(reads.load(Ordering::SeqCst), 1, "basic={basic}");
    }
}

#[test]
fn preview_does_not_replace_the_writer_and_redirect_ends_pending_setup() {
    let (stream, mut peer) = UnixStream::pair().unwrap();
    let mut client = Rtsp::from_stream(stream.into(), URI, Version::V2, 4096).unwrap();
    let fields = [
        ("Accept-Ranges", "npt"),
        ("Transport", "RTP/AVP/TCP;unicast;interleaved=0-1"),
    ];
    assert!(client.request_begin("SETUP", URI, &fields, &[]).0.unwrap());
    let boundary = client.write_boundary();
    let headers = [("CSeq", "9")];
    client.check_response(200, "OK", &headers, b"data").unwrap();
    assert!(
        client
            .check_response(200, "OK", &headers, &[1; 4097])
            .is_err()
    );
    assert_eq!(boundary, client.write_boundary());
    assert!(client.write_step().0.unwrap());
    assert!(request(&mut peer).starts_with(b"SETUP "));
    peer.write_all(format!("REDIRECT {URI} RTSP/2.0\r\nCSeq: 9\r\nTerminate-Reason: Server-Admin\r\nLocation: rtsp://elsewhere.invalid/\r\n\r\n").as_bytes()).unwrap();
    let (result, message) = client.receive(SECOND);
    result.unwrap();
    assert_eq!(message.termination, Some(1));
}

#[test]
fn request_session_evidence_keeps_field_boundaries() {
    let (stream, mut peer) = UnixStream::pair().unwrap();
    let mut client = Rtsp::from_stream(stream.into(), URI, Version::V2, 4096).unwrap();
    let fields = [
        ("Accept-Ranges", "npt"),
        ("Transport", "RTP/AVP/TCP;unicast;interleaved=0-1"),
    ];
    client
        .request("SETUP", URI, &fields, &[], SECOND)
        .0
        .unwrap();
    request(&mut peer);
    peer.write_all(b"RTSP/2.0 200 OK\r\nCSeq: 1\r\nSession: s\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n").unwrap();
    client.receive(SECOND).0.unwrap();
    for method in ["TEARDOWN", "REDIRECT"] {
        let session = if method == "TEARDOWN" {
            "Session: s\r\n"
        } else {
            ""
        };
        peer.write_all(
            format!("{method} {URI} RTSP/2.0\r\nCSeq: 7\r\n{session}Require: example.bad\r\n\r\n")
                .as_bytes(),
        )
        .unwrap();
        let (result, message) = client.receive(SECOND);
        result.unwrap();
        assert!(message.unsupported);
        assert_eq!(message.termination, None);
        assert!(client.has_sessions());
    }
    for extra in ["Session: t\r\n", ""] {
        peer.write_all(
            format!("TEARDOWN {URI} RTSP/2.0\r\nCSeq: 8\r\nSession: s;timeout=60\r\n{extra}\r\n")
                .as_bytes(),
        )
        .unwrap();
        let (result, message) = client.receive(SECOND);
        result.unwrap();
        let fields: Vec<_> = message
            .headers
            .iter()
            .filter(|(key, _)| key.eq_ignore_ascii_case(b"Session"))
            .collect();
        assert_eq!(fields[0].1, b"s;timeout=60");
        assert_eq!(fields.len(), if extra.is_empty() { 1 } else { 2 });
        assert_eq!(message.termination, extra.is_empty().then_some(0));
        assert_eq!(client.has_sessions(), !extra.is_empty());
    }
}
