#pragma once
#include <glib.h>

typedef struct {
  guint32 previous, next, have_previous, have_next;
  guint32 first, missing, latency_ms, queued, bytes, retries, omitted;
} RtpPressure;

typedef struct {
  GMutex lock;
  RtpPressure pending[32];
  guint head, count;
  void (*notify) (gpointer);
  gpointer data;
} RtpPressureQueue;

static inline void
rtp_pressure_push (RtpPressureQueue *queue, RtpPressure fact)
{
  g_mutex_lock (&queue->lock);
  guint n = G_N_ELEMENTS (queue->pending);
  if (queue->count == n) {
    queue->head = (queue->head + 1) % n;
    queue->count--;
    RtpPressure *next = &queue->pending[queue->head];
    guint skipped = queue->pending[(queue->head + n - 1) % n].omitted;
    next->omitted = skipped == G_MAXUINT ? skipped : skipped + 1;
  }
  queue->pending[(queue->head + queue->count++) % n] = fact;
  g_mutex_unlock (&queue->lock);
  queue->notify (queue->data);
}
