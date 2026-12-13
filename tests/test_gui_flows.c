#include <string.h>
#include <stdarg.h>
#include <libsecret/secret.h>
#include "review-fixture.h"
#include "otpclient-application.h"
#include "otpclient-window-private.h"
#include "otp-entry.h"
#include "otp-validation.h"
#include "gsettings-common.h"
#include "stale-schema.h"
#include "parse-uri.h"
#include "password-strength.h"
#include "password-strength-widget.h"
#include "database-sidebar.h"
#include "gui-misc.h"
#include "lock-app.h"
#include "dialogs/qr-display-dialog.h"
#include "dialogs/password-dialog.h"
#include "dialogs/manual-add-dialog.h"
#include "dialogs/edit-token-dialog.h"
#include "dialogs/import-dialog.h"
#include "dialogs/export-dialog.h"
#include "dialogs/sensitive-dialog.h"
#include "dialogs/whats-new-dialog.h"
#include "autostart.h"
#include "version.h"
#include "qrcode-parser.h"
#include "google-migration.pb-c.h"

/* New password for the change-password flows. It has to rate above very
 * weak, or the dialog stops at the weak-password confirmation instead. */
#define NEW_PASSWORD "Tq7-vN2k-Lp9x-Rw4m"

static OTPClientApplication *app;
static OTPClientWindow *win;

static guint password_store_calls;
static gchar *stored_password;
static gchar *stored_password_path;
static gboolean delay_password_store;
static gboolean fail_password_store;
static GTask *pending_password_store;
static guint password_store_completions;
static gint password_lookup_calls;
static gboolean provide_lookup_password;

static gboolean intercept_file_save;
static GTask *pending_file_save;

void __real_gtk_file_dialog_save (GtkFileDialog *, GtkWindow *, GCancellable *,
                                  GAsyncReadyCallback, gpointer);
GFile *__real_gtk_file_dialog_save_finish (GtkFileDialog *, GAsyncResult *, GError **);

/* Replace the desktop chooser boundary; keep export callbacks and workers real. */
void
__wrap_gtk_file_dialog_save (GtkFileDialog *dialog, GtkWindow *parent,
                              GCancellable *cancellable, GAsyncReadyCallback callback,
                              gpointer user_data)
{
    if (!intercept_file_save) {
        __real_gtk_file_dialog_save (dialog, parent, cancellable, callback, user_data);
        return;
    }
    g_assert_null (pending_file_save);
    pending_file_save = g_task_new (dialog, cancellable, callback, user_data);
}

GFile *
__wrap_gtk_file_dialog_save_finish (GtkFileDialog *dialog, GAsyncResult *result,
                                     GError **error)
{
    if (!intercept_file_save)
        return __real_gtk_file_dialog_save_finish (dialog, result, error);
    return g_task_propagate_pointer (G_TASK (result), error);
}

static void
complete_file_save (const gchar *path)
{
    g_autoptr (GTask) task = g_steal_pointer (&pending_file_save);
    g_assert_nonnull (task);
    if (path != NULL)
        g_task_return_pointer (task, g_file_new_for_path (path), g_object_unref);
    else
        g_task_return_new_error (task, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_DISMISSED,
                                 "Cancelled by test");
}

static gboolean intercept_open;
static GTask *pending_open;
static gboolean delay_lookup;
static GTask *pending_lookup;

void __real_gtk_file_dialog_open (GtkFileDialog *, GtkWindow *, GCancellable *,
                                  GAsyncReadyCallback, gpointer);
GFile *__real_gtk_file_dialog_open_finish (GtkFileDialog *, GAsyncResult *, GError **);

void
__wrap_gtk_file_dialog_open (GtkFileDialog *dialog, GtkWindow *parent,
                             GCancellable *cancellable, GAsyncReadyCallback callback,
                             gpointer user_data)
{
    if (!intercept_open) {
        __real_gtk_file_dialog_open (dialog, parent, cancellable, callback, user_data);
        return;
    }
    g_assert_null (pending_open);
    pending_open = g_task_new (dialog, cancellable, callback, user_data);
}

GFile *
__wrap_gtk_file_dialog_open_finish (GtkFileDialog *dialog, GAsyncResult *result, GError **error)
{
    if (!intercept_open)
        return __real_gtk_file_dialog_open_finish (dialog, result, error);
    return g_task_propagate_pointer (G_TASK (result), error);
}

static void
choose_existing_file (const gchar *path)
{
    g_autoptr (GTask) task = g_steal_pointer (&pending_open);
    g_assert_nonnull (task);
    g_task_return_pointer (task, g_file_new_for_path (path), g_object_unref);
}

void __real_secret_password_lookup (const SecretSchema *, GCancellable *,
                                    GAsyncReadyCallback, gpointer, ...);
gchar *__real_secret_password_lookup_finish (GAsyncResult *, GError **);

void
__wrap_secret_password_lookup (const SecretSchema *schema, GCancellable *cancellable,
                               GAsyncReadyCallback callback, gpointer data, ...)
{
    if (!delay_lookup) {
        va_list args;
        va_start (args, data);
        const gchar *attribute = va_arg (args, const gchar *);
        const gchar *value = va_arg (args, const gchar *);
        g_assert_null (va_arg (args, const gchar *));
        va_end (args);
        __real_secret_password_lookup (schema, cancellable, callback, data, attribute, value, NULL);
        return;
    }
    g_assert_null (pending_lookup);
    pending_lookup = g_task_new (NULL, cancellable, callback, data);
    /* Model a backend delivering a success after it received cancellation. */
    g_task_set_check_cancellable (pending_lookup, FALSE);
    g_task_set_source_tag (pending_lookup, __wrap_secret_password_lookup);
}

gchar *
__wrap_secret_password_lookup_finish (GAsyncResult *result, GError **error)
{
    if (g_async_result_is_tagged (result, __wrap_secret_password_lookup))
        return g_task_propagate_pointer (G_TASK (result), error);
    return __real_secret_password_lookup_finish (result, error);
}

gchar *
__wrap_secret_password_lookup_sync (const SecretSchema *schema,
                                    GCancellable *cancellable,
                                    GError **error, ...)
{
    (void) schema;
    (void) cancellable;
    (void) error;
    g_atomic_int_inc (&password_lookup_calls);
    return provide_lookup_password ? g_strdup ("test-password") : NULL;
}

/* Keep the worker, completion callback, and UI real; replace only the external
 * keyring boundary. The isolated session deliberately has no Secret Service. */
void
__wrap_secret_password_store (const SecretSchema *schema,
                              const gchar *collection,
                              const gchar *label,
                              const gchar *password,
                              GCancellable *cancellable,
                              GAsyncReadyCallback callback,
                              gpointer user_data, ...)
{
    (void) schema;
    (void) collection;
    (void) label;
    va_list args;
    va_start (args, user_data);
    g_assert_cmpstr (va_arg (args, const gchar *), ==, "string");
    const gchar *path = va_arg (args, const gchar *);
    g_assert_null (va_arg (args, const gchar *));
    g_clear_pointer (&stored_password, sensitive_secure_free);
    g_clear_pointer (&stored_password_path, g_free);
    stored_password = secure_strdup (password);
    stored_password_path = g_strdup (path);
    va_end (args);
    password_store_calls++;
    GTask *task = g_task_new (NULL, cancellable, callback, user_data);
    if (delay_password_store) {
        g_assert_null (pending_password_store);
        pending_password_store = task;
        return;
    }
    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

gboolean
__wrap_secret_password_store_finish (GAsyncResult *result, GError **error)
{
    password_store_completions++;
    return g_task_propagate_boolean (G_TASK (result), error);
}

static void
settle (void)
{
    gint64 end = g_get_monotonic_time () + 100000;
    do {
        for (guint i = 0; i < 100 && g_main_context_iteration (NULL, FALSE); i++);
        g_usleep (1000);
    } while (g_get_monotonic_time () < end);
}

static GtkWidget *
find_widget (GtkWidget *parent, GType type, const gchar *title)
{
    if (g_type_is_a (G_OBJECT_TYPE (parent), type)) {
        /* Icon-only buttons, such as the token list's action button, have no
         * label, so fall back to the icon name for those. */
        const gchar *label = GTK_IS_BUTTON (parent)
            ? (gtk_button_get_label (GTK_BUTTON (parent)) ?: gtk_button_get_icon_name (GTK_BUTTON (parent)))
            : ADW_IS_PREFERENCES_ROW (parent) ? adw_preferences_row_get_title (ADW_PREFERENCES_ROW (parent))
            : GTK_IS_LABEL (parent) ? gtk_label_get_text (GTK_LABEL (parent)) : NULL;
        if (title == NULL || g_strcmp0 (title, label) == 0)
            return parent;
    }
    for (GtkWidget *child = gtk_widget_get_first_child (parent); child != NULL;
         child = gtk_widget_get_next_sibling (child)) {
        GtkWidget *found = find_widget (child, type, title);
        if (found != NULL) return found;
    }
    return NULL;
}

static void
collect_entries (GtkWidget *parent, GPtrArray *entries)
{
    if (GTK_IS_ENTRY (parent))
        g_ptr_array_add (entries, parent);
    for (GtkWidget *child = gtk_widget_get_first_child (parent); child != NULL;
         child = gtk_widget_get_next_sibling (child))
        collect_entries (child, entries);
}

static void
collect_check_buttons (GtkWidget *parent, GPtrArray *buttons)
{
    if (GTK_IS_CHECK_BUTTON (parent))
        g_ptr_array_add (buttons, parent);
    for (GtkWidget *child = gtk_widget_get_first_child (parent); child != NULL;
         child = gtk_widget_get_next_sibling (child))
        collect_check_buttons (child, buttons);
}

static void
assert_cleared (GtkWidget *parent)
{
    if (GTK_IS_EDITABLE (parent) && !GTK_IS_SPIN_BUTTON (parent))
        g_assert_cmpstr (gtk_editable_get_text (GTK_EDITABLE (parent)), ==, "");
    if (GTK_IS_PICTURE (parent))
        g_assert_null (gtk_picture_get_paintable (GTK_PICTURE (parent)));
    for (GtkWidget *child = gtk_widget_get_first_child (parent); child != NULL;
         child = gtk_widget_get_next_sibling (child))
        assert_cleared (child);
}

static OTPEntry *
attach_fixture (ReviewFixture *fixture)
{
    review_fixture_init (fixture);
    otpclient_application_set_db_data (app, database_data_ref (fixture->db));
    otpclient_application_set_app_locked (app, FALSE);
    otpclient_window_set_db_actions_enabled (win, TRUE);
    g_list_store_remove_all (win->otp_store);
    OTPEntry *entry = otp_entry_new ("alice", "Example", NULL, "HOTP", 30, 0,
                                    "SHA1", 6, REVIEW_SECRET);
    otp_entry_update_otp (entry);
    g_list_store_append (win->otp_store, entry);
    gtk_single_selection_set_selected (win->otp_selection, 0);
    gtk_window_present (GTK_WINDOW (win));
    settle ();
    return entry;
}

static void
test_hotp_and_clipboard (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    g_assert_cmpuint (otp_entry_get_counter (entry), ==, 0);
    g_assert_null (otp_entry_get_otp_value (entry));
    /* The Action column's button for an HOTP row: icon-only, so it is found by
     * the icon that stands in for "Generate". */
    GtkWidget *button = find_widget (GTK_WIDGET (win), GTK_TYPE_BUTTON, "view-refresh-symbolic");
    g_assert_nonnull (button);
    g_signal_emit_by_name (button, "clicked");
    g_assert_cmpstr (otp_entry_get_otp_value (entry), ==, "755224");
    g_assert_cmpuint (otp_entry_get_counter (entry), ==, 1);
    gtk_single_selection_set_selected (win->otp_selection, GTK_INVALID_LIST_POSITION);
    gtk_single_selection_set_selected (win->otp_selection, 0);
    g_assert_cmpuint (otp_entry_get_counter (entry), ==, 1);

#ifdef REVIEW_CLI_PATH
    const gchar *args[] = {"--show", "--account", "alice", "--output=json", NULL};
    gchar *err = NULL;
    g_autofree gchar *out = review_cli (&fixture, args, TRUE, &err);
    g_assert_cmpstr (err, ==, "");
    g_free (err);
    json_t *rows = json_loads (out, 0, NULL);
    g_assert_nonnull (rows);
    g_assert_cmpstr (json_string_value (json_object_get (json_array_get (rows, 0), "current")), ==, "287082");
    json_decref (rows);
    /* The GUI's stale snapshot must fail without delivering a new code. */
    g_signal_emit_by_name (button, "clicked");
    g_assert_cmpstr (otp_entry_get_otp_value (entry), ==, "755224");
    g_assert_cmpuint (otp_entry_get_counter (entry), ==, 1);
#endif
    GdkClipboard *clipboard = gdk_display_get_clipboard (gdk_display_get_default ());
    g_autoptr (GdkContentProvider) external = gdk_content_provider_new_typed (G_TYPE_STRING, "copied elsewhere");
    gdk_clipboard_set_content (clipboard, external);
    settle ();
    g_assert_null (win->clipboard_content);
    g_assert_cmpuint (win->clipboard_clear_timer_id, ==, 0);
    otpclient_window_clear_clipboard_now (win);
    g_assert_true (gdk_clipboard_get_content (clipboard) == external);
    lock_app_lock (app);
    g_assert_true (gdk_clipboard_get_content (clipboard) == external);
    AdwDialog *unlock = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (win));
    if (unlock != NULL) adw_dialog_force_close (unlock);
    review_fixture_clear (&fixture);
}

static void
test_quarantine_review_can_delete_preserved_token (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    (void) entry;
    fixture.db->quarantined_tokens = json_array ();
    json_t *invalid = build_json_obj ("TOTP", "broken", "Example", REVIEW_SECRET,
                                      6, "SHA1", 30, 0, NULL);
    json_object_set_new (invalid, "digits", json_integer (99));
    json_array_append_new (fixture.db->quarantined_tokens, invalid);
    GError *err = NULL;
    update_db (fixture.db, &err);
    g_assert_no_error (err);

    otpclient_window_database_modified (win);
    g_assert_nonnull (win->quarantine_banner);
    g_assert_true (adw_banner_get_revealed (ADW_BANNER (win->quarantine_banner)));
    GtkWidget *review_button = find_widget (win->quarantine_banner, GTK_TYPE_BUTTON, "Review");
    g_assert_nonnull (review_button);
    g_signal_emit_by_name (review_button, "clicked");
    settle ();
    AdwDialog *review = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (win));
    g_assert_nonnull (review);
    GtkWidget *delete_button = find_widget (GTK_WIDGET (review), GTK_TYPE_BUTTON, "Delete");
    g_assert_nonnull (delete_button);

    /* Deleting asks first; cancelling keeps the only copy of the secret. */
    g_signal_emit_by_name (delete_button, "clicked");
    settle ();
    AdwDialog *confirm = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (win));
    g_assert_true (confirm != review);
    GtkWidget *cancel = find_widget (GTK_WIDGET (confirm), GTK_TYPE_BUTTON, "Cancel");
    g_assert_nonnull (cancel);
    g_signal_emit_by_name (cancel, "clicked");
    settle ();
    g_assert_cmpuint (db_get_quarantined_count (fixture.db), ==, 1);
    g_assert_true (adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (win)) == review);

    g_signal_emit_by_name (delete_button, "clicked");
    settle ();
    confirm = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (win));
    g_assert_true (confirm != review);
    GtkWidget *confirm_delete = find_widget (GTK_WIDGET (confirm), GTK_TYPE_BUTTON, "Delete");
    g_assert_nonnull (confirm_delete);
    g_signal_emit_by_name (confirm_delete, "clicked");
    settle ();
    g_assert_cmpuint (db_get_quarantined_count (fixture.db), ==, 0);
    g_assert_false (adw_banner_get_revealed (ADW_BANNER (win->quarantine_banner)));
    g_assert_cmpuint (json_array_size (fixture.db->in_memory_json_data), ==, 1);
    g_assert_null (adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (win)));
    review_fixture_clear (&fixture);
}

static void
test_quarantine_review_repairs_and_validates_token (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    (void) entry;
    fixture.db->quarantined_tokens = json_array ();
    json_t *invalid = build_json_obj ("TOTP", "broken", "Example", REVIEW_SECRET,
                                      6, "SHA1", 30, 0, NULL);
    json_object_set_new (invalid, "digits", json_integer (99));
    json_array_append_new (fixture.db->quarantined_tokens, invalid);
    GError *err = NULL;
    update_db (fixture.db, &err);
    g_assert_no_error (err);

    otpclient_window_database_modified (win);
    gtk_widget_activate_action (GTK_WIDGET (win), "win.review-quarantine", NULL);
    settle ();
    AdwDialog *review = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (win));
    g_assert_nonnull (review);
    GtkWidget *repair_button = find_widget (GTK_WIDGET (review), GTK_TYPE_BUTTON, "Repair…");
    g_assert_nonnull (repair_button);
    g_signal_emit_by_name (repair_button, "clicked");
    settle ();

    AdwDialog *repair = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (win));
    g_assert_nonnull (repair);
    g_autoptr (GPtrArray) entries = g_ptr_array_new ();
    collect_entries (GTK_WIDGET (repair), entries);
    g_assert_cmpuint (entries->len, >=, 6);
    gtk_editable_set_text (GTK_EDITABLE (g_ptr_array_index (entries, 5)), "6");
    GtkWidget *save = find_widget (GTK_WIDGET (repair), GTK_TYPE_BUTTON, "Validate and Save");
    g_assert_nonnull (save);
    g_signal_emit_by_name (save, "clicked");
    settle ();


    g_assert_cmpuint (db_get_quarantined_count (fixture.db), ==, 0);
    g_assert_cmpuint (json_array_size (fixture.db->in_memory_json_data), ==, 2);
    g_assert_true (otp_validate_database_root (fixture.db->in_memory_json_data, &err));
    g_assert_no_error (err);
    review_fixture_clear (&fixture);
}

/* Opens the repair form for a quarantined TOTP whose digits are out of range and
 * returns its text entries: label, issuer, group, type, algorithm, digits, period,
 * counter (the secret is a password entry and is not collected). */
static AdwDialog *
open_quarantine_repair (ReviewFixture *fixture, GPtrArray *entries)
{
    fixture->db->quarantined_tokens = json_array ();
    json_t *invalid = build_json_obj ("TOTP", "broken", "Example", REVIEW_SECRET,
                                      6, "SHA1", 30, 0, NULL);
    json_object_set_new (invalid, "digits", json_integer (99));
    json_array_append_new (fixture->db->quarantined_tokens, invalid);
    GError *err = NULL;
    update_db (fixture->db, &err);
    g_assert_no_error (err);

    otpclient_window_database_modified (win);
    gtk_widget_activate_action (GTK_WIDGET (win), "win.review-quarantine", NULL);
    settle ();
    AdwDialog *review = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (win));
    g_assert_nonnull (review);
    GtkWidget *repair_button = find_widget (GTK_WIDGET (review), GTK_TYPE_BUTTON, "Repair…");
    g_assert_nonnull (repair_button);
    g_signal_emit_by_name (repair_button, "clicked");
    settle ();

    AdwDialog *repair = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (win));
    g_assert_nonnull (repair);
    g_assert_true (repair != review);
    collect_entries (GTK_WIDGET (repair), entries);
    g_assert_cmpuint (entries->len, ==, 8);
    return repair;
}

static void
test_quarantine_repair_reports_invalid_fields (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    (void) entry;
    g_autoptr (GPtrArray) entries = g_ptr_array_new ();
    AdwDialog *repair = open_quarantine_repair (&fixture, entries);
    gtk_editable_set_text (GTK_EDITABLE (g_ptr_array_index (entries, 5)), "3");
    GtkWidget *save = find_widget (GTK_WIDGET (repair), GTK_TYPE_BUTTON, "Validate and Save");
    g_assert_nonnull (save);
    g_signal_emit_by_name (save, "clicked");
    settle ();

    AdwDialog *error = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (win));
    g_assert_true (ADW_IS_ALERT_DIALOG (error));
    g_assert_cmpstr (adw_alert_dialog_get_heading (ADW_ALERT_DIALOG (error)), ==, "Repair failed");
    g_assert_cmpuint (db_get_quarantined_count (fixture.db), ==, 1);
    g_assert_cmpuint (json_array_size (fixture.db->in_memory_json_data), ==, 1);
    GtkWidget *close = find_widget (GTK_WIDGET (error), GTK_TYPE_BUTTON, "Close");
    g_assert_nonnull (close);
    g_signal_emit_by_name (close, "clicked");
    settle ();

    AdwDialog *review = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (win));
    g_assert_true (ADW_IS_ALERT_DIALOG (review));
    g_assert_cmpstr (adw_alert_dialog_get_heading (ADW_ALERT_DIALOG (review)), ==, "Tokens requiring repair");
    adw_dialog_force_close (review);
    settle ();
    review_fixture_clear (&fixture);
}

