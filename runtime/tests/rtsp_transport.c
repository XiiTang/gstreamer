/* Controlled RTSP transport: no DNS, TLS, retry, downgrade or implicit requests.
 * The socket pair stands in for the Runtime's already protected byte stream. */
#include "gstrtspconnection.h"
#include "gstrtspruntimeclient.h"
#include <errno.h>
#include <fcntl.h>
#include <gst/gst.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

typedef struct
{
  GstRTSPConnection *connection;
  GstRTSPResult result;
} Read;
static gpointer
read_message (gpointer value)
{
  Read *read = value;
  GstRTSPMessage message = { 0 };
  read->result = gst_rtsp_connection_receive_usec (read->connection, &message, 0);
  gst_rtsp_message_unset (&message);
  return NULL;
}
static GstRTSPConnection *
connection (int *peer, guint limit)
{
  int pair[2];
  g_assert_cmpint (socketpair (AF_UNIX, SOCK_STREAM, 0, pair), ==, 0);
  GError *error = NULL;
  GSocket *socket = g_socket_new_from_fd (pair[0], &error);
  g_assert_no_error (error);
  GstRTSPUrl *url = NULL;
  g_assert_cmpint (gst_rtsp_url_parse ("rtsps://never-resolve.invalid:443/live", &url), ==,
                   GST_RTSP_OK);
  GstRTSPConnection *conn = NULL;
  g_assert_cmpint (gst_rtsp_connection_create_runtime_client (url, socket, limit, 1, &conn), ==,
                   GST_RTSP_OK);
  g_object_unref (socket);
  gst_rtsp_url_free (url);
  *peer = pair[1];
  return conn;
}
static void
raw_equals (GstRTSPConnection *conn, const guint8 *raw, gsize length, gsize head)
{
  gsize captured;
  GBytes *bytes = gst_rtsp_connection_received_bytes (conn, &captured);
  g_assert_cmpuint (captured, ==, head);
  gsize got_length;
  const guint8 *got = g_bytes_get_data (bytes, &got_length);
  g_assert_cmpmem (raw, length, got, got_length);
  g_bytes_unref (bytes);
}
static void
roundtrip (GstRTSPVersion version, const char *text)
{
  int peer;
  GstRTSPConnection *conn = connection (&peer, 1024);
  GstRTSPMessage request = { 0 }, response = { 0 };
  g_assert_cmpint (gst_rtsp_connection_connect_usec (conn, 1), ==, GST_RTSP_EINVAL);
  g_assert_cmpuint (gst_rtsp_connection_next_cseq (conn, GST_RTSP_VERSION_1_0), ==, 1);
  gst_rtsp_message_init_request (&request, GST_RTSP_OPTIONS,
                                 "rtsps://never-resolve.invalid:443/live");
  gst_rtsp_message_add_header_by_name (&request, "X-Test", "x\r\nInjected: value");
  g_assert_cmpint (gst_rtsp_connection_send_usec (conn, &request, 1000000), ==, GST_RTSP_EINVAL);
  g_assert_cmpuint (gst_rtsp_connection_written_bytes (conn), ==, 0);
  g_assert_cmpuint (gst_rtsp_connection_next_cseq (conn, GST_RTSP_VERSION_1_0), ==, 1);
  gst_rtsp_message_remove_header_by_name (&request, "X-Test", -1);
  request.type_data.request.version = version;
  g_assert_cmpint (gst_rtsp_connection_send_usec (conn, &request, 1000000), ==, GST_RTSP_OK);
  gchar wire[4096];
  ssize_t count = read (peer, wire, sizeof (wire) - 1);
  g_assert_cmpint (count, >, 0);
  wire[count] = 0;
  g_assert_cmpuint (gst_rtsp_connection_written_bytes (conn), ==, count);
  gchar *expected = g_strdup_printf (
      "OPTIONS rtsps://never-resolve.invalid:443/live RTSP/%s\r\nCSeq: 1\r\n", text);
  g_assert_true (g_str_has_prefix (wire, expected));
  g_free (expected);
  gchar *negative = g_strdup_printf ("RTSP/%s 461 Unsupported Transport\r\nCSeq: 1\r\nX-Original:  "
                                     "a  b\r\nContent-Length: 4\r\n\r\n",
                                     text);
  GByteArray *frame = g_byte_array_new ();
  g_byte_array_append (frame, (guint8 *)negative, strlen (negative));
  const guint8 body[4] = { 0, 0xff, '$', 0 };
  g_byte_array_append (frame, body, 4);
  const guint8 data[] = { '$', 7, 0, 4, 0, 0xff, '$', 0 };
  g_assert_cmpint (write (peer, frame->data, frame->len), ==, frame->len);
  g_assert_cmpint (write (peer, data, sizeof (data)), ==, sizeof (data));
  g_assert_cmpint (gst_rtsp_connection_receive_usec (conn, &response, 1000000), ==, GST_RTSP_OK);
  g_assert_cmpint (response.type_data.response.code, ==, 461);
  g_assert_cmpint (response.type_data.response.version, ==, version);
  raw_equals (conn, frame->data, frame->len, strlen (negative));
  gst_rtsp_message_unset (&response);
  g_assert_cmpint (gst_rtsp_connection_receive_usec (conn, &response, 1000000), ==, GST_RTSP_OK);
  g_assert_cmpint (response.type, ==, GST_RTSP_MESSAGE_DATA);
  raw_equals (conn, data, sizeof (data), 4);
  gst_rtsp_message_unset (&response);
  gst_rtsp_message_unset (&request);
  gst_rtsp_connection_free (conn);
  /* Closing native ownership sends no TEARDOWN or HTTP tunnel response. */
  g_assert_cmpint (read (peer, wire, sizeof (wire)), ==, 0);
  close (peer);
  g_free (negative);
  g_byte_array_unref (frame);
}
static void
truncated_cancel (void)
{
  for (guint run = 0; run < 8; run++)
    {
      int peer;
      GstRTSPConnection *conn = connection (&peer, 1024);
      const char partial[] = "RTSP/2.0 200 OK\r\nCSeq: 0\r\nContent-Length: 8\r\n\r\nx";
      write (peer, partial, sizeof (partial) - 1);
      Read read = { conn, GST_RTSP_OK };
      GThread *thread = g_thread_new ("rtsp-read", read_message, &read);
      /* The native reader must remain cancellable after it entered a body. */
      g_usleep (10000);
      gint64 before = g_get_monotonic_time ();
      gst_rtsp_connection_flush (conn, TRUE);
      g_thread_join (thread);
      g_assert_cmpint (read.result, ==, GST_RTSP_EINTR);
      g_assert_cmpint (g_get_monotonic_time () - before, <, 100000);
      gst_rtsp_connection_free (conn);
      close (peer);
    }
}
static void
malformed (void)
{
  const char *cases[]
      = { "RTSP/1.0 200 OK\r\nCSeq: 0junk\r\n\r\n", "RTSP/1.0 200 OK\r\nCSeq: 0\r\nCSeq: 0\r\n\r\n",
          "RTSP/1.0 200 OK\r\nCSeq: 0\r\nContent-Length: 1junk\r\n\r\nx",
          "RTSP/1.0 200 OK\r\nCSeq: 0\r\nContent-Length: 1\r\nContent-Length: 1\r\n\r\nx",
          "RTSP/1.0 200 OK\r\nCSeq: 0\r\nContent-Length: 1048576\r\n\r\n" };
  for (guint i = 0; i < G_N_ELEMENTS (cases); i++)
    {
      int peer;
      GstRTSPConnection *conn = connection (&peer, 1024);
      GstRTSPMessage message = { 0 };
      write (peer, cases[i], strlen (cases[i]));
      GstRTSPResult result = gst_rtsp_connection_receive_usec (conn, &message, 1000000);
      g_assert_true (result == GST_RTSP_EPARSE || result == GST_RTSP_ENOMEM);
      gst_rtsp_message_unset (&message);
      gst_rtsp_connection_free (conn);
      close (peer);
    }
}
static gpointer
no_memory (gsize size)
{
  return NULL;
}
static void
limits_and_memory (void)
{
  /* A body past the limit and one the host cannot allocate are told apart. */
  const char past[] = "RTSP/1.0 200 OK\r\nCSeq: 0\r\nContent-Length: 1025\r\n\r\n";
  const char within[] = "RTSP/1.0 200 OK\r\nCSeq: 0\r\nContent-Length: 8\r\n\r\n";
  for (guint allocation = 0; allocation < 2; allocation++)
    {
      int peer;
      GstRTSPConnection *conn = connection (&peer, 1024);
      GstRTSPMessage message = { 0 };
      if (allocation)
        gst_rtsp_connection_set_runtime_body_allocator (conn, no_memory);
      const char *reply = allocation ? within : past;
      write (peer, reply, strlen (reply));
      g_assert_cmpint (gst_rtsp_connection_receive_usec (conn, &message, 1000000), ==,
                       allocation ? GST_RTSP_RUNTIME_HOST_MEMORY : GST_RTSP_ENOMEM);
      gst_rtsp_message_unset (&message);
      gst_rtsp_connection_free (conn);
      close (peer);
    }
}
static void
write_boundary_includes_data (void)
{
  int peer;
  GstRTSPConnection *conn = connection (&peer, 4);
  GstRTSPMessage message = { 0 };
  const guint8 data[] = { 1, 2, 3, 4 };
  gst_rtsp_message_init_data (&message, 2);
  gst_rtsp_message_set_body (&message, data, sizeof (data));
  g_assert_cmpint (gst_rtsp_connection_write_begin (conn, &message), ==, GST_RTSP_OK);
  guint64 first = gst_rtsp_connection_write_boundary (conn);
  g_assert_cmpuint (first, ==, 4 + sizeof (data));
  g_assert_cmpint (gst_rtsp_connection_write_step (conn), ==, GST_RTSP_OK);
  gst_rtsp_message_unset (&message);

  guint8 wire[4096];
  g_assert_cmpint (read (peer, wire, sizeof (wire)), ==, first);
  gst_rtsp_message_init_response (&message, GST_RTSP_STS_OK, NULL, NULL);
  message.type_data.response.version = GST_RTSP_VERSION_1_0;
  gst_rtsp_message_add_header (&message, GST_RTSP_HDR_CSEQ, "1");
  g_assert_cmpint (gst_rtsp_connection_write_begin (conn, &message), ==, GST_RTSP_OK);
  guint64 second = gst_rtsp_connection_write_boundary (conn);
  g_assert_cmpuint (second, >, first);
  g_assert_cmpint (gst_rtsp_connection_write_step (conn), ==, GST_RTSP_OK);
  g_assert_cmpint (read (peer, wire, sizeof (wire)), ==, second - first);
  gst_rtsp_message_unset (&message);
  gst_rtsp_connection_free (conn);
  close (peer);
}

