#include <glib/gi18n.h>
#include <stdlib.h>
#include "settings-dialog.h"
#include "gui-misc.h"
#include "common.h"
#include "gsettings-common.h"
#include "secret-schema.h"
#include "settings-import-export.h"
#include "otp-button-row.h"
#include "autostart.h"
#ifdef ENABLE_MINIMIZE_TO_TRAY
#include "tray.h"
#endif

struct _SettingsDialog
{
    AdwPreferencesDialog parent;

    OTPClientApplication *app;

    GtkWidget *show_next_otp_switch;
    GtkWidget *show_validity_seconds_switch;
    GtkWidget *validity_color_row;
    GtkWidget *validity_warning_color_row;
    GtkWidget *dark_theme_switch;
    GtkWidget *disable_notifications_switch;
    GtkWidget *auto_lock_switch;
    GtkWidget *inactivity_combo;
    guint custom_inactivity_index;
    gint custom_inactivity_timeout;
    GtkWidget *secret_service_switch;
    GtkWidget *search_provider_switch;
    GtkWidget *search_provider_keyword_entry;
    GtkWidget *clipboard_clear_combo;
    GtkWidget *hide_otps_switch;
    GtkWidget *autostart_switch;
    /* Set while the autostart row is being put back after a refusal, so the
     * revert does not look like a fresh request. */
    gboolean   autostart_updating;
#ifdef ENABLE_MINIMIZE_TO_TRAY
    GtkWidget *minimize_to_tray_switch;
    GtkWidget *start_minimized_switch;
    GtkWidget *tray_icon_combo;
    /* Same idea for the tray rows, which the application can move on its own
     * when a background grant is refused after the fact. */
    gboolean   tray_updating;
#endif
};

G_DEFINE_FINAL_TYPE (SettingsDialog, settings_dialog, ADW_TYPE_PREFERENCES_DIALOG)

/* Forward declarations: the Auto-Lock and Secret Service handlers each need to
 * switch the other off, since the two are mutually exclusive (#279). */
static void on_auto_lock_toggled (GObject *obj, GParamSpec *pspec, SettingsDialog *self);
static void on_secret_service_toggled (GObject *obj, GParamSpec *pspec, SettingsDialog *self);

static void
sync_lock_exclusivity (SettingsDialog *self)
{
    gboolean auto_lock = adw_switch_row_get_active (ADW_SWITCH_ROW (self->auto_lock_switch));
    gboolean secret_service = adw_switch_row_get_active (ADW_SWITCH_ROW (self->secret_service_switch));

    /* A lock is meaningless when the password lives in the keyring (it is
     * bypassed by a restart), so whichever feature is on greys out and disables
     * the other. */
    gtk_widget_set_sensitive (self->auto_lock_switch, !secret_service);
    gtk_widget_set_sensitive (self->secret_service_switch, !auto_lock);
    gtk_widget_set_sensitive (self->inactivity_combo, auto_lock && !secret_service);
}

static void
on_show_next_otp_toggled (GObject        *obj,
                          GParamSpec     *pspec,
                          SettingsDialog *self)
{
    (void) pspec;
    gboolean active = adw_switch_row_get_active (ADW_SWITCH_ROW (obj));
    otpclient_application_set_show_next_otp (self->app, active);
}

static void
on_hide_otps_toggled (GObject        *obj,
                      GParamSpec     *pspec,
                      SettingsDialog *self)
{
    (void) pspec;
    gboolean active = adw_switch_row_get_active (ADW_SWITCH_ROW (obj));
    otpclient_application_set_hide_otps (self->app, active);
}

static void
on_dark_theme_toggled (GObject        *obj,
                       GParamSpec     *pspec,
                       SettingsDialog *self)
{
    (void) pspec;
    gboolean active = adw_switch_row_get_active (ADW_SWITCH_ROW (obj));
    otpclient_application_set_use_dark_theme (self->app, active);

    AdwStyleManager *style_manager = adw_style_manager_get_default ();
    adw_style_manager_set_color_scheme (style_manager,
                                        active ? ADW_COLOR_SCHEME_FORCE_DARK
                                               : ADW_COLOR_SCHEME_DEFAULT);
}

static void
on_disable_notifications_toggled (GObject        *obj,
                                  GParamSpec     *pspec,
                                  SettingsDialog *self)
{
    (void) pspec;
    gboolean active = adw_switch_row_get_active (ADW_SWITCH_ROW (obj));
    otpclient_application_set_disable_notifications (self->app, active);
}

static void
on_auto_lock_toggled (GObject        *obj,
                      GParamSpec     *pspec,
                      SettingsDialog *self)
{
    (void) pspec;
    gboolean active = adw_switch_row_get_active (ADW_SWITCH_ROW (obj));
    otpclient_application_set_auto_lock (self->app, active);

    /* Enabling Auto-Lock turns Secret Service off (#279). */
    if (active &&
        adw_switch_row_get_active (ADW_SWITCH_ROW (self->secret_service_switch)))
    {
        g_signal_handlers_block_by_func (self->secret_service_switch,
                                         on_secret_service_toggled, self);
        adw_switch_row_set_active (ADW_SWITCH_ROW (self->secret_service_switch), FALSE);
        g_signal_handlers_unblock_by_func (self->secret_service_switch,
                                           on_secret_service_toggled, self);
        otpclient_application_set_use_secret_service (self->app, FALSE);
    }

    sync_lock_exclusivity (self);
}

static void
on_inactivity_changed (AdwComboRow    *combo,
                       GParamSpec     *pspec,
                       SettingsDialog *self)
{
    (void) pspec;
    static const gint timeout_values[] = { 60, 120, 300, 600, 900, 1800, 3600 };
    guint selected = adw_combo_row_get_selected (combo);
    if (selected < G_N_ELEMENTS (timeout_values))
        otpclient_application_set_inactivity_timeout (self->app, timeout_values[selected]);
    else if (selected == self->custom_inactivity_index &&
             self->custom_inactivity_timeout > 0)
        otpclient_application_set_inactivity_timeout (self->app,
                                                       self->custom_inactivity_timeout);
}

