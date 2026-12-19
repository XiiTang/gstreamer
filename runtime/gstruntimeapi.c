#include "gstruntimeapi.h"
#include <gst/rtsp/gstrtspruntimeclient.h>

struct _GstRuntimeRtsp
{
  GstRTSPRuntimeClient *client;
  GstRTSPVersion version;
};
struct _GstRuntimeRtspMessage
{
  GstRTSPMessage message;
  GBytes *raw;
  gsize head_length;
};

void
gst_runtime_initialize (void)
{
  gst_init (NULL, NULL);
}

int
gst_runtime_rtsp_new (const char *uri, int fd, int version, guint body_limit, guint32 initial_cseq,
                      GstRuntimeRtsp **output, int *fd_taken)
{
  *output = NULL;
  *fd_taken = FALSE;
  if (version != 1 && version != 2)
    return GST_RTSP_EINVAL;
  GstRTSPUrl *url = NULL;
  GstRTSPResult result = gst_rtsp_url_parse (uri, &url);
  if (result != GST_RTSP_OK)
    return result;
  GError *error = NULL;
  GSocket *socket = g_socket_new_from_fd (fd, &error);
  if (!socket)
    {
      g_clear_error (&error);
      gst_rtsp_url_free (url);
      return GST_RTSP_ESYS;
    }
  *fd_taken = TRUE;
  GstRuntimeRtsp *client = g_new0 (GstRuntimeRtsp, 1);
  client->version = version == 1 ? GST_RTSP_VERSION_1_0 : GST_RTSP_VERSION_2_0;
  result = gst_rtsp_runtime_client_new (url, socket, client->version, body_limit, initial_cseq, &client->client);
  gst_rtsp_url_free (url);
  g_object_unref (socket);
  if (result == GST_RTSP_OK)
    *output = client;
  else
    g_free (client);
  return result;
}

static GstRTSPResult
fields (GstRTSPMessage *message, const GstRuntimeHeader *headers, gsize count, const guint8 *body,
        gsize length)
{
  if (length > G_MAXUINT || (count && !headers) || (length && !body))
    return GST_RTSP_EINVAL;
  for (gsize i = 0; i < count; i++)
    {
      if (!headers[i].name || !headers[i].value)
        return GST_RTSP_EINVAL;
      GstRTSPResult result
          = gst_rtsp_message_add_header_by_name (message, headers[i].name, headers[i].value);
      if (result != GST_RTSP_OK)
        return result;
    }
  if (length)
    return gst_rtsp_message_set_body (message, body, length);
  return GST_RTSP_OK;
}

int
gst_runtime_rtsp_setup_viable (GstRuntimeRtsp *client, const GstRuntimeHeader *headers, gsize count)
{
  GstRTSPMessage message = { 0 };
  GstRTSPResult result = gst_rtsp_message_init_request (&message, GST_RTSP_SETUP, "*");
  if (result == GST_RTSP_OK)
    result = fields (&message, headers, count, NULL, 0);
  if (result == GST_RTSP_OK && !gst_rtsp_runtime_setup_viable (&message, client->version))
    result = GST_RTSP_EINVAL;
  gst_rtsp_message_unset (&message);
  return result;
}

static int
request_mode (GstRuntimeRtsp *client, const char *method, const char *uri,
              const GstRuntimeHeader *headers, gsize count, const guint8 *body, gsize length,
              gint64 timeout, guint32 *sequence, int *dispatch, gboolean incremental)
{
  GstRTSPMessage message = { 0 };
  *sequence = 0;
  *dispatch = GST_RTSP_RUNTIME_NOT_SENT;
  GstRTSPMethod parsed = gst_rtsp_find_method (method);
  if (parsed == GST_RTSP_INVALID)
    return GST_RTSP_EINVAL;
  GstRTSPResult result = gst_rtsp_message_init_request (&message, parsed, uri);
  message.type_data.request.version = client->version;
  if (result == GST_RTSP_OK)
    result = fields (&message, headers, count, body, length);
  if (result == GST_RTSP_OK)
    {
      result = incremental ? gst_rtsp_runtime_client_request_begin (client->client, &message)
                           : gst_rtsp_runtime_client_request (client->client, &message, timeout);
      if (result != GST_RTSP_EINVAL && result != GST_RTSP_RUNTIME_SESSION_LIMIT
          && result != GST_RTSP_RUNTIME_TRACK_LIMIT)
        {
          *sequence = gst_rtsp_runtime_client_cseq (client->client);
          *dispatch = gst_rtsp_runtime_client_dispatch (client->client);
        }
    }
  gst_rtsp_message_unset (&message);
  return result;
}

