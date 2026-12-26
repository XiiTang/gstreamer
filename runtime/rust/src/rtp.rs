//! One exclusive, nonblocking RTP/RTCP session owner for a declared transport.
//! The native engine owns sources, packet accounting and RTCP scheduling.
use std::{
    cell::Cell,
    ffi::{CStr, c_char, c_void},
    marker::PhantomData,
    ptr::NonNull,
    sync::Arc,
    time::Duration,
};
#[derive(Clone, Copy)]
pub struct Configuration<'a> {
    pub ssrc: u32,
    pub payload_type: u8,
    pub clock_rate: u32,
    pub probation: u32,
    pub reports: Option<Duration>,
    pub avpf: bool,
    pub feedback: Option<&'a Feedback>,
    pub bandwidth_bps: Option<u64>,
    pub payload: Option<&'a crate::payload::Configuration<'a>>,
    pub reorder_latency: Option<Duration>,
    pub negotiated: Option<&'a crate::sdp::Selection>,
}
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Rtx {
    pub payload_type: u32,
    pub ssrc: u32,
    pub peer_ssrc: u32,
    pub peer_rtx_ssrc: u32,
    pub cache_packets: u32,
    pub cache_time_ms: u32,
}
#[derive(Clone, Copy, Debug)]
pub struct Feedback {
    pub nack: bool,
    pub pli: bool,
    pub fir: bool,
    pub rtx: Option<Rtx>,
}
#[derive(Clone, Copy, Debug)]
pub enum FeedbackRequest {
    Nack {
        ssrc: u32,
        sequence: u16,
        max_delay: Duration,
    },
    PictureLoss {
        ssrc: u32,
    },
    FullIntraRequest {
        ssrc: u32,
    },
}
#[derive(Debug, Clone, Copy)]
#[repr(i32)]
pub enum Input {
    SendRtp = 0,
    ReceiveRtp = 1,
    ReceiveRtcp = 2,
}
#[derive(Debug, Clone, Copy)]
#[repr(i32)]
pub enum Output {
    SendRtp = 0,
    ReceiveRtp = 1,
    SendRtcp = 2,
}
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Error(pub i32);
impl Error {
    pub const BUS: Self = Self(-100);
}
impl std::fmt::Display for Error {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(f, "Native RTP flow result {}", self.0)
    }
}
impl std::error::Error for Error {}
/// The exact native state-change result retained by stop.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(i32)]
pub enum StateChangeReturn {
    Failure = 0,
    Success = 1,
    Async = 2,
    NoPreroll = 3,
}
/// One stop's outcome, even when a Cancellation clone initiated it.
#[derive(Debug, PartialEq, Eq)]
pub struct StopOutcome {
    pub state_change: StateChangeReturn,
    /// Count only; each fact was offered to the sink before release.
    pub bus_errors: usize,
}
#[repr(C)]
#[derive(Default)]
struct RawStopOutcome {
    state_change: i32,
    bus_errors: usize,
}
#[repr(C)]
pub(crate) struct Settings {
    ssrc: u32,
    payload_type: u32,
    clock_rate: u32,
    probation: u32,
    rtcp_min_interval: u64,
    reports: i32,
    avpf: i32,
    feedback: u32,
    rtx: *const Rtx,
    payload: *const crate::payload::Settings,
    reorder: i32,
    latency_ms: u32,
    bandwidth_bps: f64,
    negotiated_caps: *const c_void,
}
/// A value of the native session statistics, as the GType it holds names it.
#[derive(Clone, Debug, PartialEq)]
pub enum Statistic {
    Int(i32),
    Uint(u32),
    Int64(i64),
    Uint64(u64),
    Double(f64),
    Boolean(bool),
    String(String),
    Structure(Statistics),
    List(Vec<Statistic>),
}
/// A native statistics structure: its name, and its fields named as GStreamer
/// names them, in the structure's order.
#[derive(Clone, Debug, Default, PartialEq)]
pub struct Statistics {
    pub name: String,
    pub fields: Vec<(String, Statistic)>,
}
impl Statistics {
    pub fn get(&self, name: &str) -> Option<&Statistic> {
        self.fields
            .iter()
            .find_map(|(field, value)| (field == name).then_some(value))
    }
}
#[repr(C)]
struct RawStatistic {
    kind: u32,
    name: *const c_char,
    integer: i64,
    unsigned_integer: u64,
    number: f64,
    boolean: i32,
    text: *const c_char,
}
/// Assembles the native walk's open/value/end sequence into one tree.
#[derive(Default)]
struct StatisticsBuilder {
    open: Vec<(Option<String>, Statistic)>,
    done: Option<Statistics>,
    invalid: bool,
}
impl StatisticsBuilder {
    fn text(pointer: *const c_char) -> Option<String> {
        if pointer.is_null() {
            return None;
        }
        let text = unsafe { CStr::from_ptr(pointer) }.to_str().ok()?;
        Some(text.to_owned())
    }
    fn add(&mut self, raw: &RawStatistic) -> Option<()> {
        let name = match raw.name.is_null() {
            true => None,
            false => Some(Self::text(raw.name)?),
        };
        let value = match raw.kind {
            0 => Statistic::Int(i32::try_from(raw.integer).ok()?),
            1 => Statistic::Uint(u32::try_from(raw.unsigned_integer).ok()?),
            2 => Statistic::Int64(raw.integer),
            3 => Statistic::Uint64(raw.unsigned_integer),
            4 => Statistic::Double(raw.number),
            5 => Statistic::Boolean(raw.boolean != 0),
            6 => Statistic::String(Self::text(raw.text)?),
            7 => {
                let structure = Statistics {
                    name: Self::text(raw.text)?,
                    fields: Vec::new(),
                };
                self.open.push((name, Statistic::Structure(structure)));
                return Some(());
            }
            8 => {
                self.open.push((name, Statistic::List(Vec::new())));
                return Some(());
            }
            9 => {
                let (name, value) = self.open.pop()?;
                if self.open.is_empty() {
                    // The outer structure, which no field names.
                    let (None, Statistic::Structure(statistics)) = (name, value) else {
                        return None;
                    };
                    return self.done.replace(statistics).is_none().then_some(());
                }
                return self.place(name, value);
            }
            _ => return None,
        };
        self.place(name, value)
    }
    /// A field takes its name inside a structure; a list element has none.
    fn place(&mut self, name: Option<String>, value: Statistic) -> Option<()> {
        match (self.open.last_mut()?, name) {
            ((_, Statistic::Structure(structure)), Some(name)) => {
                structure.fields.push((name, value))
            }
            ((_, Statistic::List(list)), None) => list.push(value),
            _ => return None,
        }
        Some(())
    }
}
unsafe extern "C" fn visit_statistic(raw: *const RawStatistic, user_data: *mut c_void) -> i32 {
    let builder = unsafe { &mut *user_data.cast::<StatisticsBuilder>() };
    if builder.add(unsafe { &*raw }).is_none() {
        builder.invalid = true;
        return 1;
    }
    0
}
unsafe extern "C" {
    #[cfg(feature = "test-support")]
    fn gst_runtime_rtp_session_is_avpf(session: *mut c_void) -> i32;
    fn gst_runtime_rtp_session_new(
        settings: *const Settings,
        sink: *const RawSink,
        wake: crate::notify::Notify,
    ) -> *mut c_void;
    #[cfg(feature = "test-support")]
    fn gst_runtime_rtp_session_new_with_test_faststart(
        settings: *const Settings,
        sink: *const RawSink,
        wake: crate::notify::Notify,
    ) -> *mut c_void;
    fn gst_runtime_rtp_session_try_write(
        session: *mut c_void,
        port: i32,
        data: *const u8,
        length: usize,
    ) -> i32;
    fn gst_runtime_rtp_session_try_write_frame(
        session: *mut c_void,
        data: *const u8,
        length: usize,
        pts: u64,
        duration: u64,
    ) -> i32;
    fn gst_runtime_rtp_session_write_timed(
        session: *mut c_void,
        data: *const u8,
        length: usize,
        pts: u64,
        duration: u64,
        anchored: i32,
        origin: *mut u64,
    ) -> i32;
    fn gst_runtime_rtp_session_pressure(session: *mut c_void, out: *mut Pressure) -> i32;
    fn gst_runtime_rtp_session_pull(
        session: *mut c_void,
        port: i32,
        timeout: u64,
        frame: *mut *mut c_void,
    ) -> i32;
    fn gst_runtime_rtp_session_end_input(session: *mut c_void, port: i32) -> i32;
    fn gst_runtime_rtp_session_output_ended(session: *mut c_void, port: i32) -> i32;
    fn gst_runtime_rtp_session_report(session: *mut c_void, delay: u64) -> i32;
    fn gst_runtime_rtp_session_feedback(
        session: *mut c_void,
        kind: u32,
        ssrc: u32,
        sequence: u16,
        delay: u64,
    ) -> i32;
    fn gst_runtime_rtp_session_statistics(
        session: *mut c_void,
        visitor: unsafe extern "C" fn(*const RawStatistic, *mut c_void) -> i32,
        user_data: *mut c_void,
    ) -> i32;
    fn gst_runtime_rtp_session_stop(session: *mut c_void);
    fn gst_runtime_rtp_session_close(session: *mut c_void, outcome: *mut RawStopOutcome) -> i32;
    fn gst_runtime_rtp_session_free(session: *mut c_void);
}
/// The first native bus fact, offered once under the native stop lock.
/// Must not block on anything that waits for the session.
pub trait DiagnosticSink: Send + Sync + 'static {
    fn offer(&self, fact: crate::Fact, message: &[u8]);
}
#[repr(C)]
struct RawSink {
    offer: unsafe extern "C" fn(*mut c_void, *const c_char, i32, *const c_char, usize),
    data: *mut c_void,
}
unsafe extern "C" fn offer(
    data: *mut c_void,
    domain: *const c_char,
    code: i32,
    message: *const c_char,
    length: usize,
) {
    let _ = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        let sink = unsafe { &*data.cast::<Arc<dyn DiagnosticSink>>() };
        sink.offer(
            crate::Fact {
                // GLib's quark strings have process lifetime.
                domain: unsafe { CStr::from_ptr(domain) },
                code,
            },
            unsafe { std::slice::from_raw_parts(message.cast(), length) },
        );
    }));
}
fn raw_sink(sink: &Arc<dyn DiagnosticSink>) -> RawSink {
    RawSink {
        offer,
        data: std::ptr::from_ref(sink).cast_mut().cast(),
    }
}
struct Inner {
    raw: NonNull<c_void>,
    _sink: Box<Arc<dyn DiagnosticSink>>,
}
// Only cancellation is shared; all data and state entry points require the
// unique Session. Native stop is designed to run concurrently with them.
unsafe impl Send for Inner {}
unsafe impl Sync for Inner {}
impl Drop for Inner {
    fn drop(&mut self) {
        unsafe { gst_runtime_rtp_session_free(self.raw.as_ptr()) }
    }
}
pub struct Session {
    inner: Arc<Inner>,
    _exclusive: PhantomData<Cell<()>>,
}
#[derive(Clone)]
pub struct Cancellation(Arc<Inner>);
impl Cancellation {
    pub fn cancel(&self) {
        unsafe { gst_runtime_rtp_session_stop(self.0.raw.as_ptr()) }
    }
}
impl Drop for Session {
    fn drop(&mut self) {
        self.cancellation().cancel();
    }
}
pub(crate) fn with_settings<T>(
    c: &Configuration<'_>,
    apply: impl FnOnce(&Settings) -> T,
) -> Result<T, Error> {
    let mut settings = Settings {
        ssrc: c.ssrc,
        payload_type: c.payload_type.into(),
        clock_rate: c.clock_rate,
        probation: c.probation,
        rtcp_min_interval: c
            .reports
            .map_or(Ok(0), |v| u64::try_from(v.as_nanos()))
            .map_err(|_| Error(-5))?,
        reports: i32::from(c.reports.is_some()),
        avpf: i32::from(c.avpf || c.feedback.is_some()),
        feedback: c.feedback.map_or(0, |f| {
            u32::from(f.nack) | (u32::from(f.pli) << 1) | (u32::from(f.fir) << 2)
        }),
        rtx: c
            .feedback
            .and_then(|f| f.rtx.as_ref())
            .map_or(std::ptr::null(), |r| r),
        bandwidth_bps: c.bandwidth_bps.unwrap_or(0) as f64,
        negotiated_caps: c
            .negotiated
            .map_or(std::ptr::null(), |selection| selection.as_ptr()),
        payload: std::ptr::null(),
        reorder: i32::from(c.reorder_latency.is_some()),
        latency_ms: c
            .reorder_latency
            .map_or(Ok(0), |d| u32::try_from(d.as_millis()))
            .map_err(|_| Error(-5))?,
    };
    let result = match c.payload {
        Some(payload) => crate::payload::with_settings(payload, |native| {
            settings.payload = native;
            apply(&settings)
        })
        .map_err(|_| Error(-5))?,
        None => apply(&settings),
    };
    Ok(result)
}
/// Shared by the encoded senders on one Program clock.
#[derive(Default)]
pub struct FrameTimeline(std::sync::Mutex<Option<u64>>);