static void
present_secret_service_unavailable_dialog (SettingsDialog *self,
                                            const gchar    *err_msg)
{
    g_autofree gchar *body = g_strdup_printf (
#ifdef IS_FLATPAK
        _("OTPClient could not use the desktop Secret portal. Saved passwords "
          "remain disabled. Check that the portal and your keyring are available, "
          "then try again.\n\n%s"),
#else
        _("OTPClient could not access your system keyring (KWallet, GNOME Keyring, etc.). "
          "The setting has been left disabled. Enable your keyring in the system settings, "
          "then try again.\n\nError: %s"),
#endif
        err_msg != NULL ? err_msg : _("unknown error"));

    AdwAlertDialog *alert = ADW_ALERT_DIALOG (
        adw_alert_dialog_new (_("Couldn't enable Secret Service"), body));
    adw_alert_dialog_add_response (alert, "ok", _("OK"));
    adw_alert_dialog_set_default_response (alert, "ok");
    adw_alert_dialog_set_close_response (alert, "ok");
    adw_dialog_present (ADW_DIALOG (alert), GTK_WIDGET (self));
}

static void
on_secret_service_toggled (GObject        *obj,
                           GParamSpec     *pspec,
                           SettingsDialog *self)
{
    (void) pspec;
    gboolean active = adw_switch_row_get_active (ADW_SWITCH_ROW (obj));

    if (!active) {
        otpclient_application_set_use_secret_service (self->app, FALSE);
        sync_lock_exclusivity (self);
        return;
    }

    /* Pre-flight: refuse to enable on a broken keyring rather than letting
     * the user discover later via failed lookups and stored-password loops
     * (issue #446). Sync calls are fine here - the user just clicked the
     * toggle and expects immediate feedback. */
    GError *err = NULL;
    if (otpclient_secret_service_probe (&err)) {
        otpclient_application_set_use_secret_service (self->app, TRUE);

        /* Enabling Secret Service turns Auto-Lock off (#279). */
        if (adw_switch_row_get_active (ADW_SWITCH_ROW (self->auto_lock_switch)))
        {
            g_signal_handlers_block_by_func (self->auto_lock_switch,
                                             on_auto_lock_toggled, self);
            adw_switch_row_set_active (ADW_SWITCH_ROW (self->auto_lock_switch), FALSE);
            g_signal_handlers_unblock_by_func (self->auto_lock_switch,
                                               on_auto_lock_toggled, self);
            otpclient_application_set_auto_lock (self->app, FALSE);
        }

        sync_lock_exclusivity (self);
        return;
    }

    /* Revert the switch without re-entering this handler. */
    g_signal_handlers_block_by_func (obj, on_secret_service_toggled, self);
    adw_switch_row_set_active (ADW_SWITCH_ROW (obj), FALSE);
    g_signal_handlers_unblock_by_func (obj, on_secret_service_toggled, self);

    otpclient_application_set_use_secret_service (self->app, FALSE);
    present_secret_service_unavailable_dialog (self, err != NULL ? err->message : NULL);
    g_clear_error (&err);
}

static void
on_search_provider_toggled (GObject        *obj,
                            GParamSpec     *pspec,
                            SettingsDialog *self)
{
    (void) pspec;
    gboolean active = adw_switch_row_get_active (ADW_SWITCH_ROW (obj));
    otpclient_application_set_search_provider_enabled (self->app, active);
    if (self->search_provider_keyword_entry != NULL)
        gtk_widget_set_sensitive (self->search_provider_keyword_entry, active);
}

static void
on_search_provider_keyword_changed (GObject        *obj,
                                    GParamSpec     *pspec,
                                    SettingsDialog *self)
{
    (void) pspec;
    const gchar *text = gtk_editable_get_text (GTK_EDITABLE (obj));
    g_autofree gchar *trimmed = g_strdup (text ? text : "");
    g_strstrip (trimmed);
    otpclient_application_set_search_provider_keyword (self->app, trimmed);
}

static void
on_clipboard_clear_changed (AdwComboRow    *combo,
                            GParamSpec     *pspec,
                            SettingsDialog *self)
{
    (void) pspec;
    static const guint timeout_values[] = { 0, 10, 15, 30, 60, 120 };
    guint selected = adw_combo_row_get_selected (combo);
    if (selected < G_N_ELEMENTS (timeout_values))
        otpclient_application_set_clipboard_clear_timeout (self->app, timeout_values[selected]);
}

#ifdef ENABLE_MINIMIZE_TO_TRAY
/* Start-minimized only makes sense with somewhere to be minimized to: without a
 * tray icon the window would never come back. Same policy as the row above,
 * disable rather than clear, so one session on a tray-less desktop does not
 * discard the preference. The icon style follows along, since without an icon
 * there is nothing for it to style; it keeps its own hint as a subtitle, the
 * start-minimized row already says why both are greyed out. */
static void
sync_tray_rows_sensitivity (SettingsDialog *self)
{
    gboolean tray_available = otpclient_tray_is_available ();
    gboolean minimize = adw_switch_row_get_active (ADW_SWITCH_ROW (self->minimize_to_tray_switch));

    gtk_widget_set_sensitive (self->start_minimized_switch, minimize && tray_available);
    adw_action_row_set_subtitle (ADW_ACTION_ROW (self->start_minimized_switch),
                                 !tray_available ? _("No system tray was detected on this desktop")
                                                 : (!minimize ? _("Requires Minimize to Tray") : ""));

    if (self->tray_icon_combo != NULL)
        gtk_widget_set_sensitive (self->tray_icon_combo, minimize && tray_available);
}

/* Index order of the combo row's model. */
static const gchar *const tray_icon_styles[] = { "color", "dark", "light" };

static guint
tray_icon_style_index (const gchar *style)
{
    for (guint i = 0; i < G_N_ELEMENTS (tray_icon_styles); i++)
        if (g_strcmp0 (style, tray_icon_styles[i]) == 0)
            return i;
    return 0;
}

static void
on_tray_icon_style_changed (GObject        *obj,
                            GParamSpec     *pspec,
                            SettingsDialog *self)
{
    (void) pspec;

    guint selected = adw_combo_row_get_selected (ADW_COMBO_ROW (obj));
    if (selected < G_N_ELEMENTS (tray_icon_styles))
        otpclient_application_set_tray_icon_style (self->app, tray_icon_styles[selected]);
}

