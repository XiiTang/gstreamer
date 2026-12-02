//! Ownership adapters for the pinned private media library. Wire parsing,
//! protocol transitions and media engines remain in the native library.
pub mod dtls;
mod ffi;
mod notify;
pub mod payload;
pub mod rtp;
pub mod rtsp;
pub mod sdp;
pub mod srtp;
use std::sync::Once;
static INITIALIZE: Once = Once::new();
pub fn initialize() {
    INITIALIZE.call_once(|| unsafe { ffi::gst_runtime_initialize() });
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Error(pub i32);
impl Error {
    pub const INVALID: Self = Self(-2);
    pub const AUTHENTICATION: Self = Self(-1001);
    pub const CANCELLED: Self = Self(-3);
    pub const EOF: Self = Self(-11);
    pub const TIMEOUT: Self = Self(-14);
    /// A message within the reader's limits could not be allocated: the
    /// host is out of memory (`GST_RTSP_RUNTIME_HOST_MEMORY`). A message past
    /// those limits stays `-4`.
    pub const HOST_MEMORY: Self = Self(-1002);
    pub const RTSP_CAPTURE_LIMIT: Self = Self(-1003);
    pub const RTSP_DATA_CAPTURE_LIMIT: Self = Self(-1006);
    pub const RTSP_SESSION_LIMIT: Self = Self(-1004);
    pub const RTSP_TRACK_LIMIT: Self = Self(-1005);
    pub(crate) fn check(code: i32) -> Result<(), Self> {
        if code == 0 { Ok(()) } else { Err(Self(code)) }
    }
}
impl std::fmt::Display for Error {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(f, "Native media result {}", self.0)
    }
}
impl std::error::Error for Error {}

/// A native error domain is an immortal GLib quark string.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Fact {
    pub domain: &'static std::ffi::CStr,
    pub code: i32,
}