/* A Request the aggregate limit refuses writes nothing and keeps its CSeq for
 * the next Request. */
static void
refused_request_keeps_cseq (void)
{
  int peer;
  GstRTSPConnection *conn = connection (&peer, 4);
  GstRTSPMessage request = { 0 };
  gst_rtsp_message_init_request (&request, GST_RTSP_OPTIONS,
                                 "rtsps://never-resolve.invalid:443/live");
  request.type_data.request.version = GST_RTSP_VERSION_2_0;
  gchar *pad = g_strnfill (65540, 'p');
  gst_rtsp_message_add_header_by_name (&request, "X-Pad", pad);
  g_free (pad);
  g_assert_cmpuint (gst_rtsp_connection_next_cseq (conn, GST_RTSP_VERSION_1_0), ==, 1);
  g_assert_cmpint (gst_rtsp_connection_write_begin (conn, &request), ==, GST_RTSP_ENOMEM);
  g_assert_false (gst_rtsp_connection_write_pending (conn));
  g_assert_cmpuint (gst_rtsp_connection_written_bytes (conn), ==, 0);
  g_assert_cmpuint (gst_rtsp_connection_next_cseq (conn, GST_RTSP_VERSION_1_0), ==, 1);
  gst_rtsp_message_remove_header_by_name (&request, "X-Pad", -1);
  for (guint sequence = 1; sequence <= 2; sequence++)
    {
      g_assert_cmpint (gst_rtsp_connection_write_begin (conn, &request), ==, GST_RTSP_OK);
      g_assert_cmpint (gst_rtsp_connection_write_step (conn), ==, GST_RTSP_OK);
      gchar wire[4096];
      ssize_t count = read (peer, wire, sizeof (wire) - 1);
      g_assert_cmpint (count, >, 0);
      wire[count] = 0;
      gchar *expected = g_strdup_printf ("\r\nCSeq: %u\r\n", sequence);
      g_assert_nonnull (strstr (wire, expected));
      g_free (expected);
    }
  gst_rtsp_message_unset (&request);
  gst_rtsp_connection_free (conn);
  close (peer);
  g_print ("PASS refused incremental RTSP Request keeps its CSeq\n");
}