static void
on_minimize_to_tray_toggled (GObject        *obj,
                              GParamSpec     *pspec,
                              SettingsDialog *self)
{
    (void) pspec;
    if (self->tray_updating)
        return;

    gboolean active = adw_switch_row_get_active (ADW_SWITCH_ROW (obj));

    /* A refusal left over from an earlier attempt described that attempt, not
     * this one. The key watcher writes it again if this one is refused too. */
    adw_action_row_set_subtitle (ADW_ACTION_ROW (obj), "");

    otpclient_application_set_minimize_to_tray (self->app, active);

    /* Turning it off also turns start-minimized off, in the application. Mirror
     * that here so the row does not keep showing a preference that is gone. */
    adw_switch_row_set_active (ADW_SWITCH_ROW (self->start_minimized_switch),
                               otpclient_application_get_start_minimized (self->app));
    sync_tray_rows_sensitivity (self);
}

/* Under Flatpak the switch runs ahead of the answer: turning it on asks the
 * portal for a background grant, and a refusal arrives seconds later and puts
 * the key back. Watch the key rather than that one request, so the rows stay
 * honest whichever path moved them, the refusal or a settings import. */
static void
on_minimize_to_tray_key_changed (GSettings      *settings,
                                 const gchar    *key,
                                 SettingsDialog *self)
{
    (void) settings;
    (void) key;

    gboolean minimize = otpclient_application_get_minimize_to_tray (self->app);
    if (minimize == adw_switch_row_get_active (ADW_SWITCH_ROW (self->minimize_to_tray_switch)))
        return;

    self->tray_updating = TRUE;
    adw_switch_row_set_active (ADW_SWITCH_ROW (self->minimize_to_tray_switch), minimize);
    self->tray_updating = FALSE;

    sync_tray_rows_sensitivity (self);

    /* sync_tray_rows_sensitivity owns the start-minimized subtitle, so
     * only the row that was actually refused says why. Cleared again on the way
     * back up, for the import that turns the key on after a refusal. */
    adw_action_row_set_subtitle (ADW_ACTION_ROW (self->minimize_to_tray_switch),
                                 !minimize ? _("The desktop refused to let the app run in the background")
                                           : "");
}

/* Its own watcher rather than a line inside the one above, because the two keys
 * are written by two separate g_settings_set calls and their notifications are
 * free to arrive in either order. A row that followed the other key's
 * notification would read the application a step before it had caught up, and
 * on a rollback that leaves "Start Minimized" sitting there checked, greyed out
 * over a key that says otherwise, until Settings is reopened. Each row follows
 * its own key and the order stops mattering. */
static void
on_start_minimized_key_changed (GSettings      *settings,
                                const gchar    *key,
                                SettingsDialog *self)
{
    (void) settings;
    (void) key;

    gboolean minimized = otpclient_application_get_start_minimized (self->app);
    if (minimized == adw_switch_row_get_active (ADW_SWITCH_ROW (self->start_minimized_switch)))
        return;

    self->tray_updating = TRUE;
    adw_switch_row_set_active (ADW_SWITCH_ROW (self->start_minimized_switch), minimized);
    self->tray_updating = FALSE;
}

static void
on_start_minimized_toggled (GObject        *obj,
                            GParamSpec     *pspec,
                            SettingsDialog *self)
{
    (void) pspec;
    /* Not just redundant: the setter re-pushes the autostart entry, and this
     * row is only moving to catch up with a change the application already
     * made. */
    if (self->tray_updating)
        return;

    gboolean active = adw_switch_row_get_active (ADW_SWITCH_ROW (obj));
    otpclient_application_set_start_minimized (self->app, active);
}
#endif

/* The dialog can be closed while the portal is still thinking, so the reply
 * holds only a weak pointer to it. Nothing else is carried: the keys are put
 * right by the reconciliation every request goes through, and the row follows
 * the key. All this is here for is what the key cannot say: that the row is
 * live again, that the last refusal is over, and which way the request that is
 * answering went, since only one of the two directions moves a key. */
typedef struct {
    SettingsDialog *dialog;
    gboolean        wanted;
} AutostartToggle;

static void
on_autostart_result (const AutostartResult *result,
                     gpointer               user_data)
{
    AutostartToggle *toggle = user_data;

    if (toggle->dialog != NULL)
    {
        /* Only on success, and only from here. A refusal moves the key, and the
         * watcher on that key writes the explanation, whichever of the two runs
         * first. Writing it here as well would race with the watcher over an
         * empty subtitle. */
        if (!result->superseded && result->autostart)
            adw_action_row_set_subtitle (ADW_ACTION_ROW (toggle->dialog->autostart_switch), "");

        /* Switching it off and hearing nothing back is the one outcome with no
         * key movement to announce it. An unanswered switch-on takes the claim
         * back, which moves the key and brings the watcher along with it; an
         * unanswered switch-off has nothing to correct, since the key already
         * reads off, so the user is left looking at a switch saying the login
         * entry is gone when nothing confirmed that. The retry is real, the
         * reconciliation leaves a durable note the next launch acts on, so say
         * that rather than borrowing the watcher's word "refused". */
        else if (!result->superseded && !result->answered && !toggle->wanted)
            adw_action_row_set_subtitle (ADW_ACTION_ROW (toggle->dialog->autostart_switch),
                                         _("The desktop did not confirm this; it will be tried again at the next launch"));

        /* Unconditional, superseded included. Whatever superseded this request
         * may have been an internal one with no callback watching for its
         * reply, and then nothing else would ever give the row back. Only ever
         * reached from a toggle, which an unsupported desktop cannot produce:
         * that switch is left insensitive at construction. */
        gtk_widget_set_sensitive (GTK_WIDGET (toggle->dialog->autostart_switch), TRUE);
        g_object_remove_weak_pointer (G_OBJECT (toggle->dialog), (gpointer *) &toggle->dialog);
    }
    g_free (toggle);
}

/* The key can move without this row touching it: an import writes it, and the
 * per-launch re-assert clears it when the desktop has withdrawn permission.
 * Watch the key, the same way the tray rows do. */
