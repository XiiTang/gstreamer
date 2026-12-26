#include "test_notify.h"
#include "test_sink.h"

static void
compare_tracks (guint64 offset)
{
  GstRuntimePayloadSettings codec = { .format = GST_RUNTIME_PAYLOAD_PCMU, .mtu = 512,
                                      .ssrc = 7, .payload_type = 96, .clock_rate = 8000,
                                      .channels = 1 };
  GstRuntimeRtpSettings settings = { .ssrc = 7, .payload_type = 96, .clock_rate = 8000,
                                    .reports = TRUE, .rtcp_min_interval = 100 * GST_MSECOND,
                                    .bandwidth_bps = 128000, .payload = &codec };
  TestSink facts = {0};
  GstRuntimeDiagnosticSink sink = test_sink (&facts);
  GstRuntimeRtpSession *tracks[2];
  tracks[0] = gst_runtime_rtp_session_new (&settings, &sink, test_notify ());
  g_usleep (200000);
  tracks[1] = gst_runtime_rtp_session_new (&settings, &sink, test_notify ());
  guint64 origin = 0;
  guint8 frame[160] = {0};
  for (int i = 0; i < 2; i++)
    {
      if (offset && i)
        g_usleep (100000);
      g_assert_cmpint (gst_runtime_rtp_session_write_timed (tracks[i], frame, sizeof (frame),
                       i * offset, 20 * GST_MSECOND, i != 0, &origin), ==, 0);
    }
  for (int i = 0; i < 2; i++)
    {
      guint8 data[2048];
      gsize length;
      g_assert_cmpint (gst_runtime_rtp_session_read (tracks[i], 0, data, sizeof (data),
                       &length, 5 * GST_SECOND), ==, 0);
      guint32 timestamp = GST_READ_UINT32_BE (data + 4);
      g_assert_cmpuint (timestamp, ==, i * offset / 125000);
      gint64 deadline = g_get_monotonic_time () + 60 * G_USEC_PER_SEC;
      do
        {
          g_assert_cmpint (g_get_monotonic_time (), <, deadline);
          gst_runtime_rtp_session_report (tracks[i], 5 * GST_MSECOND);
          g_assert_cmpint (gst_runtime_rtp_session_read (tracks[i], 2, data, sizeof (data),
                           &length, 5 * GST_SECOND), ==, 0);
        }
      while (data[1] != 200);
      guint64 ntp = gst_util_uint64_scale (GST_READ_UINT64_BE (data + 8), GST_SECOND, 1ULL << 32);
      gint32 ticks = GST_READ_UINT32_BE (data + 16) - timestamp;
      gint64 error = ntp - origin - i * offset - (gint64) ticks * 125000;
      g_assert_cmpint (ABS (error), <=, 125001);
      gst_runtime_rtp_session_free (tracks[i]);
    }
  test_sink_assert_none (&facts);
}

int
main (int argc, char **argv)
{
  gst_init (&argc, &argv);
  compare_tracks (0);
  compare_tracks (350 * GST_MSECOND);
  return 0;
}
