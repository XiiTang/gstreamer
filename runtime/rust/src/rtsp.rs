mod authentication;
mod keepalive;
use crate::{Error, ffi, initialize};
pub use authentication::{Credential, CredentialCallback, Observation};
pub use keepalive::{
    Keepalive, KeepaliveCancellation, KeepaliveConfigurationError, KeepaliveDue, KeepaliveEvent,
    KeepaliveEventKind, KeepaliveMethod, KeepaliveStatus, MaintenanceFailure,
};
use std::{
    cell::Cell,
    ffi::{CStr, CString, c_void},
    marker::PhantomData,
    ptr::NonNull,
    sync::Arc,
    time::Duration,
};
use zeroize::Zeroizing;

enum RetryWrite {
    Staged(Vec<String>),
    Started,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Version {
    V1,
    V2,
}
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum TrackState {
    Ready,
    Playing,
    Recording,
}
#[derive(Clone, Copy, Debug, Default)]
pub struct Dispatch {
    pub sequence: u32,
    pub may_have_been_sent: bool,
}
#[derive(Debug)]
pub struct Message {
    /// A required feature prevents dispatch, including peer termination.
    pub unsupported: bool,
    /// TEARDOWN or REDIRECT took effect. Zero means no outstanding CSeq ended.
    pub termination: Option<u32>,
    pub kind: i32,
    pub status: i32,
    pub channel: i32,
    pub version: i32,
    pub method: Option<Vec<u8>>,
    pub uri: Option<Vec<u8>>,
    pub reason: Option<Vec<u8>>,
    pub headers: Vec<(Vec<u8>, Vec<u8>)>,
    pub body: Vec<u8>,
    pub raw: Vec<u8>,
    /// Captured prefix before any body bytes, even on an interrupted read.
    pub head_length: usize,
    pub authentication: Option<Observation>,
}
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Address {
    pub host: String,
    pub port: u16,
}
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SessionBinding {
    pub aggregate_uri: String,
    pub generation: String,
}
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SessionInfo {
    pub timeout_seconds: u64,
    pub timeout_explicit: bool,
    pub control_response_age: Duration,
}
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Transport {
    pub version: Version,
    pub generation: u64,
    pub profile: &'static str,
    pub lower_transport: &'static str,
    pub play: bool,
    pub record: bool,
    pub rtcp_mux: bool,
    pub interleaved: Option<(u8, Option<u8>)>,
    pub client_ports: Option<(u16, Option<u16>)>,
    pub server_ports: Option<(u16, Option<u16>)>,
    pub source: Option<String>,
    pub destination: Option<String>,
    pub source_addresses: Vec<Address>,
    pub destination_addresses: Vec<Address>,
    pub ssrcs: Vec<u32>,
}
struct Inner(NonNull<c_void>);
// The native client is movable while quiescent. Only its cancellation function
// is called through shared handles; all other access requires &mut Rtsp.
unsafe impl Send for Inner {}
unsafe impl Sync for Inner {}
impl Drop for Inner {
    fn drop(&mut self) {
        unsafe { ffi::gst_runtime_rtsp_free(self.0.as_ptr()) };
    }
}
pub struct Rtsp {
    inner: Arc<Inner>,
    version: Version,
    authentication: Option<authentication::Authentication>,
    keepalives: keepalive::State,
    _exclusive: PhantomData<Cell<()>>,
}
#[derive(Clone)]
pub struct Cancellation(Arc<Inner>);
impl Cancellation {
    pub fn cancel(&self) {
        unsafe { ffi::gst_runtime_rtsp_cancel(self.0.0.as_ptr()) };
    }
}
fn text(value: &str) -> Result<CString, Error> {
    CString::new(value).map_err(|_| Error::INVALID)
}
fn timeout(value: Duration) -> i64 {
    value.as_micros().clamp(1, i64::MAX as u128) as i64
}
struct Headers {
    _strings: Vec<(CString, Zeroizing<Vec<u8>>)>,
    values: Vec<ffi::Header>,
}
impl Headers {
    fn new(values: &[(&str, &str)]) -> Result<Self, Error> {
        let strings = values
            .iter()
            .map(|(k, v)| Ok((text(k)?, Zeroizing::new(text(v)?.into_bytes_with_nul()))))
            .collect::<Result<Vec<_>, Error>>()?;
        let values = strings
            .iter()
            .map(|(k, v)| ffi::Header {
                name: k.as_ptr(),
                value: v.as_ptr().cast(),
            })
            .collect();
        Ok(Self {
            _strings: strings,
            values,
        })
    }
}
impl Rtsp {
    #[cfg(unix)]
    pub fn from_stream(
        stream: std::os::fd::OwnedFd,
        uri: &str,
        version: Version,
        body_limit: u32,
    ) -> Result<Self, Error> {
        Self::from_stream_at(stream, uri, version, body_limit, 1)
    }
    #[cfg(all(unix, feature = "test-support"))]
    pub fn from_test_stream_at(
        stream: std::os::fd::OwnedFd,
        uri: &str,
        version: Version,
        body_limit: u32,
        initial_cseq: u32,
    ) -> Result<Self, Error> {
        Self::from_stream_at(stream, uri, version, body_limit, initial_cseq)
    }
    #[cfg(unix)]
    fn from_stream_at(
        stream: std::os::fd::OwnedFd,
        uri: &str,
        version: Version,
        body_limit: u32,
        initial_cseq: u32,
    ) -> Result<Self, Error> {
        use std::os::fd::AsRawFd;
        initialize();
        let uri = text(uri)?;
        let mut output = std::ptr::null_mut();
        let mut taken = 0;
        let result = unsafe {
            ffi::gst_runtime_rtsp_new(
                uri.as_ptr(),
                stream.as_raw_fd(),
                match version {
                    Version::V1 => 1,
                    Version::V2 => 2,
                },
                body_limit,
                initial_cseq,
                &mut output,
                &mut taken,
            )
        };
        if taken != 0 {
            std::mem::forget(stream);
        }
        Error::check(result)?;
        Ok(Self {
            inner: Arc::new(Inner(NonNull::new(output).ok_or(Error::INVALID)?)),
            version,
            authentication: None,
            keepalives: Default::default(),
            _exclusive: PhantomData,
        })
    }
    #[cfg(windows)]
    pub fn from_socket(
        stream: std::os::windows::io::OwnedSocket,
        uri: &str,
        version: Version,
        body_limit: u32,
    ) -> Result<Self, Error> {
        use std::os::windows::io::AsRawSocket;
        initialize();
        let uri = text(uri)?;
        let fd = i32::try_from(stream.as_raw_socket()).map_err(|_| Error::INVALID)?;
        let mut output = std::ptr::null_mut();
        let mut taken = 0;
        let result = unsafe {
            ffi::gst_runtime_rtsp_new(
                uri.as_ptr(),
                fd,
                match version {
                    Version::V1 => 1,
                    Version::V2 => 2,
                },
                body_limit,
                1,
                &mut output,
                &mut taken,
            )
        };
        if taken != 0 {
            std::mem::forget(stream);
        }
        Error::check(result)?;
        Ok(Self {
            inner: Arc::new(Inner(NonNull::new(output).ok_or(Error::INVALID)?)),
            version,
            authentication: None,
            keepalives: Default::default(),
            _exclusive: PhantomData,
        })
    }
    /// Authenticates every request this owner sends from now on, its
    /// keepalives included. Basic is refused on RTSP 2.0 without TLS.
    pub fn configure_authentication(
        &mut self,
        credential: Credential,
        tls: bool,
    ) -> Result<(), Error> {
        let authentication = authentication::Authentication::new(credential)?;
        if self.authentication.is_some()
            || (authentication.is_basic() && !tls && !matches!(self.version, Version::V1))
        {
            return Err(Error::AUTHENTICATION);
        }
        self.authentication = Some(authentication);
        Ok(())
    }
    /// Acquires a credential once per ordinary request authentication exchange.
    /// Maintenance supplies its prepared credential through `maintain` instead.
    /// A challenge answer keeps the generation of its original exchange.
    /// `basic` fixes the mechanism and applies the ordinary RTSP transport rule.
    pub fn configure_authentication_callback(
        &mut self,
        acquire: CredentialCallback,
        basic: bool,
        tls: bool,
    ) -> Result<(), Error> {
        if self.authentication.is_some() || (basic && !tls && !matches!(self.version, Version::V1))
        {
            return Err(Error::AUTHENTICATION);
        }
        self.authentication = Some(authentication::Authentication::callback(acquire, basic));
        Ok(())
    }
    /// Takes a complete response read from the native client: a 401 the
    /// owner answers names the CSeq its request is sent again as, and that
    /// request begins as soon as the writer is free; a reply to a Digest
    /// answer whose proof fails invalidates the client. The native client
    /// holds a Digest request's final response, and it changes a session or
    /// track only once accepted here.
    fn authenticate_received(
        &mut self,
        native: &NativeMessage,
        message: &mut Message,
    ) -> Result<(), Error> {
        if message.kind == 1 {
            let mut sequence = 0;
            let mut unsupported = 0;
            let scope = unsafe {
                ffi::gst_runtime_rtsp_termination(
                    self.inner.0.as_ptr(),
                    &mut sequence,
                    &mut unsupported,
                )
            };
            message.unsupported = unsupported != 0;
            if !scope.is_null() {
                let scope = unsafe { CStr::from_ptr(scope) }
                    .to_str()
                    .expect("ASCII session identifier");
                // A deferred answer can acquire the writer during maintenance
                // just before this receive. It has no drain until first poll.
                if sequence != 0
                    && let Some(auth) = self.authentication.as_mut()
                    && matches!(auth.writing, Some(RetryWrite::Staged(_)))
                {
                    if unsafe { ffi::gst_runtime_rtsp_discard_retry(self.inner.0.as_ptr()) } == 0 {
                        return Err(Error::INVALID);
                    }
                    if let Some(RetryWrite::Staged(challenges)) = auth.writing.take() {
                        auth.unspent(&challenges);
                    }
                }
                self.keepalives
                    .terminate(scope, self.authentication.as_mut());
                if let Some(auth) = self.authentication.as_mut() {
                    sequence = auth.terminate(scope, sequence);
                }
                message.termination = Some(sequence);
            }
            return Ok(());
        }
        let Some(auth) = self.authentication.as_mut() else {
            return Ok(());
        };
        if message.kind != 2 || message.status < 200 {
            return Ok(());
        }
        let held = auth.holds();
        let next = std::num::NonZeroU32::new(unsafe {
            ffi::gst_runtime_rtsp_next_cseq(self.inner.0.as_ptr())
        });
        if let Err(error) = auth.received(message, next) {
            unsafe { ffi::gst_runtime_rtsp_invalidate(self.inner.0.as_ptr()) };
            return Err(error);
        }
        if held {
            Error::check(unsafe {
                ffi::gst_runtime_rtsp_take_response(self.inner.0.as_ptr(), native.0.as_ptr())
            })?;
        }
        self.answer().map_err(|(_, error)| error)
    }
    /// The final response to the Digest request just begun is held until
    /// [`Self::authenticate_received`] accepts it.
    fn hold(&mut self, digest: bool) -> Result<(), Error> {
        if !digest {
            return Ok(());
        }
        let held =
            Error::check(unsafe { ffi::gst_runtime_rtsp_hold_response(self.inner.0.as_ptr()) });
        if held.is_err() {
            unsafe { ffi::gst_runtime_rtsp_invalidate(self.inner.0.as_ptr()) };
        }
        held
    }
    /// Begins the request due again once the writer is free. It must be sent
    /// as the CSeq its 401 named; a request that fails after it may have been
    /// sent, or is sent as another, leaves the client invalid.
    fn answer(&mut self) -> Result<(), (Dispatch, Error)> {
        // A request still being written leaves the writer occupied.
        if unsafe { ffi::gst_runtime_rtsp_request_ready(self.inner.0.as_ptr()) } == 0 {
            return Ok(());
        }
        let Some(due) = self
            .authentication
            .as_mut()
            .and_then(|auth| auth.take_due())
        else {
            return Ok(());
        };
        let (request, sequence, challenges) = due.map_err(|error| (Dispatch::default(), error))?;
        let sent = request.kept().expect("a due request is kept");
        let (result, dispatch) =
            self.begin(&sent.method, &sent.uri, &request.headers(), &sent.body);
        let inner = self.inner.0.as_ptr();
        let auth = self.authentication.as_mut().unwrap();
        match result {
            Ok(true) if dispatch.sequence != sequence => {
                unsafe { ffi::gst_runtime_rtsp_invalidate(inner) };
                Err((dispatch, Error::INVALID))
            }
            Ok(true) => {
                let digest = auth.dispatched(request);
                auth.writing = Some(RetryWrite::Staged(challenges));
                self.hold(digest).map_err(|error| (dispatch, error))
            }
            Ok(false) => {
                auth.keep_due(request, sequence, challenges);
                Ok(())
            }
            Err(error) => {
                if dispatch.may_have_been_sent {
                    unsafe { ffi::gst_runtime_rtsp_invalidate(inner) };
                } else {
                    auth.unspent(&challenges);
                }
                Err((dispatch, error))
            }
        }
    }
    /// Begins, then writes one step at a time, the request sent again with
    /// an answer.
    pub(super) fn answer_step(&mut self) -> Result<(), (Dispatch, Error)> {
        if !self
            .authentication
            .as_ref()
            .is_some_and(|auth| auth.writing.is_some())
        {
            return self.answer();
        }
        let (result, dispatch) = self.write_step();
        match result {
            Ok(true) => {
                self.authentication.as_mut().unwrap().writing = None;
                Ok(())
            }
            Ok(false) => {
                self.authentication.as_mut().unwrap().writing = Some(RetryWrite::Started);
                Ok(())
            }
            Err(error) => {
                unsafe { ffi::gst_runtime_rtsp_invalidate(self.inner.0.as_ptr()) };
                Err((dispatch, error))
            }
        }
    }
    pub fn cancellation(&self) -> Cancellation {
        Cancellation(self.inner.clone())
    }
    /// False means the single native writer is occupied; no admission occurred.
    /// A configured credential authenticates the request.
    pub fn request_begin(
        &mut self,
        method: &str,
        uri: &str,
        headers: &[(&str, &str)],
        body: &[u8],
    ) -> (Result<bool, Error>, Dispatch) {
        self.request_begin_with(method, uri, headers, body, None)
    }
    /// Check the stable offer before acquiring credentials.
    pub fn check_setup(&self, headers: &[(&str, &str)]) -> Result<(), Error> {
        let headers = Headers::new(headers)?;
        Error::check(unsafe {
            ffi::gst_runtime_rtsp_setup_viable(
                self.inner.0.as_ptr(),
                headers.values.as_ptr(),
                headers.values.len(),
            )
        })
    }