static void
on_autostart_key_changed (GSettings      *settings,
                          const gchar    *key,
                          SettingsDialog *self)
{
    (void) settings;
    (void) key;

    gboolean autostart = otpclient_application_get_autostart (self->app);
    if (autostart == adw_switch_row_get_active (ADW_SWITCH_ROW (self->autostart_switch)))
        return;

    self->autostart_updating = TRUE;
    adw_switch_row_set_active (ADW_SWITCH_ROW (self->autostart_switch), autostart);
    self->autostart_updating = FALSE;

    /* Symmetric, as with the tray row: the key coming back on means the last
     * refusal no longer describes where the row stands. */
    adw_action_row_set_subtitle (ADW_ACTION_ROW (self->autostart_switch),
                                 !autostart ? _("The desktop refused to change the login-time launch")
                                            : "");
}

static void
on_autostart_toggled (GObject        *obj,
                      GParamSpec     *pspec,
                      SettingsDialog *self)
{
    (void) pspec;
    if (self->autostart_updating)
        return;

    gboolean active = adw_switch_row_get_active (ADW_SWITCH_ROW (obj));
    otpclient_application_set_autostart (self->app, active);

    AutostartToggle *toggle = g_new0 (AutostartToggle, 1);
    toggle->dialog = self;
    toggle->wanted = active;
    g_object_add_weak_pointer (G_OBJECT (self), (gpointer *) &toggle->dialog);
    gtk_widget_set_sensitive (GTK_WIDGET (self->autostart_switch), FALSE);

    /* On the host this answers before it returns, from inside this handler,
     * which is what autostart_updating is for. */
    autostart_apply (self->app, active, on_autostart_result, toggle);
}

static void
on_show_validity_seconds_toggled (GObject        *obj,
                                   GParamSpec     *pspec,
                                   SettingsDialog *self)
{
    (void) pspec;
    gboolean active = adw_switch_row_get_active (ADW_SWITCH_ROW (obj));
    otpclient_application_set_show_validity_seconds (self->app, active);
    gtk_widget_set_visible (self->validity_color_row, !active);
    gtk_widget_set_visible (self->validity_warning_color_row, !active);
}

static void
on_validity_color_changed (GtkColorDialogButton *button,
                           GParamSpec           *pspec,
                           SettingsDialog       *self)
{
    (void) pspec;
    const GdkRGBA *rgba = gtk_color_dialog_button_get_rgba (button);
    g_autofree gchar *hex = g_strdup_printf ("#%02x%02x%02x",
                                              (guint)(rgba->red * 255),
                                              (guint)(rgba->green * 255),
                                              (guint)(rgba->blue * 255));
    otpclient_application_set_validity_color (self->app, hex);
}

static void
on_validity_warning_color_changed (GtkColorDialogButton *button,
                                   GParamSpec           *pspec,
                                   SettingsDialog       *self)
{
    (void) pspec;
    const GdkRGBA *rgba = gtk_color_dialog_button_get_rgba (button);
    g_autofree gchar *hex = g_strdup_printf ("#%02x%02x%02x",
                                              (guint)(rgba->red * 255),
                                              (guint)(rgba->green * 255),
                                              (guint)(rgba->blue * 255));
    otpclient_application_set_validity_warning_color (self->app, hex);
}

static void
show_settings_error (SettingsDialog *self,
                     const gchar    *heading,
                     const gchar    *message)
{
    AdwAlertDialog *alert = ADW_ALERT_DIALOG (adw_alert_dialog_new (heading, message));
    adw_alert_dialog_add_response (alert, "ok", _("OK"));
    adw_dialog_present (ADW_DIALOG (alert), GTK_WIDGET (self));
}

/* g_file_get_path answers NULL for anything that is not a native file: an sftp,
 * smb, MTP or Google Drive mount, all of which the file chooser is happy to
 * offer. g_file_get_contents and g_file_set_contents then fail their own
 * g_return_val_if_fail on the NULL path and return FALSE *without* setting the
 * error, so reading err->message dereferenced NULL and took the app down.
 * Refuse the location by name instead. */
static const gchar *
non_native_location_message (void)
{
    return _("That location is not a file on this computer. Pick a local folder instead.");
}

static void
on_export_file_save_complete (GObject      *source,
                              GAsyncResult *result,
                              gpointer      user_data)
{
    GtkFileDialog *dialog = GTK_FILE_DIALOG (source);
    g_autoptr (SettingsDialog) self = SETTINGS_DIALOG (user_data);
    GError *err = NULL;

    GFile *file = gtk_file_dialog_save_finish (dialog, result, &err);
    if (file == NULL) {
        if (!g_error_matches (err, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_DISMISSED))
            g_printerr ("Export settings error: %s\n", err->message);
        g_clear_error (&err);
        return;
    }

    g_autofree gchar *path = g_file_get_path (file);
    g_object_unref (file);
    if (path == NULL) {
        show_settings_error (self, _("Export Failed"), non_native_location_message ());
        return;
    }

    gchar *json = export_settings_to_json (&err);
    if (json == NULL) {
        show_settings_error (self, _("Export Failed"), err->message);
        g_clear_error (&err);
        return;
    }

    if (!g_file_set_contents (path, json, -1, &err)) {
        show_settings_error (self, _("Export Failed"), err->message);
        g_clear_error (&err);
    }

    g_free (json);
}

static void
on_export_settings_clicked (GtkWidget      *button __attribute__((unused)),
                            SettingsDialog *self)
{
    GtkFileDialog *dialog = gtk_file_dialog_new ();
    gtk_file_dialog_set_title (dialog, _("Export Settings"));
    gtk_file_dialog_set_initial_name (dialog, "otpclient-settings.json");
    gtk_file_dialog_save (dialog,
                          GTK_WINDOW (gtk_widget_get_root (GTK_WIDGET (self))),
                          NULL,
                          on_export_file_save_complete,
                          g_object_ref (self));
    g_object_unref (dialog);
}

