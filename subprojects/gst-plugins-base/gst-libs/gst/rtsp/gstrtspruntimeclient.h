/* Explicit RTSP endpoint state over a Runtime-supplied protected byte stream. */
#ifndef GST_RTSP_RUNTIME_CLIENT_H
#define GST_RTSP_RUNTIME_CLIENT_H
#include <gst/rtsp/gstrtspconnection.h>
#include <gst/rtsp/gstrtsptransport.h>
G_BEGIN_DECLS
gboolean gst_rtsp_runtime_same_control (const char *control, const char *track);
gboolean gst_rtsp_runtime_session_id (GstRTSPVersion version, const gchar *id);

typedef struct _GstRTSPRuntimeClient GstRTSPRuntimeClient;
const gchar *gst_rtsp_runtime_client_termination (GstRTSPRuntimeClient *client, guint32 *sequence, gboolean *unsupported);
typedef enum
{
  GST_RTSP_RUNTIME_READY,
  GST_RTSP_RUNTIME_PLAYING,
  GST_RTSP_RUNTIME_RECORDING
} GstRTSPRuntimeState;
typedef enum
{
  GST_RTSP_RUNTIME_NOT_SENT,
  GST_RTSP_RUNTIME_MAYBE_SENT,
  GST_RTSP_RUNTIME_RESPONSE_RECEIVED
} GstRTSPRuntimeDispatch;

GST_RTSP_API
GstRTSPResult gst_rtsp_runtime_client_new (const GstRTSPUrl *url, GSocket *socket,
                                           GstRTSPVersion version, guint body_limit, guint32 initial_cseq,
                                           GstRTSPRuntimeClient **client);
/* These operations are serialized by the native owner. No request, retry,
 * authentication replay, version fallback, reconnect or cleanup is implicit. */
GST_RTSP_API
GstRTSPResult gst_rtsp_runtime_client_request (GstRTSPRuntimeClient *client,
                                               GstRTSPMessage *request, gint64 timeout);
GST_RTSP_API
GstRTSPResult gst_rtsp_runtime_client_receive (GstRTSPRuntimeClient *client,
                                               GstRTSPMessage *message, gint64 timeout);
GST_RTSP_API
GstRTSPResult gst_rtsp_runtime_client_respond (GstRTSPRuntimeClient *client,
                                               GstRTSPMessage *response, gint64 timeout);
/* Polls without consuming bytes or changing protocol state. */
GST_RTSP_API
GstRTSPResult gst_rtsp_runtime_client_wait (GstRTSPRuntimeClient *client, gint64 timeout);
GST_RTSP_API
guint32 gst_rtsp_runtime_client_cseq (GstRTSPRuntimeClient *client);
GST_RTSP_API
GBytes *gst_rtsp_runtime_client_received_bytes (GstRTSPRuntimeClient *client, gsize *head_length);
GST_RTSP_API
GstRTSPRuntimeDispatch gst_rtsp_runtime_client_dispatch (GstRTSPRuntimeClient *client);
/* Timings are observations only. Local elapsed time never closes a session. */
GST_RTSP_API
gboolean gst_rtsp_runtime_client_session_binding (GstRTSPRuntimeClient *client,
    const gchar *session, const gchar **aggregate, const gchar **generation);
GST_RTSP_API
GstRTSPResult gst_rtsp_runtime_client_bind_aggregate (GstRTSPRuntimeClient *client,
    const gchar *session, const gchar *uri, const gchar *generation);
GST_RTSP_API
gboolean gst_rtsp_runtime_client_session_info (GstRTSPRuntimeClient *client, const gchar *session,
                                               guint64 *timeout_seconds, gboolean *explicit_timeout,
                                               guint64 *control_response_age_us);
GST_RTSP_API
gboolean gst_rtsp_runtime_client_track_state (GstRTSPRuntimeClient *client, const gchar *session,
                                              const gchar *uri, GstRTSPRuntimeState *state);
/* Borrowed only until the next serialized operation or owner destruction. */
GST_RTSP_API
const GstRTSPTransport *gst_rtsp_runtime_client_track_transport (GstRTSPRuntimeClient *client,
                                                                 const gchar *session,
                                                                 const gchar *uri);
GST_RTSP_API
guint64 gst_rtsp_runtime_client_track_generation (GstRTSPRuntimeClient *client,
                                                  const gchar *session, const gchar *uri);
GST_RTSP_API
int gst_rtsp_runtime_client_receive_step (GstRTSPRuntimeClient *client, GstRTSPMessage *message);
/* Cancellation is the only operation allowed concurrently with receive/write.
 * The owner must join those operations before free. Neither sends TEARDOWN. */
GST_RTSP_API
void gst_rtsp_runtime_client_cancel (GstRTSPRuntimeClient *client);
GST_RTSP_API
void gst_rtsp_runtime_client_free (GstRTSPRuntimeClient *client);
GST_RTSP_API
int gst_rtsp_runtime_client_request_begin (GstRTSPRuntimeClient *client, GstRTSPMessage *request);
GST_RTSP_API
int gst_rtsp_runtime_client_respond_begin (GstRTSPRuntimeClient *client, GstRTSPMessage *response);
GST_RTSP_API
int gst_rtsp_runtime_client_write_step (GstRTSPRuntimeClient *client);
GST_RTSP_API
int gst_rtsp_runtime_client_send_data_begin (GstRTSPRuntimeClient *client, guint8 channel,
                                             const guint8 *bytes, gsize length);
GST_RTSP_API
gsize gst_rtsp_runtime_client_written_bytes (GstRTSPRuntimeClient *client);
GST_RTSP_API gboolean gst_rtsp_runtime_client_discard_retry (GstRTSPRuntimeClient *client);
guint64 gst_rtsp_runtime_client_write_boundary (const GstRTSPRuntimeClient *client);
GST_RTSP_API void gst_rtsp_runtime_client_invalidate (GstRTSPRuntimeClient *client);
/* The final response to the request in flight is read and checked, but changes
 * no session or track until take_response confirms it: its owner verifies it
 * first. Hold only while a request is pending; a response held and never taken
 * leaves every track as the last taken response confirmed it. */
GST_RTSP_API GstRTSPResult gst_rtsp_runtime_client_hold_response (GstRTSPRuntimeClient *client);
GST_RTSP_API GstRTSPResult gst_rtsp_runtime_client_take_response (GstRTSPRuntimeClient *client,
                                                                  GstRTSPMessage *message);
GST_RTSP_API guint32 gst_rtsp_runtime_client_next_cseq (GstRTSPRuntimeClient *client);
GST_RTSP_API gboolean gst_rtsp_runtime_setup_viable (GstRTSPMessage *request, GstRTSPVersion version);
GST_RTSP_API gboolean gst_rtsp_runtime_client_has_sessions (GstRTSPRuntimeClient *client);
GST_RTSP_API int gst_rtsp_runtime_client_check_response (GstRTSPRuntimeClient *client, GstRTSPMessage *response);
GST_RTSP_API int gst_rtsp_runtime_client_request_admission (GstRTSPRuntimeClient *client);
GST_RTSP_API gboolean gst_rtsp_runtime_client_request_ready (GstRTSPRuntimeClient *client);
GST_RTSP_API gboolean gst_rtsp_runtime_client_session_active (GstRTSPRuntimeClient *client,
                                                              const gchar *session);
G_END_DECLS
#endif
