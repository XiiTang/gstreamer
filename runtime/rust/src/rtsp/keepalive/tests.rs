use super::*;
use crate::rtsp::{Credential, TrackState, Version};
use sha2::{Digest, Sha256};
use std::{
    io::{Read, Write},
    os::unix::net::UnixStream,
};
use zeroize::Zeroizing;

const URI: &str = "rtsp://localhost/media";
const BUDGET: Duration = Duration::from_secs(30);

fn request(peer: &mut UnixStream) -> String {
    let mut bytes = Vec::new();
    while !bytes.ends_with(b"\r\n\r\n") {
        let mut byte = [0];
        peer.read_exact(&mut byte).unwrap();
        bytes.push(byte[0]);
    }
    String::from_utf8(bytes).unwrap()
}
fn sequence(request: &str) -> &str {
    request
        .lines()
        .find_map(|line| line.strip_prefix("CSeq: "))
        .unwrap()
}
fn reply(peer: &mut UnixStream, wire: &str, sequence: &str, extra: &str) {
    peer.write_all(
        format!("RTSP/{wire} 200 OK\r\nCSeq: {sequence}\r\nSession: s\r\n{extra}\r\n").as_bytes(),
    )
    .unwrap();
}
fn credential(name: &str) -> Credential {
    Credential::Digest {
        username: Zeroizing::new(name.into()),
        password: Zeroizing::new(format!("{name}-password")),
    }
}
struct Fixture {
    native: Rtsp,
    peer: UnixStream,
    clock: Arc<std::sync::Mutex<Instant>>,
    calls: Arc<std::sync::atomic::AtomicUsize>,
}
fn connected(version: Version, wire: &str) -> Fixture {
    connected_at(version, wire, 1)
}
fn connected_at(version: Version, wire: &str, initial: u32) -> Fixture {
    let (client, peer) = UnixStream::pair().unwrap();
    connected_pair(version, wire, initial, client, peer)
}
fn connected_pair(
    version: Version,
    wire: &str,
    initial: u32,
    client: UnixStream,
    peer: UnixStream,
) -> Fixture {
    let mut fixture = setup(version, wire, initial, client, peer);
    let observed = fixture.calls.clone();
    fixture
        .native
        .configure_authentication_callback(
            Box::new(move || {
                observed.fetch_add(1, Ordering::AcqRel);
                Ok(credential("ordinary"))
            }),
            false,
            false,
        )
        .unwrap();
    fixture
}
fn setup(
    version: Version,
    wire: &str,
    initial: u32,
    client: UnixStream,
    mut peer: UnixStream,
) -> Fixture {
    peer.set_read_timeout(Some(BUDGET)).unwrap();
    peer.set_write_timeout(Some(BUDGET)).unwrap();
    let mut native = Rtsp::from_stream_at(client.into(), URI, version, 4096, initial).unwrap();
    native
        .request(
            "SETUP",
            URI,
            &[
                ("Transport", "RTP/AVP/TCP;unicast;interleaved=0-1"),
                ("Accept-Ranges", "npt"),
            ],
            &[],
            BUDGET,
        )
        .0
        .unwrap();
    let sent = request(&mut peer);
    reply(
        &mut peer,
        wire,
        sequence(&sent),
        "Transport: RTP/AVP/TCP;unicast;interleaved=0-1;mode=\"PLAY\"\r\n",
    );
    native.receive(BUDGET).0.unwrap();
    let clock = Arc::new(std::sync::Mutex::new(Instant::now()));
    native.keepalives.clock = Some(clock.clone());
    let calls = Arc::new(std::sync::atomic::AtomicUsize::new(0));
    Fixture {
        native,
        peer,
        clock,
        calls,
    }
}
fn configuration() -> Keepalive {
    Keepalive {
        uri: URI.into(),
        method: KeepaliveMethod::GetParameter,
        interval: Duration::from_secs(1),
        response_timeout: Duration::from_secs(5),
    }
}
fn finish_write(native: &mut Rtsp, first: Option<KeepaliveEvent>) {
    if first.is_some_and(|event| matches!(event.kind, KeepaliveEventKind::Sent)) {
        return;
    }
    while native.maintenance_writing() {
        native.wait(BUDGET).unwrap();
        if let Some(event) = native
            .maintain(|_| panic!("an admitted exchange keeps its material"))
            .unwrap()
        {
            assert!(matches!(event.kind, KeepaliveEventKind::Sent));
        }
    }
}
fn check_digest(sent: &str, username: &str) {
    let header = sent
        .lines()
        .find_map(|line| line.strip_prefix("Authorization: Digest "))
        .unwrap();
    let fields: BTreeMap<_, _> = header
        .split(',')
        .map(|field| {
            let (key, value) = field.trim().split_once('=').unwrap();
            (key, value.trim_matches('"'))
        })
        .collect();
    assert_eq!(fields["username"], username);
    let hash = |value: &str| format!("{:x}", Sha256::digest(value.as_bytes()));
    let a1 = hash(&format!("{username}:camera:{username}-password"));
    let a2 = hash(&format!("GET_PARAMETER:{URI}"));
    let expected = hash(&format!(
        "{a1}:{}:{}:{}:auth:{a2}",
        fields["nonce"], fields["nc"], fields["cnonce"]
    ));
    assert_eq!(fields["response"], expected);
}

