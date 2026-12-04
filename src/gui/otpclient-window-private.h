#pragma once

#include "otpclient-window.h"
#include <jansson.h>

G_BEGIN_DECLS


/* HOTP has no periodic rotation, so a reveal cannot be tied to a validity
 * window. Use a short fixed timeout that matches the typical use case
 * (paste the code somewhere, then it disappears). */
#define HOTP_REVEAL_SECONDS 30

#define BACKUP_AGE_WARN_DAYS 30
#define BACKUP_BANNER_SNOOZE_DAYS 7

typedef enum
{
    OTP_COLUMN_ACCOUNT,
    OTP_COLUMN_ISSUER,
    OTP_COLUMN_VALUE
} OTPColumn;

typedef struct
{
    GtkWidget *label;
    GtkWidget *level_bar;
    GtkWidget *box;
    guint timeout_id;
    guint remaining;
    guint period;
} ValidityWidgets;

struct _OTPClientWindow
{
    AdwApplicationWindow parent;

    GSettings *settings;
    GtkWidget *toast_overlay;
    GtkWidget *split_view;
    GtkWidget *sidebar_toggle_button;
    GtkWidget *add_button;
    GtkWidget *search_bar;
    GtkWidget *search_entry;
    GtkWidget *lock_button;
    GtkWidget *settings_button;
    GtkWidget *backup_age_banner;
    GtkWidget *quarantine_banner;
    GtkWidget *database_list;
    GtkWidget *new_db_button;
    GtkWidget *open_db_button;
    GtkWidget *no_db_create_button;
    GtkWidget *no_db_open_button;
    GtkWidget *empty_state_add_button;
    GtkWidget *search_empty_clear_button;
    GtkWidget *otp_list;
    GtkWidget *content_stack;
    GtkWidget *loading_status_page;
    GtkWidget *locked_status_page;
    GtkWidget *locked_unlock_button;
    GListStore *otp_store;
    GtkFilterListModel *filter_model;
    GtkCustomFilter *search_filter;
    GtkSortListModel *sort_model;
    GtkSingleSelection *otp_selection;

    GListStore *db_store;

    guint otp_refresh_timer_id;

    /* Drag-and-drop state */
    GtkWidget *dnd_highlight_row;
    GtkCssProvider *dnd_css_provider;

    /* Group filter */
    GtkWidget *group_dropdown;
    GtkWidget *bulk_mode_button;
    GtkWidget *bulk_toolbar;
    GtkWidget *bulk_count_label;
    GtkWidget *bulk_group_dropdown;
    GtkColumnViewColumn *bulk_selection_column;
    GHashTable *bulk_selected_entries;
    GtkStringList *bulk_group_model;
    gboolean bulk_mode;
    GtkStringList *group_list_model;
    gchar *active_group_filter;  /* NULL = "All", "" = "Ungrouped", non-empty = group name */
    gboolean syncing_group_filter;

    /* The content stack changed page and its primary widget has not taken
     * focus yet, see focus_visible_page(). */
    gboolean page_focus_pending;

    /* The last dialog closed while a database operation had the token list
     * disabled, and left focus on nothing. When the operation re-enables
     * the list, focus goes back to it, unless the user has put it somewhere
     * in the meantime. See on_visible_dialog_changed(). */
    gboolean restore_focus_after_operation;

    /* Search filter cache: lowered forms of the search box contents, refreshed
     * whenever the filter is invalidated (search text changed / group changed /
     * cross-db load completed). search_filter_func runs once per visible row,
     * so caching here avoids re-lowering the query string N times per keystroke. */
    gchar *search_lower;
    gchar *search_group_lower;

    /* Cross-database search */
    GListStore *cross_db_store;
    GHashTable *cross_db_monitors; /* path -> GFileMonitor for cached sources */
    GtkFlattenListModel *flatten_model;
    gboolean cross_db_loaded;
    gboolean cross_db_loading;
    GCancellable *cross_db_cancellable;
    guint64 cross_db_generation;
    GCancellable *webcam_cancellable;
    GtkWindow *webcam_dialog;
    GCancellable *clipboard_cancellable;
    GCancellable *file_dialog_cancellable;
    gboolean disposing;

    /* Clipboard auto-clear */
    guint clipboard_clear_timer_id;
    GdkContentProvider *clipboard_content;

    /* Tracks which OTPEntry currently owns the clipboard contents. Used by
     * otp_refresh_tick to decide whether a TOTP rotation should auto-recopy
     * the next code (only if the rotating entry is still the clipboard owner)
     * or just hide. Weak so the entry can still be freed normally. */
    GWeakRef clipboard_owner_entry;

    /* Live Undo toast payloads, so lock and database replacement can wipe the
     * short-lived secret snapshots immediately. */
    GList *undo_actions;

};

void otpclient_window_undo_show_single (OTPClientWindow *self,
                                       DatabaseData *origin_db,
                                       json_t *token,
                                       guint position);
void otpclient_window_undo_show_batch (OTPClientWindow *self,
                                      DatabaseData *origin_db,
                                      json_t *snapshot);
void otpclient_window_undo_clear (OTPClientWindow *self);
void otpclient_window_undo_latest (OTPClientWindow *self);
void otpclient_window_database_modified (OTPClientWindow *self);
guint otpclient_window_selected_writable_json_index (OTPClientWindow *self);
GArray *otpclient_window_get_bulk_selected_indices (OTPClientWindow *self,
                                                    json_t **out_tokens);
void otpclient_window_actions_delete (OTPClientWindow *self);
void otpclient_window_actions_bulk_delete (OTPClientWindow *self);

/* Internal hook used by GUI flow tests to exercise the toast's Undo payload. */
void otpclient_window_undo_latest_delete (OTPClientWindow *self);

G_END_DECLS