    /// A pending exchange or exhausted counter precludes target validation.
    pub fn admits_request(&self) -> bool {
        unsafe { ffi::gst_runtime_rtsp_request_admission(self.inner.0.as_ptr()) == 0 }
    }

    fn authentication_ready(&self) -> Result<bool, Error> {
        let Some(auth) = self.authentication.as_ref() else {
            return Ok(true);
        };
        if auth.busy() {
            return Ok(false);
        }
        if auth.acquires() {
            let admission =
                unsafe { ffi::gst_runtime_rtsp_request_admission(self.inner.0.as_ptr()) };
            if admission == 1 {
                return Ok(false);
            }
            Error::check(admission)?;
        }
        Ok(true)
    }
    fn request_begin_with(
        &mut self,
        method: &str,
        uri: &str,
        headers: &[(&str, &str)],
        body: &[u8],
        prepared: Option<Credential>,
    ) -> (Result<bool, Error>, Dispatch) {
        match self.authentication_ready() {
            Ok(true) => {}
            Ok(false) => return (Ok(false), Dispatch::default()),
            Err(error) => return (Err(error), Dispatch::default()),
        }
        let Some(auth) = self.authentication.as_mut() else {
            return self.begin(method, uri, headers, body);
        };
        let request = match auth.request(method, uri, headers, body, prepared) {
            Ok(request) => request,
            Err(error) => return (Err(error), Dispatch::default()),
        };
        let (result, dispatch) = self.begin(method, uri, &request.headers(), body);
        if matches!(result, Ok(true)) {
            let digest = self.authentication.as_mut().unwrap().dispatched(request);
            if let Err(error) = self.hold(digest) {
                return (Err(error), dispatch);
            }
        }
        (result, dispatch)
    }
    fn begin(
        &mut self,
        method: &str,
        uri: &str,
        headers: &[(&str, &str)],
        body: &[u8],
    ) -> (Result<bool, Error>, Dispatch) {
        let mut dispatch = Dispatch::default();
        let result = (|| {
            let method = text(method)?;
            let uri = text(uri)?;
            let headers = Headers::new(headers)?;
            let mut stage = 0;
            let code = unsafe {
                ffi::gst_runtime_rtsp_request_begin(
                    self.inner.0.as_ptr(),
                    method.as_ptr(),
                    uri.as_ptr(),
                    headers.values.as_ptr(),
                    headers.values.len(),
                    body.as_ptr(),
                    body.len(),
                    &mut dispatch.sequence,
                    &mut stage,
                )
            };
            dispatch.may_have_been_sent = stage != 0;
            if code == 1 {
                Ok(false)
            } else {
                Error::check(code).map(|_| true)
            }
        })();
        (result, dispatch)
    }
    /// Whether any sibling survives a peer retirement.
    pub fn has_sessions(&self) -> bool {
        unsafe { ffi::gst_runtime_rtsp_has_sessions(self.inner.0.as_ptr()) != 0 }
    }

