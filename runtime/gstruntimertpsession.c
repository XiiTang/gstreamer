/* rtpsession's statistics hold their sources in a GValueArray. */
#define GLIB_DISABLE_DEPRECATION_WARNINGS
#include "gstruntimertpsession.h"
#include "../subprojects/gst-plugins-good/gst/rtpmanager/rtpsession.h"
#include "../subprojects/gst-plugins-good/gst/rtpmanager/gstrtputils.h"
#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/rtp/gstrtcpbuffer.h>
#include <gst/rtp/gstrtpbuffer.h>
#include <gst/rtp/gstrtpdefs.h>

struct _GstRuntimeRtpSession
{
  GstElement *pipeline, *rtp, *source[3], *sink[3];
  GstRuntimeDiagnosticSink diagnostic_sink;
  GstRuntimeNotify wake;
  RtpPressureQueue pressure;
  GQuark first_error_domain;
  gint first_error_code;
  gsize pending_errors;
  gboolean first_error_offered;
  guint callbacks;
  GObject *engine;
  GstElement *encoder, *decoder, *jitter, *rtx_send, *rtx_receive;
  GstRuntimeRtxSettings rtx;
  GstCaps *rtp_caps;
  gboolean encoded, jpeg, single_nal;
  GstBus *bus;
  GstRuntimeRtpSettings settings;
  gint stopped;
  GMutex stop_mutex;
  GCond stop_done;
  gboolean stop_complete, stop_taken, stop_handler_released;
  GstRuntimeRtpStopOutcome stop_outcome;
  GMutex writers[3];
};
#ifdef GST_RUNTIME_RTP_TEST_HOOKS
static void (*test_before_playing) (GstElement *pipeline);
static void (*test_handler_entered) (GstMessage *message);
static void (*test_release_waiting) (void);
static void (*test_stop_completed) (void);
static void (*test_need_data) (GstAppSrc *source);
#endif
/* The collector offers the first fact once, under stop_mutex. */
static void
offer_first_error (GstRuntimeRtpSession *s)
{
  if (s->first_error_domain && !s->first_error_offered)
    {
      s->first_error_offered = TRUE;
      s->diagnostic_sink.offer (s->diagnostic_sink.data,
          g_quark_to_string (s->first_error_domain), s->first_error_code, "", 0);
    }
}
static GstCaps *
pt_map (GstElement *element, guint pt, GstRuntimeRtpSession *s)
{
  (void)element;
  if (s->settings.rtx && pt == s->rtx.payload_type)
    return gst_caps_new_simple ("application/x-rtp", "payload", G_TYPE_INT, (gint)pt, "clock-rate",
                                G_TYPE_INT, (gint)s->settings.clock_rate, "encoding-name",
                                G_TYPE_STRING, "RTX", "apt", G_TYPE_INT,
                                (gint)s->settings.payload_type, NULL);
  if (pt != s->settings.payload_type)
    return NULL;
  return gst_caps_ref (s->rtp_caps);
}
/* rtpbin normally adds the SSRC at its per-source demux boundary. This
 * owner has one explicitly declared peer stream, so bind that same metadata
 * before the jitter event reaches rtprtxreceive and rtpsession. */
static GstPadProbeReturn
bind_feedback_source (GstPad *pad, GstPadProbeInfo *info, gpointer user_data)
{
  (void)pad;
  GstRuntimeRtpSession *s = user_data;
  GstEvent *event = GST_PAD_PROBE_INFO_EVENT (info);
  if (GST_EVENT_TYPE (event) == GST_EVENT_CUSTOM_UPSTREAM
      && gst_structure_has_name (gst_event_get_structure (event), "GstRTPRetransmissionRequest"))
    {
      event = gst_event_make_writable (event);
      GST_PAD_PROBE_INFO_DATA (info) = event;
      gst_structure_set (gst_event_writable_structure (event), "ssrc", G_TYPE_UINT,
                         s->rtx.peer_ssrc, NULL);
    }
  return GST_PAD_PROBE_OK;
}
static gboolean
link_input (GstRuntimeRtpSession *s, int port, const gchar *name)
{
  GstPad *input = gst_element_request_pad_simple (s->rtp, name);
  GstPad *output = gst_element_get_static_pad (
      port == 0 && s->rtx_send ? s->rtx_send
                               : (port == 0 && s->encoder ? s->encoder : s->source[port]),
      "src");
  gboolean ok = input && output && gst_pad_link (output, input) == GST_PAD_LINK_OK;
  if (input)
    gst_object_unref (input);
  if (output)
    gst_object_unref (output);
  return ok;
}
static gboolean
link_output (GstRuntimeRtpSession *s, int port, const gchar *name, gboolean request)
{
  GstPad *output = request ? gst_element_request_pad_simple (s->rtp, name)
                           : gst_element_get_static_pad (s->rtp, name);
  GstPad *input = gst_element_get_static_pad (
      port == 1 && s->rtx_receive
          ? s->rtx_receive
          : (port == 1 && s->jitter ? s->jitter
                                    : (port == 1 && s->decoder ? s->decoder : s->sink[port])),
      "sink");
  gboolean ok = output && input && gst_pad_link (output, input) == GST_PAD_LINK_OK;
  if (input)
    gst_object_unref (input);
  if (output)
    gst_object_unref (output);
  return ok;
}
static GstBusSyncReply retain_error (GstBus *, GstMessage *, gpointer);
static GstPadProbeReturn
drop_twcc_advisory (GstPad *pad, GstPadProbeInfo *info, gpointer data)
{
  GstEvent *event = GST_PAD_PROBE_INFO_EVENT (info);
  if (GST_EVENT_TYPE (event) == GST_EVENT_CUSTOM_DOWNSTREAM &&
      gst_event_has_name (event, "RTPTWCCPackets"))
    return GST_PAD_PROBE_DROP;
  return GST_PAD_PROBE_OK;
}