static void
test_quarantine_repair_normalizes_case (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    (void) entry;
    g_autoptr (GPtrArray) entries = g_ptr_array_new ();
    AdwDialog *repair = open_quarantine_repair (&fixture, entries);
    gtk_editable_set_text (GTK_EDITABLE (g_ptr_array_index (entries, 3)), "totp");
    gtk_editable_set_text (GTK_EDITABLE (g_ptr_array_index (entries, 4)), "sha256");
    gtk_editable_set_text (GTK_EDITABLE (g_ptr_array_index (entries, 5)), "6");
    GtkWidget *save = find_widget (GTK_WIDGET (repair), GTK_TYPE_BUTTON, "Validate and Save");
    g_assert_nonnull (save);
    g_signal_emit_by_name (save, "clicked");
    settle ();

    g_assert_cmpuint (db_get_quarantined_count (fixture.db), ==, 0);
    g_assert_cmpuint (json_array_size (fixture.db->in_memory_json_data), ==, 2);
    json_t *repaired = json_array_get (fixture.db->in_memory_json_data, 1);
    g_assert_cmpstr (json_string_value (json_object_get (repaired, "type")), ==, "TOTP");
    g_assert_cmpstr (json_string_value (json_object_get (repaired, "algo")), ==, "SHA256");
    review_fixture_clear (&fixture);
}

static void
test_manage_groups_renames_all_matching_tokens (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    (void) entry;
    json_object_set_new (json_array_get (fixture.db->in_memory_json_data, 0),
                         "group", json_string ("Work"));
    GError *err = NULL;
    update_db (fixture.db, &err);
    g_assert_no_error (err);

    g_assert_true (gtk_widget_activate_action (GTK_WIDGET (win), "win.manage-groups", NULL));
    settle ();
    AdwDialog *dialog = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (win));
    g_assert_nonnull (dialog);
    GtkWidget *dropdown = find_widget (GTK_WIDGET (dialog), GTK_TYPE_DROP_DOWN, NULL);
    GtkWidget *entry_widget = find_widget (GTK_WIDGET (dialog), GTK_TYPE_ENTRY, NULL);
    GtkWidget *rename = find_widget (GTK_WIDGET (dialog), GTK_TYPE_BUTTON, "Rename Group");
    g_assert_nonnull (dropdown);
    g_assert_nonnull (entry_widget);
    g_assert_nonnull (rename);
    gtk_editable_set_text (GTK_EDITABLE (entry_widget), "Projects");
    g_signal_emit_by_name (rename, "clicked");
    settle ();
    g_assert_cmpstr (json_string_value (json_object_get (
        json_array_get (fixture.db->in_memory_json_data, 0), "group")), ==, "Projects");
    review_fixture_clear (&fixture);
}

static void
test_bulk_delete_restores_selected_tokens (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    (void) entry;
    GtkWidget *mode = win->bulk_mode_button;
    g_assert_true (GTK_IS_TOGGLE_BUTTON (mode));
    gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (mode), TRUE);
    settle ();
    g_autoptr (GPtrArray) checks = g_ptr_array_new ();
    collect_check_buttons (GTK_WIDGET (win), checks);
    g_assert_cmpuint (checks->len, >, 0);
    gtk_check_button_set_active (g_ptr_array_index (checks, 0), TRUE);
    g_assert_cmpuint (g_hash_table_size (win->bulk_selected_entries), ==, 1);

    g_assert_true (gtk_widget_activate_action (GTK_WIDGET (win), "win.bulk-delete", NULL));
    settle ();
    AdwDialog *confirm = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (win));
    g_assert_nonnull (confirm);
    GtkWidget *delete_button = find_widget (GTK_WIDGET (confirm), GTK_TYPE_BUTTON, "Delete");
    g_assert_nonnull (delete_button);
    g_signal_emit_by_name (delete_button, "clicked");
    settle ();
    g_assert_cmpuint (json_array_size (fixture.db->in_memory_json_data), ==, 0);

    g_assert_nonnull (win->undo_actions);
    otpclient_window_undo_latest_delete (win);
    settle ();
    g_assert_cmpuint (json_array_size (fixture.db->in_memory_json_data), ==, 1);
    g_assert_cmpstr (json_string_value (json_object_get (
        json_array_get (fixture.db->in_memory_json_data, 0), "label")), ==, "alice");
    g_assert_cmpstr (json_string_value (json_object_get (
        json_array_get (fixture.db->in_memory_json_data, 0), "secret")), ==, REVIEW_SECRET);
    GError *err = NULL;
    gsize index = 0;
    g_autoptr (GPtrArray) codes = db_generate_hotp (fixture.db, &index, 1, &err);
    g_assert_no_error (err);
    g_assert_nonnull (codes);
    g_assert_cmpstr (((DbHotpResult *) g_ptr_array_index (codes, 0))->code, ==, "755224");
    review_fixture_clear (&fixture);
}

static void
test_single_delete_and_undo_write_failures (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    json_array_append_new (fixture.db->in_memory_json_data,
        build_json_obj ("TOTP", "bob", "Example", REVIEW_SECRET, 6, "SHA1", 30, 0, NULL));
    GError *err = NULL;
    update_db (fixture.db, &err);
    g_assert_no_error (err);

    gtk_widget_activate_action (GTK_WIDGET (win), "win.delete-token", NULL);
    settle ();
    AdwDialog *dialog = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (win));
    g_assert_nonnull (dialog);
    GtkWidget *button = find_widget (GTK_WIDGET (dialog), GTK_TYPE_BUTTON, "Delete");
    g_assert_nonnull (button);
    db_test_set_fail_atomic_write (TRUE);
    g_signal_emit_by_name (button, "clicked");
    settle ();
    db_test_set_fail_atomic_write (FALSE);
    g_assert_true (json_equal (fixture.db->in_memory_json_data, fixture.db->committed_json_data));
    g_assert_cmpuint (json_array_size (fixture.db->in_memory_json_data), ==, 2);

    gtk_widget_activate_action (GTK_WIDGET (win), "win.delete-token", NULL);
    settle ();
    dialog = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (win));
    button = find_widget (GTK_WIDGET (dialog), GTK_TYPE_BUTTON, "Delete");
    g_assert_nonnull (button);
    g_signal_emit_by_name (button, "clicked");
    settle ();
    g_assert_cmpuint (json_array_size (fixture.db->in_memory_json_data), ==, 1);

    db_test_set_fail_atomic_write (TRUE);
    otpclient_window_undo_latest_delete (win);
    db_test_set_fail_atomic_write (FALSE);
    g_assert_true (json_equal (fixture.db->in_memory_json_data, fixture.db->committed_json_data));
    g_assert_cmpstr (json_string_value (json_object_get (
        json_array_get (fixture.db->in_memory_json_data, 0), "label")), ==, "bob");

    otpclient_window_undo_latest_delete (win);
    g_assert_cmpuint (json_array_size (fixture.db->in_memory_json_data), ==, 2);
    g_assert_cmpstr (json_string_value (json_object_get (
        json_array_get (fixture.db->in_memory_json_data, 0), "label")), ==, "alice");
    g_assert_cmpstr (json_string_value (json_object_get (
        json_array_get (fixture.db->in_memory_json_data, 1), "label")), ==, "bob");
    DatabaseData *reader = database_data_new (fixture.path, DEFAULT_MEMLOCK_VALUE);
    reader->key = secure_strdup ("test-password");
    load_db (reader, &err);
    g_assert_no_error (err);
    g_assert_true (json_equal (reader->in_memory_json_data, fixture.db->in_memory_json_data));
    database_data_free (reader);
    review_fixture_clear (&fixture);
}

static void
test_bulk_selection_mode_refreshes_rows (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    g_assert_false (gtk_column_view_column_get_visible (win->bulk_selection_column));
    for (guint cycle = 0; cycle < 2; cycle++) {
        gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (win->bulk_mode_button), TRUE);
        settle ();
        g_assert_true (gtk_column_view_column_get_visible (win->bulk_selection_column));
        g_autoptr (GPtrArray) checks = g_ptr_array_new ();
        collect_check_buttons (win->otp_list, checks);
        g_assert_cmpuint (checks->len, >, 0);
        for (guint i = 0; i < checks->len; i++) {
            GtkWidget *check = g_ptr_array_index (checks, i);
            g_assert_true (gtk_widget_get_visible (check));
            g_assert_false (gtk_check_button_get_active (GTK_CHECK_BUTTON (check)));
        }
        gtk_check_button_set_active (g_ptr_array_index (checks, 0), TRUE);
        g_assert_cmpuint (g_hash_table_size (win->bulk_selected_entries), ==, 1);
        gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (win->bulk_mode_button), FALSE);
        settle ();
        g_assert_false (gtk_column_view_column_get_visible (win->bulk_selection_column));
        g_assert_cmpuint (g_hash_table_size (win->bulk_selected_entries), ==, 0);
    }
    review_fixture_clear (&fixture);
}

static void
test_bulk_selection_follows_filter (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    (void) entry;
    json_array_append_new (fixture.db->in_memory_json_data,
                           build_json_obj ("TOTP", "bob", "Other", REVIEW_SECRET,
                                           6, "SHA1", 30, 0, NULL));
    GError *err = NULL;
    update_db (fixture.db, &err);
    g_assert_no_error (err);
    g_autoptr (OTPEntry) bob = otp_entry_new ("bob", "Other", NULL, "TOTP", 30, 0,
                                              "SHA1", 6, REVIEW_SECRET);
    g_list_store_append (win->otp_store, bob);

    gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (win->bulk_mode_button), TRUE);
    settle ();
    g_autoptr (GPtrArray) checks = g_ptr_array_new ();
    collect_check_buttons (win->otp_list, checks);
    g_assert_cmpuint (checks->len, ==, 2);
    for (guint i = 0; i < checks->len; i++)
        gtk_check_button_set_active (g_ptr_array_index (checks, i), TRUE);
    g_assert_cmpuint (g_hash_table_size (win->bulk_selected_entries), ==, 2);

    /* Hiding bob drops him from the selection, so an action cannot touch a
     * token the user no longer sees checked. */
    gtk_editable_set_text (GTK_EDITABLE (win->search_entry), "alice");
    g_signal_emit_by_name (win->search_entry, "search-changed");
    settle ();
    g_assert_cmpuint (g_hash_table_size (win->bulk_selected_entries), ==, 1);
    g_autoptr (GArray) indices = otpclient_window_get_bulk_selected_indices (win, NULL);
    g_assert_cmpuint (indices->len, ==, 1);
    g_assert_cmpuint (g_array_index (indices, guint, 0), ==, 0);

    gtk_editable_set_text (GTK_EDITABLE (win->search_entry), "");
    g_signal_emit_by_name (win->search_entry, "search-changed");
    settle ();
    g_assert_cmpuint (g_hash_table_size (win->bulk_selected_entries), ==, 1);
    gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (win->bulk_mode_button), FALSE);
    settle ();
    review_fixture_clear (&fixture);
}

static void
capture_import_summary (const ImportSummary *summary, gpointer user_data)
{
    ImportSummary *captured = user_data;
    *captured = *summary;
    captured->details = NULL;
}

static void
test_import_preview_duplicates_and_conflicts (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    json_t *existing = json_array_get (fixture.db->in_memory_json_data, 0);
    json_t *type = json_incref (json_object_get (existing, "type"));
    json_object_del (existing, "type");
    json_object_set_new (existing, "type", type);
    GError *err = NULL;
    update_db (fixture.db, &err);
    g_assert_no_error (err);

    ImportSummary summary = {0};
    ImportDialog *dialog = import_dialog_new (fixture.db, GTK_WIDGET (win),
                                               capture_import_summary, &summary);
    g_object_ref_sink (dialog);
    adw_dialog_present (ADW_DIALOG (dialog), GTK_WIDGET (win));
    GSList *otps = NULL;
    set_otps_from_uris (
        "otpauth://hotp/Example:alice?secret=" REVIEW_SECRET "&issuer=Example&counter=0\n"
        "otpauth://hotp/Example:alice?secret=JBSWY3DPEHPK3PXP&issuer=Example&counter=0\n"
        "otpauth://totp/Example:bob?secret=" REVIEW_SECRET "&issuer=Example\n"
        "otpauth://totp/Example:bob?secret=" REVIEW_SECRET "&issuer=Example",
        &otps);
    g_assert_cmpuint (g_slist_length (otps), ==, 4);
    import_dialog_test_preview (dialog, otps);
    g_autoptr (GPtrArray) checks = g_ptr_array_new ();
    collect_check_buttons (GTK_WIDGET (dialog), checks);
    g_assert_cmpuint (checks->len, ==, 4);
    g_assert_false (gtk_check_button_get_active (g_ptr_array_index (checks, 0)));
    g_assert_true (gtk_check_button_get_active (g_ptr_array_index (checks, 1)));
    g_assert_true (gtk_check_button_get_active (g_ptr_array_index (checks, 2)));
    g_assert_false (gtk_check_button_get_active (g_ptr_array_index (checks, 3)));
    g_assert_nonnull (strstr (gtk_check_button_get_label (g_ptr_array_index (checks, 0)), "exact duplicate"));
    g_assert_nonnull (strstr (gtk_check_button_get_label (g_ptr_array_index (checks, 1)), "different secret"));

    GtkWidget *commit = find_widget (GTK_WIDGET (dialog), GTK_TYPE_BUTTON, "Import Selected");
    g_assert_nonnull (commit);
    g_signal_emit_by_name (commit, "clicked");
    settle ();
    g_assert_cmpuint (summary.added, ==, 2);
    g_assert_cmpuint (summary.skipped_duplicates, ==, 2);
    g_assert_cmpuint (json_array_size (fixture.db->in_memory_json_data), ==, 3);
    g_object_unref (dialog);
    review_fixture_clear (&fixture);
}

/* Whether gdk-pixbuf can save a PNG here. In unprivileged Docker CI the
 * writer can be glycin, whose bwrap sandbox cannot start, so the save fails
 * at runtime even though the format is registered (see the same probe in
 * test_qrcode_parser.c). */
static gboolean
png_writer_works (void)
{
    g_autoptr (GdkPixbuf) probe = gdk_pixbuf_new (GDK_COLORSPACE_RGB, FALSE, 8, 8, 8);
    gdk_pixbuf_fill (probe, 0xffffffff);
    g_autofree gchar *tmpfile = NULL;
    gint fd = g_file_open_tmp ("otpclient-pixbuf-probe-XXXXXX.png", &tmpfile, NULL);
    if (fd < 0)
        return FALSE;
    g_close (fd, NULL);
    gboolean ok = gdk_pixbuf_save (probe, tmpfile, "png", NULL, NULL);
    g_unlink (tmpfile);
    return ok;
}

/* A Google migration QR with one valid entry and one without a secret goes
 * through the import dialog's file path: the invalid entry is counted once,
 * not once by the decoder and again by the dialog. */
static void
test_import_google_qr_counts_skipped_once (void)
{
    if (!png_writer_works ()) {
        g_test_skip ("gdk-pixbuf PNG writer unusable in this environment");
        return;
    }

    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    (void) entry;

    guint8 secret[] = { 0x48, 0x65, 0x6c, 0x6c, 0x6f };
    gchar name[] = "Example:carol";
    gchar issuer[] = "Example";
    MigrationPayload__OtpParameters valid = MIGRATION_PAYLOAD__OTP_PARAMETERS__INIT;
    valid.secret.data = secret;
    valid.secret.len = sizeof secret;
    valid.name = name;
    valid.issuer = issuer;
    valid.type = MIGRATION_PAYLOAD__OTP_TYPE__OTP_TYPE_TOTP;
    MigrationPayload__OtpParameters no_secret = MIGRATION_PAYLOAD__OTP_PARAMETERS__INIT;
    no_secret.name = name;
    MigrationPayload payload = MIGRATION_PAYLOAD__INIT;
    MigrationPayload__OtpParameters *parameters[] = { &valid, &no_secret };
    payload.n_otp_parameters = G_N_ELEMENTS (parameters);
    payload.otp_parameters = parameters;
    payload.batch_size = 1;
    gsize packed_len = migration_payload__get_packed_size (&payload);
    g_autofree guchar *packed = g_malloc (packed_len);
    migration_payload__pack (&payload, packed);
    g_autofree gchar *base64 = g_base64_encode (packed, packed_len);
    g_autofree gchar *escaped = g_uri_escape_string (base64, NULL, FALSE);
    g_autofree gchar *uri = g_strdup_printf ("otpauth-migration://offline?data=%s", escaped);
    g_autofree gchar *png = g_build_filename (fixture.dir, "migration.png", NULL);
    g_autoptr (GdkTexture) qr = qrcode_generate_texture (uri);
    g_assert_nonnull (qr);
    g_assert_true (gdk_texture_save_to_png (qr, png));

    ImportSummary summary = {0};
    ImportDialog *dialog = import_dialog_new (fixture.db, GTK_WIDGET (win),
                                               capture_import_summary, &summary);
    g_object_ref_sink (dialog);
    adw_dialog_present (ADW_DIALOG (dialog), GTK_WIDGET (win));
    AdwComboRow *format = ADW_COMBO_ROW (find_widget (GTK_WIDGET (dialog), ADW_TYPE_COMBO_ROW, "Format"));
    g_assert_nonnull (format);
    GListModel *formats = adw_combo_row_get_model (format);
    guint google = GTK_INVALID_LIST_POSITION;
    for (guint i = 0; i < g_list_model_get_n_items (formats); i++)
        if (g_strcmp0 (gtk_string_list_get_string (GTK_STRING_LIST (formats), i), "Google QR (File)") == 0)
            google = i;
    g_assert_cmpuint (google, !=, GTK_INVALID_LIST_POSITION);
    adw_combo_row_set_selected (format, google);

    intercept_open = TRUE;
    g_signal_emit_by_name (find_widget (GTK_WIDGET (dialog), GTK_TYPE_BUTTON, "Select File & Import"), "clicked");
    choose_existing_file (png);
    GtkWidget *commit = NULL;
    gint64 deadline = g_get_monotonic_time () + 10 * G_USEC_PER_SEC;
    while ((commit = find_widget (GTK_WIDGET (dialog), GTK_TYPE_BUTTON, "Import Selected")) == NULL &&
           g_get_monotonic_time () < deadline)
        g_main_context_iteration (NULL, FALSE);
    intercept_open = FALSE;
    g_assert_nonnull (commit);
    g_signal_emit_by_name (commit, "clicked");
    settle ();
    g_assert_cmpuint (summary.added, ==, 1);
    g_assert_cmpuint (summary.skipped_invalid, ==, 1);
    g_assert_cmpuint (json_array_size (fixture.db->in_memory_json_data), ==, 2);
    g_object_unref (dialog);
    review_fixture_clear (&fixture);
}

static void
test_undo_waits_for_database_operation (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    (void) entry;
    json_array_append_new (fixture.db->in_memory_json_data,
        build_json_obj ("TOTP", "bob", "Example", REVIEW_SECRET, 6, "SHA1", 30, 0, NULL));
    GError *err = NULL;
    update_db (fixture.db, &err);
    g_assert_no_error (err);

    gtk_widget_activate_action (GTK_WIDGET (win), "win.delete-token", NULL);
    settle ();
    AdwDialog *dialog = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (win));
    GtkWidget *button = find_widget (GTK_WIDGET (dialog), GTK_TYPE_BUTTON, "Delete");
    g_assert_nonnull (button);
    g_signal_emit_by_name (button, "clicked");
    settle ();
    g_assert_cmpuint (json_array_size (fixture.db->in_memory_json_data), ==, 1);

    /* Undo during an encryption job cannot write, but must not be lost: the
     * click dismisses its toast, so a fresh Undo has to be offered. */
    g_assert_true (otpclient_application_begin_database_operation (app, fixture.db));
    gpointer before = win->undo_actions->data;
    otpclient_window_undo_latest_delete (win);
    g_assert_cmpuint (json_array_size (fixture.db->in_memory_json_data), ==, 1);
    g_assert_true (win->undo_actions->data != before);
    otpclient_application_end_database_operation (app, fixture.db);

    otpclient_window_undo_latest_delete (win);
    g_assert_cmpuint (json_array_size (fixture.db->in_memory_json_data), ==, 2);
    g_assert_cmpstr (json_string_value (json_object_get (
        json_array_get (fixture.db->in_memory_json_data, 0), "label")), ==, "alice");
    g_assert_cmpstr (json_string_value (json_object_get (
        json_array_get (fixture.db->in_memory_json_data, 0), "secret")), ==, REVIEW_SECRET);
    review_fixture_clear (&fixture);
}

static void
test_bulk_group_assignment (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    (void) entry;
    json_object_set_new (json_array_get (fixture.db->in_memory_json_data, 0),
                         "group", json_string ("Personal"));
    json_array_append_new (fixture.db->in_memory_json_data,
        build_json_obj ("TOTP", "bob", "Example", REVIEW_SECRET, 6,
                        "SHA1", 30, 0, "Work"));
    GError *err = NULL;
    update_db (fixture.db, &err);
    g_assert_no_error (err);
    otpclient_window_rebuild_groups (win);

    gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (win->bulk_mode_button), TRUE);
    settle ();
    g_autoptr (GPtrArray) checks = g_ptr_array_new ();
    collect_check_buttons (GTK_WIDGET (win), checks);
    g_assert_cmpuint (checks->len, >, 0);
    gtk_check_button_set_active (g_ptr_array_index (checks, 0), TRUE);
    g_assert_cmpuint (g_hash_table_size (win->bulk_selected_entries), ==, 1);

    guint group_count = g_list_model_get_n_items (G_LIST_MODEL (win->bulk_group_model));
    guint work_index = GTK_INVALID_LIST_POSITION;
    for (guint i = 0; i < group_count; i++) {
        if (g_strcmp0 (gtk_string_list_get_string (win->bulk_group_model, i), "Work") == 0)
            work_index = i;
    }
    g_assert_cmpuint (work_index, !=, GTK_INVALID_LIST_POSITION);
    gtk_drop_down_set_selected (GTK_DROP_DOWN (win->bulk_group_dropdown), work_index);
    g_assert_true (gtk_widget_activate_action (GTK_WIDGET (win), "win.bulk-set-group", NULL));
    g_assert_cmpstr (json_string_value (json_object_get (
        json_array_get (fixture.db->in_memory_json_data, 0), "group")), ==, "Work");
    review_fixture_clear (&fixture);
}