    pub fn check_response(
        &mut self,
        status: u16,
        reason: &str,
        headers: &[(&str, &str)],
        body: &[u8],
    ) -> Result<(), Error> {
        let reason = text(reason)?;
        let headers = Headers::new(headers)?;
        Error::check(unsafe {
            ffi::gst_runtime_rtsp_check_response(
                self.inner.0.as_ptr(),
                status.into(),
                reason.as_ptr(),
                headers.values.as_ptr(),
                headers.values.len(),
                body.as_ptr(),
                body.len(),
            )
        })
    }

    pub fn respond_begin(
        &mut self,
        status: u16,
        reason: &str,
        headers: &[(&str, &str)],
        body: &[u8],
    ) -> Result<bool, Error> {
        let reason = text(reason)?;
        let headers = Headers::new(headers)?;
        let code = unsafe {
            ffi::gst_runtime_rtsp_respond_begin(
                self.inner.0.as_ptr(),
                status.into(),
                reason.as_ptr(),
                headers.values.as_ptr(),
                headers.values.len(),
                body.as_ptr(),
                body.len(),
            )
        };
        if code == 1 {
            Ok(false)
        } else {
            Error::check(code).map(|_| true)
        }
    }
    /// Absolute end offset of the current serialization on the supplied
    /// output stream. Read it after a successful begin, before writing.
    pub fn write_boundary(&self) -> u64 {
        unsafe { ffi::gst_runtime_rtsp_write_boundary(self.inner.0.as_ptr()) }
    }
    /// True means the owned write completed. Partial wire progress is never replayed.
    pub fn write_step(&mut self) -> (Result<bool, Error>, Dispatch) {
        let mut dispatch = Dispatch::default();
        let mut stage = 0;
        let code = unsafe {
            ffi::gst_runtime_rtsp_write_step(
                self.inner.0.as_ptr(),
                &mut dispatch.sequence,
                &mut stage,
            )
        };
        dispatch.may_have_been_sent = stage != 0;
        (
            if code == 1 {
                Ok(false)
            } else {
                Error::check(code).map(|_| true)
            },
            dispatch,
        )
    }
    pub fn send_data_begin(&mut self, channel: u8, bytes: &[u8]) -> Result<bool, Error> {
        let code = unsafe {
            ffi::gst_runtime_rtsp_send_data_begin(
                self.inner.0.as_ptr(),
                channel,
                bytes.as_ptr(),
                bytes.len(),
            )
        };
        if code == 1 {
            Ok(false)
        } else {
            Error::check(code).map(|_| true)
        }
    }
    /// Sends one request within `limit`, as `request_begin` and then
    /// `write_step` until it is written; a request that does not finish in
    /// time leaves the client invalid, as its dispatch is uncertain.
    pub fn request(
        &mut self,
        method: &str,
        uri: &str,
        headers: &[(&str, &str)],
        body: &[u8],
        limit: Duration,
    ) -> (Result<(), Error>, Dispatch) {
        let end = std::time::Instant::now() + limit;
        let (result, mut dispatch) = self.request_begin(method, uri, headers, body);
        match result {
            Ok(true) => {}
            Ok(false) => return (Err(Error::INVALID), dispatch),
            Err(error) => return (Err(error), dispatch),
        }
        loop {
            let (result, step) = self.write_step();
            dispatch.may_have_been_sent |= step.may_have_been_sent;
            match result {
                Ok(true) => return (Ok(()), dispatch),
                Ok(false) => {}
                Err(error) => return (Err(error), dispatch),
            }
            let remaining = end.saturating_duration_since(std::time::Instant::now());
            let waited = if remaining.is_zero() {
                Err(Error::TIMEOUT)
            } else {
                self.wait(remaining).map(drop)
            };
            if let Err(error) = waited {
                unsafe { ffi::gst_runtime_rtsp_invalidate(self.inner.0.as_ptr()) };
                return (Err(error), dispatch);
            }
        }
    }
    pub fn respond(
        &mut self,
        status: u16,
        reason: &str,
        headers: &[(&str, &str)],
        body: &[u8],
        limit: Duration,
    ) -> Result<(), Error> {
        let reason = text(reason)?;
        let headers = Headers::new(headers)?;
        Error::check(unsafe {
            ffi::gst_runtime_rtsp_respond(
                self.inner.0.as_ptr(),
                status.into(),
                reason.as_ptr(),
                headers.values.as_ptr(),
                headers.values.len(),
                body.as_ptr(),
                body.len(),
                timeout(limit),
            )
        })
    }
    pub fn wait(&mut self, limit: Duration) -> Result<bool, Error> {
        match Error::check(unsafe {
            ffi::gst_runtime_rtsp_wait(self.inner.0.as_ptr(), timeout(limit))
        }) {
            Ok(()) => Ok(true),
            Err(Error::TIMEOUT) => Ok(false),
            Err(error) => Err(error),
        }
    }
    /// Reads one message within `limit`. A 401 this owner answers comes with
    /// the request sent again already written.
    pub fn receive(&mut self, limit: Duration) -> (Result<(), Error>, Message) {
        let end = std::time::Instant::now() + limit;
        let mut message = std::ptr::null_mut();
        let result = Error::check(unsafe {
            ffi::gst_runtime_rtsp_receive(self.inner.0.as_ptr(), timeout(limit), &mut message)
        });
        // The native ABI always owns a result message, including failed reads.
        let native = NativeMessage(NonNull::new(message).expect("Native RTSP message contract"));
        let mut message = native.copy();
        let result = result.and_then(|()| {
            self.authenticate_received(&native, &mut message)?;
            // The request sent again is written before this returns.
            while self.authentication.as_ref().is_some_and(|auth| auth.busy()) {
                self.answer_step().map_err(|(_, error)| error)?;
                let remaining = end.saturating_duration_since(std::time::Instant::now());
                if remaining.is_zero() {
                    return Err(Error::TIMEOUT);
                }
                if self.authentication.as_ref().is_some_and(|auth| auth.busy()) {
                    self.wait(remaining)?;
                }
            }
            Ok(())
        });
        self.keepalives.observe(result.is_ok(), &message);
        (result, message)
    }
    /// False means a retained partial message. No partial event is published;
    /// the next complete message or terminal error includes its exact raw bytes.
    /// One step of reading. A 401 this owner answers names the CSeq its
    /// request is sent again as; `maintain` writes that request.
    pub fn receive_step(&mut self) -> (Result<bool, Error>, Message) {
        let mut message = std::ptr::null_mut();
        let code =
            unsafe { ffi::gst_runtime_rtsp_receive_step(self.inner.0.as_ptr(), &mut message) };
        let result = if code == 1 {
            Ok(false)
        } else {
            Error::check(code).map(|_| true)
        };
        let native = NativeMessage(NonNull::new(message).expect("Native RTSP message contract"));
        let mut message = native.copy();
        let result = match result {
            Ok(true) => self
                .authenticate_received(&native, &mut message)
                .map(|()| true),
            other => other,
        };
        self.keepalives
            .observe(matches!(result, Ok(true)), &message);
        (result, message)
    }
    pub fn transport(&mut self, session: &str, uri: &str) -> Result<Option<Transport>, Error> {
        let session = text(session)?;
        let uri = text(uri)?;
        let mut view = ffi::TransportView::default();
        let result = unsafe {
            ffi::gst_runtime_rtsp_transport(
                self.inner.0.as_ptr(),
                session.as_ptr(),
                uri.as_ptr(),
                &mut view,
            )
        };
        if result == 1 {
            return Ok(None);
        }
        Error::check(result)?;
        let string = |ptr: *const std::ffi::c_char| -> Result<Option<String>, Error> {
            if ptr.is_null() {
                Ok(None)
            } else {
                unsafe { CStr::from_ptr(ptr) }
                    .to_str()
                    .map(|v| Some(v.to_owned()))
                    .map_err(|_| Error::INVALID)
            }
        };
        let addresses = |hosts: [*const std::ffi::c_char; 2],
                         ports: [u32; 2],
                         count: u32|
         -> Result<Vec<Address>, Error> {
            if count > 2 {
                return Err(Error::INVALID);
            }
            (0..count as usize)
                .map(|i| {
                    Ok(Address {
                        host: string(hosts[i])?.ok_or(Error::INVALID)?,
                        port: u16::try_from(ports[i]).map_err(|_| Error::INVALID)?,
                    })
                })
                .collect()
        };
        let range = |first: i32, last: i32| -> Result<Option<(u16, Option<u16>)>, Error> {
            if first == -1 {
                return Ok(None);
            }
            Ok(Some((
                u16::try_from(first).map_err(|_| Error::INVALID)?,
                if last == -1 {
                    None
                } else {
                    Some(u16::try_from(last).map_err(|_| Error::INVALID)?)
                },
            )))
        };
        let channels = range(view.interleaved_first, view.interleaved_last)?
            .map(|(a, b)| {
                Ok((
                    u8::try_from(a).map_err(|_| Error::INVALID)?,
                    b.map(u8::try_from)
                        .transpose()
                        .map_err(|_| Error::INVALID)?,
                ))
            })
            .transpose()?;
        let ssrcs = if view.ssrc_count == 0 {
            Vec::new()
        } else {
            if view.ssrcs.is_null() {
                return Err(Error::INVALID);
            }
            unsafe { std::slice::from_raw_parts(view.ssrcs, view.ssrc_count as usize) }.to_vec()
        };
        Ok(Some(Transport {
            version: self.version,
            generation: view.generation,
            profile: match view.profile {
                1 => "AVP",
                2 => "SAVP",
                4 => "AVPF",
                8 => "SAVPF",
                _ => return Err(Error::INVALID),
            },
            lower_transport: match view.lower_transport {
                1 => "udp",
                2 => "multicast",
                4 => "tcp",
                _ => return Err(Error::INVALID),
            },
            play: view.mode_play != 0,
            record: view.mode_record != 0,
            rtcp_mux: view.rtcp_mux != 0,
            interleaved: channels,
            client_ports: range(view.client_first, view.client_last)?,
            server_ports: range(view.server_first, view.server_last)?,
            source: string(view.source)?,
            destination: string(view.destination)?,
            source_addresses: addresses(view.src_host, view.src_port, view.src_count)?,
            destination_addresses: addresses(view.dest_host, view.dest_port, view.dest_count)?,
            ssrcs,
        }))
    }
    pub fn session_binding(&mut self, session: &str) -> Result<Option<SessionBinding>, Error> {
        let session = text(session)?;
        let mut aggregate = std::ptr::null();
        let mut generation = std::ptr::null();
        match unsafe {
            ffi::gst_runtime_rtsp_session_binding(
                self.inner.0.as_ptr(),
                session.as_ptr(),
                &mut aggregate,
                &mut generation,
            )
        } {
            0 => Ok(Some(SessionBinding {
                aggregate_uri: unsafe { std::ffi::CStr::from_ptr(aggregate) }
                    .to_string_lossy()
                    .into_owned(),
                generation: unsafe { std::ffi::CStr::from_ptr(generation) }
                    .to_string_lossy()
                    .into_owned(),
            })),
            1 => Ok(None),
            value => Err(Error(value)),
        }
    }
    pub fn bind_aggregate(
        &mut self,
        session: &str,
        uri: &str,
        generation: &str,
    ) -> Result<(), Error> {
        let session = text(session)?;
        let uri = text(uri)?;
        let generation = text(generation)?;
        Error::check(unsafe {
            ffi::gst_runtime_rtsp_bind_aggregate(
                self.inner.0.as_ptr(),
                session.as_ptr(),
                uri.as_ptr(),
                generation.as_ptr(),
            )
        })
    }
    pub fn request_session_id<'a>(&self, value: &'a str) -> Option<&'a str> {
        let id = value.trim_ascii();
        let text = text(id).ok()?;
        (unsafe { ffi::gst_runtime_rtsp_session_id(self.inner.0.as_ptr(), text.as_ptr()) } != 0)
            .then_some(id)
    }
    pub fn session_info(&mut self, session: &str) -> Result<Option<SessionInfo>, Error> {
        let session = CString::new(session).map_err(|_| Error::INVALID)?;
        let mut seconds = 0;
        let mut explicit = 0;
        let mut age = 0;
        let result = unsafe {
            ffi::gst_runtime_rtsp_session_info(
                self.inner.0.as_ptr(),
                session.as_ptr(),
                &mut seconds,
                &mut explicit,
                &mut age,
            )
        };
        match result {
            0 => Ok(Some(SessionInfo {
                timeout_seconds: seconds,
                timeout_explicit: explicit != 0,
                control_response_age: Duration::from_micros(age),
            })),
            1 => Ok(None),
            value => Err(Error(value)),
        }
    }
    pub fn state(&mut self, session: &str, uri: &str) -> Result<Option<TrackState>, Error> {
        let session = text(session)?;
        let uri = text(uri)?;
        Ok(
            match unsafe {
                ffi::gst_runtime_rtsp_state(self.inner.0.as_ptr(), session.as_ptr(), uri.as_ptr())
            } {
                0 => Some(TrackState::Ready),
                1 => Some(TrackState::Playing),
                2 => Some(TrackState::Recording),
                _ => None,
            },
        )
    }
}
struct NativeMessage(NonNull<c_void>);
impl Drop for NativeMessage {
    fn drop(&mut self) {
        unsafe { ffi::gst_runtime_rtsp_message_free(self.0.as_ptr()) };
    }
}
impl NativeMessage {
    fn copy(&self) -> Message {
        let mut view = ffi::MessageView::default();
        unsafe { ffi::gst_runtime_rtsp_message_view(self.0.as_ptr(), &mut view) };
        let string = |ptr: *const std::ffi::c_char| {
            if ptr.is_null() {
                None
            } else {
                Some(unsafe { CStr::from_ptr(ptr) }.to_bytes().to_vec())
            }
        };
        let bytes = |ptr, length| {
            if length == 0 {
                Vec::new()
            } else {
                unsafe { std::slice::from_raw_parts(ptr, length) }.to_vec()
            }
        };
        let mut headers = Vec::new();
        for index in 0..u32::MAX {
            let mut header = ffi::Header {
                name: std::ptr::null(),
                value: std::ptr::null(),
            };
            if unsafe { ffi::gst_runtime_rtsp_message_header(self.0.as_ptr(), index, &mut header) }
                == 0
            {
                break;
            }
            headers.push((
                string(header.name).unwrap_or_default(),
                string(header.value).unwrap_or_default(),
            ));
        }
        Message {
            unsupported: false,
            termination: None,
            kind: view.kind,
            status: view.status,
            channel: view.channel,
            version: view.version,
            method: string(view.method),
            uri: string(view.uri),
            reason: string(view.reason),
            headers,
            body: bytes(view.body, view.body_length),
            raw: bytes(view.raw, view.raw_length),
            head_length: view.head_length,
            authentication: None,
        }
    }
}
