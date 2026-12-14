#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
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

/* Encodes an RGB frame as an MJPEG camera would, with the GStreamer plugin
 * that also provides the scanner's decoder. Takes ownership of the frame. */
static GstBuffer *
encode_jpeg (GstBuffer *frame, gint width, gint height)
{
    g_autoptr (GstElement) pipeline = gst_parse_launch (
        "appsrc name=in format=time ! videoconvert ! jpegenc quality=90 ! "
        "appsink name=out sync=false", NULL);
    if (pipeline == NULL) {
        gst_buffer_unref (frame);
        return NULL;
    }
    g_autoptr (GstElement) in = gst_bin_get_by_name (GST_BIN (pipeline), "in");
    g_autoptr (GstElement) out = gst_bin_get_by_name (GST_BIN (pipeline), "out");
    g_autoptr (GstCaps) caps = gst_caps_new_simple ("video/x-raw", "format", G_TYPE_STRING, "RGB",
        "width", G_TYPE_INT, width, "height", G_TYPE_INT, height,
        "framerate", GST_TYPE_FRACTION, 1, 1, NULL);
    gst_app_src_set_caps (GST_APP_SRC (in), caps);
    gst_element_set_state (pipeline, GST_STATE_PLAYING);
    gst_app_src_push_buffer (GST_APP_SRC (in), frame);
    gst_app_src_end_of_stream (GST_APP_SRC (in));
    g_autoptr (GstSample) sample = gst_app_sink_try_pull_sample (GST_APP_SINK (out), 5 * GST_SECOND);
    GstBuffer *jpeg = NULL;
    if (sample != NULL && gst_sample_get_buffer (sample) != NULL)
        jpeg = gst_buffer_copy_deep (gst_sample_get_buffer (sample));
    gst_element_set_state (pipeline, GST_STATE_NULL);
    return jpeg;
}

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
    gst_buffer_unmap (buffer, &map);
    if (jpeg) {
        buffer = encode_jpeg (buffer, size, size);
        if (buffer == NULL) {
            g_test_skip ("GStreamer JPEG encoder unavailable");
            return;
        }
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
    /* Attach a preview so both branches run while the code is decoded. */
    g_autoptr (WebcamPreview) preview = webcam_preview_new ();
    g_autoptr (GError) error = NULL;
    g_autofree gchar *result = webcam_scan_stream (source, preview, NULL, 5 * G_USEC_PER_SEC, &error);
    g_assert_no_error (error);
    g_assert_cmpstr (result, ==, payload);
}

/* A 16:9 frame, dark on the left and light on the right, reaches the preview
 * scaled to fit 960x720 and mirrored. The frame has no code, so the scan
 * ends at end of stream, after every sink has seen the frame. */
static void
test_preview (void)
{
    const gint width = 1600, height = 900;
    const gsize stride = GST_ROUND_UP_4 (width * 3);
    GstBuffer *buffer = gst_buffer_new_allocate (NULL, height * stride, NULL);
    GstMapInfo map;
    g_assert_true (gst_buffer_map (buffer, &map, GST_MAP_WRITE));
    for (gint y = 0; y < height; y++) {
        memset (map.data + y * stride, 0, width / 2 * 3);
        memset (map.data + y * stride + width / 2 * 3, 255, (width - width / 2) * 3);
    }
    gst_buffer_unmap (buffer, &map);

    GstElement *source = gst_element_factory_make ("appsrc", NULL);
    g_assert_nonnull (source);
    g_object_set (source, "format", GST_FORMAT_TIME, "is-live", TRUE, "do-timestamp", TRUE, NULL);
    g_autoptr (GstCaps) caps = gst_caps_new_simple ("video/x-raw", "format", G_TYPE_STRING, "RGB",
        "width", G_TYPE_INT, width, "height", G_TYPE_INT, height,
        "framerate", GST_TYPE_FRACTION, 1, 1, NULL);
    gst_app_src_set_caps (GST_APP_SRC (source), caps);
    g_assert_cmpint (gst_app_src_push_buffer (GST_APP_SRC (source), buffer), ==, GST_FLOW_OK);
    gst_app_src_end_of_stream (GST_APP_SRC (source));

    g_autoptr (WebcamPreview) preview = webcam_preview_new ();
    g_autoptr (GError) error = NULL;
    g_assert_null (webcam_scan_stream (source, preview, NULL, 5 * G_USEC_PER_SEC, &error));
    g_assert_error (error, G_IO_ERROR, G_IO_ERROR_FAILED);

    g_autoptr (GdkTexture) frame = webcam_preview_take_frame (preview);
    g_assert_nonnull (frame);
    const gint shown_width = gdk_texture_get_width (frame);
    const gint shown_height = gdk_texture_get_height (frame);
    g_assert_cmpint (shown_width, ==, 960);
    g_assert_cmpint (shown_height, ==, 540);
    g_autofree guchar *pixels = g_malloc ((gsize) shown_width * shown_height * 3);
    g_autoptr (GdkTextureDownloader) downloader = gdk_texture_downloader_new (frame);
    gdk_texture_downloader_set_format (downloader, GDK_MEMORY_R8G8B8);
    gdk_texture_downloader_download_into (downloader, pixels, (gsize) shown_width * 3);
    const guchar *row = pixels + (gsize) (shown_height / 2) * shown_width * 3;
    g_assert_cmpuint (row[10 * 3], >, 200);
    g_assert_cmpuint (row[(shown_width - 10) * 3], <, 50);
    /* The window takes each frame once. */
    g_assert_null (webcam_preview_take_frame (preview));
}

static void
test_timeout (void)
{
    GstElement *source = gst_element_factory_make ("videotestsrc", NULL);
    g_assert_nonnull (source);
    g_object_set (source, "is-live", TRUE, NULL);
    g_autoptr (GError) error = NULL;
    g_assert_null (webcam_scan_stream (source, NULL, NULL, 250 * 1000, &error));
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
    g_assert_null (webcam_scan_stream (source, NULL, cancel, 5 * G_USEC_PER_SEC, &error));
    g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
}

int
main (int argc, char **argv)
{
    g_test_init (&argc, &argv, NULL);
    gst_init (NULL, NULL);
    g_test_add_data_func ("/webcam/qr-frame", NULL, test_frame);
    g_test_add_data_func ("/webcam/mjpeg-frame", GINT_TO_POINTER (1), test_frame);
    g_test_add_func ("/webcam/preview", test_preview);
    g_test_add_func ("/webcam/scan-timeout", test_timeout);
    g_test_add_func ("/webcam/cancel", test_cancel);
    return g_test_run ();
}
