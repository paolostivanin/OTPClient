#define _DEFAULT_SOURCE
#include <glib/gi18n.h>
#include <glib-unix.h>
#include <adwaita.h>
#include <string.h>
#include <unistd.h>
#include "otpclient-application.h"
#include "otpclient-window.h"
#include "otp-entry.h"
#include "database-sidebar.h"
#include "gui-misc.h"
#include "gsettings-common.h"
#include "dialogs/password-dialog.h"
#include "lock-app.h"
#include "dialogs/db-info-dialog.h"
#include "dialogs/kdf-dialog.h"
#include "dialogs/whats-new-dialog.h"
#include "common.h"
#include "db-common.h"
#include "gquarks.h"
#include "secret-schema.h"
#include "autostart.h"
#include "version.h"
#ifdef ENABLE_MINIMIZE_TO_TRAY
#include "tray.h"
#endif

struct _OTPClientApplication
{
    AdwApplication application;
    OTPClientWindow *window;

    DatabaseData *db_data;

    GCancellable *cancellable;
    /* Dedicated to secret-service lookups so a database switch can cancel a
     * pending keyring query without also cancelling an in-flight unlock task
     * (which shares self->cancellable). */
    GCancellable *keyring_cancellable;
    GSettings *settings;

    /* config stuff */
    gboolean show_next_otp;
    gboolean disable_notifications;
    gboolean auto_lock;
    gint inactivity_timeout;
    gboolean app_locked;
    gboolean use_dark_theme;
gboolean use_secret_service;
    gboolean search_provider_enabled;
    gchar *search_provider_keyword;
    gboolean show_validity_seconds;
    gchar *validity_color;
    gchar *validity_warning_color;
    gboolean minimize_to_tray;
    gboolean start_minimized;
    gchar *tray_icon_style;
    gboolean autostart;
    guint clipboard_clear_timeout;
    gboolean hide_otps;

    /* --start-minimized on this launch only. Deliberately not written back to
     * GSettings: an autostart entry or a script must not mutate the user's
     * preference. The effective value at startup is this OR the setting. */
    gboolean start_minimized_override;

    /* Resolved once in startup() and consumed by the first activate(). Without
     * G_APPLICATION_HANDLES_COMMAND_LINE the options dict never reaches the
     * primary instance, so a second `otpclient --start-minimized` arrives as a
     * bare Activate. A persistent flag would make that second launch refuse to
     * present too, leaving the user with no window and no feedback. */
    gboolean pending_start_hidden;

    /* The key request was skipped because we started hidden; the presentation
     * funnel owes the user an unlock prompt the first time the window appears. */
    gboolean unlock_deferred;

    /* Same idea for the missing-database dialog: an AdwDialog presented on an
     * unmapped window queues invisibly, which is worse than not presenting it. */
    gchar *pending_db_missing_name;
    gchar *pending_db_missing_path;

    /* The what's-new check moved out of startup() into the funnel, so it has to
     * remember that it already ran. */
    gboolean whats_new_checked;

    /* Set TRUE while the password being used to unlock came from the v4
     * legacy keyring entry (issue #448). on_unlock_done consults it to
     * decide whether to clear the legacy entry after a successful unlock;
     * reset on every unlock outcome so a bad-password retry can't destroy
     * the only copy of the password. */
    gboolean migrating_legacy_keyring;

    /* TRUE between the moment on_password_received hands db_data to the
     * worker thread and on_unlock_done firing back on the main thread.
     * Window-side actions that would free db_data (sidebar switch, Open/New
     * DB) consult otpclient_application_is_unlocking and refuse during this
     * window: the worker still holds a raw pointer to db_data and freeing
     * it under the worker's feet is a use-after-free. */
    gboolean unlock_in_progress;
    gboolean database_operation_in_progress;
    gboolean purge_after_database_operation;
    gboolean quit_requested;
    guint pending_password_stores;
    guint lock_generation;
};

static gint
read_inactivity_timeout (GSettings *settings)
{
    guint timeout = g_settings_get_uint (settings, "auto-lock-timeout");
    if (timeout == 0 || timeout > G_MAXINT) {
        /* A corrupted or older imported value must never turn an enabled
         * Auto-Lock into a negative timeout after the guint-to-gint cast. */
        timeout = 300;
        g_settings_set_uint (settings, "auto-lock-timeout", timeout);
    }
    return (gint) timeout;
}

G_DEFINE_TYPE (OTPClientApplication, otpclient_application, ADW_TYPE_APPLICATION)

enum
{
    PROP_0,
    PROP_HIDE_OTPS,
    N_PROPS
};

static GParamSpec *properties[N_PROPS];

static void otpclient_application_show_about      (GSimpleAction *simple,
                                                   GVariant      *parameter,
                                                   gpointer       user_data);

static void otpclient_application_quit            (GSimpleAction *simple,
                                                   GVariant      *parameter,
                                                   gpointer       user_data);

static void otpclient_application_lock            (GSimpleAction *simple,
                                                   GVariant      *parameter,
                                                   gpointer       user_data);

static void otpclient_application_shortcuts      (GSimpleAction *simple,
                                                   GVariant      *parameter,
                                                   gpointer       user_data);

static void otpclient_application_change_pwd     (GSimpleAction *simple,
                                                   GVariant      *parameter,
                                                   gpointer       user_data);

static void otpclient_application_db_info        (GSimpleAction *simple,
                                                   GVariant      *parameter,
                                                   gpointer       user_data);

static gboolean on_change_password_received (const gchar  *current_password,
                                              const gchar  *password,
                                              gchar       **error_message,
                                              gpointer      user_data);

static void otpclient_application_kdf_settings   (GSimpleAction *simple,
                                                   GVariant      *parameter,
                                                   gpointer       user_data);

static void otpclient_application_whats_new      (GSimpleAction *simple,
                                                   GVariant      *parameter,
                                                   gpointer       user_data);

static const GActionEntry otpclient_application_entries[] = {
        { .name = "about", .activate = otpclient_application_show_about },
        { .name = "quit", .activate = otpclient_application_quit },
        { .name = "lock", .activate = otpclient_application_lock },
        { .name = "shortcuts", .activate = otpclient_application_shortcuts },
        { .name = "change-password", .activate = otpclient_application_change_pwd },
        { .name = "db-info", .activate = otpclient_application_db_info },
        { .name = "kdf-settings", .activate = otpclient_application_kdf_settings },
        { .name = "whats-new", .activate = otpclient_application_whats_new },
};

OTPClientApplication *
otpclient_application_new (void)
{
    return g_object_new (OTPCLIENT_TYPE_APPLICATION,
                         "application-id", "com.github.paolostivanin.OTPClient",
                         "flags", G_APPLICATION_DEFAULT_FLAGS,
                         "resource-base-path", "/com/github/paolostivanin/OTPClient",
                         NULL);
}

static void
set_accel_for_action (OTPClientApplication  *self,
                      const gchar           *detailed_action_name,
                      const gchar           *accel)
{
    const char *accels[] = { accel, NULL };
    gtk_application_set_accels_for_action (GTK_APPLICATION(self), detailed_action_name, accels);
}

static void
otpclient_application_show_about (GSimpleAction *simple,
                                  GVariant      *parameter,
                                  gpointer       user_data)
{
    (void) simple;
    (void) parameter;

    static const gchar *developers[] = {
            "Paolo Stivanin <info@paolostivanin.com>",
            NULL
    };

    static const gchar *artists[] = {
            "Tobias Bernard (bertob) https://tobiasbernard.com",
            NULL
    };

    OTPClientApplication *self = OTPCLIENT_APPLICATION(user_data);

    AdwDialog *dialog = adw_about_dialog_new ();
    g_object_set (dialog,
                  "application-name", "OTPClient",
                  "application-icon", APPLICATION_ID,
                  "version", PROJECT_VER,
                  "copyright", "Copyright \xC2\xA9 2023 Paolo Stivanin",
                  "issue-url", "https://github.com/paolostivanin/OTPClient/issues",
                  "support-url", "https://github.com/paolostivanin/OTPClient/issues",
                  "website", "https://github.com/paolostivanin/OTPClient",
                  "license-type", GTK_LICENSE_GPL_3_0,
                  "developers", developers,
                  "artists", artists,
                  NULL);
    adw_dialog_present (dialog, GTK_WIDGET (self->window));
}

static gboolean otpclient_application_signal_quit (gpointer user_data);

static void
quit_if_ready (OTPClientApplication *self)
{
    if (self->quit_requested && !self->database_operation_in_progress &&
        self->pending_password_stores == 0)
        g_application_quit (G_APPLICATION (self));
}

static void
otpclient_application_quit (GSimpleAction *simple,
                            GVariant      *parameter,
                            gpointer       user_data)
{
    (void) simple;
    (void) parameter;

    /* Destroying the window is not quitting. The tray holds the application
     * alive with no window left to reach it by, and nothing unpublishes the
     * icon, so clicking it lands in a present_window that early-returns: an
     * unquittable process with a decrypted database in it. No accelerator and
     * no menu item point here today, but app actions are exported on D-Bus, so
     * this is reachable by anyone who asks for it by name. Quit the same way
     * the tray's own Quit and the signal handlers do. */
    otpclient_application_signal_quit (user_data);
}

static void
otpclient_application_lock (GSimpleAction *simple,
                            GVariant      *parameter,
                            gpointer       user_data)
{
    (void) simple;
    (void) parameter;

    OTPClientApplication *self = OTPCLIENT_APPLICATION (user_data);
    lock_app_lock (self);
}

static void
otpclient_application_shortcuts (GSimpleAction *simple,
                                  GVariant      *parameter,
                                  gpointer       user_data)
{
    (void) simple;
    (void) parameter;

    OTPClientApplication *self = OTPCLIENT_APPLICATION (user_data);
    GtkBuilder *builder = gtk_builder_new_from_resource ("/com/github/paolostivanin/OTPClient/ui/shortcuts-window.ui");
    GtkWindow *dialog = GTK_WINDOW (gtk_builder_get_object (builder, "shortcuts_dialog"));
    gtk_window_set_transient_for (dialog, GTK_WINDOW (self->window));
    gtk_window_present (dialog);
    g_object_unref (builder);
}

/* Issue #446: when a libsecret call fails at runtime with a real error
 * (i.e. not "no password stored"), the registered Secret Service provider
 * is broken in some way we can't recover from in-process - libsecret has
 * no fallback to a different keyring. Flip the setting OFF so we don't
 * loop on the failure every launch, and surface one notification so the
 * user knows what happened and how to re-enable it later. */
static void
application_disable_secret_service_runtime (OTPClientApplication *self,
                                            const gchar          *libsecret_err_msg)
{
    if (!self->use_secret_service)
        return;

    otpclient_application_set_use_secret_service (self, FALSE);

    g_autofree gchar *body = g_strdup_printf (
#ifdef IS_FLATPAK
        _("OTPClient disabled saved passwords because the desktop Secret portal "
          "was unavailable or access was denied. You can still enter the database "
          "password manually. Re-enable Secret Service in Settings to try again.\n\n%s"),
#else
        _("OTPClient's system-keyring integration was disabled because the keyring "
          "rejected the request. Re-enable it in Settings once your keyring is available."
          "\n\nError: %s"),
#endif
        libsecret_err_msg != NULL ? libsecret_err_msg : _("unknown error"));

    gui_misc_send_notification (G_APPLICATION (self),
                                _("Secret Service disabled"),
                                body);
}

typedef struct {
    GWeakRef app_ref;
    guint lock_generation;
    /* The database this async work was started for. A reply whose path no
     * longer matches the active db_data is stale (the user switched database
     * or the target was replaced) and must be discarded. */
    gchar *db_path;
    GCancellable *lookup;
} ApplicationAsyncContext;

