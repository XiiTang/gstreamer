#include "test_notify.h"
#include "test_sink.h"
#include "test_pressure.h"
/* Exercise native loss detection, NACK/RTX repair and explicit PLI/FIR. */
#include "gstruntimertpsession.h"
#include "../../subprojects/gst-plugins-good/gst/rtpmanager/gstrtprtxreceive.h"
#include <gst/rtp/gstrtcpbuffer.h>
#include <gst/rtp/gstrtpbuffer.h>
#include <string.h>

/* Whole functional phase: the 60 s hang budget lies inside the unexercised
 * 900 s playout window. A notification retains progress even before waiting. */
#define STALL_US (60 * G_USEC_PER_SEC)
#define TEST_STALL_MS (900 * 1000)
typedef struct { GMutex lock; GCond changed; gboolean ready; } Progress;
static void
progress_notify (gpointer data)
{
  Progress *p = data;
  g_mutex_lock (&p->lock);
  p->ready = TRUE;
  g_cond_signal (&p->changed);
  g_mutex_unlock (&p->lock);
}
static void
progress_wait (Progress *p, gint64 deadline)
{
  g_mutex_lock (&p->lock);
  while (!p->ready)
    g_assert_true (g_cond_wait_until (&p->changed, &p->lock, deadline));
  p->ready = FALSE;
  g_mutex_unlock (&p->lock);
}
static guint
rtcp_kinds (const guint8 *bytes, gsize length)
{
  GstBuffer *buffer = gst_buffer_new_memdup (bytes, length);
  GstRTCPBuffer rtcp = GST_RTCP_BUFFER_INIT;
  GstRTCPPacket packet;
  guint kinds = 0;
  g_assert_true (gst_rtcp_buffer_map (buffer, GST_MAP_READ, &rtcp));
  if (gst_rtcp_buffer_get_first_packet (&rtcp, &packet))
    do
      {
        GstRTCPType type = gst_rtcp_packet_get_type (&packet);
        if (type == GST_RTCP_TYPE_RTPFB
            && gst_rtcp_packet_fb_get_type (&packet) == GST_RTCP_RTPFB_TYPE_NACK)
          kinds |= 1;
        if (type == GST_RTCP_TYPE_PSFB
            && gst_rtcp_packet_fb_get_type (&packet) == GST_RTCP_PSFB_TYPE_PLI)
          kinds |= 2;
        if (type == GST_RTCP_TYPE_PSFB
            && gst_rtcp_packet_fb_get_type (&packet) == GST_RTCP_PSFB_TYPE_FIR)
          kinds |= 4;
      }
    while (gst_rtcp_packet_move_to_next (&packet));
  gst_rtcp_buffer_unmap (&rtcp);
  gst_buffer_unref (buffer);
  return kinds;
}
/* The RTX sender's count of repair packets, a session-level field. */
static int
rtx_sent_statistic (const GstRuntimeStatistic *statistic, gpointer data)
{
  if (statistic->kind == GST_RUNTIME_STATISTIC_UINT && !g_strcmp0 (statistic->name, "rtx-sent"))
    *(guint64 *)data = statistic->unsigned_integer;
  return 0;
}
/* Inspect the inverse property maps before a packet can teach the receiver
 * an association by sequence number. Zero is a valid stored value. */