static void
interleaved_capture_after_prefix (void)
{
  enum { body = G_MAXUINT16, framing = 4, prefix = 65540 };
  int peer;
  GstRTSPConnection *conn = connection (&peer, 4);
  GstRTSPMessage message = { 0 };
  guint8 skipped[256];
  memset (skipped, '\r', sizeof (skipped));
  for (guint cursor = 0; cursor < prefix;) {
    guint n = MIN (sizeof (skipped), prefix - cursor);
    g_assert_cmpint (write (peer, skipped, n), ==, n);
    g_assert_cmpint (gst_rtsp_connection_receive_step (conn, &message), ==, 1);
    cursor += n;
  }
  guint8 *data = g_malloc0 (body + framing);
  data[0] = '$';
  data[1] = 2;
  data[2] = data[3] = 0xff;
  g_assert_cmpint (write (peer, data, 1), ==, 1);
  g_assert_cmpint (gst_rtsp_connection_receive_step (conn, &message), ==, 1);
  for (guint cursor = 1; cursor < body + framing;) {
    guint n = MIN (sizeof (skipped), body + framing - cursor);
    g_assert_cmpint (write (peer, data + cursor, n), ==, n);
    cursor += n;
    g_assert_cmpint (gst_rtsp_connection_receive_step (conn, &message), ==,
        cursor == body + framing ? GST_RTSP_OK : 1);
  }
  GBytes *raw = gst_rtsp_connection_received_bytes (conn, NULL);
  gsize length;
  const guint8 *received = g_bytes_get_data (raw, &length);
  g_assert_cmpmem (received, length, data, body + framing);
  g_bytes_unref (raw);
  g_free (data);
  const char reply[] = "RTSP/1.0 200 OK\r\nCSeq: 0\r\n\r\n";
  g_assert_cmpint (write (peer, reply, sizeof (reply) - 1), ==, sizeof (reply) - 1);
  g_assert_cmpint (gst_rtsp_connection_receive_step (conn, &message), ==, GST_RTSP_OK);
  raw = gst_rtsp_connection_received_bytes (conn, NULL);
  received = g_bytes_get_data (raw, &length);
  g_assert_cmpmem (received, length, reply, sizeof (reply) - 1);
  g_bytes_unref (raw);
  gst_rtsp_message_unset (&message);
  gst_rtsp_connection_free (conn);
  close (peer);
}

static void
aggregate_capture_limit (void)
{
  const struct {
    guint body_limit;
    guint total;
    int result;
  } cases[] = {
    { 1024 * 1024, 80000, GST_RTSP_OK },
    { 4, 65540, GST_RTSP_OK },
    { 4, 65541, GST_RTSP_RUNTIME_CAPTURE_LIMIT },
  };
  const char *tail = "Content-Length: 4\r\n\r\nbody";
  const char *field = "X-Pad: ";
  enum { fields = 20 };
  for (guint test = 0; test < G_N_ELEMENTS (cases); test++)
    {
      int peer;
      GstRTSPConnection *conn = connection (&peer, cases[test].body_limit);
      GstRTSPMessage message = { 0 };
      GString *response = g_string_new ("RTSP/1.0 200 OK\r\nCSeq: 0\r\n");
      guint padding = cases[test].total - response->len - strlen (tail)
          - fields * (strlen (field) + 2);
      for (guint i = 0; i < fields; i++) {
        guint length = padding / fields + (i < padding % fields);
        gchar *line = g_strnfill (length, 'p');
        g_string_append_printf (response, "%s%s\r\n", field, line);
        g_free (line);
      }
      g_string_append (response, tail);
      g_assert_cmpuint (response->len, ==, cases[test].total);
      /* A platform's socketpair send buffer can be smaller than the head.
       * Feed the incremental reader while the peer supplies it. */
      int result = 1;
      for (gsize cursor = 0; result == 1 && cursor < response->len;) {
        gsize count = MIN ((gsize)1024, response->len - cursor);
        g_assert_cmpint (write (peer, response->str + cursor, count), ==, count);
        cursor += count;
        result = gst_rtsp_connection_receive_step (conn, &message);
      }
      g_assert_cmpint (result, ==, cases[test].result);
      GBytes *raw = gst_rtsp_connection_received_bytes (conn, NULL);
      if (result == GST_RTSP_OK) {
        g_assert_cmpuint (g_bytes_get_size (raw), ==, response->len);
        /* The native parser owns a trailing NUL beyond Content-Length. */
        g_assert_cmpmem (message.body, message.body_size, "body", sizeof ("body"));
      } else {
        g_assert_cmpuint (g_bytes_get_size (raw), <=, 65540);
      }
      g_bytes_unref (raw);
      raw = gst_rtsp_connection_received_bytes (conn, NULL);
      g_assert_cmpuint (g_bytes_get_size (raw), ==, 0);
      g_bytes_unref (raw);
      gst_rtsp_message_unset (&message);
      gst_rtsp_connection_free (conn);
      close (peer);
      g_string_free (response, TRUE);
    }
  g_print ("PASS incremental RTSP headers above 64 KiB and exact aggregate boundary\n");
}