static ApplicationAsyncContext *
application_async_context_new (OTPClientApplication *self)
{
    ApplicationAsyncContext *ctx = g_new0 (ApplicationAsyncContext, 1);
    g_weak_ref_init (&ctx->app_ref, self);
    ctx->lock_generation = self->lock_generation;
    ctx->db_path = g_strdup (self->db_data != NULL ? self->db_data->db_path : NULL);
    return ctx;
}

static void
application_async_context_free (ApplicationAsyncContext *ctx)
{
    if (ctx == NULL)
        return;
    g_weak_ref_clear (&ctx->app_ref);
    g_free (ctx->db_path);
    g_clear_object (&ctx->lookup);
    g_free (ctx);
}

static void on_secret_lookup_done (GObject *source, GAsyncResult *result, gpointer user_data);

static void
request_keyring_unlock (OTPClientApplication *self)
{
    if (self->keyring_cancellable != NULL)
        g_cancellable_cancel (self->keyring_cancellable);
    g_clear_object (&self->keyring_cancellable);
    self->keyring_cancellable = g_cancellable_new ();
    ApplicationAsyncContext *ctx = application_async_context_new (self);
    ctx->lookup = g_object_ref (self->keyring_cancellable);
    secret_password_lookup (OTPCLIENT_SCHEMA, ctx->lookup,
                            on_secret_lookup_done, ctx,
                            "string", ctx->db_path, NULL);
}

typedef struct {
    GWeakRef app_ref;
    gboolean clear_legacy_on_success;
    /* Set only by the relocation path: the db_path the entry used to be keyed
     * by. Dropped once the password is safely under the new key, never before,
     * so a failed store cannot leave the only copy nowhere. */
    gchar   *clear_path_on_success;
    /* Set when the store was started under a g_application_hold, so the
     * process outlives a password change whose window was closed. */
    gboolean release_app_hold;
} StorePasswordContext;

static gboolean
password_bytes_equal (const gchar *a,
                      const gchar *b)
{
    if (a == NULL || b == NULL)
        return FALSE;

    gsize a_len = strlen (a);
    gsize b_len = strlen (b);
    volatile guchar result = (a_len != b_len);
    gsize cmp_len = (a_len < b_len) ? a_len : b_len;
    for (gsize i = 0; i < cmp_len; i++)
        result |= ((const volatile guchar *) a)[i] ^ ((const volatile guchar *) b)[i];

    return result == 0;
}

static void
on_password_stored_gui (GObject      *source         __attribute__((unused)),
                        GAsyncResult *result,
                        gpointer      user_data)
{
    StorePasswordContext *ctx = user_data;
    g_autoptr (OTPClientApplication) self = g_weak_ref_get (&ctx->app_ref);
    const gboolean clear_legacy = ctx->clear_legacy_on_success;
    const gboolean release_app_hold = ctx->release_app_hold;
    g_autofree gchar *clear_path = g_steal_pointer (&ctx->clear_path_on_success);
    g_weak_ref_clear (&ctx->app_ref);
    g_free (ctx);

    GError *err = NULL;
    secret_password_store_finish (result, &err);

    if (err != NULL) {
        /* Both cleanups below are conditional on the store having worked, so
         * an entry the user still needs survives the failure. */
        if (self != NULL)
            application_disable_secret_service_runtime (self, err->message);
        g_error_free (err);
    } else {
        if (clear_legacy)
            otpclient_secret_clear_legacy_async ();

        /* The keyring is keyed by absolute path, so a database that moved
         * leaves its old entry behind: unreachable, and still holding the
         * password. NULL user_data keeps a failure to a warning, as with the
         * legacy clear. */
        if (clear_path != NULL)
            secret_password_clear (OTPCLIENT_SCHEMA, NULL,
                                   on_password_cleared, NULL,
                                   "string", clear_path,
                                   NULL);
    }

    /* Matches the hold taken when a committed password change started this
     * store; the process may exit now if its window was closed meanwhile. */
    if (release_app_hold && self != NULL) {
        self->pending_password_stores--;
        g_application_release (G_APPLICATION (self));
        quit_if_ready (self);
    }
}

typedef struct {
    DatabaseData *db_data;
    gchar *password;
    guint lock_generation;
} PasswordChangeTaskData;

static void
password_change_task_data_free (gpointer data)
{
    PasswordChangeTaskData *td = data;
    database_data_free (td->db_data);
    if (td->password != NULL) {
        explicit_bzero (td->password, strlen (td->password));
        gcry_free (td->password);
    }
    g_free (td);
}

static void
password_change_thread (GTask *task, gpointer source, gpointer task_data,
                        GCancellable *cancellable)
{
    (void) source;
    (void) cancellable;
    PasswordChangeTaskData *td = task_data;
    GError *err = NULL;
    if (db_change_password (td->db_data, td->password, &err))
        g_task_return_boolean (task, TRUE);
    else
        g_task_return_error (task, err != NULL ? err :
            g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED,
                                 "Could not change the database password."));
}

static void
present_password_change_error (OTPClientApplication *self, const gchar *message)
{
    if (self->window == NULL || self->app_locked || self->db_data == NULL)
        return;
    PasswordDialog *dialog = password_dialog_new (PASSWORD_MODE_CHANGE,
                                                   on_change_password_received,
                                                   self);
    password_dialog_set_initial_error (dialog, message);
    adw_dialog_present (ADW_DIALOG (dialog), GTK_WIDGET (self->window));
}

static void
on_password_change_done (GObject *source, GAsyncResult *result, gpointer user_data)
{
    (void) user_data;
    OTPClientApplication *self = OTPCLIENT_APPLICATION (source);
    GTask *task = G_TASK (result);
    PasswordChangeTaskData *td = g_task_get_task_data (task);
    GError *err = NULL;
    gboolean success = g_task_propagate_boolean (task, &err);
    gboolean store_password = success && self->use_secret_service;
    /* Reserve the store before releasing the database operation: a pending
     * Quit must not exit between the committed write and its keyring update. */
    if (store_password) {
        self->pending_password_stores++;
        g_application_hold (G_APPLICATION (self));
    }
    otpclient_application_end_database_operation (self, td->db_data);
    gboolean current_session = td->lock_generation == self->lock_generation &&
        self->db_data == td->db_data && !self->app_locked;
    if (!success) {
        g_warning ("Failed to update database with new password: %s",
                   err != NULL ? err->message : "unknown error");
        if (current_session) {
            present_password_change_error (self,
                err != NULL ? err->message : _("Could not change the database password."));
        } else {
            /* The dialog closed when the job started and the app has locked
             * since; without this the user would assume the new password. */
            gui_misc_send_notification (G_APPLICATION (self),
                _("Password change failed"),
                err != NULL ? err->message : _("The database still uses its previous password."));
        }
        g_clear_error (&err);
        return;
    }
    if (current_session && self->window != NULL)
        otpclient_window_show_error_toast (self->window, _("Database password changed"));
    /* A lock invalidates UI work, but a committed password must still reach
     * the keyring. Ending the operation may already have purged the live key;
     * the task owns the password and database until this callback returns. */
    if (store_password) {
        StorePasswordContext *ctx = g_new0 (StorePasswordContext, 1);
        g_weak_ref_init (&ctx->app_ref, self);
        /* Released in on_password_stored_gui: the keyring update must finish
         * even if the last window was closed during the change. */
        ctx->release_app_hold = TRUE;
        secret_password_store (OTPCLIENT_SCHEMA,
                               SECRET_COLLECTION_DEFAULT,
                               "OTPClient database password",
                               td->password,
                               NULL,
                               on_password_stored_gui,
                               ctx,
                               "string", td->db_data->db_path,
                               NULL);
    }
}

static gboolean
on_change_password_received (const gchar  *current_password,
                             const gchar  *password,
                             gchar       **error_message,
                             gpointer      user_data)
{
    OTPClientApplication *self = OTPCLIENT_APPLICATION (user_data);
    if (password == NULL || self->db_data == NULL || self->app_locked)
        return FALSE;
    if (self->unlock_in_progress || self->database_operation_in_progress) {
        if (error_message != NULL)
            *error_message = g_strdup (_("Another database operation is already in progress"));
        return FALSE;
    }
    if (!password_bytes_equal (current_password, self->db_data->key)) {
        if (error_message != NULL)
            *error_message = g_strdup (_("Current password is incorrect"));
        return FALSE;
    }
    if (!otpclient_application_begin_database_operation (self, self->db_data)) {
        if (error_message != NULL)
            *error_message = g_strdup (_("Another database operation is already in progress"));
        return FALSE;
    }

    gsize len = strlen (password);
    gchar *secure_password = gcry_calloc_secure (len + 1, 1);
    if (secure_password == NULL) {
        otpclient_application_end_database_operation (self, self->db_data);
        if (error_message != NULL)
            *error_message = g_strdup (_("Secure memory is exhausted"));
        return FALSE;
    }
    memcpy (secure_password, password, len);
    PasswordChangeTaskData *td = g_new0 (PasswordChangeTaskData, 1);
    td->db_data = database_data_ref (self->db_data);
    td->password = secure_password;
    td->lock_generation = self->lock_generation;
    GTask *task = g_task_new (self, NULL, on_password_change_done, NULL);
    g_task_set_task_data (task, td, password_change_task_data_free);
    g_task_run_in_thread (task, password_change_thread);
    g_object_unref (task);
    return TRUE;
}

static void
otpclient_application_change_pwd (GSimpleAction *simple,
                                   GVariant      *parameter,
                                   gpointer       user_data)
{
    (void) simple;
    (void) parameter;

    OTPClientApplication *self = OTPCLIENT_APPLICATION (user_data);
    if (self->db_data == NULL || self->app_locked ||
        self->unlock_in_progress || self->database_operation_in_progress)
        return;

    PasswordDialog *dlg = password_dialog_new (PASSWORD_MODE_CHANGE,
                                               on_change_password_received,
                                               self);
    adw_dialog_present (ADW_DIALOG (dlg), GTK_WIDGET (self->window));
}

static void
otpclient_application_db_info (GSimpleAction *simple,
                                GVariant      *parameter,
                                gpointer       user_data)
{
    (void) simple;
    (void) parameter;

    OTPClientApplication *self = OTPCLIENT_APPLICATION (user_data);
    if (self->db_data == NULL || self->app_locked ||
        self->unlock_in_progress || self->database_operation_in_progress)
        return;

    DbInfoDialog *dlg = db_info_dialog_new (self->db_data);
    adw_dialog_present (ADW_DIALOG (dlg), GTK_WIDGET (self->window));
}

static void
otpclient_application_kdf_settings (GSimpleAction *simple,
                                     GVariant      *parameter,
                                     gpointer       user_data)
{
    (void) simple;
    (void) parameter;

    OTPClientApplication *self = OTPCLIENT_APPLICATION (user_data);
    if (self->db_data == NULL || self->app_locked ||
        self->unlock_in_progress || self->database_operation_in_progress)
        return;

    KdfDialog *dlg = kdf_dialog_new (self->db_data);
    adw_dialog_present (ADW_DIALOG (dlg), GTK_WIDGET (self->window));
}

static gboolean
version_xy_less_than (const gchar *a,
                      const gchar *b)
{
    gint ax = 0, ay = 0, bx = 0, by = 0;
    /* If either parse fails (malformed last-seen-version) treat as "no
     * upgrade" rather than firing a misleading What's New dialog. */
    if (sscanf (a, "%d.%d", &ax, &ay) != 2)
        return FALSE;
    if (sscanf (b, "%d.%d", &bx, &by) != 2)
        return FALSE;
    return (ax < bx) || (ax == bx && ay < by);
}

static void
otpclient_application_whats_new (GSimpleAction *simple,
                                  GVariant      *parameter,
                                  gpointer       user_data)
{
    (void) simple;
    (void) parameter;

    OTPClientApplication *self = OTPCLIENT_APPLICATION (user_data);
    WhatsNewDialog *dlg = whats_new_dialog_new (FALSE);
    adw_dialog_present (ADW_DIALOG (dlg), GTK_WIDGET (self->window));
}

