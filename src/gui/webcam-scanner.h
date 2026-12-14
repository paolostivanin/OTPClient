#pragma once

#include <gdk/gdk.h>
#include <gio/gio.h>

G_BEGIN_DECLS

/* The newest camera frame for the scan window, mirrored and at most 960x720.
 * The scan replaces it as frames arrive and the window takes it on its own
 * schedule, so frames never queue up. Frames show the code being scanned,
 * so their pixels are wiped when the texture is freed. */
typedef struct _WebcamPreview WebcamPreview;

WebcamPreview *webcam_preview_new        (void);
WebcamPreview *webcam_preview_ref        (WebcamPreview *preview);
void           webcam_preview_unref      (WebcamPreview *preview);
GdkTexture    *webcam_preview_take_frame (WebcamPreview *preview);

G_DEFINE_AUTOPTR_CLEANUP_FUNC (WebcamPreview, webcam_preview_unref)

/* preview may be NULL. */
void   webcam_scan_qrcode_async  (WebcamPreview       *preview,
                                  GCancellable        *cancellable,
                                  GAsyncReadyCallback  callback,
                                  gpointer             user_data);

gchar *webcam_scan_qrcode_finish (GAsyncResult        *result,
                                  GError             **err);

#ifdef OTPCLIENT_TESTING
#include <gst/gst.h>
gchar *webcam_scan_stream (GstElement *source, WebcamPreview *preview,
                           GCancellable *cancellable, gint64 timeout_us,
                           GError **error);
#endif

G_END_DECLS