#[test]
fn pending_supply_keeps_reads_live_and_one_generation_through_challenge() {
    for (version, wire) in [(Version::V1, "1.0"), (Version::V2, "2.0")] {
        let Fixture {
            mut native,
            mut peer,
            clock,
            calls,
        } = connected(version, wire);
        native
            .configure_keepalive("s", Some(configuration()))
            .unwrap();
        *clock.lock().unwrap() += Duration::from_secs(1);
        let mut selected = None;
        for _ in 0..3 {
            let event = native
                .maintain(|due| {
                    if let Some(previous) = &selected {
                        assert_eq!(due, previous);
                    }
                    selected = Some(due.clone());
                    None
                })
                .unwrap();
            assert_eq!(
                calls.load(Ordering::Acquire),
                0,
                "pending maintenance cannot call the synchronous source"
            );
            assert!(event.is_none());
            assert!(native.maintenance_pending());
            assert!(!native.maintenance_writing());
            let status = native.keepalive_status("s").unwrap();
            assert_eq!(status.pending_sequence, None);
            assert!(!status.writing);
        }
        assert_eq!(calls.load(Ordering::Acquire), 0);
        let due = selected.unwrap();
        peer.write_all(&[b'$', 0, 0, 3, 1, 2, 3]).unwrap();
        let (result, message) = native.receive(BUDGET);
        result.unwrap();
        assert_eq!(message.kind, 5);
        peer.write_all(format!("OPTIONS {URI} RTSP/{wire}\r\nCSeq: 77\r\n\r\n").as_bytes())
            .unwrap();
        let (result, message) = native.receive(BUDGET);
        result.unwrap();
        assert_eq!(message.kind, 1);
        *clock.lock().unwrap() = due.deadline - Duration::from_millis(1);
        let mut supplies = 0;
        let first = native
            .maintain(|selected| {
                assert_eq!(selected, &due);
                supplies += 1;
                Some(Ok(credential("generation-one")))
            })
            .unwrap();
        finish_write(&mut native, first);
        let sent = request(&mut peer);
        assert!(!sent.contains("Authorization"));
        peer.write_all(format!("RTSP/{wire} 401 Unauthorized\r\nCSeq: {}\r\nWWW-Authenticate: Digest realm=\"camera\",nonce=\"one\",algorithm=SHA-256,qop=\"auth\"\r\n\r\n", sequence(&sent)).as_bytes()).unwrap();
        let (result, message) = native.receive(BUDGET);
        result.unwrap();
        assert_eq!(message.status, 401);
        while native.maintenance_writing() {
            native.wait(BUDGET).unwrap();
            native
                .maintain(|_| panic!("a challenge keeps its generation"))
                .unwrap();
        }
        let answered = request(&mut peer);
        check_digest(&answered, "generation-one");
        reply(&mut peer, wire, sequence(&answered), "");
        native.receive(BUDGET).0.unwrap();
        let event = native
            .maintain(|_| panic!("response event is drained first"))
            .unwrap()
            .unwrap();
        assert!(matches!(
            event.kind,
            KeepaliveEventKind::Response { status: 200 }
        ));
        assert_eq!(supplies, 1);
        assert_eq!(calls.load(Ordering::Acquire), 0);
        *clock.lock().unwrap() += Duration::from_secs(1);
        let first = native
            .maintain(|next| {
                assert_ne!(next, &due);
                assert!(!next.is_cancelled());
                Some(Ok(credential("generation-two")))
            })
            .unwrap();
        finish_write(&mut native, first);
        let sent = request(&mut peer);
        check_digest(&sent, "generation-two");
        reply(&mut peer, wire, sequence(&sent), "");
        native.receive(BUDGET).0.unwrap();
    }
}

