#include "gstrtspruntimeclient.h"
#include "gstrtsptransport.h"
#include <string.h>

typedef struct
{
  GstRTSPRuntimeState state;
  GstRTSPTransport *transport;
  guint64 generation;
} RuntimeTrack;
static void
track_free (gpointer value)
{
  RuntimeTrack *track = value;
  gst_rtsp_transport_free (track->transport);
  g_free (track);
}
typedef struct
{
  gboolean bound;
  gchar *aggregate;
  gchar *generation;
  GHashTable *tracks;
  guint64 timeout_seconds;
  gboolean timeout_explicit;
  gint64 last_control_response;
} RuntimeSession;
struct _GstRTSPRuntimeClient
{
  GstRTSPConnection *connection;
  GstRTSPVersion version;
  gchar *root;
  GHashTable *sessions;
  guint live_tracks;
  guint64 track_generation;
  gboolean pending, unknown, writing_request;
  /* The final response to the request in flight changes no state until its
   * owner takes it; one is held, read but not yet taken. */
  gboolean hold, held;
  guint32 cseq;
  GstRTSPMethod method;
  gchar *termination;
  gboolean unsupported;
  guint32 terminated_cseq;
  GPtrArray *offers;
  gchar *uri, *session;
  GstRTSPRuntimeDispatch dispatch;
};
static void
session_free (gpointer data)
{
  RuntimeSession *session = data;
  g_free (session->aggregate);
  g_free (session->generation);
  g_hash_table_unref (session->tracks);
  g_free (session);
}
static void
pending_clear (GstRTSPRuntimeClient *client)
{
  g_clear_pointer (&client->offers, g_ptr_array_unref);
  client->pending = FALSE;
  client->hold = FALSE;
  client->held = FALSE;
  g_clear_pointer (&client->uri, g_free);
  g_clear_pointer (&client->session, g_free);
}
static RuntimeSession *
lookup (GstRTSPRuntimeClient *client, const gchar *id)
{
  return id ? g_hash_table_lookup (client->sessions, id) : NULL;
}
static void
transition (GstRTSPRuntimeClient *client, RuntimeSession *session, GstRTSPRuntimeState state)
{
  if (!session)
    return;
  if (!strcmp (client->uri, session->aggregate))
    {
      GHashTableIter iter;
      gpointer key, value;
      g_hash_table_iter_init (&iter, session->tracks);
      while (g_hash_table_iter_next (&iter, &key, &value))
        ((RuntimeTrack *)value)->state = state;
    }
  else if (g_hash_table_contains (session->tracks, client->uri))
    {
      ((RuntimeTrack *)g_hash_table_lookup (session->tracks, client->uri))->state = state;
    }
}
static GstRTSPResult
setup_capacity (GstRTSPRuntimeClient *client, RuntimeSession *session, const gchar *uri)
{
  if (!session && g_hash_table_size (client->sessions) >= 64)
    return (GstRTSPResult) GST_RTSP_RUNTIME_SESSION_LIMIT;
  if ((!session || !g_hash_table_contains (session->tracks, uri))
      && client->live_tracks >= 256)
    return (GstRTSPResult) GST_RTSP_RUNTIME_TRACK_LIMIT;
  return GST_RTSP_OK;
}

static RuntimeSession *
retire (GstRTSPRuntimeClient *client, RuntimeSession *session, gboolean whole)
{
  if (!session)
    return NULL;
  if (whole || !strcmp (client->uri, session->aggregate))
    {
      client->live_tracks -= g_hash_table_size (session->tracks);
      g_hash_table_remove (client->sessions, client->session);
      return NULL;
    }
  if (g_hash_table_remove (session->tracks, client->uri))
    client->live_tracks--;
  if (g_hash_table_size (session->tracks))
    return session;
  g_hash_table_remove (client->sessions, client->session);
  return NULL;
}
/* The control connection is unusable. A track keeps the state its last
 * response confirmed: an RTSP session is not bound to its connection
 * (RFC 2326 1.1), and the client's state changes only on a reply. */
static GstRTSPResult
unknown (GstRTSPRuntimeClient *client, GstRTSPResult result)
{
  client->unknown = TRUE;
  return result;
}
static gboolean
valid_uri (const gchar *value)
{
  if (!value || !value[0])
    return FALSE;
  for (const guchar *p = (const guchar *)value; *p; p++)
    if (*p <= 0x20 || *p == 0x7f)
      return FALSE;
  return TRUE;
}
/* Both inputs have an authority without userinfo. Keep the resource
 * spelling significant, including a query without a path. */
