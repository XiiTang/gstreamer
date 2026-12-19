/* Scalar/opaque ABI for the Rust owner. No GObject layout crosses this API. */
#ifndef GST_RUNTIME_API_H
#define GST_RUNTIME_API_H
#include <gst/gst.h>
G_BEGIN_DECLS
typedef struct _GstRuntimeRtsp GstRuntimeRtsp;
typedef struct _GstRuntimeRtspMessage GstRuntimeRtspMessage;
typedef struct
{
  const char *name;
  const char *value;
} GstRuntimeHeader;
typedef struct
{
  int kind, status, channel, version;
  const char *method, *uri, *reason;
  const guint8 *body, *raw;
  gsize body_length, raw_length, head_length;
} GstRuntimeRtspMessageView;
typedef struct
{
  int profile, lower_transport, mode_play, mode_record, rtcp_mux;
  int interleaved_first, interleaved_last;
  int client_first, client_last, server_first, server_last;
  const char *source, *destination;
  const char *src_host[2], *dest_host[2];
  guint32 src_port[2], dest_port[2];
  guint32 src_count, dest_count, ssrc_count;
  const guint32 *ssrcs;
  guint64 generation;
} GstRuntimeRtspTransportView;
/* View pointers are borrowed until the next serialized client operation. */
GST_API
int gst_runtime_rtsp_transport (GstRuntimeRtsp *client, const char *session, const char *uri,
                                GstRuntimeRtspTransportView *view);
GST_API
void gst_runtime_initialize (void);
/* Takes ownership of fd after g_socket_new_from_fd succeeds. The Rust owner
 * transfers a duplicated, connected local stream, never a remote address. */
GST_API int gst_runtime_rtsp_session_id (GstRuntimeRtsp *client, const gchar *id);
GST_API int gst_runtime_rtsp_has_sessions (GstRuntimeRtsp *client);
GST_API int gst_runtime_rtsp_discard_retry (GstRuntimeRtsp *client);
GST_API const gchar *gst_runtime_rtsp_termination (GstRuntimeRtsp *client, guint32 *sequence, gboolean *unsupported);
GST_API
int gst_runtime_rtsp_new (const char *uri, int fd, int version, guint body_limit, guint32 initial_cseq,
                          GstRuntimeRtsp **result, int *fd_taken);
GST_API
int gst_runtime_rtsp_request (GstRuntimeRtsp *client, const char *method, const char *uri,
                              const GstRuntimeHeader *headers, gsize header_count,
                              const guint8 *body, gsize length, gint64 timeout, guint32 *sequence,
                              int *dispatch);
GST_API
int gst_runtime_rtsp_respond (GstRuntimeRtsp *client, int status, const char *reason,
                              const GstRuntimeHeader *headers, gsize header_count,
                              const guint8 *body, gsize length, gint64 timeout);
GST_API
int gst_runtime_rtsp_wait (GstRuntimeRtsp *client, gint64 timeout);
GST_API
int gst_runtime_rtsp_receive (GstRuntimeRtsp *client, gint64 timeout,
                              GstRuntimeRtspMessage **result);
GST_API int gst_runtime_rtsp_receive_step (GstRuntimeRtsp *client, GstRuntimeRtspMessage **result);
GST_API
void gst_runtime_rtsp_message_view (GstRuntimeRtspMessage *message,
                                    GstRuntimeRtspMessageView *view);
GST_API
int gst_runtime_rtsp_message_header (GstRuntimeRtspMessage *message, guint index,
                                     GstRuntimeHeader *header);
GST_API
void gst_runtime_rtsp_message_free (GstRuntimeRtspMessage *message);
GST_API
int gst_runtime_rtsp_session_binding (GstRuntimeRtsp *client, const char *session,
    const char **aggregate, const char **generation);
GST_API
int gst_runtime_rtsp_bind_aggregate (GstRuntimeRtsp *client, const char *session,
    const char *uri, const char *generation);
GST_API
int gst_runtime_rtsp_session_info (GstRuntimeRtsp *client, const char *session,
                                   guint64 *timeout_seconds, int *explicit_timeout,
                                   guint64 *control_response_age_us);
GST_API
int gst_runtime_rtsp_state (GstRuntimeRtsp *client, const char *session, const char *uri);
GST_API
void gst_runtime_rtsp_cancel (GstRuntimeRtsp *client);
GST_API
void gst_runtime_rtsp_free (GstRuntimeRtsp *client);
GST_API
int gst_runtime_rtsp_request_begin (GstRuntimeRtsp *client, const char *method, const char *uri,
                                    const GstRuntimeHeader *headers, gsize count,
                                    const guint8 *body, gsize length, guint32 *sequence,
                                    int *dispatch);
GST_API
int gst_runtime_rtsp_check_response (GstRuntimeRtsp *client, int status, const char *reason,
                                    const GstRuntimeHeader *headers, gsize count,
                                    const guint8 *body, gsize length);
GST_API
int gst_runtime_rtsp_respond_begin (GstRuntimeRtsp *client, int status, const char *reason,
                                    const GstRuntimeHeader *headers, gsize count,
                                    const guint8 *body, gsize length);
GST_API
guint64 gst_runtime_rtsp_write_boundary (const GstRuntimeRtsp *client);
GST_API
int gst_runtime_rtsp_write_step (GstRuntimeRtsp *client, guint32 *sequence, int *dispatch);
GST_API
int gst_runtime_rtsp_send_data_begin (GstRuntimeRtsp *client, guint8 channel, const guint8 *bytes,
                                      gsize length);
GST_API void gst_runtime_rtsp_invalidate (GstRuntimeRtsp *client);
GST_API int gst_runtime_rtsp_hold_response (GstRuntimeRtsp *client);
GST_API int gst_runtime_rtsp_take_response (GstRuntimeRtsp *client, GstRuntimeRtspMessage *message);
GST_API guint32 gst_runtime_rtsp_next_cseq (GstRuntimeRtsp *client);
GST_API int gst_runtime_rtsp_setup_viable (GstRuntimeRtsp *client, const GstRuntimeHeader *headers, gsize count);
GST_API int gst_runtime_rtsp_request_admission (GstRuntimeRtsp *client);
GST_API int gst_runtime_rtsp_request_ready (GstRuntimeRtsp *client);
GST_API int gst_runtime_rtsp_session_active (GstRuntimeRtsp *client, const char *session);
G_END_DECLS
#endif
