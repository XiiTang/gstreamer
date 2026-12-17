#![cfg(unix)]
use boundless_media::{
    Error,
    rtsp::{Rtsp, TrackState, Version},
};
use std::{
    io::{Read, Write},
    os::unix::net::UnixStream,
    time::Duration,
};
const ROOT: &str = "rtsp://localhost/media";
const TRACK: &str = "rtsp://localhost/media/video";
const OTHER: &str = "rtsp://localhost/media/audio";
const ID: &str = "session1";
const TCP: &str = "RTP/AVP/TCP;unicast;interleaved=0-1";
const UDP: &str = r#"RTP/AVP/UDP;unicast;dest_addr=":8000"/":8001""#;
const LIMIT: Duration = Duration::from_secs(5);
struct Peer {
    client: Rtsp,
    server: UnixStream,
    wire: &'static str,
    sequence: u32,
}
impl Peer {
    fn new(version: Version) -> Self {
        let (client, server) = UnixStream::pair().unwrap();
        server.set_read_timeout(Some(LIMIT)).unwrap();
        Self {
            client: Rtsp::from_stream(client.into(), ROOT, version, 4096).unwrap(),
            server,
            wire: match version {
                Version::V1 => "1.0",
                Version::V2 => "2.0",
            },
            sequence: 0,
        }
    }
    fn exchange(
        &mut self,
        method: &str,
        uri: &str,
        headers: &[(&str, &str)],
        reply: &str,
    ) -> Result<(), Error> {
        self.client
            .request(method, uri, headers, &[], LIMIT)
            .0
            .unwrap();
        self.sequence += 1;
        let mut bytes = vec![];
        while !bytes.ends_with(b"\r\n\r\n") {
            let mut byte = [0];
            self.server.read_exact(&mut byte).unwrap();
            bytes.push(byte[0]);
        }
        let sent = String::from_utf8(bytes).unwrap();
        assert!(sent.starts_with(&format!("{method} {uri} ")));
        assert!(sent.contains(&format!("CSeq: {}\r\n", self.sequence)));
        for (key, value) in headers {
            assert!(sent.contains(&format!("{key}: {value}\r\n")), "{sent}");
        }
        write!(
            self.server,
            "RTSP/{} 200 OK\r\nCSeq: {}\r\n{reply}\r\n",
            self.wire, self.sequence
        )
        .unwrap();
        self.client.receive(LIMIT).0
    }
    fn setup(
        &mut self,
        uri: &str,
        session: Option<&str>,
        offer: &str,
        id: &str,
        selected: &str,
    ) -> Result<(), Error> {
        let mut fields = vec![("Transport", offer)];
        if self.wire == "2.0" {
            fields.push(("Accept-Ranges", "npt"))
        }
        if let Some(id) = session {
            fields.push(("Session", id))
        }
        self.exchange("SETUP",uri,&fields,&format!("Session: {id}\r\nAccept-Ranges: npt\r\nMedia-Properties: Random-Access\r\nTransport: {selected}\r\n"))
    }
    fn state(&mut self, uri: &str) -> Option<TrackState> {
        self.client.state(ID, uri).unwrap()
    }
}
#[test]
fn record_setup_accepts_an_omitted_mode_but_rejects_explicit_play() {
    let offer = format!("{TCP};mode=record");
    let mut peer = Peer::new(Version::V1);
    peer.setup(TRACK, None, &offer, ID, TCP).unwrap();
    assert_eq!(peer.state(TRACK), Some(TrackState::Ready));

    let mut peer = Peer::new(Version::V1);
    let play = format!("{TCP};mode=play");
    assert!(peer.setup(TRACK, None, &offer, ID, &play).is_err());
    assert_eq!(peer.state(TRACK), None);
}