#[test]
fn configuration_names_the_missing_session_and_the_pending_exchange() {
    for (version, wire) in [(Version::V1, "1.0"), (Version::V2, "2.0")] {
        let Fixture {
            mut native,
            mut peer,
            clock,
            ..
        } = connected(version, wire);
        let missing = native.configure_keepalive("missing", Some(configuration()));
        assert_eq!(
            missing.err(),
            Some(KeepaliveConfigurationError::SessionNotActive)
        );
        native
            .configure_keepalive("s", Some(configuration()))
            .unwrap();
        *clock.lock().unwrap() += Duration::from_secs(1);
        let started = native
            .maintain(|_| Some(Ok(credential("selected"))))
            .unwrap();
        finish_write(&mut native, started);
        let sent = request(&mut peer);
        assert!(sent.starts_with("GET_PARAMETER "));
        let pending = native.configure_keepalive("s", Some(configuration()));
        assert_eq!(
            pending.err(),
            Some(KeepaliveConfigurationError::ExchangePending)
        );
        native.configure_keepalive("s", None).unwrap();
        assert!(
            native
                .keepalive_status("s")
                .unwrap()
                .pending_sequence
                .is_some()
        );
        reply(&mut peer, wire, sequence(&sent), "");
        native.receive(BUDGET).0.unwrap();
        native
            .configure_keepalive("s", Some(configuration()))
            .unwrap();
        assert!(native.keepalive_status("s").unwrap().enabled);
    }
}

