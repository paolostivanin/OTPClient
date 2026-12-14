#define _DEFAULT_SOURCE
#include <glib/gi18n.h>
#include <string.h>
#include <gst/app/gstappsink.h>
#include <gst/video/video.h>
#include "common.h"
#include "qrcode-parser.h"
#include "webcam-scanner.h"
#ifdef IS_FLATPAK
#include <unistd.h>
#include "webcam-portal.h"

/* decodebin sends RECONFIGURE when it links its output. Once the source
 * has selected a format, videoconvert can satisfy our fixed GRAY8 output.
 * Renegotiating here makes pipewiresrc disconnect the camera after frame
 * one and can leave shutdown waiting for the replacement stream. */
static GstPadProbeReturn
keep_camera_format (GstPad *pad G_GNUC_UNUSED, GstPadProbeInfo *info, gpointer data G_GNUC_UNUSED)
{
    if (GST_EVENT_TYPE (GST_PAD_PROBE_INFO_EVENT (info)) == GST_EVENT_RECONFIGURE)
        return GST_PAD_PROBE_DROP;
    return GST_PAD_PROBE_OK;
}
#endif

struct _WebcamPreview {
    GMutex lock;
    GdkTexture *frame;
};

WebcamPreview *
webcam_preview_new (void)
{
    WebcamPreview *preview = g_atomic_rc_box_new0 (WebcamPreview);
    g_mutex_init (&preview->lock);
    return preview;
}

WebcamPreview *
webcam_preview_ref (WebcamPreview *preview)
{
    return g_atomic_rc_box_acquire (preview);
}

static void
webcam_preview_clear (gpointer data)
{
    WebcamPreview *preview = data;
    g_clear_object (&preview->frame);
    g_mutex_clear (&preview->lock);
}

void
webcam_preview_unref (WebcamPreview *preview)
{
    g_atomic_rc_box_release_full (preview, webcam_preview_clear);
}

GdkTexture *
webcam_preview_take_frame (WebcamPreview *preview)
{
    g_return_val_if_fail (preview != NULL, NULL);
    g_mutex_lock (&preview->lock);
    GdkTexture *frame = g_steal_pointer (&preview->frame);
    g_mutex_unlock (&preview->lock);
    return frame;
}

/* Replaces a frame the window has not taken yet. Takes ownership. */
static void
webcam_preview_put_frame (WebcamPreview *preview, GdkTexture *frame)
{
    g_mutex_lock (&preview->lock);
    GdkTexture *old = preview->frame;
    preview->frame = frame;
    g_mutex_unlock (&preview->lock);
    if (old != NULL)
        g_object_unref (old);
}

typedef struct {
    gsize size;
    guchar pixels[];
} PreviewPixels;

static void
preview_pixels_free (gpointer data)
{
    PreviewPixels *pixels = data;
    explicit_bzero (pixels->pixels, pixels->size);
    g_free (pixels);
}

/* Textures are immutable, so one built here can be handed to the window. */
static GdkTexture *
preview_texture (GstSample *sample)
{
    GstVideoInfo info;
    GstVideoFrame frame;
    GstBuffer *buffer = gst_sample_get_buffer (sample);
    GstCaps *caps = gst_sample_get_caps (sample);
    if (buffer == NULL || caps == NULL || !gst_video_info_from_caps (&info, caps) ||
        GST_VIDEO_INFO_FORMAT (&info) != GST_VIDEO_FORMAT_RGB ||
        !gst_video_frame_map (&frame, &info, buffer, GST_MAP_READ))
        return NULL;

    const gsize width = GST_VIDEO_FRAME_WIDTH (&frame);
    const gsize height = GST_VIDEO_FRAME_HEIGHT (&frame);
    const gsize row = width * 3;
    const gint stride = GST_VIDEO_FRAME_PLANE_STRIDE (&frame, 0);
    const guchar *data = GST_VIDEO_FRAME_PLANE_DATA (&frame, 0);
    PreviewPixels *pixels = NULL;
    if (stride > 0 && (gsize) stride >= row) {
        pixels = g_malloc (sizeof (PreviewPixels) + row * height);
        pixels->size = row * height;
        for (gsize y = 0; y < height; y++)
            memcpy (pixels->pixels + y * row, data + y * (gsize) stride, row);
    }
    gst_video_frame_unmap (&frame);
    if (pixels == NULL)
        return NULL;

    g_autoptr (GBytes) bytes = g_bytes_new_with_free_func (pixels->pixels, pixels->size,
                                                            preview_pixels_free, pixels);
    return gdk_memory_texture_new ((int) width, (int) height, GDK_MEMORY_R8G8B8, bytes, row);
}