#[test]
fn setup_requires_one_complete_offer_before_installation() {
    for version in [Version::V1, Version::V2] {
        let mut p = Peer::new(version);
        assert!(
            p.client
                .request("SETUP", TRACK, &[("Accept-Ranges", "npt")], &[], LIMIT)
                .0
                .is_err()
        );
        if p.wire == "2.0" {
            assert!(
                p.client
                    .request("SETUP", TRACK, &[("Transport", TCP)], &[], LIMIT)
                    .0
                    .is_err()
            );
        }
        let id = "camera$1";
        let session = [("Session", id)];
        p.setup(TRACK, None, TCP, id, TCP).unwrap();
        assert_eq!(p.client.state(id, TRACK).unwrap(), Some(TrackState::Ready));
        p.exchange("PLAY", ROOT, &session, "Session: camera$1\r\n")
            .unwrap();
        assert_eq!(
            p.client.state(id, TRACK).unwrap(),
            Some(TrackState::Playing)
        );
        p.exchange("TEARDOWN", ROOT, &session, "").unwrap();
        assert_eq!(p.client.state(id, TRACK).unwrap(), None);
        assert!(
            p.client
                .request("PLAY", ROOT, &session, &[], LIMIT)
                .0
                .is_err()
        );
    }
    for unsupported in [
        r#"RTP/AVP/TCP;unicast;dest_addr=":9"/":9";setup=active;connection=new"#,
        "X-CAMERA;unicast",
        r#"RTP/AVP;unicast;x-note="a\"b""#,
    ] {
        let mut peer = Peer::new(Version::V2);
        let alternatives = format!("{unsupported}, {TCP}");
        peer.setup(TRACK, None, &alternatives, ID, TCP).unwrap();
        assert_eq!(peer.state(TRACK), Some(TrackState::Ready));
    }
    for (offer, selection) in [
        (TCP, UDP),
        (UDP, "RTP/AVP/UDP;unicast;dest_addr=\":8000\";rtcp-mux"),
        (r#"RTP/AVP/TCP;unicast;dest_addr=":9"/":9""#, TCP),
    ] {
        for existing in [false, true] {
            let mut p = Peer::new(Version::V2);
            if existing {
                p.setup(TRACK, None, TCP, ID, TCP).unwrap();
            }
            assert!(
                p.setup(TRACK, existing.then_some(ID), offer, ID, selection)
                    .is_err()
            );
            assert_eq!(
                p.client.transport(ID, TRACK).unwrap().map(|t| t.generation),
                existing.then_some(1)
            );
        }
    }
    let mut p = Peer::new(Version::V2);
    p.setup(
        TRACK,
        None,
        &format!("{UDP}, {TCP}"),
        ID,
        "RTP/AVP/TCP;unicast;interleaved = 4-5",
    )
    .unwrap();
    assert_eq!(
        p.client.transport(ID, TRACK).unwrap().unwrap().interleaved,
        Some((4, Some(5)))
    );
    p.setup(
        TRACK,
        Some(ID),
        UDP,
        ID,
        r#"RTP/AVP/UDP;unicast;dest_addr = ":8000" / ":8001";ssrc = 00000016 / 00000017"#,
    )
    .unwrap();
    assert_eq!(
        p.client.transport(ID, TRACK).unwrap().unwrap().ssrcs,
        [22, 23]
    );
}
#[test]
fn setup_accepts_padded_timeout_and_rejects_overflow() {
    let mut p = Peer::new(Version::V2);
    p.setup(
        TRACK,
        None,
        TCP,
        &format!("{ID};timeout=00000000000000000060"),
        TCP,
    )
    .unwrap();
    let info = p.client.session_info(ID).unwrap().unwrap();
    assert!(info.timeout_explicit);
    assert_eq!(info.timeout_seconds, 60);
    assert_eq!(p.state(TRACK), Some(TrackState::Ready));

    let mut p = Peer::new(Version::V2);
    assert!(
        p.setup(
            TRACK,
            None,
            TCP,
            &format!("{ID};timeout=18446744073709551616"),
            TCP
        )
        .is_err()
    );
    assert_eq!(p.state(TRACK), None);
}

#[test]
fn setup_requires_a_session_id_the_client_can_send() {
    let mut p = Peer::new(Version::V2);
    let id = "x".repeat(257);
    assert!(p.setup(TRACK, None, TCP, &id, TCP).is_err());
    assert!(p.client.session_binding(&id).unwrap().is_none());
}

#[test]
fn setup_keeps_independent_sessions() {
    let mut p = Peer::new(Version::V2);
    p.setup(TRACK, None, TCP, ID, TCP).unwrap();
    assert!(p.setup(TRACK, None, TCP, ID, TCP).is_err());
    assert_eq!(
        p.client.transport(ID, TRACK).unwrap().unwrap().generation,
        1
    );
}
#[test]
fn successful_session_operations_require_the_echo() {
    for method in ["PLAY", "PAUSE", "GET_PARAMETER", "SET_PARAMETER", "OPTIONS"] {
        let mut p = Peer::new(Version::V2);
        let fields = [("Session", ID)];
        p.setup(TRACK, None, TCP, ID, TCP).unwrap();
        if method == "PAUSE" {
            p.exchange("PLAY", TRACK, &fields, "Session: session1\r\n")
                .unwrap();
        }
        let before = p.state(TRACK);
        assert!(p.exchange(method, TRACK, &fields, "").is_err());
        assert_eq!(p.state(TRACK), before);
    }
}
#[test]
fn aggregate_controls_and_track_removal_follow_confirmed_scope() {
    for bind in [false, true] {
        for echo in [false, true] {
            let mut p = Peer::new(Version::V2);
            let fields = [("Session", ID)];
            let session = "Session: session1\r\n";
            p.setup(TRACK, None, TCP, ID, TCP).unwrap();
            p.setup(
                OTHER,
                Some(ID),
                TCP,
                ID,
                "RTP/AVP/TCP;unicast;interleaved=2-3",
            )
            .unwrap();
            let root = if bind { "rtsp://localhost/all" } else { ROOT };
            if bind {
                let binding = p.client.session_binding(ID).unwrap().unwrap();
                p.client
                    .bind_aggregate(ID, root, &binding.generation)
                    .unwrap();
            }
            assert!(
                p.client
                    .request("PLAY", TRACK, &fields, &[], LIMIT)
                    .0
                    .is_err()
            );
            p.exchange("PLAY", root, &fields, session).unwrap();
            for uri in [TRACK, OTHER] {
                assert_eq!(p.state(uri), Some(TrackState::Playing));
            }
            for method in ["PAUSE", "TEARDOWN"] {
                assert!(
                    p.client
                        .request(method, TRACK, &fields, &[], LIMIT)
                        .0
                        .is_err()
                );
            }
            p.exchange("PAUSE", root, &fields, session).unwrap();
            p.exchange("TEARDOWN", TRACK, &fields, if echo { session } else { "" })
                .unwrap();
            assert_eq!(p.state(TRACK), None);
            assert_eq!(p.state(OTHER), echo.then_some(TrackState::Ready));
            if echo {
                p.exchange("TEARDOWN", root, &fields, session).unwrap();
                assert_eq!(p.state(OTHER), None);
            }
        }
    }
}