static void
populate_window_from_db (OTPClientApplication *self)
{
    if (self->db_data == NULL || self->db_data->in_memory_json_data == NULL)
        return;
    /* Window can be NULL if it was destroyed while the unlock thread was
     * still running (150-300 ms Argon2id derive). Bail rather than deref. */
    if (self->window == NULL)
        return;

    GListStore *store = otpclient_window_get_otp_store (self->window);
    if (store == NULL)
        return;

    g_list_store_remove_all (store);

    json_t *json_db = self->db_data->in_memory_json_data;
    gsize index;
    json_t *obj;

    json_array_foreach (json_db, index, obj)
    {
        const gchar *type = json_string_value (json_object_get (obj, "type"));
        const gchar *label = json_string_value (json_object_get (obj, "label"));
        const gchar *issuer = json_string_value (json_object_get (obj, "issuer"));
        const gchar *secret = json_string_value (json_object_get (obj, "secret"));
        const gchar *algo = json_string_value (json_object_get (obj, "algo"));
        guint32 digits = (guint32) json_integer_value (json_object_get (obj, "digits"));
        guint32 period = 30;
        guint64 counter = 0;

        if (digits < 4) digits = 6;

        if (type != NULL && g_ascii_strcasecmp (type, "HOTP") == 0)
            counter = (guint64) json_integer_value (json_object_get (obj, "counter"));
        else
            period = (guint32) json_integer_value (json_object_get (obj, "period"));

        if (period < 1) period = 30;

        OTPEntry *entry = otp_entry_new (label, issuer, NULL,
                                          type ? type : "TOTP",
                                          period, counter,
                                          algo ? algo : "SHA1",
                                          digits, secret);
        const gchar *group = json_string_value (json_object_get (obj, "group"));
        if (group != NULL)
            otp_entry_set_group (entry, group);

        otp_entry_update_otp (entry);

        g_list_store_append (store, entry);
        g_object_unref (entry);
    }

    otpclient_window_rebuild_groups (self->window);
    otpclient_window_set_db_actions_enabled (self->window, TRUE);
}

static void
otpclient_application_activate (GApplication *application)
{
    OTPClientApplication *self = OTPCLIENT_APPLICATION(application);

    if (self->pending_start_hidden)
    {
        /* One shot. The next activate, whether it is a second `otpclient` from
         * a terminal or the tray's Show item, presents the window: that is also
         * the user-discoverable recovery from a hidden window whose tray icon
         * never appeared. */
        self->pending_start_hidden = FALSE;
        return;
    }

    otpclient_application_present_window (self);
}

static gboolean on_password_received (const gchar  *current_password,
                                      const gchar  *password,
                                      gchar       **error_message,
                                      gpointer      user_data);

/* Does this path live on the Flatpak document portal's FUSE mount, i.e. is it a
 * database the user picked from outside the sandbox? */
static gboolean
db_path_is_document_portal (const gchar *db_path)
{
    if (db_path == NULL)
        return FALSE;

    g_autofree gchar *doc_dir = g_strconcat (g_get_user_runtime_dir (), "/doc/", NULL);
    if (g_str_has_prefix (db_path, doc_dir))
        return TRUE;

    /* XDG_RUNTIME_DIR can be unset or point somewhere else; the mount itself is
     * always at /run/user/<uid>/doc. */
    g_autofree gchar *by_uid = g_strdup_printf ("/run/user/%u/doc/", (guint) getuid ());
    return g_str_has_prefix (db_path, by_uid);
}

static void
on_db_missing_response (AdwAlertDialog *dialog,
                        const gchar    *response,
                        gpointer        user_data)
{
    if (g_strcmp0 (response, "locate") != 0)
        return;

    /* Attached by present_db_missing_dialog: the path the sidebar still lists
     * this database under, so the file the user picks takes over that entry
     * instead of arriving as a second row pointing at the same database. */
    const gchar *old_path = g_object_get_data (G_OBJECT (dialog), "db-path");
    otpclient_window_present_open_database (OTPCLIENT_WINDOW (user_data), old_path);
}

static void
present_db_missing_dialog (OTPClientWindow *win,
                           const gchar     *db_name,
                           const gchar     *db_path)
{
    if (win == NULL)
        return;

    /* A database reached through the document portal can stop resolving while
     * the file itself is untouched. The portal keys each exported file on the
     * device and inode numbers of its parent, and anonymous device numbers
     * (btrfs, ZFS, NFS, overlayfs, LVM-thin) are reassigned on every boot, so
     * after a reboot the doc directory no longer matches and the path 404s.
     * xdg-desktop-portal 1.22.0 switched to a file handle and is immune; every
     * older host, which includes Debian stable and Ubuntu LTS, is not.
     *
     * Telling that user the file "may have been moved or deleted" sends them
     * looking for a file that is exactly where they left it, and neither of the
     * two suggestions recovers it. Picking the file again through the chooser
     * mints a fresh doc id and is the only thing that works, so offer it. */
    gboolean lost_access = db_path_is_document_portal (db_path);

    g_autofree gchar *body = lost_access
        ? g_strdup_printf (
            _("“%s” is no longer reachable at:\n%s\n\n"
              "The file itself is most likely fine. This happens when the sandbox "
              "loses access to a file kept outside it, usually after a reboot. "
              "Select the database again to restore access."),
            db_name != NULL ? db_name : "",
            db_path != NULL ? db_path : "")
        : g_strdup_printf (
            _("“%s” could not be found at:\n%s\n\n"
              "The file may have been moved or deleted. "
              "Use the sidebar to switch to a different database, "
              "or right-click the missing entry to remove it from the list."),
            db_name != NULL ? db_name : "",
            db_path != NULL ? db_path : "");

    AdwAlertDialog *dialog = ADW_ALERT_DIALOG (
        adw_alert_dialog_new (lost_access ? _("Database No Longer Accessible")
                                          : _("Database File Not Found"), body));

    if (lost_access) {
        adw_alert_dialog_add_response (dialog, "cancel", _("Cancel"));
        adw_alert_dialog_add_response (dialog, "locate", _("Locate…"));
        adw_alert_dialog_set_response_appearance (dialog, "locate", ADW_RESPONSE_SUGGESTED);
        adw_alert_dialog_set_default_response (dialog, "locate");
        adw_alert_dialog_set_close_response (dialog, "cancel");
        g_object_set_data_full (G_OBJECT (dialog), "db-path", g_strdup (db_path), g_free);
        g_signal_connect_object (dialog, "response", G_CALLBACK (on_db_missing_response),
                                 win, 0);
    } else {
        adw_alert_dialog_add_response (dialog, "ok", _("OK"));
        adw_alert_dialog_set_default_response (dialog, "ok");
        adw_alert_dialog_set_close_response (dialog, "ok");
    }

    adw_dialog_present (ADW_DIALOG (dialog), GTK_WIDGET (win));
}

static void
unlock_db_thread (GTask        *task,
                  gpointer      source_object,
                  gpointer      task_data,
                  GCancellable *cancellable)
{
    (void) source_object;
    (void) cancellable;
    DatabaseData *db_data = task_data;
    GError *err = NULL;
    load_db (db_data, &err);
    if (err != NULL)
        g_task_return_error (task, err);
    else
        g_task_return_boolean (task, TRUE);
}

static void
on_unlock_done (GObject      *source_object,
                GAsyncResult *result,
                gpointer      user_data)
{
    (void) source_object;
    ApplicationAsyncContext *ctx = user_data;
    guint attempt_generation = ctx->lock_generation;
    g_autoptr (OTPClientApplication) self = g_weak_ref_get (&ctx->app_ref);
    application_async_context_free (ctx);

    GError *err = NULL;
    g_task_propagate_boolean (G_TASK (result), &err);

    if (self == NULL) {
        g_clear_error (&err);
        return;
    }

    /* The worker has returned and is no longer reading db_data, so it is
     * safe again for the window to swap or free it. Clear up-front so
     * every early-return path below uncovers the lock automatically. */
    self->unlock_in_progress = FALSE;

    /* A new lock request arrived after this worker started. The worker could
     * not be cancelled safely while libgcrypt was using db_data, so discard
     * everything it produced before any UI model is repopulated. */
    if (attempt_generation != self->lock_generation) {
        g_clear_error (&err);
        database_data_purge_secrets (self->db_data);
        if (self->window != NULL) {
            otpclient_window_secure_lock_cleanup (self->window);
            otpclient_window_hide_loading (self->window);
            lock_app_present_unlock_dialog (self);
        }
        return;
    }
    if (err != NULL)
    {
        g_warning ("Failed to load database: %s", err->message);

        if (self->window != NULL)
            otpclient_window_hide_loading (self->window);

        /* Race: file vanished between init_database()'s validation and the
         * unlock thread reading it. Mark the sidebar entry, drop db_data so
         * update_empty_state() routes to "no-db", and surface the same
         * dialog as the startup path. */
        if (g_error_matches (err, missing_file_gquark (), MISSING_FILE_ERRCODE))
        {
            g_autofree gchar *missing_path = self->db_data != NULL
                ? g_strdup (self->db_data->db_path) : NULL;
            g_autofree gchar *missing_name = NULL;

            if (self->window != NULL && missing_path != NULL)
            {
                GListStore *store = otpclient_window_get_db_store (self->window);
                guint n = g_list_model_get_n_items (G_LIST_MODEL (store));
                for (guint i = 0; i < n; i++)
                {
                    g_autoptr (DatabaseEntry) e = g_list_model_get_item (
                        G_LIST_MODEL (store), i);
                    if (g_strcmp0 (database_entry_get_path (e), missing_path) == 0)
                    {
                        if (missing_name == NULL)
                            missing_name = g_strdup (database_entry_get_name (e));
                        database_entry_set_missing (e, TRUE);
                        break;
                    }
                }
            }

            otpclient_application_set_db_data (self, NULL);

            if (self->window != NULL)
            {
                present_db_missing_dialog (self->window, missing_name, missing_path);
                otpclient_window_hide_loading (self->window);
            }

            g_clear_error (&err);
            return;
        }

        /* Show password dialog again on wrong password. Match the domain
         * too: load_db can also return GIO errors, and G_IO_ERROR_TOO_MANY_LINKS
         * shares BAD_TAG_ERRCODE's numeric value. */
        if (g_error_matches (err, bad_tag_gquark (), BAD_TAG_ERRCODE))
        {
            /* Belt-and-braces: drop any cached derived key so a stale entry
             * (e.g. from a prior successful unlock with a since-changed file)
             * can't be returned to the next attempt via the salt-keyed cache. */
            db_invalidate_kdf_cache (self->db_data);
            gcry_free (self->db_data->key);
            self->db_data->key = NULL;
            g_clear_error (&err);

            /* The legacy entry holds the only copy of the v4 password until
             * we successfully migrate it; never clear it on a bad-password
             * attempt. The next on_secret_lookup_done will re-discover it. */
            self->migrating_legacy_keyring = FALSE;

            if (self->window != NULL)
            {
                /* While locked, keep the locked-mode chrome: re-present the
                 * unlock dialog rather than the generic decrypt dialog. Safe
                 * here because unlock_in_progress is already FALSE and the key
                 * was just cleared, so the dialog re-enters the unlock path.
                 * The dialog closed before authentication finished, so this
                 * initial error is the only feedback the retry gets: attach
                 * the reason instead of silently reopening a blank prompt. */
                if (self->app_locked)
                {
                    lock_app_present_unlock_dialog_with_error (
                        self, _("The database password was incorrect. Please try again."));
                }
                else
                {
                    PasswordDialog *dlg = password_dialog_new (PASSWORD_MODE_DECRYPT,
                                                               on_password_received,
                                                               self);
                    password_dialog_set_initial_error (
                        dlg, _("The database password was incorrect. Please try again."));
                    lock_app_install_unlock_dialog_quit (dlg, self);
                    adw_dialog_present (ADW_DIALOG (dlg), GTK_WIDGET (self->window));
                }
            }
            return;
        }

        /* Any other failure (file too big, malformed header, secmem
         * exhaustion, KDF param out-of-range, ...) is a dead-end: surface it
         * to the user instead of leaving them staring at an empty window.
         * Drop db_data so update_empty_state routes to "no-db" instead of
         * the "Unlocking…" page (which keys off in_memory_json_data == NULL);
         * the sidebar entry stays put so the user can click it to retry. */
        if (self->window != NULL)
        {
            g_autofree gchar *msg = g_strdup_printf (_("Could not open database: %s"), err->message);
            otpclient_window_show_error_toast (self->window, msg);
        }
        otpclient_application_set_db_data (self, NULL);
        self->migrating_legacy_keyring = FALSE;
        if (self->window != NULL)
            otpclient_window_refresh_content_page (self->window);
        g_clear_error (&err);
        return;
    }

    otpclient_application_store_verified_password (self, NULL);

    /* Issue #448: the password we just used came from the v4 legacy keyring
     * entry. It is now (or about to be) stored under the v5 db_path key, so
     * drop the legacy entry to keep the keyring tidy and avoid re-running
     * the fallback on future launches. Async clear: failures are surfaced
     * via on_password_cleared but do not affect the unlock outcome. */
    self->migrating_legacy_keyring = FALSE;

    /* Populate first, *then* swap out the loading page, otherwise
     * non-empty databases briefly flash the empty-state placeholder. */
    populate_window_from_db (self);
    if (self->window != NULL)
    {
        otpclient_window_hide_loading (self->window);
        otpclient_window_start_otp_timer (self->window);
        otpclient_window_sync_active_flag (self->window);

        /* Issue #464: tokens that failed validation were set aside so the rest
         * of the database could open. Tell the user they are preserved; the
         * dedicated repair dialog arrives in 5.2.0. */
        guint quarantined = db_get_quarantined_count (self->db_data);
        if (quarantined > 0)
        {
            g_autofree gchar *msg = g_strdup_printf (
                ngettext ("%u token could not be loaded and was kept for repair",
                          "%u tokens could not be loaded and were kept for repair",
                          quarantined),
                quarantined);
            otpclient_window_show_error_toast (self->window, msg);
        }
    }
    if (self->app_locked)
        lock_app_unlock (self);
}

