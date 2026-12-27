#![cfg(unix)]
use boundless_media::{
    Error,
    rtsp::{Keepalive, KeepaliveEventKind, KeepaliveMethod, Rtsp, Version},
};
use std::{
    io::{Read, Write},
    os::unix::net::UnixStream,
    sync::{
        Arc,
        atomic::{AtomicBool, Ordering},
        mpsc,
    },
    thread,
    time::{Duration, Instant},
};
const URI: &str = "rtsp://localhost/media";
struct Peer {
    stop: Arc<AtomicBool>,
    requests: mpsc::Receiver<String>,
    thread: Option<thread::JoinHandle<()>>,
}
impl Drop for Peer {
    fn drop(&mut self) {
        self.stop.store(true, Ordering::Release);
        self.thread.take().unwrap().join().unwrap();
    }
}
fn receive(native: &mut Rtsp) -> boundless_media::rtsp::Message {
    let end = Instant::now() + Duration::from_secs(2);
    loop {
        let (result, message) = native.receive_step();
        if result.unwrap() {
            assert_eq!(message.kind, 2);
            return message;
        }
        assert!(Instant::now() < end);
        thread::sleep(Duration::from_millis(1));
    }
}
fn connected(version: Version) -> (Rtsp, Peer) {
    let (client, mut server) = UnixStream::pair().unwrap();
    server
        .set_read_timeout(Some(Duration::from_millis(5)))
        .unwrap();
    server
        .set_write_timeout(Some(Duration::from_secs(1)))
        .unwrap();
    let stop = Arc::new(AtomicBool::new(false));
    let thread_stop = stop.clone();
    let (sent, requests) = mpsc::channel();
    let worker = thread::spawn(move || {
        let mut request = Vec::new();
        while !thread_stop.load(Ordering::Acquire) {
            let mut byte = [0];
            match server.read(&mut byte) {
                Ok(0) => break,
                Ok(_) => request.push(byte[0]),
                Err(e)
                    if matches!(
                        e.kind(),
                        std::io::ErrorKind::WouldBlock | std::io::ErrorKind::TimedOut
                    ) =>
                {
                    continue;
                }
                Err(_) => break,
            }
            if !request.ends_with(b"\r\n\r\n") {
                continue;
            }
            let text = String::from_utf8(std::mem::take(&mut request)).unwrap();
            let sequence = text.lines().find_map(|l| l.strip_prefix("CSeq: ")).unwrap();
            let setup = text.starts_with("SETUP ");
            sent.send(text.clone()).unwrap();
            let transport = if setup {
                "Transport: RTP/AVP/TCP;unicast;interleaved=0-1;mode=\"PLAY\"\r\n"
            } else {
                ""
            };
            let version = match version {
                Version::V1 => "1.0",
                Version::V2 => "2.0",
            };
            if server.write_all(format!("RTSP/{version} 200 Fixture\r\nCSeq: {sequence}\r\nSession: s;timeout=60\r\n{transport}\r\n").as_bytes()).is_err() {break;}
        }
    });
    let mut native = Rtsp::from_stream(client.into(), URI, version, 4096).unwrap();
    native
        .request(
            "SETUP",
            URI,
            &[
                ("Transport", "RTP/AVP/TCP;unicast;interleaved=0-1"),
                ("Accept-Ranges", "npt"),
            ],
            &[],
            Duration::from_secs(1),
        )
        .0
        .unwrap();
    receive(&mut native);
    assert!(
        requests
            .recv_timeout(Duration::from_secs(1))
            .unwrap()
            .starts_with("SETUP ")
    );
    (
        native,
        Peer {
            stop,
            requests,
            thread: Some(worker),
        },
    )
}
fn configuration(method: KeepaliveMethod) -> Keepalive {
    Keepalive {
        uri: URI.into(),
        method,
        interval: Duration::from_millis(10),
        response_timeout: Duration::from_millis(150),
    }
}
#[test]
fn fresh_keepalive_checks_admission_without_callback_authentication() {
    let (mut native, peer) = connected(Version::V1);
    native
        .configure_keepalive("s", Some(configuration(KeepaliveMethod::Options)))
        .unwrap();
    let end = Instant::now() + Duration::from_secs(1);
    let refused = loop {
        if let Some(event) = native
            .maintain_with_admission(
                |_| panic!("no authentication supplier"),
                || Err(Error::HOST_MEMORY),
            )
            .unwrap()
        {
            break event;
        }
        assert!(Instant::now() < end);
        thread::yield_now();
    };
    assert_eq!(refused.sequence, None);
    assert!(matches!(
        refused.kind,
        KeepaliveEventKind::Rejected {
            error: Error::HOST_MEMORY
        }
    ));
    native
        .request("OPTIONS", URI, &[], &[], Duration::from_secs(1))
        .0
        .unwrap();
    let request = peer.requests.recv_timeout(Duration::from_secs(1)).unwrap();
    assert!(request.contains("\r\nCSeq: 2\r\n"), "{request}");
    assert!(!request.contains("\r\nSession: s\r\n"), "{request}");
}