static void
operation (GstRTSPRuntimeClient *client, int peer, GstRTSPVersion version, GstRTSPMethod method,
           const char *uri, const char *session, guint sequence, guint code, const char *headers)
{
  GstRTSPMessage request = { 0 }, response = { 0 };
  gst_rtsp_message_init_request (&request, method, uri);
  request.type_data.request.version = version;
  if (session)
    gst_rtsp_message_add_header (&request, GST_RTSP_HDR_SESSION, session);
  if (method == GST_RTSP_SETUP && version == GST_RTSP_VERSION_2_0)
    gst_rtsp_message_add_header (&request, GST_RTSP_HDR_ACCEPT_RANGES, "npt");
  if (method == GST_RTSP_SETUP)
    gst_rtsp_message_add_header (&request, GST_RTSP_HDR_TRANSPORT,
                                 "RTP/AVP/TCP;unicast;interleaved=0-1");
  g_assert_cmpint (gst_rtsp_runtime_client_request (client, &request, 1000000), ==, GST_RTSP_OK);
  g_assert_cmpint (gst_rtsp_runtime_client_dispatch (client), ==, GST_RTSP_RUNTIME_MAYBE_SENT);
  gchar wire[8192];
  ssize_t length = read (peer, wire, sizeof (wire) - 1);
  g_assert_cmpint (length, >, 0);
  wire[length] = 0;
  gchar *cseq = g_strdup_printf ("CSeq: %u\r\n", sequence);
  g_assert_nonnull (strstr (wire, cseq));
  g_free (cseq);
  gchar *reply = g_strdup_printf ("RTSP/%s %u Response\r\nCSeq: %u\r\n%s\r\n",
                                  version == GST_RTSP_VERSION_2_0 ? "2.0" : "1.0", code, sequence,
                                  headers ? headers : "");
  g_assert_cmpint (write (peer, reply, strlen (reply)), ==, strlen (reply));
  g_assert_cmpint (gst_rtsp_runtime_client_receive (client, &response, 1000000), ==, GST_RTSP_OK);
  g_assert_cmpint (response.type_data.response.code, ==, code);
  g_assert_cmpint (gst_rtsp_runtime_client_dispatch (client), ==,
                   GST_RTSP_RUNTIME_RESPONSE_RECEIVED);
  GBytes *raw = gst_rtsp_runtime_client_received_bytes (client, NULL);
  gsize count;
  gconstpointer bytes = g_bytes_get_data (raw, &count);
  g_assert_cmpmem (reply, strlen (reply), bytes, count);
  g_bytes_unref (raw);
  g_free (reply);
  gst_rtsp_message_unset (&response);
  gst_rtsp_message_unset (&request);
}
static void
state_is (GstRTSPRuntimeClient *client, const char *track, GstRTSPRuntimeState expected)
{
  GstRTSPRuntimeState state;
  g_assert_true (gst_rtsp_runtime_client_track_state (client, "retained-session", track, &state));
  g_assert_cmpint (state, ==, expected);
}
static void
explicit_state (GstRTSPVersion version)
{
  int pair[2];
  g_assert_cmpint (socketpair (AF_UNIX, SOCK_STREAM, 0, pair), ==, 0);
  GSocket *socket = g_socket_new_from_fd (pair[0], NULL);
  GstRTSPUrl *url = NULL;
  gst_rtsp_url_parse ("rtsp://never-resolve.invalid/live", &url);
  GstRTSPRuntimeClient *client = NULL;
  g_assert_cmpint (gst_rtsp_runtime_client_new (url, socket, version, 1024, 1, &client), ==,
                   GST_RTSP_OK);
  g_object_unref (socket);
  gst_rtsp_url_free (url);
  const char *root = "rtsp://never-resolve.invalid/live",
             *one = "rtsp://never-resolve.invalid/live/one",
             *two = "rtsp://never-resolve.invalid/live/two";
  const char *
      session = "retained-session",
     *setup
     = "Session: retained-session;timeout=30\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1;;x-vendor=1;ssrc=    00000016;\r\n";
  guint seq = 1;
  operation (client, pair[1], version, GST_RTSP_OPTIONS, root, NULL, seq++, 200, NULL);
  operation (client, pair[1], version, GST_RTSP_DESCRIBE, root, NULL, seq++, 302,
             "Location: rtsp://must-not-connect.invalid/new\r\n");
  operation (client, pair[1], version, GST_RTSP_SETUP, one, NULL, seq++, 200, setup);
  operation (
      client, pair[1], version, GST_RTSP_SETUP, two, session, seq++, 200,
      "Session: retained-session;timeout=30\r\nTransport: RTP/AVP/TCP;unicast;interleaved=2-3\r\n");
  const GstRTSPTransport *negotiated
      = gst_rtsp_runtime_client_track_transport (client, session, one);
  g_assert_nonnull (negotiated);
  g_assert_cmpint (negotiated->interleaved.min, ==, 0);
  g_assert_cmpint (negotiated->interleaved.max, ==, 1);
  g_assert_nonnull (negotiated->ssrcs);
  g_assert_cmpuint (negotiated->ssrcs->len, ==, 1);
  g_assert_cmpuint (g_array_index (negotiated->ssrcs, guint32, 0), ==, 0x16);
  guint64 seconds, age;
  gboolean explicit_timeout;
  g_assert_true (
      gst_rtsp_runtime_client_session_info (client, session, &seconds, &explicit_timeout, &age));
  g_assert_cmpuint (seconds, ==, 30);
  g_assert_true (explicit_timeout);
  g_assert_false (
      gst_rtsp_runtime_client_session_info (client, "absent", &seconds, &explicit_timeout, &age));
  GstRTSPMessage invalid_request = { 0 };
  gst_rtsp_message_init_request (&invalid_request, GST_RTSP_GET_PARAMETER, root);
  invalid_request.type_data.request.version = version;
  gst_rtsp_message_add_header (&invalid_request, GST_RTSP_HDR_SESSION,
                               "retained-session;timeout=1");
  g_assert_cmpint (gst_rtsp_runtime_client_request (client, &invalid_request, 1000000), ==,
                   GST_RTSP_EINVAL);
  gst_rtsp_message_unset (&invalid_request);
  operation (client, pair[1], version, GST_RTSP_GET_PARAMETER, root, session, seq++, 200,
             "Session: retained-session;timeout=0\r\n");
  g_usleep (2000);
  g_assert_true (
      gst_rtsp_runtime_client_session_info (client, session, &seconds, &explicit_timeout, &age));
  g_assert_cmpuint (seconds, ==, 0);
  g_assert_cmpuint (age, >=, 1000);
  gchar no_implicit_request;
  g_assert_cmpint (recv (pair[1], &no_implicit_request, 1, MSG_DONTWAIT), ==, -1);
  g_assert_cmpint (errno, ==, EAGAIN);
  operation (client, pair[1], version, GST_RTSP_OPTIONS, root, session, seq++, 200,
             version == GST_RTSP_VERSION_2_0 ? "Session: retained-session; timeout = 9999999999999999999\r\n"
                                           : "Session: retained-session; timeout = 18446744073709551615\r\n");
  g_assert_true (
      gst_rtsp_runtime_client_session_info (client, session, &seconds, &explicit_timeout, &age));
  g_assert_cmpuint (seconds, ==, version == GST_RTSP_VERSION_2_0 ? G_GUINT64_CONSTANT (9999999999999999999) : G_MAXUINT64);
  operation (client, pair[1], version, GST_RTSP_SETUP, one, session, seq++, 200,
             "Session: retained-session\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n");
  g_assert_true (
      gst_rtsp_runtime_client_session_info (client, session, &seconds, &explicit_timeout, &age));
  g_assert_cmpuint (seconds, ==, 60);
  g_assert_false (explicit_timeout);
  state_is (client, one, GST_RTSP_RUNTIME_READY);
  state_is (client, two, GST_RTSP_RUNTIME_READY);
  const char *echo = "Session: retained-session\r\n";
  if (version == GST_RTSP_VERSION_1_0)
    {
      operation (client, pair[1], version, GST_RTSP_PLAY, one, session, seq++, 200, NULL);
      state_is (client, one, GST_RTSP_RUNTIME_PLAYING);
      state_is (client, two, GST_RTSP_RUNTIME_READY);
      operation (client, pair[1], version, GST_RTSP_PAUSE, root, session, seq++, 455, NULL);
      state_is (client, one, GST_RTSP_RUNTIME_PLAYING);
      state_is (client, two, GST_RTSP_RUNTIME_READY);
    }
  operation (client, pair[1], version, GST_RTSP_PLAY, root, session, seq++, 200, echo);
  state_is (client, one, GST_RTSP_RUNTIME_PLAYING);
  state_is (client, two, GST_RTSP_RUNTIME_PLAYING);
  if (version == GST_RTSP_VERSION_2_0)
    {
      operation (client, pair[1], version, GST_RTSP_PAUSE, root, session, seq++, 200, echo);
      state_is (client, one, GST_RTSP_RUNTIME_READY);
      state_is (client, two, GST_RTSP_RUNTIME_READY);
    }
  operation (client, pair[1], version, GST_RTSP_TEARDOWN, one, session, seq++, 200, echo);
  GstRTSPRuntimeState absent;
  g_assert_false (gst_rtsp_runtime_client_track_state (client, session, one, &absent));
  if (version == GST_RTSP_VERSION_2_0)
    {
      state_is (client, two, GST_RTSP_RUNTIME_READY);
      operation (client, pair[1], version, GST_RTSP_PLAY, root, session, seq++, 200, echo);
    }
  state_is (client, two, GST_RTSP_RUNTIME_PLAYING);
  GstRTSPMessage request = { 0 }, reply = { 0 };
  gst_rtsp_message_init_request (&request, GST_RTSP_PLAY, one);
  request.type_data.request.version = version;
  gst_rtsp_message_add_header (&request, GST_RTSP_HDR_SESSION, session);
  g_assert_cmpint (gst_rtsp_runtime_client_request (client, &request, 1000000), ==,
                   GST_RTSP_EINVAL);
  gst_rtsp_message_unset (&request);
  gst_rtsp_message_init_request (&request, GST_RTSP_PAUSE, two);
  request.type_data.request.version = version;
  gst_rtsp_message_add_header (&request, GST_RTSP_HDR_SESSION, session);
  g_assert_cmpint (gst_rtsp_runtime_client_request (client, &request, 1000000), ==, GST_RTSP_OK);
  gchar wire[4096];
  g_assert_cmpint (read (pair[1], wire, sizeof (wire)), >, 0);
  /* A response for a different request cannot establish a local state change. */
  gchar *wrong = g_strdup_printf ("RTSP/%s 200 OK\r\nCSeq: %u\r\n\r\n",
                                  version == GST_RTSP_VERSION_2_0 ? "2.0" : "1.0", seq - 1);
  write (pair[1], wrong, strlen (wrong));
  g_free (wrong);
  g_assert_cmpint (gst_rtsp_runtime_client_receive (client, &reply, 1000000), ==, GST_RTSP_EPARSE);
  gst_rtsp_runtime_client_invalidate (client);
  /* The PAUSE drew no response it could take: two stays as PLAY left it. */
  state_is (client, two, GST_RTSP_RUNTIME_PLAYING);
  g_assert_false (gst_rtsp_runtime_client_track_state (client, session, one, &absent));
  g_assert_false (gst_rtsp_runtime_client_session_active (client, session));
  const guint8 data[] = { 0 };
  g_assert_cmpint (gst_rtsp_runtime_client_send_data_begin (client, 2, data, sizeof (data)), ==,
                   GST_RTSP_EINVAL);
  g_assert_cmpint (gst_rtsp_runtime_client_request (client, &request, 1000000), ==,
                   GST_RTSP_EINVAL);
  gst_rtsp_message_unset (&reply);
  gst_rtsp_message_unset (&request);
  gst_rtsp_runtime_client_free (client);
  g_assert_cmpint (read (pair[1], wire, sizeof (wire)), ==, 0);
  close (pair[1]);
}