static void
on_import_file_open_complete (GObject      *source,
                              GAsyncResult *result,
                              gpointer      user_data)
{
    GtkFileDialog *dialog = GTK_FILE_DIALOG (source);
    g_autoptr (SettingsDialog) self = SETTINGS_DIALOG (user_data);
    GError *err = NULL;

    GFile *file = gtk_file_dialog_open_finish (dialog, result, &err);
    if (file == NULL) {
        if (!g_error_matches (err, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_DISMISSED))
            g_printerr ("Import settings error: %s\n", err->message);
        g_clear_error (&err);
        return;
    }

    g_autofree gchar *path = g_file_get_path (file);
    g_object_unref (file);
    if (path == NULL) {
        show_settings_error (self, _("Import Failed"), non_native_location_message ());
        return;
    }

    gchar *contents = settings_json_read_file (path, &err);
    if (contents == NULL) {
        show_settings_error (self, _("Import Failed"), err->message);
        g_clear_error (&err);
        return;
    }

    gboolean touched_startup = FALSE;
    if (!import_settings_from_json (contents, &touched_startup, &err)) {
        show_settings_error (self, _("Import Failed"), err->message);
        g_clear_error (&err);
        g_free (contents);
        return;
    }
    g_free (contents);

    /* Sync in-memory app state from GSettings and close the dialog so
     * the user sees fresh values when they reopen it. */
    otpclient_application_reload_settings (self->app);
    /* Only when the file actually carried one of them: reconciling restates
     * the startup keys at the desktop, and under Flatpak that is a portal
     * request, which is not something to fire off after an import that had
     * nothing to say about starting up. */
    if (touched_startup)
        otpclient_application_reconcile_startup_settings (self->app);
    adw_dialog_close (ADW_DIALOG (self));
}

static void
on_import_settings_clicked (GtkWidget      *button __attribute__((unused)),
                            SettingsDialog *self)
{
    GtkFileDialog *dialog = gtk_file_dialog_new ();
    gtk_file_dialog_set_title (dialog, _("Import Settings"));
    gtk_file_dialog_open (dialog,
                          GTK_WINDOW (gtk_widget_get_root (GTK_WIDGET (self))),
                          NULL,
                          on_import_file_open_complete,
                          g_object_ref (self));
    g_object_unref (dialog);
}

/* The token rows just dispatch to window actions so the file-picker, password
 * prompt, db_copy_to call, and per-database backup timestamp all live in one place
 * (otpclient-window.c) and are shared with the backup-age banner. */
static void
on_backup_tokens_clicked (GtkWidget      *button __attribute__((unused)),
                          SettingsDialog *self)
{
    GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (self));
    if (root != NULL)
        gtk_widget_activate_action (GTK_WIDGET (root), "win.backup-tokens", NULL);
}

static void
on_restore_tokens_clicked (GtkWidget      *button __attribute__((unused)),
                           SettingsDialog *self)
{
    GtkRoot *root = gtk_widget_get_root (GTK_WIDGET (self));
    if (root != NULL)
        gtk_widget_activate_action (GTK_WIDGET (root), "win.restore-tokens", NULL);
}

static void
settings_dialog_init (SettingsDialog *self)
{
    (void) self;
}

static void
settings_dialog_class_init (SettingsDialogClass *klass)
{
    (void) klass;
}

SettingsDialog *
settings_dialog_new (OTPClientApplication *app)
{
    SettingsDialog *self = g_object_new (SETTINGS_TYPE_DIALOG, NULL);
    self->app = app;

    /* Display group */
    AdwPreferencesGroup *display_group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
    adw_preferences_group_set_title (display_group, _("Display"));

    self->show_next_otp_switch = adw_switch_row_new ();
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->show_next_otp_switch), _("Show Next OTP"));
    adw_switch_row_set_active (ADW_SWITCH_ROW (self->show_next_otp_switch),
                               otpclient_application_get_show_next_otp (app));
    g_signal_connect (self->show_next_otp_switch, "notify::active",
                      G_CALLBACK (on_show_next_otp_toggled), self);
    adw_preferences_group_add (display_group, self->show_next_otp_switch);

    /* Hide OTPs by default - leaves the cell blank in the list and
     * temporarily reveals the row when clicked (timeout below). */
    gboolean hide_active = otpclient_application_get_hide_otps (app);
    self->hide_otps_switch = adw_switch_row_new ();
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->hide_otps_switch), _("Hide OTPs by Default"));
    adw_action_row_set_subtitle (ADW_ACTION_ROW (self->hide_otps_switch),
                                  _("Hide OTP codes in the list and reveal a row temporarily when clicked"));
    adw_switch_row_set_active (ADW_SWITCH_ROW (self->hide_otps_switch), hide_active);
    g_signal_connect (self->hide_otps_switch, "notify::active",
                      G_CALLBACK (on_hide_otps_toggled), self);
    adw_preferences_group_add (display_group, self->hide_otps_switch);

    self->show_validity_seconds_switch = adw_switch_row_new ();
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->show_validity_seconds_switch),
                                    _("Show Validity in seconds"));
    gboolean validity_seconds_active = otpclient_application_get_show_validity_seconds (app);
    adw_switch_row_set_active (ADW_SWITCH_ROW (self->show_validity_seconds_switch),
                               validity_seconds_active);
    g_signal_connect (self->show_validity_seconds_switch, "notify::active",
                      G_CALLBACK (on_show_validity_seconds_toggled), self);
    adw_preferences_group_add (display_group, self->show_validity_seconds_switch);

    /* Countdown color picker */
    GdkRGBA validity_rgba;
    gdk_rgba_parse (&validity_rgba, otpclient_application_get_validity_color (app));
    GtkColorDialog *color_dialog = gtk_color_dialog_new ();
    GtkWidget *color_button = gtk_color_dialog_button_new (color_dialog);
    gtk_color_dialog_button_set_rgba (GTK_COLOR_DIALOG_BUTTON (color_button), &validity_rgba);
    g_signal_connect (color_button, "notify::rgba",
                      G_CALLBACK (on_validity_color_changed), self);
    self->validity_color_row = adw_action_row_new ();
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->validity_color_row),
                                    _("Countdown Color"));
    adw_action_row_add_suffix (ADW_ACTION_ROW (self->validity_color_row), color_button);
    gtk_widget_set_visible (self->validity_color_row, !validity_seconds_active);
    adw_preferences_group_add (display_group, self->validity_color_row);

    /* Countdown warning color picker */
    GdkRGBA warning_rgba;
    gdk_rgba_parse (&warning_rgba, otpclient_application_get_validity_warning_color (app));
    GtkColorDialog *warning_color_dialog = gtk_color_dialog_new ();
    GtkWidget *warning_color_button = gtk_color_dialog_button_new (warning_color_dialog);
    gtk_color_dialog_button_set_rgba (GTK_COLOR_DIALOG_BUTTON (warning_color_button), &warning_rgba);
    g_signal_connect (warning_color_button, "notify::rgba",
                      G_CALLBACK (on_validity_warning_color_changed), self);
    self->validity_warning_color_row = adw_action_row_new ();
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->validity_warning_color_row),
                                    _("Countdown Warning Color"));
    adw_action_row_add_suffix (ADW_ACTION_ROW (self->validity_warning_color_row), warning_color_button);
    gtk_widget_set_visible (self->validity_warning_color_row, !validity_seconds_active);
    adw_preferences_group_add (display_group, self->validity_warning_color_row);

    self->dark_theme_switch = adw_switch_row_new ();
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->dark_theme_switch), _("Dark Theme"));
    adw_switch_row_set_active (ADW_SWITCH_ROW (self->dark_theme_switch),
                               otpclient_application_get_use_dark_theme (app));
    g_signal_connect (self->dark_theme_switch, "notify::active",
                      G_CALLBACK (on_dark_theme_toggled), self);
    adw_preferences_group_add (display_group, self->dark_theme_switch);

    /* Notifications group */
    AdwPreferencesGroup *notif_group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
    adw_preferences_group_set_title (notif_group, _("Notifications"));

    self->disable_notifications_switch = adw_switch_row_new ();
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->disable_notifications_switch),
                                    _("Disable Notifications"));
    adw_switch_row_set_active (ADW_SWITCH_ROW (self->disable_notifications_switch),
                               otpclient_application_get_disable_notifications (app));
    g_signal_connect (self->disable_notifications_switch, "notify::active",
                      G_CALLBACK (on_disable_notifications_toggled), self);
    adw_preferences_group_add (notif_group, self->disable_notifications_switch);

    /* Security group */
    AdwPreferencesGroup *security_group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
    adw_preferences_group_set_title (security_group, _("Security"));

    self->auto_lock_switch = adw_switch_row_new ();
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->auto_lock_switch), _("Auto-Lock"));
#ifdef IS_FLATPAK
    adw_action_row_set_subtitle (ADW_ACTION_ROW (self->auto_lock_switch),
                                  _("Lock after inactivity and when the desktop portal reports a screen lock"));