static GstFlowReturn
on_preview_sample (GstAppSink *sink, gpointer user_data)
{
    g_autoptr (GstSample) sample = gst_app_sink_pull_sample (sink);
    GdkTexture *frame = sample != NULL ? preview_texture (sample) : NULL;
    if (frame != NULL)
        webcam_preview_put_frame (user_data, frame);
    return GST_FLOW_OK;
}

static gchar *
scan_sample (GstSample *sample)
{
    GstVideoInfo info;
    GstBuffer *buffer = gst_sample_get_buffer (sample);
    GstCaps *caps = gst_sample_get_caps (sample);
    if (buffer == NULL || caps == NULL || !gst_video_info_from_caps (&info, caps) ||
        GST_VIDEO_INFO_FORMAT (&info) != GST_VIDEO_FORMAT_GRAY8)
        return NULL;

    GstVideoMeta *meta = gst_buffer_get_video_meta (buffer);
    gsize offset = meta != NULL ? meta->offset[0] : info.offset[0];
    gint stride = meta != NULL ? meta->stride[0] : info.stride[0];
    GstMapInfo map;
    if (stride <= 0 || !gst_buffer_map (buffer, &map, GST_MAP_READ))
        return NULL;

    gchar *uri = NULL;
    if (offset < map.size)
        uri = qrcode_parse_grayscale (map.data + offset, map.size - offset,
                                      info.width, info.height, stride, NULL);
    gst_buffer_unmap (buffer, &map);
    return uri;
}

/* Takes ownership of the source. Tests supply synthetic frames at this
 * boundary so they exercise the same negotiation, conversion and teardown. */
#ifndef OTPCLIENT_TESTING
static
#endif
gchar *
webcam_scan_stream (GstElement *source, WebcamPreview *preview, GCancellable *cancellable,
                    gint64 timeout_us, GError **error)
{
    /* Allow both raw and MJPEG webcams. The QR branch holds one frame at
     * most, so frames containing enrollment secrets never back up while an
     * earlier one is decoded. The preview branch runs in its own thread,
     * drops frames it cannot keep up with, and shrinks and mirrors them so
     * the code moves on screen the way it moves in front of the camera.
     * Neither sink waits to preroll: the QR branch shares the tee's thread,
     * so a QR sink waiting there would starve the preview sink and the
     * pipeline would never reach PLAYING. */
    g_autoptr (GstElement) pipeline = gst_parse_launch_full (
        "capsfilter name=input caps=\"video/x-raw,width=[1,4096],height=[1,4096];"
        "image/jpeg,width=[1,4096],height=[1,4096]\" ! decodebin ! tee name=frames ! "
        "videoconvert ! video/x-raw,format=GRAY8,width=[1,4096],height=[1,4096] ! "
        "appsink name=qr sync=false async=false max-buffers=1 drop=true enable-last-sample=false wait-on-eos=false "
        "frames. ! queue leaky=downstream max-size-buffers=1 max-size-bytes=0 max-size-time=0 ! "
        "videoscale ! videoconvert ! videoflip video-direction=horiz ! "
        "video/x-raw,format=RGB,width=[1,960],height=[1,720],pixel-aspect-ratio=1/1 ! "
        "appsink name=preview sync=false async=false max-buffers=1 drop=true enable-last-sample=false wait-on-eos=false",
        NULL, GST_PARSE_FLAG_FATAL_ERRORS, error);
    if (pipeline == NULL) {
        gst_object_unref (source);
        return NULL;
    }

    gst_bin_add (GST_BIN (pipeline), source);
    g_autoptr (GstElement) input = gst_bin_get_by_name (GST_BIN (pipeline), "input");
    g_autoptr (GstElement) sink = gst_bin_get_by_name (GST_BIN (pipeline), "qr");
    g_autoptr (GstElement) preview_sink = gst_bin_get_by_name (GST_BIN (pipeline), "preview");
    if (input == NULL || sink == NULL || preview_sink == NULL || !gst_element_link (source, input)) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                             _("The camera does not support a compatible video format."));
        return NULL;
    }
    if (preview != NULL) {
        GstAppSinkCallbacks callbacks = { .new_sample = on_preview_sample };
        gst_app_sink_set_callbacks (GST_APP_SINK (preview_sink), &callbacks,
                                    webcam_preview_ref (preview),
                                    (GDestroyNotify) webcam_preview_unref);
    }