static void
versioned_transport (void)
{
  GstRTSPTransport *t = NULL, *copy = NULL;
  gst_rtsp_transport_new (&t);
  gst_rtsp_transport_new (&copy);
  const gchar *v2 = "RTP/AVP/UDP; unicast;dest_addr=\":8000\"/\"[2001:db8::1]:8001\";"
                    "src_addr=\"media.example:9000\"/\"media.example:9001\";ssrc=00000000/12345678";
  g_assert_cmpint (gst_rtsp_transport_parse_version (v2, GST_RTSP_VERSION_2_0, t), ==, GST_RTSP_OK);
  g_assert_cmpuint (t->dest_addr_count, ==, 2);
  g_assert_cmpstr (t->dest_addr[0].host, ==, "");
  g_assert_cmpuint (t->dest_addr[0].port, ==, 8000);
  g_assert_cmpstr (t->dest_addr[1].host, ==, "2001:db8::1");
  g_assert_cmpuint (t->src_addr_count, ==, 2);
  g_assert_cmpstr (t->src_addr[1].host, ==, "media.example");
  g_assert_cmpuint (t->ssrcs->len, ==, 2);
  g_assert_cmpuint (g_array_index (t->ssrcs, guint32, 0), ==, 0);
  gchar *encoded = gst_rtsp_transport_as_text (t);
  g_assert_nonnull (encoded);
  g_assert_cmpint (gst_rtsp_transport_parse_version (encoded, GST_RTSP_VERSION_2_0, copy), ==,
                   GST_RTSP_OK);
  g_assert_cmpstr (copy->dest_addr[1].host, ==, "2001:db8::1");
  g_assert_cmpuint (copy->ssrcs->len, ==, 2);
  g_free (encoded);
  g_assert_cmpint (gst_rtsp_transport_parse_version (v2, GST_RTSP_VERSION_1_0, t), <, 0);
  const gchar *padded = "RTP/AVP/TCP;unicast;interleaved=0-1;ssrc=    00000016";
  g_assert_cmpint (gst_rtsp_transport_parse_version (padded, GST_RTSP_VERSION_1_0, t), <, 0);
  const gchar *v1
      = "RTP/"
        "AVP;unicast;client_port=8000-8001;server_port=9000-9001;source=127.0.0.1;mode=\"RECORD\"";
  g_assert_cmpint (gst_rtsp_transport_parse_version (v1, GST_RTSP_VERSION_1_0, t), ==, GST_RTSP_OK);
  g_assert_cmpuint (t->server_port.max, ==, 9001);
  g_assert_cmpint (gst_rtsp_transport_parse_version (v1, GST_RTSP_VERSION_2_0, t), <, 0);
  const gchar *bad[] = {
    "RTP/AVP;unicast;dest_addr=\":65536\"",
    "RTP/AVP;unicast;dest_addr=\":8\"/",
    "RTP/AVP;unicast;dest_addr=\":8\"/\":9\"/\":10\"",
    "RTP/AVP;unicast;dest_addr=\"[invalid]:8\"",
    "RTP/AVP;unicast;dest_addr=\"host:8junk\"",
    "RTP/AVP;unicast;dest_addr=\"host/path:8\"",
    "RTP/AVP;unicast;dest_addr=\":8\";dest_addr=\":9\"",
    "RTP/AVP;unicast;x-required=unimplemented",
    "RTP/AVP/UDP/extra;unicast",
    "RTP/AVP;dest_addr=\":8\"",
    "RTP/AVP;unicast;ssrc=1",
    "RTP/AVP;unicast;ssrc=",
    "RTP/AVP/TCP;unicast;interleaved=0-1;src_addr=\":9\"",
    "RTP/AVP/TCP;unicast;interleaved=1-",
    "RTP/AVP/TCP;unicast;interleaved=2-1",
    "RTP/AVP/TCP;unicast;interleaved=0-1;mode=\"PLAYBACK\"",
    "RTP/AVP/TCP;unicast;interleaved=0-1;mode=\"PLAY,BOGUS\"",
  };
  for (guint i = 0; i < G_N_ELEMENTS (bad); i++)
    g_assert_cmpint (gst_rtsp_transport_parse_version (bad[i], GST_RTSP_VERSION_2_0, t), <, 0);
  g_assert_cmpint (
      gst_rtsp_transport_parse_version ("RTP/AVP;unicast;client_port=no", GST_RTSP_VERSION_1_0, t),
      <, 0);
  g_assert_cmpint (gst_rtsp_transport_parse_version ("RTP/AVP;unicast;client_port=5000-5001;ssrc=",
                                                     GST_RTSP_VERSION_1_0, t),
                   <, 0);
  /* Only a 1.0 reply takes an unreadable source as not given. See
   * unreadable_ssrc_reply. */
  const gchar *unreadable[] = { "", "0x6f7c", "1449463210", "xyz" };
  for (guint i = 0; i < G_N_ELEMENTS (unreadable); i++)
    {
      gchar *text = g_strconcat ("RTP/AVP/TCP;unicast;interleaved=0-1;ssrc=", unreadable[i], NULL);
      g_assert_cmpint (gst_rtsp_transport_parse (text, t), ==, GST_RTSP_EINVAL);
      g_assert_cmpint (gst_rtsp_transport_parse_version (text, GST_RTSP_VERSION_1_0, t), <, 0);
      g_free (text);
    }
  gst_rtsp_transport_free (t);
  gst_rtsp_transport_free (copy);
  g_print ("PASS version-specific native Transport tuples, IPv6, SSRC list and strict rejection\n");
}