#endif
    adw_switch_row_set_active (ADW_SWITCH_ROW (self->auto_lock_switch),
                               otpclient_application_get_auto_lock (app));
    g_signal_connect (self->auto_lock_switch, "notify::active",
                      G_CALLBACK (on_auto_lock_toggled), self);
    adw_preferences_group_add (security_group, self->auto_lock_switch);

    const char * const timeout_items[] = {
        N_("1 minute"), N_("2 minutes"), N_("5 minutes"), N_("10 minutes"),
        N_("15 minutes"), N_("30 minutes"), N_("1 hour"), NULL
    };
    static const gint inactivity_values[] = { 60, 120, 300, 600, 900, 1800, 3600 };
    guint current_inactivity = (guint) otpclient_application_get_inactivity_timeout (app);
    gboolean custom_inactivity = TRUE;
    for (guint i = 0; i < G_N_ELEMENTS (inactivity_values); i++)
        if ((guint) inactivity_values[i] == current_inactivity)
            custom_inactivity = FALSE;
    const char *timeout_translated[G_N_ELEMENTS (inactivity_values) + 2];
    for (guint i = 0; i < G_N_ELEMENTS (inactivity_values); i++)
        timeout_translated[i] = _(timeout_items[i]);
    self->custom_inactivity_index = G_N_ELEMENTS (inactivity_values);
    self->custom_inactivity_timeout = custom_inactivity ? (gint) current_inactivity : 0;
    g_autofree gchar *custom_timeout_label = NULL;
    if (custom_inactivity) {
        custom_timeout_label = g_strdup_printf (ngettext ("Custom (%u second)",
                                                          "Custom (%u seconds)",
                                                          current_inactivity),
                                                current_inactivity);
        timeout_translated[self->custom_inactivity_index] = custom_timeout_label;
    }
    timeout_translated[G_N_ELEMENTS (inactivity_values) + (custom_inactivity ? 1 : 0)] = NULL;
    GtkStringList *timeout_model = gtk_string_list_new (timeout_translated);
    self->inactivity_combo = adw_combo_row_new ();
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->inactivity_combo),
                                    _("Inactivity Timeout"));
    adw_combo_row_set_model (ADW_COMBO_ROW (self->inactivity_combo), G_LIST_MODEL (timeout_model));
    g_object_unref (timeout_model);
    /* Sync the selection to the current stored value so reopening the dialog
     * shows what's actually configured rather than always defaulting to row 0. */
    for (guint i = 0; i < G_N_ELEMENTS (inactivity_values); i++) {
        if ((guint) inactivity_values[i] == current_inactivity) {
            adw_combo_row_set_selected (ADW_COMBO_ROW (self->inactivity_combo), i);
            break;
        }
    }
    if (custom_inactivity)
        adw_combo_row_set_selected (ADW_COMBO_ROW (self->inactivity_combo),
                                    self->custom_inactivity_index);
    g_signal_connect (self->inactivity_combo, "notify::selected",
                      G_CALLBACK (on_inactivity_changed), self);
    adw_preferences_group_add (security_group, self->inactivity_combo);

    const char * const clip_timeout_items[] = {
        N_("Never"), N_("10 seconds"), N_("15 seconds"), N_("30 seconds"),
        N_("1 minute"), N_("2 minutes"), NULL
    };
    static const guint clip_timeout_values[] = { 0, 10, 15, 30, 60, 120 };
    const char *clip_translated[G_N_ELEMENTS (clip_timeout_values) + 1];
    for (guint i = 0; i < G_N_ELEMENTS (clip_timeout_values); i++)
        clip_translated[i] = _(clip_timeout_items[i]);
    clip_translated[G_N_ELEMENTS (clip_timeout_values)] = NULL;
    GtkStringList *clip_timeout_model = gtk_string_list_new (clip_translated);
    self->clipboard_clear_combo = adw_combo_row_new ();
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->clipboard_clear_combo),
                                    _("Clear Clipboard After"));
    adw_action_row_set_subtitle (ADW_ACTION_ROW (self->clipboard_clear_combo),
                                  _("Automatically clear the clipboard after copying an OTP code from this window"));
    adw_combo_row_set_model (ADW_COMBO_ROW (self->clipboard_clear_combo), G_LIST_MODEL (clip_timeout_model));
    g_object_unref (clip_timeout_model);
    /* Select current value */
    guint current_clip_timeout = otpclient_application_get_clipboard_clear_timeout (app);
    for (guint i = 0; i < G_N_ELEMENTS (clip_timeout_values); i++) {
        if (clip_timeout_values[i] == current_clip_timeout) {
            adw_combo_row_set_selected (ADW_COMBO_ROW (self->clipboard_clear_combo), i);
            break;
        }
    }
    g_signal_connect (self->clipboard_clear_combo, "notify::selected",
                      G_CALLBACK (on_clipboard_clear_changed), self);
    adw_preferences_group_add (security_group, self->clipboard_clear_combo);

    self->secret_service_switch = adw_switch_row_new ();
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->secret_service_switch),
                                    _("Use Secret Service"));
