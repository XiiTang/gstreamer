#include "gstruntimesdp.h"
#include "test_notify.h"
#include "test_sink.h"
#include <string.h>
#define HEADER "v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=test\r\nt=0 0\r\n"
static void
check (const char *tail, GstRuntimeRtpSettings *settings, const char *profile, const char *lower,
       gboolean record, const char *uri, gboolean success)
{
  gchar *body = g_strconcat (HEADER, tail, NULL);
  GstRuntimeSdp *s = NULL;
  g_assert_cmpint (gst_runtime_sdp_new ((guint8 *)body, strlen (body), &s), ==, 0);
  GstCaps *caps = NULL;
  int result = gst_runtime_sdp_select (s, 0, "rtsp://localhost/media/", uri, profile, lower, record,
                                       settings, &caps);
  if (success)
    {
      g_assert_cmpint (result, ==, 0);
      g_assert_nonnull (caps);
    }
  else
    {
      g_assert_cmpint (result, ==, -2);
      g_assert_null (caps);
    }
  gst_runtime_sdp_selection_free (caps);
  gst_runtime_sdp_free (s);
  g_free (body);
}
/* Only the rtpmap and the parameters of a format reach its caps. */
static void
fields_of_a_format (void)
{
  GstRuntimeRtpSettings settings = { .ssrc = 1, .payload_type = 96, .clock_rate = 90000 };
  const char *body
      = HEADER "m=video 0 RTP/AVPF 96\r\na=control:track\r\na=rtpmap:96 H264/90000\r\n"
               "a=rtcp-fb:96 nack pli\r\na=rtcp-fb:96 transport-cc\r\n"
               "a=fmtp:96 packetization-mode=1; Profile-Level-Id=42E01F; "
               "sprop-parameter-sets=Z0IAH5WoFAFuQA==,aM4G4g==; a-ts-refclk=local; "
               "a-mediaclk=direct=0; extmap-5=urn:example; ssrc-7-cname=x; rtcp-fb-nack=1; "
               "unknown=1\r\n";
  GstRuntimeSdp *s = NULL;
  g_assert_cmpint (gst_runtime_sdp_new ((const guint8 *)body, strlen (body), &s), ==, 0);
  GstCaps *caps = NULL;
  g_assert_cmpint (gst_runtime_sdp_select (s, 0, "rtsp://localhost/media/",
                                           "rtsp://localhost/media/track", "AVPF", "tcp", FALSE,
                                           &settings, &caps),
                   ==, 0);
  GstCaps *expected = gst_caps_new_simple (
      "application/x-rtp", "media", G_TYPE_STRING, "video", "payload", G_TYPE_INT, 96,
      "clock-rate", G_TYPE_INT, 90000, "encoding-name", G_TYPE_STRING, "H264",
      "packetization-mode", G_TYPE_STRING, "1", "profile-level-id", G_TYPE_STRING, "42e01f",
      "sprop-parameter-sets", G_TYPE_STRING, "Z0IAH5WoFAFuQA==,aM4G4g==", NULL);
  gchar *text = gst_caps_to_string (caps);
  if (!gst_caps_is_equal (caps, expected))
    g_error ("unexpected selection: %s", text);
  g_free (text);
  gst_caps_unref (expected);
  gst_runtime_sdp_selection_free (caps);
  gst_runtime_sdp_free (s);
}
static void
send_after_selection (const char *fmtp, int expected)
{
  gchar *body = g_strconcat (HEADER "m=video 0 RTP/AVP 96\r\na=control:track\r\n"
                                    "a=rtpmap:96 H264/90000\r\n", fmtp, NULL);
  GstRuntimeSdp *s = NULL;
  g_assert_cmpint (gst_runtime_sdp_new ((guint8 *)body, strlen (body), &s), ==, 0);
  GstRuntimePayloadSettings codec = { .format = GST_RUNTIME_PAYLOAD_H264, .mtu = 512,
                                      .ssrc = 1, .payload_type = 96, .clock_rate = 90000 };
  GstRuntimeRtpSettings settings = { .ssrc = 1, .payload_type = 96, .clock_rate = 90000,
                                    .payload = &codec };
  GstCaps *caps = NULL;
  g_assert_cmpint (gst_runtime_sdp_select (s, 0, "rtsp://localhost/media/",
                                           "rtsp://localhost/media/track", "AVP", "tcp", FALSE,
                                           &settings, &caps), ==, 0);
  settings.negotiated_caps = caps;
  TestSink facts = {0};
  GstRuntimeDiagnosticSink sink = test_sink (&facts);
  GstRuntimeRtpSession *session = gst_runtime_rtp_session_new (&settings, &sink, test_notify ());
  g_assert_nonnull (session);
  gst_runtime_sdp_selection_free (caps);
  gst_runtime_sdp_free (s);
  g_free (body);
  guint8 nal[1024];
  memset (nal, 1, sizeof (nal));
  const guint8 prefix[] = { 0, 0, 0, 1, 0x67, 0x42, 0, 0x1f, 0x95, 0xa8, 0x14, 1,
                            0x6e, 0x40, 0, 0, 0, 1, 0x68, 0xce, 6, 0xe2,
                            0, 0, 0, 1, 0x65, 0x88 };
  memcpy (nal, prefix, sizeof (prefix));
  g_assert_cmpint (gst_runtime_rtp_session_try_write_frame (session, nal, sizeof (nal), 0,
                                                            GST_CLOCK_TIME_NONE), ==, expected);
  if (expected == GST_FLOW_OK)
    {
      guint8 packet[512];
      gsize length;
      gint64 deadline = g_get_monotonic_time () + 60 * G_USEC_PER_SEC;
      do
        {
          g_assert_cmpint (g_get_monotonic_time (), <, deadline);
          g_assert_cmpint (gst_runtime_rtp_session_read (session, 0, packet, sizeof (packet),
                           &length, 5 * GST_SECOND), ==, 0);
          g_assert_cmpuint (length, >=, 14);
        }
      while (!(packet[1] & 128));
      g_assert_cmpuint (packet[12] & 31, ==, 28);
      g_assert_cmpuint (packet[13] & 0x5f, ==, 0x45);
    }
  gst_runtime_rtp_session_free (session);
  test_sink_assert_none (&facts);
}

