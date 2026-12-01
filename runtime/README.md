# Boundless native media integration

## Runtime native readiness (#42)

The Boundless-written runtime transfers one `GstRuntimeNotify` registration at
association/session construction, including failed construction. Its callback
must not block, panic or re-enter the native owner. Callbacks run on native
DTLS caller/timeout threads and RTP streaming, message-posting and stop threads.
Read predicates before waiting, using a retained/coalescing permit supplied by
the caller. Native DTLS/RTCP clocks continue scheduling their own output.
Appsrc need-data (min-percent=100) announces capacity changes; appsink sample/EOS
announces output. The bus handler latches the first error domain and code,
counts later errors and releases the messages before notifying. It offers the
first fact once to the existing diagnostic owner. The handler also releases
non-error messages, including RTCP
SDES updates and NULL-state messages. This keeps retention bounded while
connected and breaks message/source/pipeline/bus cycles on free. Unlike
upstream's normal NULL bus flush, our handler must consume shutdown messages
while retaining cleanup errors. DTLS output accepts a non-consuming NULL-buffer
length query; Rust allocates only for a known packet, at its exact size.

Stop joins native callbacks, detaches the bus/app callback tables and waits for
their destroy notifications before destroying registration data and native
objects, also on failed construction or NULL. DTLS uses its existing
stop_and_join fence before disconnecting key/send hooks. A stored Rust permit
retains no native pointer. [PATCHES.md](../PATCHES.md#runtime-native-readiness-42)
records the reason and comparison with upstream GStreamer wait/error/close
behavior. No upstream engine or native timer changes are required.

Regression paths: `tests/rtp_wake.c` (six real sample/EOS, capacity, active-error
and pending-wake stop cases), `tests/rtp_bus.c` (64 real changing RTCP SDES
updates, no queued bus messages through close, pipeline weak finalization after
free; both retention and finalization fail on be349d8b), `tests/dtls_timeout.c` (timer/fence, length-query
and short-buffer), and Rust's
`empty_output_allocates_nothing_and_a_stored_wake_delivers_the_exact_flight`.
Run `tests/full_native.py`, `tests/build_rtp_stop.py` and the DTLS native suite
against the matching artifact, plus the safe Rust runtime suite. Boundless
checks idle native-entry counts under a driven clock, then real output,
independent DTLS retransmission and RTP/RTSP peer paths. Record actual
revision/platform/results; this documentation does not claim unrun platforms.

This fork keeps GStreamer's media engines and native state behind Boundless's
execution-owned network and resource boundary. The Runtime adapter and packaging
are separate acceptance gates; the tests here are native-library evidence.

## Functional RTP repair and reordering fixtures

The ordinary native artifact additionally exports
`gst_runtime_rtp_session_new_with_test_faststart`; Rust exposes
`Session::new_with_test_faststart` only with `test-support`. It requires reordering
and applies the existing jitterbuffer fast-start property before PLAYING. Use
it explicitly for functional fixtures whose declared playout window is outside
their subject: the complete phase has one 60 s hang bound inside a 900 s window.
The source task rechecks the existing fast-start eligibility after serialized
setup drains, using the original DEADLINE timer and wakeup. This fixes the missed
enabled-N-packet transition; it removes the otherwise full-window startup delay.
The native missing-packet window, RTX mapping, late-drop policy and normal
construction remain unchanged.

`tests/rtp_feedback.c` observes A before offering C, routes actual native NACK and
RTX, and positively requires repaired B and ordered output. Progress waits use
the construction-time notify callback and a retained condition predicate.
[The patch record](../PATCHES.md#functional-rtp-repair-fixture-startup-403-348)
compares upstream startup/latency behavior and records the failure path. This
fixture does not prove default startup delay, a 200/300 ms expiry or retry counts.

`tests/rtp_faststart.c` forces the startup interleaving: source CAPS stays held
while A's original sink chain completes successfully with SEGMENT queued. After
releasing CAPS, it requires exact A before any C, with one absolute phase bound
and native notify/condition predicates. Against the engine without the source
recheck, the same constructor/window/gates reproduce the missing first output.
The patch record compares current upstream main, preserves its timer/stop/error
owners and records why this is an enabled-feature defect rather than the normal
latency fallback. No production hook or serialized-query barrier is added.

## DTLS-SRTP

- `gst_dtls_connection_set_srtp_profiles` selects only the declared profiles,
  before the first handshake. Each connection permits one handshake. A new
  connection is required for a new security session.
- The runtime's agent context sets `SSL_OP_NO_RENEGOTIATION`, so a peer's
  renegotiation request is refused with a `no_renegotiation` alert. Keys are
  exported once; a completed rehandshake would leave this side on the first
  SRTP keys while the peer moves to new ones (RFC 5764 section 5.2). A peer may
  end the association when refused; an OpenSSL peer does, with a fatal
  `handshake_failure`, which reaches the runtime's first-failure slot.
- `gst_dtls_connection_set_failure_callback` accepts one non-NULL callback only
  before start/stop, under the connection lock. It refuses replacement without
  touching the original callback or the caller's data. Each originating failure
  calls it under that lock before the failure is observable; it must not re-enter
  the connection. Its data is borrowed through `stop_and_join`.
- `gst_runtime_dtls_failure` reads the runtime's first domain/code and copies up
  to capacity message bytes (not NUL-terminated). The domain is an immortal GLib
  quark string; capacity zero still returns the fact. Runtime codes distinguish
  output pressure, invalid output/keys, application data, close, start and process.
  The first failure survives later consequences; free joins callbacks before
  releasing the slot and its callback data. `gst_runtime_dtls_quiesce` runs the
  same callback fence without freeing, so a failure recorded by a callback
  during the join is still readable before free. Rust `Association::quiesce`
  consumes the association into `Quiesced`, which can only read that final
  failure and free; it sends no close-notify.
- Supported profiles: AES128_CM_SHA1_80 (30 bytes), AEAD_AES_128_GCM (28 bytes),
  AEAD_AES_256_GCM (44 bytes). Exporter layout is client key, server key, client
  salt, server salt. Native encoder/decoder key signals include the actual length.
- A positive peer certificate decision is required before exporting keys.
  `dtlsdec::accept-peer-certificate` defaults to rejection. The Runtime must
  install the verification decision from its frozen identity policy; observing
  `peer-pem` is insufficient.
- Temporary exporter material and retained key buffers are cleansed. Native
  decoder/encoder key logging is removed. General object/caps diagnostics still
  require the production adapter to keep key-bearing objects private.
- Timer registrations hold weak references and are replaced/cancelled explicitly.
  Stopping or releasing an incomplete handshake does not retain the connection
  until the next timer expiration and sends no close-notify.

`tests/build_dtls.py` takes explicit native dependency/configuration paths and
builds both the complete DTLS plugin and `tests/dtls_interop.c`. The latter uses
an independent OpenSSL DTLS server over isolated loopback UDP. It checks exact
exporter bytes, fresh key material, trust rejection, missing verification,
non-overlapping profile offers, restart rejection and 64 pending-timer lifetimes.
No test key is logged or saved to disk. This build helper is for native tests;
it is not the product's dependency discovery or packaging policy.

## Controlled RTSP and RTP payloads

`gst_rtsp_runtime_client_*` owns explicit RTSP 1.0/2.0 request and session/track
state on a supplied connected stream. It never resolves or connects a target,
selects a fallback version, follows a redirect, retries authentication or sends
TEARDOWN during release. Responses preserve native parsed fields and exact wire
bytes. Partial-message cancellation is interruptible. A track's state changes
only on a response; a connection that ends leaves it as its last response confirmed.
The opaque `gstruntimeapi` ABI and `rust` crate give the Runtime an exclusive
movable owner and a separately shareable cancellation handle.

The shared RTP Session uses `gstruntimepayload` helpers to transform encoded
H264/H265/JPEG/Opus/MPEG4-GENERIC AAC/PCMA/PCMU frames and raw RTP through its
bounded appsrc/appsink ports. The Rust `payload` module supplies Configuration,
Format and Frame; the exclusive `rtp::Session` owns admission, reads and stop.
There is no encoder, decoder, player or arbitrary pipeline expression. RFC 2435 JPEG requires standard
Huffman tables and its representable single scan; other input is rejected before
output instead of silently changing decoded pixels.

`build_native.py` selects only app, rtp, rtpmanager, srtp and dtls plugins into a
private gst-full shared artifact. Filesystem registry/plugin scanning, pipeline
parsing and native debug dumps are disabled. Native dependencies must still be
bundled and relocated by platform packaging; the gst-full artifact alone is not
a self-contained distribution.

The build takes GLib, libffi, PCRE2 and proxy-libintl from this commit's hashed
Meson wraps, compiling them into gst-full instead of loading developer-installed
base libraries. macOS compilation targets 13.0. OpenSSL and the pinned libSRTP
artifact are explicit private prefixes; platform packaging verifies their actual
architecture and minimum OS before relocating and signing the complete closure.
macOS builds reject unguarded calls to APIs newer than that deployment target.
The GLib wrap patch checks the annotated `pipe2` declaration: a newer SDK's
linkable symbol must not enable calls unavailable on the deployment OS.

`tests/full_native.py` links the actual private artifact and tests RTSP, all seven
payload formats, raw RTP, backpressure and joined stop. FFmpeg independently
encodes the fixtures and decodes the Session's recovered H264/H265/JPEG for exact pixel checks.
Optimized JPEG tables are a negative test. `BOUNDLESS_MEDIA_PREFIX=<private-prefix>
cargo test --manifest-path runtime/rust/Cargo.toml` checks the safe owner ABI,
repeated extension headers, binary bodies and cancellation with raw evidence.

These checks do not claim Runtime media transport, SRTP persistence, complete
RTP/RTCP session behavior or platform packaging acceptance.

## Shared RTP session and SRTP state

`gstruntimertpsession` wraps the native `rtpsession` engine on bounded appsrc/
appsink ports. It preserves raw RTP fields, checks declared outbound SSRC/PT,
exposes native source statistics, and emits RTCP reports only when enabled.
Nonblocking admission lets one Runtime actor continue draining all output ports
while a native input queue is full. Stop joins native tasks without injecting EOS
or BYE. Direct RTP and RTSP tracks use this same owner. Feedback/RTX and Runtime
transport integration have separate acceptance gates.

`gstruntimesrtpapi` and `rust::srtp` own the complete versioned libSRTP state.
`native-lock.json` pins the patched library; `build_native.py --srtp-prefix ...`
checks its committed source and artifact hashes before building. Every Runtime
packet must commit encrypted state before sending ciphertext or delivering
verified plaintext. Native/Rust tests do not replace Runtime crash/lease tests.

Session maintenance observations: the native RTSP client parses the response-only
Session timeout parameter (default 60 seconds) without narrowing its integer
value. Requests cannot send timeout parameters. The session view exposes the
negotiated value, whether it was explicit, and age of the last confirmed control
response. These observations do not imply server expiry: RTCP can also provide
liveness, and a local timer neither closes the track nor sends a keepalive.
OPTIONS/GET_PARAMETER remain explicit requests with the selected Session ID.
Validation covers both versions, zero and u64 maximum, missing/default values,
overflow, duplicate/invalid parameters and no implicit requests.

SDP media selection is validated natively against the already negotiated track:
resolved control URI (including single-media session inheritance), RTP profile and
optional lower transport, media direction, payload/clock, codec framing, and the
declared feedback/RTX `apt` mapping. Selection owns immutable caps. RTP session
construction copies them into the receive mapping and outgoing caps negotiation;
callers cannot submit arbitrary caps or pipeline strings. Opus sender hints are
not treated as receive compatibility limits. H264 supports packetization mode 1,
H265 supports no DON fields, and MPEG4-GENERIC supports the declared AAC-hbr AU
header layout and matching AudioSpecificConfig. Other SDP fields remain available
in the original parsed description; this does not claim encoder constraints are
validated against every future encoded frame. `sdp_selection.c` covers acceptance
and rejection and `payload.c` binds all seven actual payload round trips through
SDP, with independent FFmpeg pixel checks. RFC 7826 Appendix D and RFC 7587 define
the inherited control/direction and Opus hint interpretation respectively.

Explicit periodic RTSP maintenance is owned by the Rust native adapter on the
same serialized client. Configure one OPTIONS or GET_PARAMETER cycle per session,
with a positive interval, preparation/write/response deadline and URI. The adapter
does not derive an interval from the remote Session timeout. The host polls
`maintain(prepare)` and `receive_step`. For callback authentication, the short
nonblocking supplier receives a `KeepaliveDue`: `None` keeps preparation pending,
`Some(Ok(credential))` supplies this exchange, and `Some(Err(error))` rejects it.
Fixed and unauthenticated clients never call the supplier (`maintain(|_| None)`).
The selected descriptor compares the existing cancellation allocation and
scheduled instant; replacement and successive cycles cannot consume one another's
material. Its original absolute deadline starts at first eligible due selection,
before preparation, and continues through writer waits and a Digest challenge.
The host defers ordinary requests while `maintenance_pending`; preparation holds
no native writer, CSeq or `maintenance_writing`, so reads, media and otherwise
admissible responses continue. Cancellation at the final configuration/cycle
check before native admission sends nothing; admission-first retains the actual
write/response cleanup and deadline. Pre-dispatch expiry emits one Rejected
TIMEOUT with no CSeq or connection invalidation. An admitted timeout preserves
actual dispatch uncertainty and cancels the control owner. A negative response
ends the cycle without retry/fallback. Original responses use the ordinary
message path. The cancellation handle stops future cycles while an already
dispatched request retains its deadline; this also covers an abandoned
configuration handoff. Local timer passage never asserts remote session expiry.

## Ending an RTP session's input (Boundless #453)

`end_input(port)` ends one input port: what that port already accepted keeps
flowing through `rtpsession`, the jitterbuffer and any decoder, followed by
end-of-stream. `output_ended(port)` is true once that EOS reached the output
port's appsink and every sample before it was read. A Runtime whose receive
socket fails ends the receive port, reads it until `output_ended`, and only
then reports the failure. The jitterbuffer still releases a packet waiting for
its first deadline at that deadline, so the drain takes at most the declared
latency. Regression: `runtime/tests/rtp_session.c` (end-of-input drain).

## Typed RTP session statistics (2026-10-10)

`gst_runtime_rtp_session_statistics` walks the session's statistics structure
in its own field order and hands each value to a visitor with the GType it
holds: 32- and 64-bit signed and unsigned integers, doubles, booleans and
strings, a nested structure (each source's statistics) or list (`source-stats`,
`received-rr`) opening a level its END closes. A value of any other type fails
the walk rather than being dropped or written as text. It replaces
`gst_runtime_rtp_session_stats`, which returned `gst_structure_to_string`'s
text, so a caller parsed GStreamer's serialization to read a counter; Boundless
answers named fields, and `rust::rtp::Session::statistics` now returns the
structure as `Statistics`.

`tests/rtp_session.c` checks the receiver's three packets from SSRC 7 as a
`UINT64` `packets-received` inside that source's structure, the outer
structure's name, balanced nesting, every kind the session holds, and a
visitor stopping the walk; `tests/rtp_feedback.c` reads `rtx-sent` as a
`UINT` at least the repairs observed; the crate's `rtp` tests read a sender's
`packets-sent` as `Uint64` and `received-rr` as a list.

## Track state after the connection ends (2026-10-14)

A failed read, write or proof, or `gst_rtsp_runtime_client_invalidate`, used to
rewrite every track not Closed to `GST_RTSP_RUNTIME_UNKNOWN`, which the Runtime
reported as the track's state. That claimed something about the server the
client cannot know: an RTSP session is not bound to its connection (RFC 2326
section 1.1), a client's state changes only on a reply (Appendix A), and
`rtspsrc` likewise changes `src->state` only after a request succeeds. The
connection's end is its own fact, which the Runtime reports as how the
connection ended.

The client marks itself unusable and keeps the last confirmed state of its
live negotiation keys. A confirmed TEARDOWN or correlated 454 removes the
affected keys while control is live, so querying a retired track returns
absence. A physical connection failure gives no evidence to remove a key. Interleaved data and session activity read the
client's own flag instead of a track state, so an ended connection still takes
no data, reports no active session and begins no request.

`tests/rtsp.rs`'s `a_track_keeps_its_confirmed_state_when_its_connection_ends`
drops the connection after PLAY with a PAUSE unanswered, on both versions: the
track stays Playing, and data and a new request are refused. Against
e18956c772b5bdeb07d59aaa215714668dc64c81 it failed with `Some(Unknown)`, as did
`tests/keepalive.rs`'s timed-out cycle, which now keeps Ready;
`tests/rtsp_transport.c` checks the same after `invalidate`.

## A reply whose proof fails changes no track (2026-10-15)

The native client applied a final response to its sessions and tracks while
reading it, and only then did the adapter check its Digest proof: a SETUP reply
whose `rspauth` failed still created its track `Ready`, and such a PLAY reply
still made it `Playing`, though the reply was rejected and the client
invalidated. A track's state is what an accepted response confirmed.

The native client now holds the final response to a request on demand:
`gst_rtsp_runtime_client_hold_response` (`gst_runtime_rtsp_hold_response`)
after the request begins, and `gst_rtsp_runtime_client_take_response`
(`gst_runtime_rtsp_take_response`) applies it once accepted. A held response is
read and its CSeq, version and kind checked as before; what it confirms of the
sessions and tracks waits. The adapter holds the final response of every
Digest request and takes it once its proof, or a 401 to it, is accepted, before
it sends a request again. A failed proof invalidates the client with the held
response never taken, so each track stays as the last accepted response left
it. Basic and unauthenticated requests are not held.

`tests/rtsp.rs`'s `a_reply_whose_digest_proof_fails_changes_no_track` keeps a
track `Ready` after a PLAY reply with a failing proof, and
`a_digest_proof_that_does_not_verify_fails_the_connection` finds no track after
such a SETUP reply. Against f5427ea8aa6a679704e82ea951d85f53d4b02e8a they failed
with `Some(Playing)` and `Some(Ready)`.

## RTP stop outcome (issue #63)

`rtp::Session::close(self) -> StopOutcome` consumes the exclusive owner and
reads the first stop's exact `StateChangeReturn` plus its bus-error count. `Cancellation::cancel(&self)` remains void and cloneable;
whichever handle initiates stop publishes the result for that owner. Drop
still cancels. Close waits for an in-progress stop before taking its result.
The native pipeline disables NULL's bus auto-flush. Its lifetime synchronous
bus handler latches the first error fact and counts errors during active use
and the state transition. It releases messages at entry, including during
NULL. A concurrent read cannot consume errors after Stop has claimed them.
The active pull or Stop that claims the latch offers the first fact once
through the borrowed `GstRuntimeDiagnosticSink` under the stop lock. The
constructor copies its sink before any failing allocation path, so construction
cleanup offers its first fact before returning NULL. The Rust Session keeps the sink alive through
native free, including cancellation clones; a NULL construction return fences
all offers before dropping it. A sink must not re-enter the session or wait on
anything that waits for it. Active reads return `Error::BUS` (-100); counts never
reconstruct errors.

`tests/build_rtp_stop.py --build "$MEDIA_BUILD" --output "$TEST_OUTPUT"`
builds the native checkpoint regression and a test-only fixture library.
The Rust regression is enabled with `--cfg rtp_stop_test`, linking
`rtp_stop_fixture` from that output, and checks the consuming safe owner after
a Cancellation clone stopped it first. The fixture is never in the private
media artifact.

## RTSP authentication (2026-10-06)

A connection configured with a credential authenticates every request the
adapter sends for it, keepalives included; the native client itself still never
retries. The configured callback supplies ordinary Request exchanges; maintenance
uses `maintain`'s nonblocking supplier after native admission is available. Both
enter the same mechanism/length checks and Authorization/Digest construction, and
an admitted exchange retains its own credential through its 401 answer. Basic is sent with every request, and on RTSP 2.0 only over TLS
(RFC 7826 section 19.1). Digest uses http-auth's `DigestSession`, which
Boundless's HTTP and proxy answers use too: a 401 offering a challenge is
answered once by sending the request again. CSeq advances only as a request is
sent and nothing else is sent before that one, so the 401 is delivered at once
naming the CSeq it goes out as, also when interleaved data still occupies the
writer; the request goes out as that CSeq or the client is invalidated. The
connection's later requests answer from the start with the adopted nonce,
counted, until the server challenges again or proves a `nextnonce`. `auth` is
answered where offered, `auth-int` where it is all that is offered, since the
adapter holds whole bodies. A reply whose proof does not verify invalidates the
client and changes no track; a reply with none is taken at its word. Only a Digest connection keeps a
copy of the request in flight. The caller chooses no challenge, algorithm or qop
and cannot set `Authorization`. `request` is `request_begin` and `write_step`, so
one path authenticates; `receive` keeps the native read, whose cancellation
returns the raw bytes so far, and writes a request sent again before it returns.
Before this, the caller selected each answer explicitly and repeated
http-auth's choice of challenge and proof check here, so each fix to either
landed twice.

`tests/rtsp.rs` checks both versions' automatic answer with the request and
reply proofs recomputed independently with SHA-256, an unreadable challenge
passed over, the count across requests, one answer per request, a 401 read
while data occupies the writer, a failing proof, an unproven `nextnonce` not
adopted and a proven one adopted, and Basic only over TLS on RTSP 2.0;
`tests/keepalive.rs` checks keepalives answering from the start and a stale 401
to one answered with the new nonce.

## H264/H265 dropped RTP extensions (2026-10-02)

Backport the three commits from MR !12389: bb387b3c7bea6d275d20b13af8c622bd465f7c69,
9e627c3d881fedafb6400ac60fb94404d7305145 and a7e6f79e3b5d17fc077c01552663a1e09ab0c280.
Clear delayed/cached extensions when FU/NALs are dropped, including waiting for
a keyframe. Keep the 1.28.7 baseline, native 16 MiB materialization limits and
DTLS key ownership.

`tests/depay_extensions.c` exercises both native depayloaders synchronously.
It observes exact extension callbacks across 1024 interrupted-FU/empty-NAL
transitions plus 1024 consecutive empty aggregation drops, then clean output.
The original pinned artifact fails (2047 extension callbacks versus 1024); the
repaired artifact passes and carries no stale extension into the next output.
`tests/full_native.py` includes this test and the existing independent FFmpeg
pixel, seven payload formats, bounded access-unit/backpressure and stop checks.