static void
check_inverse_maps (void)
{
  GstElement *element = gst_element_factory_make ("rtprtxreceive", NULL);
  g_assert_nonnull (element);
  GstRtpRtxReceive *receiver = GST_RTP_RTX_RECEIVE_CAST (element);
  GstStructure *sources = gst_structure_new ("application/x-rtp-ssrc-map",
      "0", G_TYPE_UINT, 70u, "2147483647", G_TYPE_UINT, 71u,
      "2147483648", G_TYPE_UINT, 72u, "2147483649", G_TYPE_UINT, 73u,
      "4294967296", G_TYPE_UINT, 80u, "8x", G_TYPE_UINT, 81u,
      "-1", G_TYPE_UINT, 82u, "4294967295", G_TYPE_UINT, 74u, NULL);
  GstStructure *types = gst_structure_new ("application/x-rtp-pt-map",
      "96", G_TYPE_UINT, 97u, NULL);
  g_object_set (element, "ssrc-map", sources, "payload-type-map", types, NULL);
  const guint expected[] = { 0, G_MAXINT32, 0x80000000u, 0x80000001u, G_MAXUINT32 };
  g_assert_cmpuint (g_hash_table_size (receiver->ssrc2_ssrc1_map), ==, G_N_ELEMENTS (expected));
  for (guint i = 0; i < G_N_ELEMENTS (expected); i++)
    {
      gpointer primary;
      g_assert_true (g_hash_table_lookup_extended (receiver->ssrc2_ssrc1_map,
                                                    GUINT_TO_POINTER (70 + i), NULL, &primary));
      g_assert_cmpuint (GPOINTER_TO_UINT (primary), ==, expected[i]);
    }
  g_assert_cmpuint (GPOINTER_TO_UINT (g_hash_table_lookup (receiver->rtx_pt_map,
                                                           GUINT_TO_POINTER (97))), ==, 96);
  gst_structure_free (types);
  gst_structure_free (sources);
  gst_object_unref (element);
}

