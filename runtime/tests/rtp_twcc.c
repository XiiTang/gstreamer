/* Check the native TWCC histories at insertion and parse an actual report. */
#include <string.h>
#include "../../subprojects/gst-plugins-good/gst/rtpmanager/rtptwcc.c"
#include "../../subprojects/gst-plugins-good/gst/rtpmanager/gstrtputils.c"
#include "../../subprojects/gst-plugins-good/gst/rtpmanager/rtpstats.c"

GST_DEBUG_CATEGORY (rtp_session_debug);

static void
report_fifo_and_sent_history (void)
{
  RTPTWCCManager *sender = rtp_twcc_manager_new (1400);
  RTPTWCCManager *receiver = rtp_twcc_manager_new (1400);
  GstStructure *extmap = gst_structure_new ("application/x-rtp",
      "extmap-3", G_TYPE_STRING, TWCC_EXTMAP_STR, NULL);
  rtp_twcc_manager_parse_send_ext_id (sender, extmap);
  rtp_twcc_manager_parse_recv_ext_id (receiver, extmap);
  gst_structure_free (extmap);
  enum { sent = 8232, keep = 8192, reports = 32 };
  guint8 extension[4] = { 0x31, 0, 0, 0 };
  const guint8 placeholder[2] = {0};
  GstRTPBuffer rtp = GST_RTP_BUFFER_INIT;
  GstBuffer *wire = gst_rtp_buffer_new_allocate (1, 0, 0);
  g_assert_true (gst_rtp_buffer_map (wire, GST_MAP_WRITE, &rtp));
  g_assert_true (gst_rtp_buffer_add_extension_onebyte_header (&rtp, 3,
      placeholder, sizeof (placeholder)));
  gst_rtp_buffer_unmap (&rtp);
  for (guint sequence = 0; sequence < sent; sequence++) {
    GstClockTime time = (sequence + 1) * GST_MSECOND;
    RTPPacketInfo packet = { .data = wire, .current_time = time };
    rtp_twcc_manager_send_packet (sender, &packet);
    wire = packet.data;
    if (sequence < sent - 64)
      continue;
    /* Use the received extension bytes with its real TWCC generator. */
    g_assert_true (gst_rtp_buffer_map (wire, GST_MAP_READ, &rtp));
    gpointer data;
    g_assert_true (gst_rtp_buffer_get_extension_onebyte_header (&rtp, 3, 0, &data, NULL));
    memcpy (&extension[1], data, 2);
    gst_rtp_buffer_unmap (&rtp);
    RTPPacketInfo incoming = {
      .header_ext = g_bytes_new_static (extension, sizeof (extension)),
      .header_ext_bit_pattern = 0xBEDE, .ssrc = 7, .marker = TRUE,
      .arrival_time = time, .current_time = time, .running_time = time,
    };
    g_assert_true (rtp_twcc_manager_recv_packet (receiver, &incoming));
    g_bytes_unref (incoming.header_ext);
  }
  gst_buffer_unref (wire);
  g_assert_cmpuint (sender->sent_packets->len, ==, keep);
  g_assert_cmpuint (g_array_index (sender->sent_packets, SentPacket, 0).seqnum, ==, sent - keep);
  for (guint sequence = sent - reports; sequence < sent; sequence++) {
    GstBuffer *feedback = rtp_twcc_manager_get_feedback (receiver, 8);
    g_assert_nonnull (feedback);
    GstRTCPBuffer rtcp = GST_RTCP_BUFFER_INIT;
    GstRTCPPacket packet;
    g_assert_true (gst_rtcp_buffer_map (feedback, GST_MAP_READ, &rtcp));
    g_assert_true (gst_rtcp_buffer_get_first_packet (&rtcp, &packet));
    guint8 *fci = gst_rtcp_packet_fb_get_fci (&packet);
    g_assert_cmpuint (GST_READ_UINT16_BE (fci), ==, sequence);
    GArray *parsed = rtp_twcc_manager_parse_fci (sender, fci,
        gst_rtcp_packet_fb_get_fci_length (&packet) * 4);
    g_assert_cmpuint (parsed->len, ==, 1);
    RTPTWCCPacket match = g_array_index (parsed, RTPTWCCPacket, 0);
    g_assert_cmpuint (match.seqnum, ==, sequence);
    g_assert_cmpuint (match.local_ts, ==, (sequence + 1) * GST_MSECOND);
    g_assert_true (GST_CLOCK_TIME_IS_VALID (match.remote_ts));
    g_array_unref (parsed);
    gst_rtcp_buffer_unmap (&rtcp);
    gst_buffer_unref (feedback);
  }
  g_assert_null (rtp_twcc_manager_get_feedback (receiver, 8));
  g_object_unref (sender);
  g_object_unref (receiver);
}

static void
statistics_keep_only_newest_matches (void)
{
  RTPTWCCStats *stats = rtp_twcc_stats_new ();
  enum { keep = 8192, first_report = 8000, second_report = 800 };
  for (guint first = 0, end = first_report; first < end; first = end, end = first_report + second_report) {
    GArray *packets = g_array_new (FALSE, FALSE, sizeof (RTPTWCCPacket));
    for (guint seq = first; seq < end; seq++) {
      RTPTWCCPacket packet = {
        .seqnum = seq, .size = 20, .status = RTP_TWCC_PACKET_STATUS_SMALL_DELTA,
        .remote_ts = (seq + 1) * GST_USECOND,
        .local_ts = seq % 16 == 0 ? GST_CLOCK_TIME_NONE : (seq + 1) * GST_USECOND,
      };
      g_array_append_val (packets, packet);
    }
    gst_structure_free (rtp_twcc_stats_process_packets (stats, packets));
    g_array_unref (packets);
  }
  g_assert_cmpuint (stats->packets->len, ==, keep);
  RTPTWCCPacket oldest = g_array_index (stats->packets, RTPTWCCPacket, 0);
  RTPTWCCPacket newest = g_array_index (stats->packets, RTPTWCCPacket, keep - 1);
  g_assert_cmpuint (oldest.seqnum, ==, 62);
  g_assert_cmpuint (newest.seqnum, ==, first_report + second_report - 1);
  for (guint i = 0; i < keep; i++)
    g_assert_true (GST_CLOCK_TIME_IS_VALID (g_array_index (stats->packets, RTPTWCCPacket, i).local_ts));
  rtp_twcc_stats_free (stats);
}

int
main (void)
{
  gst_init (NULL, NULL);
  GST_DEBUG_CATEGORY_INIT (rtp_session_debug, "rtp-twcc-test", 0, "TWCC native regression");
  report_fifo_and_sent_history ();
  statistics_keep_only_newest_matches ();
  g_print ("PASS: bounded native TWCC send, report and matched statistics histories\n");
  return 0;
}