gboolean
gst_rtsp_runtime_same_control (const char *control, const char *track)
{
  const char *authority = strstr (control, "://");
  if (!authority)
    return FALSE;
  gsize length = authority + 3 - control + strcspn (authority + 3, "/?");
  return !g_ascii_strncasecmp (control, track, length)
         && !strcmp (control + length, track + length);
}
gboolean
gst_rtsp_runtime_session_id (GstRTSPVersion version, const gchar *id)
{
  if (!*id || (version == GST_RTSP_VERSION_2_0 && strlen (id) > 256))
    return FALSE;
  for (const gchar *p = id; *p; p++)
    if (!g_ascii_isalnum (*p) && !strchr ("$-_.+", *p))
      return FALSE;
  return TRUE;
}
static gchar *
session_header (GstRTSPVersion version, GstRTSPMessage *message, gboolean retirement, guint64 *timeout_seconds, gboolean *explicit_timeout)
{
  gchar *value = NULL;
  if (timeout_seconds)
    *timeout_seconds = 60;
  if (explicit_timeout)
    *explicit_timeout = FALSE;
  if (gst_rtsp_message_get_header (message, GST_RTSP_HDR_SESSION, &value, 0) != GST_RTSP_OK)
    return NULL;
  if (gst_rtsp_message_get_header (message, GST_RTSP_HDR_SESSION, NULL, 1) == GST_RTSP_OK)
    return NULL;
  /* g_strsplit() returns no element at all for an empty string */
  if (!*value)
    return NULL;
  gchar **parts = g_strsplit (value, ";", 2);
  gchar *id = g_strstrip (parts[0]);
  gboolean valid = gst_rtsp_runtime_session_id (version, id);
  if (valid && parts[1] && !retirement)
    {
      /* RFC 2326 12.37 / RFC 7826 10.5: timeout is response-only. */
      gchar *parameter = g_strstrip (parts[1]);
      gchar *equal = strchr (parameter, '=');
      valid = message->type == GST_RTSP_MESSAGE_RESPONSE && equal;
      if (valid)
        {
          *equal = 0;
          valid = !g_ascii_strcasecmp (g_strstrip (parameter), "timeout");
          gchar *number = g_strstrip (equal + 1);
          guint64 seconds = 0;
          valid = valid && *number;
          for (const gchar *p = number; valid && *p; p++)
            {
              if (!g_ascii_isdigit (*p) || seconds > (G_MAXUINT64 - (*p - '0')) / 10)
                valid = FALSE;
              else
                seconds = seconds * 10 + (*p - '0');
            }
          if (valid)
            {
              if (timeout_seconds)
                *timeout_seconds = seconds;
              if (explicit_timeout)
                *explicit_timeout = TRUE;
            }
        }
    }
  gchar *result = valid ? g_strdup (id) : NULL;
  g_strfreev (parts);
  return result;
}
GstRTSPResult
gst_rtsp_runtime_client_new (const GstRTSPUrl *url, GSocket *socket, GstRTSPVersion version,
                             guint limit, guint32 initial_cseq, GstRTSPRuntimeClient **output)
{
  g_return_val_if_fail (output && url, GST_RTSP_EINVAL);
  *output = NULL;
  if (version != GST_RTSP_VERSION_1_0 && version != GST_RTSP_VERSION_2_0)
    return GST_RTSP_EINVAL;
  GstRTSPRuntimeClient *client = g_new0 (GstRTSPRuntimeClient, 1);
  GstRTSPResult result
      = gst_rtsp_connection_create_runtime_client (url, socket, limit, initial_cseq, &client->connection);
  if (result != GST_RTSP_OK)
    {
      g_free (client);
      return result;
    }
  client->version = version;
  client->root = gst_rtsp_url_get_request_uri (url);
  client->sessions = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, session_free);
  *output = client;
  return GST_RTSP_OK;
}
guint32
gst_rtsp_runtime_client_next_cseq (GstRTSPRuntimeClient *client)
{
  return gst_rtsp_connection_next_cseq (client->connection, client->version);
}
static void
free_offer (gpointer data)
{
  gst_rtsp_transport_free (data);
}

