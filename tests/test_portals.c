/* Run on the private bus and private XDG directories from isolated-session.py. */
#include <gio/gunixfdlist.h>
#include <unistd.h>
#include "secret-schema.h"
#include "webcam-portal.h"

#define PORTAL "org.freedesktop.portal.Desktop"
#define PATH "/org/freedesktop/portal/desktop"
#define REQUEST "org.freedesktop.portal.Request"

static const gchar xml[] =
    "<node><interface name='org.freedesktop.portal.Camera'>"
    "<method name='AccessCamera'><arg type='a{sv}' direction='in'/><arg type='o' direction='out'/></method>"
    "<method name='OpenPipeWireRemote'><arg type='a{sv}' direction='in'/><arg type='h' direction='out'/></method>"
    "</interface><interface name='org.freedesktop.portal.Secret'>"
    "<property name='version' type='u' access='read'/>"
    "<method name='RetrieveSecret'><arg type='h' direction='in'/><arg type='a{sv}' direction='in'/>"
    "<arg type='o' direction='out'/></method>"
    "</interface><interface name='" REQUEST "'><method name='Close'/></interface></node>";

typedef enum { DENIED, CANCEL, BAD_FD, GRANTED, KEYRING } Scenario;
static Scenario scenario;
static gboolean requested, opened, closed;
static guint request_id;
static GCancellable *cancel;
static const GDBusInterfaceVTable vtable;
static GDBusNodeInfo *node;

static void
method_call (GDBusConnection *bus, const gchar *sender, const gchar *path,
             const gchar *interface, const gchar *method, GVariant *parameters,
             GDBusMethodInvocation *invocation, gpointer data)
{
    (void) path; (void) interface; (void) data;
    if (g_str_equal (method, "Close")) {
        closed = TRUE;
        g_dbus_method_invocation_return_value (invocation, NULL);
        return;
    }
    if (g_str_equal (method, "OpenPipeWireRemote")) {
        opened = TRUE;
        if (scenario == GRANTED) {
            gint fds[2];
            g_assert_cmpint (pipe (fds), ==, 0);
            g_assert_cmpint (write (fds[1], "x", 1), ==, 1);
            /* A nonzero handle catches code that treats it as an OS fd or
             * just selects the first descriptor in the message. */
            g_autoptr (GUnixFDList) list = g_unix_fd_list_new ();
            g_assert_cmpint (g_unix_fd_list_append (list, fds[1], NULL), ==, 0);
            g_assert_cmpint (g_unix_fd_list_append (list, fds[0], NULL), ==, 1);
            close (fds[0]);
            close (fds[1]);
            g_dbus_method_invocation_return_value_with_unix_fd_list (
                invocation, g_variant_new ("(h)", 1), list);
            return;
        }
        g_dbus_method_invocation_return_value (invocation, g_variant_new ("(h)", 0));
        return;
    }

    gboolean secret = g_str_equal (method, "RetrieveSecret");
    g_assert_cmpint (secret, ==, scenario == KEYRING);
    requested = TRUE;
    g_autoptr (GVariant) options = g_variant_get_child_value (parameters, secret ? 1 : 0);
    const gchar *token;
    g_assert_true (g_variant_lookup (options, "handle_token", "&s", &token));
    g_autofree gchar *owner = g_strdup (sender + 1);
    g_strdelimit (owner, ".", '_');
    g_autofree gchar *handle = g_strdup_printf (PATH "/request/%s/%s", owner, token);

    if (secret) {
        GDBusMessage *msg = g_dbus_method_invocation_get_message (invocation);
        gint index;
        g_variant_get_child (parameters, 0, "h", &index);
        gint fd = g_unix_fd_list_get (g_dbus_message_get_unix_fd_list (msg), index, NULL);
        g_assert_cmpint (fd, >=, 0);
        /* libsecret's file backend expects exactly 64 bytes. */
        const gchar key[64] = "test-portal-secret";
        g_assert_cmpint (write (fd, key, sizeof key), ==, sizeof key);
        close (fd);
    }
    if (scenario == CANCEL) {
        request_id = g_dbus_connection_register_object (bus, handle, node->interfaces[2],
                                                        &vtable, NULL, NULL, NULL);
        g_assert_cmpuint (request_id, >, 0);
        g_cancellable_cancel (cancel);
    } else {
        /* Race the method reply as an already-decided portal may do. */
        g_assert_true (g_dbus_connection_emit_signal (bus, sender, handle, REQUEST, "Response",
            g_variant_new ("(ua{sv})", scenario == DENIED ? 1u : 0u, NULL), NULL));
    }
    g_dbus_method_invocation_return_value (invocation, g_variant_new ("(o)", handle));
}

