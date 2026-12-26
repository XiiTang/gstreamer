#ifndef RUNTIME_TEST_PRESSURE_H
#define RUNTIME_TEST_PRESSURE_H
#include "gstruntimertpsession.h"

typedef struct
{
  GstRuntimeRtpSession *session;
  int port;
  const guint8 *packet;
  gsize length;
  GAsyncQueue *full;
} PressureWriter;

static gpointer
write_until_stop (gpointer data)
{
  PressureWriter *w = data;
  int result;
  do
    result = gst_runtime_rtp_session_try_write (w->session, w->port, w->packet, w->length);
  while (result == 0);
  g_assert_cmpint (result, ==, 1);
  g_async_queue_push (w->full, w);
  /* If the streaming thread has since freed space, keep writing. Stop
   * must release this producer even while its output remains unread. */
  do
    result = gst_runtime_rtp_session_write (w->session, w->port, w->packet, w->length);
  while (result == 0);
  g_assert_cmpint (result, ==, GST_FLOW_FLUSHING);
  return NULL;
}

static void
stop_under_pressure (GstRuntimeRtpSession *session, int port, const guint8 *packet, gsize length)
{
  PressureWriter writer = { session, port, packet, length, g_async_queue_new () };
  GThread *thread = g_thread_new ("pressure-writer", write_until_stop, &writer);
  g_assert_true (g_async_queue_timeout_pop (writer.full, 60 * G_USEC_PER_SEC) == &writer);
  gst_runtime_rtp_session_stop (session);
  g_thread_join (thread);
  g_async_queue_unref (writer.full);
}
#endif