static GPtrArray *
setup_offers (GstRTSPMessage *request, GstRTSPVersion version)
{
  gchar *field;
  if (version == GST_RTSP_VERSION_2_0
      && (gst_rtsp_message_get_header (request, GST_RTSP_HDR_ACCEPT_RANGES, &field, 0)
              != GST_RTSP_OK
          || !field[strspn (field, " \t")]))
    return NULL;
  GPtrArray *offers = g_ptr_array_new_with_free_func (free_offer);
  for (gint i = 0; gst_rtsp_message_get_header (request, GST_RTSP_HDR_TRANSPORT, &field, i)
                   == GST_RTSP_OK; i++)
    {
      gboolean quoted = FALSE;
      const gchar *start = field;
      for (const gchar *p = start;; p++)
        {
          if (quoted && *p == '\\' && p[1])
            {
              p++;
              continue;
            }
          if (*p == '"')
            quoted = !quoted;
          if (!*p || (!quoted && *p == ','))
            {
              gchar *value = g_strndup (start, p - start);
              GstRTSPTransport *offer;
              gst_rtsp_transport_new (&offer);
              GstRTSPResult parsed = gst_rtsp_transport_parse_version (value, version, offer);
              g_free (value);
              /* Send the complete offer. Only alternatives we can install
               * participate in selection after the peer has chosen. */
              if (parsed == GST_RTSP_OK)
                g_ptr_array_add (offers, offer);
              else
                gst_rtsp_transport_free (offer);
              if (!*p)
                break;
              start = p + 1;
            }
        }
    }
  if (offers->len)
    return offers;
  g_ptr_array_unref (offers);
  return NULL;
}

static gboolean
offered (GPtrArray *offers, GstRTSPTransport *selected)
{
  for (guint i = 0; i < offers->len; i++)
    {
      GstRTSPTransport *offer = g_ptr_array_index (offers, i);
      if (offer->trans == selected->trans && offer->profile == selected->profile
          && offer->lower_transport == selected->lower_transport
          /* MediaMTX accepts RECORD in 1.0 without echoing the mode.
           * The parser's default PLAY is not an explicit selection. */
          && (!gst_rtsp_transport_has_mode (selected)
              || (offer->mode_play == selected->mode_play
                  && offer->mode_record == selected->mode_record))
          && offer->rtcp_mux == selected->rtcp_mux
          && (offer->interleaved.min >= 0) == (selected->interleaved.min >= 0))
        return TRUE;
    }
  return FALSE;
}

/* Each track occupies its RTP and RTCP channels, not the interval between them. */
static gboolean
assign_channels (GstRTSPRuntimeClient *client, const gchar *id, GstRTSPRange *channels)
{
  if (channels->min < 0)
    return TRUE;
  gboolean used[256] = { FALSE };
  GHashTableIter sessions, tracks;
  gpointer session_key, session_value, track_key, track_value;
  g_hash_table_iter_init (&sessions, client->sessions);
  while (g_hash_table_iter_next (&sessions, &session_key, &session_value))
    {
      g_hash_table_iter_init (&tracks, ((RuntimeSession *)session_value)->tracks);
      while (g_hash_table_iter_next (&tracks, &track_key, &track_value))
        {
          if (!strcmp (session_key, id) && !strcmp (track_key, client->uri))
            continue;
          RuntimeTrack *other = track_value;
          GstRTSPRange occupied = other->transport->interleaved;
          if (occupied.min >= 0)
            used[occupied.min] = TRUE;
          if (occupied.max >= 0)
            used[occupied.max] = TRUE;
        }
    }
  if (used[channels->min])
    return FALSE;
  if (channels->max < 0 && client->version == GST_RTSP_VERSION_1_0)
    {
      gint next = channels->min + 1;
      while (next < 256 && used[next])
        next++;
      if (next == 256)
        return FALSE;
      channels->max = next;
    }
  return channels->max < 0 || !used[channels->max];
}

gboolean
gst_rtsp_runtime_setup_viable (GstRTSPMessage *request, GstRTSPVersion version)
{
  GPtrArray *offers = setup_offers (request, version);
  if (!offers)
    return FALSE;
  g_ptr_array_unref (offers);
  return TRUE;
}

static gboolean
aggregate_only (RuntimeSession *session)
{
  return session->bound || g_hash_table_size (session->tracks) > 1;
}

/* Writer admission precedes credential acquisition and request construction. */
int
gst_rtsp_runtime_client_request_admission (GstRTSPRuntimeClient *client)
{
  if (client && gst_rtsp_connection_write_pending (client->connection))
    return 1;
  if (!client || client->pending || client->unknown || !gst_rtsp_runtime_client_next_cseq (client))
    return GST_RTSP_EINVAL;
  return GST_RTSP_OK;
}