static GVariant *
version (GDBusConnection *bus, const gchar *sender, const gchar *path,
         const gchar *interface, const gchar *property, GError **error, gpointer data)
{
    (void) bus; (void) sender; (void) path; (void) interface; (void) error; (void) data;
    g_assert_cmpstr (property, ==, "version");
    /* libsecret 0.21.8.2 only selects the file backend automatically for v1. */
    return g_variant_new_uint32 (2);
}

static const GDBusInterfaceVTable vtable = { .method_call = method_call, .get_property = version };

static void
run_client (GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
    (void) source; (void) data;
    g_autoptr (GError) error = NULL;
    if (scenario == KEYRING) {
        gboolean ok = otpclient_secret_service_probe (&error);
        g_assert_no_error (error);
        g_assert_true (ok);
    } else if (scenario == GRANTED) {
        gint fd = webcam_portal_open (cancellable, &error);
        g_assert_no_error (error);
        g_assert_cmpint (fd, >=, 0);
        gchar byte;
        g_assert_cmpint (read (fd, &byte, 1), ==, 1);
        g_assert_cmpint (byte, ==, 'x');
        close (fd);
    } else {
        g_assert_cmpint (webcam_portal_open (cancellable, &error), ==, -1);
        if (scenario == CANCEL)
            g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        else if (scenario == DENIED)
            g_assert_error (error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
        else
            g_assert_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
    }
    g_task_return_boolean (task, TRUE);
}

static void
client_done (GObject *source, GAsyncResult *result, gpointer data)
{
    (void) source; (void) result;
    g_main_loop_quit (data);
}

static void
test_request (gconstpointer data)
{
    scenario = GPOINTER_TO_INT (data);
    requested = opened = closed = FALSE;
    cancel = g_cancellable_new ();
    g_autoptr (GMainLoop) loop = g_main_loop_new (NULL, FALSE);
    g_autoptr (GTask) task = g_task_new (NULL, cancel, client_done, loop);
    g_task_run_in_thread (task, run_client);
    g_main_loop_run (loop);
    g_assert_true (requested);
    g_assert_cmpint (opened, ==, scenario == BAD_FD || scenario == GRANTED);
    if (scenario == CANCEL) {
        gint64 deadline = g_get_monotonic_time () + G_USEC_PER_SEC;
        while (!closed && g_get_monotonic_time () < deadline) {
            g_main_context_iteration (NULL, FALSE);
            g_usleep (1000);
        }
        g_assert_true (closed);
        g_autoptr (GDBusConnection) bus = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, NULL);
        g_dbus_connection_unregister_object (bus, request_id);
    }
    g_clear_object (&cancel);
}

int
main (int argc, char **argv)
{
    if (g_getenv ("OTPCLIENT_TEST_SESSION") == NULL)
        g_error ("Run this test through isolated-session.py");
    /* Exercise libsecret's sandbox path when running the tests on the host. */
    g_setenv ("SNAP_NAME", "otpclient-test", TRUE);
    g_setenv ("SECRET_BACKEND", "service", TRUE);
    g_setenv ("SECRET_FILE_TEST_PASSWORD", "test-bypass", TRUE);
    otpclient_secret_init ();
    g_test_init (&argc, &argv, NULL);
    g_autoptr (GDBusConnection) bus = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, NULL);
    g_assert_nonnull (bus);
    node = g_dbus_node_info_new_for_xml (xml, NULL);
    g_assert_nonnull (node);
    guint camera = g_dbus_connection_register_object (bus, PATH, node->interfaces[0], &vtable, NULL, NULL, NULL);
    guint secret = g_dbus_connection_register_object (bus, PATH, node->interfaces[1], &vtable, NULL, NULL, NULL);
    g_autoptr (GVariant) reply = g_dbus_connection_call_sync (bus, "org.freedesktop.DBus",
        "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName",
        g_variant_new ("(su)", PORTAL, 0u), G_VARIANT_TYPE ("(u)"),
        G_DBUS_CALL_FLAGS_NONE, 1000, NULL, NULL);
    g_assert_nonnull (reply);
    g_test_add_data_func ("/portal/denied", GINT_TO_POINTER (DENIED), test_request);
    g_test_add_data_func ("/portal/cancel", GINT_TO_POINTER (CANCEL), test_request);
    g_test_add_data_func ("/portal/bad-fd", GINT_TO_POINTER (BAD_FD), test_request);
    g_test_add_data_func ("/portal/granted", GINT_TO_POINTER (GRANTED), test_request);
    g_test_add_data_func ("/portal/keyring", GINT_TO_POINTER (KEYRING), test_request);
    int status = g_test_run ();
    g_dbus_connection_unregister_object (bus, camera);
    g_dbus_connection_unregister_object (bus, secret);
    g_dbus_node_info_unref (node);
    return status;
}