#[test]
fn selected_supply_obeys_cancellation_replacement_and_original_deadline() {
    for (version, wire) in [(Version::V1, "1.0"), (Version::V2, "2.0")] {
        for mode in [
            "cancel",
            "cancel_error",
            "disable",
            "expiry_wins",
            "replace",
            "pre_timeout",
            "ready_error",
            "admitted_timeout",
        ] {
            let Fixture {
                mut native,
                mut peer,
                clock,
                calls,
            } = connected(version, wire);
            let cancel = native
                .configure_keepalive("s", Some(configuration()))
                .unwrap()
                .unwrap();
            *clock.lock().unwrap() += Duration::from_secs(1);
            let mut due = None;
            native
                .maintain(|selected| {
                    due = Some(selected.clone());
                    None
                })
                .unwrap();
            let due = due.unwrap();
            assert!(!native.keepalive_dispatched());
            if mode == "replace" {
                native
                    .configure_keepalive("s", Some(configuration()))
                    .unwrap();
                assert!(due.is_cancelled());
                *clock.lock().unwrap() += Duration::from_secs(1);
                let first = native
                    .maintain(|next| {
                        assert_ne!(next, &due);
                        Some(Ok(credential("replacement")))
                    })
                    .unwrap();
                finish_write(&mut native, first);
                let sent = request(&mut peer);
                assert!(sent.starts_with("GET_PARAMETER "));
                reply(&mut peer, wire, sequence(&sent), "");
                native.receive(BUDGET).0.unwrap();
                continue;
            }
            if mode == "disable" {
                native.configure_keepalive("s", None).unwrap();
            }
            if mode == "pre_timeout" {
                *clock.lock().unwrap() = due.deadline;
            } else {
                *clock.lock().unwrap() = due.deadline - Duration::from_millis(1);
            }
            let event = native
                .maintain(|selected| {
                    assert_eq!(selected, &due);
                    if mode == "cancel" || mode == "cancel_error" {
                        cancel.cancel();
                    }
                    if mode == "expiry_wins" {
                        *clock.lock().unwrap() = due.deadline;
                    }
                    Some(
                        if matches!(mode, "ready_error" | "expiry_wins" | "cancel_error") {
                            Err(Error::AUTHENTICATION)
                        } else {
                            Ok(credential("ready"))
                        },
                    )
                })
                .unwrap();
            if mode == "admitted_timeout" {
                finish_write(&mut native, event);
                assert!(native.keepalive_dispatched());
                let sent = request(&mut peer);
                cancel.cancel();
                *clock.lock().unwrap() = due.deadline;
                let failure = native.maintain(|_| panic!("already admitted")).unwrap_err();
                assert_eq!(failure.error, Error::TIMEOUT);
                assert_eq!(failure.dispatch.sequence.to_string(), sequence(&sent));
                assert!(failure.dispatch.may_have_been_sent);
                assert_eq!(native.state("s", URI).unwrap(), Some(TrackState::Ready));
                continue;
            }
            if matches!(mode, "cancel" | "cancel_error" | "disable") {
                assert!(event.is_none());
            } else {
                let event = event.unwrap();
                assert_eq!(event.sequence, None);
                if matches!(mode, "pre_timeout" | "expiry_wins") {
                    assert!(
                        matches!(event.kind, KeepaliveEventKind::PreparationExpired { allowance }
                        if allowance == configuration().response_timeout)
                    );
                } else {
                    assert!(matches!(
                        event.kind,
                        KeepaliveEventKind::Rejected {
                            error: Error::AUTHENTICATION
                        }
                    ));
                }
            }
            assert!(due.is_cancelled());
            assert_eq!(native.state("s", URI).unwrap(), Some(TrackState::Ready));
            // A later real request, on the same native connection, is the
            // barrier proving no stale maintenance bytes or CSeq escaped.
            assert_eq!(calls.load(Ordering::Acquire), 0);
            native.request("OPTIONS", URI, &[], &[], BUDGET).0.unwrap();
            assert_eq!(calls.load(Ordering::Acquire), 1);
            let sent = request(&mut peer);
            assert!(sent.starts_with("OPTIONS "));
            assert_eq!(sequence(&sent), "2");
            reply(&mut peer, wire, sequence(&sent), "");
            native.receive(BUDGET).0.unwrap();
        }
    }
}

#[test]
fn last_cseq_preserves_the_challenge_and_stops_new_writes() {
    for mode in ["ordinary", "digest", "maintenance"] {
        let Fixture {
            mut native,
            mut peer,
            clock,
            ..
        } = connected_at(Version::V2, "2.0", 999_999_998);
        native.request("OPTIONS", URI, &[], &[], BUDGET).0.unwrap();
        let last = request(&mut peer);
        assert_eq!(sequence(&last), "999999999");
        if mode == "digest" {
            peer.write_all(b"RTSP/2.0 401 Unauthorized\r\nCSeq: 999999999\r\nWWW-Authenticate: Digest realm=\"camera\",nonce=\"one\",algorithm=SHA-256,qop=\"auth\"\r\n\r\n").unwrap();
            let (result, message) = native.receive(BUDGET);
            result.unwrap();
            assert_eq!(message.status, 401);
            assert!(
                message
                    .authentication
                    .is_none_or(|a| a.answered_by.is_none())
            );
        } else {
            reply(&mut peer, "2.0", sequence(&last), "");
            native.receive(BUDGET).0.unwrap();
            if mode == "ordinary" {
                assert!(!native.admits_request());
                for method in ["PLAY", "TEARDOWN"] {
                    let (result, dispatch) =
                        native.request(method, URI, &[("Session", "s")], &[], BUDGET);
                    assert_eq!(result, Err(Error::INVALID));
                    assert!(!dispatch.may_have_been_sent);
                }
                let (result, dispatch) = native.request("OPTIONS", URI, &[], &[], BUDGET);
                assert_eq!(result, Err(Error::INVALID));
                assert!(!dispatch.may_have_been_sent);
            } else {
                let _cycle = native
                    .configure_keepalive("s", Some(configuration()))
                    .unwrap();
                *clock.lock().unwrap() += Duration::from_secs(1);
                let event = native
                    .maintain(|_| Some(Ok(credential("scheduled"))))
                    .unwrap()
                    .unwrap();
                assert_eq!(event.sequence, None);
                assert!(matches!(
                    event.kind,
                    KeepaliveEventKind::Rejected {
                        error: Error::INVALID
                    }
                ));
            }
        }
        drop(native);
        let mut rest = Vec::new();
        peer.read_to_end(&mut rest).unwrap();
        assert!(rest.is_empty());
    }
}