static int
request_mode (GstRTSPRuntimeClient *client, GstRTSPMessage *request, gint64 timeout,
              gboolean incremental)
{
  int admission = gst_rtsp_runtime_client_request_admission (client);
  if (admission != GST_RTSP_OK)
    return admission == 1 && !incremental ? GST_RTSP_EINVAL : admission;
  g_return_val_if_fail (request, GST_RTSP_EINVAL);
  if (!gst_rtsp_message_is_safe_to_serialize (request)
      || request->type != GST_RTSP_MESSAGE_REQUEST
      || request->type_data.request.version != client->version
      || !valid_uri (request->type_data.request.uri))
    return GST_RTSP_EINVAL;
  GstRTSPMethod method = request->type_data.request.method;
  switch (method)
    {
    case GST_RTSP_OPTIONS:
    case GST_RTSP_DESCRIBE:
    case GST_RTSP_SETUP:
    case GST_RTSP_PLAY:
    case GST_RTSP_PAUSE:
    case GST_RTSP_TEARDOWN:
    case GST_RTSP_GET_PARAMETER:
    case GST_RTSP_SET_PARAMETER:
      break;
    case GST_RTSP_ANNOUNCE:
    case GST_RTSP_RECORD:
      if (client->version != GST_RTSP_VERSION_1_0)
        return GST_RTSP_EINVAL;
      break;
    default:
      return GST_RTSP_EINVAL;
    }
  if (gst_rtsp_message_get_header (request, GST_RTSP_HDR_CSEQ, NULL, 0) == GST_RTSP_OK
      || gst_rtsp_message_get_header (request, GST_RTSP_HDR_CONTENT_LENGTH, NULL, 0) == GST_RTSP_OK)
    return GST_RTSP_EINVAL;
  gchar *id = session_header (client->version, request, FALSE, NULL, NULL);
  RuntimeSession *session = lookup (client, id);
  if ((id && !session)
      || (!id
          && gst_rtsp_message_get_header (request, GST_RTSP_HDR_SESSION, NULL, 0) == GST_RTSP_OK))
    {
      g_free (id);
      return GST_RTSP_EINVAL;
    }
  if (method == GST_RTSP_PLAY || method == GST_RTSP_PAUSE || method == GST_RTSP_RECORD
      || method == GST_RTSP_TEARDOWN)
    {
      const gchar *uri = request->type_data.request.uri;
      RuntimeTrack *track = session ? g_hash_table_lookup (session->tracks, uri) : NULL;
      if (!session || (strcmp (uri, session->aggregate)
                       && (!track || (client->version == GST_RTSP_VERSION_2_0
                                      && aggregate_only (session)
                                      && (method != GST_RTSP_TEARDOWN
                                          || track->state != GST_RTSP_RUNTIME_READY)))))
        {
          g_free (id);
          return GST_RTSP_EINVAL;
        }
    }
  if (method == GST_RTSP_SETUP)
    {
      GPtrArray *offers = setup_offers (request, client->version);
      if (!offers)
        {
          g_free (id);
          return GST_RTSP_EINVAL;
        }
      GstRTSPResult capacity = setup_capacity (client, session, request->type_data.request.uri);
      if (capacity != GST_RTSP_OK)
        {
          g_free (id);
          g_ptr_array_unref (offers);
          return capacity;
        }
      client->offers = offers;
    }
  guint32 sequence = gst_rtsp_runtime_client_next_cseq (client);
  client->method = method;
  client->uri = g_strdup (request->type_data.request.uri);
  client->session = id;
  client->cseq = sequence;
  client->pending = TRUE;
  client->dispatch = GST_RTSP_RUNTIME_NOT_SENT;
  int result = incremental ? gst_rtsp_connection_write_begin (client->connection, request)
                           : gst_rtsp_connection_send_usec (client->connection, request, timeout);
  client->writing_request = incremental && result == GST_RTSP_OK;
  if (!incremental
      && (result == GST_RTSP_OK || gst_rtsp_connection_written_bytes (client->connection) > 0))
    client->dispatch = GST_RTSP_RUNTIME_MAYBE_SENT;
  if (result != GST_RTSP_OK)
    {
      if (client->dispatch == GST_RTSP_RUNTIME_NOT_SENT)
        pending_clear (client);
      else
        unknown (client, result);
    }
  return result;
}
GstRTSPResult
gst_rtsp_runtime_client_request (GstRTSPRuntimeClient *client, GstRTSPMessage *request,
                                 gint64 timeout)
{
  return request_mode (client, request, timeout, FALSE);
}
int
gst_rtsp_runtime_client_request_begin (GstRTSPRuntimeClient *client, GstRTSPMessage *request)
{
  return request_mode (client, request, 0, TRUE);
}
int
gst_rtsp_runtime_client_write_step (GstRTSPRuntimeClient *client)
{
  g_return_val_if_fail (client && !client->unknown, GST_RTSP_EINVAL);
  int result = gst_rtsp_connection_write_step (client->connection);
  if (client->writing_request && gst_rtsp_connection_written_bytes (client->connection) > 0
      && client->dispatch == GST_RTSP_RUNTIME_NOT_SENT)
    client->dispatch = GST_RTSP_RUNTIME_MAYBE_SENT;
  if (result < 0)
    return unknown (client, result);
  if (result == 0)
    client->writing_request = FALSE;
  return result;
}
int
gst_rtsp_runtime_client_check_response (GstRTSPRuntimeClient *client, GstRTSPMessage *response)
{
  return gst_rtsp_connection_check_response (client->connection, response);
}