static void
incremental_duplex_write (void)
{
  int peer;
  const guint size = 2 * 1024 * 1024;
  GstRTSPConnection *conn = connection (&peer, size);
  GstRTSPMessage request = { 0 }, response = { 0 };
  guint8 *payload = g_malloc (size);
  memset (payload, 0xab, size);
  gst_rtsp_message_init_request (&request, GST_RTSP_SET_PARAMETER,
                                 "rtsp://never-resolve.invalid/media");
  gst_rtsp_message_set_body (&request, payload, size);
  g_free (payload);
  g_assert_cmpint (gst_rtsp_connection_write_begin (conn, &request), ==, 0);
  g_assert_cmpint (gst_rtsp_connection_write_begin (conn, &request), ==, 1);
  gst_rtsp_message_unset (&request);
  gint64 start = g_get_monotonic_time ();
  g_assert_cmpint (gst_rtsp_connection_write_step (conn), ==, 1);
  g_assert_cmpint (g_get_monotonic_time () - start, <, 200000);
  g_assert_cmpuint (gst_rtsp_connection_written_bytes (conn), >, 0);
  const gchar *incoming = "RTSP/1.0 200 OK\r\nCSeq: 1\r\nContent-Length: 3\r\n\r\nabc";
  g_assert_cmpint (write (peer, incoming, strlen (incoming)), ==, strlen (incoming));
  g_assert_cmpint (gst_rtsp_connection_receive_step (conn, &response), ==, 0);
  g_assert_cmpint (response.type_data.response.code, ==, 200);
  gst_rtsp_message_unset (&response);
  g_assert_cmpint (fcntl (peer, F_SETFL, O_NONBLOCK), ==, 0);
  GByteArray *wire = g_byte_array_new ();
  gint64 deadline = g_get_monotonic_time () + 5 * G_USEC_PER_SEC;
  while (TRUE)
    {
      g_assert_cmpint (g_get_monotonic_time (), <, deadline);
      guint8 bytes[65536];
      ssize_t count = read (peer, bytes, sizeof (bytes));
      if (count > 0)
        g_byte_array_append (wire, bytes, count);
      else
        g_assert_true (count == -1 && (errno == EAGAIN || errno == EWOULDBLOCK));
      gboolean pending = gst_rtsp_connection_write_pending (conn);
      if (pending)
        g_assert_cmpint (gst_rtsp_connection_write_step (conn), >=, 0);
      if (!pending && count < 0)
        break;
    }
  const gchar *body = g_strstr_len ((gchar *)wire->data, wire->len, "\r\n\r\n");
  g_assert_nonnull (body);
  body += 4;
  g_assert_cmpuint (wire->len - (body - (gchar *)wire->data), ==, size);
  for (guint i = 0; i < size; i++)
    g_assert_cmpuint ((guint8)body[i], ==, 0xab);
  g_assert_cmpuint (gst_rtsp_connection_written_bytes (conn), ==, wire->len);
  g_byte_array_unref (wire);
  payload = g_malloc0 (size);
  gst_rtsp_message_init_request (&request, GST_RTSP_SET_PARAMETER,
                                 "rtsp://never-resolve.invalid/media");
  gst_rtsp_message_take_body (&request, payload, size);
  g_assert_cmpint (gst_rtsp_connection_write_begin (conn, &request), ==, 0);
  gst_rtsp_message_unset (&request);
  g_assert_cmpint (gst_rtsp_connection_write_step (conn), ==, 1);
  gst_rtsp_connection_flush (conn, TRUE);
  g_assert_cmpint (gst_rtsp_connection_write_step (conn), ==, GST_RTSP_EINTR);
  g_assert_false (gst_rtsp_connection_write_pending (conn));
  gst_rtsp_connection_free (conn);
  close (peer);
  g_print ("PASS native partial-write duplex progress, owned serialization, exact bytes and "
           "cancellation\n");
}

