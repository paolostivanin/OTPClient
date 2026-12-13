#pragma once

#include <glib.h>
#include <gio/gio.h>

G_BEGIN_DECLS

void   webcam_scan_qrcode_async  (GCancellable        *cancellable,
                                  GAsyncReadyCallback  callback,
                                  gpointer             user_data);

gchar *webcam_scan_qrcode_finish (GAsyncResult        *result,
                                  GError             **err);

#ifdef OTPCLIENT_TESTING
#include <gst/gst.h>
gchar *webcam_scan_stream (GstElement *source, GCancellable *cancellable,
                           gint64 timeout_us, GError **error);
#endif

G_END_DECLS
