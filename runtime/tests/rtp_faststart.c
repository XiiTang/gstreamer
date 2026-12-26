/* Real first-packet startup while serialized setup is still being delivered. */
#define GST_RUNTIME_RTP_TEST_HOOKS
/* Do not interpose the unused feedback wrapper on the installed artifact. Its
 * private RTPSession entry points are not exported; strip this unused copy. */
#define gst_runtime_rtp_session_feedback faststart_unused_feedback
#include "../gstruntimertpsession.c"
#include "test_sink.h"

#define STALL_US (60 * G_USEC_PER_SEC)
#define TEST_STALL_MS (900 * 1000)
typedef struct {
  GMutex lock;
  GCond changed;
  gboolean pressure, caps_entered, release, held_buffer, lost_event, discont;
  guint entered, completed;
  GstElement *jitter;
  guint generation;
  GstPadChainFunction chain;
  GstPadChainListFunction chain_list;
} Startup;
static Startup *startup;

static void
notify (gpointer data)
{
  Startup *s = data;
  g_mutex_lock (&s->lock);
  s->generation++;
  g_cond_broadcast (&s->changed);
  g_mutex_unlock (&s->lock);
}

static GstPadProbeReturn
hold_caps (GstPad *pad, GstPadProbeInfo *info, gpointer data)
{
  Startup *s = data;
  if (GST_EVENT_TYPE (GST_PAD_PROBE_INFO_EVENT (info)) != GST_EVENT_CAPS)
    return GST_PAD_PROBE_OK;
  g_mutex_lock (&s->lock);
  s->caps_entered = TRUE;
  g_cond_broadcast (&s->changed);
  while (!s->release)
    g_cond_wait (&s->changed, &s->lock);
  g_mutex_unlock (&s->lock);
  return GST_PAD_PROBE_REMOVE;
}

static void
chain_entered (Startup *s)
{
  g_mutex_lock (&s->lock);
  s->entered++;
  g_cond_broadcast (&s->changed);
  g_mutex_unlock (&s->lock);
}

static void
chain_completed (Startup *s, GstFlowReturn result)
{
  g_assert_cmpint (result, ==, GST_FLOW_OK);
  g_mutex_lock (&s->lock);
  s->completed++;
  g_cond_broadcast (&s->changed);
  g_mutex_unlock (&s->lock);
}

static GstFlowReturn
chain (GstPad *pad, GstObject *parent, GstBuffer *buffer)
{
  Startup *s = g_object_get_data (G_OBJECT (pad), "faststart-startup");
  chain_entered (s);
  GstFlowReturn result = s->chain (pad, parent, buffer);
  chain_completed (s, result);
  return result;
}

static GstFlowReturn
chain_list (GstPad *pad, GstObject *parent, GstBufferList *buffers)
{
  Startup *s = g_object_get_data (G_OBJECT (pad), "faststart-startup");
  chain_entered (s);
  GstFlowReturn result = s->chain_list (pad, parent, buffers);
  chain_completed (s, result);
  return result;
}

static GstPadProbeReturn
hold_first_rtp (GstPad *pad, GstPadProbeInfo *info, gpointer data)
{
  (void)pad;
  Startup *s = data;
  g_mutex_lock (&s->lock);
  if (GST_PAD_PROBE_INFO_TYPE (info) & GST_PAD_PROBE_TYPE_BUFFER) {
    GstBuffer *buffer = GST_PAD_PROBE_INFO_BUFFER (info);
    GstRTPBuffer rtp = GST_RTP_BUFFER_INIT;
    g_assert_true (gst_rtp_buffer_map (buffer, GST_MAP_READ, &rtp));
    guint16 sequence = gst_rtp_buffer_get_seq (&rtp);
    gst_rtp_buffer_unmap (&rtp);
    if (sequence == 1) {
      s->held_buffer = TRUE;
      g_cond_broadcast (&s->changed);
      while (!s->release)
        g_cond_wait (&s->changed, &s->lock);
    } else if (sequence == 3) {
      s->discont = GST_BUFFER_FLAG_IS_SET (buffer, GST_BUFFER_FLAG_DISCONT);
    }
  } else {
    GstEvent *event = GST_PAD_PROBE_INFO_EVENT (info);
    const GstStructure *lost = gst_event_get_structure (event);
    if (lost && gst_structure_has_name (lost, "GstRTPPacketLost")) {
      guint lost_sequence;
      g_assert_true (gst_structure_get_uint (lost, "seqnum", &lost_sequence));
      g_assert_cmpuint (lost_sequence, ==, 2);
      s->lost_event = TRUE;
    }
  }
  g_mutex_unlock (&s->lock);
  return GST_PAD_PROBE_OK;
}