static gboolean
on_password_received (const gchar  *current_password,
                      const gchar  *password,
                      gchar       **error_message,
                      gpointer      user_data)
{
    (void) current_password;
    (void) error_message;
    OTPClientApplication *self = OTPCLIENT_APPLICATION (user_data);

    if (password == NULL || self->db_data == NULL)
        return FALSE;

    /* A worker already owns a raw pointer to the current db_data and is
     * reading/writing it. Starting a second one (e.g. a keyring reply that
     * raced a database switch or a manual submit) would corrupt that state. */
    if (self->unlock_in_progress || self->database_operation_in_progress) {
        if (error_message != NULL)
            *error_message = g_strdup (_("Another database operation is already in progress"));
        return FALSE;
    }

    gsize pwd_len = strlen (password);
    if (self->db_data->key != NULL) {
        explicit_bzero (self->db_data->key, strlen (self->db_data->key));
        gcry_free (self->db_data->key);
        self->db_data->key = NULL;
    }
    self->db_data->key = gcry_calloc_secure (pwd_len + 1, 1);
    if (self->db_data->key == NULL) {
        if (error_message != NULL)
            *error_message = g_strdup (_("Secure memory is exhausted"));
        return FALSE;
    }
    memcpy (self->db_data->key, password, pwd_len + 1);

    /* Defense in depth: every observed caller already wipes its own buffer
     * (password-dialog gcry_free's a secmem copy, secret_password_free wipes
     * libsecret-owned memory), but wiping here guarantees no plaintext
     * survives the memcpy even if a future caller forgets. The cast
     * discards const; password is documented as caller-owned and consumed
     * by this function. */
    if (pwd_len > 0)
        explicit_bzero ((gchar *) password, pwd_len);

    if (self->window != NULL)
        otpclient_window_show_loading (self->window);

    /* Mark the unlock as in-flight before kicking off the worker. While
     * this is TRUE, the window refuses any action that would free db_data
     * (sidebar switch, Open/New DB), because the worker still holds a
     * raw pointer to it. Cleared at the top of on_unlock_done. */
    self->unlock_in_progress = TRUE;

    GTask *task = g_task_new (self, self->cancellable, on_unlock_done,
                              application_async_context_new (self));
    g_task_set_task_data (task, self->db_data, NULL);
    g_task_run_in_thread (task, unlock_db_thread);
    g_object_unref (task);
    return TRUE;
}

gboolean
otpclient_application_submit_unlock_password (OTPClientApplication *self,
                                              const gchar          *password,
                                              gchar               **error_message)
{
    g_return_val_if_fail (OTPCLIENT_IS_APPLICATION (self), FALSE);
    if (self->unlock_in_progress) {
        if (error_message != NULL)
            *error_message = g_strdup (_("The database is already being unlocked"));
        return FALSE;
    }
    if (self->database_operation_in_progress) {
        if (error_message != NULL)
            *error_message = g_strdup (_("A database encryption change is still in progress"));
        return FALSE;
    }
    return on_password_received (NULL, password, error_message, self);
}

gboolean
otpclient_application_begin_database_operation (OTPClientApplication *self,
                                                DatabaseData *db_data)
{
    g_return_val_if_fail (OTPCLIENT_IS_APPLICATION (self), FALSE);
    if (db_data == NULL || self->db_data != db_data || self->app_locked ||
        self->unlock_in_progress || self->database_operation_in_progress ||
        self->quit_requested)
        return FALSE;
    self->database_operation_in_progress = TRUE;
    self->purge_after_database_operation = FALSE;
    /* Closing the last window must not end the process mid-write: the job
     * would die between the new password reaching disk and the keyring. */
    g_application_hold (G_APPLICATION (self));
    if (self->window != NULL)
        otpclient_window_set_db_actions_enabled (self->window, FALSE);
    return TRUE;
}

void
otpclient_application_end_database_operation (OTPClientApplication *self,
                                              DatabaseData *db_data)
{
    g_return_if_fail (OTPCLIENT_IS_APPLICATION (self));
    if (!self->database_operation_in_progress || self->db_data != db_data)
        return;
    self->database_operation_in_progress = FALSE;
    if (self->purge_after_database_operation) {
        self->purge_after_database_operation = FALSE;
        database_data_purge_secrets (self->db_data);
    }
    if (!self->app_locked && self->window != NULL)
        otpclient_window_set_db_actions_enabled (self->window, TRUE);
    g_application_release (G_APPLICATION (self));
    quit_if_ready (self);
}

gboolean
otpclient_application_is_database_operation_in_progress (OTPClientApplication *self)
{
    g_return_val_if_fail (OTPCLIENT_IS_APPLICATION (self), FALSE);
    return self->database_operation_in_progress;
}

void
otpclient_application_purge_secrets (OTPClientApplication *self)
{
    g_return_if_fail (OTPCLIENT_IS_APPLICATION (self));
    self->lock_generation++;

    /* If a worker is active it owns a raw db_data pointer. Its completion
     * observes the generation mismatch and performs the purge safely. */
    if (self->database_operation_in_progress)
        self->purge_after_database_operation = TRUE;
    else if (!self->unlock_in_progress)
        database_data_purge_secrets (self->db_data);
}