#ifdef IS_FLATPAK
    adw_action_row_set_subtitle (ADW_ACTION_ROW (self->secret_service_switch),
                                  _("Save passwords in an encrypted file protected by the desktop Secret portal. Enables automatic unlock and search across databases"));
#else
    adw_action_row_set_subtitle (ADW_ACTION_ROW (self->secret_service_switch),
                                  _("Store the database password in the system keyring so the app unlocks automatically after login. Also enables searching across all databases at once"));
#endif
    adw_switch_row_set_active (ADW_SWITCH_ROW (self->secret_service_switch),
                               otpclient_application_get_use_secret_service (app));
    g_signal_connect (self->secret_service_switch, "notify::active",
                      G_CALLBACK (on_secret_service_toggled), self);
    adw_preferences_group_add (security_group, self->secret_service_switch);

    /* #279: Auto-Lock and Secret Service are mutually exclusive. Reconcile a
     * legacy profile that has both enabled (Secret Service wins, since the lock
     * is bypassable via restart when the password is in the keyring), then set
     * the initial greyed-out state. */
    if (otpclient_application_get_auto_lock (app) &&
        otpclient_application_get_use_secret_service (app))
    {
        g_signal_handlers_block_by_func (self->auto_lock_switch,
                                         on_auto_lock_toggled, self);
        adw_switch_row_set_active (ADW_SWITCH_ROW (self->auto_lock_switch), FALSE);
        g_signal_handlers_unblock_by_func (self->auto_lock_switch,
                                           on_auto_lock_toggled, self);
        otpclient_application_set_auto_lock (self->app, FALSE);
    }
    sync_lock_exclusivity (self);

    /* Integration group */
    AdwPreferencesGroup *integration_group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
    adw_preferences_group_set_title (integration_group, _("Integration"));
    adw_preferences_group_set_description (integration_group,
                                           _("Type the keyword followed by a space and your search to surface OTP results in GNOME Shell or KDE KRunner (e.g. \"otp github\"). Changes to the keyword take effect immediately."));

    gboolean sp_enabled = otpclient_application_get_search_provider_enabled (app);

    self->search_provider_switch = adw_switch_row_new ();
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->search_provider_switch),
                                    _("Search Provider"));
    adw_switch_row_set_active (ADW_SWITCH_ROW (self->search_provider_switch), sp_enabled);
    g_signal_connect (self->search_provider_switch, "notify::active",
                      G_CALLBACK (on_search_provider_toggled), self);
    adw_preferences_group_add (integration_group, self->search_provider_switch);

    self->search_provider_keyword_entry = adw_entry_row_new ();
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->search_provider_keyword_entry),
                                    _("Search Provider Keyword"));
    {
        const gchar *kw = otpclient_application_get_search_provider_keyword (app);
        gtk_editable_set_text (GTK_EDITABLE (self->search_provider_keyword_entry), kw ? kw : "");
    }
    /* AdwEntryRow proxies to an internal GtkText; setting max_length there gives
     * us a hard typing cap that matches the daemon's defensive truncation. */
    {
        GtkEditable *delegate = gtk_editable_get_delegate (GTK_EDITABLE (self->search_provider_keyword_entry));
        if (GTK_IS_TEXT (delegate))
            gtk_text_set_max_length (GTK_TEXT (delegate), OTPCLIENT_SEARCH_KEYWORD_MAX_LEN);
    }
    gtk_widget_set_sensitive (self->search_provider_keyword_entry, sp_enabled);
    g_signal_connect (self->search_provider_keyword_entry, "notify::text",
                      G_CALLBACK (on_search_provider_keyword_changed), self);
    adw_preferences_group_add (integration_group, self->search_provider_keyword_entry);