static void
test_dialog_lock_and_export_validation (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    g_autoptr (GPtrArray) dialogs = g_ptr_array_new_with_free_func (g_object_unref);
    AdwDialog *all[] = {
        ADW_DIALOG (qr_display_dialog_new ("otpauth://totp/alice?secret=" REVIEW_SECRET, "QR")),
        ADW_DIALOG (manual_add_dialog_new (fixture.db, NULL, NULL)),
        ADW_DIALOG (edit_token_dialog_new (json_array_get (fixture.db->in_memory_json_data, 0), 0, fixture.db, NULL, NULL)),
        ADW_DIALOG (import_dialog_new (fixture.db, GTK_WIDGET (win), NULL, NULL)),
        ADW_DIALOG (export_dialog_new (fixture.db, GTK_WIDGET (win))),
        ADW_DIALOG (password_dialog_new (PASSWORD_MODE_NEW, NULL, NULL)),
    };
    for (guint i = 0; i < G_N_ELEMENTS (all); i++) {
        g_ptr_array_add (dialogs, g_object_ref_sink (all[i]));
        adw_dialog_present (all[i], GTK_WIDGET (win));
    }
    GtkWidget *export = GTK_WIDGET (all[4]);
    GtkWidget *format = find_widget (export, ADW_TYPE_COMBO_ROW, "Format");
    GtkWidget *password = find_widget (export, ADW_TYPE_PASSWORD_ENTRY_ROW, "Encryption Password");
    GtkWidget *confirm = find_widget (export, ADW_TYPE_PASSWORD_ENTRY_ROW, "Confirm Password");
    GtkWidget *button = find_widget (export, GTK_TYPE_BUTTON, "Export");
    adw_combo_row_set_selected (ADW_COMBO_ROW (format), 2);
    g_assert_false (gtk_widget_get_sensitive (button));
    gtk_editable_set_text (GTK_EDITABLE (password), "export-password");
    gtk_editable_set_text (GTK_EDITABLE (confirm), "different");
    g_assert_false (gtk_widget_get_sensitive (button));
    gtk_editable_set_text (GTK_EDITABLE (confirm), "export-password");
    g_assert_true (gtk_widget_get_sensitive (button));
    GtkWidget *secret = find_widget (GTK_WIDGET (all[1]), ADW_TYPE_PASSWORD_ENTRY_ROW, "Secret (Base32) or otpauth:// URI");
    g_assert_nonnull (secret);
    gtk_editable_set_text (GTK_EDITABLE (secret), REVIEW_SECRET);
    settle ();
    lock_app_lock (app);
    settle ();
    g_assert_true (otpclient_application_get_app_locked (app));
    g_assert_null (fixture.db->in_memory_json_data);
    for (guint i = 0; i < dialogs->len; i++) {
        AdwDialog *dialog = g_ptr_array_index (dialogs, i);
        g_assert_true (sensitive_dialog_is_closed (dialog));
        g_assert_true (g_cancellable_is_cancelled (sensitive_dialog_get_cancellable (dialog)));
        assert_cleared (GTK_WIDGET (dialog));
    }
    AdwDialog *unlock = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (win));
    g_assert_true (PASSWORD_IS_DIALOG (unlock));
    adw_dialog_close (unlock);
    settle ();
    g_assert_null (adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (win)));
    g_assert_true (otpclient_application_get_app_locked (app));
    review_fixture_clear (&fixture);
}

static ExportDialog *
present_export (ReviewFixture *fixture, guint format)
{
    ExportDialog *dialog = g_object_ref_sink (export_dialog_new (fixture->db, GTK_WIDGET (win)));
    adw_dialog_present (ADW_DIALOG (dialog), GTK_WIDGET (win));
    GtkWidget *combo = find_widget (GTK_WIDGET (dialog), ADW_TYPE_COMBO_ROW, "Format");
    adw_combo_row_set_selected (ADW_COMBO_ROW (combo), format);
    GtkWidget *password = find_widget (GTK_WIDGET (dialog), ADW_TYPE_PASSWORD_ENTRY_ROW, "Encryption Password");
    GtkWidget *confirm = find_widget (GTK_WIDGET (dialog), ADW_TYPE_PASSWORD_ENTRY_ROW, "Confirm Password");
    gtk_editable_set_text (GTK_EDITABLE (password), "export-password");
    gtk_editable_set_text (GTK_EDITABLE (confirm), "export-password");
    GtkWidget *button = find_widget (GTK_WIDGET (dialog), GTK_TYPE_BUTTON, "Export");
    g_signal_emit_by_name (button, "clicked");
    return dialog;
}

static void
wait_for_export (ExportDialog *dialog)
{
    GtkWidget *button = find_widget (GTK_WIDGET (dialog), GTK_TYPE_BUTTON, "Exporting…");
    if (button == NULL)
        button = find_widget (GTK_WIDGET (dialog), GTK_TYPE_BUTTON, "Export");
    gint64 deadline = g_get_monotonic_time () + 10 * G_USEC_PER_SEC;
    while (button != NULL && !gtk_widget_get_sensitive (button) &&
           g_get_monotonic_time () < deadline)
        settle ();
    g_assert_nonnull (button);
    g_assert_true (gtk_widget_get_sensitive (button));
    GtkWidget *success = find_widget (GTK_WIDGET (dialog), GTK_TYPE_LABEL, "Export completed successfully.");
    g_assert_nonnull (success);
    g_assert_true (gtk_widget_get_visible (success));
    GtkWidget *password = find_widget (GTK_WIDGET (dialog), ADW_TYPE_PASSWORD_ENTRY_ROW, "Encryption Password");
    g_assert_cmpstr (gtk_editable_get_text (GTK_EDITABLE (password)), ==, "");
}

static void
test_export_file_types (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    const gchar *suffixes[] = {"txt", "json", "json", "json", "bin", "2fas", "2fas"};
    const gchar *names[] = {"backup", ".backup", "backup.JSON", "backup.custom"};
    /* Dots in parent folders must not count as a filename extension. */
    g_autofree gchar *dir = g_build_filename (fixture.dir, "backups.v1", NULL);
    g_assert_cmpint (g_mkdir (dir, 0700), ==, 0);
    intercept_file_save = TRUE;
    for (guint fmt = 0; fmt < G_N_ELEMENTS (suffixes); fmt++) {
        for (guint n = 0; n < G_N_ELEMENTS (names); n++) {
            g_autoptr (ExportDialog) dialog = present_export (&fixture, fmt);
            GtkFileDialog *chooser = g_task_get_source_object (pending_file_save);
            GtkFileFilter *filter = gtk_file_dialog_get_default_filter (chooser);
            g_assert_nonnull (filter);
            GListModel *filters = gtk_file_dialog_get_filters (chooser);
            g_assert_cmpuint (g_list_model_get_n_items (filters), ==, 2);
            g_autoptr (GtkFileFilter) first = g_list_model_get_item (filters, 0);
            g_assert_true (filter == first);
            g_autofree gchar *extension = g_strconcat (".", suffixes[fmt], NULL);
            g_assert_true (g_str_has_suffix (gtk_file_dialog_get_initial_name (chooser), extension));
            g_autoptr (GFileInfo) info = g_file_info_new ();
            g_autofree gchar *filter_name = g_strconcat ("backup", extension, NULL);
            g_file_info_set_display_name (info, filter_name);
            g_assert_true (gtk_filter_match (GTK_FILTER (filter), info));
            g_file_info_set_display_name (info, "backup.wrong");
            g_assert_false (gtk_filter_match (GTK_FILTER (filter), info));

            g_autofree gchar *path = g_build_filename (dir, names[n], NULL);
            g_autofree gchar *expected = n < 2 ? g_strconcat (path, extension, NULL) : g_strdup (path);
            complete_file_save (path);
            settle ();
            wait_for_export (dialog);
            g_assert_true (g_file_test (expected, G_FILE_TEST_IS_REGULAR));
            if (n < 2)
                g_assert_false (g_file_test (path, G_FILE_TEST_EXISTS));
            g_assert_cmpint (g_remove (expected), ==, 0);
            adw_dialog_force_close (ADW_DIALOG (dialog));
            settle ();
        }
    }
    intercept_file_save = FALSE;
    g_assert_cmpint (g_rmdir (dir), ==, 0);
    review_fixture_clear (&fixture);
}

static void
test_export_extension_overwrite (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    g_autofree gchar *path = g_build_filename (fixture.dir, "backup", NULL);
    g_autofree gchar *destination = g_strconcat (path, ".json", NULL);
    intercept_file_save = TRUE;
    for (guint cancel = 0; cancel < 2; cancel++) {
        g_assert_true (g_file_set_contents (destination, "existing backup", -1, NULL));
        g_autoptr (ExportDialog) dialog = present_export (&fixture, 2);
        complete_file_save (path);
        settle ();
        g_assert_nonnull (pending_file_save);
        GtkFileDialog *chooser = g_task_get_source_object (pending_file_save);
        g_autofree gchar *initial_folder = g_file_get_path (gtk_file_dialog_get_initial_folder (chooser));
        g_assert_cmpstr (initial_folder, ==, fixture.dir);
        g_assert_cmpstr (gtk_file_dialog_get_initial_name (chooser), ==, "backup.json");
        g_autofree gchar *contents = NULL;
        g_assert_true (g_file_get_contents (destination, &contents, NULL, NULL));
        g_assert_cmpstr (contents, ==, "existing backup");
        complete_file_save (cancel ? NULL : destination);
        settle ();
        if (cancel) {
            g_clear_pointer (&contents, g_free);
            g_assert_true (g_file_get_contents (destination, &contents, NULL, NULL));
            g_assert_cmpstr (contents, ==, "existing backup");
            GtkWidget *password = find_widget (GTK_WIDGET (dialog), ADW_TYPE_PASSWORD_ENTRY_ROW, "Encryption Password");
            g_assert_cmpstr (gtk_editable_get_text (GTK_EDITABLE (password)), ==, "export-password");
        } else {
            wait_for_export (dialog);
            json_t *backup = json_load_file (destination, 0, NULL);
            g_assert_nonnull (backup);
            g_assert_true (json_is_string (json_object_get (backup, "db")));
            json_decref (backup);
        }
        g_assert_false (g_file_test (path, G_FILE_TEST_EXISTS));
        adw_dialog_force_close (ADW_DIALOG (dialog));
        settle ();
    }
    intercept_file_save = FALSE;
    review_fixture_clear (&fixture);
}

static GtkWidget *
find_label_containing (GtkWidget *parent, const gchar *needle)
{
    if (GTK_IS_LABEL (parent) &&
        strstr (gtk_label_get_text (GTK_LABEL (parent)), needle) != NULL)
        return parent;
    for (GtkWidget *child = gtk_widget_get_first_child (parent); child != NULL;
         child = gtk_widget_get_next_sibling (child)) {
        GtkWidget *found = find_label_containing (child, needle);
        if (found != NULL) return found;
    }
    return NULL;
}

static void
test_export_active_database (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    g_autoptr (GFile) database = g_file_new_for_path (fixture.path);
    g_autoptr (GBytes) before = g_file_load_bytes (database, NULL, NULL, NULL);
    g_assert_nonnull (before);
    g_autofree gchar *alias = g_build_filename (fixture.dir, "alias.json", NULL);
    g_assert_cmpint (link (fixture.path, alias), ==, 0);
    const gchar *paths[] = {fixture.path, alias};
    intercept_file_save = TRUE;
    for (guint i = 0; i < G_N_ELEMENTS (paths); i++) {
        g_autoptr (ExportDialog) dialog = present_export (&fixture, 1);
        complete_file_save (paths[i]);
        settle ();
        GtkWidget *reason = find_label_containing (GTK_WIDGET (dialog), "active database");
        g_assert_nonnull (reason);
        g_assert_true (gtk_widget_get_visible (reason));
        g_autoptr (GFile) file = g_file_new_for_path (paths[i]);
        g_autoptr (GBytes) after = g_file_load_bytes (file, NULL, NULL, NULL);
        g_assert_nonnull (after);
        g_assert_true (g_bytes_equal (before, after));
        adw_dialog_force_close (ADW_DIALOG (dialog));
        settle ();
    }
    intercept_file_save = FALSE;
    review_fixture_clear (&fixture);
}

/* The note PasswordStrengthWidget shows after Generate. */
static GtkWidget *
generated_note (AdwDialog *dialog)
{
    GtkWidget *note = find_label_containing (GTK_WIDGET (dialog), "Use the eye button");
    g_assert_nonnull (note);
    return note;
}

/* No label anywhere in the dialog holds the generated value: a GtkLabel
 * keeps copies of its text that nothing can wipe, one of them as its
 * accessible name. Only the entry rows may hold it. */
static void
assert_no_label_holds (AdwDialog   *dialog,
                       const gchar *value)
{
    g_assert_null (find_label_containing (GTK_WIDGET (dialog), value));
}

static void
test_manual_add_reports_rejected_uri (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    (void) entry;
    AdwDialog *dialog = ADW_DIALOG (manual_add_dialog_new (fixture.db, NULL, NULL));
    adw_dialog_present (dialog, GTK_WIDGET (win));
    settle ();
    GtkWidget *secret = find_widget (GTK_WIDGET (dialog), ADW_TYPE_ENTRY_ROW, "Secret (Base32) or otpauth:// URI");
    g_assert_nonnull (secret);

    /* The URI is well formed but HOTP needs a counter: name that. */
    gtk_editable_set_text (GTK_EDITABLE (secret), "otpauth://hotp/alice?secret=" REVIEW_SECRET);
    GtkWidget *reason = find_label_containing (GTK_WIDGET (dialog), "missing its counter");
    g_assert_nonnull (reason);
    g_assert_true (gtk_widget_get_visible (reason));

    gtk_editable_set_text (GTK_EDITABLE (secret), "otpauth://hotp/alice?counter=3&secret=" REVIEW_SECRET);
    g_assert_false (gtk_widget_get_visible (reason));
    g_assert_cmpstr (gtk_editable_get_text (GTK_EDITABLE (secret)), ==, REVIEW_SECRET);
    adw_dialog_force_close (dialog);
    settle ();
    review_fixture_clear (&fixture);
}

static void
test_cross_database_sources_watched_before_load (void)
{
    ReviewFixture first, second;
    g_autoptr (OTPEntry) entry = attach_fixture (&first);
    (void) entry;
    review_fixture_init (&second);
    g_autoptr (GSettings) settings = gsettings_common_get_settings ();
    g_assert_nonnull (settings);
    GVariantBuilder builder;
    g_variant_builder_init (&builder, G_VARIANT_TYPE ("a(ss)"));
    g_variant_builder_add (&builder, "(ss)", "First", first.path);
    g_variant_builder_add (&builder, "(ss)", "Second", second.path);
    g_settings_set_value (settings, "db-list", g_variant_builder_end (&builder));
    otpclient_application_set_use_secret_service (app, TRUE);

    gtk_editable_set_text (GTK_EDITABLE (win->search_entry), "alice");
    g_signal_emit_by_name (win->search_entry, "search-changed");

    /* The worker has not finished, yet the other database is already watched,
     * so a write to it during the load cannot be missed. The active one never
     * is: the app's own saves must not invalidate its own cache. */
    g_assert_true (win->cross_db_loading);
    g_assert_nonnull (win->cross_db_monitors);
    g_assert_true (g_hash_table_contains (win->cross_db_monitors, second.path));
    g_assert_false (g_hash_table_contains (win->cross_db_monitors, first.path));

    /* Locking starts a new generation and drops every monitor, so a load that
     * was in flight cannot be mistaken for the one after the next unlock. */
    guint64 generation = win->cross_db_generation;
    lock_app_lock (app);
    settle ();
    g_assert_cmpuint (win->cross_db_generation, >, generation);
    g_assert_false (win->cross_db_loading);
    g_assert_cmpuint (g_hash_table_size (win->cross_db_monitors), ==, 0);
    AdwDialog *unlock = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (win));
    if (unlock != NULL) adw_dialog_force_close (unlock);

    otpclient_application_set_use_secret_service (app, FALSE);
    g_settings_reset (settings, "db-list");
    review_fixture_clear (&second);
    review_fixture_clear (&first);
}

static void
test_cross_database_search_requires_unlock (gconstpointer data)
{
    gboolean lock_during_load = GPOINTER_TO_UINT (data) != 0;
    ReviewFixture first, second;
    g_autoptr (OTPEntry) entry = attach_fixture (&first);
    (void) entry;
    review_fixture_init (&second);
    json_array_clear (second.db->in_memory_json_data);
    json_array_append_new (second.db->in_memory_json_data,
        build_json_obj ("TOTP", "alice", "Example", REVIEW_SECRET,
                        8, "SHA1", 30, 0, NULL));
    GError *err = NULL;
    update_db (second.db, &err);
    g_assert_no_error (err);
    g_autoptr (GSettings) settings = gsettings_common_get_settings ();
    GVariantBuilder builder;
    g_variant_builder_init (&builder, G_VARIANT_TYPE ("a(ss)"));
    g_variant_builder_add (&builder, "(ss)", "First", first.path);
    g_variant_builder_add (&builder, "(ss)", "Second", second.path);
    g_settings_set_value (settings, "db-list", g_variant_builder_end (&builder));
    provide_lookup_password = TRUE;
    otpclient_application_set_use_secret_service (app, TRUE);

    /* First prove the fake keyring can load real encrypted token data. */
    gtk_editable_set_text (GTK_EDITABLE (win->search_entry), "alice");
    g_signal_emit_by_name (win->search_entry, "search-changed");
    gint64 deadline = g_get_monotonic_time () + 5 * G_USEC_PER_SEC;
    while (win->cross_db_loading && g_get_monotonic_time () < deadline)
        settle ();
    g_assert_true (win->cross_db_loaded);
    g_assert_cmpuint (g_list_model_get_n_items (
        G_LIST_MODEL (win->cross_db_store)), ==, 1);
    g_autoptr (OTPEntry) loaded = g_list_model_get_item (
        G_LIST_MODEL (win->cross_db_store), 0);
    otp_entry_test_update_otp_at (loaded, 59);
    g_assert_cmpstr (otp_entry_get_otp_value (loaded), ==, "94287082");
    g_clear_object (&loaded);
    otpclient_window_invalidate_cross_db (win);
    gtk_editable_set_text (GTK_EDITABLE (win->search_entry), "");
    g_signal_emit_by_name (win->search_entry, "search-changed");

    if (!lock_during_load)
        lock_app_enter_locked_state (app);
    gint lookups_before = g_atomic_int_get (&password_lookup_calls);
    gtk_widget_activate_action (GTK_WIDGET (win), "window.search", NULL);
    gtk_editable_set_text (GTK_EDITABLE (win->search_entry), "alice");
    g_signal_emit_by_name (win->search_entry, "search-changed");
    if (lock_during_load) {
        g_assert_true (win->cross_db_loading);
        /* Completion must check the state independently of the cleanup that
         * normally cancels the task and invalidates its generation. */
        otpclient_application_set_app_locked (app, TRUE);
    } else {
        g_assert_false (win->cross_db_loading);
    }
    deadline = g_get_monotonic_time () + 5 * G_USEC_PER_SEC;
    do {
        settle ();
    } while (win->cross_db_loading && g_get_monotonic_time () < deadline);
    g_assert_false (win->cross_db_loading);
    g_assert_false (win->cross_db_loaded);
    g_assert_cmpuint (g_list_model_get_n_items (
        G_LIST_MODEL (win->cross_db_store)), ==, 0);
    if (!lock_during_load) {
        g_assert_cmpint (g_atomic_int_get (&password_lookup_calls), ==,
                         lookups_before);
        g_assert_cmpuint (g_hash_table_size (win->cross_db_monitors), ==, 0);
    }
    otpclient_window_secure_lock_cleanup (win);
    otpclient_application_set_use_secret_service (app, FALSE);
    provide_lookup_password = FALSE;
    g_settings_reset (settings, "db-list");
    review_fixture_clear (&second);
    review_fixture_clear (&first);
}

static void
test_cross_database_hotp_opens_database (void)
{
    ReviewFixture first, second;
    g_autoptr (OTPEntry) entry = attach_fixture (&first);
    review_fixture_init (&second);
    otp_entry_set_db_name (entry, "Other database");
    otp_entry_set_db_path (entry, second.path);
    g_assert_true (gtk_widget_activate_action (GTK_WIDGET (win), "win.activate-token", NULL));
    DatabaseData *active = otpclient_application_get_db_data (app);
    g_assert_nonnull (active);
    g_assert_cmpstr (active->db_path, ==, second.path);
    g_assert_cmpuint (otp_entry_get_counter (entry), ==, 0);
    g_assert_null (otp_entry_get_otp_value (entry));
    g_assert_cmpint (json_integer_value (json_object_get (json_array_get (second.db->in_memory_json_data, 0), "counter")), ==, 0);
    AdwDialog *unlock = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (win));
    if (unlock != NULL) adw_dialog_force_close (unlock);
    review_fixture_clear (&second);
    review_fixture_clear (&first);
}