int
gst_rtsp_runtime_client_respond_begin (GstRTSPRuntimeClient *client, GstRTSPMessage *response)
{
  g_return_val_if_fail (client && response, GST_RTSP_EINVAL);
  if (client->unknown || response->type != GST_RTSP_MESSAGE_RESPONSE
      || response->type_data.response.version != client->version)
    return GST_RTSP_EINVAL;
  int result = gst_rtsp_connection_write_begin (client->connection, response);
  if (result == 0)
    client->writing_request = FALSE;
  return result;
}
int
gst_rtsp_runtime_client_send_data_begin (GstRTSPRuntimeClient *client, guint8 channel,
                                         const guint8 *bytes, gsize length)
{
  g_return_val_if_fail (client && bytes && length && length <= 65535, GST_RTSP_EINVAL);
  if (client->unknown)
    return GST_RTSP_EINVAL;
  if (gst_rtsp_connection_write_pending (client->connection))
    return 1;
  gboolean found = FALSE;
  GHashTableIter sessions, tracks;
  gpointer key, value, track_key, track_value;
  g_hash_table_iter_init (&sessions, client->sessions);
  while (g_hash_table_iter_next (&sessions, &key, &value))
    {
      g_hash_table_iter_init (&tracks, ((RuntimeSession *)value)->tracks);
      while (g_hash_table_iter_next (&tracks, &track_key, &track_value))
        {
          RuntimeTrack *track = track_value;
          GstRTSPRange range = track->transport->interleaved;
          if (range.min >= 0 && channel >= range.min
              && channel <= (range.max < 0 ? range.min : range.max))
            found = TRUE;
        }
    }
  if (!found)
    return GST_RTSP_EINVAL;
  GstRTSPMessage message = { 0 };
  gst_rtsp_message_init_data (&message, channel);
  gst_rtsp_message_set_body (&message, bytes, length);
  int result = gst_rtsp_connection_write_begin (client->connection, &message);
  gst_rtsp_message_unset (&message);
  if (result == 0)
    client->writing_request = FALSE;
  return result;
}
static GstRTSPResult take_final (GstRTSPRuntimeClient *client, GstRTSPMessage *message);
/* A peer TEARDOWN or REDIRECT takes effect on receipt, independently of delivery
 * of the request to the application. */
static void
terminate (GstRTSPRuntimeClient *client, GstRTSPMessage *message)
{
  const gchar *uri = message->type_data.request.uri;
  gboolean redirect = message->type_data.request.method == GST_RTSP_REDIRECT;
  gboolean all = redirect
      ? gst_rtsp_message_get_header (message, GST_RTSP_HDR_SESSION, NULL, 0) != GST_RTSP_OK
      : !strcmp (uri, "*");
  if (all)
    {
      if (gst_rtsp_message_get_header (message, GST_RTSP_HDR_SESSION, NULL, 0) == GST_RTSP_OK)
        return;
      g_hash_table_remove_all (client->sessions);
      client->live_tracks = 0;
      client->termination = g_strdup ("*");
    }
  else
    {
      gchar *id = session_header (client->version, message, TRUE, NULL, NULL);
      RuntimeSession *session = lookup (client, id);
      if (!session || (!redirect && !gst_rtsp_runtime_same_control (uri, session->aggregate)))
        {
          g_free (id);
          return;
        }
      client->live_tracks -= g_hash_table_size (session->tracks);
      g_hash_table_remove (client->sessions, id);
      client->termination = id;
    }
  if (client->pending && (all || !g_strcmp0 (client->session, client->termination)))
    {
      client->terminated_cseq = client->cseq;
      pending_clear (client);
    }
}

gboolean
gst_rtsp_runtime_client_has_sessions (GstRTSPRuntimeClient *client)
{
  return g_hash_table_size (client->sessions) != 0;
}

const gchar *
gst_rtsp_runtime_client_termination (GstRTSPRuntimeClient *client, guint32 *sequence, gboolean *unsupported)
{
  *unsupported = client->unsupported;
  *sequence = client->terminated_cseq;
  return client->termination;
}