static void
before_playing (GstElement *pipeline)
{
  GstIterator *it = gst_bin_iterate_elements (GST_BIN (pipeline));
  GValue value = G_VALUE_INIT;
  GstElement *jitter = NULL;
  while (gst_iterator_next (it, &value) == GST_ITERATOR_OK) {
    GstElement *element = g_value_get_object (&value);
    GstElementFactory *factory = gst_element_get_factory (element);
    if (factory && !g_strcmp0 (gst_plugin_feature_get_name (GST_PLUGIN_FEATURE (factory)),
                              "rtpjitterbuffer"))
      jitter = gst_object_ref (element);
    g_value_reset (&value);
  }
  g_value_unset (&value);
  gst_iterator_free (it);
  g_assert_nonnull (jitter);
  GstPad *src = gst_element_get_static_pad (jitter, "src");
  GstPad *sink = gst_element_get_static_pad (jitter, "sink");
  if (startup->pressure) {
    startup->jitter = gst_object_ref (jitter);
    gst_pad_add_probe (src, GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM,
        hold_first_rtp, startup, NULL);
  } else {
    gst_pad_add_probe (src, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, hold_caps, startup, NULL);
  }
  startup->chain = GST_PAD_CHAINFUNC (sink);
  startup->chain_list = GST_PAD_CHAINLISTFUNC (sink);
  g_object_set_data (G_OBJECT (sink), "faststart-startup", startup);
  gst_pad_set_chain_function (sink, chain);
  gst_pad_set_chain_list_function (sink, chain_list);
  gst_object_unref (src);
  gst_object_unref (sink);
  gst_object_unref (jitter);
}

static void
write_sequence (GstRuntimeRtpSession *session, guint16 sequence, guint8 source)
{
  guint32 timestamp = 90u * sequence;
  guint8 packet[] = { 128, 96, sequence >> 8, sequence,
    timestamp >> 24, timestamp >> 16, timestamp >> 8, timestamp, 0, 0, 0, source, 1 };
  g_assert_cmpint (gst_runtime_rtp_session_write (session, 1, packet, sizeof (packet)), ==, 0);
}

static gsize
read_packet (GstRuntimeRtpSession *session, Startup *state, gint64 deadline, guint8 *bytes,
    gsize capacity)
{
  gsize length = 0;
  for (;;) {
    g_mutex_lock (&state->lock);
    guint before = state->generation;
    g_mutex_unlock (&state->lock);
    int result = gst_runtime_rtp_session_read (session, 1, bytes, capacity, &length, 0);
    if (result == 0)
      return length;
    g_assert_cmpint (result, ==, 1);
    g_mutex_lock (&state->lock);
    while (state->generation == before)
      g_assert_true (g_cond_wait_until (&state->changed, &state->lock, deadline));
    g_mutex_unlock (&state->lock);
  }
}

static guint64
reported_loss (GstElement *jitter)
{
  GstStructure *stats = NULL;
  g_object_get (jitter, "stats", &stats, NULL);
  guint64 count;
  g_assert_true (gst_structure_get_uint64 (stats, "num-lost", &count));
  gst_structure_free (stats);
  return count;
}

/* One real gap was scheduled before the 4,096-item packet queue filled.
 * The attempted next packet can only make progress after downstream drains. */