/* A double-click on a row is turned by GTK into list.activate-item, which the
 * column view re-emits as ::activate. Xvfb gives us no portable way to
 * synthesize the two presses, so emit what GTK would and check that the row
 * the position points at is the one that gets copied and revealed. */
static void
test_double_click_activates_row (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    otpclient_application_set_hide_otps (app, TRUE);
    g_assert_cmpuint (otp_entry_get_counter (entry), ==, 0);
    g_assert_false (otp_entry_get_revealed (entry));
    g_signal_emit_by_name (win->otp_list, "activate", 0u);
    g_assert_cmpstr (otp_entry_get_otp_value (entry), ==, "755224");
    g_assert_cmpuint (otp_entry_get_counter (entry), ==, 1);
    g_assert_true (otp_entry_get_revealed (entry));
    g_assert_nonnull (win->clipboard_content);
    otpclient_window_clear_clipboard_now (win);
    review_fixture_clear (&fixture);
}

/* Count the rows currently showing a countdown. The cell is the level bar's
 * parent box: which of its two children is on depends on the "show validity
 * seconds" preference, but the box itself is hidden outright when there is no
 * countdown to show. Counting rather than finding the first one keeps the
 * assertion honest when the column view is holding a recycled, unbound row. */
static guint
visible_validity_cells (GtkWidget *parent)
{
    guint n = 0;
    if (GTK_IS_LEVEL_BAR (parent)) {
        GtkWidget *box = gtk_widget_get_parent (parent);
        if (box != NULL && gtk_widget_get_visible (box))
            n++;
    }
    for (GtkWidget *child = gtk_widget_get_first_child (parent); child != NULL;
         child = gtk_widget_get_next_sibling (child))
        n += visible_validity_cells (child);
    return n;
}

/* The countdown belongs to the code it counts down, not to the cursor.
 * Selection used to gate it, back when selecting a row was what revealed a
 * code, and it no longer does either: a visible TOTP keeps its bar with
 * nothing selected, a masked one has none, and HOTP never gets one because its
 * code lasts until consumed rather than until the clock rolls over. */
static void
test_validity_follows_the_code (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) hotp = attach_fixture (&fixture);

    /* Codes visible for every row, and row 0 (the HOTP) still selected. */
    otpclient_application_set_hide_otps (app, FALSE);
    settle ();
    g_assert_cmpuint (visible_validity_cells (GTK_WIDGET (win)), ==, 0);

    g_list_store_remove_all (win->otp_store);
    g_autoptr (OTPEntry) totp = otp_entry_new ("bob", "Example", NULL, "TOTP", 30, 0,
                                               "SHA1", 6, REVIEW_SECRET);
    otp_entry_update_otp (totp);
    g_list_store_append (win->otp_store, totp);
    gtk_single_selection_set_selected (win->otp_selection, GTK_INVALID_LIST_POSITION);
    settle ();
    g_assert_cmpuint (visible_validity_cells (GTK_WIDGET (win)), ==, 1);

    /* Masking the code takes the countdown with it, and revealing the row
     * brings it back, both without the selection changing. */
    otpclient_application_set_hide_otps (app, TRUE);
    settle ();
    g_assert_cmpuint (visible_validity_cells (GTK_WIDGET (win)), ==, 0);

    otp_entry_set_revealed (totp, TRUE);
    settle ();
    g_assert_cmpuint (visible_validity_cells (GTK_WIDGET (win)), ==, 1);

    otp_entry_set_revealed (totp, FALSE);
    review_fixture_clear (&fixture);
}

/* Both ends of the "group:" prefix sync, which walks the dropdown's model
 * looking for the group the user is typing. The model reads
 * ["All", <groups...>, "Ungrouped"], so the walk has to skip a sentinel at each
 * end without ever assuming there are two of them: while the database is locked
 * the model is empty, not sentinel-only, and the old `i < n_items - 1` bound
 * underflowed to 4294967295 there and read past the end for as long as the user
 * was willing to wait, two criticals an iteration. The search box is reachable
 * on the locked page: it sits outside content_stack, and #467 deliberately
 * leaves the toolbar live after Escape. Criticals are fatal in this binary, so
 * reaching the end of this function is half the assertion. */
static void
test_group_search_bounds (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    json_array_append_new (fixture.db->in_memory_json_data,
        build_json_obj ("TOTP", "bob", "Example", REVIEW_SECRET, 6, "SHA1", 30, 0, "Work"));
    otpclient_window_rebuild_groups (win);
    settle ();
    /* All, Work, Ungrouped: the only real group is the one between them. */
    g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (win->group_list_model)), ==, 3);

    gtk_search_bar_set_search_mode (GTK_SEARCH_BAR (win->search_bar), TRUE);
    gtk_editable_set_text (GTK_EDITABLE (win->search_entry), "group:work");
    /* GtkSearchEntry delays "search-changed"; emit what it would emit. */
    g_signal_emit_by_name (win->search_entry, "search-changed");
    settle ();
    g_assert_cmpuint (gtk_drop_down_get_selected (GTK_DROP_DOWN (win->group_dropdown)), ==, 1);

    gtk_editable_set_text (GTK_EDITABLE (win->search_entry), "");
    g_signal_emit_by_name (win->search_entry, "search-changed");
    settle ();

    lock_app_lock (app);
    settle ();
    AdwDialog *unlock = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (win));
    if (unlock != NULL) adw_dialog_force_close (unlock);
    settle ();
    g_assert_true (otpclient_application_get_app_locked (app));
    g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (win->group_list_model)), ==, 0);

    /* A bare "group:" is enough: search_group becomes a non-NULL "". */
    gtk_editable_set_text (GTK_EDITABLE (win->search_entry), "group:");
    g_signal_emit_by_name (win->search_entry, "search-changed");
    settle ();

    gtk_editable_set_text (GTK_EDITABLE (win->search_entry), "");
    g_signal_emit_by_name (win->search_entry, "search-changed");
    gtk_search_bar_set_search_mode (GTK_SEARCH_BAR (win->search_bar), FALSE);
    settle ();
    review_fixture_clear (&fixture);
}

static void
test_group_search_preserves_all_matches (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    otpclient_application_set_use_secret_service (app, FALSE);
    json_object_set_new (json_array_get (fixture.db->in_memory_json_data, 0),
                         "group", json_string ("Work"));
    json_array_append_new (fixture.db->in_memory_json_data,
        build_json_obj ("TOTP", "bob", "Example", REVIEW_SECRET,
                        6, "SHA1", 30, 0, "Work Projects"));
    otpclient_window_database_modified (win);

    /* Replace an existing exact dropdown filter with a broader query. */
    gtk_drop_down_set_selected (GTK_DROP_DOWN (win->group_dropdown), 1);
    g_assert_cmpuint (g_list_model_get_n_items (
        G_LIST_MODEL (win->filter_model)), ==, 1);
    const gchar *queries[] = {
        "group:Work", "#work", "group:\"Work Projects\" bob", "group:missing"
    };
    const guint expected[] = { 2, 2, 1, 0 };
    const guint dropdown[] = { 0, 0, 2, 0 };
    for (guint i = 0; i < G_N_ELEMENTS (queries); i++) {
        gtk_editable_set_text (GTK_EDITABLE (win->search_entry), queries[i]);
        g_signal_emit_by_name (win->search_entry, "search-changed");
        g_assert_cmpuint (g_list_model_get_n_items (
            G_LIST_MODEL (win->filter_model)), ==, expected[i]);
        g_assert_cmpuint (gtk_drop_down_get_selected (
            GTK_DROP_DOWN (win->group_dropdown)), ==, dropdown[i]);
        g_assert_null (win->active_group_filter);
    }
    gtk_widget_activate_action (GTK_WIDGET (win), "win.clear-search", NULL);
    settle ();
    review_fixture_clear (&fixture);
}

static void
test_clear_filters_resets_group_only_filter (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    json_object_set_new (json_array_get (fixture.db->in_memory_json_data, 0),
                         "group", json_string ("Work"));
    otpclient_window_database_modified (win);
    gtk_widget_activate_action (GTK_WIDGET (win), "win.clear-search", NULL);

    /* All tokens are grouped, so Ungrouped displays the recovery button. */
    guint count = g_list_model_get_n_items (G_LIST_MODEL (win->group_list_model));
    gtk_drop_down_set_selected (GTK_DROP_DOWN (win->group_dropdown), count - 1);
    g_assert_cmpstr (gtk_editable_get_text (
        GTK_EDITABLE (win->search_entry)), ==, "");
    g_assert_cmpuint (g_list_model_get_n_items (
        G_LIST_MODEL (win->filter_model)), ==, 0);
    g_assert_cmpstr (gtk_stack_get_visible_child_name (
        GTK_STACK (win->content_stack)), ==, "no-search-results");
    gtk_widget_activate_action (GTK_WIDGET (win), "win.clear-search", NULL);
    g_assert_null (win->active_group_filter);
    g_assert_cmpuint (gtk_drop_down_get_selected (
        GTK_DROP_DOWN (win->group_dropdown)), ==, 0);
    g_assert_cmpuint (g_list_model_get_n_items (
        G_LIST_MODEL (win->filter_model)), ==, 1);
    g_assert_cmpstr (gtk_stack_get_visible_child_name (
        GTK_STACK (win->content_stack)), ==, "list");

    /* Clearing nonempty search text must also update the results immediately. */
    gtk_editable_set_text (GTK_EDITABLE (win->search_entry), "no such account");
    g_signal_emit_by_name (win->search_entry, "search-changed");
    g_assert_cmpuint (g_list_model_get_n_items (
        G_LIST_MODEL (win->filter_model)), ==, 0);
    gtk_widget_activate_action (GTK_WIDGET (win), "win.clear-search", NULL);
    g_assert_cmpuint (g_list_model_get_n_items (
        G_LIST_MODEL (win->filter_model)), ==, 1);
    settle ();
    review_fixture_clear (&fixture);
}

static gboolean
focus_is_within (GtkWidget *widget)
{
    GtkWidget *focus = gtk_root_get_focus (GTK_ROOT (win));
    return focus != NULL && (focus == widget || gtk_widget_is_ancestor (focus, widget));
}

static void
test_unlock_focuses_token_list (void)
{
    ReviewFixture fixture;
    review_fixture_init (&fixture);
    otpclient_application_set_db_data (app, database_data_ref (fixture.db));
    otpclient_application_set_app_locked (app, FALSE);
    otpclient_window_set_db_actions_enabled (win, TRUE);
    g_list_store_remove_all (win->otp_store);
    gtk_window_present (GTK_WINDOW (win));
    settle ();

    /* What on_unlock_done does (#445): the list is disabled while the worker
     * runs behind the loading page, then populate appends the rows, the first
     * of which flips the page to "list", and only afterwards re-enables the
     * list. Focus starts on the toolbar, where the window leaves it. */
    otpclient_window_set_db_actions_enabled (win, FALSE);
    otpclient_window_show_loading (win);
    g_assert_true (gtk_widget_grab_focus (win->settings_button));
    settle ();
    const gchar *accounts[] = { "alice", "bob" };
    for (gsize i = 0; i < G_N_ELEMENTS (accounts); i++) {
        OTPEntry *entry = otp_entry_new (accounts[i], "Example", NULL, "TOTP", 30, 0,
                                        "SHA1", 6, REVIEW_SECRET);
        otp_entry_update_otp (entry);
        g_list_store_append (win->otp_store, entry);
        g_object_unref (entry);
        g_assert_cmpstr (gtk_stack_get_visible_child_name (
            GTK_STACK (win->content_stack)), ==, "list");
    }
    /* Re-enabling is the last step of the database-open paths that do not
     * pass through hide_loading, so focus must land right here. */
    otpclient_window_set_db_actions_enabled (win, TRUE);
    g_assert_true (focus_is_within (win->otp_list));
    otpclient_window_hide_loading (win);
    settle ();
    g_assert_true (focus_is_within (win->otp_list));

    /* Steady state: an encryption job disabling and re-enabling the list
     * changes no page, so it must not pull focus back to the list. */
    gtk_search_bar_set_search_mode (GTK_SEARCH_BAR (win->search_bar), TRUE);
    settle ();
    g_assert_true (gtk_widget_grab_focus (win->search_entry));
    otpclient_window_set_db_actions_enabled (win, FALSE);
    otpclient_window_set_db_actions_enabled (win, TRUE);
    settle ();
    g_assert_true (focus_is_within (win->search_bar));

    gtk_search_bar_set_search_mode (GTK_SEARCH_BAR (win->search_bar), FALSE);
    settle ();
    review_fixture_clear (&fixture);
}

static void
test_search_keeps_focus (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    gtk_search_bar_set_search_mode (GTK_SEARCH_BAR (win->search_bar), TRUE);
    settle ();
    g_assert_true (gtk_widget_grab_focus (win->search_entry));

    /* A query that stops matching swaps in the no-results page, but the user
     * is still typing: focus must not jump to its Clear button. */
    gtk_editable_set_text (GTK_EDITABLE (win->search_entry), "zzz");
    g_signal_emit_by_name (win->search_entry, "search-changed");
    settle ();
    g_assert_cmpstr (gtk_stack_get_visible_child_name (
        GTK_STACK (win->content_stack)), ==, "no-search-results");
    g_assert_true (focus_is_within (win->search_bar));

    /* Fixing the query brings the list back, still without taking focus. */
    gtk_editable_set_text (GTK_EDITABLE (win->search_entry), "ali");
    g_signal_emit_by_name (win->search_entry, "search-changed");
    settle ();
    g_assert_cmpstr (gtk_stack_get_visible_child_name (
        GTK_STACK (win->content_stack)), ==, "list");
    g_assert_true (focus_is_within (win->search_bar));

    gtk_widget_activate_action (GTK_WIDGET (win), "win.clear-search", NULL);
    gtk_search_bar_set_search_mode (GTK_SEARCH_BAR (win->search_bar), FALSE);
    settle ();
    review_fixture_clear (&fixture);
}

static GtkDropTarget *
find_drop_target (GtkWidget *widget)
{
    g_autoptr (GListModel) controllers = gtk_widget_observe_controllers (widget);
    guint n = g_list_model_get_n_items (controllers);
    for (guint i = 0; i < n; i++) {
        g_autoptr (GObject) c = g_list_model_get_item (controllers, i);
        if (GTK_IS_DROP_TARGET (c))
            return GTK_DROP_TARGET (c);
    }
    return NULL;
}

static void
test_encryption_operation_blocks_token_actions (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    GtkWidget *generate = find_widget (GTK_WIDGET (win), GTK_TYPE_BUTTON, "view-refresh-symbolic");
    g_assert_nonnull (generate);

    /* A response that was already pending must obey the guard too. */
    gtk_widget_activate_action (GTK_WIDGET (win), "win.delete-token", NULL);
    settle ();
    AdwDialog *confirm = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (win));
    g_assert_nonnull (confirm);
    GtkWidget *remove = find_widget (GTK_WIDGET (confirm), GTK_TYPE_BUTTON, "Delete");
    g_assert_nonnull (remove);
    g_assert_true (otpclient_application_begin_database_operation (app, fixture.db));
    g_signal_emit_by_name (remove, "clicked");
    settle ();
    g_signal_emit_by_name (generate, "clicked");
    gtk_widget_activate_action (GTK_WIDGET (win), "win.activate-token", NULL);
    g_assert_cmpuint (otp_entry_get_counter (entry), ==, 0);
    g_assert_cmpint (json_integer_value (json_object_get (
        json_array_get (fixture.db->in_memory_json_data, 0), "counter")), ==, 0);

    json_t *deleted = build_json_obj ("TOTP", "deleted", "Example", REVIEW_SECRET, 6, "SHA1", 30, 0, NULL);
    otpclient_window_undo_show_single (win, fixture.db, deleted, 1);
    json_decref (deleted);
    otpclient_window_undo_latest_delete (win);
    g_assert_cmpuint (json_array_size (fixture.db->in_memory_json_data), ==, 1);

    GtkDropTarget *drop = find_drop_target (win->otp_list);
    g_assert_nonnull (drop);
    GValue value = G_VALUE_INIT;
    g_value_init (&value, G_TYPE_UINT);
    g_value_set_uint (&value, 0);
    gboolean handled = TRUE;
    g_signal_emit_by_name (drop, "drop", &value, 0.0, 0.0, &handled);
    g_value_unset (&value);
    g_assert_false (handled);
    g_assert_true (json_equal (fixture.db->in_memory_json_data, fixture.db->committed_json_data));

    gtk_widget_activate_action (GTK_WIDGET (win), "win.manage-groups", NULL);
    g_action_group_activate_action (G_ACTION_GROUP (app), "kdf-settings", NULL);
    g_action_group_activate_action (G_ACTION_GROUP (app), "change-password", NULL);
    g_action_group_activate_action (G_ACTION_GROUP (app), "db-info", NULL);
    g_assert_null (adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (win)));

    otpclient_application_end_database_operation (app, fixture.db);
    g_signal_emit_by_name (generate, "clicked");
    g_assert_cmpuint (otp_entry_get_counter (entry), ==, 1);
    otpclient_window_undo_latest_delete (win);
    g_assert_cmpuint (json_array_size (fixture.db->in_memory_json_data), ==, 2);
    review_fixture_clear (&fixture);
}

static void
test_encryption_operation_blocks_pending_edit (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    EditTokenDialog *edit = edit_token_dialog_new (
        json_array_get (fixture.db->in_memory_json_data, 0), 0, fixture.db, NULL, NULL);
    g_object_ref_sink (edit);
    adw_dialog_present (ADW_DIALOG (edit), GTK_WIDGET (win));
    GtkWidget *label = find_widget (GTK_WIDGET (edit), ADW_TYPE_ENTRY_ROW, "Label");
    GtkWidget *save = find_widget (GTK_WIDGET (edit), GTK_TYPE_BUTTON, "Save");
    g_assert_nonnull (label);
    g_assert_nonnull (save);
    gtk_editable_set_text (GTK_EDITABLE (label), "changed");

    g_assert_true (otpclient_application_begin_database_operation (app, fixture.db));
    g_signal_emit_by_name (save, "clicked");
    g_assert_true (json_equal (fixture.db->in_memory_json_data, fixture.db->committed_json_data));
    g_assert_cmpstr (json_string_value (json_object_get (
        json_array_get (fixture.db->in_memory_json_data, 0), "label")), ==, "alice");
    otpclient_application_end_database_operation (app, fixture.db);
    g_signal_emit_by_name (save, "clicked");
    settle ();
    g_assert_cmpstr (json_string_value (json_object_get (
        json_array_get (fixture.db->in_memory_json_data, 0), "label")), ==, "changed");
    g_object_unref (edit);
    review_fixture_clear (&fixture);
}

static void
test_edit_dialog_counter_bound_is_exclusive (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    (void) entry;
    EditTokenDialog *edit = edit_token_dialog_new (
        json_array_get (fixture.db->in_memory_json_data, 0), 0, fixture.db, NULL, NULL);
    g_object_ref_sink (edit);
    adw_dialog_present (ADW_DIALOG (edit), GTK_WIDGET (win));
    GtkWidget *counter = find_widget (GTK_WIDGET (edit), ADW_TYPE_ENTRY_ROW, "Next unused counter");
    GtkWidget *save = find_widget (GTK_WIDGET (edit), GTK_TYPE_BUTTON, "Save");
    g_assert_nonnull (counter);
    g_assert_nonnull (save);

    /* OTP_HOTP_COUNTER_MAX is exclusive: 2^48 must be refused by the dialog
     * itself, not by the generic validation error after the write attempt. */
    gtk_editable_set_text (GTK_EDITABLE (counter), "281474976710656");
    g_signal_emit_by_name (save, "clicked");
    settle ();
    g_assert_cmpint (json_integer_value (json_object_get (
        json_array_get (fixture.db->in_memory_json_data, 0), "counter")), ==, 0);
    g_assert_nonnull (find_label_containing (GTK_WIDGET (edit), "supported range"));

    gtk_editable_set_text (GTK_EDITABLE (counter), "281474976710655");
    g_signal_emit_by_name (save, "clicked");
    settle ();
    g_assert_cmpint (json_integer_value (json_object_get (
        json_array_get (fixture.db->in_memory_json_data, 0), "counter")), ==, 281474976710655LL);
    g_object_unref (edit);
    review_fixture_clear (&fixture);
}

/* Row order in the store has to keep matching index order in the JSON, because
 * that is how every position-addressed action resolves its token. A failed save
 * after a drag-reorder used to break exactly that: update_db's failure path
 * restores the JSON to the pre-reorder snapshot while the store keeps the new
 * order, and the next Generate on an HOTP row then advances and persists a
 * different account's counter. */
