# Boundless patches

## Retain unsigned primary sources on RTX receive

The inverse SSRC map in rtprtxreceive reads decimal field names through
atoi in 1.28.9 and 1.28.10. On Windows this attributed repaired packets
from 0x90000008 to 0x7fffffff (Boundless #5812). Read the full unsigned
32-bit range and skip malformed keys instead of installing a partial or
overflowed association. The same callback reads the payload type map.
The sender lookup and the receiver's packet handling stay unchanged.

runtime/tests/rtp_feedback.c checks both maps, including zero, adjacent
high sources and invalid keys. Boundless src/protocols/media/feedback.rs
passes explicit source pairs for both drivers. The RTP and RTSP feedback
tests verify the restored packet against the original source and PT.
No upstream fix or matching report was found. Upstream requires human
submission. Recheck at the next upgrade and drop this change when a
release preserves the full unsigned source.

## Preserve G.711 frame times

The private sender in runtime/gstruntimepayload.c sets perfect-rtptime
to false only for rtppcmapay and rtppcmupay. The default in 1.28.9 and
1.28.10 advances by submitted samples, even across omitted silence.
Boundless src/protocols/media.rs supplies frame PTS for RTP and RTSP.
The UDP test g711_packet_times_follow_frames_and_fragments checks both
codecs across a gap, fragmentation and wrap. The interleaved RTSP and
sender report tests check the same clock (Boundless #5704). Recheck the
property and the audio payloader's per-packet PTS on upgrades.

## Skip empty units in H.264 byte-stream input

Two start codes separated by nothing, or only by zero bytes, hold no NAL
unit. The byte-stream path of `gst_rtp_h264_pay_handle_buffer` listed such a
unit anyway and asserted that it had data. It now skips the unit, as the H.265
payloader does. The unit before it can still end the access unit, and a
start code that ends aligned input is consumed with that input, so the next
buffer keeps its own timestamp. Upstream 1.28.9 and main at `3e29c9a776` have
the same assertion. Boundless src/protocols/media.rs passes a Program's
frames here without parsing them. Retire this when a release handles the empty
unit. The Rust test `an_empty_h264_unit_is_skipped` sends such frames over
UDP (Boundless #3425).

## Refuse empty RTSP ssrc and Session values

`g_strsplit` returns no element for an empty string. The private SSRC list
in `gst_rtsp_transport_parse` and the private `session_header` read the first
element without checking for one. An empty `ssrc` parameter now makes the
transport invalid, as RFC 2326 section 12.39 and RFC 7826 section 18.54
require a value, except in an RTSP 1.0 reply (see "Unreadable SSRC in RTSP 1.0
SETUP replies"). An empty Session is not a session identifier. Stock
1.28.9 parses one number for `ssrc` and has no private client. Boundless
src/protocols/rtsp/worker.rs relies on both refusals. `runtime/tests/rtsp_transport.c`
checks the transport in both versions. The Rust
`an_empty_ssrc_in_a_transport_offer_is_refused` and
`an_empty_session_in_a_request_is_refused` check requests, and
`an_unreadable_ssrc_in_an_rtsp_2_reply_is_refused` checks responses
(Boundless #3441).

## Observe partial RTSP input consumption before cancelling

Boundless src/protocols/rtsp/worker.rs depends on partial raw evidence.
Boundless #1933 concerns Unix tests of the private receive API, absent
from stock 1.28.9. Run the Rust rtsp integration suite. Remove the
queue observation if the bridge exposes read progress.

## Drive RTSP keepalive responses and cancellation with the owner clock

Boundless src/protocols/rtsp/keepalive.rs reports maintenance results.
Boundless #1935 concerns timing assumptions in private tests absent from
stock 1.28.9. Run the Rust keepalive integration and rtsp unit tests.
Keep these cases while the bridge schedules its own maintenance.

## Expose the captured RTSP head length on complete and interrupted reads

For Boundless #2239, src/protocols/rtsp/worker.rs::public_raw needs the
original header bytes even when EOF or cancellation interrupts the body.
Stock 1.28.9 has no runtime capture API. Record the
builder boundary without changing the read result or raw bytes. Retire with
the private bridge. Run rtsp_transport and the Rust rtsp integration tests.
The truncated capture test bounds the peer read so even a request missing
its final blank line fails while the writer stays open.

## Verify the media source in a shared Cargo checkout

Boundless relies on the private Rust bridge to match the checkout and HEAD
to the native build before linking. Upstream has no such bridge. When another
user populated Cargo's cache, give each Git query a command-local
`safe.directory` for the checkout root. Git errors still stop the build.
To exercise this, build boundless-media under two Windows identities sharing
one Cargo home with separate build outputs. Confirm the second identity's
plain Git query refuses the checkout and the build succeeds (Boundless #2586).

## Share Digest response handling with HTTP

The private RTSP client in runtime/rust/src/rtsp/authentication.rs uses
http-auth c11b9b39 for the same charset, algorithm and proof rules as
Boundless HTTP. Absent a charset, the encoder accepts the supplied UTF-8
bytes once. Explicit UTF-8 still selects NFC. The binary proof test below
checks a non-ASCII password without a charset on a real RTSP exchange. Stock GStreamer has no such adapter. Mixed-case names
select the same algorithm. A nextnonce alone after a qop request leaves
the reply unproven and the current nonce in use. A partial or incorrect
proof still fails. No retry, timeout, cancellation or close policy changes.

Check a_digest_proof_that_does_not_verify_fails_the_connection,
digest_info_without_qop_proves_nothing_and_its_lines_are_one_list,
keepalives_answer_with_the_connections_digest_session and Boundless
rtsp_digest_answers_a_challenge_from_frozen_access_and_checks_binary_proofs
in src/protocols/rtsp/tests.rs. Keep the pin aligned while both clients
use http-auth.

## Preserve Digest counts on retry discard

http-auth c11b9b39 counts an answer when generated. The private RTSP
client can still discard it before admission in Boundless
src/protocols/rtsp/worker.rs. Re-adopt the same challenge on discard or
unsent serialization refusal so the first transmitted answer uses count
one. Stock 1.28.9 lacks this split writer. Remove the saved fields when
Digest generation supports deferred counting. Run
peer_retirement_cancels_a_staged_digest_keepalive and Boundless
peer_retirement_discards_deferred_digest_before_admission and
a_digest_retry_over_the_native_limit_answers_its_request.

## Cancel an unwritten Digest retry on peer retirement

A 2.0 TEARDOWN or REDIRECT can retire the exchange between serialization
and the first write poll in Boundless src/protocols/rtsp/worker.rs.
Release the staged request and restore its unused CSeq so maintenance
cannot send it after rejection. Keep draining a started frame. Stock
1.28.9 has no equivalent split runtime writer. Remove the discard API
when staging and first admission are atomic. Run
peer_retirement_cancels_a_staged_digest_keepalive and the Boundless test
peer_retirement_discards_deferred_digest_before_admission.

## Decide required features before peer termination

The private client has no optional tags. Return its Require decision to
Boundless rtsp/answers.rs before TEARDOWN or REDIRECT can retire anything.
Stock 1.28.9 has no such client retirement path. Keep its parser unchanged.
Remove this decision when the library supplies feature negotiation before
dispatch. Exercise both actions in request_session_evidence_keeps_field_boundaries.
Expose the existing initial CSeq under test-support for the Boundless worker
diagnostic test at exhaustion. Remove the test entry with that adapter.

## Preserve request Session parameters in the private reader

The stock 1.28.9 request reader intends to discard parameters after a
semicolon. Boundless rtsp/worker.rs needs the whole field for events and
rtsp/answers.rs needs one ID for the reply. Keep each Session line intact
on runtime connections. The stock path keeps its original parsing. This
does not change timeouts or install request parameters. Retire the switch
when the public reader can return the complete field. Run
request_session_evidence_keeps_field_boundaries in runtime/rust/tests/rtsp.rs.
The keepalive test last_cseq_preserves_the_challenge_and_stops_new_writes
also checks request admission on an exhausted live Session.

## RTSP retirement and response preparation

Boundless rtsp/worker.rs retires inbound 2.0 TEARDOWN by target and ID
without interpreting timeout. REDIRECT retires the named session or the
whole connection immediately. The private incremental serializer also checks
a response before selection without taking the writer. Upstream 1.28.9 lacks
these adapter operations. Remove them when native support replaces them.
Run preview_does_not_replace_the_writer_and_redirect_ends_pending_setup in
runtime/rust/tests/rtsp.rs and the Boundless scoped server retirement tests.

## RTSP preparation and admission

Boundless rtsp/worker.rs checks SETUP before credential selection and
distinguishes dispatch refusal from target mismatch. Expose the existing
private offer and admission decisions without mutating session state.
Stock 1.28.9 has neither adapter. The regression in runtime/rust/tests/rtsp.rs
is stable_setup_check_is_independent_of_request_admission. Retire these
entry points when the adapter provides prepared request admission.

## RTSP recording with an omitted SETUP mode

MediaMTX accepts a 1.0 RECORD offer and omits mode from the response.
The private SETUP comparison checks mode only when the peer supplies it.
Boundless rtsp/media.rs uses confirmed RECORD state for recording.
Stock 1.28.9 has no private offer comparison. rtsp_state checks omission
and an explicit PLAY conflict. The MediaMTX publishing tests exercise
recording through FFmpeg over TCP and UDP. Deadlines and cleanup are unchanged.

## RTSP retry retirement and independent offers

Boundless rtsp/worker.rs needs the private keepalive deadline through
a partially written Digest retry. Stock 1.28.9 has no such scheduler.
Retirement transfers the retry to the existing drain, retaining its
cutoff and I/O invalidation. The keepalive partial-frame test reads
retry bytes before both named and wildcard TEARDOWN. The private SETUP
selector skips unrecognized alternatives independently, respecting
quoted pairs. rtsp_state checks the complete list on wire and Ready
after selection. No change to the stock transport parser.

## RTSP retirement and offer selection

The private runtime passes a representable decimal timeout to Boundless
rtsp/worker.rs regardless of padding. A named peer TEARDOWN takes effect
on a matching Session and aggregate target even without Terminate-Reason.
The reason remains header data. Stock 1.28.9 has no such session table.
rtsp_state checks padding and overflow. The keepalive partial-frame test
checks the distinct target and retirement without a reason.

The private client uses the SDP control comparison for incoming TEARDOWN
and accepts dollar signs in either Session version. It retains selectable
alternatives independently of unsupported offers on the wire. Boundless
rtsp/worker.rs relies on these choices for state and reply routing. Stock
1.28.9 does not manage this schedule. A retired partial maintenance write
keeps the admitted deadline and invalidates I/O on expiry without a second
exchange result. The keepalive partial-frame test and rtsp_state socket
tests exercise retirement, identifiers, timeout bounds and mixed offers.


## Match selected SDP fields and keep the RTP profile separate from feedback

The private SDP reader frees the session charset after parsing, including
on failure. Explicit cleanup keeps the Windows MSVC build free of compiler
cleanup attributes. The Windows RTSP suite exercises the native build and
`feedback_tokens_and_decoded_fields_survive_track_selection` checks decoding.

The private selector for Boundless rtsp/media.rs decodes SDP names and
information before exposing text, checks mono G.711 channels and reads
complete feedback tokens from the SDP attributes. Stock 1.28.9 flattens
distinct attributes to the same caps key. Keep those caps intact in the
description. The selection made from them keeps only the rtpmap and the format
parameters that the payload elements read. Stock parsing turns every fmtp key
into a caps field, and the RTP session and jitterbuffer take reference clocks,
header extensions and source names from the same caps, which no fmtp line may
set. Requested feedback is added from the settings. `runtime/tests/sdp_selection.c`
checks the selected fields, and the Rust
`an_fmtp_line_cannot_name_a_clock_to_contact` checks a bound track (Boundless
#3413).
Configure the internal engine for the negotiated AVPF profile even with
no actions enabled. The RTSP media tests check its profile, actual PLI,
Latin-1 and mono selection before socket transfer. The Session transport
view names the version for RTX source selection. Existing cancellation,
deadlines and close apply.

## Confirm RTSP negotiation and retire sessions on peer TEARDOWN

The private client supplies Boundless rtsp/worker.rs with per-track state
and a single outstanding exchange. Stock 1.28.9 has no such state table.
Keep the offered alternatives until the final response. Check versioned
Session and Transport rules before replacement and allocate interleaved
channels across the connection. A peer end cancels the scoped schedule and
Digest continuation. Finish any frame already writing without awaiting its
reply. Existing deadlines and close remain in force. The rtsp_state socket
tests cover negotiation, control scope and missing Session echoes. The
Boundless RTSP tests cover channel use, peer retirement and responding.

## Match SDP control authorities without case

The private SDP selector compares a resolved control with the track
prepared by Boundless rtsp/command.rs. Stock 1.28.9 does not make this
binding decision. Fold scheme and authority only. The SDP selection test
keeps path case, trailing slash and query distinct. Socket lifetime,
cancellation and deadlines are unchanged.

## Bound the private RTSP 2.0 sequence

Stock 1.28.9 increments a signed counter during serialization. The private
counter already refuses exhaustion before writing. Apply RFC 7826's nine
digit bound there and expose the same decision to Digest so Boundless
rtsp/worker.rs keeps the last 401 when no retry can start. No timeout,
cancellation or close changes. The keepalive socket tests start near the
limit and exercise ordinary, challenged and scheduled requests.

## Distinguish RTSP preparation expiry from a pending reply

Stock 1.28.9 has no per-session maintenance scheduler. The private scheduler
exposes dispatch to Boundless rtsp/worker.rs for EOF attribution and reports
its original allowance to rtsp/keepalive.rs when preparation expires.
Cancellation still disables future sends and the admitted deadline is unchanged.
The keepalive clock tests check both sides of dispatch and subsequent CSeq.

## Report RTSP keepalive configuration refusals

Upstream's RTSP connection has no per-Session operation for changing its
maintenance schedule. The private scheduler returned the same invalid result
for a missing Session, its admitted keepalive exchange and invalid options.
Return distinct facts from the existing scheduler check for the first two.
Preserve native option errors and the disposition of selected, pending and
disabled cycles. The Boundless RTSP worker maps these facts at
`ConfigureKeepalive`. The native paired-stream regression checks both typed
refusals and allows replacement after the original exchange settles. The
Boundless controlled peer checks that a matching pending
exchange keeps its result and that reconfiguration can follow that result
(Boundless #1576).

## Separate a completed RTSP keepalive from its next write

Stock GStreamer 1.28.9 separates reading a complete message from sending
the next request. The supplied Boundless RTSP scheduler adds keepalives
and automatic authentication. Its former maintenance entry could start a
write before returning a completed keepalive. Expose the existing completed
event for the receive turn. The Boundless worker pairs it with that exact
native message and authentication result, then drives newly due work on
the following turn. The worker still gives an ordinary final response to
its waiting operation before starting maintenance. Boundless's RTSP
keepalive and correlated-response fixture exercise both paths.

## Report the prepared RTSP output boundary

Stock GStreamer 1.28.9 reports progress to its immediate stream. Boundless
provides a private stream whose bridge owns completion on the outer
transport. Expose the cumulative native offset through the prepared
serialization, before it writes a byte. All writes on that stream
contribute, including DATA and authentication. Keep the existing
per-message progress for native dispatch. The native transport fixture
compares a control response's boundary after an interleaved write.
Boundless's RTSP bridge uses it to settle Respond after the outer flush.
Export both boundary and existing write-step entry points from the runtime
ABI. Windows qualification of the draft caught an unresolved write-step
symbol when its export attribute was displaced.
Stock send errors and per-message dispatch stay with their existing owners.

## Bound interleaved DATA independently

The private RTSP stream uses GStreamer's builder to retain exact receive
bytes. Stock GStreamer 1.28.9 interleaved DATA has a separate 16-bit length.
The previous private capture and write checks applied the control limits.
Bound skipped CR/LF bytes before the discriminator. A DATA capture starts
at the dollar delimiter and holds up to 65,539 bytes. The native writer
applies that same wire limit. A partial DATA header carries the DATA
classification through the incremental builder. Preserve upstream EOF and
parse outcomes, and the separate private control capture and Body limits.
The transport fixture receives full-width DATA after a bounded CR/LF prefix
and reads following control. Boundless ReceiveFailure maps native capture
errors to the respective public limits.

The private `runtime/tests/rtsp_transport.c` suite passed on Linux x86_64
against `5ba474911f232c16406fdf490e283743e9377652`, including partial
native output, the DATA envelope and the cumulative write boundary.
Boundless `6cfa7dee0e43bde9bb1dadee72519e676d057127` linked that revision
on Windows x86_64 and passed `respond_commits_at_the_outer_flush_while_the_actor_is_held`,
`retiring_a_completed_native_data_write_does_not_arm_recovery` and
`rtsp_current_reply_does_not_wait_for_next_maintenance_answer`.

## Bound native media retention

Stock GStreamer 1.28.7, unchanged in 1.28.9, uses feedback-time pruning for sent TWCC history and
a 300 ms timestamp window for the statistics history. Either can retain
unmatched or undrained data indefinitely. Bound those histories and the
completed report FIFO. Keep the MTU-derived receive count. The private
send appsink skips only the advisory TWCC event with a pad probe, leaving
the native calculation and other consumers in place.

Receiver reports are discarded when their reporter is removed from the
session. Keep the latest 150 jitter CNAME entries. Pending NACKs refresh
exact duplicates and refuse new entries above their 4,096 bound. Stock
source timeout does not own the jitter mappings or clear the surviving
receiver-report maps, and the native NACK ordering alone cannot find all
equal sequences. Keep ordinary jitter loss and the existing packet wait.

The receiver-report cleanup runs inside `remove_source` and walks the
sources that remain in the table. Since 1.28.9 (`c17b7c65e3`, `3e045e8fad`)
the LRU and CSRC removal sites steal the source from the table, call
`remove_source` and then unref it; the cleanup takes the removed source as
its argument and never looks it up, so it keeps upstream's ownership.
Regression: `runtime/tests/rtp_session.c` records an RR from reporter 1000
on the internal source, lets 150 further reporters trim 1000 through the
LRU, and reads the statistics before 1000 reports again: its entry is gone
and the other 150 remain.

Replace retained RTCP feedback buffers with the most recent received PLI
time for its source. Stock `g_queue_find_custom` interprets zero as a match
but the old comparator returned true for PLI. Stock cleanup also only
ages retained feedback on internal sources. Apply the same age cutoff to
the actual target at PLI generation, preserving the pending request and
continuing to process other feedback.
Only a PLI with empty FCI can refresh that timestamp, as required by RFC
4585 §6.3.1.2. The stock buffer matcher does not match a standalone PLI.
The private `rtp_pli_retention` regression waits for an extra-word PLI to
reach the native RTCP receiver and checks that a valid local PLI goes out.

The jitterbuffer reports full at 4,096 packets or just under 16 MiB, below
stock's 10,000 packets, so its input chain waits for room more often. The
wait releases the lock, and the timer thread can move or free the timer of the
waiting packet. Look the timer up again after the wait, and drop a
retransmission whose timer is gone as unsolicited. Upstream 1.28.9 and main at
`3e29c9a776` keep the earlier pointer. `test_rtx_stats_timer_expires_while_queue_is_full`
in the `elements_rtpjitterbuffer` suite holds a retransmission at the full
queue until its timer expires and checks the statistics (Boundless #3222).

At private codec materialization and parameter insertion, bound backing
and send one typed native fact for a limit that actually fired. At the access
unit bound, the H.264 and H.265 depayloaders use their own soft reset, which
clears the fragmentation unit and picture state together with the adapters.
Later fragments of the dropped unit are then skipped. The Rust test
`a_unit_after_the_access_unit_bound_leaves_the_limit_error` queues packets
behind the bound before the first read, and
`test_rtph264depay_unit_after_access_unit_bound` in the `elements_rtph264`
suite checks that the H.264 depayloader finishes no dropped unit (Boundless
#3389). Stock codec
fragment limits do not cap retained parameter arrays. The private RTP bus
now keeps the first domain/code and a count. The stock bus still owns its
usual sync contract. Private Stop retains its NULL assessment and fences
in-flight callbacks independently of the counted errors. The existing
`rtp_bus` and `rtp_stop` regressions check active pull, Stop and its first
fact/count paths.

## Bound and retire private RTSP negotiation

Stock RTSP connection I/O supplies a body check and does not keep this
runtime's Session/URI negotiation. At checked TEARDOWN or correlated 454
retire the affected native keys immediately and return their live slots.
Confirmed SETUP uses one connection-wide generation. Physical input failure
leaves the last confirmed native state. The fork transport test exercises
absence, the live sibling and no dispatch after invalidation. Pre-admission
capacity preserves empty dispatch.

The private keepalive actor offers a final admission callback immediately
before it begins a fresh write, including with no authentication supply.
Upstream `gst_rtspsrc_send_keep_alive` writes directly with its own
authentication and has no host process admission callback. A refusal in
the private actor rejects that exchange before it has a CSeq. Its existing
pending writer, Digest retry and response paths continue under the original
admission. The `fresh_keepalive_checks_admission_without_callback_authentication`
socket test checks rejection and the next ordinary request's CSeq.

At `2d786821cb6`, the macOS pool run passed the full private C suite,
the focused RTP Stop regression and all 43 Rust wrapper cases.

Stock RTSP ENOMEM is a body-size result at the parser. The runtime's raw
capture can also reach its distinct combined cap. Return its own private
result and transfer the checked raw allocation out of the parser at the
message boundary. `rtsp_transport` covers a large legal head, the combined
capture refusal and the separate body and allocator facts.

macOS arm64 passed the native C suite and 42 Rust wrapper cases, including
the Stop fixture, against runtime artifact revision
`6b833b60b46e1dd777c047cf7883e26b97bedf75`. Fixture revision
`a8199d40ff4a58fb2c7df46338ef577f01336826` adds no runtime changes.
The cases cover full-queue jitter loss and resume, PLI suppression on the
wire across unrelated feedback, bounded TWCC histories and report drains,
RTSP 1.0 and 2.0 capture and negotiation, native codec-limit facts, the
first bus fact and Stop count, and all three DTLS-SRTP profiles.

## Functional RTP repair fixture startup (#403, #348)

The runtime adds `gst_runtime_rtp_session_new_with_test_faststart` in the ordinary
native artifact and `Session::new_with_test_faststart` behind Rust's
`test-support` feature. It requires reordering and sets the existing
`faststart-min-packets=1` before PLAYING. The normal constructor retains 0;
settings ABI, configured latency, native loss/RTX rules, diagnostic/notify
ownership (including failed construction), and stop/fence behavior are unchanged.

Reason and regression evidence: the real NACK/RTX fixture previously declared
200 ms playout, omitted primary 2, and routed native feedback/repair on host
scheduling. A loaded host can route repair after native has emitted 3; upstream
then drops late 2 (`gstrtpjitterbuffer.c` chain's too-late branch). Boundless #403
has the matching real-driver trace and a held-repair reproduction. This is an
unexercised product window, not an assertion about deadline expiry. The fixture
now uses a 900 s window with one 60 s whole-phase hang budget, observes output A
before sending C, waits through retained/coalescing native notify predicates,
and still requires exact RTX mapping, repaired B, ordered A/B/C and PLI/FIR.
The independent real-socket Boundless RTP/RTSP fixtures use the same policy.

Upstream comparison (GStreamer 1.28.7, unchanged in 1.28.9): default jitter startup schedules DEADLINE
at PTS plus latency; increasing latency alone therefore holds initial output.
`gst_rtp_jitter_buffer_fast_start` reschedules only that initial DEADLINE after
`faststart-min-packets` consecutive packets. Once started, `handle_next_buffer`
pushes contiguous packets immediately and waits at gaps. The existing
`get_rtx_delay` requests missing packets from spacing/jitter (capped by latency
minus RTT); retry period and default request deadline still depend on latency.
The explicit constructor separates fixture startup from that window, with the
shared startup correction below. Exact expiry/retry-count tests remain
upstream's GstHarness/GstTestClock tests. No GstCheck build flavor or
staging/provenance change is needed.

### Re-evaluate fast-start after serialized setup

With faststart=1, A can enter the jitter queue while CAPS/SEGMENT still precede
it. The input chain's only fast-start attempt looks up a DEADLINE using the
queue head's sequence. An event has sequence -1, so it misses A's timer. After
the source task delivers the events, upstream waits for the original full
latency deadline without rechecking the satisfied packet threshold. Holding
peer C until program A then hangs with the unexercised 900 s window. Linux
integration e892b814 reproduced protected RTSP startup failure in 3/5 iterations.

This is an enabled-feature defect. The property comment identifies zero as
disabling fast-start and describes latency startup as the default. Introducing
commit bbe0053f8ae20069627725a2fb675b5ea143e238 and upstream 1.14.0 NEWS
(6854a23b5497543db3c8c8f26cb9762cc7aa0750, lines 341-351) specify early output
when N consecutive packets are queued. Here N=1 is met; the missed transition
is caused by internal event scheduling, not an unsatisfied input condition.
This adds no real-time delivery guarantee while a source event is blocked.

Upstream main 23ca4d4035e4c3fe3948fdea310d3b307a651f73 was inspected before
this patch, including its file history since the fork base. Its
`subprojects/gst-plugins-good/gst/rtpmanager/gstrtpjitterbuffer.c` bodies for
`queue_event`, `gst_rtp_jitter_buffer_fast_start`, `handle_next_buffer` and
`update_current_timer` are identical to the 541e8b8a base. The four intervening
file commits do not correct startup. There is no fix to port at that revision.

The only engine change retries the existing private fast-start helper in
`handle_next_buffer` when first data reaches the head with unknown next_seqnum.
On success it calls the existing `update_current_timer` and still waits. Both
calls run under the existing jbuf lock, as in the input chain. The original
DEADLINE callback still establishes next_seqnum and wakes output. Keep the
input chain's check, serialized event order, zero/disabled guard, N-packet
predicate, configured latency, gap/loss/late/RTX/retry behavior, RTCP clock,
stop/flushing/error paths and the fork's fatal-flow bus reporting. No extra
timer, state, mutex, public API or test-side input fence is added.

Relying callers: Boundless RTP `feedback_case` (plain/protected), encoded PCMU
reordering, RTSP protected feedback, and native `runtime/tests/rtp_feedback.c`.
They retain real packets, independent peers, positive repaired B and ordered
output where declared. Normal construction retains faststart=0.

Regression: `runtime/tests/rtp_faststart.c` uses the existing before-PLAYING test
hook to hold source CAPS before submitting A. SEGMENT queues behind CAPS, then
A's original sink chain completes with GST_FLOW_OK while CAPS remains held.
Release CAPS, send no C and require exact A through native output/notify within
one absolute 60 s phase. The same fixture against the unchanged eaa1d67a engine
is the negative control; retain constructor, window and gates when removing
only the startup recheck. This supplements `runtime/tests/rtp_feedback.c`, which
still requires actual NACK/RTX repair, ordered A/B/C, PLI/FIR and its separate
pressure/stop assertions.

Linux counterfactual against the ordinary eaa1d67a artifact: one execution of
this fixture reached the CAPS-held/original-chain-GST_FLOW_OK checkpoint, then
failed its output condition at the absolute phase bound (native exit -6,
launcher exit 1; 0/1 passed). The engine change below is the only native-code
delta from that artifact; constructor, window and fixture remain identical.

Both entries are in `runtime/tests/full_native.py`. Build them against the
matching ordinary gst-full artifact, or use the same compiler/pkg-config inputs
for those fixtures where the pool builds that artifact. Native library digests
and revision are checked. Execution results are recorded by the integrating
revision/platform; this record does not claim an unrun fixed-revision pass.

## Runtime native readiness (#42)

The Boundless-written `runtime/` now owns one construction-time
`GstRuntimeNotify` per DTLS association or RTP session. It transfers callback,
data and destroy ownership even on failed construction. Notifications run on
DTLS caller/timeout threads and RTP streaming/message-posting/stop threads;
they must not block, panic or re-enter native state. Rust closures carry only
caller-owned readiness, with no Tokio dependency here. Read predicates before
waiting and retain a permit: notifications coalesce and may precede the wait.
DTLS output supports a non-consuming NULL-buffer length query, so the safe
owner allocates nothing for an empty queue and exactly the known packet length
otherwise. Failure precedence and non-consuming short-buffer refusal remain.

Upstream comparison (GStreamer 1.28.7; 1.28.9 only keeps queued sticky events
across a flush): appsink invokes sample/EOS callbacks
with its committed queue state and holds a callback-table reference during
calls; appsrc invokes need-data after removal and likewise retains callback
data. We use these unchanged, with min-percent=100 for both packet and encoded
byte admission. gstreamer-rs AppSinkStream/AppSrcSink use these same readiness
points. Native DTLS already owns single-shot GstClock retransmission and its
timeout pool; start/input/BIO re-arm it. This patch leaves that scheduling,
upstream flow results, queue capacities, EOS and stop-without-BYE unchanged.
The fork's existing DTLS stop_and_join fence is retained before disconnecting
key/send hooks and destroying registration data. Key wakes cover CONNECTED:
state is published under the same connection lock; no additional property hook.

Upstream GstBus calls its sync handler before enqueueing PASS messages. A wake
there alone can precede an observable error. The runtime therefore retains
ERROR messages in its existing stop-mutex domain before waking and returns
DROP, owning each message until the active reader or stop offers and releases
it once. All unused non-ERROR messages are released with DROP at this same
handler, including SDES ELEMENT messages and shutdown state messages. There is
no asynchronous bus consumer. Passing them on would grow the queue while
connected and retain source objects through a message/pipeline/bus cycle after
free (review B1). The former upstream `gst_bus_pop_filtered(ERROR)` consumer
discarded unmatched messages; the lifetime handler preserves that duty without
polling. The same handler counts/offers errors during NULL. Upstream NULL
normally flushes the bus specifically to release messages and their source
references (`gstpipeline.c` READY_TO_NULL and `gst_bus_set_flushing`); the
runtime continues disabling that flush to retain cleanup failures, so it must
consume every message through the end of NULL. Stop detaches the handler and all six app callbacks,
waits for their destroy notifications (including failed construction/NULL),
then destroys registration data before native objects. Replacement alone would
not fence in-flight callbacks. No upstream source, timeout, recovery or retry
policy is changed; the C fixture-only blocking writer keeps its existing wait.

Regression: `tests/rtp_wake.c` drives real sample/EOS, packet/encoded-byte
capacity, active bus failure and pending-wake stop. `tests/rtp_bus.c` admits 64
valid compound RTCP RR/changed-SDES packets through the real input, waits for
each native SDES signal, checks the bus without draining it, and requires both
an empty bus through close and pipeline weak finalization after free. On
be349d8b it observes retained messages and an unfinalized pipeline. Existing
`tests/rtp_stop.c` once-only error/stop/fence assertions remain required.
`tests/dtls_timeout.c`
retains timer-failure/fence coverage and tests query/short-buffer and registration
destruction. `rust::dtls::tests::empty_output_allocates_nothing_and_a_stored_wake_delivers_the_exact_flight`
counts the output allocation checkpoint and checks a real flight. The full
native payload/session suite, joined-stop suite and safe Rust runtime suite
remain required against this commit's artifact. Boundless's production idle
worker/handshake regressions count native entries under a driven Tokio clock
and then observe actual delivery; independent peers check native retransmission.
Results are recorded per revision/platform by the caller; this record does not
claim unrun platforms or distribution acceptance.


The `boundless` branch carries these patches on GStreamer 1.28.9. Each is
required by Boundless's native media runtime (`runtime/`): media engines and
their state owned by an Execution, on connections and keys Boundless supplies.
[`runtime/README.md`](runtime/README.md) gives each one's details and evidence.

| Patch | Why | Regression |
| --- | --- | --- |
| [DTLS first failure](#dtls-first-failure) | Keep each originating GError before FAILED is observable, with a construction-only callback and runtime first-failure slot | `dtls_timeout.c` timer/consequence, registration and callback/free fences; `dtls_owner.c` real profile mismatch, zero text and close-notify |
| [DTLS final failure read](#dtls-final-failure-read-w3-d5) | Read the first failure after the callback fence and before free: free destroys the slot a running timer callback may still fill | `dtls_timeout.c` real gated timer callback across quiesce, and the output cap fact after quiesce; Rust `quiesce_keeps_the_final_failure_readable_until_free` |
| [RTP first failure](#rtp-stop-outcome-issue-63-batch-4) | Offer every consumed bus error before release, including failed construction, without reconstructing errors from counts | `rtp_stop.c` delayed/in-flight posts, active/stop consumers and construction; Rust RTP and payload callers |
| [RTSP credential generations](#rtsp-credential-generations) | A connection acquires one generation per exchange; nonblocking maintenance preparation keeps media/control live and preserves that generation through a Digest challenge | `rtsp::authentication::generation_tests`, `rtsp::keepalive::tests`, the Rust RTSP and keepalive suites |
| [Payload transforms through the RTP Session](#payload-transforms-through-the-rtp-session) | Split eac7272d01: keep shared typed settings, factories and frames; retire the unused standalone owner and ABI | Production Session frame/raw/pressure regressions and seven native format round trips, with independent FFmpeg pixels |
| [SDP metadata expansion](#sdp-metadata-expansion-driver-plan-rule-20) | Remove b5bc00f5f8's aggregate quotas; the native parser has no aggregate caps-field or byte capacity | `runtime/rust/tests/sdp.rs` feedback expansion regressions, plus the retained independent FFmpeg fixture |
| [Remove unused RTSP dispatch query](#unused-rtsp-dispatch-query-driver-plan-fork-audit) | Owner-approved removal of b6d8c35a9c; write admission and progress retain their returned `Dispatch` | Rust API and native export probes fail before removal and pass after; native RTSP transport and the whole Rust crate suite |
| Rust lint prerequisite (issue #63) | Use the existing null-pointer idiom in RTSP message copying and the common `12 + tag` minimum in SRTP validation; behavior is unchanged | With the matching private `BOUNDLESS_MEDIA_PREFIX`, `cargo clippy --manifest-path runtime/rust/Cargo.toml --all-targets --locked -- -D warnings`: pinned base exits 101 for `cmp_null` and `if_same_then_else`; repaired source exits 0 on macOS arm64 |
| [DTLS-SRTP](runtime/README.md#dtls-srtp) | Keys are exported only after a verified peer, for the declared profiles, from one handshake per connection, and are cleansed after use; a peer's renegotiation request is refused ([DTLS renegotiation refused](#dtls-renegotiation-refused-boundless-915)) | `runtime/tests/dtls_interop.c` built by `runtime/tests/build_dtls.py`, against an independent OpenSSL DTLS server; `runtime/tests/dtls_owner.c`, including the refused renegotiation |
| [Controlled RTSP and RTP payloads](runtime/README.md#controlled-rtsp-and-rtp-payloads) | The RTSP client and payload transforms run on a stream and frames Boundless supplies, with bounded queues and no resolving, redirects, retries or pipeline strings | `runtime/tests/full_native.py` with FFmpeg fixtures; `runtime/tests/rtsp_transport.c`; `runtime/rust/tests/rtsp.rs` and `payload.rs` |
| [Private native build](runtime/README.md#controlled-rtsp-and-rtp-payloads) | `build_native.py` builds a private gst-full artifact with only the selected plugins, from hashed wraps, for macOS 13 and Windows | macOS and Windows builds; the deployment-target check rejects newer APIs |
| [Shared RTP session and SRTP state](runtime/README.md#shared-rtp-session-and-srtp-state) | Direct RTP and RTSP tracks share one owned `rtpsession` with SRTP state, declared feedback and RTX, SDP selection checked natively and explicit keepalive cycles with the nonblocking supply in [RTSP credential generations](#rtsp-credential-generations) | `runtime/tests/rtp_session.c`, `rtp_feedback.c`, `sdp_selection.c`, `payload.c`; `runtime/rust/tests/sdp.rs` and `keepalive.rs` |
| [Typed RTP session statistics](runtime/README.md#typed-rtp-session-statistics-2026-10-10) | Statistics reach the caller as typed fields, not `gst_structure_to_string` text | `runtime/tests/rtp_session.c`, `rtp_feedback.c`; the crate's `rtp` tests |
| [RTSP authentication](runtime/README.md#rtsp-authentication-2026-10-06) | A connection's credential authenticates every request through http-auth, a 401 answered once. The runtime follows Boundless's http-auth pin, whose Digest `uri` alone admits obs-text, so a raw non-ASCII request URI is answered as sent | `runtime/rust/tests/rtsp.rs` and `keepalive.rs` |
| [Track state after the connection ends](runtime/README.md#track-state-after-the-connection-ends-2026-10-14) | A track keeps the state its last response confirmed; only the client becomes unusable | `runtime/rust/tests/rtsp.rs` `a_track_keeps_its_confirmed_state_when_its_connection_ends`; `runtime/tests/rtsp_transport.c` |
| [A reply whose proof fails changes no track](runtime/README.md#a-reply-whose-proof-fails-changes-no-track-2026-10-15) | A Digest request's final response changes a track only once its proof is accepted | `runtime/rust/tests/rtsp.rs` `a_reply_whose_digest_proof_fails_changes_no_track` |
| RTP playout and readiness | Boundless pulls available packets. On receive failure it can discard packets still in native storage after reporting accepted events. | `runtime/tests/rtp_session.c` reads three packets with reordering enabled through normal playout. Only `runtime/tests/rtp_wake.c` injects EOS directly to check appsink readiness. Boundless covers receive failure in `rtp::tests::failed_relay_drops_native_packets_but_keeps_accepted_events`. |
| Rename project integration to Boundless | The runtime crate and build name the project | Builds |
| [RTSP body allocation failure](#rtsp-body-allocation-failure-boundless-batch-d-f7) | A runtime reader answers a body within its limits that cannot be allocated as `GST_RTSP_RUNTIME_HOST_MEMORY`, so it is told from a message past the limits (`GST_RTSP_ENOMEM`) | `runtime/tests/rtsp_transport.c` `limits_and_memory` |

## DTLS timeout failure (issue #63, batch 4)

A failed `DTLSv1_handle_timeout` must publish the connection's failure, just
as a failed handshake does. All timer work runs through `handle_timeout`;
it now sets FAILED under the connection lock and uses the existing unlocked
property notification. Repeated failures do not notify twice.

`runtime/tests/build_dtls.py` builds `dtls_timeout` from the actual connection
implementation with only OpenSSL's timer operation replaced. `dtls_timeout`
fails on the previous source (exit 134: CONNECTING instead of FAILED) and
passes with the patch (exit 0). It checks the public state and notification,
unlocked delivery, repeated failure, a non-expired timer and a stopped timer.
The same helper's `dtls_interop` passes (exit 0), including independent
OpenSSL exporter checks for all three profiles, on macOS arm64.

## RTP stop outcome (issue #63, batch 4)

The first stop retains its state-change result and every queued/during-stop
bus error for the exclusive owner's consuming `Session::close`. Cancellation
remains void, cloneable and unable to consume that result. NULL bus auto-flush
is disabled; the stop checkpoint captures synchronous bus errors and waits
for in-flight handlers before publishing. Read and close share its lock, so
no reader takes an error already owned by stop. A borrowed DiagnosticSink receives each error domain, code and message before release,
including while a failed construction cleans up. Active bus failures return
GST_FLOW_CUSTOM_ERROR; bus_errors is only a count, never a reconstructed Error(-5).

`runtime/tests/build_rtp_stop.py` and the Rust
`close_reads_errors_after_a_cancellation_clone_stopped_first` regression
cover a failing NULL transition and queued/during-stop bus errors when
cancellation wins. The native regression cannot build on the original
source, which has no retained outcome or close API (exit 1). The private
native build and `build_rtp_stop.py` pass (exit 0); the consuming Rust
regression and all ten library tests pass (exit 0) on macOS arm64. Strict
all-target Clippy remains blocked by the same two diagnostics in unmodified
RTSP/SRTP code reproduced on the original pinned source (exit 101).

## Jitterbuffer fatal flow results (issue #63, batch 4)

When its source task pauses, a NOT_LINKED or fatal flow result below EOS
must reach the owner's bus. `gst_rtp_jitter_buffer_loop` is the sole source
loop and handles these results after unlocking, using `GST_ELEMENT_FLOW_ERROR`
as upstream's base parser does. EOS and FLUSHING retain their normal handling.

`GST_CHECKS=test_downstream_flow_error_reaches_bus meson test -C "$GOOD_BUILD"
--no-rebuild --print-errorlogs elements_rtpjitterbuffer` fails without the
patch (exit 1: no bus error for NOT_LINKED), and passes with it (exit 0).
The test synchronizes with the actual source task and checks five fatal
results, plus EOS and FLUSHING, through the bus. The whole affected suite,
`meson test -C "$GOOD_BUILD" --no-rebuild --print-errorlogs
elements_rtpjitterbuffer`, also passes (exit 0) on macOS arm64.

## Unused RTSP dispatch query (driver plan fork audit)

The owner-approved fork audit retires b6d8c35a9c under driver-plan Rules 8/18:
only the unused `Rtsp::pending_dispatch` and its C/FFI bridge are removed.
`request_begin` and `write_step` still return `Dispatch`; their existing C
checkpoints, `request_mode` and `gst_runtime_rtsp_write_step`, keep the native
sequence and actual write progress. No API or new checkpoint is added.
Upstream likewise returns the send result at the send call
(`subprojects/gst-plugins-good/gst/rtsp/gstrtspsrc.c:3125-3141`).

On macOS arm64, a temporary Rust API probe compiled with `rustc --emit=metadata`
calls `client.pending_dispatch()`: parent 5526f1ed00 compiles (the absence check
exits 1); the removal produces E0599 (the check exits 0). A native `nm -gU`
export probe likewise exits 1 on that parent's private artifact and 0 after
removal, while requiring both write admission and progress exports to remain.
These probes are temporary: the retired API shape gets no permanent test.

With the matching private native artifact, `cargo test --manifest-path
runtime/rust/Cargo.toml --locked -- --test-threads=2 --include-ignored` passes
all 32 tests (exit 0), including
`incremental_owned_request_and_declared_data_progress_while_read_is_partial`
and the independent FFmpeg test. The native `runtime/tests/rtsp_transport.c`
test passes (exit 0), including partial-write duplex progress and cancellation.
All-target strict Clippy and Rust fmt also pass (exit 0).

Landing must run Boundless `protocols::rtsp::` and `protocols::media`, including
RTSP-IO's `rtsp_inbound_and_state_progress_while_outbound_peer_is_not_draining`,
`bridge_preserves_io_cause_and_later_native_partial_response` and
`rtsp_close_interrupts_partial_response_and_joins_native_owner`, and RTSP-LATE's
`a_response_its_operation_stopped_waiting_for_is_an_event`.

## SDP metadata expansion (driver plan Rule 20)

A valid description could become `INVALID` when media × formats × fields
crossed b5bc00f5f8's aggregate entry or byte quotas. The owner-approved removal
uses the existing `gst_runtime_sdp_new` checkpoint: the Rust description reader
always constructs its opaque native description there. The added input metadata
counter and aggregate caps counters are removed together; the independent FFmpeg
fixture stays.

Upstream builds a separate caps structure for each format
(`subprojects/gst-plugins-base/gst-libs/gst/sdp/gstsdpmessage.c:3630-3818`).
`GstStructure` grows its own field array (`subprojects/gstreamer/gst/gststructure.c:169-228`);
the pinned GLib 2.86.3 `glib/garray.c:g_ptr_array_maybe_expand` limits a pointer
array's length, not the total fields or string bytes in its elements. Neither
provides an aggregate media × formats × fields capacity. The retained input
bounds already keep format indices below the native array/index capacities;
removing the cumulative counters leaves no aggregate arithmetic to overflow.
No replacement quota or failure API is introduced.

`media_feedback_is_retained_for_every_format` and
`long_feedback_names_are_retained_for_every_format` each exercise four media,
32 distinct payload types per media, and wildcard feedback attributes copied
to every format. Both fail with `INVALID` on 2dced6022d (exit 101), rather than
returning each format's Boolean fields; their assertions retain the complete
ordered fields and values. `independent_ffmpeg_pcmu_description_retains_actual_payload_mapping`
continues to check an independently generated description.

## Payload transforms through the RTP Session

The owner-approved split of eac7272d01 keeps `payload::Configuration`, `Format`
and `Frame`, their internal settings/frame conversion, and the native caps,
transform and frame helpers used by the production `rtp::Session` and
58029c7101. The helper error type becomes crate-private because no public
payload operation remains. The unused `payload::open`, Control/Input/Output
and their native create/write/read/stop/free owner path are removed; native
standalone new/push/pull/error/stop/free and the pipeline they owned have no
remaining production caller either.

Upstream's `rtpbin::create_session` creates and owns each RTP session
(`subprojects/gst-plugins-good/gst/rtpmanager/gstrtpbin.c:753-788`). The production
`gst_runtime_rtp_session_new` already owns its codec elements, built by the
retained shared `gst_runtime_payload_transform_new`; no second pipeline owner
is needed. Shared
caps and `gst_runtime_payload_frame_take/view/free` stay unchanged.

`runtime/rust/tests/payload.rs` now checks encoded PCMA/PCMU round trips,
sequence wrap, exact raw RTP, malformed input, pressure and cancellation through
`rtp::Session`. Both production Session regressions pass before removal on
2dced6022d (exit 0). `runtime/tests/payload.c` keeps seven Session codec round
trips, timestamps, MTU/SSRC/sequence checks, access-unit rejection, jitter pressure,
optimized-JPEG rejection before output and raw RTP/stop checks. Shared checks
formerly exercised by the standalone owner move to that Session path. The full
native harness retains independent FFmpeg pixel checks for its recovered frames.

## RTSP credential generations

A fixed connection credential prevented a caller's renewed value from reaching
later authentication exchanges. `configure_authentication_callback` supplies a
credential for ordinary requests at `Authentication::request`. Maintenance's
nonblocking supplier enters that same authentication checkpoint with prepared
material. A Digest request owns that acquired credential
through its challenge answer; nonce state stays with the authentication owner.
No callback is invoked for the answer. Boundless configures authentication in
`src/protocols/rtsp/mod.rs` and supplies maintenance material in `worker.rs`.
The Basic and Digest cases in `runtime/rust/tests/rtsp.rs` use that callback.
`keepalives_answer_with_the_connections_digest_session` allows one ordinary
acquisition for SETUP and checks two keepalive preparations. Neither 401
answer can acquire a fresh credential in either RTSP version.

The private `DueAnswer` alias keeps `take_due` within strict Clippy's type
complexity limit (Boundless #3828). The request, CSeq and challenge fields
stay in the same order. `a_401_answered_while_data_is_written_keeps_the_cseq_it_named`
checks the handoff when the writer is occupied.

On macOS arm64, the regression fixture using db8bcea522's existing fixed-source
constructor fails (exit 101): the next request carries `Basic first` after the
issuing value changes to `Basic second`. The callback fixture
`a_committed_generation_reaches_the_next_exchange` passes, and
`each_exchange_acquires_the_current_generation_and_its_answer_keeps_it` proves
one acquisition through a challenge and a new generation on the next exchange.
The occupied-writer regression `busy_admission_does_not_acquire_an_extra_generation`
fails before writer admission is moved ahead of callback acquisition (exit 101):
two unadmitted attempts acquire two extra generations. It covers both Basic and
Digest. The callback path now shares native `request_mode`'s writer-first
admission check through `gst_runtime_rtsp_request_admission`; busy attempts do
not acquire, and invalid connections retain their native error.
This adds the admission query to the private
native ABI. The Rust library, RTSP and keepalive suites and library/test Clippy
pass on macOS arm64.

The owned keepalive scheduler formerly invoked that synchronous callback on its
exclusive actor. A held Access Refresh therefore stopped unrelated media and
control progress. `maintain` now offers one selected `KeepaliveDue` to a
nonblocking supplier; pending preparation holds no writer or CSeq. Identity is
only the existing cancellation allocation plus scheduled instant, and the
original selection-time deadline covers preparation, write and response.
Cancellation/replacement before final admission discards preparation. Unadmitted
expiry/acquisition failure rejects only the cycle; admitted failures keep actual
dispatch and native invalidation. Prepared requests reuse the native admission
and authentication construction; their Digest answer keeps that same material.

This changes Boundless's own Rust scheduler, not upstream `rtspsrc`:
`gst_rtspsrc_send_keep_alive` constructs/sends its own keepalive and warns on
failure, with no Access Refresh. Its C transport, cancellation/flush, response
correlation and retry behavior are unchanged. The owned runtime keeps its
write-first admission, earliest due selection, active-session checks, response
events and dispatched timeout handling; it adds the distinct unstarted rejection
without restarting the original allowance.

`rtsp::keepalive::tests::pending_supply_keeps_reads_live_and_one_generation_through_challenge`
drives both versions' paired-stream reads, pending identity, one supplied Digest
generation and a fresh next cycle. `selected_supply_obeys_cancellation_replacement_and_original_deadline`
drives disable/replacement, final cancellation and error precedence, pre-dispatch
rejection and admitted timeout through a private native-clock seam. Boundless's
held-Refresh regressions cover the shared Request/maintenance preparation owner
and Program-visible media/control progress in the consumer's pin update.

On macOS arm64 with Rust 1.97, this work revision (based on `81e61dd4`) passes
both new native test families, existing keepalive integration tests, the
in-flight 401/CSeq regression and strict library/test Clippy (all exit 0).
The original `rtsp::authentication::tests::` filter selected zero tests and
provided no authentication unit-test evidence. A follow-up run of
`rtsp::authentication::generation_tests` selected and passed both credential
generation tests (exit 0). A negative control that restores the former synchronous
maintenance-source route fails the pending-supply regression (exit 101): the
ordinary source is called once while preparation is pending, where zero calls
are required. Restoring the seam passes. These results establish this native
checkpoint, not Linux/Windows or full Boundless acceptance.

## DTLS first failure

The connection reports every originating timer, SSL and SRTP export failure under
its lock before FAILED can be observed, even when the caller supplied no GError
output. The construction-only failure callback cannot be replaced or installed
after start/stop. The runtime's sole `fail_locked` setter retains the first
GError domain/code/message; consequences cannot replace it. The accessor lends
an immortal domain and copies at most the requested message bytes. Runtime-owned
output, key, application-data, close and fallback failures have distinct codes.
`gst_runtime_dtls_free` fences callbacks before freeing their data.

Regression evidence: `dtls_timeout.c` forces a timer failure before its later
READ consequence, checks the runtime slot, registration and an in-flight
callback across free. `dtls_owner.c` checks a real no-common-profile GError,
zero-capacity text and peer close-notify (CLOSED before generic PROCESS).
`rtp_stop.c` forces queue/handler ordering and the stop/free fence, both consumers
of a queued error and a failed construction. Rust RTP tests exercise the sink
lifetime through construction, cancellation and consuming close. These are
native-owner checks; they do not claim Boundless transport acceptance.

The W5-D5 native-owner regressions above pass on macOS arm64, including the
independent OpenSSL DTLS exporter/close-notify checks, deterministic callback
and bus-handler fences, and H264/H265 capacity failures. All seven payload
round trips preserve independent FFmpeg pixels for H264/H265/JPEG. The Rust
RTP/DTLS and payload/SDP owner tests and strict library/test Clippy pass; the
construction/stop fixture also passes with `--cfg rtp_stop_test`. The direct
construction fixture initializes the library explicitly, independently of test
ordering. These checks retain no optional Boundless diagnostic text.

## DTLS final failure read (W3-D5)

`gst_runtime_dtls_free` joins the timer callbacks with
`gst_dtls_connection_stop_and_join` and then destroys the first-failure slot.
A timer callback still running when the owner decides to dispose can record
the association's first failure during that join; a read before free misses
it and no read is possible after. Boundless's media close must carry that
failure, so the library needs a point after the fence and before free.

`gst_runtime_dtls_quiesce` calls the existing `stop_and_join` fence without
holding the runtime mutex (a running callback may take it) and frees nothing;
free is unchanged and its own call to the fence finds the pool already taken.
Rust `Association::quiesce(self) -> Quiesced` consumes the association, so a
stopped association cannot be started or used again; `Quiesced` offers only
`failure` and frees on drop. No flag, per-operation guard, close-notify or
second failure record is added.

Upstream (e55686cc) has no runtime layer: `GstDtlsConnection` stop and close
run under the connection mutex and its liveness owner
(`gstdtlsconnection.c:525–595`) and elements free the connection by unref. The
fence this patch reuses is the earlier fork patch's `stop_and_join`.

Regression: `dtls_timeout.c` holds a real timer callback in its failure
report, quiesces from another thread, and checks that quiesce waits for it,
that the fact is readable afterwards and that free then releases the native
state; a second case checks the output-cap fact survives quiesce and a healthy
association quiesces with no fact. The Rust test reads a verifier rejection
through `Quiesced` and a healthy handshake's empty slot.

On macOS arm64, from this patch's private static build: `dtls_timeout` exits
0 (both fence arms and the cap case) and `dtls_interop` exits 0; the Rust DTLS
tests (4) and strict library/test Clippy pass. These are native-owner checks;
Boundless's media close and establishment results are its own tests.

## RTSP body allocation failure (Boundless batch D, F7)

The runtime reader answers `GST_RTSP_ENOMEM` (-4) from three places in
`build_next`: a `Content-Length` past `content_length_limit` (the read limit
Boundless gives `gst_rtsp_connection_create_runtime_client`), received bytes
past `capture_limit` (that limit plus 64 KiB), and a failed `g_try_malloc` of a
body within the limit. Boundless answers the first two as the message limit
the program can raise. The third means the host is out of memory, where
raising the limit is the wrong next step, so the reader has to tell it apart.

Under `conn->runtime_io` only, a failed body allocation now answers
`GST_RTSP_RUNTIME_HOST_MEMORY` (-1002, defined beside the runtime reader's
API in `gstrtspconnection.h`; Rust `boundless_media::Error::HOST_MEMORY`).
Both limit branches keep `GST_RTSP_ENOMEM`. Upstream answers
`GST_RTSP_ENOMEM` for the allocation failure and for its own
`content_length_limit` (`build_next`'s body-length branch, unchanged here
outside the runtime reader), and logs "could not allocate body" for both;
non-runtime connections keep that.

`gst_rtsp_connection_set_runtime_body_allocator` sets the allocator a
runtime reader uses for a body (NULL keeps `g_try_malloc`). It exists only so
the native test can make that allocation fail; a host cannot be starved
reliably from a test.

Regression: `runtime/tests/rtsp_transport.c` `limits_and_memory` reads a
`Content-Length` past a 1024-byte limit (`GST_RTSP_ENOMEM`) and a body within
it whose allocator returns NULL (`GST_RTSP_RUNTIME_HOST_MEMORY`). On macOS
arm64, against this checkout's private gst-full build (`runtime/build_native.py`),
it aborts (exit 134, `-4 == -1002`) with the allocation branch answering
`GST_RTSP_ENOMEM` and passes (exit 0) with the patch, with the rest of
`rtsp_transport` passing. `cargo test --manifest-path runtime/rust/Cargo.toml
--locked -- --test-threads=2`, strict `cargo clippy --all-targets --locked --
-D warnings` and `cargo fmt --check` exit 0 against that artifact. Boundless
maps -1002 to `host_unavailable {facility: memory}` and -4 on receive to
`limit_exceeded {message_bytes}` in `media::native`.

## DTLS renegotiation refused (Boundless #915)

The runtime exports SRTP keys once per association: upstream
`GstDtlsConnection::openssl_poll` exports only while `keys_exported` is unset
(`subprojects/gst-plugins-bad/ext/dtls/gstdtlsconnection.c`; the same guard is
in upstream GStreamer). Received DTLS records still pass through `SSL_read`, so
an OpenSSL 3 client completes a rehandshake its server requests with
HelloRequest. RFC 5764 section 5.2 then has the peer protect its SRTP with the
new keys, while this side keeps the first set: the peer's media fails
authentication and is dropped, with the association still open.

`gst_runtime_dtls_create` sets `SSL_OP_NO_RENEGOTIATION` on the agent's
`SSL_CTX` (`runtime/gstruntimedtls.c`), before the connection creates its `SSL`
from that context. A HelloRequest is answered with a `no_renegotiation` warning
alert. An OpenSSL server takes that as fatal and sends `handshake_failure`
(`ssl/record/rec_layer_d1.c`), which ends the association through the existing
first-failure path; a peer that tolerates the refusal keeps the first keys on
both sides. The server role already refused client renegotiation (OpenSSL 3
requires `SSL_OP_ALLOW_CLIENT_RENEGOTIATION`), so it is unchanged. No
gst-plugins-bad file changes: upstream sets no renegotiation option and keeps
its one-time export.

Regression: `runtime/tests/dtls_owner.c` adds a renegotiation case per SRTP
profile against an independent OpenSSL DTLS server. After the first export, the
server sends HelloRequest with one handshake call and then drives its record
reader (`SSL_read`), relaying datagrams. It asserts the server's actual
refusal (`SSL_ERROR_SSL`, reason `SSL_R_NO_RENEGOTIATION`), relays the server's
fatal alert, and asserts the runtime's failed status and retained failure. The
case ends a baseline run only on an explicit second-handshake completion (a
changed server Finished with the server out of init), compares the server's new
exporter material with the runtime's first keys, and fails there.

On macOS arm64, against this checkout's private gst-full build
(`runtime/build_native.py`, OpenSSL 3.6.5) and the same `dtls_owner.c`: with
the option removed (a local baseline build), the first profile's case observes
the completed second handshake, finds the server's new SRTP exporter material
different from the runtime's first keys and stops there (exit 133, "the client
completed a peer-requested DTLS rehandshake"); with the option, all three
profiles pass the refused-renegotiation case, and `runtime/tests/full_native.py`
passes (exit 0).


## Retired incomplete-RTSP-EOF marker

The batch-C GST_RTSP_RUNTIME_INCOMPLETE value and builder-state remapping are
retired. The existing public rtsp::Client::receive_step returns the current
attempt's exact Message.raw on a terminal error. Native starts a fresh capture
for each attempt and returns limits/allocation errors separately. On EOF,
non-CR/LF bytes prove a message began; CR/LF alone is the preamble build_next
skips in STATE_START. Boundless rtsp::worker supplies that fact and its pending
response fact to ReceiveFailure::at_native, which preserves a handed-over bridge
failure first and otherwise calls network::failure for an unfinished receive.
This uses the public capture, without a second RTSP decoder.

Upstream build_next returns GST_RTSP_EEOF at both boundary and partial-message
EOF, and that behavior is restored. The incremental runtime keeps its public
capture API, normal CR/LF boundary handling, parser errors, capture/body limits,
completed messages and cancellation. Only Boundless chooses the failure code.

The regressions are Boundless
protocols::rtsp::tests::idle_eof_uses_public_message_bytes_without_a_native_marker,
protocols::rtsp::tests::state_validation::state_validation_rtsp_truncated_response_after_dispatch
and state_validation_rtsp_confirmed_response_survives_later_eof. Earlier native-
marker evidence at b775eb54b64c1607f8135099800f5e82dce7ad62 passed on macOS arm64;
the Boundless-only replacement is verified by the rebased integration run.

## Retired incremental RTSP write size patch

Boundless now limits the RTSP Body to 2,146,369,536 bytes. The private
writer's aggregate check, described under "Refused RTSP write keeps its
CSeq", bounds the serialized head and Body together. Darwin rejects an aggregate socket send above INT_MAX. Linux caps the
vectors at INT_MAX rounded down to a page boundary. GLib uses 32-bit Winsock
buffer lengths and byte counts on Windows.

The fork's incremental writer again uses the same vector write helper as
upstream GStreamer 1.28.9, with the private runtime's existing cursor,
partial-write and error handling. The runtime source and transport test
match the previous Boundless pin, `5ba474911f23`. Boundless's
`request_and_respond_write_the_exact_control_body_ceiling` verifies writes
on the Darwin socket and the refusal of a Body above the ceiling.
That test passed both isolated macOS arm64 attempts at Boundless
`5dcab9f8e3f94b9d37c1d264c5c4579eb1b76b46` with the restored writer.

## Refused RTSP write keeps its CSeq

The private incremental writer, `gst_rtsp_connection_write_begin`, compares
the complete serialization with the connection's aggregate limit, the Body
limit plus 64 KiB, and refuses an oversized message with `GST_RTSP_ENOMEM`
before writing a byte. Boundless uses that refusal as its single outbound
size check, because only the serialization includes the generated CSeq,
Date, Session, authentication and Content-Length fields
(`protocols::media::native::rtsp_write_refusal` answers it as
`limit_exceeded`). Serialization assigns a Request's CSeq, so the refusal
used to leave a gap before the next Request on a usable connection, where
RFC 7826 section 18.20 requires consecutive numbers. The size refusal now
returns the number it took. The Body-buffer length joins the same check,
so one refusal point covers both Body forms.

Upstream GStreamer 1.28.9 has no aggregate check in its blocking send:
`gst_rtsp_connection_send_messages_usec` serializes and writes, and a write
error keeps the consumed CSeq because bytes may have left. That error path
is unchanged here; only the refusal that precedes every write returns the
number. Upstream `gst_rtsp_watch_send_messages` likewise serializes before
its backlog refusal and keeps the number; the private runtime does not use
the watch.

The `refused_request_keeps_cseq` case in `runtime/tests/rtsp_transport.c`
refuses an oversized Request with nothing written and then checks CSeq 1
and 2 on the two following Requests. Boundless's
`request_and_respond_apply_the_native_aggregate_limit` checks the same
sequence through the RTSP driver.

At `04da43d463a870e737b8418cdbd506de8bf96dc1`, the private
`runtime/tests/rtsp_transport.c` suite, including `refused_request_keeps_cseq`,
passed on macOS arm64 against that source's native build. Boundless
`2c613a05e69de38afc38b75d0bc72dff8d329477` linked it and passed the RTSP,
media and declaration tests on macOS arm64 and Windows x64, five stress runs
of `request_and_respond_apply_the_native_aggregate_limit` on each, and both
isolated Darwin runs of `request_and_respond_write_the_exact_control_body_ceiling`,
whose live Request after the refused larger head carries CSeq 1.

## Retired H264/H265 dropped-extension backport

GStreamer 1.28.8 carries upstream MR !12389 (`cd9b775098`, `bf4c2760d1`,
`d395106ced`), so the three backported commits drop out of the 1.28.9
rebuild. `runtime/tests/depay_extensions.c` stays in
`runtime/tests/full_native.py` and now checks the release code.

## Upstream rtpsession checks these patches change

Upstream's gst-check suite `elements_rtpsession` fails 8 of its 125 checks on
this branch. Two patches cause all 8, and both are intended.

- **Negotiated profile is kept** ([Shared RTP session and SRTP
  state](runtime/README.md#shared-rtp-session-and-srtp-state)). Upstream's
  `rtp_session_request_early_rtcp` switches the session to AVPF whenever
  anything requests early RTCP. The fork keeps the negotiated profile: an
  AVP or SAVP session sends feedback only in a regular report already due
  within the request's delay. Upstream's checks never set `rtp-profile` and
  rely on that switch, so 7 fail. Five time out waiting for RTCP that is never
  sent: `test_request_pli`, `test_request_fir_after_pli_in_caps`,
  `test_request_nack`, `test_request_late_nack` and
  `test_twcc_recv_late_packet_fb_pkt_count_wrap`. Three expect 3 packets in a
  compound RTCP and find 2: `test_on_sending_nacks`,
  `test_request_nack_packing` and `test_request_nack_surplus`.
- **TWCC feedback is capped at 32 reports** ([Bound native media
  retention](#bound-native-media-retention)). Upstream queues every TWCC
  feedback buffer until it is sent. The fork drops the oldest above 32.
  `test_twcc_recv_late_packet_fb_pkt_count_wrap` queues feedback for 257 marked
  packets before reading any. With the profile switch restored it still times
  out, because the feedback it waits for has been dropped.

Evidence, all on Linux with the same session environment:

- Upstream tag 1.28.9 (`3ced45da`): all 125 checks pass (Boundless pool run
  `rt-e2876f30`).
- This branch: the 8 checks above fail.
- This branch with only the profile hunk reverted: only
  `test_twcc_recv_late_packet_fb_pkt_count_wrap` still fails.
- This branch with both the profile hunk and the TWCC cap reverted: all 125
  pass (`rt-c4e3a22d`).

In an AddressSanitizer build of this branch (`rt-241276b7`), the
`elements_rtpsession` suite exceeded meson's 180-second suite timeout and was
killed. The other three suites passed in that run: `elements_rtph264`,
`elements_rtph265` and `elements_rtpjitterbuffer`.

## H264 single NAL playback

The stock depayloader accepts single NAL units. The private receive caps
forced mode 1 at selection and again at session creation, preventing
Boundless RTSP playback with RFC 6184's default mode. Leave the receive
template open and check the direction in the private SDP selector.
`runtime/tests/sdp_selection.c` covers absent and explicit mode 0, mode 1
for both directions and refusal of interleaved mode 2. Recording still
requires mode 1 because the payloader can fragment frames.

A Ready binding can enter Recording after selection, even when SETUP
omits the mode. The private session retains the selected single-NAL
restriction and refuses frame submission before enqueue, leaving playback
available. Stock H264 payloading can fragment the frame and has no such
binding check. The sdp_selection send_after_selection cases exercise
default and explicit mode 0 and mode 1 after the selection has been freed.
Boundless RTSP reports the unsupported send on that binding.

## SETUP reply Transport extensions

Stock transport parsing ignores empty fields and warns on unknown
parameters. The private version check rejected both and retired the
control connection in take_final. Keep offer checks strict. On replies
allow empty separators and simple unquoted extensions, while retaining
version checks, recognized parameter validation and matching against
the offered alternatives. Quoted extensions could hide separators from
the simple split and still fail. Boundless RTSP relies on the selected
transport to bind and authorize media. The explicit_state exchanges in
runtime/tests/rtsp_transport.c exercise both versions and continue
through the next SETUP. versioned_transport covers invalid offers.

Match by parameter name before checking for a value. Stock parsing can
ignore a bare ssrc as unknown. The private reply path must not discard a
known source or mode constraint as an extension. The exception, an unreadable
single `ssrc` value, is recorded below.
invalid_setup_reply checks both versions refuse malformed flags and valued parameters,
including duplicates and names after an extension, before installation.

## JPEG admission for Boundless frame sends

Stock rtpjpegpay skips Huffman definitions and posts warnings for
unsupported sampling or missing quantization tables. Our stricter DHT
and scan check posts a stream error to avoid corrupt output. None of
these asynchronous outcomes gives Session::try_write_frame the refusal
it needs before queuing a command. The private admission runs the same
header reader on the owned buffer without changing payloader state,
publishing diagnostics or packetizing. A refusal returns a dedicated
flow code. Normal streaming keeps its warning and error paths. This
checks RTP representability of the header, not the entropy-coded image.
The payload test offers optimized JPEG and then standard JPEG to the
same sender. Boundless's JPEG MTU test covers sampling and table errors.
Stock rtpjpegpay transmits the first two tables and assumes the third
component can use the second. A different Cr table would change decoded
colour. At private admission compare precision and coefficients when
the selectors differ. The jpeg_rejection test covers identical contents
under different IDs, missing and different Cr tables and a valid next
frame. Stock streaming and warning handling are unchanged.
Our original Boolean validation lost the reader's reason. Private flow
results now distinguish the frame, scan, Huffman and quantization fields
at the deciding checks. Session::try_write_frame reports these reasons
to RTP and RTSP callers. jpeg_rejection checks Huffman counts, Cr table
presence, precision and coefficients, and subsequent delivery. There is
no change to upstream streaming errors, queue admission, retries or
shutdown. GStreamer 1.28.10 still lacks this private admission path.
Reassess when a released payloader exposes synchronous header validation.

## Inbound SRTP validation

The private libSRTP lock carries the duplex direction check. Its runtime_state
test covers restored RTP and SRTCP. The bridge passes cant_check through to
Boundless Session::prepare_inbound unchanged. Stock libSRTP has no runtime owner.

## Padded SSRC in RTSP 1.0 SETUP replies

The private version adapter removes leading SP and HTAB on a reply's
SSRC before calling the stock parser. A camera can right-align its
hexadecimal number. Boundless reports the parsed source and restricts
protected, RTX and reordered tracks to it.
Upstream 1.28.10 still rejects the padding. Keep its numeric check and
the existing offer, list and version 2 width rules. rtsp_transport tests
both versions and malformed values. No change to session expiry, socket
lifetime or retry. Reassess when the upstream parser accepts this spelling.

## Unreadable SSRC in RTSP 1.0 SETUP replies

Cameras and media servers answer SETUP with `ssrc=0x6f7c` (Rubetek) or
decimal digits that overflow a 32-bit value when read as hexadecimal, such as
937239728 (ibaRTSPServer) and 1795485302 (Hikam). Shorter decimal digits read
as another number. Upstream 1.28.1 and later
(722dcf16), 1.28.10 and bb8e652861 included, fail the whole Transport there;
1.28.0 and earlier read a prefix with strtoul. Here that failure reached
take_final and ended the control connection with every track on it. Carrying
media needs no SSRC, so one plain value that is no SSRC now counts as not
given, and the connection goes on. No number is made up from it.

parse_transport takes a flag that parse_version sets only for a 1.0 reply. The
public gst_rtsp_transport_parse, offers and 2.0 stay strict. So do duplicates,
a bare name, lists and quoted values, where a separator could be hidden.
Nothing else about closing, deadlines, retries or cancellation changes. SRTP
still authenticates and a declared RTX map still applies without a named source.
Boundless rtsp/worker.rs reads the transport, and rtsp/media.rs binds without
a source list. unreadable_ssrc_reply, versioned_transport and
invalid_setup_reply in `runtime/tests/rtsp_transport.c` cover the accepted
values, the next SETUP and the refusals (Boundless #4008).

GStreamer's AGENTS.md bans reports and patches written by an agent, so none was
sent. On an upgrade recheck the split into parameters, the duplicate check and
both version checks. Retire this when upstream accepts such a reply without
inventing a number and without loosening requests.

## Match an appended relative media control

Boundless bindMedia checks the track already selected by SETUP. Upstream
1.28.10 has no private selector. Keep URI resolution and also compare
a relative track appended to the full base, preserving its scheme, host,
port and query. No authority substitution or new request occurs. The
sdp_selection fixture checks both spellings and changed origins and
queries. Refusal, deadlines and cancellation are otherwise unchanged.

## Accept camera session metadata at SDP selection

The private precheck rejected bodies the upstream 1.28.10 parser reads.
Allow unordered fields within scope, missing session metadata and
noncanonical origin text on media descriptions. Ignore a vendor format
name only outside the selected RTP section. Preserve original fields,
line and token bounds, singleton rules and the control, direction,
payload, clock, feedback and certificate checks used by bindMedia.
Boundless #4016 also needs incomplete connection fields, nonstandard
times, empty lines, trailing media padding and application subtypes.
Pass only media lines and attributes to the upstream caps reader. Keep
the original fields and scopes for the Rust description, including
charset conversion. Check the integers read as signed by the caps
reader. The temporary view is released before building caps.

For a sole stream without either control reference, explicit selection
must match the base itself. A missing reference in a multi-stream body
still fails. Plain selection refuses key requirements in either active
scope. No changes to network or cleanup. runtime/tests/sdp_selection.c
covers these cases, unrelated sections, parser bounds and format order.
The callers are rtsp/camera.rs and rtsp/media.rs in Boundless. Recheck
the parser's numeric reads and the caps inputs on GStreamer upgrades.

## AAC descriptions that servers write

The selector, which upstream lacks, required `streamtype=5` from every AAC
section. RFC 3640 section 4.1 asks for it, but Wowza and FFmpeg omit it, and the
encoding name, config, mode and AU layout already decide how to read a frame.
An absent value now passes and another one still fails. LIVE555 senders write
`mode=AAC_hbr`, and upstream's rtpmp4gdepay template knows only `AAC-hbr` and
`aac-hbr`, so the selected caps of an AAC payload carry `AAC-hbr`. The SDP text and the
fields Boundless reads are unchanged, as are config, sizelength, indexlength
and indexdeltalength. Receiving and recording share the selector.
`runtime/tests/sdp_selection.c` covers both and the refusals. Boundless
rtsp/media.rs bindMedia relies on it (Boundless #4017). Recheck the template
when GStreamer moves.

## Project encoded sender reports onto one frame timeline

The runtime supplied Program PTS where the session assumed pipeline time.
Share the first admitted frame's PTS and NTP mapping across encoded senders
in one Process. Use it only for sender report interpolation on that source.
Raw packets, incoming timestamps, scheduling and wire RTP offsets are unchanged.
This is a runtime integration defect. Retire the hook when the session
accepts an external frame timeline. runtime/tests/frame_timeline.c compares
actual reports at equal PTS and at unequal PTS with staggered admission.

## Release only the head gap under reorder pressure

Our smaller packet and byte guards expose upstream's full-queue wait
during ordinary video. Forcing all timers can skip later gaps, or keep
rescheduling RTX while the output task sleeps. On either side of the queue
insert the normal lost item for just the blocking range and retire its
repair timers. Wake output at capacity and input on a pop. Preserve startup
release, downstream failures, normal expiry, flushing and stop. Pass direct
RTP and RTSP the sequence range, latency, queue use and request count.
The 32-entry native notice queue reports overwritten notices with the next
one. runtime/tests/rtp_faststart.c drives a held consumer with and without
RTX and checks the lost event, pressure facts, discontinuity and stop.

Pressure attribution uses the SSRCs of the last ordered packet and the
queued packet beyond the hole. Either side can be unknown, and differing
sources do not identify one sender. The held-output rtp_faststart fixture
checks a later arrival from another source, a transition at the gap,
surviving packet identities, RTX and overwritten pressure notices.
Retire the private pressure path when the upstream queue can release just
the blocking range under both item and byte limits and report its evidence
without extending later repair deadlines.

## Require three RTSP status digits before classifying replies

Upstream accepts numeric prefixes and codes below 100. The runtime RTSP
worker can then wait through an invalid reply as though it were provisional.
Use the existing parse error and capture path. Keep timeout and close handling.
runtime/tests/rtsp_transport.c sends malformed statuses ahead of a valid reply
on the same CSeq. Retire when upstream enforces the status grammar.

## Keep an empty Supported list in runtime RTSP heads

Upstream omits an empty list. Preserve presence for Boundless server request
events and replies. Other headers and nonempty feature parsing are unchanged.
runtime/tests/rtsp_transport.c checks both directions. Retire when upstream
distinguishes this field from absence.

## Verify negotiated H.264 output before closing

The private SDP fixture submitted an IDR alone. Without SPS and PPS the
payloader could fail caps negotiation after admission. Close sometimes
won that race. Use the parameter sets from the Server recording regression
and require the final marked IDR fragment before freeing the mode-1 session.
The mode-0 refusals and all diagnostic checks remain in sdp_selection.

## Prove write pressure before stopping a session

The private rtp_session and rtp_feedback fixtures used delays as evidence
of a blocked writer. Wait for the real full input result on RTP or RTCP
and join the producer after stop. It must observe flushing. The Server's
direct and RTSP workers depend on this stop path under unread output.
These tests do not assert a machine-specific shutdown speed.

## Test ordered RTP drain independently of playout time

Boundless drains accepted media before reporting the output end. The
private rtp_session test ends input before its first read and checks all
three packets in order, with no premature end. A packet that has already
reached the sink is valid even if the test thread was delayed.

## Let the Server fixture advance its RTSP maintenance clock

The private maintenance deadline starts before the first write step.
The Server keepalive timeout test must observe the peer reading the probe
before it expires that deadline. Share the existing native test clock
under test-support for keepalive_timeout_retains_track_state. Default
builds still use Instant and keep the original scheduling and expiry rules.

## Bound pending retransmissions and preserve periodic reports

Direct RTP and RTSP use the same native feedback and report engine.

- Upstream rtprtxsend never reports its delivery queue full. Count actual
  buffer sizes and apply backpressure on the next push at 32 visible items
  or 2 MiB. This queue holds requested retransmissions separately from the
  original packet cache. The RTCP input can wait for downstream space.
  Session stop flushes the sender before joining the pipeline.
  rtp_feedback exercises repair and stop with unread output under repeated
  NACK input. It does not measure the byte threshold separately.
- Upstream rtp_session_next_timeout chooses a pending early time even
  when the regular check comes first. is_rtcp_time labels a report early
  whenever an early time exists. Use the earlier deadline and label it
  early only if it precedes the regular one. Otherwise repeated requests
  can starve full report blocks. rtp_session checks reception reports with
  repeated early requests and again in periodic mode without requests.

Recheck each difference against upstream on upgrade. These changes keep
native cancellation, packet ownership and report interval calculation.