static void
on_secret_lookup_done (GObject      *source,
                       GAsyncResult *result,
                       gpointer      user_data)
{
    (void) source;
    ApplicationAsyncContext *ctx = user_data;
    guint lookup_generation = ctx->lock_generation;
    g_autofree gchar *lookup_path = g_strdup (ctx->db_path);
    g_autoptr (OTPClientApplication) self = g_weak_ref_get (&ctx->app_ref);
    g_autoptr (GCancellable) lookup = g_steal_pointer (&ctx->lookup);
    application_async_context_free (ctx);

    GError *err = NULL;
    gchar *password = secret_password_lookup_finish (result, &err);

    if (self == NULL || lookup != self->keyring_cancellable)
    {
        if (password != NULL)
            secret_password_free (password);
        g_clear_error (&err);
        return;
    }
    g_clear_object (&self->keyring_cancellable);
    if (lookup_generation != self->lock_generation) {
        if (password != NULL)
            secret_password_free (password);
        g_clear_error (&err);
        return;
    }
    /* The reply is for a database that is no longer the active one. It must
     * not be fed to on_password_received: that would replace the active
     * database's key and start a worker against the wrong db_data. */
    if (g_strcmp0 (lookup_path, self->db_data != NULL ? self->db_data->db_path : NULL) != 0) {
        if (password != NULL)
            secret_password_free (password);
        g_clear_error (&err);
        return;
    }

    if (!self->use_secret_service || g_cancellable_is_cancelled (lookup)) {
        if (password != NULL)
            secret_password_free (password);
        g_clear_error (&err);
        if (!self->unlock_in_progress && !otpclient_application_is_db_unlocked (self))
            lock_app_present_unlock_dialog (self);
        return;
    }
#ifndef IS_FLATPAK
    /* In Flatpak cancelling the portal prompt also returns CANCELLED. The
     * app's own cancellations were handled above. A portal refusal must fall
     * through to manual unlock and must not trigger another store prompt. */
    if (g_error_matches (err, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    {
        if (password != NULL)
            secret_password_free (password);
        g_clear_error (&err);
        return;
    }
#endif

    if (password != NULL)
    {
        self->migrating_legacy_keyring = FALSE;
        on_password_received (NULL, password, NULL, self);
        secret_password_free (password);
        g_clear_error (&err);
        return;
    }

    /* Issue #448: v5 keys keyring entries by absolute db_path; pre-5.0 used
     * a fixed "main_pwd" attribute. If the primary lookup returned "not
     * stored" (NULL with no error), try the legacy entry before falling
     * back to the password dialog. The sync call here is acceptable: it
     * only runs on the (rare) failure path, and a successful unlock then
     * migrates the entry over via on_unlock_done. */
    if (err == NULL)
    {
        GError *legacy_err = NULL;
        gchar *legacy_pwd = otpclient_secret_lookup_legacy_only (&legacy_err);
        if (legacy_err != NULL)
            g_clear_error (&legacy_err);
        if (legacy_pwd != NULL)
        {
            self->migrating_legacy_keyring = TRUE;
            on_password_received (NULL, legacy_pwd, NULL, self);
            secret_password_free (legacy_pwd);
            return;
        }
    }

    /* password == NULL: distinguish "not stored" (err == NULL, normal) from
     * "keyring is broken" (err != NULL). For the broken case, disable the
     * setting so we don't keep hitting the same failure on every launch
     * (issue #446). In both cases, fall through to the password dialog so
     * the user can still unlock. */
    if (err != NULL)
    {
        application_disable_secret_service_runtime (self, err->message);
        g_clear_error (&err);
    }

    self->migrating_legacy_keyring = FALSE;
    if (self->window != NULL)
    {
        PasswordDialog *dlg = password_dialog_new (PASSWORD_MODE_DECRYPT,
                                                   on_password_received,
                                                   self);
        lock_app_install_unlock_dialog_quit (dlg, self);
        adw_dialog_present (ADW_DIALOG (dlg), GTK_WIDGET (self->window));
    }
}

/* Issue #448: pre-5.0 stored the keyring password under the fixed
 * "main_pwd" attribute and shipped secret-service=TRUE by default. v5
 * keys keyring entries by absolute db_path and defaults secret-service to
 * FALSE. Upgraders therefore lose auto-unlock and look at a fresh password
 * prompt with no idea what changed. On the first launch where the
 * migration has not yet run, probe the keyring for a legacy entry; if one
 * exists and the user has not explicitly chosen a value for the
 * secret-service setting, flip it ON so the per-launch fallback in
 * on_secret_lookup_done can recover the password. Always set the flag
 * afterward so we never probe twice on the same profile. */
static void
maybe_migrate_v4_secret_service (OTPClientApplication *self)
{
    if (self->settings == NULL)
        return;
    if (g_settings_get_boolean (self->settings, "secret-service-v4-migrated"))
        return;

    GVariant *user_value = g_settings_get_user_value (self->settings, "secret-service");
    gboolean inheriting_default = (user_value == NULL);
    if (user_value != NULL)
        g_variant_unref (user_value);

    if (inheriting_default && otpclient_secret_legacy_entry_exists ()) {
        g_message ("Detected pre-5.0 secret-service entry; auto-enabling Secret Service integration");
        otpclient_application_set_use_secret_service (self, TRUE);
    }

    g_settings_set_boolean (self->settings, "secret-service-v4-migrated", TRUE);
}

/* Ask for the key that decrypts the database self->db_data points at, either
 * from the keyring or from the user. Split out of init_database_prepare so a
 * start-minimized launch can stop before it: the password dialog would attach
 * to a window that was never shown, and even the keyring lookup can prompt
 * (kwallet, or a keyring PAM did not unlock). */
static void
init_database_request_key (OTPClientApplication *self)
{
    self->unlock_deferred = FALSE;

    if (self->use_secret_service)
    {
        request_keyring_unlock (self);
    }
    else
    {
        PasswordDialog *dlg = password_dialog_new (PASSWORD_MODE_DECRYPT,
                                                   on_password_received,
                                                   self);
        lock_app_install_unlock_dialog_quit (dlg, self);
        adw_dialog_present (ADW_DIALOG (dlg), GTK_WIDGET (self->window));
    }
}

/* Everything up to, but not including, asking for the key. Returns TRUE when
 * self->db_data is set up and a key is the only thing missing; FALSE when there
 * is nothing to unlock (no databases configured, crypto init failed, or the
 * primary database is missing, which reports itself). */
static gboolean
init_database_prepare (OTPClientApplication *self)
{
    gint32 memlock_value = 0;
    gint32 memlock_status = set_memlock_value (&memlock_value);

    if (memlock_status == MEMLOCK_ERR)
    {
        g_warning ("Could not retrieve memlock value");
        memlock_value = DEFAULT_MEMLOCK_VALUE;
    }

    gchar *init_err = init_libs (memlock_value);
    if (init_err != NULL)
    {
        g_warning ("Failed to initialize crypto libraries: %s", init_err);
        g_free (init_err);
        return FALSE;
    }

    /* Load the full database list (handles v4 migration) */
    g_autoptr (GPtrArray) db_list = gui_misc_get_db_list ();
    if (db_list == NULL || db_list->len == 0)
    {
        g_info ("No databases configured yet");
        return FALSE;
    }

    /* Populate sidebar with all known databases */
    otpclient_window_load_databases (self->window, db_list);

    /* Find and select the primary database */
    g_autofree gchar *primary_path = gui_misc_get_db_path_from_cfg ();
    gint primary_index = 0;
    if (primary_path != NULL) {
        for (guint i = 0; i < db_list->len; i++) {
            DatabaseEntry *entry = g_ptr_array_index (db_list, i);
            if (g_strcmp0 (database_entry_get_path (entry), primary_path) == 0) {
                primary_index = (gint)i;
                break;
            }
        }
    }
    otpclient_window_select_database (self->window, primary_index);

    /* Validate every entry against the filesystem so missing files surface
     * in the sidebar (warning icon + dim style). The sidebar's db_store
     * holds different DatabaseEntry objects than db_list - check the
     * sidebar's copy of the primary entry below. */
    GListStore *sidebar_store = otpclient_window_get_db_store (self->window);
    gui_misc_validate_databases (sidebar_store);

    g_autoptr (DatabaseEntry) primary_sidebar_entry = g_list_model_get_item (
        G_LIST_MODEL (sidebar_store), (guint)primary_index);
    if (primary_sidebar_entry != NULL && database_entry_get_missing (primary_sidebar_entry))
    {
        if (self->pending_start_hidden)
        {
            /* Nothing is on screen to attach it to yet; the funnel presents it. */
            g_clear_pointer (&self->pending_db_missing_name, g_free);
            g_clear_pointer (&self->pending_db_missing_path, g_free);
            self->pending_db_missing_name = g_strdup (database_entry_get_name (primary_sidebar_entry));
            self->pending_db_missing_path = g_strdup (database_entry_get_path (primary_sidebar_entry));
        }
        else
        {
            present_db_missing_dialog (self->window,
                                       database_entry_get_name (primary_sidebar_entry),
                                       database_entry_get_path (primary_sidebar_entry));
        }
        return FALSE;
    }

    /* Set up the primary database for decryption */
    DatabaseEntry *primary_entry = g_ptr_array_index (db_list, primary_index);
    const gchar *db_path = database_entry_get_path (primary_entry);

    self->db_data = database_data_new (db_path, memlock_value);

    maybe_migrate_v4_secret_service (self);

    return TRUE;
}

static void
init_database (OTPClientApplication *self)
{
    if (init_database_prepare (self))
        init_database_request_key (self);
}

void
otpclient_application_present_window (OTPClientApplication *self)
{
    g_return_if_fail (OTPCLIENT_IS_APPLICATION (self));

    /* The weak pointer nulls on destroy. Reachable now that "closed with no
     * tray, then activated remotely" is a real sequence. */
    if (self->window == NULL)
        return;

    gtk_widget_set_visible (GTK_WIDGET (self->window), TRUE);
    gtk_window_present (GTK_WINDOW (self->window));

#ifdef ENABLE_MINIMIZE_TO_TRAY
    /* The tray's "we tucked it away" flag is what arms both the stranded-window
     * deadline and the un-hide on a lost panel, and only the tray's own show
     * path used to clear it. Everything else that puts the window back on
     * screen arrives here: a second otpclient invocation, a search-provider
     * activation, a D-Bus activate. */
    otpclient_tray_notify_window_shown (self);
#endif

    if (self->pending_db_missing_path != NULL)
    {
        g_autofree gchar *name = g_steal_pointer (&self->pending_db_missing_name);
        g_autofree gchar *path = g_steal_pointer (&self->pending_db_missing_path);
        present_db_missing_dialog (self->window, name, path);
    }

    /* Deferred from a hidden start: this is the first moment there is a window
     * to attach a prompt to.
     *
     * Through init_database_request_key when the keyring is in play, because
     * that is the only thing in the codebase that reads use_secret_service and
     * calls secret_password_lookup. Going straight to the unlock dialog meant
     * that start-at-login together with "store the password in the keyring",
     * the one combination start-at-login exists for, asked for the master
     * password on the first tray click of every session and never once
     * consulted the keyring it was told to use.
     *
     * The locked state is not in the way: it is only how a hidden start parks a
     * database it has deliberately not asked for a key yet, and on_unlock_done
     * lifts it as readily for a key that came from the keyring as for one that
     * came from the dialog. Without the keyring there is nothing to consult, so
     * the locked-mode unlock dialog it is. */
    if (self->unlock_deferred)
    {
        self->unlock_deferred = FALSE;
        if (self->db_data != NULL && self->use_secret_service)
            init_database_request_key (self);
        else
            lock_app_present_unlock_dialog (self);
    }

    /* Was in startup(), where it presented a dialog on a window that had not
     * been presented yet. Note that last-seen-version is written whether or not
     * the dialog is shown, so skipping this on a hidden start without moving it
     * would burn that version's release notes forever. */
    if (!self->whats_new_checked && self->settings != NULL)
    {
        self->whats_new_checked = TRUE;

        g_autofree gchar *last_seen = g_settings_get_string (self->settings, "last-seen-version");
        if (last_seen == NULL || last_seen[0] == '\0')
        {
            WhatsNewDialog *dlg = whats_new_dialog_new (TRUE);
            adw_dialog_present (ADW_DIALOG (dlg), GTK_WIDGET (self->window));
        }
        else if (version_xy_less_than (last_seen, PROJECT_VER))
        {
            WhatsNewDialog *dlg = whats_new_dialog_new (FALSE);
            adw_dialog_present (ADW_DIALOG (dlg), GTK_WIDGET (self->window));
        }
        g_settings_set_string (self->settings, "last-seen-version", PROJECT_VER);
    }
}

void
otpclient_application_request_quit (OTPClientApplication *self)
{
    g_return_if_fail (OTPCLIENT_IS_APPLICATION (self));
    if (self->window != NULL)
        otpclient_window_clear_clipboard_now (self->window);
    self->quit_requested = TRUE;
    quit_if_ready (self);
}

static gboolean
otpclient_application_signal_quit (gpointer user_data)
{
    otpclient_application_request_quit (OTPCLIENT_APPLICATION (user_data));
    return G_SOURCE_REMOVE;
}

static void
otpclient_application_shutdown (GApplication *application)
{
    /* Clear only clipboard content still owned by this window. */
    OTPClientApplication *self = OTPCLIENT_APPLICATION (application);
    if (self->window != NULL)
        otpclient_window_clear_clipboard_now (self->window);
    G_APPLICATION_CLASS (otpclient_application_parent_class)->shutdown (application);
}

/* Without G_APPLICATION_HANDLES_COMMAND_LINE the options dict is parsed in the
 * process that was launched and never travels to the primary instance, so this
 * only ever sets a flag on a process that is about to run startup() itself. The
 * emission order is handle-local-options -> startup -> activate. */
static gint
otpclient_application_handle_local_options (GApplication *application,
                                            GVariantDict *options)
{
    OTPClientApplication *self = OTPCLIENT_APPLICATION (application);

    if (g_variant_dict_contains (options, "start-minimized") ||
        g_variant_dict_contains (options, "start-minimised"))
        self->start_minimized_override = TRUE;

    /* -1 means carry on with the normal startup. */
    return G_APPLICATION_CLASS (otpclient_application_parent_class)
             ->handle_local_options (application, options);
}

/* Should this launch keep the window hidden? Resolved once, in startup(), so
 * activate() only has a boolean to consume. */
static gboolean
resolve_start_hidden (OTPClientApplication *self)
{
    if (!self->start_minimized_override && !self->start_minimized)
        return FALSE;

#ifdef ENABLE_MINIMIZE_TO_TRAY
    /* Hard dependency, not cosmetic: tray_publish() returns early when
     * minimize-to-tray is off, so tray_unpublish() is never reached either and
     * nothing would ever un-hide the window. */
    if (!self->minimize_to_tray)
    {
        g_debug ("Ignoring start-minimized: minimize to tray is disabled");
        return FALSE;
    }

    /* The synchronous probe, not otpclient_tray_is_available(): this runs
     * inside startup(), a few statements after otpclient_tray_init, and
     * g_bus_watch_name cannot have answered yet without a main-loop iteration.
     * The availability accessor therefore still says UNKNOWN, which reads as
     * "maybe" and passed this check every time, so a session with no watcher at
     * all showed nothing for the ten seconds the tray's deadline takes to give
     * up. One round trip to the bus daemon, only on a start-minimized launch,
     * buys the answer now. */
    if (!otpclient_tray_watcher_present_sync ())
    {
        g_debug ("Ignoring start-minimized: no system tray on this session");
        return FALSE;
    }

    return TRUE;
#else
    /* The option stays registered in builds without tray support so stale
     * autostart entries and scripts keep parsing, but there is nowhere to hide. */
    g_message ("Ignoring start-minimized: this build has no system tray support");
    return FALSE;
#endif
}

static void
apply_secret_service_setting (OTPClientApplication *self, gboolean enabled)
{
    if (self->use_secret_service == enabled)
        return;
    self->use_secret_service = enabled;
    if (!enabled && self->keyring_cancellable != NULL)
        g_cancellable_cancel (self->keyring_cancellable);
    if (self->window != NULL)
        otpclient_window_invalidate_cross_db (self->window);
}

static void
on_secret_service_setting_changed (GSettings *settings, const gchar *key,
                                   OTPClientApplication *self)
{
    apply_secret_service_setting (self, g_settings_get_boolean (settings, key));
}

static void
otpclient_application_startup (GApplication *application)
{
    OTPClientApplication *self = OTPCLIENT_APPLICATION(application);

    g_action_map_add_action_entries (G_ACTION_MAP(self),
                                     otpclient_application_entries,
                                     G_N_ELEMENTS(otpclient_application_entries),
                                     self);

    set_accel_for_action (self, "app.about", "<Control>b");
    set_accel_for_action (self, "app.lock", "<Control>l");
    set_accel_for_action (self, "app.shortcuts", "<Control>question");

    /* Load settings from GSettings if a schema this build can use is installed */
    self->app_locked = FALSE;
    self->settings = gsettings_common_get_settings ();
    if (self->settings != NULL) {
        self->show_next_otp = g_settings_get_boolean (self->settings, "show-next-otp");
        self->disable_notifications = !g_settings_get_boolean (self->settings, "notification-enabled");
        self->auto_lock = g_settings_get_boolean (self->settings, "auto-lock");
        self->inactivity_timeout = read_inactivity_timeout (self->settings);
        self->use_dark_theme = g_settings_get_boolean (self->settings, "dark-theme");
        g_signal_connect_object (self->settings, "changed::secret-service",
                                 G_CALLBACK (on_secret_service_setting_changed), self, 0);
        self->use_secret_service = g_settings_get_boolean (self->settings, "secret-service");
        self->search_provider_enabled = g_settings_get_boolean (self->settings, "search-provider-enabled");
        self->search_provider_keyword = g_settings_get_string (self->settings, "search-provider-keyword");
        self->show_validity_seconds = g_settings_get_boolean (self->settings, "show-validity-seconds");
        self->validity_color = g_settings_get_string (self->settings, "validity-color");
        self->validity_warning_color = g_settings_get_string (self->settings, "validity-warning-color");
        self->minimize_to_tray = g_settings_get_boolean (self->settings, "minimize-to-tray");
        self->start_minimized = g_settings_get_boolean (self->settings, "start-minimized");
        self->tray_icon_style = g_settings_get_string (self->settings, "tray-icon-style");
        self->autostart = g_settings_get_boolean (self->settings, "autostart");
        self->clipboard_clear_timeout = g_settings_get_uint (self->settings, "clipboard-clear-timeout");
        self->hide_otps = g_settings_get_boolean (self->settings, "hide-otps");
    } else {
        self->show_next_otp = FALSE;
        self->disable_notifications = FALSE;
        self->auto_lock = FALSE;
        self->inactivity_timeout = 0;
        self->use_dark_theme = FALSE;
        self->use_secret_service = FALSE;
        self->search_provider_enabled = TRUE;
        self->search_provider_keyword = g_strdup ("otp");
        self->show_validity_seconds = FALSE;
        self->validity_color = g_strdup ("#008000");
        self->validity_warning_color = g_strdup ("#ffa500");
        self->minimize_to_tray = FALSE;
        self->start_minimized = FALSE;
        self->tray_icon_style = g_strdup ("color");
        self->autostart = FALSE;
        self->clipboard_clear_timeout = 30;
        self->hide_otps = TRUE;
    }

    G_APPLICATION_CLASS (otpclient_application_parent_class)->startup (application);

    /* Apply dark theme preference. Must run after the parent startup chain so
     * that GTK/GDK has been initialized; otherwise adw_style_manager_ensure()
     * calls gdk_display_manager_get() before gtk_init() and aborts (issue #440). */
    if (self->use_dark_theme)
        adw_style_manager_set_color_scheme (adw_style_manager_get_default (),
                                            ADW_COLOR_SCHEME_FORCE_DARK);

    /* Clear the clipboard and exit cleanly on signal-driven termination so
     * we don't leave a copied OTP behind when the user kills the process. */
    g_unix_signal_add (SIGINT,  otpclient_application_signal_quit, application);
    g_unix_signal_add (SIGTERM, otpclient_application_signal_quit, application);
    g_unix_signal_add (SIGHUP,  otpclient_application_signal_quit, application);

    gtk_window_set_default_icon_name (APPLICATION_ID);
    self->window = OTPCLIENT_WINDOW(otpclient_window_new (self));
    /* GTK owns the window; we just hold an observer pointer. The weak ref
     * gets self->window cleared to NULL on finalize, so signal_quit() and
     * shutdown() (which both clear our clipboard via this pointer)
     * don't dereference a dangling object after an X-button close. */
    g_object_add_weak_pointer (G_OBJECT (self->window), (gpointer *) &self->window);

    lock_app_init_dbus_watchers (self);

#ifdef ENABLE_MINIMIZE_TO_TRAY
    otpclient_tray_init (self);
#endif

    /* Side-effect free, and it settles long before anyone can open Settings,
     * which is the only place that needs the answer. */
    autostart_init ();

    /* Only when there is something to state or something to take back: asking
     * for a background grant the user has no use for would create a permission
     * entry out of nowhere.
     *
     * The last two cases are both "somebody wrote the keys behind the desktop's
     * back". A leftover entry is visible on the host, where it is a file, and
     * invisible under Flatpak, where it belongs to a config directory outside
     * the sandbox; the pending key covers what cannot be seen, including the
     * import that turns everything off, which is the one case where every other
     * signal here reads as nothing to do. */
    /* Before the reassert, which is the thing that would delete it. */
    autostart_adopt_existing_entry (self);

    if (self->autostart || self->minimize_to_tray
        || otpclient_application_get_startup_reconcile_pending (self)
        || autostart_entry_may_exist ())
        autostart_reassert (self);

    /* Nothing clears the marker here. Issuing a request is not the same as one
     * being answered, and a launch that is killed, times out or finds no portal
     * has settled nothing; clearing it on the way out would throw away the one
     * retry that can ever take away an entry the sandbox cannot see. The
     * reconciliation clears it on an answer, and on a desktop with no backend
     * to answer, which is what stops it retrying forever. */

    /* The welcome and what's-new dialogs used to be presented here, on a window
     * that had not been shown yet. They now run from the presentation funnel. */

    self->pending_start_hidden = resolve_start_hidden (self);

    if (self->pending_start_hidden)
    {
#ifdef ENABLE_MINIMIZE_TO_TRAY
        /* Tell the tray the window is already tucked away, so every path that
         * gives up on an icon un-hides it again. */
        otpclient_tray_begin_hidden (self);
#endif
        if (init_database_prepare (self))
        {
            /* Deliberately do not ask for the key: see the comment on
             * init_database_request_key. The locked state is the only state
             * this codebase models for "loaded but no key", and it makes the
             * first show go through the already-tested unlock dialog. */
            self->unlock_deferred = TRUE;
            lock_app_enter_locked_state (self);
        }
    }
    else
    {
        init_database (self);
    }
}

static void
otpclient_application_dispose (GObject *object)
{
    OTPClientApplication *self = OTPCLIENT_APPLICATION (object);

    g_cancellable_cancel (self->cancellable);
    g_clear_object (&self->cancellable);
    if (self->keyring_cancellable != NULL)
        g_cancellable_cancel (self->keyring_cancellable);
    g_clear_object (&self->keyring_cancellable);

#ifdef ENABLE_MINIMIZE_TO_TRAY
    otpclient_tray_cleanup (self);
#endif

    lock_app_cleanup (self);

    /* Dropping the pointer is not enough: the weak ref added in startup() still
     * names this field, and GObject writes NULL through it when the window is
     * finalized. An application that outlives its window is the ordinary case,
     * but an application finalized first left GObject holding the address of a
     * field inside freed memory. Nothing in the tree removed this ref. */
    if (self->window != NULL)
    {
        g_object_remove_weak_pointer (G_OBJECT (self->window), (gpointer *) &self->window);
        self->window = NULL;
    }

    g_clear_object (&self->settings);
    g_clear_pointer (&self->search_provider_keyword, g_free);
    g_clear_pointer (&self->validity_color, g_free);
    g_clear_pointer (&self->validity_warning_color, g_free);
    g_clear_pointer (&self->tray_icon_style, g_free);
    g_clear_pointer (&self->pending_db_missing_name, g_free);
    g_clear_pointer (&self->pending_db_missing_path, g_free);

    if (self->db_data != NULL)
    {
        database_data_free (self->db_data);
        self->db_data = NULL;
    }

    G_OBJECT_CLASS (otpclient_application_parent_class)->dispose (object);
}

static void
otpclient_application_get_property (GObject    *object,
                                    guint       prop_id,
                                    GValue     *value,
                                    GParamSpec *pspec)
{
    OTPClientApplication *self = OTPCLIENT_APPLICATION (object);
    switch (prop_id) {
        case PROP_HIDE_OTPS:
            g_value_set_boolean (value, self->hide_otps);
            break;
        default:
            G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
otpclient_application_set_property (GObject      *object,
                                    guint         prop_id,
                                    const GValue *value,
                                    GParamSpec   *pspec)
{
    OTPClientApplication *self = OTPCLIENT_APPLICATION (object);
    switch (prop_id) {
        case PROP_HIDE_OTPS:
            otpclient_application_set_hide_otps (self, g_value_get_boolean (value));
            break;
        default:
            G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
otpclient_application_class_init (OTPClientApplicationClass *klass)
{
    GApplicationClass *application_class = G_APPLICATION_CLASS(klass);
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    application_class->activate = otpclient_application_activate;
    application_class->startup = otpclient_application_startup;
    application_class->shutdown = otpclient_application_shutdown;
    application_class->handle_local_options = otpclient_application_handle_local_options;
    object_class->dispose = otpclient_application_dispose;
    object_class->get_property = otpclient_application_get_property;
    object_class->set_property = otpclient_application_set_property;

    /* Notifies on every change so the main window can re-render OTP cells
     * without a restart when the user toggles the setting from preferences. */
    properties[PROP_HIDE_OTPS] =
        g_param_spec_boolean ("hide-otps", NULL, NULL, TRUE,
                              G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

    g_object_class_install_properties (object_class, N_PROPS, properties);
}

static void
otpclient_application_init (OTPClientApplication *self)
{
    self->db_data = NULL;
    self->cancellable = g_cancellable_new ();
    self->keyring_cancellable = NULL;
    self->settings = NULL;
    self->search_provider_keyword = NULL;
    self->validity_color = NULL;
    self->validity_warning_color = NULL;
    self->tray_icon_style = NULL;
    self->lock_generation = 0;

    /* No short option: otpclient-cli shares this application id and has its own
     * short options, so a one-letter form here would only invite confusion. */
    const GOptionEntry options[] = {
        { "start-minimized", 0, G_OPTION_FLAG_NONE, G_OPTION_ARG_NONE, NULL,
          _("Start with the window hidden in the system tray"), NULL },
        /* Both the upstream report and Flathub #81 spell it with an s. */
        { "start-minimised", 0, G_OPTION_FLAG_HIDDEN, G_OPTION_ARG_NONE, NULL,
          NULL, NULL },
        { NULL }
    };
    g_application_add_main_option_entries (G_APPLICATION (self), options);
}

DatabaseData *
otpclient_application_get_db_data (OTPClientApplication *self)
{
    g_return_val_if_fail (OTPCLIENT_IS_APPLICATION (self), NULL);
    return self->db_data;
}

GtkWindow *
otpclient_application_get_window (OTPClientApplication *self)
{
    g_return_val_if_fail (OTPCLIENT_IS_APPLICATION (self), NULL);
    return self->window != NULL ? GTK_WINDOW (self->window) : NULL;
}

gboolean
otpclient_application_is_unlocking (OTPClientApplication *self)
{
    g_return_val_if_fail (OTPCLIENT_IS_APPLICATION (self), FALSE);
    return self->unlock_in_progress;
}

#ifdef OTPCLIENT_TESTING
void
otpclient_application_test_set_unlocking (OTPClientApplication *self,
                                           gboolean              unlocking)
{
    g_return_if_fail (OTPCLIENT_IS_APPLICATION (self));
    self->unlock_in_progress = unlocking;
}
#endif

guint
otpclient_application_get_lock_generation (OTPClientApplication *self)
{
    g_return_val_if_fail (OTPCLIENT_IS_APPLICATION (self), 0);
    return self->lock_generation;
}

gboolean
otpclient_application_is_db_unlocked (OTPClientApplication *self)
{
    g_return_val_if_fail (OTPCLIENT_IS_APPLICATION (self), FALSE);
    return !self->app_locked
           && !self->unlock_in_progress
           && !self->database_operation_in_progress
           && self->db_data != NULL
           && self->db_data->in_memory_json_data != NULL;
}

gboolean
otpclient_application_set_db_data (OTPClientApplication *self,
                                    DatabaseData         *db_data)
{
    g_return_val_if_fail (OTPCLIENT_IS_APPLICATION (self), FALSE);

    /* Defense in depth at the replacement boundary: the unlock worker holds a
     * raw pointer to the current db_data, and freeing it here is a
     * use-after-free mid-Argon2id. Every caller checks
     * otpclient_application_is_unlocking() before doing the work, so this is
     * not expected to fire; it must not be a bare assertion whose callers
     * would mistake the rejected replacement for success, so it reports and
     * leaves both databases untouched. */
    if (self->unlock_in_progress)
    {
        g_warning ("Refusing to replace the active database while an unlock is in progress");
        return FALSE;
    }
    if (self->database_operation_in_progress) {
        g_warning ("Refusing to replace the active database while an encryption change is in progress");
        return FALSE;
    }

    /* Installing or clearing the active database invalidates every async
     * attempt that captured the previous generation. Doing it here, at the
     * common replacement boundary, covers the open/new-database flows that
     * call this directly and bypass otpclient_application_switch_to_db: a
     * stale chooser or import context must not be applied to the new database
     * (even when it has the same path, e.g. the file was replaced). */
    self->lock_generation++;

    if (self->db_data != db_data && self->window != NULL) {
        otpclient_window_clear_undo_actions (self->window);
        otpclient_window_invalidate_cross_db (self->window);
    }

    database_data_free (self->db_data);

    self->db_data = db_data;
    self->migrating_legacy_keyring = FALSE;
    /* A missing or unreadable vault can disappear during a locked-session
     * unlock. With no remaining handle there is no password to verify. */
    if (db_data == NULL && self->app_locked) {
        otpclient_application_set_app_locked (self, FALSE);
        if (self->window != NULL) {
            otpclient_window_set_locked_indicator (self->window, FALSE);
            otpclient_window_set_db_actions_enabled (self->window, FALSE);
        }
    }
    return TRUE;
}

void
otpclient_application_store_verified_password (OTPClientApplication *self,
                                                const gchar          *old_db_path)
{
    g_return_if_fail (OTPCLIENT_IS_APPLICATION (self));
    if (!self->use_secret_service || self->db_data == NULL || self->db_data->key == NULL)
        return;

    StorePasswordContext *ctx = g_new0 (StorePasswordContext, 1);
    g_weak_ref_init (&ctx->app_ref, self);
    ctx->clear_legacy_on_success = self->migrating_legacy_keyring;
    if (g_strcmp0 (old_db_path, self->db_data->db_path) != 0)
        ctx->clear_path_on_success = g_strdup (old_db_path);
    secret_password_store (OTPCLIENT_SCHEMA,
                           SECRET_COLLECTION_DEFAULT,
                           "OTPClient database password",
                           self->db_data->key,
                           NULL,
                           on_password_stored_gui,
                           ctx,
                           "string", self->db_data->db_path,
                           NULL);
}

void
otpclient_application_switch_to_db (OTPClientApplication *self,
                                    const gchar          *db_path)
{
    g_return_if_fail (OTPCLIENT_IS_APPLICATION (self));
    g_return_if_fail (db_path != NULL && db_path[0] != '\0');

    if (self->db_data != NULL && g_strcmp0 (self->db_data->db_path, db_path) == 0)
        return;

    /* The unlock worker holds a raw pointer to the current db_data. Replacing
     * it here would free memory the worker is still using. The window refuses
     * this while unlocking; enforce it at the API boundary too. */
    if (self->unlock_in_progress) {
        g_warning ("Ignoring database switch while an unlock is in progress");
        return;
    }
    if (self->database_operation_in_progress) {
        g_warning ("Ignoring database switch while an encryption change is in progress");
        return;
    }

    /* Clear the outgoing database state before opening the new database.
     * set_db_data() below bumps the lock generation, invalidating any pending
     * attempt bound to the outgoing database (its reply then fails the guard
     * in on_secret_lookup_done even if cancellation is not observed). */
    if (self->window != NULL)
    {
        otpclient_window_stop_otp_timer (self->window);
        otpclient_window_clear_clipboard_now (self->window);
        otpclient_window_clear_undo_actions (self->window);
        otpclient_window_invalidate_cross_db (self->window);

        GListStore *store = otpclient_window_get_otp_store (self->window);
        if (store != NULL)
            g_list_store_remove_all (store);
        otpclient_window_set_db_actions_enabled (self->window, FALSE);
    }

    otpclient_application_set_db_data (self, NULL);

    gint32 memlock_value = 0;
    if (set_memlock_value (&memlock_value) == MEMLOCK_ERR)
        memlock_value = DEFAULT_MEMLOCK_VALUE;

    self->db_data = database_data_new (db_path, memlock_value);

    if (self->use_secret_service)
    {
        request_keyring_unlock (self);
    }
    else if (self->window != NULL)
    {
        PasswordDialog *dlg = password_dialog_new (PASSWORD_MODE_DECRYPT,
                                                   on_password_received,
                                                   self);
        lock_app_install_unlock_dialog_quit (dlg, self);
        adw_dialog_present (ADW_DIALOG (dlg), GTK_WIDGET (self->window));
    }
}

gboolean otpclient_application_get_show_next_otp (OTPClientApplication *self)
{
    g_return_val_if_fail (OTPCLIENT_IS_APPLICATION (self), FALSE);
    return self->show_next_otp;
}

void otpclient_application_set_show_next_otp (OTPClientApplication *self, gboolean show)
{
    g_return_if_fail (OTPCLIENT_IS_APPLICATION (self));
    self->show_next_otp = show;
    if (self->settings != NULL)
        g_settings_set_boolean (self->settings, "show-next-otp", show);
}

gboolean otpclient_application_get_disable_notifications (OTPClientApplication *self)
{
    g_return_val_if_fail (OTPCLIENT_IS_APPLICATION (self), FALSE);
    return self->disable_notifications;
}

void otpclient_application_set_disable_notifications (OTPClientApplication *self, gboolean disable)
{
    g_return_if_fail (OTPCLIENT_IS_APPLICATION (self));
    self->disable_notifications = disable;
    if (self->settings != NULL)
        g_settings_set_boolean (self->settings, "notification-enabled", !disable);
}

gboolean otpclient_application_get_auto_lock (OTPClientApplication *self)
{
    g_return_val_if_fail (OTPCLIENT_IS_APPLICATION (self), FALSE);
    return self->auto_lock;
}

void otpclient_application_set_auto_lock (OTPClientApplication *self, gboolean auto_lock)
{
    g_return_if_fail (OTPCLIENT_IS_APPLICATION (self));
    self->auto_lock = auto_lock;
    if (self->settings != NULL)
        g_settings_set_boolean (self->settings, "auto-lock", auto_lock);
}

gint otpclient_application_get_inactivity_timeout (OTPClientApplication *self)
{
    g_return_val_if_fail (OTPCLIENT_IS_APPLICATION (self), 0);
    return self->inactivity_timeout;
}

void otpclient_application_set_inactivity_timeout (OTPClientApplication *self, gint timeout)
{
    g_return_if_fail (OTPCLIENT_IS_APPLICATION (self));
    if (timeout <= 0) {
        g_warning ("Ignoring invalid Auto-Lock timeout %d", timeout);
        return;
    }
    self->inactivity_timeout = timeout;
    if (self->settings != NULL)
        g_settings_set_uint (self->settings, "auto-lock-timeout", (guint)timeout);
}

gboolean otpclient_application_get_app_locked (OTPClientApplication *self)
{
    g_return_val_if_fail (OTPCLIENT_IS_APPLICATION (self), FALSE);
    return self->app_locked;
}

void otpclient_application_set_app_locked (OTPClientApplication *self, gboolean locked)
{
    g_return_if_fail (OTPCLIENT_IS_APPLICATION (self));
    if (self->app_locked == locked)
        return;
    self->app_locked = locked;
#ifdef ENABLE_MINIMIZE_TO_TRAY
    otpclient_tray_notify_locked_changed (self);
#endif
}

gboolean otpclient_application_get_use_dark_theme (OTPClientApplication *self)
{
    g_return_val_if_fail (OTPCLIENT_IS_APPLICATION (self), FALSE);
    return self->use_dark_theme;
}

void otpclient_application_set_use_dark_theme (OTPClientApplication *self, gboolean use_dark)
{
    g_return_if_fail (OTPCLIENT_IS_APPLICATION (self));
    self->use_dark_theme = use_dark;
    if (self->settings != NULL)
        g_settings_set_boolean (self->settings, "dark-theme", use_dark);
}

gboolean otpclient_application_get_use_secret_service (OTPClientApplication *self)
{
    g_return_val_if_fail (OTPCLIENT_IS_APPLICATION (self), FALSE);
    return self->use_secret_service;
}

void otpclient_application_set_use_secret_service (OTPClientApplication *self, gboolean use_ss)
{
    g_return_if_fail (OTPCLIENT_IS_APPLICATION (self));
    apply_secret_service_setting (self, use_ss);
    if (self->settings != NULL)
        g_settings_set_boolean (self->settings, "secret-service", use_ss);
}

gboolean otpclient_application_get_search_provider_enabled (OTPClientApplication *self)
{
    g_return_val_if_fail (OTPCLIENT_IS_APPLICATION (self), TRUE);
    return self->search_provider_enabled;
}

void otpclient_application_set_search_provider_enabled (OTPClientApplication *self, gboolean enabled)
{
    g_return_if_fail (OTPCLIENT_IS_APPLICATION (self));
    self->search_provider_enabled = enabled;
    if (self->settings != NULL)
        g_settings_set_boolean (self->settings, "search-provider-enabled", enabled);
}

const gchar *otpclient_application_get_search_provider_keyword (OTPClientApplication *self)
{
    g_return_val_if_fail (OTPCLIENT_IS_APPLICATION (self), "otp");
    return self->search_provider_keyword;
}

void otpclient_application_set_search_provider_keyword (OTPClientApplication *self, const gchar *keyword)
{
    g_return_if_fail (OTPCLIENT_IS_APPLICATION (self));
    g_free (self->search_provider_keyword);
    self->search_provider_keyword = g_strdup (keyword ? keyword : "");
    if (self->settings != NULL)
        g_settings_set_string (self->settings, "search-provider-keyword", self->search_provider_keyword);
}

gboolean otpclient_application_get_show_validity_seconds (OTPClientApplication *self)
{
    g_return_val_if_fail (OTPCLIENT_IS_APPLICATION (self), FALSE);
    return self->show_validity_seconds;
}

void otpclient_application_set_show_validity_seconds (OTPClientApplication *self, gboolean show)
{
    g_return_if_fail (OTPCLIENT_IS_APPLICATION (self));
    self->show_validity_seconds = show;
    if (self->settings != NULL)
        g_settings_set_boolean (self->settings, "show-validity-seconds", show);
}

const gchar *otpclient_application_get_validity_color (OTPClientApplication *self)
{
    g_return_val_if_fail (OTPCLIENT_IS_APPLICATION (self), "green");
    return self->validity_color;
}

void otpclient_application_set_validity_color (OTPClientApplication *self, const gchar *color)
{
    g_return_if_fail (OTPCLIENT_IS_APPLICATION (self));
    g_free (self->validity_color);
    self->validity_color = g_strdup (color);
    if (self->settings != NULL)
        g_settings_set_string (self->settings, "validity-color", color);
}

const gchar *otpclient_application_get_validity_warning_color (OTPClientApplication *self)
{
    g_return_val_if_fail (OTPCLIENT_IS_APPLICATION (self), "orange");
    return self->validity_warning_color;
}

void otpclient_application_set_validity_warning_color (OTPClientApplication *self, const gchar *color)
{
    g_return_if_fail (OTPCLIENT_IS_APPLICATION (self));
    g_free (self->validity_warning_color);
    self->validity_warning_color = g_strdup (color);
    if (self->settings != NULL)
        g_settings_set_string (self->settings, "validity-warning-color", color);
}

const gchar *otpclient_application_get_tray_icon_style (OTPClientApplication *self)
{
    g_return_val_if_fail (OTPCLIENT_IS_APPLICATION (self), "color");
    return self->tray_icon_style;
}

void otpclient_application_set_tray_icon_style (OTPClientApplication *self, const gchar *style)
{
    g_return_if_fail (OTPCLIENT_IS_APPLICATION (self));
    g_return_if_fail (style != NULL);

    if (g_strcmp0 (self->tray_icon_style, style) == 0)
        return;

    g_free (self->tray_icon_style);
    self->tray_icon_style = g_strdup (style);
    if (self->settings != NULL)
        g_settings_set_string (self->settings, "tray-icon-style", style);

#ifdef ENABLE_MINIMIZE_TO_TRAY
    otpclient_tray_notify_icon_changed (self);
#endif
}

void
otpclient_application_report_startup_change (OTPClientApplication *self,
                                             const gchar          *message)
{
    g_return_if_fail (OTPCLIENT_IS_APPLICATION (self));

    /* The window is genuinely optional here: the same rollback happens at
     * launch before anything is shown, and after a settings import that closed
     * its own dialog. Losing the toast is the expected case rather than a
     * failure, and the switches follow the keys whenever Settings is opened. */
    if (self->window != NULL)
        otpclient_window_show_error_toast (self->window, message);
}

gboolean otpclient_application_get_minimize_to_tray (OTPClientApplication *self)
{
    g_return_val_if_fail (OTPCLIENT_IS_APPLICATION (self), FALSE);
    return self->minimize_to_tray;
}

void otpclient_application_set_minimize_to_tray (OTPClientApplication *self, gboolean minimize)
{
    g_return_if_fail (OTPCLIENT_IS_APPLICATION (self));
    self->minimize_to_tray = minimize;
    if (self->settings != NULL)
        g_settings_set_boolean (self->settings, "minimize-to-tray", minimize);

    /* Start-minimized without a tray to hide in is a window that never appears,
     * so it cannot outlive its prerequisite. */
    if (!minimize && self->start_minimized)
        otpclient_application_set_start_minimized (self, FALSE);

#ifdef ENABLE_MINIMIZE_TO_TRAY
    if (minimize)
        otpclient_tray_enable (self);
    else
        otpclient_tray_disable (self);
#endif

    /* Closing to the tray means running with no window, and under Flatpak that
     * is exactly what gets the process killed without a background grant. Ask
     * now, while the user is looking at the switch they just flipped, rather
     * than an hour later as a surprise notification.
     *
     * Last, and deliberately so. The request can fail before it returns, with
     * no session bus for instance, and the rollback that follows re-enters this
     * function with FALSE. Anything after the call would then run on a stale
     * local argument and put the tray back up over a key that now says no. */
    if (minimize)
        autostart_ensure_background (self, NULL, NULL);
}

gboolean otpclient_application_get_start_minimized (OTPClientApplication *self)
{
    g_return_val_if_fail (OTPCLIENT_IS_APPLICATION (self), FALSE);
    return self->start_minimized;
}

void otpclient_application_set_start_minimized (OTPClientApplication *self, gboolean minimized)
{
    g_return_if_fail (OTPCLIENT_IS_APPLICATION (self));
    self->start_minimized = minimized;
    if (self->settings != NULL)
        g_settings_set_boolean (self->settings, "start-minimized", minimized);

    /* The flag is baked into the autostart entry's argv, so a change here has
     * to be pushed out or the login-time launch keeps the old behaviour until
     * the next re-assert. */
    if (self->autostart)
        autostart_apply (self, TRUE, NULL, NULL);
}

gboolean otpclient_application_get_autostart (OTPClientApplication *self)
{
    g_return_val_if_fail (OTPCLIENT_IS_APPLICATION (self), FALSE);
    return self->autostart;
}

void otpclient_application_set_autostart (OTPClientApplication *self, gboolean autostart)
{
    g_return_if_fail (OTPCLIENT_IS_APPLICATION (self));
    self->autostart = autostart;
    if (self->settings != NULL)
        g_settings_set_boolean (self->settings, "autostart", autostart);
}

gboolean
otpclient_application_autostart_key_is_default (OTPClientApplication *self)
{
    g_return_val_if_fail (OTPCLIENT_IS_APPLICATION (self), FALSE);

    /* No schema means no record of anything, which is not the same as a key
     * nobody has set: there is nowhere to write the adoption to either, so the
     * honest answer is that this is not a first launch we can act on. */
    if (self->settings == NULL)
        return FALSE;

    GVariant *user_value = g_settings_get_user_value (self->settings, "autostart");
    if (user_value == NULL)
        return TRUE;

    g_variant_unref (user_value);
    return FALSE;
}

gboolean
otpclient_application_get_startup_reconcile_pending (OTPClientApplication *self)
{
    g_return_val_if_fail (OTPCLIENT_IS_APPLICATION (self), FALSE);
    return self->settings != NULL
           && g_settings_get_boolean (self->settings, "startup-reconcile-pending");
}

void
otpclient_application_set_startup_reconcile_pending (OTPClientApplication *self,
                                                     gboolean              pending)
{
    g_return_if_fail (OTPCLIENT_IS_APPLICATION (self));

    /* Not mirrored into a field. It is read once per launch and written only by
     * the reconciliation, so the key is the state and there is nothing for a
     * cached copy to be right about. */
    if (self->settings != NULL)
        g_settings_set_boolean (self->settings, "startup-reconcile-pending", pending);
}

void otpclient_application_reload_settings (OTPClientApplication *self)
{
    g_return_if_fail (OTPCLIENT_IS_APPLICATION (self));
    if (self->settings == NULL)
        return;

    self->show_next_otp = g_settings_get_boolean (self->settings, "show-next-otp");
    self->disable_notifications = !g_settings_get_boolean (self->settings, "notification-enabled");
    self->auto_lock = g_settings_get_boolean (self->settings, "auto-lock");
    self->inactivity_timeout = read_inactivity_timeout (self->settings);
    self->use_dark_theme = g_settings_get_boolean (self->settings, "dark-theme");
    apply_secret_service_setting (self, g_settings_get_boolean (self->settings, "secret-service"));
    self->search_provider_enabled = g_settings_get_boolean (self->settings, "search-provider-enabled");
    g_free (self->search_provider_keyword);
    self->search_provider_keyword = g_settings_get_string (self->settings, "search-provider-keyword");
    self->show_validity_seconds = g_settings_get_boolean (self->settings, "show-validity-seconds");
    g_free (self->validity_color);
    self->validity_color = g_settings_get_string (self->settings, "validity-color");
    g_free (self->validity_warning_color);
    self->validity_warning_color = g_settings_get_string (self->settings, "validity-warning-color");
    self->minimize_to_tray = g_settings_get_boolean (self->settings, "minimize-to-tray");
    self->start_minimized = g_settings_get_boolean (self->settings, "start-minimized");
    {
        /* Unlike the startup keys this one has no side effect worth deferring
         * to the reconciliation: telling the host to re-read the icon is all
         * there is to it, so do it here. */
        g_autofree gchar *old_style = g_steal_pointer (&self->tray_icon_style);
        self->tray_icon_style = g_settings_get_string (self->settings, "tray-icon-style");
#ifdef ENABLE_MINIMIZE_TO_TRAY
        if (g_strcmp0 (old_style, self->tray_icon_style) != 0)
            otpclient_tray_notify_icon_changed (self);
#endif
    }
    self->autostart = g_settings_get_boolean (self->settings, "autostart");
    self->clipboard_clear_timeout = g_settings_get_uint (self->settings, "clipboard-clear-timeout");
    gboolean old_hide_otps = self->hide_otps;
    self->hide_otps = g_settings_get_boolean (self->settings, "hide-otps");
    if (old_hide_otps != self->hide_otps)
        g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_HIDE_OTPS]);

    /* Apply dark theme */
    adw_style_manager_set_color_scheme (adw_style_manager_get_default (),
                                        self->use_dark_theme ? ADW_COLOR_SCHEME_FORCE_DARK
                                                             : ADW_COLOR_SCHEME_DEFAULT);
}

void
otpclient_application_reconcile_startup_settings (OTPClientApplication *self)
{
    g_return_if_fail (OTPCLIENT_IS_APPLICATION (self));

    /* reload_settings assigns the keys straight from GSettings, deliberately
     * bypassing the setters and the side effects that make them real. This is
     * where those side effects are caught up with after an import. */
#ifdef ENABLE_MINIMIZE_TO_TRAY
    if (self->minimize_to_tray)
        otpclient_tray_enable (self);
    else
        otpclient_tray_disable (self);
#endif

    /* An import sets the startup keys behind the desktop's back, which is the
     * same position a launch finds them in, so it wants the same treatment:
     * state them, and take back whichever one is refused. There is no read-back
     * API, so this has to run even when the import changed nothing, since the
     * entry that is actually on disk is not something we can compare against. */
    autostart_reassert (self);

    /* The note the import left stands until the reconciliation retires it on an
     * answer. Under Flatpak the request has barely left the process at this
     * point, and clearing it here would mean an import that was refused, timed
     * out, or was interrupted by a quit silently loses its retry. */
}

guint otpclient_application_get_clipboard_clear_timeout (OTPClientApplication *self)
{
    g_return_val_if_fail (OTPCLIENT_IS_APPLICATION (self), 30);
    return self->clipboard_clear_timeout;
}

void otpclient_application_set_clipboard_clear_timeout (OTPClientApplication *self, guint timeout)
{
    g_return_if_fail (OTPCLIENT_IS_APPLICATION (self));
    self->clipboard_clear_timeout = timeout;
    if (self->settings != NULL)
        g_settings_set_uint (self->settings, "clipboard-clear-timeout", timeout);
}

gboolean otpclient_application_get_hide_otps (OTPClientApplication *self)
{
    g_return_val_if_fail (OTPCLIENT_IS_APPLICATION (self), TRUE);
    return self->hide_otps;
}

void otpclient_application_set_hide_otps (OTPClientApplication *self, gboolean hide)
{
    g_return_if_fail (OTPCLIENT_IS_APPLICATION (self));
    if (self->hide_otps == hide)
        return;
    self->hide_otps = hide;
    if (self->settings != NULL)
        g_settings_set_boolean (self->settings, "hide-otps", hide);
    g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_HIDE_OTPS]);
}