static void
test_failed_reorder_restores_row_order (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    GError *err = NULL;
    json_array_append_new (fixture.db->in_memory_json_data,
        build_json_obj ("TOTP", "bob", "Example", REVIEW_SECRET, 6, "SHA1", 30, 0, NULL));
    update_db (fixture.db, &err);
    g_assert_no_error (err);

    /* Rebuild the rows from the JSON so the two start out in step. */
    g_autoptr (OTPEntry) bob = otp_entry_new ("bob", "Example", NULL, "TOTP", 30, 0,
                                              "SHA1", 6, REVIEW_SECRET);
    otp_entry_update_otp (bob);
    g_list_store_append (win->otp_store, bob);
    settle ();
    g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (win->otp_store)), ==, 2);

    GtkDropTarget *drop = find_drop_target (win->otp_list);
    g_assert_nonnull (drop);

    /* Drop row 0 onto the lower half of row 1, which is the one arrangement
     * that asks for a real move rather than a no-op. */
    GtkWidget *button = find_widget (GTK_WIDGET (win), GTK_TYPE_BUTTON, "edit-copy-symbolic");
    g_assert_nonnull (button);
    GtkWidget *row = button;
    while (row != NULL && gtk_widget_get_parent (gtk_widget_get_parent (row)) != win->otp_list)
        row = gtk_widget_get_parent (row);
    g_assert_nonnull (row);
    graphene_point_t pt, btn;
    g_assert_true (gtk_widget_compute_point (row, win->otp_list, &GRAPHENE_POINT_INIT (0, 0), &pt));
    g_assert_true (gtk_widget_compute_point (button, win->otp_list, &GRAPHENE_POINT_INIT (0, 0), &btn));
    /* The button is where the row's "otp-entry" data is reachable by a pick, and
     * the exact vertical midpoint counts as the lower half (y >= midpoint), so
     * one point serves for both halves of what on_drop needs. */
    double drop_x = btn.x + gtk_widget_get_width (button) / 2.0;
    double drop_y = pt.y + gtk_widget_get_height (row) / 2.0;

    db_test_set_fail_atomic_write (TRUE);
    GValue value = G_VALUE_INIT;
    g_value_init (&value, G_TYPE_UINT);
    g_value_set_uint (&value, 0);
    gboolean handled = FALSE;
    g_signal_emit_by_name (drop, "drop", &value, drop_x, drop_y, &handled);
    g_value_unset (&value);
    db_test_set_fail_atomic_write (FALSE);
    g_assert_true (handled);
    settle ();

    /* The write failed, so the JSON is back in its original order and the rows
     * have to say the same thing. */
    guint n = g_list_model_get_n_items (G_LIST_MODEL (win->otp_store));
    g_assert_cmpuint (n, ==, json_array_size (fixture.db->in_memory_json_data));
    for (guint i = 0; i < n; i++) {
        g_autoptr (OTPEntry) row_entry = g_list_model_get_item (G_LIST_MODEL (win->otp_store), i);
        const gchar *label = json_string_value (
            json_object_get (json_array_get (fixture.db->in_memory_json_data, i), "label"));
        g_assert_cmpstr (otp_entry_get_account (row_entry), ==, label);
    }
    g_assert_cmpstr (json_string_value (json_object_get (
        json_array_get (fixture.db->in_memory_json_data, 0), "label")), ==, "alice");
    review_fixture_clear (&fixture);
}

/* B8: the autostart key is new in 5.2.0 and defaults to off, so an entry that
 * is already there when a launch finds the key untouched cannot be ours. The
 * startup reassert used to read the default and delete the user's file. */
static void
test_autostart_adoption (void)
{
    g_autofree gchar *dir = g_build_filename (g_get_user_config_dir (), "autostart", NULL);
    g_autofree gchar *path = g_build_filename (dir, APPLICATION_ID ".desktop", NULL);
    g_assert_cmpint (g_mkdir_with_parents (dir, 0700), ==, 0);

    g_autoptr (GSettings) settings = g_settings_new ("com.github.paolostivanin.OTPClient");
    g_settings_reset (settings, "autostart");
    otpclient_application_reload_settings (app);
    g_assert_true (otpclient_application_autostart_key_is_default (app));

    g_assert_true (g_file_set_contents (path,
        "[Desktop Entry]\nType=Application\nName=OTPClient\nExec=otpclient\n", -1, NULL));

#ifdef IS_FLATPAK
    /* A file in the sandbox's config directory says nothing about the
     * login entry maintained by the Background portal on the host. */
    g_assert_false (autostart_adopt_existing_entry (app));
    g_assert_false (otpclient_application_get_autostart (app));
    g_assert_true (otpclient_application_autostart_key_is_default (app));
    g_assert_true (g_file_test (path, G_FILE_TEST_EXISTS));
#else
    g_assert_true (autostart_adopt_existing_entry (app));
    g_assert_true (otpclient_application_get_autostart (app));
    g_assert_true (g_file_test (path, G_FILE_TEST_EXISTS));

    /* The key has a user value now, so the entry is this application's from
     * here on and a later launch must not read it as somebody else's again. */
    g_assert_false (autostart_adopt_existing_entry (app));

    /* An entry that is switched off is a no, not something to turn on. The key
     * still stops being a default, so the question is asked only once. */
    g_settings_reset (settings, "autostart");
    otpclient_application_reload_settings (app);
    g_assert_true (g_file_set_contents (path,
        "[Desktop Entry]\nType=Application\nName=OTPClient\nExec=otpclient\n"
        "X-GNOME-Autostart-enabled=false\n", -1, NULL));
    g_assert_false (autostart_adopt_existing_entry (app));
    g_assert_false (otpclient_application_get_autostart (app));
    g_assert_false (otpclient_application_autostart_key_is_default (app));
#endif

    /* No entry at all is the ordinary first launch: nothing to adopt, and the
     * key is left alone so a file that appears later is still adoptable. */
    g_settings_reset (settings, "autostart");
    otpclient_application_reload_settings (app);
    g_assert_cmpint (g_unlink (path), ==, 0);
    g_assert_false (autostart_adopt_existing_entry (app));
    g_assert_true (otpclient_application_autostart_key_is_default (app));
}

/* set_db_data() is the common replacement boundary used by the open/new-DB
 * flows that bypass switch_to_db(). It must invalidate pending async work
 * (chooser/import contexts) even when the path is unchanged, so a stale
 * context cannot be applied to the replacement database. */
static void
test_db_replacement_bumps_generation (void)
{
    guint before = otpclient_application_get_lock_generation (app);
    otpclient_application_set_db_data (app, NULL);
    g_assert_cmpuint (otpclient_application_get_lock_generation (app), >, before);

    /* Same-path replacement must also bump: a stale context keyed only to the
     * path would otherwise survive. */
    before = otpclient_application_get_lock_generation (app);
    DatabaseData *replacement = database_data_new ("/tmp/otpclient-generation.enc",
                                                   DEFAULT_MEMLOCK_VALUE);
    g_assert_true (otpclient_application_set_db_data (app, replacement));
    g_assert_cmpuint (otpclient_application_get_lock_generation (app), >, before);

    /* H1 defense in depth: a worker owns replacement while unlocking, so the
     * boundary must reject another database without changing ownership,
     * generation, or the active pointer. */
    DatabaseData *refused = database_data_new ("/tmp/otpclient-refused.enc",
                                               DEFAULT_MEMLOCK_VALUE);
    before = otpclient_application_get_lock_generation (app);
    otpclient_application_test_set_unlocking (app, TRUE);
    g_test_expect_message (NULL, G_LOG_LEVEL_WARNING,
                           "*Refusing to replace the active database*");
    g_assert_false (otpclient_application_set_db_data (app, refused));
    g_test_assert_expected_messages ();
    g_assert_true (otpclient_application_get_db_data (app) == replacement);
    g_assert_cmpuint (otpclient_application_get_lock_generation (app), ==, before);
    otpclient_application_test_set_unlocking (app, FALSE);
    database_data_free (refused);

    g_assert_true (otpclient_application_set_db_data (app, NULL));
}

static void
test_encryption_operation_guards_database_lifetime (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    DatabaseData *active = otpclient_application_get_db_data (app);
    g_assert_true (otpclient_application_begin_database_operation (app, active));
    g_assert_true (otpclient_application_is_database_operation_in_progress (app));

    DatabaseData *replacement = database_data_new ("/tmp/otpclient-operation.enc",
                                                   DEFAULT_MEMLOCK_VALUE);
    g_test_expect_message (NULL, G_LOG_LEVEL_WARNING,
                           "*Refusing to replace the active database*");
    g_assert_false (otpclient_application_set_db_data (app, replacement));
    g_test_assert_expected_messages ();
    g_assert_true (otpclient_application_get_db_data (app) == active);
    database_data_free (replacement);

    /* Auto-Lock can invalidate async UI work immediately, while the worker
     * still owns the database. Secret clearing waits until the worker exits. */
    otpclient_application_purge_secrets (app);
    g_assert_nonnull (active->key);
    g_assert_nonnull (active->in_memory_json_data);
    otpclient_application_end_database_operation (app, active);
    g_assert_false (otpclient_application_is_database_operation_in_progress (app));
    g_assert_null (active->key);
    g_assert_null (active->in_memory_json_data);
    otpclient_application_set_app_locked (app, FALSE);
    review_fixture_clear (&fixture);
}

static void
start_password_change (void)
{
    g_action_group_activate_action (G_ACTION_GROUP (app), "change-password", NULL);
    AdwDialog *dialog = adw_application_window_get_visible_dialog (
        ADW_APPLICATION_WINDOW (win));
    g_assert_nonnull (dialog);
    const gchar *titles[] = {
        "Current Password", "New Password", "Confirm Password"
    };
    const gchar *passwords[] = {
        "test-password", NEW_PASSWORD, NEW_PASSWORD
    };
    for (guint i = 0; i < G_N_ELEMENTS (titles); i++) {
        GtkWidget *row = find_widget (GTK_WIDGET (dialog),
                                      ADW_TYPE_PASSWORD_ENTRY_ROW, titles[i]);
        g_assert_nonnull (row);
        gtk_editable_set_text (GTK_EDITABLE (row), passwords[i]);
    }
    GtkWidget *button = find_widget (GTK_WIDGET (dialog),
                                     GTK_TYPE_BUTTON, "Change Password");
    g_assert_nonnull (button);
    g_signal_emit_by_name (button, "clicked");
    g_assert_true (otpclient_application_is_database_operation_in_progress (app));
}

static AdwDialog *
open_password_change (const gchar *new_password)
{
    g_action_group_activate_action (G_ACTION_GROUP (app), "change-password", NULL);
    AdwDialog *dialog = adw_application_window_get_visible_dialog (
        ADW_APPLICATION_WINDOW (win));
    g_assert_nonnull (dialog);
    /* Let it map and take its initial focus, as it has before anyone can
     * type into it. */
    settle ();
    const gchar *titles[] = { "Current Password", "New Password", "Confirm Password" };
    const gchar *passwords[] = { "test-password", new_password, new_password };
    for (guint i = 0; i < G_N_ELEMENTS (titles); i++) {
        GtkWidget *row = find_widget (GTK_WIDGET (dialog), ADW_TYPE_PASSWORD_ENTRY_ROW, titles[i]);
        g_assert_nonnull (row);
        if (passwords[i] != NULL)
            gtk_editable_set_text (GTK_EDITABLE (row), passwords[i]);
    }
    return dialog;
}

static void
wait_for_database_operation (void)
{
    /* One settle first: a click the test queued on the main loop may not
     * have started the operation yet. */
    settle ();
    gint64 deadline = g_get_monotonic_time () + 10 * G_USEC_PER_SEC;
    while (otpclient_application_is_database_operation_in_progress (app) &&
           g_get_monotonic_time () < deadline)
        settle ();
    g_assert_false (otpclient_application_is_database_operation_in_progress (app));
}

static void
assert_database_password (const gchar *path, const gchar *password)
{
    DatabaseData *reader = database_data_new (path, DEFAULT_MEMLOCK_VALUE);
    reader->key = secure_strdup (password);
    GError *err = NULL;
    load_db (reader, &err);
    g_assert_no_error (err);
    database_data_free (reader);
}

/* A very weak new password needs an explicit "Use Anyway". "Back" returns to
 * the dialog with the typed text intact and writes nothing. */
static void
test_weak_password_confirmation (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    (void) entry;
    AdwDialog *dialog = open_password_change ("password");
    GtkWidget *change = find_widget (GTK_WIDGET (dialog), GTK_TYPE_BUTTON, "Change Password");
    g_assert_nonnull (change);

    g_signal_emit_by_name (change, "clicked");
    settle ();
    g_assert_false (otpclient_application_is_database_operation_in_progress (app));
    AdwDialog *alert = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (win));
    g_assert_true (ADW_IS_ALERT_DIALOG (alert));
    GtkWidget *back = find_widget (GTK_WIDGET (alert), GTK_TYPE_BUTTON, "Back");
    g_assert_nonnull (back);
    g_signal_emit_by_name (back, "clicked");
    settle ();
    g_assert_false (otpclient_application_is_database_operation_in_progress (app));
    g_assert_true (adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (win)) == dialog);
    GtkWidget *new_row = find_widget (GTK_WIDGET (dialog), ADW_TYPE_PASSWORD_ENTRY_ROW, "New Password");
    g_assert_cmpstr (gtk_editable_get_text (GTK_EDITABLE (new_row)), ==, "password");

    g_signal_emit_by_name (change, "clicked");
    settle ();
    alert = adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (win));
    g_assert_true (ADW_IS_ALERT_DIALOG (alert));
    GtkWidget *use = find_widget (GTK_WIDGET (alert), GTK_TYPE_BUTTON, "Use Anyway");
    g_assert_nonnull (use);
    g_signal_emit_by_name (use, "clicked");
    wait_for_database_operation ();
    assert_database_password (fixture.path, "password");
    review_fixture_clear (&fixture);
}

/* "Generate Strong Password" fills both rows and shows a note, never the
 * value. Editing the row hides the note again. A generated password needs
 * no confirmation. */
static void
test_generate_password (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    (void) entry;
    AdwDialog *dialog = open_password_change (NULL);
    GtkWidget *new_row = find_widget (GTK_WIDGET (dialog), ADW_TYPE_PASSWORD_ENTRY_ROW, "New Password");
    GtkWidget *confirm_row = find_widget (GTK_WIDGET (dialog), ADW_TYPE_PASSWORD_ENTRY_ROW, "Confirm Password");
    GtkWidget *generate = find_widget (GTK_WIDGET (dialog), GTK_TYPE_BUTTON, "Generate Strong Password");
    g_assert_nonnull (generate);

    g_signal_emit_by_name (generate, "clicked");
    g_autofree gchar *generated = g_strdup (gtk_editable_get_text (GTK_EDITABLE (new_row)));
    g_assert_cmpuint (strlen (generated), ==, PASSWORD_GENERATE_LEN);
    g_assert_cmpstr (gtk_editable_get_text (GTK_EDITABLE (confirm_row)), ==, generated);
    GtkWidget *note = generated_note (dialog);
    g_assert_true (gtk_widget_get_visible (note));
    assert_no_label_holds (dialog, generated);
    g_assert_true (find_widget (GTK_WIDGET (dialog), GTK_TYPE_LABEL, "Strong") != NULL);

    /* Edit the row: the note goes away. */
    gtk_editable_set_text (GTK_EDITABLE (new_row), "something-else");
    g_assert_false (gtk_widget_get_visible (note));

    /* Generate again, over the edited text, and submit: the note is back,
     * no weak-password alert, the change runs. */
    g_signal_emit_by_name (generate, "clicked");
    g_free (generated);
    generated = g_strdup (gtk_editable_get_text (GTK_EDITABLE (new_row)));
    g_assert_true (gtk_widget_get_visible (note));
    assert_no_label_holds (dialog, generated);
    GtkWidget *change = find_widget (GTK_WIDGET (dialog), GTK_TYPE_BUTTON, "Change Password");
    g_signal_emit_by_name (change, "clicked");
    g_assert_true (otpclient_application_is_database_operation_in_progress (app));
    wait_for_database_operation ();
    assert_database_password (fixture.path, generated);
    review_fixture_clear (&fixture);
}

/* ---- Weak-password alert, generator and focus through the real
 * dialogs. Focus has regressed more than once (#445, 5.3.0, 5.3.3), and the
 * window-level focus tests above never open a dialog, so these drive the
 * same widgets a user does. ---- */

static AdwDialog *
top_dialog (void)
{
    return adw_application_window_get_visible_dialog (ADW_APPLICATION_WINDOW (win));
}

static guint
n_dialogs (void)
{
    g_autoptr (GListModel) dialogs = adw_application_window_get_dialogs (ADW_APPLICATION_WINDOW (win));
    return g_list_model_get_n_items (dialogs);
}

static GtkWidget *
row_of (AdwDialog *dialog, const gchar *title)
{
    GtkWidget *row = find_widget (GTK_WIDGET (dialog), ADW_TYPE_PASSWORD_ENTRY_ROW, title);
    g_assert_nonnull (row);
    return row;
}

static void
fill_row (AdwDialog *dialog, const gchar *title, const gchar *text)
{
    gtk_editable_set_text (GTK_EDITABLE (row_of (dialog, title)), text);
}

static const gchar *
row_text (AdwDialog *dialog, const gchar *title)
{
    return gtk_editable_get_text (GTK_EDITABLE (row_of (dialog, title)));
}

static GtkWidget *
button_of (AdwDialog *dialog, const gchar *label)
{
    GtkWidget *button = find_widget (GTK_WIDGET (dialog), GTK_TYPE_BUTTON, label);
    g_assert_nonnull (button);
    return button;
}

static const gchar *
visible_page (void)
{
    return gtk_stack_get_visible_child_name (GTK_STACK (win->content_stack));
}

static gboolean
emit_clicked (gpointer button)
{
    g_signal_emit_by_name (button, "clicked");
    g_object_unref (button);
    return G_SOURCE_REMOVE;
}

/* Click the way a pointer does: focus moves to the button first, and the
 * click arrives from a main-loop source, as input events do. */
static void
click (GtkWidget *button)
{
    g_assert_nonnull (button);
    g_assert_true (gtk_widget_is_sensitive (button));
    gtk_widget_grab_focus (button);
    g_idle_add (emit_clicked, g_object_ref (button));
    settle ();
}

static void
test_upgrade_dialog (void)
{
    g_autoptr (GSettings) settings = gsettings_common_get_settings ();
    g_settings_set_string (settings, "last-seen-version", "5.4.0");
    otpclient_application_present_window (app);
    settle ();
    AdwDialog *dialog = top_dialog ();
    g_assert_true (WHATS_NEW_IS_DIALOG (dialog));
    g_autofree gchar *seen = g_settings_get_string (settings, "last-seen-version");
    g_assert_cmpstr (seen, ==, PROJECT_VER);

    /* A single-page release must offer Done immediately. */
    GtkWidget *page = find_widget (GTK_WIDGET (dialog), ADW_TYPE_STATUS_PAGE, NULL);
    g_assert_nonnull (page);
    GtkStack *stack = GTK_STACK (gtk_widget_get_parent (page));
    while (gtk_widget_get_next_sibling (page) != NULL) {
        g_assert_true (gtk_stack_get_visible_child (stack) == page);
        click (button_of (dialog, "Next"));
        page = gtk_widget_get_next_sibling (page);
    }
    g_assert_true (gtk_stack_get_visible_child (stack) == page);
    click (button_of (dialog, "Done"));
    g_assert_null (top_dialog ());
    otpclient_application_present_window (app);
    g_assert_null (top_dialog ());
}

static void
press_enter (GtkWidget *row)
{
    g_assert_true (gtk_widget_grab_focus (row));
    g_signal_emit_by_name (row, "entry-activated");
    settle ();
}

static void
wait_for_unlock (void)
{
    settle ();
    gint64 deadline = g_get_monotonic_time () + 15 * G_USEC_PER_SEC;
    while (otpclient_application_is_unlocking (app) && g_get_monotonic_time () < deadline)
        settle ();
    g_assert_false (otpclient_application_is_unlocking (app));
    settle ();
}

/* Waits up to two seconds for focus to land inside widget. A dialog that
 * opens with animations on hands focus to its default widget a frame or
 * two after it is presented, which can be later than settle() waits. */
static gboolean
wait_for_focus_within (GtkWidget *widget)
{
    gint64 deadline = g_get_monotonic_time () + 2 * G_USEC_PER_SEC;
    while (!focus_is_within (widget) && g_get_monotonic_time () < deadline) {
        g_main_context_iteration (NULL, FALSE);
        g_usleep (1000);
    }
    return focus_is_within (widget);
}

static void
assert_weak_alert_on_top (void)
{
    AdwDialog *alert = top_dialog ();
    g_assert_true (ADW_IS_ALERT_DIALOG (alert));
    g_assert_cmpstr (adw_alert_dialog_get_heading (ADW_ALERT_DIALOG (alert)), ==, "Use a Weak Password?");
    /* It opens on the safe answer. */
    g_assert_true (wait_for_focus_within (button_of (alert, "Back")));
}

/* Takes the database out of the sidebar the way the app does: from the
 * window's list and from the saved list. */
static void
remove_sidebar_entry (const gchar *path)
{
    GListStore *store = otpclient_window_get_db_store (win);
    for (guint i = 0; i < g_list_model_get_n_items (G_LIST_MODEL (store)); i++) {
        g_autoptr (DatabaseEntry) entry = g_list_model_get_item (G_LIST_MODEL (store), i);
        if (g_strcmp0 (database_entry_get_path (entry), path) == 0) {
            gui_misc_remove_db_from_list (store, i);
            return;
        }
    }
}

/* What a flow that creates or opens a database persists: the primary path,
 * in GSettings and in the key file the CLI reads, and the saved sidebar
 * list. Put back at the end, so the next test does not start with a
 * primary database that no longer exists. */
typedef struct {
    GVariant *db_path;
    GVariant *db_list;
    gchar *cfg_path;
    gchar *cfg_contents;   /* NULL: there was no key file */
    gsize cfg_len;
} SavedDbConfig;