#[test]
fn peer_teardown_leaves_the_partial_frame_on_its_original_deadline() {
    for retry in [false, true] {
        for wildcard in [false, true] {
            teardown_during_write(retry, wildcard);
        }
    }
}
fn teardown_during_write(retry: bool, wildcard: bool) {
    use std::os::fd::AsRawFd;
    let (client, peer) = UnixStream::pair().unwrap();
    let size: libc::c_int = 4096;
    // SAFETY: the stream remains open and size is a live socket option.
    assert_eq!(
        unsafe {
            libc::setsockopt(
                client.as_raw_fd(),
                libc::SOL_SOCKET,
                libc::SO_SNDBUF,
                (&raw const size).cast(),
                std::mem::size_of_val(&size) as libc::socklen_t,
            )
        },
        0
    );
    let Fixture {
        mut native,
        mut peer,
        clock,
        ..
    } = connected_pair(Version::V2, "2.0", 1, client, peer);
    let mut options = configuration();
    if !retry {
        options.uri = format!("{URI}/{}", "a".repeat(60000));
    }
    let timeout = options.response_timeout;
    let _cycle = native.configure_keepalive("s", Some(options)).unwrap();
    *clock.lock().unwrap() += Duration::from_secs(1);
    let scheduled = if retry {
        "u".repeat(32000)
    } else {
        "scheduled".to_owned()
    };
    let first = native
        .maintain(|_| Some(Ok(credential(&scheduled))))
        .unwrap();
    if retry {
        finish_write(&mut native, first);
        let sent = request(&mut peer);
        assert_eq!(sequence(&sent), "2");
        assert!(!sent.contains("Authorization"));
        *clock.lock().unwrap() += timeout / 4;
        peer.write_all(b"RTSP/2.0 401 Unauthorized\r\nCSeq: 2\r\nWWW-Authenticate: Digest realm=\"camera\",nonce=\"one\",algorithm=SHA-256,qop=\"auth\"\r\n\r\n").unwrap();
        let (result, challenge) = native.receive_step();
        assert!(result.unwrap());
        assert_eq!(challenge.authentication.unwrap().answered_by, Some(3));
        assert!(
            native
                .maintain(|_| panic!("already admitted"))
                .unwrap()
                .is_none()
        );
    } else {
        assert!(first.is_none());
    }
    assert!(native.maintenance_writing());
    let mut start = [0; 13];
    peer.read_exact(&mut start).unwrap();
    assert_eq!(&start, b"GET_PARAMETER");
    if retry {
        let mut prefix = [0; 256];
        peer.read_exact(&mut prefix).unwrap();
        let text = std::str::from_utf8(&prefix).unwrap();
        assert!(text.contains("CSeq: 3\r\n"));
        assert!(text.contains("Authorization: Digest"));
        *clock.lock().unwrap() += timeout / 4;
    } else {
        *clock.lock().unwrap() += timeout / 2;
    }
    peer.write_all(b"TEARDOWN RTSP://LOCALHOST/Media RTSP/2.0\r\nCSeq: 6\r\nSession: s\r\nTerminate-Reason: Session-Timeout\r\n\r\n").unwrap();
    let (result, other) = native.receive_step();
    assert!(result.unwrap());
    assert_eq!(other.termination, None);
    if wildcard {
        peer.write_all(
            b"TEARDOWN * RTSP/2.0\r\nCSeq: 7\r\nTerminate-Reason: Session-Timeout\r\n\r\n",
        )
        .unwrap();
    } else {
        peer.write_all(
            b"TEARDOWN RTSP://LOCALHOST/media RTSP/2.0\r\nCSeq: 7\r\nSession: s\r\n\r\n",
        )
        .unwrap();
    }
    let (result, end) = native.receive_step();
    assert!(result.unwrap());
    assert_eq!(end.termination, Some(if retry { 3 } else { 2 }));
    assert!(native.maintenance_writing());
    assert!(!native.keepalive_dispatched());
    *clock.lock().unwrap() += timeout / 2;
    let failure = native.maintain(|_| panic!("retired")).unwrap_err();
    assert_eq!(failure.error, Error::TIMEOUT);
    assert!(failure.session.is_none());
    assert!(!native.maintenance_writing());
    assert!(native.request("OPTIONS", URI, &[], &[], BUDGET).0.is_err());
}