#[derive(Default, Debug)]
#[repr(C)]
pub struct Pressure {
    pub previous: u32,
    pub next: u32,
    pub have_previous: u32,
    pub have_next: u32,
    pub first: u32,
    pub missing: u32,
    pub latency_ms: u32,
    pub queued: u32,
    pub bytes: u32,
    pub retries: u32,
    pub omitted: u32,
}
impl Session {
    pub fn pressure(&mut self) -> Option<Pressure> {
        let mut fact = Pressure::default();
        (unsafe { gst_runtime_rtp_session_pressure(self.inner.raw.as_ptr(), &mut fact) } != 0)
            .then_some(fact)
    }
    #[cfg(feature = "test-support")]
    pub fn is_avpf(&self) -> bool {
        unsafe { gst_runtime_rtp_session_is_avpf(self.inner.raw.as_ptr()) != 0 }
    }

    pub fn new(
        c: Configuration<'_>,
        sink: Arc<dyn DiagnosticSink>,
        notify: impl Fn() + Send + Sync + 'static,
    ) -> Result<Self, Error> {
        Self::construct(c, sink, notify, gst_runtime_rtp_session_new)
    }
    /// Functional reordering/repair fixtures only. Requires reordering and sets
    /// native faststart-min-packets=1 before PLAYING; the configured missing-packet
    /// window and normal error, notification and stop ownership remain unchanged.
    #[cfg(feature = "test-support")]
    pub fn new_with_test_faststart(
        c: Configuration<'_>,
        sink: Arc<dyn DiagnosticSink>,
        notify: impl Fn() + Send + Sync + 'static,
    ) -> Result<Self, Error> {
        if c.reorder_latency.is_none() {
            return Err(Error(-5));
        }
        Self::construct(
            c,
            sink,
            notify,
            gst_runtime_rtp_session_new_with_test_faststart,
        )
    }
    fn construct(
        c: Configuration<'_>,
        sink: Arc<dyn DiagnosticSink>,
        notify: impl Fn() + Send + Sync + 'static,
        constructor: unsafe extern "C" fn(
            *const Settings,
            *const RawSink,
            crate::notify::Notify,
        ) -> *mut c_void,
    ) -> Result<Self, Error> {
        crate::initialize();
        let sink = Box::new(sink);
        let raw_sink = raw_sink(&sink);
        let raw = with_settings(&c, |settings| unsafe {
            constructor(settings, &raw_sink, crate::notify::Notify::new(notify))
        })?;
        let raw = NonNull::new(raw).ok_or(Error(-5))?;
        Ok(Self {
            inner: Arc::new(Inner { raw, _sink: sink }),
            _exclusive: PhantomData,
        })
    }
    pub fn cancellation(&self) -> Cancellation {
        Cancellation(self.inner.clone())
    }
    /// Stop once and consume the retained result. A cancellation handle may
    /// outlive this owner, but cannot consume its outcome or restart the session.
    pub fn close(self) -> StopOutcome {
        let mut raw = RawStopOutcome::default();
        let result = unsafe { gst_runtime_rtp_session_close(self.inner.raw.as_ptr(), &mut raw) };
        assert_eq!(result, 0, "exclusive RTP stop outcome already consumed");
        StopOutcome {
            state_change: match raw.state_change {
                0 => StateChangeReturn::Failure,
                1 => StateChangeReturn::Success,
                2 => StateChangeReturn::Async,
                3 => StateChangeReturn::NoPreroll,
                _ => unreachable!("invalid native state-change return"),
            },
            bus_errors: raw.bus_errors,
        }
    }
    /// False means bounded native input pressure; no bytes were admitted.
    pub fn try_write(&mut self, port: Input, packet: &[u8]) -> Result<bool, Error> {
        match unsafe {
            gst_runtime_rtp_session_try_write(
                self.inner.raw.as_ptr(),
                port as _,
                packet.as_ptr(),
                packet.len(),
            )
        } {
            0 => Ok(true),
            1 => Ok(false),
            code => Err(Error(code)),
        }
    }
    /// Share the first admitted frame's PTS to NTP mapping. Once initialized,
    /// independent senders need no serialization across native admission.
    pub fn try_write_timed(
        &mut self,
        timeline: &FrameTimeline,
        bytes: &[u8],
        pts: u64,
        duration: Option<u64>,
    ) -> Result<bool, Error> {
        let guard = timeline.0.lock().unwrap();
        let mut origin = guard.unwrap_or_default();
        let mut first = guard.is_none().then_some(guard);
        match unsafe {
            gst_runtime_rtp_session_write_timed(
                self.inner.raw.as_ptr(),
                bytes.as_ptr(),
                bytes.len(),
                pts,
                duration.unwrap_or(u64::MAX),
                i32::from(first.is_none()),
                &mut origin,
            )
        } {
            0 => {
                if let Some(ref mut slot) = first {
                    **slot = Some(origin);
                }
                Ok(true)
            }
            1 => Ok(false),
            code => Err(Error(code)),
        }
    }
    pub fn try_write_frame(
        &mut self,
        bytes: &[u8],
        pts: u64,
        duration: Option<u64>,
    ) -> Result<bool, Error> {
        match unsafe {
            gst_runtime_rtp_session_try_write_frame(
                self.inner.raw.as_ptr(),
                bytes.as_ptr(),
                bytes.len(),
                pts,
                duration.unwrap_or(u64::MAX),
            )
        } {
            0 => Ok(true),
            1 => Ok(false),
            code => Err(Error(code)),
        }
    }
    pub fn try_read(&mut self, port: Output) -> Result<Option<crate::payload::Frame>, Error> {
        let mut raw = std::ptr::null_mut();
        match unsafe {
            gst_runtime_rtp_session_pull(self.inner.raw.as_ptr(), port as _, 0, &mut raw)
        } {
            0 => unsafe { crate::payload::take_frame(raw) }
                .map(Some)
                .map_err(|_| Error(-5)),
            1 => Ok(None),
            code => Err(Error(code)),
        }
    }
    /// Ends `port`'s input: what it accepted before still flows through
    /// the session, then end-of-stream.
    pub fn end_input(&mut self, port: Input) -> Result<(), Error> {
        match unsafe { gst_runtime_rtp_session_end_input(self.inner.raw.as_ptr(), port as _) } {
            0 => Ok(()),
            code => Err(Error(code)),
        }
    }
    /// Whether `port`'s output reached end-of-stream with every frame before
    /// it read.
    pub fn output_ended(&mut self, port: Output) -> bool {
        unsafe { gst_runtime_rtp_session_output_ended(self.inner.raw.as_ptr(), port as _) != 0 }
    }
    pub fn report(&mut self, max_delay: Duration) -> Result<bool, Error> {
        let delay = u64::try_from(max_delay.as_nanos()).map_err(|_| Error(-5))?;
        Ok(unsafe { gst_runtime_rtp_session_report(self.inner.raw.as_ptr(), delay) } != 0)
    }
    pub fn feedback(&mut self, request: FeedbackRequest) -> Result<bool, Error> {
        let (kind, ssrc, sequence, delay) = match request {
            FeedbackRequest::Nack {
                ssrc,
                sequence,
                max_delay,
            } => (
                1,
                ssrc,
                sequence,
                u64::try_from(max_delay.as_nanos()).map_err(|_| Error(-5))?,
            ),
            FeedbackRequest::PictureLoss { ssrc } => (2, ssrc, 0, 0),
            FeedbackRequest::FullIntraRequest { ssrc } => (4, ssrc, 0, 0),
        };
        match unsafe {
            gst_runtime_rtp_session_feedback(self.inner.raw.as_ptr(), kind, ssrc, sequence, delay)
        } {
            0 => Ok(false),
            1 => Ok(true),
            code => Err(Error(code)),
        }
    }
    /// The native session statistics as typed fields; a value of a type no
    /// `Statistic` names fails rather than being dropped or written as text.
    pub fn statistics(&mut self) -> Result<Statistics, Error> {
        let mut builder = StatisticsBuilder::default();
        let result = unsafe {
            gst_runtime_rtp_session_statistics(
                self.inner.raw.as_ptr(),
                visit_statistic,
                (&raw mut builder).cast(),
            )
        };
        match (result, builder) {
            (
                0,
                StatisticsBuilder {
                    done: Some(statistics),
                    invalid: false,
                    ..
                },
            ) => Ok(statistics),
            (code, _) if code < 0 => Err(Error(code)),
            _ => Err(Error(-5)),
        }
    }
}
#[cfg(test)]
mod tests {
    use super::*;
    #[derive(Default)]
    pub struct Recording(std::sync::Mutex<Vec<(String, i32)>>);
    impl DiagnosticSink for Recording {
        fn offer(&self, fact: crate::Fact, _message: &[u8]) {
            self.0
                .lock()
                .unwrap()
                .push((fact.domain.to_string_lossy().into_owned(), fact.code));
        }
    }
    impl Recording {
        pub fn assert_none(&self) {
            assert_eq!(
                self.count(),
                0,
                "unexpected native bus error: {:?}",
                self.first()
            );
        }
        pub fn first(&self) -> Option<(String, i32)> {
            self.0.lock().unwrap().first().cloned()
        }
        pub fn count(&self) -> usize {
            self.0.lock().unwrap().len()
        }
    }