static void
saved_db_config_take (SavedDbConfig *saved)
{
    g_autoptr (GSettings) settings = gsettings_common_get_settings ();
    g_assert_nonnull (settings);
    saved->db_path = g_settings_get_value (settings, "db-path");
    saved->db_list = g_settings_get_value (settings, "db-list");
    saved->cfg_path = g_build_filename (g_get_user_config_dir (), "otpclient.cfg", NULL);
    saved->cfg_contents = NULL;
    saved->cfg_len = 0;
    if (!g_file_get_contents (saved->cfg_path, &saved->cfg_contents, &saved->cfg_len, NULL))
        saved->cfg_contents = NULL;
}

static void
saved_db_config_restore (SavedDbConfig *saved)
{
    g_autoptr (GSettings) settings = gsettings_common_get_settings ();
    g_assert_nonnull (settings);
    g_assert_true (g_settings_set_value (settings, "db-path", saved->db_path));
    g_assert_true (g_settings_set_value (settings, "db-list", saved->db_list));
    g_autoptr (GVariant) db_path = g_settings_get_value (settings, "db-path");
    g_autoptr (GVariant) db_list = g_settings_get_value (settings, "db-list");
    g_assert_true (g_variant_equal (db_path, saved->db_path));
    g_assert_true (g_variant_equal (db_list, saved->db_list));
    if (saved->cfg_contents != NULL)
        g_assert_true (g_file_set_contents (saved->cfg_path, saved->cfg_contents, saved->cfg_len, NULL));
    else if (g_file_test (saved->cfg_path, G_FILE_TEST_EXISTS))
        g_assert_cmpint (g_remove (saved->cfg_path), ==, 0);
    g_clear_pointer (&saved->db_path, g_variant_unref);
    g_clear_pointer (&saved->db_list, g_variant_unref);
    g_clear_pointer (&saved->cfg_path, g_free);
    g_clear_pointer (&saved->cfg_contents, g_free);
}

/* Removes a test's directory with everything in it (the database, its
 * lock file, its backups) and fails if anything stays behind. */
static void
remove_fixture_dir (const gchar *dir)
{
    GDir *d = g_dir_open (dir, 0, NULL);
    g_assert_nonnull (d);
    const gchar *name;
    while ((name = g_dir_read_name (d)) != NULL) {
        g_autofree gchar *path = g_build_filename (dir, name, NULL);
        g_assert_cmpint (g_remove (path), ==, 0);
    }
    g_dir_close (d);
    g_assert_cmpint (g_rmdir (dir), ==, 0);
}

static guint submissions;
static gsize submitted_len;
static gboolean reject_submissions;

static gboolean
record_submission (const gchar *current_password,
                   const gchar *password,
                   gchar      **error_message,
                   gpointer     user_data)
{
    (void) current_password;
    (void) user_data;
    submissions++;
    submitted_len = password != NULL ? strlen (password) : 0;
    if (reject_submissions) {
        *error_message = g_strdup ("Rejected by test");
        return FALSE;
    }
    return TRUE;
}

static AdwDialog *
present_recording_dialog (PasswordDialogMode mode)
{
    submissions = 0;
    submitted_len = 0;
    reject_submissions = FALSE;
    AdwDialog *dialog = ADW_DIALOG (password_dialog_new_full (mode, record_submission, NULL, NULL));
    adw_dialog_present (dialog, GTK_WIDGET (win));
    settle ();
    return dialog;
}

/* The alert cannot stack, Escape on it changes nothing, a rejected
 * "Use Anyway" puts the cursor back in the form, and the next very weak
 * attempt is confirmed again. */
static void
test_weak_alert_guards (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    (void) entry;
    AdwDialog *dialog = present_recording_dialog (PASSWORD_MODE_NEW);
    fill_row (dialog, "New Password", "password");
    fill_row (dialog, "Confirm Password", "password");
    GtkWidget *create = button_of (dialog, "Create");

    /* A double click, or Enter right after a click, in one main-loop turn. */
    g_signal_emit_by_name (create, "clicked");
    g_signal_emit_by_name (create, "clicked");
    g_signal_emit_by_name (row_of (dialog, "Confirm Password"), "entry-activated");
    settle ();
    g_assert_cmpuint (n_dialogs (), ==, 2);
    assert_weak_alert_on_top ();
    g_assert_cmpuint (submissions, ==, 0);

    /* Escape answers "back": nothing submitted, the text stays. */
    adw_dialog_close (top_dialog ());
    settle ();
    g_assert_true (top_dialog () == dialog);
    g_assert_cmpuint (submissions, ==, 0);
    g_assert_cmpstr (row_text (dialog, "New Password"), ==, "password");
    g_assert_cmpstr (row_text (dialog, "Confirm Password"), ==, "password");

    /* "Use Anyway" submits exactly once, with the typed password. When the
     * submission is refused, the form is cleared and keeps focus. */
    reject_submissions = TRUE;
    click (create);
    assert_weak_alert_on_top ();
    click (button_of (top_dialog (), "Use Anyway"));
    g_assert_cmpuint (submissions, ==, 1);
    g_assert_cmpuint (submitted_len, ==, strlen ("password"));
    g_assert_true (top_dialog () == dialog);
    GtkWidget *error = find_widget (GTK_WIDGET (dialog), GTK_TYPE_LABEL, "Rejected by test");
    g_assert_nonnull (error);
    g_assert_true (gtk_widget_get_visible (error));
    g_assert_cmpstr (row_text (dialog, "New Password"), ==, "");
    g_assert_true (focus_is_within (row_of (dialog, "New Password")));

    /* The earlier "Use Anyway" does not carry over. */
    reject_submissions = FALSE;
    fill_row (dialog, "New Password", "password");
    fill_row (dialog, "Confirm Password", "password");
    click (create);
    assert_weak_alert_on_top ();
    click (button_of (top_dialog (), "Use Anyway"));
    g_assert_cmpuint (submissions, ==, 2);
    g_assert_cmpuint (n_dialogs (), ==, 0);
    review_fixture_clear (&fixture);
}

/* "Use Anyway" approves the password the alert was raised for. Rows that
 * change while it is up (nothing a pointer can do, the alert is modal, but
 * code can) are not submitted on its say-so; the next submission checks
 * them from scratch. An alert that is no longer the one the dialog waits
 * on cannot answer for it either. */
static void
test_weak_alert_rows_changed (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    (void) entry;
    AdwDialog *dialog = present_recording_dialog (PASSWORD_MODE_NEW);
    fill_row (dialog, "New Password", "hunter");
    fill_row (dialog, "Confirm Password", "hunter");
    GtkWidget *create = button_of (dialog, "Create");

    click (create);
    assert_weak_alert_on_top ();
    fill_row (dialog, "New Password", "hunter2");
    fill_row (dialog, "Confirm Password", "hunter2");
    click (button_of (top_dialog (), "Use Anyway"));
    g_assert_cmpuint (submissions, ==, 0);
    g_assert_true (top_dialog () == dialog);
    g_assert_cmpstr (row_text (dialog, "New Password"), ==, "hunter2");

    /* An earlier alert answering late: ignored, and the current alert still
     * blocks a second submission. */
    click (create);
    assert_weak_alert_on_top ();
    g_autoptr (AdwDialog) stale = g_object_ref (top_dialog ());
    adw_dialog_close (stale);
    settle ();
    g_assert_true (top_dialog () == dialog);
    click (create);
    assert_weak_alert_on_top ();
    AdwDialog *current = top_dialog ();
    g_assert_true (current != stale);
    g_signal_emit_by_name (stale, "response", "use");
    settle ();
    g_assert_cmpuint (submissions, ==, 0);
    g_assert_true (top_dialog () == current);
    g_signal_emit_by_name (create, "clicked");
    settle ();
    g_assert_cmpuint (n_dialogs (), ==, 2);

    /* The value now on screen, once reviewed, goes through. */
    click (button_of (current, "Use Anyway"));
    g_assert_cmpuint (submissions, ==, 1);
    g_assert_cmpuint (submitted_len, ==, strlen ("hunter2"));
    g_assert_cmpuint (n_dialogs (), ==, 0);
    review_fixture_clear (&fixture);
}

/* Entries that do not match leave the cursor in the confirmation row, the
 * one to fix, not on the button that was clicked. */
static void
test_mismatch_focuses_confirm (gconstpointer data)
{
    PasswordDialogMode mode = GPOINTER_TO_INT (data);
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    (void) entry;
    AdwDialog *dialog = present_recording_dialog (mode);
    if (mode == PASSWORD_MODE_CHANGE)
        fill_row (dialog, "Current Password", "test-password");
    fill_row (dialog, "New Password", NEW_PASSWORD);
    fill_row (dialog, "Confirm Password", NEW_PASSWORD "x");
    GtkWidget *submit = button_of (dialog, mode == PASSWORD_MODE_NEW ? "Create" : "Change Password");
    click (submit);
    g_assert_cmpuint (submissions, ==, 0);
    GtkWidget *error = find_widget (GTK_WIDGET (dialog), GTK_TYPE_LABEL, "Passwords do not match");
    g_assert_nonnull (error);
    g_assert_true (gtk_widget_get_visible (error));
    g_assert_true (focus_is_within (row_of (dialog, "Confirm Password")));
    g_assert_cmpstr (row_text (dialog, "Confirm Password"), ==, NEW_PASSWORD "x");
    adw_dialog_close (dialog);
    settle ();
    review_fixture_clear (&fixture);
}

/* Unlocking keeps the focus handling it has always had when the callback
 * refuses on the spot: the dialog does not move the cursor itself. */
static void
test_decrypt_rejection_focus_unchanged (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    (void) entry;
    AdwDialog *dialog = present_recording_dialog (PASSWORD_MODE_DECRYPT);
    reject_submissions = TRUE;
    fill_row (dialog, "Password", "test-password");
    click (button_of (dialog, "Unlock"));
    g_assert_cmpuint (submissions, ==, 1);
    GtkWidget *error = find_widget (GTK_WIDGET (dialog), GTK_TYPE_LABEL, "Rejected by test");
    g_assert_nonnull (error);
    g_assert_true (gtk_widget_get_visible (error));
    g_assert_false (focus_is_within (row_of (dialog, "Password")));
    adw_dialog_close (dialog);
    settle ();
    review_fixture_clear (&fixture);
}

static guint released_contexts;

static void
count_released_context (gpointer data)
{
    (void) data;
    released_contexts++;
}

/* The window goes away with the alert up (teardown): nothing keeps the
 * password dialog alive, so it is wiped and its context released. */
static void
test_weak_alert_window_destroyed (void)
{
    GtkWidget *other = adw_window_new ();
    gtk_window_present (GTK_WINDOW (other));
    settle ();
    submissions = 0;
    reject_submissions = FALSE;
    released_contexts = 0;
    AdwDialog *dialog = ADW_DIALOG (password_dialog_new_full (PASSWORD_MODE_NEW, record_submission,
                                                              NULL, count_released_context));
    adw_dialog_present (dialog, other);
    settle ();
    fill_row (dialog, "New Password", "password");
    fill_row (dialog, "Confirm Password", "password");
    g_signal_emit_by_name (button_of (dialog, "Create"), "clicked");
    settle ();
    AdwDialog *alert = adw_window_get_visible_dialog (ADW_WINDOW (other));
    g_assert_true (ADW_IS_ALERT_DIALOG (alert));
    g_object_add_weak_pointer (G_OBJECT (dialog), (gpointer *) &dialog);
    g_object_add_weak_pointer (G_OBJECT (alert), (gpointer *) &alert);

    gtk_window_destroy (GTK_WINDOW (other));
    settle ();
    g_assert_null (alert);
    g_assert_null (dialog);
    g_assert_cmpuint (released_contexts, ==, 1);
    g_assert_cmpuint (submissions, ==, 0);
}

/* Unlocking an existing database never rates the password. */
static void
test_decrypt_dialog_unchanged (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    (void) entry;
    AdwDialog *dialog = present_recording_dialog (PASSWORD_MODE_DECRYPT);
    g_assert_null (find_widget (GTK_WIDGET (dialog), PASSWORD_STRENGTH_TYPE_WIDGET, NULL));
    g_assert_null (find_widget (GTK_WIDGET (dialog), GTK_TYPE_LEVEL_BAR, NULL));
    g_assert_null (find_widget (GTK_WIDGET (dialog), GTK_TYPE_BUTTON, "Generate Strong Password"));
    g_assert_cmpint (password_strength_estimate ("test-password", NULL, NULL), ==, PWD_STRENGTH_VERY_WEAK);
    fill_row (dialog, "Password", "test-password");
    click (button_of (dialog, "Unlock"));
    g_assert_cmpuint (submissions, ==, 1);
    g_assert_cmpuint (submitted_len, ==, strlen ("test-password"));
    g_assert_cmpuint (n_dialogs (), ==, 0);
    review_fixture_clear (&fixture);
}

/* Generate replaces typed text in both rows, a second Generate gives a new
 * value, and the value appears in no label: the note tells the user to use
 * the row's eye button, which does reveal it, in the row. The note goes
 * with any other change to the row, and the value never reaches the
 * primary selection. */
static void
test_generated_password_note (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    (void) entry;
    AdwDialog *dialog = present_recording_dialog (PASSWORD_MODE_NEW);
    GtkWidget *new_row = row_of (dialog, "New Password");
    GtkWidget *confirm_row = row_of (dialog, "Confirm Password");
    GtkWidget *generate = button_of (dialog, "Generate Strong Password");
    GtkWidget *level_bar = find_widget (GTK_WIDGET (dialog), GTK_TYPE_LEVEL_BAR, NULL);
    GtkWidget *note = generated_note (dialog);
    g_assert_nonnull (level_bar);
    g_assert_false (gtk_widget_get_visible (note));

    gtk_editable_set_text (GTK_EDITABLE (new_row), "password");
    gtk_test_accessible_assert_property (level_bar, GTK_ACCESSIBLE_PROPERTY_VALUE_TEXT, "Very weak");
    g_assert_false (gtk_widget_get_visible (note));
    g_autofree gchar *first = NULL;
    for (guint i = 0; i < 2; i++) {
        click (generate);
        const gchar *value = gtk_editable_get_text (GTK_EDITABLE (new_row));
        g_assert_cmpuint (strlen (value), ==, PASSWORD_GENERATE_LEN);
        g_assert_cmpstr (gtk_editable_get_text (GTK_EDITABLE (confirm_row)), ==, value);
        if (i == 0)
            first = g_strdup (value);
        else
            g_assert_cmpstr (value, !=, first);
        g_assert_true (gtk_widget_get_visible (note));
        assert_no_label_holds (dialog, value);
        gtk_test_accessible_assert_property (level_bar, GTK_ACCESSIBLE_PROPERTY_VALUE_TEXT, "Strong");
    }
    g_autofree gchar *generated = g_strdup (gtk_editable_get_text (GTK_EDITABLE (new_row)));

    /* The eye button the note points at: the row starts concealed and the
     * button reveals the value there, still in no label. */
    GtkWidget *text = find_widget (new_row, GTK_TYPE_TEXT, NULL);
    GtkWidget *eye = find_widget (new_row, GTK_TYPE_BUTTON, "view-reveal-symbolic");
    g_assert_nonnull (text);
    g_assert_nonnull (eye);
    g_assert_false (gtk_text_get_visibility (GTK_TEXT (text)));
    g_signal_emit_by_name (eye, "clicked");
    g_assert_true (gtk_text_get_visibility (GTK_TEXT (text)));
    g_assert_true (gtk_widget_get_visible (note));
    assert_no_label_holds (dialog, generated);
    g_signal_emit_by_name (eye, "clicked");
    g_assert_false (gtk_text_get_visibility (GTK_TEXT (text)));

    settle ();
    GdkClipboard *primary = gtk_widget_get_primary_clipboard (GTK_WIDGET (win));
    GdkContentProvider *content = gdk_clipboard_get_content (primary);
    if (content != NULL) {
        GValue value = G_VALUE_INIT;
        g_value_init (&value, G_TYPE_STRING);
        if (gdk_content_provider_get_value (content, &value, NULL))
            g_assert_null (g_strstr_len (g_value_get_string (&value), -1, generated));
        g_value_unset (&value);
    }

    /* The confirm row is not what the note is about: editing it keeps the
     * note, editing the password row removes it. */
    gtk_editable_set_text (GTK_EDITABLE (confirm_row), "typed");
    g_assert_true (gtk_widget_get_visible (note));
    gtk_editable_insert_text (GTK_EDITABLE (new_row), "x", 1, &(int){ PASSWORD_GENERATE_LEN });
    g_assert_false (gtk_widget_get_visible (note));

    /* Lock closes the dialog, and clearing its rows takes the note away. */
    click (generate);
    g_assert_true (gtk_widget_get_visible (note));
    g_object_ref (note);
    lock_app_lock (app);
    settle ();
    g_assert_false (gtk_widget_get_visible (note));
    g_object_unref (note);
    g_assert_cmpuint (submissions, ==, 0);
    AdwDialog *unlock = top_dialog ();
    g_assert_true (PASSWORD_IS_DIALOG (unlock));
    adw_dialog_close (unlock);
    settle ();
    review_fixture_clear (&fixture);
}

/* Export: meter and generator for the encrypted formats only, a plain
 * format drops the password, a very weak one exports with no alert, and
 * the meter is frozen while the export runs. */