#[test]
fn peer_retirement_cancels_a_staged_digest_keepalive() {
    for deferred in [false, true] {
        let Fixture {
            mut native,
            mut peer,
            clock,
            ..
        } = connected(Version::V2, "2.0");
        let _cycle = native
            .configure_keepalive("s", Some(configuration()))
            .unwrap();
        *clock.lock().unwrap() += Duration::from_secs(1);
        let first = native
            .maintain(|_| Some(Ok(credential("scheduled"))))
            .unwrap();
        finish_write(&mut native, first);
        assert_eq!(sequence(&request(&mut peer)), "2");
        if deferred {
            assert!(
                native
                    .respond_begin(200, "OK", &[("CSeq", "5")], &[])
                    .unwrap()
            );
        }
        peer.write_all(b"RTSP/2.0 401 Unauthorized\r\nCSeq: 2\r\nWWW-Authenticate: Digest realm=\"camera\",nonce=\"one\",algorithm=SHA-256,qop=\"auth\"\r\n\r\n").unwrap();
        let (result, challenge) = native.receive_step();
        assert!(result.unwrap());
        assert_eq!(challenge.authentication.unwrap().answered_by, Some(3));
        if deferred {
            assert!(!native.maintenance_writing());
            while !native.write_step().0.unwrap() {
                native.wait(BUDGET).unwrap();
            }
            assert_eq!(sequence(&request(&mut peer)), "5");
            native.maintain(|_| panic!("already admitted")).unwrap();
        }
        assert!(native.maintenance_writing());
        peer.write_all(
            b"TEARDOWN rtsp://localhost/media RTSP/2.0\r\nCSeq: 7\r\nSession: s\r\n\r\n",
        )
        .unwrap();
        let (result, end) = native.receive_step();
        assert!(result.unwrap());
        assert_eq!(end.termination, Some(3));
        assert!(!native.maintenance_writing());
        assert!(!native.maintenance_pending());
        native.maintain(|_| panic!("retired")).unwrap();
        native
            .respond(200, "OK", &[("CSeq", "7")], &[], BUDGET)
            .unwrap();
        assert_eq!(sequence(&request(&mut peer)), "7");
        native.request("OPTIONS", URI, &[], &[], BUDGET).0.unwrap();
        let options = request(&mut peer);
        assert_eq!(sequence(&options), "3");
        let auth = options
            .lines()
            .find_map(|line| line.strip_prefix("Authorization: Digest "))
            .unwrap();
        assert!(auth.contains("nonce=\"one\"") && auth.contains("nc=00000001"));
    }
}