#define CHECK(t, s, p, ok) check (t, s, p, "tcp", FALSE, "rtsp://localhost/media/track", ok)
static void
recording (void)
{
  send_after_selection ("", GST_FLOW_CUSTOM_ERROR_2);
  send_after_selection ("a=fmtp:96 packetization-mode=0\r\n", GST_FLOW_CUSTOM_ERROR_2);
  send_after_selection ("a=fmtp:96 packetization-mode=1\r\n", GST_FLOW_OK);
}

static void
camera_sections (void)
{
  GstRuntimeRtpSettings settings = { .ssrc = 1, .payload_type = 0, .clock_rate = 8000 };
  const char *base = "rtsp://localhost/media/";
  const char *single = "m=audio 0 RTP/AVP/TCP 0\t \r\n";
  check (single, &settings, "AVP", "tcp", FALSE, base, TRUE);
  check (single, &settings, "AVP", "tcp", FALSE, "rtsp://localhost/other", FALSE);
  check (single, &settings, "AVP", "udp", FALSE, base, FALSE);
  check ("m=audio 0 RTP/AVP 0\na=control:\n", &settings, "AVP", "tcp", FALSE, base, FALSE);
  check ("m=audio 0 RTP/AVP 0\nm=audio 0 RTP/AVP 8\na=inactive\n", &settings,
         "AVP", "tcp", FALSE, base, FALSE);
  CHECK ("k=prompt\nm=audio 0 RTP/AVP 0\na=control:track\n", &settings, "AVP", FALSE);
  CHECK ("m=audio 0 RTP/AVP 0\na=control:track\na=crypto:1 key\n", &settings, "AVP", FALSE);

  const char *body = "o= 1 IN \nc=IN \nt=now-\nr=0 0\n\n"
      "m=application/extra 0 RTP/AVP smart/1/90000\na=rtpmap:95 data/90000\na=control:track\n"
      "m=audio 0 RTP/AVP 0\t \r\na=control:track\n";
  GstRuntimeSdp *s = NULL;
  g_assert_cmpint (gst_runtime_sdp_new ((const guint8 *)body, strlen (body), &s), ==, 0);
  g_assert_cmpuint (gst_runtime_sdp_media_count (s), ==, 2);
  GstRuntimeSdpField original;
  g_assert_cmpint (gst_runtime_sdp_field (s, 7, &original), ==, 0);
  g_assert_cmpint (original.scope, ==, 1);
  g_assert_cmpstr (original.value, ==, "audio 0 RTP/AVP 0\t ");
  GstRuntimeSdpMedia media;
  g_assert_cmpint (gst_runtime_sdp_media (s, 1, &media), ==, 0);
  g_assert_cmpuint (media.formats, ==, 1);
  GstCaps *caps = NULL;
  g_assert_cmpint (gst_runtime_sdp_select (s, 0, base, "rtsp://localhost/media/track",
                   "AVP", "tcp", FALSE, &settings, &caps), ==, -2);
  g_assert_null (caps);
  g_assert_cmpint (gst_runtime_sdp_select (s, 1, base, "rtsp://localhost/media/track",
                   "AVP", "tcp", FALSE, &settings, &caps), ==, 0);
  gst_runtime_sdp_selection_free (caps);
  gst_runtime_sdp_free (s);

  const char *bad[] = {
    "m=application/x 0 RTP/AVP 128", "m=application/x 0 RTP/AVP 1 1",
    "m=audio 65536 RTP/AVP 0", "m=video 0 RTP/AVP  \t", "m=video 0 RTP/AVP 96\t97",
    "m=video 0 RTP/AVP 96\na=rtpmap:96 H264/4294967296",
    "m=audio 0 RTP/AVP 0\na=fmtp:999999999999 key=value",
    "m=video 0 RTP/AVP 96\rhidden", "m=audio 0 RTP/AVP 0\n m=video 0 RTP/AVP 96"
  };
  for (guint i = 0; i < G_N_ELEMENTS (bad); i++)
    {
      g_assert_cmpint (gst_runtime_sdp_new ((guint8 *)bad[i], strlen (bad[i]), &s), ==, -2);
      g_assert_null (s);
    }
  GString *large = g_string_new ("m=application 0 RTP/AVP ");
  for (guint i = 0; i < 8191; i++)
    g_string_append_c (large, 'x');
  g_assert_cmpint (gst_runtime_sdp_new ((guint8 *)large->str, large->len, &s), ==, 0);
  gst_runtime_sdp_free (s);
  g_string_append_c (large, 'x');
  g_assert_cmpint (gst_runtime_sdp_new ((guint8 *)large->str, large->len, &s), ==, -2);
  g_string_assign (large, "m=application 0 RTP/AVP");
  for (guint i = 3; i < 4096; i++)
    g_string_append (large, " x");
  g_assert_cmpint (gst_runtime_sdp_new ((guint8 *)large->str, large->len, &s), ==, 0);
  gst_runtime_sdp_free (s);
  g_string_append (large, " y");
  g_assert_cmpint (gst_runtime_sdp_new ((guint8 *)large->str, large->len, &s), ==, -2);
  g_string_free (large, TRUE);
}