#[test]
fn maintenance_waits_for_explicit_control_and_stops_after_teardown() {
    let (mut native, peer) = connected(Version::V1);
    let config = configuration(KeepaliveMethod::Options);
    for bad in [
        Keepalive {
            interval: Duration::ZERO,
            ..config.clone()
        },
        Keepalive {
            response_timeout: Duration::ZERO,
            ..config.clone()
        },
        Keepalive {
            interval: Duration::MAX,
            ..config.clone()
        },
    ] {
        assert!(native.configure_keepalive("s", Some(bad)).is_err());
    }
    native.configure_keepalive("s", Some(config)).unwrap();
    native
        .request(
            "TEARDOWN",
            URI,
            &[("Session", "s")],
            &[],
            Duration::from_secs(1),
        )
        .0
        .unwrap();
    // The native request matcher is occupied; maintenance cannot inject a request.
    thread::sleep(Duration::from_millis(15));
    assert!(native.maintain(|_| None).unwrap().is_none());
    receive(&mut native);
    let event = native.maintain(|_| None).unwrap().unwrap();
    assert!(matches!(event.kind, KeepaliveEventKind::SessionEnded));
    assert_eq!(peer.requests.try_iter().count(), 1);
}

/// Keepalives carry the connection's Digest answer from the start, counting
/// the adopted nonce, and a 401 to one is answered by sending it again.
#[test]
fn keepalives_answer_with_the_connections_digest_session() {
    use boundless_media::rtsp::Credential;
    use sha2::{Digest, Sha256};
    use std::collections::BTreeMap;
    use zeroize::Zeroizing;
    fn request(peer: &mut UnixStream) -> String {
        let mut bytes = Vec::new();
        while !bytes.ends_with(b"\r\n\r\n") {
            let mut byte = [0];
            peer.read_exact(&mut byte).unwrap();
            bytes.push(byte[0]);
        }
        String::from_utf8(bytes).unwrap()
    }
    let hash = |bytes: &[u8]| format!("{:x}", Sha256::digest(bytes));
    for (version, wire) in [(Version::V1, "1.0"), (Version::V2, "2.0")] {
        let (client, mut server) = UnixStream::pair().unwrap();
        server
            .set_read_timeout(Some(Duration::from_secs(1)))
            .unwrap();
        let mut native = Rtsp::from_stream(client.into(), URI, version, 4096).unwrap();
        let digest = || Credential::Digest {
            username: Zeroizing::new("user".into()),
            password: Zeroizing::new("frozen-password".into()),
        };
        // Only SETUP acquires an ordinary credential. Its challenge and the
        // keepalive challenge must each use their own saved exchange.
        let mut setup = Some(digest());
        native
            .configure_authentication_callback(
                Box::new(move || {
                    Ok(setup
                        .take()
                        .expect("second ordinary credential acquisition"))
                }),
                false,
                false,
            )
            .unwrap();
        let mut prepared = 0;
        native
            .request(
                "SETUP",
                URI,
                &[
                    ("Transport", "RTP/AVP/TCP;unicast;interleaved=0-1"),
                    ("Accept-Ranges", "npt"),
                ],
                &[],
                Duration::from_secs(1),
            )
            .0
            .unwrap();
        assert!(!request(&mut server).contains("Authorization"));
        server.write_all(format!("RTSP/{wire} 401 Unauthorized\r\nCSeq: 1\r\nWWW-Authenticate: Digest realm=\"camera\",nonce=\"nonce-one\",algorithm=SHA-256,qop=\"auth\"\r\n\r\n").as_bytes()).unwrap();
        let (result, challenged) = native.receive(Duration::from_secs(1));
        result.unwrap();
        assert_eq!(challenged.status, 401);
        assert_eq!(challenged.authentication.unwrap().answered_by, Some(2));
        // What the server receives, checked as the server checks it.
        let answered = |server: &mut UnixStream, nonce: &str, nc: &str| {
            let sent = request(server);
            let header = sent
                .lines()
                .find_map(|l| l.strip_prefix("Authorization: Digest "))
                .unwrap()
                .to_owned();
            let fields: BTreeMap<_, _> = header
                .split(',')
                .map(|field| {
                    let (key, value) = field.trim().split_once('=').unwrap();
                    (key.to_owned(), value.trim_matches('"').to_owned())
                })
                .collect();
            assert_eq!(fields["nonce"], nonce);
            assert_eq!(fields["nc"], nc);
            assert_eq!(fields["qop"], "auth");
            let method = sent.split(' ').next().unwrap();
            let response = |a2: &str| {
                hash(
                    format!(
                        "{}:{nonce}:{nc}:{}:auth:{}",
                        hash(b"user:camera:frozen-password"),
                        fields["cnonce"],
                        hash(a2.as_bytes())
                    )
                    .as_bytes(),
                )
            };
            assert_eq!(fields["response"], response(&format!("{method}:{URI}")));
            let sequence = sent
                .lines()
                .find_map(|l| l.strip_prefix("CSeq: "))
                .unwrap()
                .to_owned();
            let rspauth = response(&format!(":{URI}"));
            (sent, sequence, rspauth, fields["cnonce"].clone())
        };
        let (sent, sequence, rspauth, cnonce) = answered(&mut server, "nonce-one", "00000001");
        assert!(sent.starts_with("SETUP "));
        assert_eq!(sequence, "2");
        server.write_all(format!("RTSP/{wire} 200 OK\r\nCSeq: 2\r\nSession: s\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1\r\nAuthentication-Info: rspauth=\"{rspauth}\", qop=auth, cnonce=\"{cnonce}\", nc=00000001, nextnonce=\"nonce-two\"\r\n\r\n").as_bytes()).unwrap();
        let reply = receive(&mut native);
        assert_eq!(reply.status, 200);
        assert_eq!(reply.authentication.unwrap().server_proof, Some(true));
        native
            .configure_keepalive("s", Some(configuration(KeepaliveMethod::GetParameter)))
            .unwrap();
        let mut statuses = Vec::new();
        for (nonce, nc, reply) in [
            ("nonce-two", "00000001", "200 OK"),
            ("nonce-two", "00000002", "401 Unauthorized"),
            ("nonce-three", "00000001", "200 OK"),
        ] {
            // A cycle is due and written; the keepalive sent again after its
            // 401 is written by the same steps.
            let deadline = Instant::now() + Duration::from_secs(1);
            loop {
                let event = native
                    .maintain(|_| {
                        prepared += 1;
                        Some(Ok(digest()))
                    })
                    .unwrap();
                if matches!(event.map(|e| e.kind), Some(KeepaliveEventKind::Sent))
                    || (statuses.last() == Some(&401) && !native.maintenance_writing())
                {
                    break;
                }
                assert!(Instant::now() < deadline);
                thread::sleep(Duration::from_millis(1));
            }
            let (sent, sequence, _, _) = answered(&mut server, nonce, nc);
            assert!(sent.starts_with("GET_PARAMETER "));
            assert!(sent.contains("Session: s\r\n"));
            if reply.starts_with("401") {
                server.write_all(format!("RTSP/{wire} 401 Unauthorized\r\nCSeq: {sequence}\r\nWWW-Authenticate: Digest realm=\"camera\",nonce=\"nonce-three\",stale=true,algorithm=SHA-256,qop=\"auth\"\r\n\r\n").as_bytes()).unwrap();
            } else {
                server
                    .write_all(
                        format!("RTSP/{wire} {reply}\r\nCSeq: {sequence}\r\nSession: s\r\n\r\n")
                            .as_bytes(),
                    )
                    .unwrap();
            }
            let message = receive(&mut native);
            statuses.push(message.status);
            if let Some(event) = native.maintain(|_| None).unwrap() {
                assert!(matches!(
                    event.kind,
                    KeepaliveEventKind::Response { status: 200 }
                ));
            }
        }
        assert_eq!(statuses, [200, 401, 200]);
        assert_eq!(prepared, 2, "the 401 answer keeps the prepared credential");
        assert!(native.keepalive_status("s").unwrap().enabled);
    }
}