static void
test_export_strength_meter (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    (void) entry;
    g_autoptr (ExportDialog) export = g_object_ref_sink (export_dialog_new (fixture.db, GTK_WIDGET (win)));
    AdwDialog *dialog = ADW_DIALOG (export);
    adw_dialog_present (dialog, GTK_WIDGET (win));
    settle ();
    GtkWidget *combo = find_widget (GTK_WIDGET (dialog), ADW_TYPE_COMBO_ROW, "Format");
    GtkWidget *generate = button_of (dialog, "Generate Strong Password");
    GtkWidget *meter = gtk_widget_get_ancestor (generate, PASSWORD_STRENGTH_TYPE_WIDGET);
    GtkWidget *export_button = button_of (dialog, "Export");
    g_assert_nonnull (meter);
    /* The dialog opens on Aegis (Encrypted). */
    g_assert_true (gtk_widget_get_visible (meter));
    for (guint format = 0; format < 7; format++) {
        adw_combo_row_set_selected (ADW_COMBO_ROW (combo), format);
        gboolean encrypted = (format == 2 || format == 4 || format == 6);
        g_assert_cmpint (gtk_widget_get_visible (meter), ==, encrypted);
    }

    adw_combo_row_set_selected (ADW_COMBO_ROW (combo), 2);
    click (generate);
    g_autofree gchar *generated = g_strdup (row_text (dialog, "Encryption Password"));
    g_assert_cmpuint (strlen (generated), ==, PASSWORD_GENERATE_LEN);
    g_assert_cmpstr (row_text (dialog, "Confirm Password"), ==, generated);
    GtkWidget *note = generated_note (dialog);
    g_assert_true (gtk_widget_get_visible (note));
    assert_no_label_holds (dialog, generated);
    g_assert_true (gtk_widget_is_sensitive (export_button));

    adw_combo_row_set_selected (ADW_COMBO_ROW (combo), 1);
    g_assert_cmpstr (row_text (dialog, "Encryption Password"), ==, "");
    g_assert_cmpstr (row_text (dialog, "Confirm Password"), ==, "");
    g_assert_false (gtk_widget_get_visible (note));
    adw_combo_row_set_selected (ADW_COMBO_ROW (combo), 2);
    g_assert_false (gtk_widget_is_sensitive (export_button));

    fill_row (dialog, "Encryption Password", "password");
    fill_row (dialog, "Confirm Password", "password");
    GtkWidget *level = find_widget (GTK_WIDGET (dialog), GTK_TYPE_LABEL, "Very weak");
    g_assert_nonnull (level);
    g_assert_true (gtk_widget_get_visible (level));
    g_autofree gchar *dir = g_dir_make_tmp ("otpclient-export-meter-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename (dir, "export.json", NULL);
    intercept_file_save = TRUE;
    click (export_button);
    g_assert_cmpuint (n_dialogs (), ==, 1);
    complete_file_save (path);
    GtkWidget *exporting = find_widget (GTK_WIDGET (dialog), GTK_TYPE_BUTTON, "Exporting…");
    for (guint i = 0; exporting == NULL && i < 50; i++) {
        g_main_context_iteration (NULL, FALSE);
        exporting = find_widget (GTK_WIDGET (dialog), GTK_TYPE_BUTTON, "Exporting…");
    }
    g_assert_nonnull (exporting);
    g_assert_false (gtk_widget_is_sensitive (meter));
    g_assert_cmpstr (row_text (dialog, "Encryption Password"), ==, "");
    wait_for_export (export);
    intercept_file_save = FALSE;
    g_assert_true (gtk_widget_is_sensitive (meter));
    g_assert_true (g_file_test (path, G_FILE_TEST_IS_REGULAR));
    g_assert_cmpuint (n_dialogs (), ==, 1);
    adw_dialog_force_close (dialog);
    settle ();
    remove_fixture_dir (dir);
    review_fixture_clear (&fixture);
}

/* Unlock through the real decrypt dialog: sidebar switch, by click and by
 * Enter, and after a wrong password, which reopens the dialog with the
 * reason (the bad-tag branch of on_unlock_done). Focus ends in the list. */
static void
test_unlock_dialog_focuses_token_list (gconstpointer data)
{
    guint mode = GPOINTER_TO_UINT (data); /* 0 click, 1 Enter, 2 wrong password first */
    SavedDbConfig saved;
    saved_db_config_take (&saved);
    ReviewFixture fixture;
    review_fixture_init (&fixture);
    otpclient_application_set_use_secret_service (app, FALSE);
    otpclient_application_set_app_locked (app, FALSE);
    otpclient_window_set_db_actions_enabled (win, TRUE);
    gtk_window_present (GTK_WINDOW (win));
    settle ();
    gtk_widget_grab_focus (win->settings_button);

    otpclient_application_switch_to_db (app, fixture.path);
    settle ();
    AdwDialog *dialog = top_dialog ();
    g_assert_true (PASSWORD_IS_DIALOG (dialog));
    g_assert_true (focus_is_within (row_of (dialog, "Password")));
    if (mode == 2) {
        fill_row (dialog, "Password", "wrong-password");
        click (button_of (dialog, "Unlock"));
        wait_for_unlock ();
        dialog = top_dialog ();
        g_assert_true (PASSWORD_IS_DIALOG (dialog));
        GtkWidget *error = find_widget (GTK_WIDGET (dialog), GTK_TYPE_LABEL,
                                        "The database password was incorrect. Please try again.");
        g_assert_nonnull (error);
        g_assert_true (gtk_widget_get_visible (error));
        g_assert_true (focus_is_within (row_of (dialog, "Password")));
    }
    fill_row (dialog, "Password", "test-password");
    if (mode == 1)
        press_enter (row_of (dialog, "Password"));
    else
        click (button_of (dialog, "Unlock"));
    wait_for_unlock ();
    g_assert_null (top_dialog ());
    g_assert_cmpstr (visible_page (), ==, "list");
    g_assert_true (focus_is_within (win->otp_list));
    g_assert_false (win->page_focus_pending);
    remove_sidebar_entry (fixture.path);
    saved_db_config_restore (&saved);
    g_autofree gchar *fixture_dir = g_strdup (fixture.dir);
    review_fixture_clear (&fixture);
    g_assert_false (g_file_test (fixture_dir, G_FILE_TEST_EXISTS));
}

/* Lock, then unlock through lock_app's dialog: directly, after dismissing
 * it and using the locked page's Unlock button, and after a wrong password
 * and an injected tag failure, which both reopen it in locked mode. */
static void
test_lock_unlock_focuses_token_list (gconstpointer data)
{
    guint mode = GPOINTER_TO_UINT (data); /* 0 direct, 1 via the locked page, 2 failures first */
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    (void) entry;
    otpclient_application_set_use_secret_service (app, FALSE);
    g_assert_true (gtk_widget_grab_focus (win->otp_list));
    lock_app_lock (app);
    settle ();
    AdwDialog *dialog = top_dialog ();
    g_assert_true (PASSWORD_IS_DIALOG (dialog));
    g_assert_true (focus_is_within (row_of (dialog, "Password")));
    if (mode == 1) {
        adw_dialog_close (dialog);
        settle ();
        g_assert_null (top_dialog ());
        g_assert_cmpstr (visible_page (), ==, "locked");
        g_assert_true (focus_is_within (win->locked_unlock_button));
        click (win->locked_unlock_button);
        dialog = top_dialog ();
        g_assert_true (PASSWORD_IS_DIALOG (dialog));
        g_assert_true (focus_is_within (row_of (dialog, "Password")));
    } else if (mode == 2) {
        for (guint i = 0; i < 2; i++) {
            if (i == 1)
                db_test_fail_decrypt_after (0);
            fill_row (dialog, "Password", i == 0 ? "wrong-password" : "test-password");
            click (button_of (dialog, "Unlock"));
            wait_for_unlock ();
            db_test_fail_decrypt_after (-1);
            dialog = top_dialog ();
            g_assert_true (PASSWORD_IS_DIALOG (dialog));
            GtkWidget *error = find_widget (GTK_WIDGET (dialog), GTK_TYPE_LABEL,
                                            "The database password was incorrect. Please try again.");
            g_assert_nonnull (error);
            g_assert_true (gtk_widget_get_visible (error));
            g_assert_nonnull (find_widget (GTK_WIDGET (dialog), GTK_TYPE_BUTTON, "Quit"));
            g_assert_true (otpclient_application_get_app_locked (app));
            g_assert_true (focus_is_within (row_of (dialog, "Password")));
        }
    }
    fill_row (dialog, "Password", "test-password");
    click (button_of (dialog, "Unlock"));
    wait_for_unlock ();
    g_assert_false (otpclient_application_get_app_locked (app));
    g_assert_null (top_dialog ());
    g_assert_cmpstr (visible_page (), ==, "list");
    g_assert_true (focus_is_within (win->otp_list));
    g_assert_false (win->page_focus_pending);
    review_fixture_clear (&fixture);
}

/* After a password change, strong or confirmed weak, submitted by click or
 * by Enter, focus is back in the list once the re-encryption finishes. */
static void
test_password_change_keeps_focus (gconstpointer data)
{
    guint flags = GPOINTER_TO_UINT (data);
    gboolean weak = (flags & 1) != 0;
    gboolean enter = (flags & 2) != 0;
    const gchar *password = weak ? "password" : NEW_PASSWORD;
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    (void) entry;
    otpclient_application_set_use_secret_service (app, FALSE);
    g_assert_true (gtk_widget_grab_focus (win->otp_list));
    AdwDialog *dialog = open_password_change (password);
    g_assert_true (focus_is_within (row_of (dialog, "Current Password")));
    if (enter)
        press_enter (row_of (dialog, "Confirm Password"));
    else
        click (button_of (dialog, "Change Password"));
    if (weak) {
        assert_weak_alert_on_top ();
        click (button_of (top_dialog (), "Use Anyway"));
    }
    wait_for_database_operation ();
    settle ();
    g_assert_null (top_dialog ());
    g_assert_true (focus_is_within (win->otp_list));
    assert_database_password (fixture.path, password);
    review_fixture_clear (&fixture);
}

/* A dialog closed while a database operation has the list disabled
 * leaves focus on nothing, not on whatever header button GTK would pick,
 * and the end of the operation puts it back on the list, but only if the
 * user has not put it somewhere else in the meantime. */
static void
test_focus_moved_during_operation (gconstpointer data)
{
    gboolean move = GPOINTER_TO_UINT (data);
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    (void) entry;
    g_assert_true (gtk_widget_grab_focus (win->otp_list));
    AdwDialog *about = adw_about_dialog_new ();
    adw_dialog_present (about, GTK_WIDGET (win));
    settle ();
    DatabaseData *db = otpclient_application_get_db_data (app);
    g_assert_true (otpclient_application_begin_database_operation (app, db));
    adw_dialog_close (about);
    settle ();
    g_assert_null (top_dialog ());
    g_assert_null (gtk_root_get_focus (GTK_ROOT (win)));
    if (move) {
        g_assert_true (gtk_widget_grab_focus (win->settings_button));
        settle ();
    }
    otpclient_application_end_database_operation (app, db);
    settle ();
    g_assert_true (focus_is_within (move ? win->settings_button : win->otp_list));
    review_fixture_clear (&fixture);
}

/* "Back" returns to where the user submitted from. */
static void
test_weak_alert_back_restores_focus (gconstpointer data)
{
    gboolean enter = GPOINTER_TO_UINT (data);
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    (void) entry;
    AdwDialog *dialog = open_password_change ("password");
    GtkWidget *confirm = row_of (dialog, "Confirm Password");
    GtkWidget *change = button_of (dialog, "Change Password");
    if (enter)
        press_enter (confirm);
    else
        click (change);
    assert_weak_alert_on_top ();
    click (button_of (top_dialog (), "Back"));
    g_assert_true (top_dialog () == dialog);
    g_assert_true (focus_is_within (enter ? confirm : change));
    g_assert_false (otpclient_application_is_database_operation_in_progress (app));
    adw_dialog_close (dialog);
    settle ();
    review_fixture_clear (&fixture);
}

/* Locking with the alert up closes both dialogs, submits nothing and frees
 * the password dialog (nothing holds it for the alert). */
static void
test_lock_closes_weak_alert (void)
{
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    (void) entry;
    otpclient_application_set_use_secret_service (app, FALSE);
    g_assert_true (gtk_widget_grab_focus (win->otp_list));
    AdwDialog *dialog = open_password_change ("password");
    click (button_of (dialog, "Change Password"));
    assert_weak_alert_on_top ();
    AdwDialog *alert = top_dialog ();
    g_object_add_weak_pointer (G_OBJECT (dialog), (gpointer *) &dialog);
    g_object_add_weak_pointer (G_OBJECT (alert), (gpointer *) &alert);

    lock_app_lock (app);
    settle ();
    g_assert_null (dialog);
    g_assert_null (alert);
    g_assert_cmpuint (n_dialogs (), ==, 1);
    g_assert_false (otpclient_application_is_database_operation_in_progress (app));
    AdwDialog *unlock = top_dialog ();
    g_assert_true (PASSWORD_IS_DIALOG (unlock));
    g_assert_true (focus_is_within (row_of (unlock, "Password")));

    fill_row (unlock, "Password", "test-password");
    click (button_of (unlock, "Unlock"));
    wait_for_unlock ();
    g_assert_true (focus_is_within (win->otp_list));
    assert_database_password (fixture.path, "test-password");
    review_fixture_clear (&fixture);
}

/* A wrong current password clears the form and leaves the cursor in it,
 * with or without the weak-password alert in between. */
static void
test_rejected_password_keeps_focus (gconstpointer data)
{
    gboolean weak = GPOINTER_TO_UINT (data);
    const gchar *password = weak ? "password" : NEW_PASSWORD;
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    (void) entry;
    AdwDialog *dialog = open_password_change (password);
    fill_row (dialog, "Current Password", "wrong-password");
    GtkWidget *change = button_of (dialog, "Change Password");
    click (change);
    if (weak) {
        assert_weak_alert_on_top ();
        click (button_of (top_dialog (), "Use Anyway"));
    }
    settle ();
    g_assert_false (otpclient_application_is_database_operation_in_progress (app));
    g_assert_true (top_dialog () == dialog);
    GtkWidget *error = find_widget (GTK_WIDGET (dialog), GTK_TYPE_LABEL, "Current password is incorrect");
    g_assert_nonnull (error);
    g_assert_true (gtk_widget_get_visible (error));
    g_assert_cmpstr (row_text (dialog, "Current Password"), ==, "");
    g_assert_cmpstr (row_text (dialog, "New Password"), ==, "");
    g_assert_cmpstr (row_text (dialog, "Confirm Password"), ==, "");
    g_assert_true (focus_is_within (row_of (dialog, "Current Password")));
    if (weak) {
        fill_row (dialog, "Current Password", "test-password");
        fill_row (dialog, "New Password", password);
        fill_row (dialog, "Confirm Password", password);
        click (change);
        assert_weak_alert_on_top ();
        click (button_of (top_dialog (), "Back"));
    }
    adw_dialog_close (dialog);
    settle ();
    assert_database_password (fixture.path, "test-password");
    review_fixture_clear (&fixture);
}

/* A dialog that started nothing gives focus back to where it was, even on
 * a page whose list is disabled. Only a dialog that left a database
 * operation running hands focus to the page afterwards. */
static void
test_dialog_close_restores_focus (void)
{
    otpclient_application_set_app_locked (app, FALSE);
    otpclient_application_set_db_data (app, NULL);
    g_list_store_remove_all (win->otp_store);
    otpclient_window_refresh_content_page (win);
    otpclient_window_set_db_actions_enabled (win, FALSE);
    gtk_window_present (GTK_WINDOW (win));
    settle ();
    g_assert_cmpstr (visible_page (), ==, "no-db");
    g_assert_false (gtk_widget_is_sensitive (win->otp_list));
    g_assert_true (gtk_widget_grab_focus (win->settings_button));
    AdwDialog *alert = adw_alert_dialog_new ("Heading", "Body");
    adw_alert_dialog_add_response (ADW_ALERT_DIALOG (alert), "close", "Close");
    adw_dialog_present (alert, GTK_WIDGET (win));
    settle ();
    g_assert_false (focus_is_within (win->settings_button));
    adw_dialog_close (alert);
    settle ();
    g_assert_null (top_dialog ());
    g_assert_true (focus_is_within (win->settings_button));
}

/* A new database from the no-database page: the dialog, the alert's Back
 * (writes nothing) and Use Anyway, then the empty page with focus on its
 * Add button, by click and by Enter. */
static void
test_new_database_focus (gconstpointer data)
{
    guint mode = GPOINTER_TO_UINT (data); /* 0 strong, 1 weak by click, 2 weak by Enter */
    const gchar *password = mode == 0 ? NEW_PASSWORD : "password";
    SavedDbConfig saved;
    saved_db_config_take (&saved);
    otpclient_application_set_use_secret_service (app, FALSE);
    otpclient_application_set_app_locked (app, FALSE);
    otpclient_application_set_db_data (app, NULL);
    g_list_store_remove_all (win->otp_store);
    otpclient_window_refresh_content_page (win);
    gtk_window_present (GTK_WINDOW (win));
    settle ();
    g_assert_cmpstr (visible_page (), ==, "no-db");

    g_autofree gchar *dir = g_dir_make_tmp ("otpclient-new-db-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename (dir, "new.enc", NULL);
    intercept_file_save = TRUE;
    click (win->no_db_create_button);
    complete_file_save (path);
    settle ();
    AdwDialog *dialog = top_dialog ();
    g_assert_true (PASSWORD_IS_DIALOG (dialog));
    g_assert_true (focus_is_within (row_of (dialog, "New Password")));
    fill_row (dialog, "New Password", password);
    fill_row (dialog, "Confirm Password", password);
    GtkWidget *create = button_of (dialog, "Create");
    if (mode == 2)
        press_enter (row_of (dialog, "Confirm Password"));
    else
        click (create);
    if (mode != 0) {
        assert_weak_alert_on_top ();
        if (mode == 1) {
            click (button_of (top_dialog (), "Back"));
            g_assert_true (top_dialog () == dialog);
            g_assert_false (g_file_test (path, G_FILE_TEST_EXISTS));
            g_assert_true (focus_is_within (create));
            click (create);
            assert_weak_alert_on_top ();
        }
        click (button_of (top_dialog (), "Use Anyway"));
    }
    settle ();
    intercept_file_save = FALSE;
    g_assert_null (top_dialog ());
    assert_database_password (path, password);
    g_assert_cmpstr (visible_page (), ==, "empty");
    g_assert_true (focus_is_within (win->empty_state_add_button));
    g_assert_false (win->page_focus_pending);

    remove_sidebar_entry (path);
    otpclient_application_set_db_data (app, NULL);
    saved_db_config_restore (&saved);
    remove_fixture_dir (dir);
}

static void
test_password_change_keyring (gconstpointer data)
{
    guint flags = GPOINTER_TO_UINT (data);
    gboolean lock = (flags & 1) != 0;
    gboolean fail = (flags & 2) != 0;
    gboolean disable_keyring = (flags & 4) != 0;
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    otpclient_application_set_use_secret_service (app, TRUE);
    password_store_calls = 0;
    g_clear_pointer (&stored_password, sensitive_secure_free);
    g_clear_pointer (&stored_password_path, g_free);
    db_test_set_fail_atomic_write (fail);
    start_password_change ();
    /* Lock before dispatching the worker completion, even on fast machines. */
    if (lock)
        lock_app_enter_locked_state (app);
    if (disable_keyring)
        otpclient_application_set_use_secret_service (app, FALSE);
    gint64 deadline = g_get_monotonic_time () + 10 * G_USEC_PER_SEC;
    while (otpclient_application_is_database_operation_in_progress (app) &&
           g_get_monotonic_time () < deadline)
        settle ();
    g_assert_false (otpclient_application_is_database_operation_in_progress (app));
    db_test_set_fail_atomic_write (FALSE);
    settle ();

    DatabaseData *reader = database_data_new (fixture.path, DEFAULT_MEMLOCK_VALUE);
    reader->key = secure_strdup (fail ? "test-password" : NEW_PASSWORD);
    GError *err = NULL;
    load_db (reader, &err);
    g_assert_no_error (err);
    g_assert_cmpuint (json_array_size (reader->in_memory_json_data), ==, 1);
    database_data_free (reader);

    guint expected_stores = !fail && !disable_keyring ? 1 : 0;
    g_assert_cmpuint (password_store_calls, ==, expected_stores);
    if (expected_stores != 0) {
        g_assert_cmpstr (stored_password, ==, NEW_PASSWORD);
        g_assert_cmpstr (stored_password_path, ==, fixture.path);
    }
    if (lock) {
        g_assert_true (otpclient_application_get_app_locked (app));
        g_assert_null (fixture.db->key);
        g_assert_null (fixture.db->in_memory_json_data);
        g_assert_false (gtk_widget_get_sensitive (win->otp_list));
        g_assert_null (adw_application_window_get_visible_dialog (
            ADW_APPLICATION_WINDOW (win)));
    }
    otpclient_application_set_use_secret_service (app, FALSE);
    g_clear_pointer (&stored_password, sensitive_secure_free);
    g_clear_pointer (&stored_password_path, g_free);
    review_fixture_clear (&fixture);
}

static gboolean
start_password_change_and_quit (gpointer data)
{
    (void) data;
    start_password_change ();
    /* No main-context iteration can dispatch the worker's completion yet. */
    g_action_group_activate_action (G_ACTION_GROUP (app), "quit", NULL);
    return G_SOURCE_REMOVE;
}

static gboolean
complete_delayed_password_store (gpointer data)
{
    (void) data;
    if (fail_password_store)
        g_task_return_new_error (pending_password_store, G_IO_ERROR,
                                 G_IO_ERROR_FAILED, "Test keyring failure");
    else
        g_task_return_boolean (pending_password_store, TRUE);
    g_clear_object (&pending_password_store);
    return G_SOURCE_REMOVE;
}

static gboolean
quit_during_password_store (gpointer data)
{
    (void) data;
    if (pending_password_store == NULL)
        return G_SOURCE_CONTINUE;
    /* A second request must also wait once only the keyring write remains. */
    g_assert_false (otpclient_application_is_database_operation_in_progress (app));
    otpclient_application_request_quit (app);
    g_idle_add (complete_delayed_password_store, NULL);
    return G_SOURCE_REMOVE;
}

static void
test_quit_waits_for_password_change (gconstpointer data)
{
    /* Quit ends GApplication's run loop permanently. Give each outcome its
     * own process while keeping the database and application paths real. */
    if (!g_test_subprocess ()) {
        g_test_trap_subprocess (NULL, 15 * G_USEC_PER_SEC, 0);
        g_test_trap_assert_passed ();
        return;
    }
    guint flags = GPOINTER_TO_UINT (data);
    gboolean write_fails = (flags & 1) != 0;
    gboolean use_keyring = (flags & 4) == 0;
    fail_password_store = (flags & 2) != 0;
    ReviewFixture fixture;
    g_autoptr (OTPEntry) entry = attach_fixture (&fixture);
    (void) entry;
    otpclient_application_set_use_secret_service (app, use_keyring);
    delay_password_store = TRUE;
    password_store_calls = password_store_completions = 0;
    db_test_set_fail_atomic_write (write_fails);
    g_autoptr (GSettings) settings = gsettings_common_get_settings ();
    g_settings_set_string (settings, "last-seen-version", PROJECT_VER);
    g_idle_add (start_password_change_and_quit, NULL);
    guint store_source = g_timeout_add (1, quit_during_password_store, NULL);
    g_assert_cmpint (g_application_run (G_APPLICATION (app), 0, NULL), ==, 0);
    if (write_fails || !use_keyring)
        g_source_remove (store_source);
    db_test_set_fail_atomic_write (FALSE);

    g_assert_false (otpclient_application_is_database_operation_in_progress (app));
    g_assert_null (pending_password_store);
    guint expected_stores = !write_fails && use_keyring ? 1 : 0;
    g_assert_cmpuint (password_store_calls, ==, expected_stores);
    g_assert_cmpuint (password_store_completions, ==, expected_stores);
    if (expected_stores != 0) {
        g_assert_cmpstr (stored_password, ==, NEW_PASSWORD);
        g_assert_cmpstr (stored_password_path, ==, fixture.path);
    }
    DatabaseData *reader = database_data_new (fixture.path, DEFAULT_MEMLOCK_VALUE);
    reader->key = secure_strdup (write_fails ? "test-password" : NEW_PASSWORD);
    GError *err = NULL;
    load_db (reader, &err);
    g_assert_no_error (err);
    g_assert_cmpuint (json_array_size (reader->in_memory_json_data), ==, 1);
    database_data_free (reader);
    review_fixture_clear (&fixture);
}

static void
test_database_picker_preserves_active_database (void)
{
    SavedDbConfig saved;
    saved_db_config_take (&saved);
    ReviewFixture first, second, third;
    g_autoptr (OTPEntry) active_entry = attach_fixture (&first);
    review_fixture_init (&second);
    review_fixture_init (&third);
    otpclient_window_add_database (win, "First", first.path);
    otpclient_window_add_database (win, "Second", second.path);
    otpclient_window_add_database (win, "Third", third.path);
    guint n = g_list_model_get_n_items (G_LIST_MODEL (win->db_store));
    otpclient_window_select_database (win, n - 3);
    otpclient_window_start_otp_timer (win);
    guint timer = win->otp_refresh_timer_id;

    /* Enter an extensionless name whose final .enc destination already exists. */
    g_autoptr (GBytes) before = NULL;
    g_autoptr (GFile) existing = g_file_new_for_path (second.path);
    before = g_file_load_bytes (existing, NULL, NULL, NULL);
    intercept_file_save = TRUE;
    g_signal_emit_by_name (win->new_db_button, "clicked");
    g_autofree gchar *basename = g_build_filename (second.dir, "tokens", NULL);
    complete_file_save (basename);
    settle ();
    fill_row (top_dialog (), "New Password", NEW_PASSWORD);
    fill_row (top_dialog (), "Confirm Password", NEW_PASSWORD);
    click (button_of (top_dialog (), "Create"));
    intercept_file_save = FALSE;
    g_autoptr (GBytes) after = g_file_load_bytes (existing, NULL, NULL, NULL);
    g_assert_true (g_bytes_equal (before, after));
    g_assert_true (otpclient_application_get_db_data (app) == first.db);
    g_assert_cmpuint (win->otp_refresh_timer_id, ==, timer);
    g_autoptr (OTPEntry) displayed = g_list_model_get_item (G_LIST_MODEL (win->otp_store), 0);
    g_assert_true (active_entry == displayed);

    intercept_open = TRUE;
    otpclient_window_present_open_database (win, NULL);
    choose_existing_file (second.path);
    settle ();
    AdwDialog *dialog = top_dialog ();
    fill_row (dialog, "Password", "wrong-password");
    click (button_of (dialog, "Unlock"));
    g_assert_true (top_dialog () == dialog);
    g_assert_true (otpclient_application_get_db_data (app) == first.db);
    g_assert_cmpuint (win->otp_refresh_timer_id, ==, timer);
    g_clear_object (&displayed);
    displayed = g_list_model_get_item (G_LIST_MODEL (win->otp_store), 0);
    g_assert_true (active_entry == displayed);

    otpclient_application_set_use_secret_service (app, TRUE);
    guint stores = password_store_calls;
    fill_row (dialog, "Password", "test-password");
    click (button_of (dialog, "Unlock"));
    intercept_open = FALSE;
    g_assert_null (top_dialog ());
    g_assert_cmpstr (otpclient_application_get_db_data (app)->db_path, ==, second.path);
    g_assert_cmpint (otpclient_window_get_selected_db_index (win), ==, (gint) n - 2);
    g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (win->db_store)), ==, n);
    g_assert_cmpuint (password_store_calls, ==, stores + 1);
    g_assert_cmpstr (stored_password_path, ==, second.path);
    otpclient_application_set_use_secret_service (app, FALSE);

    /* Removing another entry leaves the active database's row selected, so
     * Rename, Set Primary and Remove keep acting on it. */
    otpclient_window_select_database (win, (gint) n - 1);
    g_assert_true (gtk_widget_activate_action (GTK_WIDGET (win), "win.remove-db", NULL));
    settle ();
    click (button_of (top_dialog (), "Remove"));
    g_assert_cmpstr (otpclient_application_get_db_data (app)->db_path, ==, second.path);
    g_assert_cmpuint (g_list_model_get_n_items (G_LIST_MODEL (win->db_store)), ==, n - 1);
    g_assert_cmpint (otpclient_window_get_selected_db_index (win), ==, (gint) n - 2);
    gui_misc_save_db_path_to_cfg (first.path);
    g_assert_true (gtk_widget_activate_action (GTK_WIDGET (win), "win.remove-db", NULL));
    settle ();
    click (button_of (top_dialog (), "Remove"));
    g_assert_null (otpclient_application_get_db_data (app));
    g_assert_cmpuint (win->otp_refresh_timer_id, ==, 0);
    g_assert_cmpstr (visible_page (), ==, "no-db");
    g_assert_false (gtk_widget_is_sensitive (win->otp_list));
    g_assert_false (gtk_widget_is_sensitive (win->lock_button));

    g_action_group_activate_action (G_ACTION_GROUP (app), "lock", NULL);
    g_assert_false (otpclient_application_get_app_locked (app));
    g_assert_null (top_dialog ());
    GtkListBox *list = GTK_LIST_BOX (win->database_list);
    gtk_list_box_select_row (list, gtk_list_box_get_row_at_index (list, n - 3));
    settle ();
    fill_row (top_dialog (), "Password", "test-password");
    click (button_of (top_dialog (), "Unlock"));
    wait_for_unlock ();
    g_assert_cmpstr (otpclient_application_get_db_data (app)->db_path, ==, first.path);
    g_assert_true (gtk_widget_activate_action (GTK_WIDGET (win), "win.remove-db", NULL));
    settle ();
    click (button_of (top_dialog (), "Remove"));
    g_assert_null (otpclient_application_get_db_data (app));

    /* Restore never opens a backup in place: it asks where to put a copy, and
     * refuses to put it over a backup or a database already in use. */
    g_autofree gchar *backup_path = g_build_filename (second.dir, "backup.bak", NULL);
    g_autofree gchar *other_backup = g_build_filename (second.dir, "other.bak", NULL);
    g_autofree gchar *restored_path = g_build_filename (second.dir, "restored.enc", NULL);
    g_assert_cmpint (g_rename (second.path, backup_path), ==, 0);
    g_autoptr (GFile) backup_file = g_file_new_for_path (backup_path);
    g_autoptr (GBytes) backup_before = g_file_load_bytes (backup_file, NULL, NULL, NULL);
    intercept_open = TRUE;
    intercept_file_save = TRUE;
    g_assert_true (gtk_widget_activate_action (GTK_WIDGET (win), "win.restore-tokens", NULL));
    choose_existing_file (backup_path);
    settle ();
    complete_file_save (other_backup);
    settle ();
    g_assert_null (top_dialog ());
    g_assert_false (g_file_test (other_backup, G_FILE_TEST_EXISTS));

    g_assert_true (gtk_widget_activate_action (GTK_WIDGET (win), "win.restore-tokens", NULL));
    choose_existing_file (backup_path);
    settle ();
    complete_file_save (restored_path);
    settle ();
    fill_row (top_dialog (), "Password", "test-password");
    click (button_of (top_dialog (), "Unlock"));
    intercept_open = FALSE;
    intercept_file_save = FALSE;
    DatabaseData *restored = otpclient_application_get_db_data (app);
    g_assert_cmpstr (restored->db_path, ==, restored_path);
    g_assert_cmpstr (visible_page (), ==, "list");

    /* Saving the restored database rotates its own .bak, not the backup it
     * came from. */
    GError *save_err = NULL;
    update_db (restored, &save_err);
    g_assert_no_error (save_err);
    g_autoptr (GBytes) backup_after = g_file_load_bytes (backup_file, NULL, NULL, NULL);
    g_assert_true (g_bytes_equal (backup_before, backup_after));
    remove_sidebar_entry (restored_path);
    saved_db_config_restore (&saved);
    review_fixture_clear (&third);
    review_fixture_clear (&second);
    review_fixture_clear (&first);
}

