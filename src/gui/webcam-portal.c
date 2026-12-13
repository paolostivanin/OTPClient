#ifdef IS_FLATPAK
#include <gio/gunixfdlist.h>
#include <glib/gi18n.h>
#include "webcam-portal.h"

#define PORTAL_NAME "org.freedesktop.portal.Desktop"
#define PORTAL_PATH "/org/freedesktop/portal/desktop"
#define CAMERA_INTERFACE "org.freedesktop.portal.Camera"
#define REQUEST_INTERFACE "org.freedesktop.portal.Request"

typedef struct {
    GMainLoop *loop;
    gboolean answered;
    guint32 response;
} CameraRequest;

static void
on_camera_response (GDBusConnection *bus G_GNUC_UNUSED,
                    const gchar *sender G_GNUC_UNUSED, const gchar *path G_GNUC_UNUSED,
                    const gchar *interface G_GNUC_UNUSED, const gchar *name G_GNUC_UNUSED,
                    GVariant *parameters, gpointer data)
{
    CameraRequest *request = data;
    if (!g_variant_is_of_type (parameters, G_VARIANT_TYPE ("(ua{sv})")))
        return;

    g_variant_get_child (parameters, 0, "u", &request->response);
    request->answered = TRUE;
    g_main_loop_quit (request->loop);
}

static guint
watch_response (GDBusConnection *bus, const gchar *path, CameraRequest *request)
{
    return g_dbus_connection_signal_subscribe (
        bus, PORTAL_NAME, REQUEST_INTERFACE, "Response", path, NULL,
        G_DBUS_SIGNAL_FLAGS_NO_MATCH_RULE, on_camera_response, request, NULL);
}

static gboolean
on_camera_timeout (gpointer data)
{
    g_main_loop_quit (data);
    return G_SOURCE_REMOVE;
}

static gboolean
on_camera_cancel (GCancellable *cancellable G_GNUC_UNUSED, gpointer data)
{
    return on_camera_timeout (data);
}

static gboolean
request_camera (GDBusConnection *bus, GCancellable *cancellable, GError **error)
{
    /* Only dispatch this request on the worker. Subscribe before AccessCamera
     * so an already-authorized camera can answer immediately. */
    g_autoptr (GMainContext) context = g_main_context_new ();
    g_autoptr (GMainContextPusher) pusher = g_main_context_pusher_new (context);
    g_autoptr (GMainLoop) loop = g_main_loop_new (context, FALSE);
    CameraRequest request = { .loop = loop };
    g_autofree gchar *token = g_uuid_string_random ();
    g_strdelimit (token, "-", '_');
    g_autofree gchar *sender = g_strdup (g_dbus_connection_get_unique_name (bus) + 1);
    g_strdelimit (sender, ".", '_');
    g_autofree gchar *expected = g_strdup_printf (PORTAL_PATH "/request/%s/%s", sender, token);
    guint subscription = watch_response (bus, expected, &request);

    GVariantBuilder options;
    g_variant_builder_init (&options, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add (&options, "{sv}", "handle_token", g_variant_new_string (token));
    g_autoptr (GVariant) reply = g_dbus_connection_call_sync (
        bus, PORTAL_NAME, PORTAL_PATH, CAMERA_INTERFACE, "AccessCamera",
        g_variant_new ("(a{sv})", &options), G_VARIANT_TYPE ("(o)"),
        G_DBUS_CALL_FLAGS_NONE, 10000, cancellable, error);
    const gchar *path = expected;
    if (reply != NULL) {
        g_variant_get (reply, "(&o)", &path);
        if (!g_str_equal (path, expected)) {
            g_dbus_connection_signal_unsubscribe (bus, subscription);
            subscription = watch_response (bus, path, &request);
        }

        g_autoptr (GSource) timeout = g_timeout_source_new_seconds (60);
        g_source_set_callback (timeout, on_camera_timeout, loop, NULL);
        g_source_attach (timeout, context);
        g_autoptr (GSource) cancel = g_cancellable_source_new (cancellable);
        g_source_set_callback (cancel, G_SOURCE_FUNC (on_camera_cancel), loop, NULL);
        g_source_attach (cancel, context);
        g_main_loop_run (loop);
        g_source_destroy (cancel);
        g_source_destroy (timeout);
    }
    g_dbus_connection_signal_unsubscribe (bus, subscription);

    if (!request.answered) {
        /* Closing the progress dialog or locking must also dismiss any
         * outstanding desktop prompt, even if the method reply is late. */
        g_dbus_connection_call (bus, PORTAL_NAME, path, REQUEST_INTERFACE, "Close",
                                NULL, NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START,
                                1000, NULL, NULL, NULL);
        if (reply != NULL && !g_cancellable_set_error_if_cancelled (cancellable, error))
            g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
                                 _("The camera permission request timed out."));
        return FALSE;
    }
    if (g_cancellable_set_error_if_cancelled (cancellable, error))
        return FALSE;
    if (request.response != 0) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                             _("Camera access was denied. Try scanning a QR code from a file or the clipboard."));
        return FALSE;
    }
    return TRUE;
}

static gint
open_camera_remote (GDBusConnection *bus, GCancellable *cancellable, GError **error)
{
    g_autoptr (GUnixFDList) fds = NULL;
    g_autoptr (GVariant) reply = g_dbus_connection_call_with_unix_fd_list_sync (
        bus, PORTAL_NAME, PORTAL_PATH, CAMERA_INTERFACE, "OpenPipeWireRemote",
        g_variant_new ("(a{sv})", NULL), G_VARIANT_TYPE ("(h)"),
        G_DBUS_CALL_FLAGS_NONE, 10000, NULL, &fds, cancellable, error);
    if (reply == NULL)
        return -1;

    gint index;
    g_variant_get (reply, "(h)", &index);
    if (fds == NULL || index < 0 || index >= g_unix_fd_list_get_length (fds)) {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                             _("The desktop portal did not return a camera connection."));
        return -1;
    }
    return g_unix_fd_list_get (fds, index, error);
}

gint
webcam_portal_open (GCancellable *cancellable, GError **error)
{
    g_autoptr (GDBusConnection) bus = g_bus_get_sync (G_BUS_TYPE_SESSION, cancellable, error);
    if (bus == NULL || !request_camera (bus, cancellable, error))
        return -1;

    return open_camera_remote (bus, cancellable, error);
}
#endif