impl Fixture {
    fn plain(version: Version, wire: &str) -> Self {
        let (client, peer) = UnixStream::pair().unwrap();
        setup(version, wire, 1, client, peer)
    }
    fn advance(&self, millis: u64) {
        *self.clock.lock().unwrap() += Duration::from_millis(millis);
    }
    fn start(&mut self, method: KeepaliveMethod, timeout: u64) -> KeepaliveCancellation {
        let config = Keepalive {
            method,
            interval: Duration::from_millis(10),
            response_timeout: Duration::from_millis(timeout),
            ..configuration()
        };
        assert!(
            self.native
                .configure_keepalive("missing", Some(config.clone()))
                .is_err()
        );
        let cancel = self
            .native
            .configure_keepalive("s", Some(config))
            .unwrap()
            .unwrap();
        self.advance(10);
        let end = Instant::now() + BUDGET;
        let sent = loop {
            if let Some(event) = self.native.maintain(|_| None).unwrap() {
                break event;
            }
            assert!(self.native.maintenance_writing());
            self.native
                .wait(end.checked_duration_since(Instant::now()).unwrap())
                .unwrap();
        };
        assert!(matches!(sent.kind, KeepaliveEventKind::Sent));
        assert_eq!(sent.session, "s");
        assert_eq!(sent.sequence, Some(2));
        let head = request(&mut self.peer);
        assert!(head.starts_with(&format!("{} ", method.name())));
        assert!(head.contains("Session: s\r\n"));
        assert_eq!(sequence(&head), "2");
        cancel
    }
    fn pending(&mut self) {
        assert!(self.native.maintain(|_| None).unwrap().is_none());
        let state = self.native.keepalive_status("s").unwrap();
        assert_eq!(state.pending_sequence, Some(2));
        assert!(!state.writing);
    }
    fn response(&mut self, wire: &str, code: i32) {
        self.peer
            .write_all(
                format!("RTSP/{wire} {code} Fixture\r\nCSeq: 2\r\nSession: s\r\n\r\n").as_bytes(),
            )
            .unwrap();
        self.native.receive(BUDGET).0.unwrap();
        let event = self.native.take_maintenance_response().unwrap();
        assert_eq!(event.session, "s");
        assert_eq!(event.sequence, Some(2));
        assert!(matches!(event.kind, KeepaliveEventKind::Response { status } if status == code));
        assert!(self.native.take_maintenance_response().is_none());
    }
    fn explicit_only(&mut self, wire: &str) {
        self.advance(10);
        assert!(self.native.maintain(|_| None).unwrap().is_none());
        assert!(!self.native.maintenance_pending());
        assert!(self.native.keepalive_status("s").is_none());
        self.native
            .request("OPTIONS", URI, &[("Session", "s")], &[], BUDGET)
            .0
            .unwrap();
        let head = request(&mut self.peer);
        assert!(head.starts_with("OPTIONS "));
        assert_eq!(sequence(&head), "3");
        reply(&mut self.peer, wire, "3", "");
        self.native.receive(BUDGET).0.unwrap();
    }
}

#[test]
fn both_versions_keepalive_is_explicit_cancellable_and_uses_the_same_session() {
    for (version, wire) in [(Version::V1, "1.0"), (Version::V2, "2.0")] {
        for method in [KeepaliveMethod::Options, KeepaliveMethod::GetParameter] {
            let mut fixture = Fixture::plain(version, wire);
            fixture.advance(10);
            assert!(fixture.native.maintain(|_| None).unwrap().is_none());
            assert!(fixture.native.keepalive_status("s").is_none());
            let cancel = fixture.start(method, 150);
            fixture.response(wire, 200);
            assert!(fixture.native.keepalive_status("s").unwrap().enabled);
            cancel.cancel();
            fixture.explicit_only(wire);
        }
    }
}

#[test]
fn negative_keepalive_stops_its_cycle_without_replaying_or_closing_the_connection() {
    let mut fixture = Fixture::plain(Version::V2, "2.0");
    fixture.start(KeepaliveMethod::GetParameter, 150);
    fixture.advance(80);
    fixture.pending();
    fixture.response("2.0", 455);
    fixture.explicit_only("2.0");
}

#[test]
fn cancelling_an_inflight_cycle_retains_its_response_deadline_and_the_confirmed_state() {
    let mut fixture = Fixture::plain(Version::V1, "1.0");
    let cancel = fixture.start(KeepaliveMethod::Options, 30);
    fixture.advance(10);
    assert!(!cancel.cancelled());
    cancel.cancel();
    assert!(cancel.cancelled());
    fixture.advance(19);
    fixture.pending();
    fixture.advance(1);
    let failure = fixture.native.maintain(|_| None).unwrap_err();
    assert_eq!(failure.error, Error::TIMEOUT);
    assert!(failure.dispatch.may_have_been_sent);
    assert_eq!(failure.dispatch.sequence, 2);
    assert_eq!(
        fixture.native.state("s", URI).unwrap(),
        Some(TrackState::Ready)
    );
    drop(fixture.native);
    assert_eq!(fixture.peer.read(&mut [0]).unwrap(), 0);
}