#ifdef ENABLE_MINIMIZE_TO_TRAY
    self->minimize_to_tray_switch = adw_switch_row_new ();
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->minimize_to_tray_switch),
                                    _("Minimize to Tray"));
    adw_switch_row_set_active (ADW_SWITCH_ROW (self->minimize_to_tray_switch),
                               otpclient_application_get_minimize_to_tray (app));
    /* Disable rather than clear the preference: someone who normally runs a
     * desktop with a tray shouldn't lose the setting after one session without. */
    if (!otpclient_tray_is_available ())
    {
        gtk_widget_set_sensitive (self->minimize_to_tray_switch, FALSE);
        adw_action_row_set_subtitle (ADW_ACTION_ROW (self->minimize_to_tray_switch),
                                     _("No system tray was detected on this desktop"));
    }
    adw_preferences_group_add (integration_group, self->minimize_to_tray_switch);

    self->start_minimized_switch = adw_switch_row_new ();
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->start_minimized_switch),
                                    _("Start Minimized"));
    adw_switch_row_set_active (ADW_SWITCH_ROW (self->start_minimized_switch),
                               otpclient_application_get_start_minimized (app));
    adw_preferences_group_add (integration_group, self->start_minimized_switch);

    /* Labels in the same order as tray_icon_styles. */
    GtkStringList *tray_icon_model = gtk_string_list_new (NULL);
    gtk_string_list_append (tray_icon_model, _("Color"));
    gtk_string_list_append (tray_icon_model, _("Dark"));
    gtk_string_list_append (tray_icon_model, _("Light"));
    self->tray_icon_combo = adw_combo_row_new ();
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->tray_icon_combo),
                                    _("Tray Icon"));
    adw_action_row_set_subtitle (ADW_ACTION_ROW (self->tray_icon_combo),
                                  _("Dark suits a light panel, Light suits a dark one"));
    adw_combo_row_set_model (ADW_COMBO_ROW (self->tray_icon_combo), G_LIST_MODEL (tray_icon_model));
    g_object_unref (tray_icon_model);
    adw_combo_row_set_selected (ADW_COMBO_ROW (self->tray_icon_combo),
                                tray_icon_style_index (otpclient_application_get_tray_icon_style (app)));
    adw_preferences_group_add (integration_group, self->tray_icon_combo);

    sync_tray_rows_sensitivity (self);

    /* All handlers connected only now: sync_tray_rows_sensitivity reads the
     * minimize row and writes the other two, so nothing may fire before every
     * row exists, and selecting the current style must not count as a change. */
    g_signal_connect (self->minimize_to_tray_switch, "notify::active",
                      G_CALLBACK (on_minimize_to_tray_toggled), self);
    g_signal_connect (self->start_minimized_switch, "notify::active",
                      G_CALLBACK (on_start_minimized_toggled), self);
    g_signal_connect (self->tray_icon_combo, "notify::selected",
                      G_CALLBACK (on_tray_icon_style_changed), self);

    /* Owned by the dialog and connected to it, so both go away together. */
    g_autoptr (GSettings) tray_settings = gsettings_common_get_settings ();
    if (tray_settings != NULL)
    {
        g_signal_connect_object (tray_settings, "changed::minimize-to-tray",
                                 G_CALLBACK (on_minimize_to_tray_key_changed), self, 0);
        g_signal_connect_object (tray_settings, "changed::start-minimized",
                                 G_CALLBACK (on_start_minimized_key_changed), self, 0);
        g_object_set_data_full (G_OBJECT (self), "tray-settings",
                                g_steal_pointer (&tray_settings), g_object_unref);
    }
#endif

    /* Not gated on the tray: starting at login is useful with or without one,
     * and the two features are configured independently. */
    self->autostart_switch = adw_switch_row_new ();
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (self->autostart_switch),
                                    _("Start at Login"));
    adw_switch_row_set_active (ADW_SWITCH_ROW (self->autostart_switch),
                               otpclient_application_get_autostart (app));
    if (!autostart_is_supported ())
    {
        gtk_widget_set_sensitive (self->autostart_switch, FALSE);
        adw_action_row_set_subtitle (ADW_ACTION_ROW (self->autostart_switch),
                                     _("This desktop does not support starting apps at login"));
    }
    adw_preferences_group_add (integration_group, self->autostart_switch);
    g_signal_connect (self->autostart_switch, "notify::active",
                      G_CALLBACK (on_autostart_toggled), self);

    /* Same reasoning as the tray watcher, and its own GSettings because this
     * row exists whether or not the tray was built in. autostart_reassert can
     * clear the key from under an open dialog, after a settings import or when
     * the launch-time re-assert is refused. */
    g_autoptr (GSettings) autostart_settings = gsettings_common_get_settings ();
    if (autostart_settings != NULL)
    {
        g_signal_connect_object (autostart_settings, "changed::autostart",
                                 G_CALLBACK (on_autostart_key_changed), self, 0);
        g_object_set_data_full (G_OBJECT (self), "autostart-settings",
                                g_steal_pointer (&autostart_settings), g_object_unref);
    }

    /* Backup group - covers both app preferences (GSettings JSON) and the
     * encrypted token database. The token rows dispatch to window actions so
     * the same code path also serves the backup-age banner button. */
    AdwPreferencesGroup *backup_group = ADW_PREFERENCES_GROUP (adw_preferences_group_new ());
    adw_preferences_group_set_title (backup_group, _("Backup"));
    adw_preferences_group_set_description (backup_group,
        _("Save and restore your application preferences and your token database."));

    GtkWidget *backup_settings_row = otp_button_row_new ();
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (backup_settings_row), _("Back up app settings"));
    g_signal_connect (backup_settings_row, "activated",
                      G_CALLBACK (on_export_settings_clicked), self);
    adw_preferences_group_add (backup_group, backup_settings_row);

    GtkWidget *restore_settings_row = otp_button_row_new ();
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (restore_settings_row), _("Restore app settings"));
    g_signal_connect (restore_settings_row, "activated",
                      G_CALLBACK (on_import_settings_clicked), self);
    adw_preferences_group_add (backup_group, restore_settings_row);

    GtkWidget *backup_tokens_row = otp_button_row_new ();
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (backup_tokens_row), _("Back up tokens"));
    g_signal_connect (backup_tokens_row, "activated",
                      G_CALLBACK (on_backup_tokens_clicked), self);
    adw_preferences_group_add (backup_group, backup_tokens_row);

    GtkWidget *restore_tokens_row = otp_button_row_new ();
    adw_preferences_row_set_title (ADW_PREFERENCES_ROW (restore_tokens_row), _("Restore tokens"));
    g_signal_connect (restore_tokens_row, "activated",
                      G_CALLBACK (on_restore_tokens_clicked), self);
    adw_preferences_group_add (backup_group, restore_tokens_row);

    /* Add page */
    AdwPreferencesPage *page = ADW_PREFERENCES_PAGE (adw_preferences_page_new ());
    adw_preferences_page_set_title (page, _("Settings"));
    adw_preferences_page_set_icon_name (page, "preferences-system-symbolic");
    adw_preferences_page_add (page, display_group);
    adw_preferences_page_add (page, notif_group);
    adw_preferences_page_add (page, security_group);
    adw_preferences_page_add (page, integration_group);
    adw_preferences_page_add (page, backup_group);

    adw_preferences_dialog_add (ADW_PREFERENCES_DIALOG (self), page);

    return self;
}
