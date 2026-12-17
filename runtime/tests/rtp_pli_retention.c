/* Exercise feedback retention through the installed RTP session and RTCP output. */
#define gst_runtime_rtp_session_feedback unused_feedback
#include "../gstruntimertpsession.c"
#undef gst_runtime_rtp_session_feedback
#include "test_notify.h"
#include "test_sink.h"
#include <gst/rtp/gstrtcpbuffer.h>

extern int gst_runtime_rtp_session_feedback (GstRuntimeRtpSession *, guint32,
                                             guint32, guint16, guint64);
typedef struct
{
  GMutex mutex;
  GCond changed;
  guint count;
  GstPadChainFunction forward;
} Receipt;

static GstFlowReturn
received (GstPad *pad, GstObject *owner, GstBuffer *buffer)
{
  Receipt *receipt = g_object_get_data (G_OBJECT (pad), "feedback-receipt");
  GstFlowReturn result = receipt->forward (pad, owner, buffer);
  g_mutex_lock (&receipt->mutex);
  receipt->count++;
  g_cond_signal (&receipt->changed);
  g_mutex_unlock (&receipt->mutex);
  return result;
}

static gboolean
has_pli (const guint8 *bytes, gsize length)
{
  gboolean present = FALSE;
  GstBuffer *buffer = gst_buffer_new_memdup (bytes, length);
  GstRTCPBuffer rtcp = GST_RTCP_BUFFER_INIT;
  GstRTCPPacket packet;
  g_assert_true (gst_rtcp_buffer_map (buffer, GST_MAP_READ, &rtcp));
  if (gst_rtcp_buffer_get_first_packet (&rtcp, &packet))
    do
      {
        if (gst_rtcp_packet_get_type (&packet) == GST_RTCP_TYPE_PSFB
            && gst_rtcp_packet_fb_get_type (&packet) == GST_RTCP_PSFB_TYPE_PLI
            && gst_rtcp_packet_fb_get_media_ssrc (&packet) == 8)
          present = TRUE;
      }
    while (gst_rtcp_packet_move_to_next (&packet));
  gst_rtcp_buffer_unmap (&rtcp);
  gst_buffer_unref (buffer);
  return present;
}

static gboolean
report (GstRuntimeRtpSession *session)
{
  guint8 bytes[65536];
  gsize length;
  g_assert_cmpint (gst_runtime_rtp_session_read (session, 2, bytes, sizeof (bytes),
                                               &length, 500 * GST_MSECOND), ==, 0);
  return has_pli (bytes, length);
}

typedef enum { NO_PLI, EMPTY_PLI, NONEMPTY_PLI } PliShape;

static void
check_retention (PliShape pli, guint other)
{
  GstRuntimeRtpSettings settings = { .ssrc = 7, .payload_type = 96, .clock_rate = 90000,
                                    .probation = 0, .rtcp_min_interval = 10 * GST_MSECOND,
                                    .reports = TRUE, .avpf = TRUE, .feedback = 2, .bandwidth_bps = 128000 };
  TestSink sink = {0};
  GstRuntimeDiagnosticSink diagnostics = test_sink (&sink);
  GstRuntimeRtpSession *session = gst_runtime_rtp_session_new (&settings, &diagnostics,
                                                              test_notify ());
  Receipt receipt = {0};
  g_assert_nonnull (session);
  GstPad *input = gst_element_get_static_pad (session->rtp, "recv_rtcp_sink");
  g_assert_nonnull (input);
  receipt.forward = GST_PAD_CHAINFUNC (input);
  g_assert_nonnull (receipt.forward);
  g_object_set_data (G_OBJECT (input), "feedback-receipt", &receipt);
  gst_pad_set_chain_function (input, received);
  gst_object_unref (input);
  const guint8 rtp[] = { 128, 96, 0, 1, 0, 0, 0, 1, 0, 0, 0, 8, 1 };
  g_assert_cmpint (gst_runtime_rtp_session_write (session, 1, rtp, sizeof (rtp)), ==, 0);
  guint8 bytes[65536];
  gsize length;
  g_assert_cmpint (gst_runtime_rtp_session_read (session, 1, bytes, sizeof (bytes),
                                               &length, 500 * GST_MSECOND), ==, 0);
  gint64 deadline = g_get_monotonic_time () + 500 * 1000;
  for (guint i = 0; i < other + (pli != NO_PLI); i++)
    {
      gboolean picture_loss = pli != NO_PLI && i == 0;
      gboolean empty = picture_loss && pli == EMPTY_PLI;
      const guint8 feedback[] = { 128, 201, 0, 1, 0, 0, 0, 8,
                                  129, picture_loss ? 206 : 205, 0,
                                  empty ? 2 : 3, 0, 0, 0, 8, 0, 0, 0, 8,
                                  0, i, 0, 0 };
      g_assert_cmpint (gst_runtime_rtp_session_write (session, 2, feedback,
                       empty ? sizeof (feedback) - 4 : sizeof (feedback)), ==, 0);
      g_mutex_lock (&receipt.mutex);
      while (receipt.count <= i)
        g_assert_true (g_cond_wait_until (&receipt.changed, &receipt.mutex, deadline));
      g_mutex_unlock (&receipt.mutex);
    }

  while (gst_runtime_rtp_session_read (session, 2, bytes, sizeof (bytes), &length, 0) == 0)
    g_assert_false (has_pli (bytes, length));
  g_assert_cmpint (gst_runtime_rtp_session_feedback (session, 2, 8, 0, 0), ==, 1);
  if (pli == EMPTY_PLI)
    {
      g_assert_false (report (session));
      /* Keep the established source, but advance its running time past the window. */
      GstClockTime base = gst_element_get_base_time (session->rtp);
      g_assert_cmpuint (base, >, 3 * GST_SECOND);
      gst_element_set_base_time (session->rtp, base - 3 * GST_SECOND);
    }
  deadline = g_get_monotonic_time () + 500 * 1000;
  gboolean on_wire = FALSE;
  while (!on_wire && g_get_monotonic_time () < deadline)
    on_wire = report (session);
  g_assert_true (on_wire);
  gst_runtime_rtp_session_free (session);
  test_sink_assert_none (&sink);
  g_cond_clear (&receipt.changed);
  g_mutex_clear (&receipt.mutex);
}

int
main (void)
{
  extern void gst_runtime_initialize (void);
  gst_runtime_initialize ();
  check_retention (EMPTY_PLI, 0);
  check_retention (NO_PLI, 32);
  check_retention (EMPTY_PLI, 32);
  check_retention (NONEMPTY_PLI, 0);
  g_print ("PASS received PLI suppresses the wire report across unrelated feedback until expiry\n");
  return 0;
}