static void
loss_while_full (const GstRuntimeRtpSettings *settings, guint8 after)
{
  Startup state = { .pressure = TRUE };
  startup = &state;
  TestSink facts = {0};
  GstRuntimeDiagnosticSink sink = test_sink (&facts);
  test_before_playing = before_playing;
  GstRuntimeRtpSession *session = gst_runtime_rtp_session_new_with_test_faststart (
      settings, &sink, (GstRuntimeNotify) { notify, &state, NULL });
  g_assert_nonnull (session);
  test_before_playing = NULL;
  gint64 deadline = g_get_monotonic_time () + STALL_US;

  write_sequence (session, 1, 8);
  g_mutex_lock (&state.lock);
  while (!state.held_buffer)
    g_assert_true (g_cond_wait_until (&state.changed, &state.lock, deadline));
  g_mutex_unlock (&state.lock);

  enum { queued = 4096, last = queued + 3 };
  for (guint seq = 3; seq < last; seq++)
    write_sequence (session, seq, after);
  g_mutex_lock (&state.lock);
  while (state.completed != queued + 1)
    g_assert_true (g_cond_wait_until (&state.changed, &state.lock, deadline));
  g_mutex_unlock (&state.lock);
  g_assert_cmpuint (reported_loss (state.jitter), ==, 0);

  /* The pressure-triggering arrival belongs to a different source. */
  guint8 trigger = settings->rtx ? 8 : 9;
  write_sequence (session, last, trigger);
  g_mutex_lock (&state.lock);
  while (state.entered != queued + 2)
    g_assert_true (g_cond_wait_until (&state.changed, &state.lock, deadline));
  g_assert_cmpuint (state.completed, ==, queued + 1);
  g_mutex_unlock (&state.lock);
  /* Poll the native timer's own published fact. Natural expiry is 900 s. */
  while (reported_loss (state.jitter) == 0) {
    g_assert_cmpint (g_get_monotonic_time (), <, deadline);
    g_usleep (1000);
  }
  g_assert_cmpuint (reported_loss (state.jitter), ==, 1);
  RtpPressure pressure;
  g_assert_true (gst_runtime_rtp_session_pressure (session, &pressure));
  g_assert_true (pressure.have_previous && pressure.have_next);
  g_assert_cmpuint (pressure.previous, ==, 8);
  g_assert_cmpuint (pressure.next, ==, after);
  g_assert_cmpuint (pressure.first, ==, 2);
  g_assert_cmpuint (pressure.missing, ==, 1);
  g_assert_cmpuint (pressure.queued, ==, queued);
  g_assert_cmpuint (pressure.bytes, ==, queued * 13);
  g_assert_false (gst_runtime_rtp_session_pressure (session, &pressure));
  g_mutex_lock (&state.lock);
  g_assert_cmpuint (state.completed, ==, queued + 1);
  g_assert_false (state.lost_event);
  state.release = TRUE;
  g_cond_broadcast (&state.changed);
  g_mutex_unlock (&state.lock);

  for (guint expected = 1; expected <= last; expected += expected == 1 ? 2 : 1) {
    guint8 bytes[64];
    gsize length = read_packet (session, &state, deadline, bytes, sizeof (bytes));
    g_assert_cmpuint (length, ==, 13);
    g_assert_cmpuint (bytes[11], ==, expected == 1 ? 8 : expected == last ? trigger : after);
    g_assert_cmpuint (((guint)bytes[2] << 8) | bytes[3], ==, expected);
  }
  /* Exercise the same enqueue and read operations with a stalled observer. */
  for (guint i = 0; i < 37; i++)
    rtp_pressure_push (&session->pressure, (RtpPressure) { .first = i });
  for (guint i = 5; i < 37; i++) {
    g_assert_true (gst_runtime_rtp_session_pressure (session, &pressure));
    g_assert_cmpuint (pressure.first, ==, i);
    g_assert_cmpuint (pressure.omitted, ==, i == 5 ? 5 : 0);
  }
  g_assert_false (gst_runtime_rtp_session_pressure (session, &pressure));
  gst_runtime_rtp_session_free (session);
  test_sink_assert_none (&facts);
  g_assert_true (state.lost_event);
  g_assert_true (state.discont);
  gst_object_unref (state.jitter);
  startup = NULL;
  g_cond_clear (&state.changed);
  g_mutex_clear (&state.lock);
  g_print ("PASS: scheduled loss while reorder queue is full, then discontinuity and joined Stop\n");
}

int
main (void)
{
  extern void gst_runtime_initialize (void);
  gst_runtime_initialize ();
  Startup state = {0};
  startup = &state;
  test_before_playing = before_playing;
  TestSink facts = {0};
  GstRuntimeDiagnosticSink sink = test_sink (&facts);
  GstRuntimeRtpSettings settings = { .ssrc = 7, .payload_type = 96, .clock_rate = 90000,
    .probation = 0, .reorder = TRUE, .latency_ms = TEST_STALL_MS };
  gint64 deadline = g_get_monotonic_time () + STALL_US;
  GstRuntimeRtpSession *session = gst_runtime_rtp_session_new_with_test_faststart (
      &settings, &sink, (GstRuntimeNotify) { notify, &state, NULL });
  g_assert_nonnull (session);
  test_before_playing = NULL;

  /* CAPS precedes the first input. Appsrc emits SEGMENT with A; holding CAPS
   * keeps that serialized event ahead of A during its original sink chain. */
  g_mutex_lock (&state.lock);
  while (!state.caps_entered)
    g_assert_true (g_cond_wait_until (&state.changed, &state.lock, deadline));
  g_mutex_unlock (&state.lock);
  const guint8 a[] = { 128, 96, 0, 1, 0, 0, 11, 184, 0, 0, 0, 8, 1 };
  g_assert_cmpint (gst_runtime_rtp_session_write (session, 1, a, sizeof (a)), ==, 0);
  g_mutex_lock (&state.lock);
  while (!state.completed)
    g_assert_true (g_cond_wait_until (&state.changed, &state.lock, deadline));
  g_print ("FORCED: CAPS held while A's original chain returned GST_FLOW_OK\n");
  state.release = TRUE;
  g_cond_broadcast (&state.changed);
  g_mutex_unlock (&state.lock);

  guint8 bytes[64];
  gsize length = read_packet (session, &state, deadline, bytes, sizeof (bytes));
  g_assert_cmpmem (bytes, length, a, sizeof (a));
  gst_runtime_rtp_session_free (session);
  test_sink_assert_none (&facts);
  startup = NULL;
  g_cond_clear (&state.changed);
  g_mutex_clear (&state.lock);
  g_print ("PASS: exact A before any C after forced serialized startup\n");
  loss_while_full (&settings, 8);
  loss_while_full (&settings, 9);
  GstRuntimeRtxSettings rtx = { .payload_type = 97, .ssrc = 70, .peer_ssrc = 8,
    .peer_rtx_ssrc = 80, .cache_packets = 32, .cache_time_ms = 1000 };
  settings.rtx = &rtx;
  settings.avpf = TRUE;
  settings.feedback = 1;
  settings.reports = TRUE;
  settings.rtcp_min_interval = 100 * GST_MSECOND;
  loss_while_full (&settings, 8);
  return 0;
}
