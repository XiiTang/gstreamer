#include "test_notify.h"
#include "test_sink.h"
#include "gstruntimertpsession.h"
#include <gst/rtp/gstrtcpbuffer.h>
#include <gst/rtp/gstrtpdefs.h>
#include <string.h>
static const guint8 rtp[]
    = { 0xb2, 0xe0, 0xff, 0xfe, 0, 0, 0,    1,    0, 0, 0, 7, 0, 0, 0, 10, 0, 0,
        0,    11,   0xbe, 0xde, 0, 1, 0x10, 0x77, 0, 0, 1, 2, 3, 4, 0, 0,  0, 4 };
/* What the typed statistics walk delivered for one session. */
typedef struct
{
  int depth, events, stop_after;
  guint kinds;
  gboolean session;
  guint64 ssrc, received_from_7, packets_received_kind;
  gboolean sender_7;
} Statistics;
static int
check_statistic (const GstRuntimeStatistic *statistic, gpointer data)
{
  Statistics *c = data;
  if (++c->events == c->stop_after)
    return 7;
  g_assert_cmpuint (statistic->kind, <=, GST_RUNTIME_STATISTIC_END);
  c->kinds |= 1u << statistic->kind;
  switch (statistic->kind)
    {
    case GST_RUNTIME_STATISTIC_STRUCTURE:
      if (c->depth == 0)
        c->session = statistic->name == NULL
                     && !g_strcmp0 (statistic->text, "application/x-rtp-session-stats");
      else
        g_assert_null (statistic->name); /* only in a list here */
      c->depth++;
      break;
    case GST_RUNTIME_STATISTIC_LIST:
      g_assert_true (!g_strcmp0 (statistic->name, "source-stats")
                     || !g_strcmp0 (statistic->name, "received-rr"));
      c->depth++;
      break;
    case GST_RUNTIME_STATISTIC_END:
      c->depth--;
      break;
    case GST_RUNTIME_STATISTIC_UINT:
      if (!g_strcmp0 (statistic->name, "ssrc"))
        c->ssrc = statistic->unsigned_integer;
      break;
    case GST_RUNTIME_STATISTIC_UINT64:
      if (!g_strcmp0 (statistic->name, "packets-received") && c->ssrc == 7)
        {
          c->received_from_7 = statistic->unsigned_integer;
          c->packets_received_kind = statistic->kind;
        }
      break;
    case GST_RUNTIME_STATISTIC_BOOLEAN:
      if (!g_strcmp0 (statistic->name, "is-sender") && c->ssrc == 7)
        c->sender_7 = statistic->boolean;
      break;
    default:
      break;
    }
  if (statistic->kind == GST_RUNTIME_STATISTIC_END)
    g_assert_null (statistic->name);
  else if (statistic->kind != GST_RUNTIME_STATISTIC_STRUCTURE)
    g_assert_nonnull (statistic->name);
  return 0;
}
static gpointer
blocked_writer (gpointer data)
{
  GstRuntimeRtpSession *s = data;
  for (int i = 0; i < 10000; i++)
    if (gst_runtime_rtp_session_write (s, 0, rtp, sizeof (rtp)) != 0)
      return NULL;
  g_assert_not_reached ();
}
/* Reporters whose RR the session's internal source holds. */
typedef struct
{
  GHashTable *senders;
} Reporters;
static int
collect_reporter (const GstRuntimeStatistic *statistic, gpointer data)
{
  Reporters *r = data;
  if (statistic->kind == GST_RUNTIME_STATISTIC_UINT
      && !g_strcmp0 (statistic->name, "rb-sender-ssrc"))
    g_hash_table_add (r->senders, GUINT_TO_POINTER (statistic->unsigned_integer));
  return 0;
}
static void
reporters (GstRuntimeRtpSession *s, Reporters *r)
{
  g_hash_table_remove_all (r->senders);
  g_assert_cmpint (gst_runtime_rtp_session_statistics (s, collect_reporter, r), ==, 0);
}
static void
send_rr (GstRuntimeRtpSession *s, guint32 reporter)
{
  GstBuffer *report = gst_rtcp_buffer_new (1500);
  GstRTCPBuffer mapped = GST_RTCP_BUFFER_INIT;
  GstRTCPPacket packet;
  g_assert_true (gst_rtcp_buffer_map (report, GST_MAP_READWRITE, &mapped));
  g_assert_true (gst_rtcp_buffer_add_packet (&mapped, GST_RTCP_TYPE_RR, &packet));
  gst_rtcp_packet_rr_set_ssrc (&packet, reporter);
  g_assert_true (gst_rtcp_packet_add_rb (&packet, 7, 0, 0, 1, 0, 0, 0));
  gst_rtcp_buffer_unmap (&mapped);
  GstMapInfo map;
  g_assert_true (gst_buffer_map (report, &map, GST_MAP_READ));
  g_assert_cmpint (gst_runtime_rtp_session_write (s, 2, map.data, map.size), ==, 0);
  gst_buffer_unmap (report, &map);
  gst_buffer_unref (report);
}
/* Waits until the internal source holds an RR from `reporter`. */
static void
await_reporter (GstRuntimeRtpSession *s, Reporters *r, guint32 reporter)
{
  gint64 deadline = g_get_monotonic_time () + 5000000;
  for (reporters (s, r); !g_hash_table_contains (r->senders, GUINT_TO_POINTER (reporter));
       reporters (s, r))
    {
      g_assert_cmpint (g_get_monotonic_time (), <, deadline);
      g_usleep (1000);
    }
}
int
main (int argc, char **argv)
{
  gst_init (NULL, NULL);
  /* A request to send RTCP never silently enables an unnegotiated profile. */
  GstElement *probe = gst_element_factory_make ("rtpsession", NULL);
  GObject *engine = NULL;
  g_object_get (probe, "internal-session", &engine, NULL);
  for (int profile = GST_RTP_PROFILE_AVP; profile <= GST_RTP_PROFILE_SAVPF; profile++)
    {
      g_object_set (engine, "rtp-profile", profile, NULL);
      gboolean scheduled = FALSE;
      g_signal_emit_by_name (engine, "send-rtcp-full", GST_SECOND, &scheduled);
      int actual = 0;
      g_object_get (engine, "rtp-profile", &actual, NULL);
      g_assert_cmpint (actual, ==, profile);
    }
  g_object_unref (engine);
  gst_object_unref (probe);
  GstRuntimeRtpSettings settings = { 7, 96, 90000, 0, 10 * GST_MSECOND, TRUE, TRUE, 1 };
  settings.bandwidth_bps = 128000;
  TestSink as = {0}, bs = {0};
  GstRuntimeDiagnosticSink a_sink = test_sink (&as), b_sink = test_sink (&bs);
  GstRuntimeRtpSession *a = gst_runtime_rtp_session_new (&settings, &a_sink, test_notify ());
  settings.ssrc = 8;
  GstRuntimeRtpSession *b = gst_runtime_rtp_session_new (&settings, &b_sink, test_notify ());
  g_assert_nonnull (a);
  g_assert_nonnull (b);
  guint8 original[sizeof (rtp)], buffer[65536];
  gsize length;
  for (int i = 0; i < 3; i++)
    {
      memcpy (original, rtp, sizeof (rtp));
      guint16 seq = 65534 + i;
      original[2] = seq >> 8;
      original[3] = seq;
      g_assert_cmpint (gst_runtime_rtp_session_write (a, 0, original, sizeof (original)), ==, 0);
      g_assert_cmpint (
          gst_runtime_rtp_session_read (a, 0, buffer, sizeof (buffer), &length, GST_SECOND), ==, 0);
      g_assert_cmpmem (buffer, length, original, sizeof (original));
      g_assert_cmpint (gst_runtime_rtp_session_write (b, 1, buffer, length), ==, 0);
      g_assert_cmpint (
          gst_runtime_rtp_session_read (b, 1, buffer, sizeof (buffer), &length, GST_SECOND), ==, 0);
      g_assert_cmpmem (buffer, length, original, sizeof (original));
    }
  /* Reports are native protocol output; the Runtime transports them explicitly. */
  guint blocks = 0;
  gint64 report_deadline = g_get_monotonic_time () + 3000000;
  while (blocks == 0)
    {
      g_assert_cmpint (g_get_monotonic_time (), <, report_deadline);
      /* Repeated early requests must not starve an already-due regular report.
       * The periodic variant also checks the native autonomous schedule. */
      if (argc == 1 || strcmp (argv[1], "periodic"))
        gst_runtime_rtp_session_report (b, GST_SECOND);
      int result = gst_runtime_rtp_session_read (b, 2, buffer, sizeof (buffer), &length,
                                                 100 * GST_MSECOND);
      if (result == 1)
        continue; /* Native randomized RTCP scheduling need not meet each poll. */
      g_assert_cmpint (result, ==, 0);
      GstBuffer *report = gst_buffer_new_allocate (NULL, length, NULL);
      gst_buffer_fill (report, 0, buffer, length);
      g_assert_true (gst_rtcp_buffer_validate (report));
      GstRTCPBuffer mapped = GST_RTCP_BUFFER_INIT;
      GstRTCPPacket packet;
      g_assert_true (gst_rtcp_buffer_map (report, GST_MAP_READ, &mapped));
      g_assert_true (gst_rtcp_buffer_get_first_packet (&mapped, &packet));
      g_assert_cmpint (gst_rtcp_packet_get_type (&packet), ==, GST_RTCP_TYPE_RR);
      g_assert_cmpuint (gst_rtcp_packet_rr_get_ssrc (&packet), ==, 8);
      blocks = gst_rtcp_packet_get_rb_count (&packet);
      gst_rtcp_buffer_unmap (&mapped);
      gst_buffer_unref (report);
    }
  g_assert_cmpuint (blocks, ==, 1);
  g_assert_cmpint (gst_runtime_rtp_session_write (a, 2, buffer, length), ==, 0);
  /* The receiver's statistics are typed fields: the three packets from SSRC 7
   * are a 64-bit count in that source's structure inside the session's. */
  Statistics stats = { 0 };
  g_assert_cmpint (gst_runtime_rtp_session_statistics (b, check_statistic, &stats), ==, 0);
  g_assert_true (stats.session);
  g_assert_cmpint (stats.depth, ==, 0);
  g_assert_cmpuint (stats.received_from_7, ==, 3);
  g_assert_cmpuint (stats.packets_received_kind, ==, GST_RUNTIME_STATISTIC_UINT64);
  g_assert_true (stats.sender_7);
  /* Every kind this session holds; it has no 64-bit signed, double or string
   * field, as no packet arrived from a socket address. */
  guint held[] = { GST_RUNTIME_STATISTIC_INT,       GST_RUNTIME_STATISTIC_UINT,
                   GST_RUNTIME_STATISTIC_UINT64,    GST_RUNTIME_STATISTIC_BOOLEAN,
                   GST_RUNTIME_STATISTIC_STRUCTURE, GST_RUNTIME_STATISTIC_LIST,
                   GST_RUNTIME_STATISTIC_END };
  for (guint i = 0; i < G_N_ELEMENTS (held); i++)
    g_assert_true (stats.kinds & (1u << held[i]));
  /* A visitor stops the walk, and nothing follows. */
  Statistics stopped = { .stop_after = 3 };
  g_assert_cmpint (gst_runtime_rtp_session_statistics (b, check_statistic, &stopped), ==, 1);
  g_assert_cmpint (stopped.events, ==, 3);
  g_assert_cmpint (gst_runtime_rtp_session_statistics (b, NULL, NULL), <, 0);
  /* Invalid headers/PT/SSRC are rejected before asynchronous admission. */
  memcpy (original, rtp, sizeof (rtp));
  original[1] = 97;
  g_assert_cmpint (gst_runtime_rtp_session_write (a, 0, original, sizeof (original)), <, 0);
  memcpy (original, rtp, sizeof (rtp));
  original[11] = 9;
  g_assert_cmpint (gst_runtime_rtp_session_write (a, 0, original, sizeof (original)), <, 0);
  g_assert_cmpint (gst_runtime_rtp_session_write (a, 2, rtp, sizeof (rtp)), <, 0);
  gst_runtime_rtp_session_free (a);
  test_sink_assert_none (&as);
  gst_runtime_rtp_session_free (b);
  test_sink_assert_none (&bs);
  settings.ssrc = 7;
  settings.reports = FALSE;
  settings.feedback = 0;
  a = gst_runtime_rtp_session_new (&settings, &a_sink, test_notify ());
  g_assert_nonnull (a);
  g_assert_false (gst_runtime_rtp_session_report (a, GST_SECOND));
  GThread *thread = g_thread_new ("blocked-rtp-writer", blocked_writer, a);
  g_usleep (30000);
  gint64 start = g_get_monotonic_time ();
  gst_runtime_rtp_session_stop (a);
  g_thread_join (thread);
  gst_runtime_rtp_session_free (a);
  test_sink_assert_none (&as);
  g_assert_cmpint (g_get_monotonic_time () - start, <, 200000);
  /* Ending the inbound input drains what the session already accepted: the
   * jitterbuffer still holds the packets for its latency, they come out in
   * order, and only then does the output report its end. */
  GstRuntimeRtpSettings ordered = { 8, 96, 90000, 0, 10 * GST_MSECOND, FALSE, 0 };
  ordered.reorder = TRUE;
  ordered.latency_ms = 500;
  TestSink os = { 0 };
  GstRuntimeDiagnosticSink o_sink = test_sink (&os);
  GstRuntimeRtpSession *o = gst_runtime_rtp_session_new (&ordered, &o_sink, test_notify ());
  g_assert_nonnull (o);
  for (int i = 0; i < 3; i++)
    {
      memcpy (original, rtp, sizeof (rtp));
      original[2] = 0;
      original[3] = 10 + i;
      g_assert_cmpint (gst_runtime_rtp_session_write (o, 1, original, sizeof (original)), ==, 0);
    }
  g_assert_cmpint (
      gst_runtime_rtp_session_read (o, 1, buffer, sizeof (buffer), &length, 100 * GST_MSECOND), ==,
      1);
  g_assert_false (gst_runtime_rtp_session_output_ended (o, 1));
  g_assert_cmpint (gst_runtime_rtp_session_end_input (o, 1), ==, 0);
  for (int i = 0; i < 3; i++)
    {
      g_assert_cmpint (
          gst_runtime_rtp_session_read (o, 1, buffer, sizeof (buffer), &length, 5 * GST_SECOND), ==,
          0);
      g_assert_cmpuint (buffer[3], ==, 10 + i);
    }
  gint64 drained = g_get_monotonic_time ();
  while (!gst_runtime_rtp_session_output_ended (o, 1))
    {
      g_assert_cmpint (g_get_monotonic_time () - drained, <, 5000000);
      g_assert_cmpint (
          gst_runtime_rtp_session_read (o, 1, buffer, sizeof (buffer), &length, 10 * GST_MSECOND),
          ==, 1);
    }
  gst_runtime_rtp_session_free (o);
  test_sink_assert_none (&os);
  /* A reporter the LRU trims takes its RR off the surviving internal source:
   * the session keeps no entry, nor its memory, for a departed reporter. */
  GstRuntimeRtpSettings churn = { 7, 96, 90000, 0, 10 * GST_MSECOND, TRUE, TRUE, 1 };
  churn.bandwidth_bps = 128000;
  TestSink cs = { 0 };
  GstRuntimeDiagnosticSink c_sink = test_sink (&cs);
  GstRuntimeRtpSession *c = gst_runtime_rtp_session_new (&churn, &c_sink, test_notify ());
  g_assert_nonnull (c);
  /* Sending makes the internal source active, so it takes report blocks. */
  g_assert_cmpint (gst_runtime_rtp_session_write (c, 0, rtp, sizeof (rtp)), ==, 0);
  g_assert_cmpint (gst_runtime_rtp_session_read (c, 0, buffer, sizeof (buffer), &length, GST_SECOND),
                   ==, 0);
  Reporters held_rr = { g_hash_table_new (g_direct_hash, g_direct_equal) };
  send_rr (c, 1000);
  await_reporter (c, &held_rr, 1000);
  /* The session's default limit is 150 remote sources; the 151st reporter
   * trims the oldest, 1000, before 1000 reports again. */
  for (guint32 reporter = 1001; reporter <= 1150; reporter++)
    send_rr (c, reporter);
  await_reporter (c, &held_rr, 1150);
  g_assert_false (g_hash_table_contains (held_rr.senders, GUINT_TO_POINTER (1000)));
  for (guint32 reporter = 1001; reporter <= 1150; reporter++)
    g_assert_true (g_hash_table_contains (held_rr.senders, GUINT_TO_POINTER (reporter)));
  g_assert_cmpuint (g_hash_table_size (held_rr.senders), ==, 150);
  g_hash_table_unref (held_rr.senders);
  gst_runtime_rtp_session_free (c);
  test_sink_assert_none (&cs);
  g_print ("RTP session: raw fields/rollover, native RR/stats, declared reports, full queue stop, "
           "end of input drains, trimmed reporter RR retired "
           "passed\n");
  return 0;
}
