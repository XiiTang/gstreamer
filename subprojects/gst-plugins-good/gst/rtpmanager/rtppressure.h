#pragma once
#include <glib.h>

typedef struct {
  guint32 ssrc, first, missing, latency_ms, queued, bytes, retries, omitted;
} RtpPressure;

typedef struct {
  GMutex lock;
  RtpPressure pending[32];
  guint head, count;
  void (*notify) (gpointer);
  gpointer data;
} RtpPressureQueue;