int
gst_runtime_rtsp_request (GstRuntimeRtsp *client, const char *method, const char *uri,
                          const GstRuntimeHeader *headers, gsize count, const guint8 *body,
                          gsize length, gint64 timeout, guint32 *sequence, int *dispatch)
{
  return request_mode (client, method, uri, headers, count, body, length, timeout, sequence,
                       dispatch, FALSE);
}
int
gst_runtime_rtsp_request_begin (GstRuntimeRtsp *client, const char *method, const char *uri,
                                const GstRuntimeHeader *headers, gsize count, const guint8 *body,
                                gsize length, guint32 *sequence, int *dispatch)
{
  return request_mode (client, method, uri, headers, count, body, length, 0, sequence, dispatch,
                       TRUE);
}

typedef enum { SEND_BLOCKING, BEGIN_WRITE, CHECK_RESPONSE } ResponseMode;

static int
respond_mode (GstRuntimeRtsp *client, int status, const char *reason,
              const GstRuntimeHeader *headers, gsize count, const guint8 *body, gsize length,
              gint64 timeout, ResponseMode mode)
{
  if (status < 100 || status > 999)
    return GST_RTSP_EINVAL;
  GstRTSPMessage message = { 0 };
  GstRTSPResult result = gst_rtsp_message_init_response (&message, status, reason, NULL);
  message.type_data.response.version = client->version;
  if (result == GST_RTSP_OK)
    result = fields (&message, headers, count, body, length);
  if (result == GST_RTSP_OK)
    result = mode == CHECK_RESPONSE ? gst_rtsp_runtime_client_check_response (client->client, &message)
             : mode == BEGIN_WRITE ? gst_rtsp_runtime_client_respond_begin (client->client, &message)
                         : gst_rtsp_runtime_client_respond (client->client, &message, timeout);
  gst_rtsp_message_unset (&message);
  return result;
}

int
gst_runtime_rtsp_respond (GstRuntimeRtsp *client, int status, const char *reason,
                          const GstRuntimeHeader *headers, gsize count, const guint8 *body,
                          gsize length, gint64 timeout)
{
  return respond_mode (client, status, reason, headers, count, body, length, timeout, SEND_BLOCKING);
}
int
gst_runtime_rtsp_respond_begin (GstRuntimeRtsp *client, int status, const char *reason,
                                const GstRuntimeHeader *headers, gsize count, const guint8 *body,
                                gsize length)
{
  return respond_mode (client, status, reason, headers, count, body, length, 0, BEGIN_WRITE);
}
int
gst_runtime_rtsp_has_sessions (GstRuntimeRtsp *client)
{
  return gst_rtsp_runtime_client_has_sessions (client->client);
}

int
gst_runtime_rtsp_check_response (GstRuntimeRtsp *client, int status, const char *reason,
                                const GstRuntimeHeader *headers, gsize count, const guint8 *body,
                                gsize length)
{
  return respond_mode (client, status, reason, headers, count, body, length, 0, CHECK_RESPONSE);
}
guint64
gst_runtime_rtsp_write_boundary (const GstRuntimeRtsp *client)
{
  return gst_rtsp_runtime_client_write_boundary (client->client);
}
int
gst_runtime_rtsp_write_step (GstRuntimeRtsp *client, guint32 *sequence, int *dispatch)
{
  int result = gst_rtsp_runtime_client_write_step (client->client);
  *sequence = gst_rtsp_runtime_client_cseq (client->client);
  *dispatch = gst_rtsp_runtime_client_written_bytes (client->client) > 0;
  return result;
}
int
gst_runtime_rtsp_send_data_begin (GstRuntimeRtsp *client, guint8 channel, const guint8 *bytes,
                                  gsize length)
{
  return gst_rtsp_runtime_client_send_data_begin (client->client, channel, bytes, length);
}