static void
test_revoked_keyring_lookup (gconstpointer data)
{
    ReviewFixture first, second;
    g_autoptr (OTPEntry) entry = attach_fixture (&first);
    review_fixture_init (&second);
    otpclient_application_set_use_secret_service (app, TRUE);
    delay_lookup = TRUE;
    otpclient_application_switch_to_db (app, second.path);
    g_assert_nonnull (pending_lookup);
    if (GPOINTER_TO_INT (data)) {
        /* Cancelling a Secret portal prompt leaves the app's own cancellable
         * untouched. The database must still offer manual unlock. */
        g_task_return_new_error (pending_lookup, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                 "Permission prompt dismissed");
    } else {
        g_autoptr (GSettings) settings = gsettings_common_get_settings ();
        g_settings_set_boolean (settings, "secret-service", FALSE);
        settle ();
        g_assert_true (g_cancellable_is_cancelled (g_task_get_cancellable (pending_lookup)));
        g_task_return_pointer (pending_lookup, g_strdup ("test-password"), g_free);
    }
    g_clear_object (&pending_lookup);
    settle ();
    delay_lookup = FALSE;
    g_assert_false (otpclient_application_get_use_secret_service (app));
    g_assert_false (otpclient_application_is_unlocking (app));
    g_assert_null (otpclient_application_get_db_data (app)->in_memory_json_data);
    g_assert_true (PASSWORD_IS_DIALOG (top_dialog ()));
    fill_row (top_dialog (), "Password", "test-password");
    click (button_of (top_dialog (), "Unlock"));
    wait_for_unlock ();
    g_assert_true (otpclient_application_is_db_unlocked (app));
    review_fixture_clear (&second);
    review_fixture_clear (&first);
}

/* #475: with a compiled 5.3.0 schema found ahead of the current one, the app
 * aborted at startup on the first read of tray-icon-style. In the child, main()
 * starts the app and builds the window against such a schema, so reaching the
 * test body is most of the test. */
static void
test_stale_schema_startup (void)
{
#ifndef GLIB_COMPILE_SCHEMAS_PATH
    g_test_skip ("glib-compile-schemas was not found at configure time");
#else
    if (g_test_subprocess ()) {
        g_assert_nonnull (win);
        g_assert_null (gsettings_common_get_settings ());
        g_assert_cmpstr (otpclient_application_get_tray_icon_style (app), ==, "color");
        /* A preference change stays in memory instead of aborting on the write. */
        otpclient_application_set_tray_icon_style (app, "dark");
        g_assert_cmpstr (otpclient_application_get_tray_icon_style (app), ==, "dark");
        return;
    }

    gchar *dir = stale_schema_dir_new ("tray-icon-style");
    stale_schema_trap_subprocess (dir, 30 * G_USEC_PER_SEC);
    stale_schema_dir_free (dir);
    g_test_trap_assert_passed ();
    g_test_trap_assert_stderr ("*is older than this build*lacks: tray-icon-style.*");
#endif
}

int
main (int argc, char **argv)
{
    /* GTK's recording accessibility backend instead of none, so tests can
     * read back what a screen reader would be told. It talks to no bus. */
    g_setenv ("GTK_A11Y", "test", TRUE);
    g_test_init (&argc, &argv, NULL);
    gint32 memory = 0;
    set_memlock_value (&memory);
    gchar *error = init_libs (memory);
    g_assert_null (error);
    /* Desktop services are deliberately absent from the private test bus. */
    g_log_set_always_fatal (G_LOG_LEVEL_ERROR | G_LOG_LEVEL_CRITICAL);
    app = otpclient_application_new ();
    g_application_set_flags (G_APPLICATION (app), G_APPLICATION_NON_UNIQUE);
    GError *err = NULL;
    g_assert_true (g_application_register (G_APPLICATION (app), NULL, &err));
    g_assert_no_error (err);
    g_object_set (gtk_settings_get_default (), "gtk-enable-animations", FALSE, NULL);
    win = OTPCLIENT_WINDOW (otpclient_application_get_window (app));
    otpclient_application_set_disable_notifications (app, TRUE);
    g_test_add_func ("/gui-flows/upgrade-dialog", test_upgrade_dialog);
    g_test_add_func ("/gui-flows/database-picker-and-recovery", test_database_picker_preserves_active_database);
    g_test_add_data_func ("/gui-flows/revoked-keyring-lookup", NULL, test_revoked_keyring_lookup);
#ifdef IS_FLATPAK
    g_test_add_data_func ("/gui-flows/secret-portal-cancelled", GINT_TO_POINTER (1), test_revoked_keyring_lookup);
#endif
    g_test_add_func ("/gui-flows/hotp-and-clipboard", test_hotp_and_clipboard);
    g_test_add_func ("/gui-flows/quarantine-review-delete", test_quarantine_review_can_delete_preserved_token);
    g_test_add_func ("/gui-flows/quarantine-review-repair", test_quarantine_review_repairs_and_validates_token);
    g_test_add_func ("/gui-flows/quarantine-repair-invalid-fields", test_quarantine_repair_reports_invalid_fields);
    g_test_add_func ("/gui-flows/quarantine-repair-normalizes-case", test_quarantine_repair_normalizes_case);
    g_test_add_func ("/gui-flows/manage-groups-rename", test_manage_groups_renames_all_matching_tokens);
    g_test_add_func ("/gui-flows/bulk-delete-undo", test_bulk_delete_restores_selected_tokens);
    g_test_add_func ("/gui-flows/single-delete-undo-write-failures", test_single_delete_and_undo_write_failures);
    g_test_add_func ("/gui-flows/undo-waits-for-database-operation", test_undo_waits_for_database_operation);
    g_test_add_func ("/gui-flows/bulk-group-assignment", test_bulk_group_assignment);
    g_test_add_func ("/gui-flows/bulk-selection-mode", test_bulk_selection_mode_refreshes_rows);
    g_test_add_func ("/gui-flows/bulk-selection-follows-filter", test_bulk_selection_follows_filter);
    g_test_add_func ("/gui-flows/import-preview", test_import_preview_duplicates_and_conflicts);
    g_test_add_func ("/gui-flows/import-google-qr-skipped-once", test_import_google_qr_counts_skipped_once);
    g_test_add_func ("/gui-flows/dialog-lock-and-export-validation", test_dialog_lock_and_export_validation);
    g_test_add_func ("/gui-flows/export-file-types", test_export_file_types);
    g_test_add_func ("/gui-flows/export-extension-overwrite", test_export_extension_overwrite);
    g_test_add_func ("/gui-flows/export-active-database", test_export_active_database);
    g_test_add_func ("/gui-flows/manual-add-rejected-uri", test_manual_add_reports_rejected_uri);
    g_test_add_func ("/gui-flows/cross-database-watch", test_cross_database_sources_watched_before_load);
    g_test_add_data_func ("/gui-flows/cross-database-locked-search",
        GUINT_TO_POINTER (0), test_cross_database_search_requires_unlock);
    g_test_add_data_func ("/gui-flows/cross-database-lock-during-load",
        GUINT_TO_POINTER (1), test_cross_database_search_requires_unlock);
    g_test_add_func ("/gui-flows/cross-database-hotp", test_cross_database_hotp_opens_database);
    g_test_add_func ("/gui-flows/double-click-activates-row", test_double_click_activates_row);
    g_test_add_func ("/gui-flows/validity-follows-the-code", test_validity_follows_the_code);
    g_test_add_func ("/gui-flows/group-search-bounds", test_group_search_bounds);
    g_test_add_func ("/gui-flows/group-search-all-matches", test_group_search_preserves_all_matches);
    g_test_add_func ("/gui-flows/clear-group-filter", test_clear_filters_resets_group_only_filter);
    g_test_add_func ("/gui-flows/unlock-focuses-token-list", test_unlock_focuses_token_list);
    g_test_add_func ("/gui-flows/search-keeps-focus", test_search_keeps_focus);
    g_test_add_func ("/gui-flows/edit-counter-bound", test_edit_dialog_counter_bound_is_exclusive);
    g_test_add_func ("/gui-flows/failed-reorder-restores-row-order", test_failed_reorder_restores_row_order);
    g_test_add_func ("/gui-flows/autostart-adoption", test_autostart_adoption);
    g_test_add_func ("/gui-flows/db-replacement-generation", test_db_replacement_bumps_generation);
    g_test_add_func ("/gui-flows/encryption-operation-lifetime", test_encryption_operation_guards_database_lifetime);
    g_test_add_func ("/gui-flows/encryption-operation-token-actions", test_encryption_operation_blocks_token_actions);
    g_test_add_func ("/gui-flows/encryption-operation-pending-edit", test_encryption_operation_blocks_pending_edit);
    g_test_add_func ("/gui-flows/weak-password-confirmation", test_weak_password_confirmation);
    g_test_add_func ("/gui-flows/generate-password", test_generate_password);
    g_test_add_func ("/gui-flows/weak-alert-guards", test_weak_alert_guards);
    g_test_add_func ("/gui-flows/weak-alert-window-destroyed", test_weak_alert_window_destroyed);
    g_test_add_func ("/gui-flows/decrypt-dialog-unchanged", test_decrypt_dialog_unchanged);
    g_test_add_func ("/gui-flows/generated-password-note", test_generated_password_note);
    g_test_add_func ("/gui-flows/export-strength-meter", test_export_strength_meter);
    g_test_add_data_func ("/gui-flows/focus/unlock-dialog-click", GUINT_TO_POINTER (0), test_unlock_dialog_focuses_token_list);
    g_test_add_data_func ("/gui-flows/focus/unlock-dialog-enter", GUINT_TO_POINTER (1), test_unlock_dialog_focuses_token_list);
    g_test_add_data_func ("/gui-flows/focus/unlock-dialog-wrong-first", GUINT_TO_POINTER (2), test_unlock_dialog_focuses_token_list);
    g_test_add_data_func ("/gui-flows/focus/lock-unlock", GUINT_TO_POINTER (0), test_lock_unlock_focuses_token_list);
    g_test_add_data_func ("/gui-flows/focus/lock-locked-page-unlock", GUINT_TO_POINTER (1), test_lock_unlock_focuses_token_list);
    g_test_add_data_func ("/gui-flows/focus/lock-unlock-failures-first", GUINT_TO_POINTER (2), test_lock_unlock_focuses_token_list);
    g_test_add_data_func ("/gui-flows/focus/dialog-closed-during-operation", GUINT_TO_POINTER (FALSE), test_focus_moved_during_operation);
    g_test_add_data_func ("/gui-flows/focus/moved-during-operation", GUINT_TO_POINTER (TRUE), test_focus_moved_during_operation);
    g_test_add_data_func ("/gui-flows/focus/password-change-strong", GUINT_TO_POINTER (0), test_password_change_keeps_focus);
    g_test_add_data_func ("/gui-flows/focus/password-change-weak", GUINT_TO_POINTER (1), test_password_change_keeps_focus);
    g_test_add_data_func ("/gui-flows/focus/password-change-strong-enter", GUINT_TO_POINTER (2), test_password_change_keeps_focus);
    g_test_add_data_func ("/gui-flows/focus/password-change-weak-enter", GUINT_TO_POINTER (3), test_password_change_keeps_focus);
    g_test_add_data_func ("/gui-flows/focus/weak-alert-back-click", GUINT_TO_POINTER (0), test_weak_alert_back_restores_focus);
    g_test_add_data_func ("/gui-flows/focus/weak-alert-back-enter", GUINT_TO_POINTER (1), test_weak_alert_back_restores_focus);
    g_test_add_func ("/gui-flows/focus/lock-closes-weak-alert", test_lock_closes_weak_alert);
    g_test_add_func ("/gui-flows/weak-alert-rows-changed", test_weak_alert_rows_changed);
    g_test_add_data_func ("/gui-flows/focus/mismatch-new", GINT_TO_POINTER (PASSWORD_MODE_NEW), test_mismatch_focuses_confirm);
    g_test_add_data_func ("/gui-flows/focus/mismatch-change", GINT_TO_POINTER (PASSWORD_MODE_CHANGE), test_mismatch_focuses_confirm);
    g_test_add_func ("/gui-flows/focus/decrypt-rejection-unchanged", test_decrypt_rejection_focus_unchanged);
    g_test_add_data_func ("/gui-flows/focus/rejected-password", GUINT_TO_POINTER (0), test_rejected_password_keeps_focus);
    g_test_add_data_func ("/gui-flows/focus/rejected-password-weak", GUINT_TO_POINTER (1), test_rejected_password_keeps_focus);
    g_test_add_data_func ("/gui-flows/password-change-keyring", GUINT_TO_POINTER (0), test_password_change_keyring);
    g_test_add_data_func ("/gui-flows/password-change-keyring-locked", GUINT_TO_POINTER (1), test_password_change_keyring);
    g_test_add_data_func ("/gui-flows/password-change-keyring-failed", GUINT_TO_POINTER (3), test_password_change_keyring);
    g_test_add_data_func ("/gui-flows/password-change-keyring-disabled", GUINT_TO_POINTER (5), test_password_change_keyring);
    g_test_add_data_func ("/gui-flows/quit-password-change",
        GUINT_TO_POINTER (0), test_quit_waits_for_password_change);
    g_test_add_data_func ("/gui-flows/quit-password-change-write-failure",
        GUINT_TO_POINTER (1), test_quit_waits_for_password_change);
    g_test_add_data_func ("/gui-flows/quit-password-change-keyring-failure",
        GUINT_TO_POINTER (2), test_quit_waits_for_password_change);
    g_test_add_data_func ("/gui-flows/quit-password-change-no-keyring",
        GUINT_TO_POINTER (4), test_quit_waits_for_password_change);
    /* Last in the focus suite: these drop the fixture's database. */
    g_test_add_func ("/gui-flows/focus/dialog-close-restores-focus", test_dialog_close_restores_focus);
    g_test_add_data_func ("/gui-flows/focus/new-database-strong", GUINT_TO_POINTER (0), test_new_database_focus);
    g_test_add_data_func ("/gui-flows/focus/new-database-weak-click", GUINT_TO_POINTER (1), test_new_database_focus);
    g_test_add_data_func ("/gui-flows/focus/new-database-weak-enter", GUINT_TO_POINTER (2), test_new_database_focus);
    g_test_add_func ("/gui-flows/stale-schema-startup", test_stale_schema_startup);
    int result = g_test_run ();
    gtk_window_destroy (GTK_WINDOW (win));
    g_object_unref (app);
    g_clear_pointer (&stored_password, sensitive_secure_free);
    g_clear_pointer (&stored_password_path, g_free);
    return result;
}
