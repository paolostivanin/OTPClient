#include <gst/app/gstappsrc.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include "qrcode-parser.h"
#include <string.h>
#include "webcam-scanner.h"

#ifdef IS_FLATPAK
static GstPadProbeReturn
check_camera_event (GstPad *pad, GstPadProbeInfo *info, gpointer data G_GNUC_UNUSED)
{
    /* A running pipewiresrc would disconnect on this event. */
    if (gst_pad_is_active (pad))
        g_assert_cmpint (GST_EVENT_TYPE (GST_PAD_PROBE_INFO_EVENT (info)), !=, GST_EVENT_RECONFIGURE);
    return GST_PAD_PROBE_OK;
}
#endif

/* Odd width ensures the converted GRAY8 frame has padding. */
static void
test_frame (gconstpointer data)
{
    gboolean jpeg = GPOINTER_TO_INT (data);
    const gchar *payload = jpeg ? "otpauth-migration://offline?data=AB%2FC%2BD%3D"
                                : "otpauth://totp/test?secret=JBSWY3DPEHPK3PXP";
    g_autoptr (GdkTexture) qr = qrcode_generate_texture (payload);
    g_assert_nonnull (qr);
    gint size = gdk_texture_get_width (qr) + 1;
    gsize stride = GST_ROUND_UP_4 (size * 3);
    GstBuffer *buffer = gst_buffer_new_allocate (NULL, size * stride, NULL);
    GstMapInfo map;
    g_assert_true (gst_buffer_map (buffer, &map, GST_MAP_WRITE));
    memset (map.data, 255, map.size);
    g_autoptr (GdkTextureDownloader) downloader = gdk_texture_downloader_new (qr);
    gdk_texture_downloader_set_format (downloader, GDK_MEMORY_R8G8B8);
    gdk_texture_downloader_download_into (downloader, map.data, stride);
    gchar *encoded = NULL;
    gsize length = 0;
    if (jpeg) {
        g_autoptr (GdkPixbuf) pixels = gdk_pixbuf_new_from_data (
            map.data, GDK_COLORSPACE_RGB, FALSE, 8, size, size, stride, NULL, NULL);
        gdk_pixbuf_save_to_buffer (pixels, &encoded, &length, "jpeg", NULL, "quality", "90", NULL);
    }
    gst_buffer_unmap (buffer, &map);
    if (jpeg) {
        gst_buffer_unref (buffer);
        if (encoded == NULL) {
            g_test_skip ("gdk-pixbuf JPEG writer unavailable");
            return;
        }
        buffer = gst_buffer_new_wrapped (encoded, length);
    }

    GstElement *source = gst_element_factory_make ("appsrc", NULL);
    g_assert_nonnull (source);
#ifdef IS_FLATPAK
    g_autoptr (GstPad) pad = gst_element_get_static_pad (source, "src");
    gst_pad_add_probe (pad, GST_PAD_PROBE_TYPE_EVENT_UPSTREAM, check_camera_event, NULL, NULL);
#endif
    g_object_set (source, "format", GST_FORMAT_TIME, "is-live", TRUE, "do-timestamp", TRUE, NULL);
    g_autoptr (GstCaps) caps = gst_caps_new_simple (jpeg ? "image/jpeg" : "video/x-raw",
        "width", G_TYPE_INT, size, "height", G_TYPE_INT, size,
        "framerate", GST_TYPE_FRACTION, 1, 1, NULL);
    if (!jpeg)
        gst_caps_set_simple (caps, "format", G_TYPE_STRING, "RGB", NULL);
    gst_app_src_set_caps (GST_APP_SRC (source), caps);
    g_assert_cmpint (gst_app_src_push_buffer (GST_APP_SRC (source), buffer), ==, GST_FLOW_OK);
    gst_app_src_end_of_stream (GST_APP_SRC (source));
    g_autoptr (GError) error = NULL;
    g_autofree gchar *result = webcam_scan_stream (source, NULL, 5 * G_USEC_PER_SEC, &error);
    g_assert_no_error (error);
    g_assert_cmpstr (result, ==, payload);
}

static void
test_timeout (void)
{
    GstElement *source = gst_element_factory_make ("videotestsrc", NULL);
    g_assert_nonnull (source);
    g_object_set (source, "is-live", TRUE, NULL);
    g_autoptr (GError) error = NULL;
    g_assert_null (webcam_scan_stream (source, NULL, 250 * 1000, &error));
    g_assert_error (error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT);
}

static void
cancel_on_capture (GstAppSrc *source G_GNUC_UNUSED, guint length G_GNUC_UNUSED,
                   GCancellable *cancel)
{
    g_cancellable_cancel (cancel);
}

static void
test_cancel (void)
{
    GstElement *source = gst_element_factory_make ("appsrc", NULL);
    g_assert_nonnull (source);
    g_autoptr (GCancellable) cancel = g_cancellable_new ();
    g_signal_connect (source, "need-data", G_CALLBACK (cancel_on_capture), cancel);
    g_autoptr (GError) error = NULL;
    g_assert_null (webcam_scan_stream (source, cancel, 5 * G_USEC_PER_SEC, &error));
    g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
}

int
main (int argc, char **argv)
{
    g_test_init (&argc, &argv, NULL);
    gst_init (NULL, NULL);
    g_test_add_data_func ("/webcam/qr-frame", NULL, test_frame);
    g_test_add_data_func ("/webcam/mjpeg-frame", GINT_TO_POINTER (1), test_frame);
    g_test_add_func ("/webcam/scan-timeout", test_timeout);
    g_test_add_func ("/webcam/cancel", test_cancel);
    return g_test_run ();
}