int
main (int argc, char **argv)
{
  extern void gst_runtime_initialize (void);
  gst_runtime_initialize ();
  check_inverse_maps ();
  GstRuntimeRtxSettings at = { 97, 70, 8, 80, 32, 1000 }, bt = { 97, 80, 7, 70, 32, 1000 };
  GstRuntimeRtpSettings ac = { .ssrc = 7,
                               .payload_type = 96,
                               .clock_rate = 90000,
                               .probation = 0,
                               .rtcp_min_interval = 10 * GST_MSECOND,
                               .reports = TRUE,
                               .avpf = TRUE, .feedback = 7,
                               .rtx = &at,
                               .reorder = TRUE,
                               .latency_ms = TEST_STALL_MS,
                               .bandwidth_bps = 128000 };
  GstRuntimeRtpSettings bc = ac;
  bc.ssrc = 8;
  bc.rtx = &bt;
  TestSink as = {0}, bs = {0};
  GstRuntimeDiagnosticSink a_sink = test_sink (&as), b_sink = test_sink (&bs);
  Progress progress = {0};
  GstRuntimeRtpSession *a = gst_runtime_rtp_session_new_with_test_faststart (
      &ac, &a_sink, (GstRuntimeNotify) { progress_notify, &progress, NULL }),
                       *b = gst_runtime_rtp_session_new_with_test_faststart (
      &bc, &b_sink, (GstRuntimeNotify) { progress_notify, &progress, NULL });
  g_assert_nonnull (a);
  g_assert_nonnull (b);
  for (guint seq = 1; seq <= 2; seq++)
    {
      guint8 packet[]
          = { 128, 96, 0, seq, 0, 0, (seq * 3000) >> 8, (seq * 3000) & 255, 0, 0, 0, 7, seq };
      g_assert_cmpint (gst_runtime_rtp_session_write (a, 0, packet, sizeof (packet)), ==, 0);
    }
  guint original = 0, repaired = 0, delivered = 0, feedback = 0;
  gboolean pli = FALSE, fir = FALSE;
  gint64 deadline = g_get_monotonic_time () + STALL_US;
  while (g_get_monotonic_time () < deadline && !(delivered == 3 && feedback == 7))
    {
      guint8 bytes[65536];
      gsize n = 0;
      while (gst_runtime_rtp_session_read (a, 0, bytes, sizeof (bytes), &n, 0) == 0)
        {
          GstBuffer *buffer = gst_buffer_new_memdup (bytes, n);
          GstRTPBuffer packet = GST_RTP_BUFFER_INIT;
          g_assert_true (gst_rtp_buffer_map (buffer, GST_MAP_READ, &packet));
          guint pt = gst_rtp_buffer_get_payload_type (&packet),
                seq = gst_rtp_buffer_get_seq (&packet);
          gboolean drop = pt == 96 && seq == 2;
          if (pt == 96)
            original++;
          else
            {
              g_assert_cmpuint (pt, ==, 97);
              g_assert_cmpuint (gst_rtp_buffer_get_ssrc (&packet), ==, 70);
              guint8 *payload = gst_rtp_buffer_get_payload (&packet);
              g_assert_cmpuint (gst_rtp_buffer_get_payload_len (&packet), ==, 3);
              g_assert_cmpuint (payload[0] * 256 + payload[1], ==, 2);
              g_assert_cmpuint (payload[2], ==, 2);
              repaired++;
            }
          gst_rtp_buffer_unmap (&packet);
          gst_buffer_unref (buffer);
          if (!drop)
            g_assert_cmpint (gst_runtime_rtp_session_write (b, 1, bytes, n), ==, 0);
        }
      while (gst_runtime_rtp_session_read (b, 2, bytes, sizeof (bytes), &n, 0) == 0)
        {
          feedback |= rtcp_kinds (bytes, n);
          g_assert_cmpint (gst_runtime_rtp_session_write (a, 2, bytes, n), ==, 0);
        }
      while (gst_runtime_rtp_session_read (a, 2, bytes, sizeof (bytes), &n, 0) == 0)
        g_assert_cmpint (gst_runtime_rtp_session_write (b, 2, bytes, n), ==, 0);
      while (gst_runtime_rtp_session_read (b, 1, bytes, sizeof (bytes), &n, 0) == 0)
        {
          delivered++;
          g_assert_cmpuint (delivered, <=, 3);
          g_assert_cmpuint (n, ==, 13);
          g_assert_cmpuint (bytes[3], ==, delivered);
          g_assert_cmpuint (bytes[11], ==, 7);
          g_assert_cmpuint (bytes[12], ==, delivered);
          if (delivered == 1)
            {
              /* A reached the consumer before C opens the missing-B gap. */
              const guint8 third[] = { 128, 96, 0, 3, 0, 0, 35, 40, 0, 0, 0, 7, 3 };
              g_assert_cmpint (gst_runtime_rtp_session_write (a, 0, third, sizeof (third)), ==, 0);
            }
        }
      if (!pli && repaired)
        {
          g_assert_cmpint (gst_runtime_rtp_session_feedback (b, 2, 7, 0, 0), ==, 1);
          pli = TRUE;
        }
      if (!fir && (feedback & 2))
        {
          g_assert_cmpint (gst_runtime_rtp_session_feedback (b, 4, 7, 0, 0), ==, 1);
          fir = TRUE;
        }
      if (!(delivered == 3 && feedback == 7))
        progress_wait (&progress, deadline);
    }
  g_assert_cmpuint (original, ==, 3);
  g_assert_cmpuint (repaired, >=, 1);
  g_assert_cmpuint (delivered, ==, 3);
  g_assert_cmpuint (feedback, ==, 7);
  guint64 rtx_sent = 0;
  g_assert_cmpint (gst_runtime_rtp_session_statistics (a, rtx_sent_statistic, &rtx_sent), ==, 0);
  g_assert_cmpuint (rtx_sent, >=, repaired);
  const guint8 nack[]
      = { 128, 201, 0, 1, 0, 0, 0, 8, 129, 205, 0, 3, 0, 0, 0, 8, 0, 0, 0, 7, 0, 2, 0, 0 };
  stop_under_pressure (a, 2, nack, sizeof (nack));
  gst_runtime_rtp_session_free (a);
  test_sink_assert_none (&as);
  gst_runtime_rtp_session_free (b);
  test_sink_assert_none (&bs);
  g_cond_clear (&progress.changed);
  g_mutex_clear (&progress.lock);
  ac.rtx = NULL;
  ac.feedback = 0;
  a = gst_runtime_rtp_session_new (&ac, &a_sink, test_notify ());
  g_assert_nonnull (a);
  for (guint kind = 1; kind <= 4; kind <<= 1)
    g_assert_cmpint (gst_runtime_rtp_session_feedback (a, kind, 7, 0, 0), <, 0);
  gst_runtime_rtp_session_free (a);
  test_sink_assert_none (&as);
  ac.rtx = &at;
  g_assert_null (gst_runtime_rtp_session_new (&ac, &a_sink, test_notify ()));
  test_sink_assert_none (&as);
  g_print ("PASS declared native NACK/RTX loss repair, exact RTX mapping and payload, ordered "
           "recovery, explicit PLI/FIR and undeclared rejection\n");
}