int
gst_runtime_rtsp_wait (GstRuntimeRtsp *client, gint64 timeout)
{
  return gst_rtsp_runtime_client_wait (client->client, timeout);
}
int
gst_runtime_rtsp_receive (GstRuntimeRtsp *client, gint64 timeout, GstRuntimeRtspMessage **output)
{
  *output = NULL;
  GstRuntimeRtspMessage *message = g_new0 (GstRuntimeRtspMessage, 1);
  int result = gst_rtsp_runtime_client_receive (client->client, &message->message, timeout);
  /* Even a malformed response is returned as raw evidence, with the error. */
  message->raw = gst_rtsp_runtime_client_received_bytes (client->client, &message->head_length);
  *output = message;
  return result;
}
int
gst_runtime_rtsp_receive_step (GstRuntimeRtsp *client, GstRuntimeRtspMessage **output)
{
  GstRuntimeRtspMessage *message = g_new0 (GstRuntimeRtspMessage, 1);
  int result = gst_rtsp_runtime_client_receive_step (client->client, &message->message);
  if (result != 1)
    message->raw = gst_rtsp_runtime_client_received_bytes (client->client, &message->head_length);
  *output = message;
  return result;
}
void
gst_runtime_rtsp_message_view (GstRuntimeRtspMessage *message, GstRuntimeRtspMessageView *view)
{
  *view = (GstRuntimeRtspMessageView){ 0 };
  GstRTSPMessage *value = &message->message;
  view->kind = value->type;
  if (value->type == GST_RTSP_MESSAGE_REQUEST)
    {
      view->method = gst_rtsp_method_as_text (value->type_data.request.method);
      view->uri = value->type_data.request.uri;
      view->version = value->type_data.request.version;
    }
  else if (value->type == GST_RTSP_MESSAGE_RESPONSE)
    {
      view->status = value->type_data.response.code;
      view->reason = value->type_data.response.reason;
      view->version = value->type_data.response.version;
    }
  else if (value->type == GST_RTSP_MESSAGE_DATA)
    {
      view->channel = value->type_data.data.channel;
    }
  guint length = 0;
  guint8 *body = NULL;
  gst_rtsp_message_get_body (value, &body, &length);
  view->body = body;
  /* GstRTSPConnection appends a convenience NUL and includes it in
   * GstRTSPMessage.body_size, for both text bodies and interleaved data.
   * This result is exclusively receive-created; expose only wire bytes. */
  view->body_length = length ? length - 1 : 0;
  view->head_length = message->head_length;
  if (message->raw)
    view->raw = g_bytes_get_data (message->raw, &view->raw_length);
}
int
gst_runtime_rtsp_message_header (GstRuntimeRtspMessage *message, guint index,
                                 GstRuntimeHeader *header)
{
  return gst_rtsp_message_header_at (&message->message, index, &header->name, &header->value);
}
void
gst_runtime_rtsp_message_free (GstRuntimeRtspMessage *message)
{
  if (!message)
    return;
  gst_rtsp_message_unset (&message->message);
  g_clear_pointer (&message->raw, g_bytes_unref);
  g_free (message);
}
int
gst_runtime_rtsp_session_info (GstRuntimeRtsp *client, const char *session,
                               guint64 *timeout_seconds, int *explicit_timeout,
                               guint64 *control_response_age_us)
{
  gboolean explicit_value;
  if (!gst_rtsp_runtime_client_session_info (client->client, session, timeout_seconds,
                                             &explicit_value, control_response_age_us))
    return 1;
  *explicit_timeout = explicit_value;
  return 0;
}
int
gst_runtime_rtsp_state (GstRuntimeRtsp *client, const char *session, const char *uri)
{
  GstRTSPRuntimeState state;
  return gst_rtsp_runtime_client_track_state (client->client, session, uri, &state) ? (int)state
                                                                                    : -1;
}
int
gst_runtime_rtsp_transport (GstRuntimeRtsp *client, const char *session, const char *uri,
                            GstRuntimeRtspTransportView *view)
{
  if (!client || !session || !uri || !view)
    return GST_RTSP_EINVAL;
  memset (view, 0, sizeof (*view));
  const GstRTSPTransport *transport
      = gst_rtsp_runtime_client_track_transport (client->client, session, uri);
  if (!transport)
    return 1;
  view->generation = gst_rtsp_runtime_client_track_generation (client->client, session, uri);
  view->profile = transport->profile;
  view->lower_transport = transport->lower_transport;
  view->mode_play = transport->mode_play;
  view->mode_record = transport->mode_record;
  view->rtcp_mux = transport->rtcp_mux;
  view->interleaved_first = transport->interleaved.min;
  view->interleaved_last = transport->interleaved.max;
  view->client_first = transport->client_port.min;
  view->client_last = transport->client_port.max;
  view->server_first = transport->server_port.min;
  view->server_last = transport->server_port.max;
  view->source = transport->source;
  view->destination = transport->destination;
  view->src_count = transport->src_addr_count;
  view->dest_count = transport->dest_addr_count;
  for (guint i = 0; i < 2; i++)
    {
      view->src_host[i] = transport->src_addr[i].host;
      view->src_port[i] = transport->src_addr[i].port;
      view->dest_host[i] = transport->dest_addr[i].host;
      view->dest_port[i] = transport->dest_addr[i].port;
    }
  if (transport->ssrcs)
    {
      view->ssrc_count = transport->ssrcs->len;
      view->ssrcs = (const guint32 *)transport->ssrcs->data;
    }
  return 0;
}
void
gst_runtime_rtsp_cancel (GstRuntimeRtsp *client)
{
  gst_rtsp_runtime_client_cancel (client->client);
}
void
gst_runtime_rtsp_free (GstRuntimeRtsp *client)
{
  gst_rtsp_runtime_client_free (client->client);
  g_free (client);
}

