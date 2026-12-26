#ifndef GST_RUNTIME_PAYLOAD_API_H
#define GST_RUNTIME_PAYLOAD_API_H
#include "gstruntimepayload.h"
G_BEGIN_DECLS
GST_API gboolean gst_runtime_jpeg_validate (GstBuffer *buffer);
typedef struct
{
  int format, sending;
  guint32 payload_type, ssrc, sequence, timestamp, mtu;
  guint32 clock_rate, channels, width, height;
  const guint8 *codec_data;
  gsize codec_data_length;
  const gchar *h264_parameter_sets, *h265_vps, *h265_sps, *h265_pps;
} GstRuntimePayloadSettings;
typedef struct _GstRuntimePayloadFrame GstRuntimePayloadFrame;
typedef struct
{
  const guint8 *data;
  gsize length;
  guint64 pts, duration;
} GstRuntimePayloadFrameView;
GST_API
GstCaps *gst_runtime_payload_caps (const GstRuntimePayloadSettings *settings);
/* Takes ownership of sample, including on failure. */
GST_API
GstRuntimePayloadFrame *gst_runtime_payload_frame_take (GstSample *sample);
GST_API
void gst_runtime_payload_frame_view (GstRuntimePayloadFrame *frame,
                                     GstRuntimePayloadFrameView *view);
GST_API
void gst_runtime_payload_frame_free (GstRuntimePayloadFrame *frame);
G_END_DECLS
#endif