static GstRTSPResult
receive_result (GstRTSPRuntimeClient *client, GstRTSPMessage *message, GstRTSPResult result)
{
  if (result != GST_RTSP_OK)
    return unknown (client, result);
  if (message->type == GST_RTSP_MESSAGE_DATA)
    return GST_RTSP_OK;
  if (message->type == GST_RTSP_MESSAGE_REQUEST)
    {
      if (message->type_data.request.version != client->version)
        return unknown (client, GST_RTSP_EPARSE);
      g_clear_pointer (&client->termination, g_free);
      client->terminated_cseq = 0;
      /* The private client implements no optional feature tags. RFC 7826
       * section 11 precludes applying a request we must refuse. */
      client->unsupported = gst_rtsp_message_get_header (message,
          GST_RTSP_HDR_REQUIRE, NULL, 0) == GST_RTSP_OK;
      if (client->unsupported)
        return GST_RTSP_OK;
      if (client->version == GST_RTSP_VERSION_2_0
          && (message->type_data.request.method == GST_RTSP_TEARDOWN
              || message->type_data.request.method == GST_RTSP_REDIRECT))
        terminate (client, message);
      return GST_RTSP_OK;
    }
  if (message->type != GST_RTSP_MESSAGE_RESPONSE || !client->pending || client->held
      || client->dispatch == GST_RTSP_RUNTIME_NOT_SENT
      || message->type_data.response.version != client->version)
    return unknown (client, GST_RTSP_EPARSE);
  gchar *sequence = NULL;
  if (gst_rtsp_message_get_header (message, GST_RTSP_HDR_CSEQ, &sequence, 0) != GST_RTSP_OK
      || g_ascii_strtoull (sequence, NULL, 10) != client->cseq)
    return unknown (client, GST_RTSP_EPARSE);
  if (message->type_data.response.code < 200)
    return GST_RTSP_OK;
  if (client->hold)
    {
      client->held = TRUE;
      return GST_RTSP_OK;
    }
  return take_final (client, message);
}
GstRTSPResult
gst_rtsp_runtime_client_hold_response (GstRTSPRuntimeClient *client)
{
  g_return_val_if_fail (client, GST_RTSP_EINVAL);
  if (!client->pending || client->unknown || client->held)
    return GST_RTSP_EINVAL;
  client->hold = TRUE;
  return GST_RTSP_OK;
}
GstRTSPResult
gst_rtsp_runtime_client_take_response (GstRTSPRuntimeClient *client, GstRTSPMessage *message)
{
  g_return_val_if_fail (client && message, GST_RTSP_EINVAL);
  if (!client->held || client->unknown)
    return GST_RTSP_EINVAL;
  client->hold = FALSE;
  client->held = FALSE;
  return take_final (client, message);
}
/* A final response to the request in flight: what it confirms of the
 * sessions and their tracks. */