void
gst_runtime_rtsp_invalidate (GstRuntimeRtsp *client)
{
  gst_rtsp_runtime_client_invalidate (client->client);
}
int
gst_runtime_rtsp_hold_response (GstRuntimeRtsp *client)
{
  return gst_rtsp_runtime_client_hold_response (client->client);
}
int
gst_runtime_rtsp_take_response (GstRuntimeRtsp *client, GstRuntimeRtspMessage *message)
{
  return gst_rtsp_runtime_client_take_response (client->client, &message->message);
}

guint32
gst_runtime_rtsp_next_cseq (GstRuntimeRtsp *client)
{
  return gst_rtsp_runtime_client_next_cseq (client->client);
}

int
gst_runtime_rtsp_request_admission (GstRuntimeRtsp *client)
{
  return gst_rtsp_runtime_client_request_admission (client ? client->client : NULL);
}
int
gst_runtime_rtsp_request_ready (GstRuntimeRtsp *client)
{
  return client && gst_rtsp_runtime_client_request_ready (client->client);
}
int
gst_runtime_rtsp_session_active (GstRuntimeRtsp *client, const char *session)
{
  return client && gst_rtsp_runtime_client_session_active (client->client, session);
}

int
gst_runtime_rtsp_session_binding (GstRuntimeRtsp *client, const char *session,
                                  const char **aggregate, const char **generation)
{
  return gst_rtsp_runtime_client_session_binding (client->client, session, aggregate,
                                                  generation) ? 0 : 1;
}
int
gst_runtime_rtsp_bind_aggregate (GstRuntimeRtsp *client, const char *session,
                                 const char *uri, const char *generation)
{
  return gst_rtsp_runtime_client_bind_aggregate (client->client, session, uri, generation);
}

int
gst_runtime_rtsp_session_id (GstRuntimeRtsp *client, const gchar *id)
{
  return gst_rtsp_runtime_session_id (client->version, id);
}

int
gst_runtime_rtsp_discard_retry (GstRuntimeRtsp *client)
{
  return gst_rtsp_runtime_client_discard_retry (client->client);
}

const gchar *
gst_runtime_rtsp_termination (GstRuntimeRtsp *client, guint32 *sequence, gboolean *unsupported)
{
  return gst_rtsp_runtime_client_termination (client->client, sequence, unsupported);
}