static void
invalid_setup_reply (GstRTSPVersion version, const gchar *value, const gchar *suffix)
{
  int pair[2];
  g_assert_cmpint (socketpair (AF_UNIX, SOCK_STREAM, 0, pair), ==, 0);
  GSocket *socket = g_socket_new_from_fd (pair[0], NULL);
  GstRTSPUrl *url = NULL;
  gst_rtsp_url_parse ("rtsp://never-resolve.invalid/live", &url);
  GstRTSPRuntimeClient *client = NULL;
  g_assert_cmpint (gst_rtsp_runtime_client_new (url, socket, version, 1024, 1, &client), ==,
                   GST_RTSP_OK);
  g_object_unref (socket);
  gst_rtsp_url_free (url);
  GstRTSPMessage request = { 0 }, response = { 0 };
  gst_rtsp_message_init_request (&request, GST_RTSP_SETUP, "rtsp://never-resolve.invalid/live/one");
  request.type_data.request.version = version;
  if (version == GST_RTSP_VERSION_2_0)
    gst_rtsp_message_add_header (&request, GST_RTSP_HDR_ACCEPT_RANGES, "npt");
  gst_rtsp_message_add_header (&request, GST_RTSP_HDR_TRANSPORT,
                               "RTP/AVP/TCP;unicast;interleaved=0-1");
  g_assert_cmpint (gst_rtsp_runtime_client_request (client, &request, 1000000), ==, GST_RTSP_OK);
  gchar wire[8192];
  g_assert_cmpint (read (pair[1], wire, sizeof (wire)), >, 0);
  gchar *reply
      = g_strdup_printf ("RTSP/%s 200 OK\r\nCSeq: 1\r\nSession: retained-session;%s\r\nTransport: "
                         "RTP/AVP/TCP;unicast;interleaved=0-1%s\r\n\r\n",
                         version == GST_RTSP_VERSION_2_0 ? "2.0" : "1.0", value, suffix);
  g_assert_cmpint (write (pair[1], reply, strlen (reply)), ==, strlen (reply));
  g_assert_cmpint (gst_rtsp_runtime_client_receive (client, &response, 1000000), ==,
                   GST_RTSP_EPARSE);
  guint64 seconds, age;
  gboolean explicit_timeout;
  g_assert_false (gst_rtsp_runtime_client_session_info (client, "retained-session", &seconds,
                                                        &explicit_timeout, &age));
  g_free (reply);
  gst_rtsp_message_unset (&request);
  gst_rtsp_message_unset (&response);
  gst_rtsp_runtime_client_free (client);
  close (pair[1]);
}

/* Cameras state a source in ways that are no SSRC. The reply still sets up
 * the track, and the connection carries the next SETUP. */