    #[cfg(rtp_stop_test)]
    #[test]
    fn close_reads_errors_after_a_cancellation_clone_stopped_first() {
        unsafe extern "C" {
            fn test_rtp_stop_new(
                failure: i32,
                queued: u32,
                during: u32,
                sink: *const RawSink,
            ) -> *mut c_void;
            fn test_rtp_stop_allow_free(session: *mut c_void);
        }
        for failure in [false, true] {
            let rec = Arc::new(Recording::default());
            let sink: Box<Arc<dyn DiagnosticSink>> = Box::new(rec.clone());
            let raw_sink = raw_sink(&sink);
            let raw = unsafe { test_rtp_stop_new(i32::from(failure), 2, 3, &raw_sink) };
            let session = Session {
                inner: Arc::new(Inner {
                    raw: NonNull::new(raw).unwrap(),
                    _sink: sink,
                }),
                _exclusive: PhantomData,
            };
            let cancellation = session.cancellation();
            cancellation.clone().cancel();
            let outcome = session.close();
            assert_eq!(
                outcome.state_change,
                if failure {
                    StateChangeReturn::Failure
                } else {
                    StateChangeReturn::Success
                }
            );
            assert_eq!(outcome.bus_errors, 5);
            assert_eq!(rec.count(), 1);
            assert_eq!(rec.first(), Some(("gst-stream-error-quark".into(), 7)));
            cancellation.cancel();
            unsafe { test_rtp_stop_allow_free(raw) };
        }
    }
    #[test]
    fn feedback_abi_enforces_capabilities_and_mapping() {
        let rec = Arc::new(Recording::default());
        let feedback = Feedback {
            nack: true,
            pli: true,
            fir: true,
            rtx: Some(Rtx {
                payload_type: 97,
                ssrc: 70,
                peer_ssrc: 8,
                peer_rtx_ssrc: 80,
                cache_packets: 32,
                cache_time_ms: 1000,
            }),
        };
        let config = Configuration {
            ssrc: 7,
            payload_type: 96,
            clock_rate: 90000,
            probation: 0,
            reports: Some(Duration::from_millis(10)),
            avpf: false,
            feedback: Some(&feedback),
            bandwidth_bps: Some(128000),
            payload: None,
            reorder_latency: Some(Duration::from_millis(200)),
            negotiated: None,
        };
        let mut session = Session::new(config, rec.clone(), || {}).unwrap();
        assert!(
            !session
                .feedback(FeedbackRequest::PictureLoss { ssrc: 8 })
                .unwrap()
        );
        assert!(
            session
                .feedback(FeedbackRequest::PictureLoss { ssrc: 9 })
                .is_err()
        );
        assert!(
            session
                .feedback(FeedbackRequest::Nack {
                    ssrc: 8,
                    sequence: 1,
                    max_delay: Duration::MAX
                })
                .is_err()
        );
        assert_eq!(
            session.statistics().unwrap().get("rtx-sent"),
            Some(&Statistic::Uint(0))
        );
        assert!(
            Session::new(
                Configuration {
                    reports: None,
                    ..config
                },
                rec.clone(),
                || {}
            )
            .is_err()
        );
        assert!(
            Session::new(
                Configuration {
                    reorder_latency: None,
                    negotiated: None,
                    ..config
                },
                rec.clone(),
                || {}
            )
            .is_err()
        );
        let bad = Feedback {
            rtx: Some(Rtx {
                peer_ssrc: 7,
                ..feedback.rtx.unwrap()
            }),
            ..feedback
        };
        assert!(
            Session::new(
                Configuration {
                    feedback: Some(&bad),
                    ..config
                },
                rec.clone(),
                || {}
            )
            .is_err()
        );
        session.cancellation().cancel();
        assert!(
            session
                .feedback(FeedbackRequest::PictureLoss { ssrc: 8 })
                .is_err()
        );
        drop(session);
        rec.assert_none();
    }
    #[test]
    fn nonblocking_ports_preserve_packets_and_cancel_full_queues() {
        let rec = Arc::new(Recording::default());
        let mut s = Session::new(
            Configuration {
                ssrc: 7,
                payload_type: 96,
                clock_rate: 90000,
                probation: 0,
                reports: None,
                avpf: false,
                feedback: None,
                bandwidth_bps: None,
                payload: None,
                reorder_latency: None,
                negotiated: None,
            },
            rec.clone(),
            || {},
        )
        .unwrap();
        let packet = [128, 96, 0, 1, 0, 0, 0, 1, 0, 0, 0, 7, 9];
        assert!(s.try_write(Input::SendRtp, &packet).unwrap());
        let deadline = std::time::Instant::now() + Duration::from_secs(1);
        loop {
            if let Some(result) = s.try_read(Output::SendRtp).unwrap() {
                assert_eq!(result.data, packet);
                break;
            }
            assert!(std::time::Instant::now() < deadline);
            std::thread::yield_now();
        }
        let mut pressure = false;
        for _ in 0..1000 {
            if !s.try_write(Input::SendRtp, &packet).unwrap() {
                pressure = true;
                break;
            }
        }
        assert!(pressure);
        // The sender's own source counts the packet it sent as a 64-bit field.
        let statistics = s.statistics().unwrap();
        assert_eq!(statistics.name, "application/x-rtp-session-stats");
        assert_eq!(statistics.get("sent-nack-count"), Some(&Statistic::Uint(0)));
        let Some(Statistic::List(sources)) = statistics.get("source-stats") else {
            panic!("no source-stats list: {statistics:?}");
        };
        let source = sources
            .iter()
            .find_map(|source| match source {
                Statistic::Structure(source) if source.get("ssrc") == Some(&Statistic::Uint(7)) => {
                    Some(source)
                }
                _ => None,
            })
            .unwrap();
        assert_eq!(source.name, "application/x-rtp-source-stats");
        assert_eq!(source.get("internal"), Some(&Statistic::Boolean(true)));
        assert!(matches!(
            source.get("packets-sent"),
            Some(Statistic::Uint64(1..))
        ));
        assert!(matches!(
            source.get("packets-lost"),
            Some(Statistic::Int(_))
        ));
        assert!(matches!(
            source.get("received-rr"),
            Some(Statistic::List(_))
        ));
        let cancellation = s.cancellation();
        let start = std::time::Instant::now();
        cancellation.cancel();
        drop(s);
        assert!(start.elapsed() < Duration::from_millis(200));
        drop(cancellation);
        rec.assert_none();
    }
    #[cfg(rtp_stop_test)]
    #[test]
    fn a_failed_construction_offers_its_bus_error_before_it_returns() {
        crate::initialize();
        unsafe extern "C" {
            fn test_rtp_failing_new(sink: *const RawSink) -> *mut c_void;
        }
        let rec = Arc::new(Recording::default());
        let sink: Box<Arc<dyn DiagnosticSink>> = Box::new(rec.clone());
        let raw = raw_sink(&sink);
        assert!(unsafe { test_rtp_failing_new(&raw) }.is_null());
        drop(sink);
        assert_eq!(rec.first(), Some(("gst-stream-error-quark".into(), 11)));
    }
}
