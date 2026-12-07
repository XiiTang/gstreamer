/* Private bounded RTP codec materialization facts. */
#ifndef GST_RTP_BOUNDLESS_LIMITS_H
#define GST_RTP_BOUNDLESS_LIMITS_H
#include <gst/gst.h>

#define GST_RTP_MATERIALIZATION_MAX (16u * 1024u * 1024u)

static inline void
gst_rtp_materialization_limit (GstElement * element)
{
  gst_element_message_full (element, GST_MESSAGE_ERROR,
      g_quark_from_static_string ("gst-runtime-rtp-limit"), 1,
      g_strdup ("RTP codec materialization exceeds its native limit"), NULL,
      __FILE__, G_STRFUNC, __LINE__);
}

static inline gboolean
gst_rtp_parameter_fits (GstElement * element, GPtrArray ** arrays, guint n_arrays,
    GstBuffer * nal, GstBuffer * replaced)
{
  gsize held;
  gst_buffer_get_sizes (nal, NULL, &held);
  if (held > GST_RTP_MATERIALIZATION_MAX)
    goto refuse;
  for (guint i = 0; i < n_arrays; i++) {
    for (guint j = 0; j < arrays[i]->len; j++) {
      GstBuffer *entry = g_ptr_array_index (arrays[i], j);
      gsize bytes;
      if (entry == replaced)
        continue;
      gst_buffer_get_sizes (entry, NULL, &bytes);
      if (bytes > GST_RTP_MATERIALIZATION_MAX - held)
        goto refuse;
      held += bytes;
    }
  }
  return TRUE;

refuse:
  gst_rtp_materialization_limit (element);
  return FALSE;
}
#endif