static void
selection (void)
{
  fields_of_a_format ();
  GstRuntimeRtpSettings s = { .ssrc = 1, .payload_type = 0, .clock_rate = 8000 };
  const char *prefixes[] = {
    "v=0\r\no=- 14665860 31787219 1 IN IP4 192.168.4.226\r\na=recvonly\r\nt=0 0\r\ns=camera\r\n",
    "v=0\r\no=\r\ns=camera\r\n", "o=- 1 1 IN IP4\r\n", "r=0 0\r\n", ""
  };
  for (guint i = 0; i < G_N_ELEMENTS (prefixes); i++)
    {
      gchar *body = g_strconcat (prefixes[i], "m=audio 0 RTP/AVP 0\r\na=control:track\r\nb=AS:64\r\n"
                                 "m=application 0 RTP/AVP TP-LINK\r\n", NULL);
      GstRuntimeSdp *parsed = NULL;
      g_assert_cmpint (gst_runtime_sdp_new ((guint8 *)body, strlen (body), &parsed), ==, 0);
      GstCaps *caps = NULL;
      g_assert_cmpint (gst_runtime_sdp_select (parsed, 0, "rtsp://localhost/media/",
                                               "rtsp://localhost/media/track", "AVP", "tcp",
                                               FALSE, &s, &caps), ==, 0);
      gst_runtime_sdp_selection_free (caps);
      gst_runtime_sdp_free (parsed);
      g_free (body);
    }
  const char *pcmu = "m=audio 0 RTP/AVP 0\r\na=control:track\r\n";
  CHECK (pcmu, &s, "AVP", TRUE);
  const char *duplicate = HEADER "a=recvonly\r\ns=second\r\nm=audio 0 RTP/AVP 0\r\n";
  GstRuntimeSdp *invalid = NULL;
  g_assert_cmpint (gst_runtime_sdp_new ((const guint8 *)duplicate, strlen (duplicate), &invalid),
                   ==, -2);
  g_assert_null (invalid);
  s.payload_type = 96;
  s.clock_rate = 90000;
#define TRACK "a=rtpmap:96 VND.ONVIF.METADATA/90000\r\na=control:track\r\n"
  CHECK ("m=application 0 RTP/AVP 96\r\n" TRACK, &s, "AVP", TRUE);
  CHECK ("m=application 0 RTP/AVP 96 TP-LINK\r\n" TRACK, &s, "AVP", FALSE);
#undef TRACK
  s.payload_type = 0;
  s.clock_rate = 8000;
  GstRuntimeSdp *description = NULL;
  const char *camera = HEADER "m=audio 0 RTP/AVP 0\r\na=control:trackID=5\r\n";
  g_assert_cmpint (gst_runtime_sdp_new ((const guint8 *)camera, strlen (camera), &description),
                   ==, 0);
  const char *tracks[] = { "rtsp://localhost:554/live?ch=1/trackID=5",
                           "rtsp://localhost:554/trackID=5",
                           "rtsp://localhost:554/live?ch=2/trackID=5",
                           "rtsp://localhost:555/live?ch=1/trackID=5",
                           "rtsps://localhost:554/live?ch=1/trackID=5",
                           "rtsp://other:554/live?ch=1/trackID=5" };
  for (guint i = 0; i < G_N_ELEMENTS (tracks); i++)
    {
      GstCaps *caps = NULL;
      int result = gst_runtime_sdp_select (description, 0, "rtsp://localhost:554/live?ch=1",
                                           tracks[i], "AVP", "tcp", FALSE, &s, &caps);
      g_assert_cmpint (result, ==, i < 2 ? 0 : -2);
      gst_runtime_sdp_selection_free (caps);
    }
  gst_runtime_sdp_free (description);
  CHECK (pcmu, &s, "SAVP", FALSE);
  check (pcmu, &s, "AVP", "tcp", FALSE, "rtsp://localhost/other", FALSE);
  s.payload_type = 8;
  CHECK (pcmu, &s, "AVP", FALSE);
  s.payload_type = 0;
  s.clock_rate = 16000;
  CHECK (pcmu, &s, "AVP", FALSE);
  s.clock_rate = 8000;
  CHECK ("a=control:track\r\nm=audio 0 RTP/AVP 0\r\n", &s, "AVP", TRUE);
  CHECK ("m=audio 0 RTP/AVP 0\r\n", &s, "AVP", FALSE);
  CHECK ("m=audio 0 RTP/AVP/UDP 0\r\na=control:track\r\n", &s, "AVP", FALSE);
  check ("m=audio 0 RTP/AVP/UDP 0\r\na=control:track\r\n", &s, "AVP", "udp", FALSE,
         "rtsp://localhost/media/track", TRUE);
  CHECK ("a=sendonly\r\nm=audio 0 RTP/AVP 0\r\na=control:track\r\n", &s, "AVP", FALSE);
  CHECK ("a=sendonly\r\nm=audio 0 RTP/AVP 0\r\na=recvonly\r\na=control:track\r\n", &s, "AVP", TRUE);
  check ("m=audio 0 RTP/AVP 0\r\na=recvonly\r\na=control:track\r\n", &s, "AVP", "tcp", TRUE,
         "rtsp://localhost/media/track", FALSE);
  CHECK ("m=audio 0 RTP/AVP 0\r\na=inactive\r\na=control:track\r\n", &s, "AVP", FALSE);
  GstRuntimePayloadSettings codec
      = { .format = GST_RUNTIME_PAYLOAD_H264, .payload_type = 96, .clock_rate = 90000 };
  s.payload = &codec;
  s.payload_type = 96;
  s.clock_rate = 90000;
#define H264 "m=video 0 RTP/AVP 96\r\na=control:track\r\na=rtpmap:96 H264/90000\r\n"
  CHECK (H264 "a=fmtp:96 packetization-mode=1\r\n", &s, "AVP", TRUE);
  CHECK (H264, &s, "AVP", TRUE);
  CHECK (H264 "a=fmtp:96 packetization-mode=0\r\n", &s, "AVP", TRUE);
  check (H264, &s, "AVP", "tcp", TRUE, "rtsp://localhost/media/track", FALSE);
  check (H264 "a=fmtp:96 packetization-mode=0\r\n", &s, "AVP", "tcp", TRUE,
         "rtsp://localhost/media/track", FALSE);
  check (H264 "a=fmtp:96 packetization-mode=1\r\n", &s, "AVP", "tcp", TRUE,
         "rtsp://localhost/media/track", TRUE);
  CHECK (H264 "a=fmtp:96 packetization-mode=2\r\n", &s, "AVP", FALSE);
  codec.format = GST_RUNTIME_PAYLOAD_H265;
  CHECK (H264 "a=fmtp:96 packetization-mode=1\r\n", &s, "AVP", FALSE);
  CHECK ("m=video 0 RTP/AVP 96\r\na=control:track\r\na=rtpmap:96 H265/90000\r\na=fmtp:96 "
         "sprop-max-don-diff=1\r\n",
         &s, "AVP", FALSE);
  codec.format = GST_RUNTIME_PAYLOAD_OPUS;
  codec.channels = 1;
  codec.clock_rate = s.clock_rate = 48000;
  CHECK ("m=audio 0 RTP/AVP 96\r\na=control:track\r\na=rtpmap:96 opus/48000/2\r\na=fmtp:96 "
         "sprop-stereo=1\r\n",
         &s, "AVP", TRUE);
  CHECK ("m=audio 0 RTP/AVP 96\r\na=control:track\r\na=rtpmap:96 opus/48000/1\r\n", &s, "AVP",
         FALSE);
  const guint8 asc[] = { 0x12, 0x10 };
  codec.format = GST_RUNTIME_PAYLOAD_AAC;
  codec.channels = 2;
  codec.codec_data = asc;
  codec.codec_data_length = 2;
  codec.clock_rate = s.clock_rate = 44100;
#define AAC "m=audio 0 RTP/AVP 96\r\na=control:track\r\na=rtpmap:96 MPEG4-GENERIC/44100/2\r\n"
#define AU "streamtype=5; mode=AAC-hbr; sizeLength=13; indexLength=3; indexDeltaLength=3"
  CHECK (AAC "a=fmtp:96 " AU "; config=1210\r\n", &s, "AVP", TRUE);
  CHECK (AAC "a=fmtp:96 " AU "\r\n", &s, "AVP", FALSE);
  CHECK (AAC "a=fmtp:96 " AU "; config=1190\r\n", &s, "AVP", FALSE);
  CHECK (AAC "a=fmtp:96 streamtype=5; mode=AAC-hbr; config=1210; sizeLength=12; indexLength=3; "
             "indexDeltaLength=3\r\n",
         &s, "AVP", FALSE);
  /* Wowza and FFmpeg omit streamtype. LIVE555 senders spell the mode so. */
#define LAYOUT "sizeLength=13; indexLength=3; indexDeltaLength=3; config=1210\r\n"
  CHECK (AAC "a=fmtp:96 mode=AAC-hbr; " LAYOUT, &s, "AVP", TRUE);
  check (AAC "a=fmtp:96 mode=AAC-hbr; " LAYOUT, &s, "AVP", "tcp", TRUE,
         "rtsp://localhost/media/track", TRUE);
  CHECK (AAC "a=fmtp:96 streamtype=5; mode=AAC_hbr; " LAYOUT, &s, "AVP", TRUE);
  CHECK (AAC "a=fmtp:96 streamtype=5; mode=aac-HBR; " LAYOUT, &s, "AVP", TRUE);
  CHECK (AAC "a=fmtp:96 streamtype=4; mode=AAC-hbr; " LAYOUT, &s, "AVP", FALSE);
  CHECK (AAC "a=fmtp:96 streamtype=5; mode=AAC-lbr; " LAYOUT, &s, "AVP", FALSE);
  CHECK (AAC "a=fmtp:96 mode=AAC-hbr; sizeLength=13; indexLength=3; config=1210\r\n", &s, "AVP",
         FALSE);
  s.payload = NULL;
  s.clock_rate = 90000;
  s.feedback = 7;
  GstRuntimeRtxSettings rtx = { .payload_type = 97 };
  s.rtx = &rtx;
#define RTX                                                                                        \
  "m=video 0 RTP/AVPF 96 97\r\na=control:track\r\na=rtpmap:96 H264/90000\r\na=rtpmap:97 "          \
  "rtx/90000\r\na=rtcp-fb:96 nack\r\na=rtcp-fb:96 nack pli\r\na=rtcp-fb:96 ccm fir\r\n"
  CHECK (RTX "a=fmtp:97 apt=96\r\n", &s, "AVPF", TRUE);
  CHECK (RTX "a=fmtp:97 apt=95\r\n", &s, "AVPF", FALSE);
  CHECK (RTX, &s, "AVPF", FALSE);
  s.rtx = NULL;
  CHECK (
      "m=video 0 RTP/AVPF 96\r\na=control:track\r\na=rtpmap:96 H264/90000\r\na=rtcp-fb:96 nack\r\n",
      &s, "AVPF", FALSE);
  g_print ("PASS native SDP selection: identity, profile, payload, clock, inherited control, "
           "transport, direction, codec modes, Opus hints, feedback and RTX mapping\n");
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  gst_init (&argc, &argv);
  g_test_add_func ("/sdp/camera", camera_sections);
  g_test_add_func ("/sdp/selection", selection);
  g_test_add_func ("/sdp/recording", recording);
  return g_test_run ();
}