static void
unreadable_ssrc_reply (void)
{
  int pair[2];
  g_assert_cmpint (socketpair (AF_UNIX, SOCK_STREAM, 0, pair), ==, 0);
  GSocket *socket = g_socket_new_from_fd (pair[0], NULL);
  const char *uri = "rtsp://never-resolve.invalid/live";
  GstRTSPUrl *url = NULL;
  gst_rtsp_url_parse (uri, &url);
  GstRTSPRuntimeClient *client = NULL;
  g_assert_cmpint (gst_rtsp_runtime_client_new (url, socket, GST_RTSP_VERSION_1_0, 1024, 1,
                                                &client), ==, GST_RTSP_OK);
  g_object_unref (socket);
  gst_rtsp_url_free (url);
  const char *values[] = { "0x6f7c", "937239728", "1449463210", "", "  xyz", "  4 317f",
                           "    00000016" };
  for (guint i = 0; i < G_N_ELEMENTS (values); i++)
    {
      gchar *fields = g_strdup_printf ("Session: s\r\nTransport: RTP/AVP/TCP;unicast;ssrc=%s;"
                                       "interleaved=0-1\r\n", values[i]);
      operation (client, pair[1], GST_RTSP_VERSION_1_0, GST_RTSP_SETUP, uri, i ? "s" : NULL,
                 i + 1, 200, fields);
      g_free (fields);
      const GstRTSPTransport *t = gst_rtsp_runtime_client_track_transport (client, "s", uri);
      g_assert_nonnull (t);
      g_assert_cmpint (t->interleaved.max, ==, 1);
      if (i + 1 < G_N_ELEMENTS (values))
        {
          g_assert_null (t->ssrcs);
          g_assert_cmpuint (t->ssrc, ==, 0);
        }
      else
        {
          g_assert_cmpuint (t->ssrcs->len, ==, 1);
          g_assert_cmpuint (g_array_index (t->ssrcs, guint32, 0), ==, 0x16);
        }
    }
  gst_rtsp_runtime_client_free (client);
  close (pair[1]);
}

static void
empty_supported (void)
{
  const char *heads[] = { "OPTIONS * RTSP/2.0", "RTSP/2.0 200 OK" };
  for (guint i = 0; i < G_N_ELEMENTS (heads); i++)
    {
      int peer;
      GstRTSPConnection *conn = connection (&peer, 1024);
      gchar *wire = g_strdup_printf ("%s\r\nCSeq: 1\r\nSupported:\r\n\r\n", heads[i]);
      g_assert_cmpint (write (peer, wire, strlen (wire)), ==, strlen (wire));
      GstRTSPMessage message = { 0 };
      g_assert_cmpint (gst_rtsp_connection_receive_usec (conn, &message, 1000000), ==,
                       GST_RTSP_OK);
      gchar *value = NULL;
      g_assert_cmpint (gst_rtsp_message_get_header (&message, GST_RTSP_HDR_SUPPORTED,
                       &value, 0), ==, GST_RTSP_OK);
      g_assert_cmpstr (value, ==, "");
      gst_rtsp_message_unset (&message);
      gst_rtsp_connection_free (conn);
      close (peer);
      g_free (wire);
    }
}

static void
status_digits (void)
{
  const char *invalid[] = { "2O0", "20", "099", "+20", "2000" };
  for (guint i = 0; i < G_N_ELEMENTS (invalid); i++)
    {
      int peer;
      GstRTSPConnection *conn = connection (&peer, 1024);
      gchar *wire = g_strdup_printf ("RTSP/2.0 %s OK\r\nCSeq: 1\r\n\r\n"
                                     "RTSP/2.0 200 OK\r\nCSeq: 1\r\n\r\n", invalid[i]);
      g_assert_cmpint (write (peer, wire, strlen (wire)), ==, strlen (wire));
      GstRTSPMessage message = { 0 };
      g_assert_cmpint (gst_rtsp_connection_receive_usec (conn, &message, 1000000), ==,
                       GST_RTSP_EPARSE);
      gst_rtsp_message_unset (&message);
      gst_rtsp_connection_free (conn);
      close (peer);
      g_free (wire);
    }
}

int
main (int argc, char **argv)
{
  gst_init (&argc, &argv);
  status_digits ();
  empty_supported ();
  roundtrip (GST_RTSP_VERSION_1_0, "1.0");
  roundtrip (GST_RTSP_VERSION_2_0, "2.0");
  versioned_transport ();
  incremental_duplex_write ();
  truncated_cancel ();
  g_print ("PASS RTSP partial body cancellation\n");
  malformed ();
  limits_and_memory ();
  g_print ("PASS RTSP malformed headers, body size and allocator facts\n");
  aggregate_capture_limit ();
  refused_request_keeps_cseq ();
  interleaved_capture_after_prefix ();
  write_boundary_includes_data ();
  explicit_state (GST_RTSP_VERSION_1_0);
  explicit_state (GST_RTSP_VERSION_2_0);
  unreadable_ssrc_reply ();
  const gchar *invalid[] = {
    "timeout=-1", "timeout=18446744073709551616", "timeout=1;timeout=2", "timeout=1x", "other=x",
    "timeout="
  };
  for (guint i = 0; i < G_N_ELEMENTS (invalid); i++)
    {
      invalid_setup_reply (GST_RTSP_VERSION_1_0, invalid[i], "");
      invalid_setup_reply (GST_RTSP_VERSION_2_0, invalid[i], "");
    }
  invalid_setup_reply (GST_RTSP_VERSION_2_0, "timeout=60", ";ssrc=   4317f");
  invalid_setup_reply (GST_RTSP_VERSION_2_0, "timeout=60", ";ssrc=  4 317f");
  invalid_setup_reply (GST_RTSP_VERSION_2_0, "timeout=60", ";ssrc=  xyz");
  invalid_setup_reply (GST_RTSP_VERSION_2_0, "timeout=60", ";ssrc=0x6f7c");
  invalid_setup_reply (GST_RTSP_VERSION_2_0, "timeout=60", ";ssrc=");
  invalid_setup_reply (GST_RTSP_VERSION_1_0, "timeout=60", ";ssrc=00000016/00000017");
  const gchar *bad_transport[] = { ";ssrc", ";ssrc=00000016;SSRC", ";ssrc=xyz;ssrc=00000016",
                                   ";ssrc=00000016/xyz", ";ssrc=xyz/00000016", ";ssrc=\"1;x-vendor=2\"",
                                   ";x-vendor=1;mode",
                                   ";rtcp-mux=1", ";client_port", ";append=1", ";unicast=1" };
  for (guint i = 0; i < G_N_ELEMENTS (bad_transport); i++)
    {
      invalid_setup_reply (GST_RTSP_VERSION_1_0, "timeout=60", bad_transport[i]);
      invalid_setup_reply (GST_RTSP_VERSION_2_0, "timeout=60", bad_transport[i]);
    }
  g_print ("PASS RTSP 1.0/2.0: supplied protected stream, exact negative response and binary "
           "frame, partial-body cancel, strict lengths, no extra requests\n");
  return 0;
}