#ifdef IS_FLATPAK
    /* Intercept the event before it reaches the source pad, which marks
     * itself for renegotiation even if a probe on that pad drops it. */
    g_autoptr (GstPad) pad = gst_element_get_static_pad (input, "sink");
    gst_pad_add_probe (pad, GST_PAD_PROBE_TYPE_EVENT_UPSTREAM, keep_camera_format, NULL, NULL);
#endif
    g_autoptr (GstBus) bus = gst_element_get_bus (pipeline);
    gchar *uri = NULL;
    gint64 deadline = g_get_monotonic_time () + timeout_us;
    if (!g_cancellable_set_error_if_cancelled (cancellable, error) &&
        gst_element_set_state (pipeline, GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE) {
        while (!g_cancellable_set_error_if_cancelled (cancellable, error)) {
            if (g_get_monotonic_time () >= deadline) {
                g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
                                     _("No QR code was found before the scan timed out."));
                break;
            }
            g_autoptr (GstSample) sample = gst_app_sink_try_pull_sample (GST_APP_SINK (sink), 150 * GST_MSECOND);
            if (sample != NULL) {
                uri = scan_sample (sample);
                if (uri != NULL)
                    break;
            } else {
                g_autoptr (GstMessage) message = gst_bus_pop_filtered (bus, GST_MESSAGE_ERROR | GST_MESSAGE_EOS);
                if (message != NULL)
                    break;
            }
        }
    }
    gst_element_set_state (pipeline, GST_STATE_NULL);
    if (uri == NULL && error != NULL && *error == NULL)
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                             _("Could not read the camera. Try scanning from a file or the clipboard."));
    return uri;
}

static gchar *
webcam_scan_qrcode_cancellable (WebcamPreview *preview, GCancellable *cancellable, GError **error)
{
    if (!gst_init_check (NULL, NULL, error))
        return NULL;

#ifdef IS_FLATPAK
    const gchar *plugin = "pipewiresrc";
#else
    const gchar *plugin = "v4l2src";
#endif
    GstElement *source = gst_element_factory_make (plugin, NULL);
    if (source == NULL) {
        g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                     _("The GStreamer camera plugin “%s” is unavailable."), plugin);
        return NULL;
    }

#ifdef IS_FLATPAK
    gint fd = webcam_portal_open (cancellable, error);
    if (fd < 0) {
        gst_object_unref (source);
        return NULL;
    }
    /* Always use the portal remote. pipewiresrc duplicates this fd when
     * starting the stream. Keep our copy alive until the pipeline stops. */
    g_object_set (source, "fd", fd, NULL);
#endif

    gchar *uri = webcam_scan_stream (source, preview, cancellable, 30 * G_USEC_PER_SEC, error);
#ifdef IS_FLATPAK
    close (fd);
#endif
    return uri;
}

static void
free_scan_result (gpointer data)
{
    sensitive_g_free (data);
}

static void
webcam_scan_thread (GTask        *task,
                    gpointer      source_object G_GNUC_UNUSED,
                    gpointer      task_data,
                    GCancellable *cancellable)
{
    if (g_cancellable_is_cancelled (cancellable)) {
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                 "%s", _("Webcam scan cancelled"));
        return;
    }

    GError *err = NULL;
    gchar *uri = webcam_scan_qrcode_cancellable (task_data, cancellable, &err);
    if (uri == NULL) {
        g_task_return_error (task, err);
        return;
    }
    if (g_cancellable_is_cancelled (cancellable)) {
        sensitive_g_free (uri);
        g_task_return_new_error (task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                 "%s", _("Webcam scan cancelled"));
        return;
    }
    g_task_return_pointer (task, uri, free_scan_result);
}


void
webcam_scan_qrcode_async (WebcamPreview       *preview,
                          GCancellable        *cancellable,
                          GAsyncReadyCallback  callback,
                          gpointer             user_data)
{
    GTask *task = g_task_new (NULL, cancellable, callback, user_data);
    if (preview != NULL)
        g_task_set_task_data (task, webcam_preview_ref (preview), (GDestroyNotify) webcam_preview_unref);
    g_task_run_in_thread (task, webcam_scan_thread);
    g_object_unref (task);
}


gchar *
webcam_scan_qrcode_finish (GAsyncResult  *result,
                           GError       **err)
{
    g_return_val_if_fail (g_task_is_valid (result, NULL), NULL);
    return g_task_propagate_pointer (G_TASK (result), err);
}