static void stop_handler_released (gpointer);
static GstFlowReturn new_sample (GstAppSink *sink, gpointer data)
{ gst_runtime_notify (&((GstRuntimeRtpSession *)data)->wake); return GST_FLOW_OK; }
static void eos (GstAppSink *sink, gpointer data)
{ gst_runtime_notify (&((GstRuntimeRtpSession *)data)->wake); }
static void need_data (GstAppSrc *source, guint length, gpointer data)
{
#ifdef GST_RUNTIME_RTP_TEST_HOOKS
  if (test_need_data) test_need_data (source);
#endif
  gst_runtime_notify (&((GstRuntimeRtpSession *)data)->wake);
}
static void callback_released (gpointer data)
{
  GstRuntimeRtpSession *s = data;
  g_mutex_lock (&s->stop_mutex);
  g_assert (s->callbacks > 0);
  s->callbacks--;
  g_cond_broadcast (&s->stop_done);
  g_mutex_unlock (&s->stop_mutex);
}
/* Install before PLAYING; callback-table destroy notifications fence in-flight
 * streaming calls, including when NULL fails. Never join under stop_mutex. */
static void watch_bus (GstRuntimeRtpSession *s)
{ gst_bus_set_sync_handler (s->bus, retain_error, s, stop_handler_released); }
static GstRuntimeRtpSession *
new_session (const GstRuntimeRtpSettings *settings,
             const GstRuntimeDiagnosticSink *sink, GstRuntimeNotify wake, gboolean faststart)
{
  if (!wake.notify || !sink || !sink->offer || !settings || settings->payload_type > 127 || !settings->clock_rate
      || settings->clock_rate > G_MAXINT || settings->bandwidth_bps < 0)
    { gst_runtime_notify_clear (&wake); return NULL; }
  if (faststart && !settings->reorder)
    { gst_runtime_notify_clear (&wake); return NULL; }
  if (settings->feedback > 7 || (settings->feedback && !settings->reports))
    { gst_runtime_notify_clear (&wake); return NULL; }
  if (settings->rtx
      && (!(settings->feedback & 1) || !settings->reorder || settings->rtx->payload_type > 127
          || settings->rtx->payload_type == settings->payload_type
          || settings->rtx->ssrc == settings->ssrc || settings->rtx->peer_ssrc == settings->ssrc
          || settings->rtx->peer_rtx_ssrc == settings->ssrc
          || settings->rtx->peer_ssrc == settings->rtx->ssrc
          || settings->rtx->peer_rtx_ssrc == settings->rtx->ssrc
          || settings->rtx->peer_ssrc == settings->rtx->peer_rtx_ssrc
          || !settings->rtx->cache_packets || settings->rtx->cache_packets > G_MAXINT16))
    { gst_runtime_notify_clear (&wake); return NULL; }
  GstRuntimeRtpSession *s = g_new0 (GstRuntimeRtpSession, 1);
  s->diagnostic_sink = *sink;
  s->wake = wake;
  g_mutex_init (&s->stop_mutex);
  g_mutex_init (&s->pressure.lock);
  g_cond_init (&s->stop_done);
  s->stop_outcome.state_change = GST_STATE_CHANGE_SUCCESS;
  s->settings = *settings;
  s->settings.payload = NULL;
  s->settings.negotiated_caps = NULL;
  if (settings->rtx)
    {
      s->rtx = *settings->rtx;
      s->settings.rtx = &s->rtx;
    }
  GstCaps *send_caps = NULL;
  GstRuntimePayloadSettings codec = { 0 };
  s->encoded = settings->payload && settings->payload->format != GST_RUNTIME_PAYLOAD_RAW;
  for (int i = 0; i < 3; i++)
    g_mutex_init (&s->writers[i]);
  s->pipeline = gst_pipeline_new (NULL);
  s->rtp = gst_element_factory_make ("rtpsession", NULL);
  if (!s->pipeline || !s->rtp)
    goto failed;
  gst_bin_add (GST_BIN (s->pipeline), s->rtp);
  s->bus = gst_element_get_bus (s->pipeline);
  watch_bus (s);
  g_object_get (s->rtp, "internal-session", &s->engine, NULL);
  if (!s->engine)
    goto failed;
  g_object_set (s->engine, "internal-ssrc", settings->ssrc, "probation", settings->probation,
                "rtcp-min-interval", settings->rtcp_min_interval, "rtp-profile",
                settings->avpf ? GST_RTP_PROFILE_AVPF : GST_RTP_PROFILE_AVP,
                "update-ntp64-header-ext", FALSE, "bandwidth", settings->bandwidth_bps, NULL);
  if (s->encoded)
    {
      codec = *settings->payload;
      s->jpeg = codec.format == GST_RUNTIME_PAYLOAD_JPEG;
      if (codec.ssrc != settings->ssrc || codec.payload_type != settings->payload_type
          || codec.clock_rate != settings->clock_rate)
        goto failed;
      codec.sending = TRUE;
      send_caps = gst_runtime_payload_caps (&codec);
      codec.sending = FALSE;
      s->rtp_caps = gst_runtime_payload_caps (&codec);
      if (!send_caps || !s->rtp_caps)
        goto failed;
      s->encoder
          = gst_runtime_payload_transform_new (codec.format, TRUE, codec.payload_type, codec.ssrc,
                                               codec.sequence, codec.timestamp, codec.mtu);
      s->decoder
          = gst_runtime_payload_transform_new (codec.format, FALSE, codec.payload_type, codec.ssrc,
                                               codec.sequence, codec.timestamp, codec.mtu);
      if (!s->encoder || !s->decoder)
        goto failed;
      gst_bin_add_many (GST_BIN (s->pipeline), s->encoder, s->decoder, NULL);
    }
  else
    s->rtp_caps = gst_caps_new_simple ("application/x-rtp", "payload", G_TYPE_INT,
                                       (gint)settings->payload_type, "clock-rate", G_TYPE_INT,
                                       (gint)settings->clock_rate, NULL);
  if (settings->negotiated_caps)
    {
      if (!gst_caps_is_fixed (settings->negotiated_caps)
          || !gst_caps_can_intersect (s->rtp_caps, settings->negotiated_caps))
        goto failed;
      GstCaps *selected = gst_caps_intersect (s->rtp_caps, settings->negotiated_caps);
      gst_caps_unref (s->rtp_caps);
      s->rtp_caps = selected;
      /* SETUP can omit mode. A later RECORD cannot change the selected
       * packetization mode or stop our H264 payloader fragmenting a NAL. */
      if (codec.format == GST_RUNTIME_PAYLOAD_H264)
        {
          const GstStructure *format = gst_caps_get_structure (selected, 0);
          s->single_nal = g_strcmp0 (gst_structure_get_string (format, "packetization-mode"), "1") != 0;
        }
    }
  if (settings->feedback & 1)
    gst_caps_set_simple (s->rtp_caps, "rtcp-fb-nack", G_TYPE_BOOLEAN, TRUE, NULL);
  if (settings->feedback & 2)
    gst_caps_set_simple (s->rtp_caps, "rtcp-fb-nack-pli", G_TYPE_BOOLEAN, TRUE, NULL);
  if (settings->feedback & 4)
    gst_caps_set_simple (s->rtp_caps, "rtcp-fb-ccm-fir", G_TYPE_BOOLEAN, TRUE, NULL);
  if (settings->rtx)
    {
      s->rtx_send = gst_element_factory_make ("rtprtxsend", NULL);
      s->rtx_receive = gst_element_factory_make ("rtprtxreceive", NULL);
      if (!s->rtx_send || !s->rtx_receive)
        goto failed;
      gst_bin_add_many (GST_BIN (s->pipeline), s->rtx_send, s->rtx_receive, NULL);
      gchar primary[12], sender[12], receiver[12];
      g_snprintf (primary, sizeof (primary), "%u", settings->payload_type);
      g_snprintf (sender, sizeof (sender), "%u", settings->ssrc);
      g_snprintf (receiver, sizeof (receiver), "%u", s->rtx.peer_ssrc);
      GstStructure *pt = gst_structure_new ("application/x-rtp-pt-map", primary, G_TYPE_UINT,
                                            s->rtx.payload_type, NULL);
      GstStructure *tx = gst_structure_new ("application/x-rtp-ssrc-map", sender, G_TYPE_UINT,
                                            s->rtx.ssrc, NULL);
      GstStructure *rx = gst_structure_new ("application/x-rtp-ssrc-map", receiver, G_TYPE_UINT,
                                            s->rtx.peer_rtx_ssrc, NULL);
      GstStructure *clocks = gst_structure_new ("application/x-rtp-clock-rate-map", primary,
                                                G_TYPE_UINT, settings->clock_rate, NULL);
      g_object_set (s->rtx_send, "payload-type-map", pt, "ssrc-map", tx, "clock-rate-map", clocks,
                    "max-size-packets", s->rtx.cache_packets, "max-size-time", s->rtx.cache_time_ms,
                    NULL);
      g_object_set (s->rtx_receive, "payload-type-map", pt, "ssrc-map", rx, NULL);
      gst_structure_free (pt);
      gst_structure_free (tx);
      gst_structure_free (rx);
      gst_structure_free (clocks);
    }
  if (settings->reorder)
    {
      s->jitter = gst_element_factory_make ("rtpjitterbuffer", NULL);
      if (!s->jitter)
        goto failed;
      gst_bin_add (GST_BIN (s->pipeline), s->jitter);
      s->pressure.notify = wake.notify;
      s->pressure.data = wake.data;
      g_object_set_data (G_OBJECT (s->jitter), "runtime-pressure", &s->pressure);
      g_object_set (s->jitter, "latency", settings->latency_ms, "do-lost", TRUE,
                    "do-retransmission", s->settings.rtx != NULL,
                    "faststart-min-packets", faststart ? 1u : 0u, NULL);
      g_signal_connect (s->jitter, "request-pt-map", G_CALLBACK (pt_map), s);
      if (settings->rtx)
        {
          GstPad *pad = gst_element_get_static_pad (s->jitter, "sink");
          gst_pad_add_probe (pad, GST_PAD_PROBE_TYPE_EVENT_UPSTREAM, bind_feedback_source, s, NULL);
          gst_object_unref (pad);
        }
    }
  g_signal_connect (s->rtp, "request-pt-map", G_CALLBACK (pt_map), s);
  for (int i = 0; i < 3; i++)
    {
      s->source[i] = gst_element_factory_make ("appsrc", NULL);
      s->sink[i] = gst_element_factory_make ("appsink", NULL);
      if (!s->source[i] || !s->sink[i])
        goto failed;
      gst_bin_add_many (GST_BIN (s->pipeline), s->source[i], s->sink[i], NULL);
      GstCaps *caps = i == 2 ? gst_caps_new_empty_simple ("application/x-rtcp")
                             : (i == 0 && send_caps ? gst_caps_ref (send_caps)
                                                    : pt_map (NULL, settings->payload_type, s));
      g_object_set (s->source[i], "caps", caps, "format", GST_FORMAT_TIME, "is-live", TRUE,
                    "do-timestamp", TRUE, "block", FALSE, "max-buffers", (guint64)32, "max-bytes",
                    (guint64)(32 * 65536), "max-time", (guint64)0, "min-percent", 100u, NULL);
      gst_caps_unref (caps);
      g_object_set (s->sink[i], "sync", FALSE, "async", FALSE, "max-buffers", 32u, "drop", FALSE,
                    "wait-on-eos", FALSE, "enable-last-sample", FALSE, NULL);
      GstAppSrcCallbacks source_callbacks = { .need_data = need_data };
      GstAppSinkCallbacks sink_callbacks = { .eos = eos, .new_sample = new_sample };
      s->callbacks += 2;
      gst_app_src_set_callbacks (GST_APP_SRC (s->source[i]), &source_callbacks, s, callback_released);
      gst_app_sink_set_callbacks (GST_APP_SINK (s->sink[i]), &sink_callbacks, s, callback_released);
    }
  GstPad *send_sink = gst_element_get_static_pad (s->sink[0], "sink");
  gst_pad_add_probe (send_sink, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM,
                     drop_twcc_advisory, NULL, NULL);
  gst_object_unref (send_sink);
  if (settings->negotiated_caps)
    gst_app_sink_set_caps (GST_APP_SINK (s->sink[0]), settings->negotiated_caps);
  if (s->encoded)
    {
      g_object_set (s->source[0], "do-timestamp", FALSE, "max-buffers", (guint64)8, "max-bytes",
                    (guint64)(16 * 1024 * 1024), NULL);
      gst_app_sink_set_max_buffers (GST_APP_SINK (s->sink[1]), 8);
      gst_app_sink_set_max_bytes (GST_APP_SINK (s->sink[1]), 16 * 1024 * 1024);
      GstCaps *output = gst_runtime_payload_output_caps (codec.format);
      if (output)
        {
          gst_app_sink_set_caps (GST_APP_SINK (s->sink[1]), output);
          gst_caps_unref (output);
        }
      if (!gst_element_link (s->source[0], s->encoder)
          || !gst_element_link (s->decoder, s->sink[1]))
        goto failed;
    }
  if (s->rtx_send && !gst_element_link (s->encoder ? s->encoder : s->source[0], s->rtx_send))
    goto failed;
  if (s->rtx_receive
      && !gst_element_link (s->rtx_receive,
                            s->jitter ? s->jitter : (s->decoder ? s->decoder : s->sink[1])))
    goto failed;
  if (s->jitter && !gst_element_link (s->jitter, s->decoder ? s->decoder : s->sink[1]))
    goto failed;
  if (!link_input (s, 0, "send_rtp_sink") || !link_input (s, 1, "recv_rtp_sink")
      || !link_input (s, 2, "recv_rtcp_sink") || !link_output (s, 0, "send_rtp_src", FALSE)
      || !link_output (s, 1, "recv_rtp_src", FALSE)
      || (settings->reports && !link_output (s, 2, "send_rtcp_src", TRUE)))
    goto failed;
  if (s->jitter)
    {
      GstPad *out = gst_element_get_static_pad (s->rtp, "sync_src");
      GstPad *in = gst_element_request_pad_simple (s->jitter, "sink_rtcp");
      gboolean linked = out && in && gst_pad_link (out, in) == GST_PAD_LINK_OK;
      if (out)
        gst_object_unref (out);
      if (in)
        gst_object_unref (in);
      if (!linked)
        goto failed;
    }
#ifdef GST_RUNTIME_RTP_TEST_HOOKS
  if (test_before_playing)
    test_before_playing (s->pipeline);
#endif
  if (gst_element_set_state (s->pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
    goto failed;
  gst_clear_caps (&send_caps);
  return s;
failed:
  gst_clear_caps (&send_caps);
  gst_runtime_rtp_session_free (s);
  return NULL;
}
GstRuntimeRtpSession *
gst_runtime_rtp_session_new (const GstRuntimeRtpSettings *settings,
                             const GstRuntimeDiagnosticSink *sink, GstRuntimeNotify wake)
{
  return new_session (settings, sink, wake, FALSE);
}
GstRuntimeRtpSession *
gst_runtime_rtp_session_new_with_test_faststart (const GstRuntimeRtpSettings *settings,
                                                 const GstRuntimeDiagnosticSink *sink,
                                                 GstRuntimeNotify wake)
{
  return new_session (settings, sink, wake, TRUE);
}

int
gst_runtime_rtp_session_try_write (GstRuntimeRtpSession *s, int port, const guint8 *data,
                                   gsize length)
{
  if (!s || port < 0 || port > 2 || !data || !length || length > 65535 || (port == 0 && s->encoded))
    return GST_FLOW_ERROR;
  if (g_atomic_int_get (&s->stopped))
    return GST_FLOW_FLUSHING;
  GstBuffer *buffer = gst_buffer_new_allocate (NULL, length, NULL);
  gst_buffer_fill (buffer, 0, data, length);
  gboolean valid;
  if (port == 2)
    valid = gst_rtcp_buffer_validate (buffer);
  else
    {
      GstRTPBuffer rtp = GST_RTP_BUFFER_INIT;
      valid = gst_rtp_buffer_map (buffer, GST_MAP_READ, &rtp);
      if (valid)
        {
          guint pt = gst_rtp_buffer_get_payload_type (&rtp);
          guint32 ssrc = gst_rtp_buffer_get_ssrc (&rtp);
          valid = pt == s->settings.payload_type && (port != 0 || ssrc == s->settings.ssrc);
          if (port == 1 && s->settings.rtx)
            valid = (pt == s->settings.payload_type && ssrc == s->rtx.peer_ssrc)
                    || (pt == s->rtx.payload_type && ssrc == s->rtx.peer_rtx_ssrc);
          gst_rtp_buffer_unmap (&rtp);
        }
    }
  if (!valid)
    {
      gst_buffer_unref (buffer);
      return GST_FLOW_ERROR;
    }
  g_mutex_lock (&s->writers[port]);
  int result;
  if (gst_app_src_get_current_level_buffers (GST_APP_SRC (s->source[port])) >= 32)
    {
      gst_buffer_unref (buffer);
      result = 1;
    }
  else
    result = gst_app_src_push_buffer (GST_APP_SRC (s->source[port]), buffer);
  g_mutex_unlock (&s->writers[port]);
  return result;
}
int
gst_runtime_rtp_session_try_write_frame (GstRuntimeRtpSession *s, const guint8 *data, gsize length,
                                         guint64 pts, guint64 duration)
{
  return gst_runtime_rtp_session_write_timed (s, data, length, pts, duration, FALSE, NULL);
}

int
gst_runtime_rtp_session_write_timed (GstRuntimeRtpSession *s, const guint8 *data, gsize length,
                                     guint64 pts, guint64 duration, gboolean anchored,
                                     guint64 *origin)
{
  if (!s || !s->encoded || !data || !length || length > 16 * 1024 * 1024
      || pts == GST_CLOCK_TIME_NONE)
    return GST_FLOW_ERROR;
  if (g_atomic_int_get (&s->stopped))
    return GST_FLOW_FLUSHING;
  if (s->single_nal)
    return GST_FLOW_CUSTOM_ERROR_2;
  g_mutex_lock (&s->writers[0]);
  GstAppSrc *source = GST_APP_SRC (s->source[0]);
  int result;
  if (gst_app_src_get_current_level_buffers (source) >= 8
      || gst_app_src_get_current_level_bytes (source) > 16 * 1024 * 1024 - length)
    result = 1;
  else
    {
      GstBuffer *buffer = gst_buffer_new_memdup (data, length);
      if (s->jpeg && (result = gst_runtime_jpeg_validate (buffer)) != GST_FLOW_OK)
        {
          gst_buffer_unref (buffer);
          g_mutex_unlock (&s->writers[0]);
          return result;
        }
      /* Install once, before the streaming thread can observe the packet.
       * Unsigned subtraction retains large PTS across a wrapped origin. */
      if (origin && !g_object_get_data (s->engine, "runtime-frame-timeline"))
        {
          RTPFrameTimeline *timeline = g_new (RTPFrameTimeline, 1);
          timeline->ssrc = s->settings.ssrc;
          if (!anchored)
            *origin = (guint64)g_get_real_time () * GST_USECOND
                      + GST_RTP_NTP_UNIX_OFFSET * GST_SECOND - pts;
          timeline->origin = *origin;
          g_object_set_data_full (s->engine, "runtime-frame-timeline", timeline, g_free);
        }
      GST_BUFFER_PTS (buffer) = pts;
      GST_BUFFER_DURATION (buffer) = duration;
      result = gst_app_src_push_buffer (source, buffer);
    }
  g_mutex_unlock (&s->writers[0]);
  return result;
}
int
gst_runtime_rtp_session_end_input (GstRuntimeRtpSession *s, int port)
{
  if (!s || port < 0 || port > 2)
    return GST_FLOW_ERROR;
  if (g_atomic_int_get (&s->stopped))
    return GST_FLOW_FLUSHING;
  g_mutex_lock (&s->writers[port]);
  /* appsrc queues EOS behind the buffers it already accepted. */
  GstFlowReturn result = gst_app_src_end_of_stream (GST_APP_SRC (s->source[port]));
  g_mutex_unlock (&s->writers[port]);
  return result;
}
gboolean
gst_runtime_rtp_session_output_ended (GstRuntimeRtpSession *s, int port)
{
  if (!s || port < 0 || port > 2 || (port == 2 && !s->settings.reports))
    return FALSE;
  /* True only once EOS reached the sink and every sample before it was pulled. */
  return gst_app_sink_is_eos (GST_APP_SINK (s->sink[port]));
}
int
gst_runtime_rtp_session_write (GstRuntimeRtpSession *s, int port, const guint8 *data, gsize length)
{
  int result;
  while ((result = gst_runtime_rtp_session_try_write (s, port, data, length)) == 1)
    g_usleep (1000);
  return result;
}
int
gst_runtime_rtp_session_pull (GstRuntimeRtpSession *s, int port, guint64 timeout,
                              GstRuntimePayloadFrame **out)
{
  if (!out)
    return GST_FLOW_ERROR;
  *out = NULL;
  if (!s || port < 0 || port > 2 || (port == 2 && !s->settings.reports))
    return GST_FLOW_ERROR;
  GstSample *sample = gst_app_sink_try_pull_sample (GST_APP_SINK (s->sink[port]), timeout);
  if (!sample)
    {
      gboolean has_error;
      g_mutex_lock (&s->stop_mutex);
      if (g_atomic_int_get (&s->stopped))
        {
          g_mutex_unlock (&s->stop_mutex);
          return GST_FLOW_FLUSHING;
        }
      has_error = s->pending_errors != 0 && !s->first_error_offered;
      if (has_error)
        {
          offer_first_error (s);
          s->pending_errors--;
        }
      g_mutex_unlock (&s->stop_mutex);
      if (has_error)
        {
          gst_runtime_rtp_session_stop (s);
          return GST_FLOW_CUSTOM_ERROR;
        }
      return g_atomic_int_get (&s->stopped) ? GST_FLOW_FLUSHING : 1;
    }
  *out = gst_runtime_payload_frame_take (sample);
  return *out ? 0 : GST_FLOW_ERROR;
}
int
gst_runtime_rtp_session_read (GstRuntimeRtpSession *s, int port, guint8 *data, gsize capacity,
                              gsize *length, guint64 timeout)
{
  if (!data || !length)
    return GST_FLOW_ERROR;
  *length = 0;
  GstRuntimePayloadFrame *frame = NULL;
  int result = gst_runtime_rtp_session_pull (s, port, timeout, &frame);
  if (result)
    return result;
  GstRuntimePayloadFrameView view;
  gst_runtime_payload_frame_view (frame, &view);
  if (view.length > capacity)
    result = GST_FLOW_ERROR;
  else
    {
      memcpy (data, view.data, view.length);
      *length = view.length;
    }
  gst_runtime_payload_frame_free (frame);
  return result;
}
gboolean
gst_runtime_rtp_session_report (GstRuntimeRtpSession *s, guint64 max_delay)
{
  gboolean scheduled = FALSE;
  if (s && s->settings.reports && !g_atomic_int_get (&s->stopped))
    g_signal_emit_by_name (s->engine, "send-rtcp-full", max_delay, &scheduled);
  return scheduled;
}
int
gst_runtime_rtp_session_feedback (GstRuntimeRtpSession *s, guint32 kind, guint32 ssrc,
                                  guint16 sequence, guint64 max_delay)
{
  if (!s || g_atomic_int_get (&s->stopped) || !s->settings.reports
      || (kind != 1 && kind != 2 && kind != 4) || !(s->settings.feedback & kind)
      || (kind != 1 && (sequence || max_delay)) || max_delay == GST_CLOCK_TIME_NONE
      || (s->settings.rtx && ssrc != s->rtx.peer_ssrc))
    return GST_FLOW_ERROR;
  if (kind == 1)
    return rtp_session_request_nack ((RTPSession *)s->engine, ssrc, sequence, max_delay);
  return rtp_session_request_key_unit ((RTPSession *)s->engine, ssrc, kind == 4, -1);
}
static int visit_statistic (const gchar *name, const GValue *value,
                            GstRuntimeStatisticVisitor visitor, gpointer user_data);
/* 1 when the visitor stops the walk. */
static int
emit_statistic (const GstRuntimeStatistic *statistic, GstRuntimeStatisticVisitor visitor,
                gpointer user_data)
{
  return visitor (statistic, user_data) ? 1 : 0;
}
static int
visit_statistics_structure (const gchar *name, const GstStructure *structure,
                            GstRuntimeStatisticVisitor visitor, gpointer user_data)
{
  GstRuntimeStatistic open = { GST_RUNTIME_STATISTIC_STRUCTURE, name };
  GstRuntimeStatistic end = { GST_RUNTIME_STATISTIC_END };
  open.text = gst_structure_get_name (structure);
  int result = emit_statistic (&open, visitor, user_data);
  /* In the structure's own field order. */
  for (guint i = 0, n = gst_structure_n_fields (structure); !result && i < n; i++)
    {
      const gchar *field = gst_structure_nth_field_name (structure, i);
      result = visit_statistic (field, gst_structure_get_value (structure, field), visitor,
                                user_data);
    }
  return result ? result : emit_statistic (&end, visitor, user_data);
}
static int
visit_statistics_list (const gchar *name, const GValue *value,
                       GstRuntimeStatisticVisitor visitor, gpointer user_data)
{
  GstRuntimeStatistic open = { GST_RUNTIME_STATISTIC_LIST, name };
  GstRuntimeStatistic end = { GST_RUNTIME_STATISTIC_END };
  int result = emit_statistic (&open, visitor, user_data);
  if (G_VALUE_TYPE (value) == G_TYPE_VALUE_ARRAY)
    {
      GValueArray *array = g_value_get_boxed (value);
      for (guint i = 0; !result && array && i < array->n_values; i++)
        result = visit_statistic (NULL, g_value_array_get_nth (array, i), visitor, user_data);
    }
  else if (GST_VALUE_HOLDS_LIST (value))
    for (guint i = 0, n = gst_value_list_get_size (value); !result && i < n; i++)
      result = visit_statistic (NULL, gst_value_list_get_value (value, i), visitor, user_data);
  else
    for (guint i = 0, n = gst_value_array_get_size (value); !result && i < n; i++)
      result = visit_statistic (NULL, gst_value_array_get_value (value, i), visitor, user_data);
  return result ? result : emit_statistic (&end, visitor, user_data);
}
static int
visit_statistic (const gchar *name, const GValue *value, GstRuntimeStatisticVisitor visitor,
                 gpointer user_data)
{
  GstRuntimeStatistic statistic = { 0, name };
  GType type = G_VALUE_TYPE (value);
  if (type == GST_TYPE_STRUCTURE && gst_value_get_structure (value))
    return visit_statistics_structure (name, gst_value_get_structure (value), visitor, user_data);
  if (type == G_TYPE_VALUE_ARRAY || GST_VALUE_HOLDS_LIST (value) || GST_VALUE_HOLDS_ARRAY (value))
    return visit_statistics_list (name, value, visitor, user_data);
  if (type == G_TYPE_INT)
    {
      statistic.kind = GST_RUNTIME_STATISTIC_INT;
      statistic.integer = g_value_get_int (value);
    }
  else if (type == G_TYPE_UINT)
    {
      statistic.kind = GST_RUNTIME_STATISTIC_UINT;
      statistic.unsigned_integer = g_value_get_uint (value);
    }
  else if (type == G_TYPE_INT64)
    {
      statistic.kind = GST_RUNTIME_STATISTIC_INT64;
      statistic.integer = g_value_get_int64 (value);
    }
  else if (type == G_TYPE_UINT64)
    {
      statistic.kind = GST_RUNTIME_STATISTIC_UINT64;
      statistic.unsigned_integer = g_value_get_uint64 (value);
    }
  else if (type == G_TYPE_DOUBLE)
    {
      statistic.kind = GST_RUNTIME_STATISTIC_DOUBLE;
      statistic.number = g_value_get_double (value);
    }
  else if (type == G_TYPE_BOOLEAN)
    {
      statistic.kind = GST_RUNTIME_STATISTIC_BOOLEAN;
      statistic.boolean = g_value_get_boolean (value);
    }
  else if (type == G_TYPE_STRING && g_value_get_string (value))
    {
      statistic.kind = GST_RUNTIME_STATISTIC_STRING;
      statistic.text = g_value_get_string (value);
    }
  else
    /* A value no kind names is refused rather than dropped or written as text. */
    return GST_FLOW_ERROR;
  return emit_statistic (&statistic, visitor, user_data);
}
gboolean
gst_runtime_rtp_session_pressure (GstRuntimeRtpSession *s, RtpPressure *out)
{
  RtpPressureQueue *q = &s->pressure;
  g_mutex_lock (&q->lock);
  gboolean available = q->count > 0;
  if (available)
    {
      *out = q->pending[q->head];
      q->head = (q->head + 1) % G_N_ELEMENTS (q->pending);
      q->count--;
    }
  g_mutex_unlock (&q->lock);
  return available;
}
int
gst_runtime_rtp_session_statistics (GstRuntimeRtpSession *s, GstRuntimeStatisticVisitor visitor,
                                    gpointer user_data)
{
  GstStructure *stats = NULL;
  if (!s || !s->engine || !visitor)
    return GST_FLOW_ERROR;
  g_object_get (s->rtp, "stats", &stats, NULL);
  if (!stats)
    return GST_FLOW_ERROR;
  if (s->rtx_send)
    {
      guint requests, sent, received;
      g_object_get (s->rtx_send, "num-rtx-requests", &requests, "num-rtx-packets", &sent, NULL);
      g_object_get (s->rtx_receive, "num-rtx-packets", &received, NULL);
      gst_structure_set (stats, "rtx-requests", G_TYPE_UINT, requests, "rtx-sent", G_TYPE_UINT,
                         sent, "rtx-received", G_TYPE_UINT, received, NULL);
    }
  int result = visit_statistics_structure (NULL, stats, visitor, user_data);
  gst_structure_free (stats);
  return result;
}
static GstBusSyncReply
retain_error (GstBus *bus, GstMessage *message, gpointer data)
{
  GstRuntimeRtpSession *s = data;
  if (GST_MESSAGE_TYPE (message) != GST_MESSAGE_ERROR)
    {
      /* There is no asynchronous bus consumer. In particular, SDES and NULL
       * state messages must not retain their sources in the bus queue. */
      gst_message_unref (message);
      return GST_BUS_DROP;
    }
#ifdef GST_RUNTIME_RTP_TEST_HOOKS
  if (test_handler_entered)
    test_handler_entered (message);
#endif
  g_mutex_lock (&s->stop_mutex);
  if (!s->first_error_domain)
    {
      GError *error = NULL;
      gst_message_parse_error (message, &error, NULL);
      s->first_error_domain = error->domain;
      s->first_error_code = error->code;
      g_error_free (error);
    }
  if (g_atomic_int_get (&s->stopped))
    {
      if (s->stop_outcome.bus_errors < G_MAXSIZE)
        s->stop_outcome.bus_errors++;
      offer_first_error (s);
    }
  else if (s->pending_errors < G_MAXSIZE)
    s->pending_errors++;
  g_mutex_unlock (&s->stop_mutex);
  gst_message_unref (message);
  /* The predicate is committed before the wake; PASS would enqueue only
   * after this callback returned and could lose the only notification. */
  gst_runtime_notify (&s->wake);
  return GST_BUS_DROP;
}
static void
stop_handler_released (gpointer data)
{
  GstRuntimeRtpSession *s = data;
  g_mutex_lock (&s->stop_mutex);
  s->stop_handler_released = TRUE;
  g_cond_broadcast (&s->stop_done);
  g_mutex_unlock (&s->stop_mutex);
}
void
gst_runtime_rtp_session_stop (GstRuntimeRtpSession *s)
{
  if (!s)
    return;
  g_mutex_lock (&s->stop_mutex);
  if (!g_atomic_int_compare_and_exchange (&s->stopped, FALSE, TRUE))
    {
      g_mutex_unlock (&s->stop_mutex);
      return;
    }
  if (s->pipeline)
    {
      /* READY -> NULL otherwise discards the queued errors before the owner
       * can read them. The private pipeline is never restarted after stop. */
      gst_pipeline_set_auto_flush_bus (GST_PIPELINE (s->pipeline), FALSE);
      offer_first_error (s);
      s->stop_outcome.bus_errors = s->pending_errors;
      s->pending_errors = 0;
    }
  g_mutex_unlock (&s->stop_mutex);
  gst_runtime_notify (&s->wake);
  if (s->pipeline)
    {
      if (s->rtx_send)
        gst_element_send_event (s->rtx_send, gst_event_new_flush_start ());
      s->stop_outcome.state_change = gst_element_set_state (s->pipeline, GST_STATE_NULL);
    }
  if (s->bus)
    gst_bus_set_sync_handler (s->bus, NULL, NULL, NULL);
  for (int i = 0; i < 3; i++)
    {
      GstAppSrcCallbacks source_callbacks = {0};
      GstAppSinkCallbacks sink_callbacks = {0};
      if (s->source[i]) gst_app_src_set_callbacks (GST_APP_SRC (s->source[i]), &source_callbacks, NULL, NULL);
      if (s->sink[i]) gst_app_sink_set_callbacks (GST_APP_SINK (s->sink[i]), &sink_callbacks, NULL, NULL);
    }
  g_mutex_lock (&s->stop_mutex);
  if (s->bus)
    {
      /* GStreamer's sync handler owns references across in-flight posts.
       * Its destroy notification means every captured error has been read. */
      while (!s->stop_handler_released)
        {
#ifdef GST_RUNTIME_RTP_TEST_HOOKS
          if (test_release_waiting)
            test_release_waiting ();
#endif
          g_cond_wait (&s->stop_done, &s->stop_mutex);
        }

    }
  while (s->callbacks)
    g_cond_wait (&s->stop_done, &s->stop_mutex);
  /* All callback tables and the bus handler have released their references. */
  gst_runtime_notify_clear (&s->wake);
  s->stop_complete = TRUE;
#ifdef GST_RUNTIME_RTP_TEST_HOOKS
  if (test_stop_completed)
    test_stop_completed ();
#endif
  g_cond_broadcast (&s->stop_done);
  g_mutex_unlock (&s->stop_mutex);
}
int
gst_runtime_rtp_session_close (GstRuntimeRtpSession *s, GstRuntimeRtpStopOutcome *outcome)
{
  if (!s || !outcome)
    return GST_FLOW_ERROR;
  gst_runtime_rtp_session_stop (s);
  g_mutex_lock (&s->stop_mutex);
  while (!s->stop_complete)
    g_cond_wait (&s->stop_done, &s->stop_mutex);
  if (s->stop_taken)
    {
      g_mutex_unlock (&s->stop_mutex);
      return GST_FLOW_ERROR;
    }
  *outcome = s->stop_outcome;
  s->stop_taken = TRUE;
  g_mutex_unlock (&s->stop_mutex);
  return 0;
}
void
gst_runtime_rtp_session_free (GstRuntimeRtpSession *s)
{
  if (!s)
    return;
  gst_runtime_rtp_session_stop (s);
  for (int i = 0; i < 3; i++)
    {
      if (s->source[i] && !GST_OBJECT_PARENT (s->source[i]))
        gst_object_unref (s->source[i]);
      if (s->sink[i] && !GST_OBJECT_PARENT (s->sink[i]))
        gst_object_unref (s->sink[i]);
    }
  if (s->rtp && !GST_OBJECT_PARENT (s->rtp))
    gst_object_unref (s->rtp);
  if (s->rtx_send && !GST_OBJECT_PARENT (s->rtx_send))
    gst_object_unref (s->rtx_send);
  if (s->rtx_receive && !GST_OBJECT_PARENT (s->rtx_receive))
    gst_object_unref (s->rtx_receive);
  if (s->encoder && !GST_OBJECT_PARENT (s->encoder))
    gst_object_unref (s->encoder);
  if (s->decoder && !GST_OBJECT_PARENT (s->decoder))
    gst_object_unref (s->decoder);
  if (s->jitter && !GST_OBJECT_PARENT (s->jitter))
    gst_object_unref (s->jitter);
  gst_clear_caps (&s->rtp_caps);
  gst_clear_object (&s->engine);
  gst_clear_object (&s->bus);
  gst_clear_object (&s->pipeline);
  for (int i = 0; i < 3; i++)
    g_mutex_clear (&s->writers[i]);
  g_mutex_clear (&s->pressure.lock);
  g_mutex_clear (&s->stop_mutex);
  g_cond_clear (&s->stop_done);
  g_free (s);
}

gboolean
gst_runtime_rtp_session_is_avpf (GstRuntimeRtpSession *session)
{
  GstRTPProfile profile;
  g_object_get (session->engine, "rtp-profile", &profile, NULL);
  return profile == GST_RTP_PROFILE_AVPF;
}