static GstRTSPResult
take_final (GstRTSPRuntimeClient *client, GstRTSPMessage *message)
{
  guint code = message->type_data.response.code;
  RuntimeSession *session = lookup (client, client->session);
  if (code >= 200 && code < 300)
    {
      guint64 timeout_seconds;
      gboolean timeout_explicit;
      gchar *id = session_header (client->version, message, FALSE, &timeout_seconds, &timeout_explicit);
      gboolean v2 = client->version == GST_RTSP_VERSION_2_0;
      if ((client->method == GST_RTSP_SETUP && !id)
          || (v2 && client->session && !id && client->method != GST_RTSP_TEARDOWN)
          || (v2 && client->method == GST_RTSP_SETUP && !client->session && lookup (client, id))
          || (!id
              && gst_rtsp_message_get_header (message, GST_RTSP_HDR_SESSION, NULL, 0)
                     == GST_RTSP_OK)
          || (id && client->session && strcmp (id, client->session)))
        {
          g_free (id);
          return unknown (client, GST_RTSP_EPARSE);
        }
      if (client->method == GST_RTSP_SETUP)
        {
          gchar *transport_value = NULL;
          GstRTSPTransport *transport = NULL;
          gst_rtsp_transport_new (&transport);
          gboolean valid
              = gst_rtsp_message_get_header (message, GST_RTSP_HDR_TRANSPORT, &transport_value, 0)
                    == GST_RTSP_OK
                && gst_rtsp_message_get_header (message, GST_RTSP_HDR_TRANSPORT, NULL, 1)
                       != GST_RTSP_OK
                && gst_rtsp_transport_parse_version (transport_value, client->version, transport)
                       == GST_RTSP_OK;
          if (!valid || !offered (client->offers, transport)
              || !assign_channels (client, id, &transport->interleaved))
            {
              gst_rtsp_transport_free (transport);
              g_free (id);
              return unknown (client, GST_RTSP_EPARSE);
            }
          session = lookup (client, id);
          GstRTSPResult capacity = setup_capacity (client, session, client->uri);
          if (capacity != GST_RTSP_OK || client->track_generation == G_MAXUINT64)
            {
              gst_rtsp_transport_free (transport);
              g_free (id);
              client->dispatch = GST_RTSP_RUNTIME_RESPONSE_RECEIVED;
              pending_clear (client);
              return unknown (client, capacity != GST_RTSP_OK ? capacity : GST_RTSP_EPARSE);
            }
          if (!session)
            {
              session = g_new0 (RuntimeSession, 1);
              session->aggregate = g_strdup (client->root);
              session->generation = g_uuid_string_random ();
              session->tracks = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, track_free);
              g_hash_table_insert (client->sessions, g_strdup (id), session);
            }
          session->timeout_seconds = timeout_seconds;
          session->timeout_explicit = timeout_explicit;
          RuntimeTrack *track = g_hash_table_lookup (session->tracks, client->uri);
          if (!track)
            {
              track = g_new0 (RuntimeTrack, 1);
              track->state = GST_RTSP_RUNTIME_READY;
              g_hash_table_insert (session->tracks, g_strdup (client->uri), track);
              client->live_tracks++;
            }
          else
            gst_rtsp_transport_free (track->transport);
          track->transport = transport;
          track->generation = ++client->track_generation;
        }
      else if (client->method == GST_RTSP_PLAY)
        transition (client, session, GST_RTSP_RUNTIME_PLAYING);
      else if (client->method == GST_RTSP_RECORD)
        transition (client, session, GST_RTSP_RUNTIME_RECORDING);
      else if (client->method == GST_RTSP_PAUSE)
        transition (client, session, GST_RTSP_RUNTIME_READY);
      else if (client->method == GST_RTSP_TEARDOWN)
        session = retire (client, session, v2 && !id);
      if (session)
        {
          if (timeout_explicit)
            {
              session->timeout_seconds = timeout_seconds;
              session->timeout_explicit = TRUE;
            }
          session->last_control_response = g_get_monotonic_time ();
        }
      g_free (id);
    }
  else if (code == 454)
    retire (client, session, TRUE);
  client->dispatch = GST_RTSP_RUNTIME_RESPONSE_RECEIVED;
  pending_clear (client);
  return GST_RTSP_OK;
}
GstRTSPResult
gst_rtsp_runtime_client_receive (GstRTSPRuntimeClient *client, GstRTSPMessage *message,
                                 gint64 timeout)
{
  g_return_val_if_fail (client && message && !client->unknown, GST_RTSP_EINVAL);
  return receive_result (client, message,
                         gst_rtsp_connection_receive_usec (client->connection, message, timeout));
}
int
gst_rtsp_runtime_client_receive_step (GstRTSPRuntimeClient *client, GstRTSPMessage *message)
{
  g_return_val_if_fail (client && message && !client->unknown, GST_RTSP_EINVAL);
  int result = gst_rtsp_connection_receive_step (client->connection, message);
  return result == 1 ? 1 : receive_result (client, message, result);
}
GstRTSPResult
gst_rtsp_runtime_client_respond (GstRTSPRuntimeClient *client, GstRTSPMessage *response,
                                 gint64 timeout)
{
  g_return_val_if_fail (client && response, GST_RTSP_EINVAL);
  if (client->unknown || response->type != GST_RTSP_MESSAGE_RESPONSE
      || response->type_data.response.version != client->version)
    return GST_RTSP_EINVAL;
  return gst_rtsp_connection_send_usec (client->connection, response, timeout);
}
GBytes *
gst_rtsp_runtime_client_received_bytes (GstRTSPRuntimeClient *client, gsize *head_length)
{
  return gst_rtsp_connection_received_bytes (client->connection, head_length);
}
gboolean
gst_rtsp_runtime_client_discard_retry (GstRTSPRuntimeClient *client)
{
  if (client->pending || !client->writing_request || !client->terminated_cseq
      || !gst_rtsp_connection_discard_request (client->connection))
    return FALSE;
  client->writing_request = FALSE;
  return TRUE;
}

guint64
gst_rtsp_runtime_client_write_boundary (const GstRTSPRuntimeClient *client)
{
  return gst_rtsp_connection_write_boundary (client->connection);
}
gsize
gst_rtsp_runtime_client_written_bytes (GstRTSPRuntimeClient *client)
{
  return gst_rtsp_connection_written_bytes (client->connection);
}
GstRTSPRuntimeDispatch
gst_rtsp_runtime_client_dispatch (GstRTSPRuntimeClient *client)
{
  return client->dispatch;
}
gboolean
gst_rtsp_runtime_client_session_info (GstRTSPRuntimeClient *client, const gchar *id,
                                      guint64 *seconds, gboolean *explicit_timeout,
                                      guint64 *control_response_age_us)
{
  RuntimeSession *session = lookup (client, id);
  if (!session)
    return FALSE;
  *seconds = session->timeout_seconds;
  *explicit_timeout = session->timeout_explicit;
  *control_response_age_us = MAX (g_get_monotonic_time () - session->last_control_response, 0);
  return TRUE;
}
gboolean
gst_rtsp_runtime_client_track_state (GstRTSPRuntimeClient *client, const gchar *id,
                                     const gchar *uri, GstRTSPRuntimeState *state)
{
  RuntimeSession *session = lookup (client, id);
  gpointer value = session ? g_hash_table_lookup (session->tracks, uri) : NULL;
  if (!value)
    return FALSE;
  *state = ((RuntimeTrack *)value)->state;
  return TRUE;
}
const GstRTSPTransport *
gst_rtsp_runtime_client_track_transport (GstRTSPRuntimeClient *client, const gchar *id,
                                         const gchar *uri)
{
  RuntimeSession *session = lookup (client, id);
  RuntimeTrack *track = session ? g_hash_table_lookup (session->tracks, uri) : NULL;
  return track ? track->transport : NULL;
}
guint64
gst_rtsp_runtime_client_track_generation (GstRTSPRuntimeClient *client, const gchar *id,
                                          const gchar *uri)
{
  RuntimeSession *session = lookup (client, id);
  RuntimeTrack *track = session ? g_hash_table_lookup (session->tracks, uri) : NULL;
  return track ? track->generation : 0;
}
void
gst_rtsp_runtime_client_cancel (GstRTSPRuntimeClient *client)
{
  gst_rtsp_connection_flush (client->connection, TRUE);
}
void
gst_rtsp_runtime_client_free (GstRTSPRuntimeClient *client)
{
  if (!client)
    return;
  gst_rtsp_runtime_client_cancel (client);
  gst_rtsp_connection_free (client->connection);
  g_hash_table_unref (client->sessions);
  pending_clear (client);
  g_free (client->termination);
  g_free (client->root);
  g_free (client);
}

GstRTSPResult
gst_rtsp_runtime_client_wait (GstRTSPRuntimeClient *client, gint64 timeout)
{
  GstRTSPEvent events;
  GstRTSPEvent requested = GST_RTSP_EV_READ;
  if (gst_rtsp_connection_write_pending (client->connection))
    requested |= GST_RTSP_EV_WRITE;
  return gst_rtsp_connection_poll_usec (client->connection, requested, &events, timeout);
}
guint32
gst_rtsp_runtime_client_cseq (GstRTSPRuntimeClient *client)
{
  return client->cseq;
}

void
gst_rtsp_runtime_client_invalidate (GstRTSPRuntimeClient *client)
{
  if (!client)
    return;
  client->unknown = TRUE;
  gst_rtsp_connection_flush (client->connection, TRUE);
}

gboolean
gst_rtsp_runtime_client_request_ready (GstRTSPRuntimeClient *client)
{
  return client && !client->unknown && !client->pending
         && !gst_rtsp_connection_write_pending (client->connection);
}
gboolean
gst_rtsp_runtime_client_session_active (GstRTSPRuntimeClient *client, const gchar *id)
{
  RuntimeSession *session = client && !client->unknown ? lookup (client, id) : NULL;
  return session != NULL;
}

gboolean
gst_rtsp_runtime_client_session_binding (GstRTSPRuntimeClient *client, const gchar *id,
                                         const gchar **aggregate, const gchar **generation)
{
  RuntimeSession *session = lookup (client, id);
  if (!session)
    return FALSE;
  *aggregate = session->aggregate;
  *generation = session->generation;
  return TRUE;
}
GstRTSPResult
gst_rtsp_runtime_client_bind_aggregate (GstRTSPRuntimeClient *client, const gchar *id,
                                       const gchar *uri, const gchar *generation)
{
  RuntimeSession *session = lookup (client, id);
  if (client->unknown || client->pending || !session
      || !valid_uri (uri) || !generation || strcmp (generation, session->generation))
    return GST_RTSP_EINVAL;
  g_free (session->aggregate);
  session->bound = TRUE;
  session->aggregate = g_strdup (uri);
  return GST_RTSP_OK;
}
