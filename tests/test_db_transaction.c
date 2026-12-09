#define _DEFAULT_SOURCE
#include <glib.h>
#include <glib/gstdio.h>
#include <jansson.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <signal.h>
#include "common.h"
#include "db-common.h"
#include "gquarks.h"

static void assert_no_temp_files (const gchar *dir);

static json_t *
valid_totp (const gchar *label)
{
    return build_json_obj ("TOTP", label, "Example", "JBSWY3DPEHPK3PXP",
                           6, "SHA1", 30, 0, NULL);
}

static DatabaseData *
make_db_data (gchar **dir_out,
              gchar **path_out)
{
    GError *err = NULL;
    gchar *dir = g_dir_make_tmp ("otpclient-db-test-XXXXXX", &err);
    g_assert_no_error (err);
    g_assert_nonnull (dir);

    gchar *path = g_build_filename (dir, "test.enc", NULL);
    DatabaseData *db_data = database_data_new (path, DEFAULT_MEMLOCK_VALUE);
    db_data->key = secure_strdup ("old-password");
    db_data->argon2id_iter = ARGON2ID_MIN_ITER;
    db_data->argon2id_memcost = ARGON2ID_MIN_MC;
    db_data->argon2id_parallelism = ARGON2ID_MIN_PARAL;
    db_data->current_db_version = DB_VERSION;
    db_data->in_memory_json_data = json_array ();
    json_array_append_new (db_data->in_memory_json_data, valid_totp ("alice"));

    *dir_out = dir;
    *path_out = path;
    return db_data;
}

static void
cleanup_db_data (DatabaseData *db_data,
                 gchar        *dir,
                 gchar        *path)
{
    database_data_free (db_data);
    g_unlink (path);
    g_autofree gchar *backup_path = g_strconcat (path, ".bak", NULL);
    g_unlink (backup_path);
    g_autofree gchar *lock_path = g_strconcat (path, ".lock", NULL);
    g_unlink (lock_path);
    g_rmdir (dir);
    g_free (path);
    g_free (dir);
}

static gboolean
append_token_mutation (json_t   *candidate,
                       gpointer  user_data,
                       GError  **err)
{
    (void) user_data;
    (void) err;
    json_array_append_new (candidate, valid_totp ("bob"));
    return TRUE;
}

static gboolean
edit_token_mutation (json_t   *candidate,
                     gpointer  user_data,
                     GError  **err)
{
    (void) user_data;
    (void) err;
    json_t *obj = json_array_get (candidate, 0);
    json_object_set_new (obj, "label", json_string ("alice-edited"));
    return TRUE;
}

static gboolean
delete_token_mutation (json_t   *candidate,
                       gpointer  user_data,
                       GError  **err)
{
    (void) user_data;
    (void) err;
    json_array_remove (candidate, 0);
    return TRUE;
}

static void
assert_transaction_failure_preserves_json (DbMutationFunc mutation,
                                           gboolean       fail_atomic_write)
{
    gchar *dir = NULL;
    gchar *path = NULL;
    DatabaseData *db_data = make_db_data (&dir, &path);
    json_t *before = json_deep_copy (db_data->in_memory_json_data);

    GError *err = NULL;
    if (fail_atomic_write)
        db_test_set_fail_atomic_write (TRUE);
    else
        db_test_set_fail_encrypt (TRUE);

    g_assert_false (db_transaction (db_data, mutation, NULL, &err));
    g_assert_error (err, generic_error_gquark (), GENERIC_ERRCODE);
    g_clear_error (&err);
    db_test_set_fail_encrypt (FALSE);
    db_test_set_fail_atomic_write (FALSE);

    g_assert_true (json_equal (db_data->in_memory_json_data, before));
    g_assert_false (g_file_test (path, G_FILE_TEST_EXISTS));

    json_decref (before);
    cleanup_db_data (db_data, dir, path);
}

static void
test_quarantine_updates_are_transactional (void)
{
    gchar *dir = NULL;
    gchar *path = NULL;
    DatabaseData *db_data = make_db_data (&dir, &path);
    db_data->quarantined_tokens = json_array ();
    json_t *invalid = valid_totp ("broken");
    json_object_set_new (invalid, "digits", json_integer (99));
    json_array_append_new (db_data->quarantined_tokens, invalid);

    GError *err = NULL;
    update_db (db_data, &err);
    g_assert_no_error (err);
    g_assert_cmpuint (db_get_quarantined_count (db_data), ==, 1);

    json_t *still_invalid = valid_totp ("still-broken");
    json_object_set_new (still_invalid, "digits", json_integer (99));
    g_assert_false (db_repair_quarantined_token (db_data, 0, still_invalid, &err));
    g_assert_nonnull (err);
    g_clear_error (&err);
    json_decref (still_invalid);
    g_assert_cmpuint (db_get_quarantined_count (db_data), ==, 1);

    db_test_set_fail_atomic_write (TRUE);
    g_assert_false (db_delete_quarantined_token (db_data, 0, &err));
    g_assert_nonnull (err);
    g_clear_error (&err);
    db_test_set_fail_atomic_write (FALSE);
    g_assert_cmpuint (db_get_quarantined_count (db_data), ==, 1);

    json_t *repaired = valid_totp ("fixed");
    g_assert_true (db_repair_quarantined_token (db_data, 0, repaired, &err));
    g_assert_no_error (err);
    json_decref (repaired);
    g_assert_cmpuint (db_get_quarantined_count (db_data), ==, 0);
    g_assert_cmpuint (json_array_size (db_data->in_memory_json_data), ==, 2);

    cleanup_db_data (db_data, dir, path);
}

static void
test_group_rename_and_remove_are_transactional (void)
{
    gchar *dir = NULL;
    gchar *path = NULL;
    DatabaseData *db_data = make_db_data (&dir, &path);
    json_t *first = valid_totp ("first");
    json_t *second = valid_totp ("second");
    json_object_set_new (first, "group", json_string ("Work"));
    json_object_set_new (second, "group", json_string ("Work"));
    json_array_append_new (db_data->in_memory_json_data, first);
    json_array_append_new (db_data->in_memory_json_data, second);
    GError *err = NULL;
    update_db (db_data, &err);
    g_assert_no_error (err);

    g_assert_true (db_rename_group (db_data, "Work", "Projects", &err));
    g_assert_no_error (err);
    g_assert_cmpstr (json_string_value (json_object_get (
        json_array_get (db_data->in_memory_json_data, 1), "group")), ==, "Projects");
    g_assert_cmpstr (json_string_value (json_object_get (
        json_array_get (db_data->in_memory_json_data, 2), "group")), ==, "Projects");
    g_assert_true (db_remove_group (db_data, "Projects", &err));
    g_assert_no_error (err);
    g_assert_null (json_object_get (json_array_get (db_data->in_memory_json_data, 1), "group"));
    g_assert_null (json_object_get (json_array_get (db_data->in_memory_json_data, 2), "group"));
    cleanup_db_data (db_data, dir, path);
}

static void
test_import_duplicate_ignores_field_order (void)
{
    gchar *dir = NULL;
    gchar *path = NULL;
    DatabaseData *db_data = make_db_data (&dir, &path);
    json_t *existing = json_array_get (db_data->in_memory_json_data, 0);
    /* Move the first field to the end without changing the object's value. */
    json_t *type = json_incref (json_object_get (existing, "type"));
    json_object_del (existing, "type");
    json_object_set_new (existing, "type", type);
    GError *err = NULL;
    update_db (db_data, &err);
    g_assert_no_error (err);

    otp_t *otp = g_new0 (otp_t, 1);
    otp->type = g_strdup ("TOTP");
    otp->account_name = g_strdup ("alice");
    otp->issuer = g_strdup ("Example");
    otp->secret = secure_strdup ("JBSWY3DPEHPK3PXP");
    otp->algo = g_strdup ("SHA1");
    otp->digits = 6;
    otp->period = 30;
    GSList *otps = g_slist_prepend (NULL, otp);
    OtpImportReport report = {0};
    g_assert_true (db_import_otps (db_data, otps, &report, &err));
    g_assert_no_error (err);
    g_assert_cmpuint (report.added, ==, 0);
    g_assert_cmpuint (report.skipped_duplicates, ==, 1);
    g_assert_cmpuint (json_array_size (db_data->in_memory_json_data), ==, 1);

    /* Sharing a hash does not make a token with different metadata equal. */
    otp->group = g_strdup ("Work");
    g_assert_true (db_import_otps (db_data, otps, &report, &err));
    g_assert_no_error (err);
    g_assert_cmpuint (report.added, ==, 1);
    g_assert_cmpuint (report.skipped_duplicates, ==, 0);
    g_assert_true (db_import_otps (db_data, otps, &report, &err));
    g_assert_no_error (err);
    g_assert_cmpuint (report.added, ==, 0);
    g_assert_cmpuint (report.skipped_duplicates, ==, 1);
    g_assert_cmpuint (json_array_size (db_data->in_memory_json_data), ==, 2);
    free_otps_gslist (otps);
    cleanup_db_data (db_data, dir, path);
}

static void
test_batch_delete_restore_is_atomic (void)
{
    gchar *dir = NULL;
    gchar *path = NULL;
    DatabaseData *db_data = make_db_data (&dir, &path);
    json_array_append_new (db_data->in_memory_json_data, valid_totp ("bob"));
    json_array_append_new (db_data->in_memory_json_data, valid_totp ("carol"));
    GError *err = NULL;
    update_db (db_data, &err);
    g_assert_no_error (err);
    GArray *indices = g_array_new (FALSE, FALSE, sizeof (guint));
    guint one = 1, two = 2;
    g_array_append_val (indices, one);
    g_array_append_val (indices, two);
    json_t *snapshot = NULL;
    g_assert_true (db_delete_tokens (db_data, indices, &snapshot, &err));
    g_assert_no_error (err);
    g_assert_cmpuint (json_array_size (db_data->in_memory_json_data), ==, 1);
    g_assert_cmpuint (json_array_size (snapshot), ==, 2);

    db_test_set_fail_atomic_write (TRUE);
    g_assert_false (db_restore_tokens (db_data, snapshot, &err));
    g_assert_nonnull (err);
    g_clear_error (&err);
    db_test_set_fail_atomic_write (FALSE);
    g_assert_cmpuint (json_array_size (db_data->in_memory_json_data), ==, 1);
    g_assert_true (db_restore_tokens (db_data, snapshot, &err));
    g_assert_no_error (err);
    g_assert_cmpuint (json_array_size (db_data->in_memory_json_data), ==, 3);
    g_assert_cmpstr (json_string_value (json_object_get (
        json_array_get (db_data->in_memory_json_data, 1), "label")), ==, "bob");
    g_assert_cmpstr (json_string_value (json_object_get (
        json_array_get (db_data->in_memory_json_data, 2), "label")), ==, "carol");
    json_decref (snapshot);
    g_array_unref (indices);
    cleanup_db_data (db_data, dir, path);
}

static void
test_encrypt_failure_preserves_add_edit_delete (void)
{
    assert_transaction_failure_preserves_json (append_token_mutation, FALSE);
    assert_transaction_failure_preserves_json (edit_token_mutation, FALSE);
    assert_transaction_failure_preserves_json (delete_token_mutation, FALSE);
}

static void
test_atomic_write_failure_preserves_add (void)
{
    assert_transaction_failure_preserves_json (append_token_mutation, TRUE);
}

/* update_db(), not only db_transaction(), owns rollback of direct live-JSON
 * mutations. GUI callers must therefore not manually reinsert an item after a
 * failed delete: the committed snapshot already restored it, and reinserting
 * would create a duplicate. */
static void
test_update_failure_restores_direct_delete_once (void)
{
    gchar *dir = NULL;
    gchar *path = NULL;
    DatabaseData *db_data = make_db_data (&dir, &path);
    GError *err = NULL;

    /* Establish both the on-disk database and its committed in-memory
     * snapshot, then mutate the live array in the same way as move-token. */
    update_db (db_data, &err);
    g_assert_no_error (err);
    json_t *before = json_deep_copy (db_data->in_memory_json_data);
    g_assert_cmpuint (json_array_size (before), ==, 1);
    json_array_remove (db_data->in_memory_json_data, 0);

    db_test_set_fail_atomic_write (TRUE);
    update_db (db_data, &err);
    db_test_set_fail_atomic_write (FALSE);
    g_assert_error (err, generic_error_gquark (), GENERIC_ERRCODE);
    g_clear_error (&err);

    g_assert_true (json_equal (db_data->in_memory_json_data, before));
    g_assert_cmpuint (json_array_size (db_data->in_memory_json_data), ==, 1);

    json_decref (before);
    cleanup_db_data (db_data, dir, path);
}

static GBytes *
read_file_bytes (const gchar *path)
{
    gchar *contents = NULL;
    gsize len = 0;
    GError *err = NULL;
    g_assert_true (g_file_get_contents (path, &contents, &len, &err));
    g_assert_no_error (err);
    return g_bytes_new_take (contents, len);
}

/* The file at `path` holds the same bytes as `before` and still opens with
 * `password` to the same tokens as `expected`. */
static void
assert_live_file_untouched (const gchar *path,
                            GBytes      *before,
                            const gchar *password,
                            json_t      *expected)
{
    g_autoptr (GBytes) after = read_file_bytes (path);
    g_assert_true (g_bytes_equal (before, after));

    GError *err = NULL;
    DatabaseData *reader = database_data_new (path, DEFAULT_MEMLOCK_VALUE);
    reader->key = secure_strdup (password);
    load_db (reader, &err);
    g_assert_no_error (err);
    g_assert_true (json_equal (reader->in_memory_json_data, expected));
    database_data_free (reader);
}

/* Both credential changes run against a database that exists on disk, so the
 * failure happens on the credentials write path and not on a first create. */
static void
test_password_change_failure_restores_key (void)
{
    gchar *dir = NULL;
    gchar *path = NULL;
    DatabaseData *db_data = make_db_data (&dir, &path);
    GError *err = NULL;
    update_db (db_data, &err);
    g_assert_no_error (err);
    json_t *before = json_deep_copy (db_data->in_memory_json_data);
    g_autoptr (GBytes) live_before = read_file_bytes (path);

    db_test_set_fail_encrypt (TRUE);
    g_assert_false (db_change_password (db_data, "new-password", &err));
    g_assert_error (err, generic_error_gquark (), GENERIC_ERRCODE);
    g_clear_error (&err);
    db_test_set_fail_encrypt (FALSE);

    g_assert_cmpstr (db_data->key, ==, "old-password");
    g_assert_true (json_equal (db_data->in_memory_json_data, before));
    assert_live_file_untouched (path, live_before, "old-password", before);
    assert_no_temp_files (dir);

    /* The handle still saves with the old password. */
    update_db (db_data, &err);
    g_assert_no_error (err);

    json_decref (before);
    cleanup_db_data (db_data, dir, path);
}

static void
assert_default_kdf_params (DatabaseData *db_data)
{
    g_assert_cmpint (db_data->argon2id_iter, ==, ARGON2ID_MIN_ITER);
    g_assert_cmpint (db_data->argon2id_memcost, ==, ARGON2ID_MIN_MC);
    g_assert_cmpint (db_data->argon2id_parallelism, ==, ARGON2ID_MIN_PARAL);
}

static void
test_kdf_failure_restores_params (void)
{
    gchar *dir = NULL;
    gchar *path = NULL;
    DatabaseData *db_data = make_db_data (&dir, &path);
    GError *err = NULL;
    update_db (db_data, &err);
    g_assert_no_error (err);
    json_t *before = json_deep_copy (db_data->in_memory_json_data);
    g_autoptr (GBytes) live_before = read_file_bytes (path);

    db_test_set_fail_encrypt (TRUE);
    g_assert_false (db_update_kdf_params (db_data, 2, ARGON2ID_MIN_MC * 2, 1, &err));
    g_assert_error (err, generic_error_gquark (), GENERIC_ERRCODE);
    g_clear_error (&err);
    db_test_set_fail_encrypt (FALSE);

    assert_default_kdf_params (db_data);
    g_assert_true (json_equal (db_data->in_memory_json_data, before));
    assert_live_file_untouched (path, live_before, "old-password", before);
    assert_no_temp_files (dir);

    json_decref (before);
    cleanup_db_data (db_data, dir, path);
}

/* A KDF change is refused, like a password change, when the managed backup
 * cannot be rewritten with the new parameters. */
static void
test_kdf_change_backup_failure (void)
{
    gchar *dir = NULL;
    gchar *path = NULL;
    DatabaseData *db_data = make_db_data (&dir, &path);
    GError *err = NULL;
    update_db (db_data, &err);
    g_assert_no_error (err);
    json_t *before = json_deep_copy (db_data->in_memory_json_data);
    g_autoptr (GBytes) live_before = read_file_bytes (path);

    g_autofree gchar *backup = g_strconcat (path, ".bak", NULL);
    g_unlink (backup);
    g_assert_cmpint (g_mkdir (backup, 0700), ==, 0);
    g_assert_false (db_update_kdf_params (db_data, 2, ARGON2ID_MIN_MC * 2, 1, &err));
    g_assert_error (err, generic_error_gquark (), GENERIC_ERRCODE);
    g_assert_nonnull (strstr (err->message, "not changed"));
    g_clear_error (&err);
    g_assert_cmpint (g_rmdir (backup), ==, 0);

    assert_default_kdf_params (db_data);
    assert_live_file_untouched (path, live_before, "old-password", before);
    assert_no_temp_files (dir);

    json_decref (before);
    cleanup_db_data (db_data, dir, path);
}

/* The live rename is the last step of a credentials change, after the managed
 * backup already holds the new credentials. If it fails, the live file and the
 * in-memory key must both stay on the old credentials, and the error must say
 * that the backup does not. */
static void
test_credential_live_rename_failure (void)
{
    gchar *dir = NULL;
    gchar *path = NULL;
    DatabaseData *db_data = make_db_data (&dir, &path);
    GError *err = NULL;
    update_db (db_data, &err);
    g_assert_no_error (err);
    json_t *before = json_deep_copy (db_data->in_memory_json_data);
    g_autoptr (GBytes) live_before = read_file_bytes (path);
    g_autofree gchar *backup = g_strconcat (path, ".bak", NULL);

    db_test_set_fail_live_rename (TRUE);
    g_assert_false (db_change_password (db_data, "changed", &err));
    g_assert_error (err, generic_error_gquark (), GENERIC_ERRCODE);
    g_assert_nonnull (strstr (err->message, "Could not publish the live file"));
    g_assert_nonnull (strstr (err->message, ".bak file uses the requested new credentials"));
    g_clear_error (&err);

    g_assert_false (db_update_kdf_params (db_data, 2, ARGON2ID_MIN_MC * 2, 1, &err));
    g_assert_error (err, generic_error_gquark (), GENERIC_ERRCODE);
    g_assert_nonnull (strstr (err->message, "Could not publish the live file"));
    g_clear_error (&err);

    /* An ordinary save reports its own message and leaves the file alone. */
    g_assert_false (db_transaction (db_data, append_token_mutation, NULL, &err));
    g_assert_error (err, generic_error_gquark (), GENERIC_ERRCODE);
    g_assert_nonnull (strstr (err->message, "Failed to replace database file"));
    g_clear_error (&err);
    db_test_set_fail_live_rename (FALSE);

    g_assert_cmpstr (db_data->key, ==, "old-password");
    assert_default_kdf_params (db_data);
    g_assert_true (json_equal (db_data->in_memory_json_data, before));
    assert_live_file_untouched (path, live_before, "old-password", before);
    assert_no_temp_files (dir);

    /* The handle recovers: the next save goes through on the old password. */
    g_assert_true (db_transaction (db_data, append_token_mutation, NULL, &err));
    g_assert_no_error (err);
    DatabaseData *reader = database_data_new (path, DEFAULT_MEMLOCK_VALUE);
    reader->key = secure_strdup ("old-password");
    load_db (reader, &err);
    g_assert_no_error (err);
    g_assert_cmpuint (json_array_size (reader->in_memory_json_data), ==, 2);
    database_data_free (reader);

    json_decref (before);
    cleanup_db_data (db_data, dir, path);
}

/* A cached key belongs to the Argon2id parameters it was derived with. If the
 * handle's parameters change without the cache being dropped (a reload of a
 * legacy file does that), the next save must derive afresh: writing a header
 * with the new parameters over a key derived with the old ones produces a
 * file nobody can open. */
static void
test_kdf_cache_tracks_parameters (void)
{
    gchar *dir = NULL;
    gchar *path = NULL;
    DatabaseData *db_data = make_db_data (&dir, &path);
    GError *err = NULL;
    update_db (db_data, &err);
    g_assert_no_error (err);
    g_assert_true (db_data->has_cached_key);
    g_assert_cmpint (db_data->cached_kdf_params[0], ==, ARGON2ID_MIN_ITER);

    db_data->argon2id_iter = ARGON2ID_MIN_ITER + 1;
    g_assert_true (db_transaction (db_data, append_token_mutation, NULL, &err));
    g_assert_no_error (err);
    g_assert_cmpint (db_data->cached_kdf_params[0], ==, ARGON2ID_MIN_ITER + 1);

    DatabaseData *reader = database_data_new (path, DEFAULT_MEMLOCK_VALUE);
    reader->key = secure_strdup ("old-password");
    load_db (reader, &err);
    g_assert_no_error (err);
    g_assert_cmpint (reader->argon2id_iter, ==, ARGON2ID_MIN_ITER + 1);
    g_assert_cmpuint (json_array_size (reader->in_memory_json_data), ==, 2);

    /* A reader seeded with a key for other parameters (the search provider
     * keeps one per database) derives afresh instead of failing to decrypt. */
    DatabaseData *seeded = database_data_new (path, DEFAULT_MEMLOCK_VALUE);
    seeded->key = secure_strdup ("old-password");
    seeded->cached_key = gcry_calloc_secure (1, sizeof *seeded->cached_key);
    *seeded->cached_key = *reader->cached_key;
    memset (seeded->cached_key->derived_key, 0xA5, sizeof seeded->cached_key->derived_key);
    memcpy (seeded->cached_salt, reader->cached_salt, sizeof seeded->cached_salt);
    seeded->cached_kdf_params[0] = ARGON2ID_MIN_ITER;
    seeded->cached_kdf_params[1] = ARGON2ID_MIN_MC;
    seeded->cached_kdf_params[2] = ARGON2ID_MIN_PARAL;
    seeded->has_cached_key = TRUE;
    load_db (seeded, &err);
    g_assert_no_error (err);
    g_assert_cmpuint (json_array_size (seeded->in_memory_json_data), ==, 2);

    database_data_free (seeded);
    database_data_free (reader);
    cleanup_db_data (db_data, dir, path);
}

/* The fallback lock file must not depend on how the database directory is
 * spelled: the CLI resolves directory symlinks, the GUI keeps the configured
 * path, and both must end up waiting on the same lock. */
static void
test_fallback_lock_path_follows_dir_symlinks (void)
{
    GError *err = NULL;
    g_autofree gchar *dir = g_dir_make_tmp ("otpclient-lock-path-XXXXXX", &err);
    g_assert_no_error (err);
    g_autofree gchar *real_dir = g_build_filename (dir, "real", NULL);
    g_autofree gchar *link_dir = g_build_filename (dir, "link", NULL);
    g_assert_cmpint (g_mkdir (real_dir, 0700), ==, 0);
    g_assert_cmpint (symlink (real_dir, link_dir), ==, 0);

    g_autofree gchar *via_real = g_build_filename (real_dir, "test.enc", NULL);
    g_autofree gchar *via_link = g_build_filename (link_dir, "test.enc", NULL);
    g_autofree gchar *via_dots = g_build_filename (real_dir, "..", "link", "test.enc", NULL);
    g_autofree gchar *lock_real = db_test_fallback_lock_path (via_real);
    g_autofree gchar *lock_link = db_test_fallback_lock_path (via_link);
    g_autofree gchar *lock_dots = db_test_fallback_lock_path (via_dots);
    g_assert_nonnull (lock_real);
    g_assert_cmpstr (lock_real, ==, lock_link);
    g_assert_cmpstr (lock_real, ==, lock_dots);

    /* A different database in the same directory gets its own lock. */
    g_autofree gchar *other = g_build_filename (link_dir, "other.enc", NULL);
    g_autofree gchar *lock_other = db_test_fallback_lock_path (other);
    g_assert_cmpstr (lock_real, !=, lock_other);

    g_unlink (link_dir);
    g_rmdir (real_dir);
    g_rmdir (dir);
}

static void
test_stale_snapshot_rejected (void)
{
    gchar *dir = NULL;
    gchar *path = NULL;
    DatabaseData *first = make_db_data (&dir, &path);

    GError *err = NULL;
    update_db (first, &err);
    g_assert_no_error (err);
    g_assert_true (first->has_loaded_file_digest);

    DatabaseData *second = database_data_new (path, DEFAULT_MEMLOCK_VALUE);
    second->key = secure_strdup ("old-password");
    load_db (second, &err);
    g_assert_no_error (err);
    g_assert_true (second->has_loaded_file_digest);

    g_assert_true (db_transaction (second, append_token_mutation, NULL, &err));
    g_assert_no_error (err);

    json_t *before = json_deep_copy (first->in_memory_json_data);
    g_assert_false (db_transaction (first, append_token_mutation, NULL, &err));
    g_assert_error (err, generic_error_gquark (), GENERIC_ERRCODE);
    g_assert_true (json_equal (first->in_memory_json_data, before));
    g_clear_error (&err);

    json_decref (before);
    database_data_free (second);
    cleanup_db_data (first, dir, path);
}

/* Number of *.lock files under XDG_DATA_HOME/otpclient/locks. */
static guint
count_fallback_locks (void)
{
    g_autofree gchar *dir = g_build_filename (g_get_user_data_dir (), "otpclient", "locks", NULL);
    GDir *d = g_dir_open (dir, 0, NULL);
    if (d == NULL)
        return 0;

    guint n = 0;
    const gchar *name;
    while ((name = g_dir_read_name (d)) != NULL) {
        if (g_str_has_suffix (name, ".lock"))
            n++;
    }
    g_dir_close (d);
    return n;
}

/* A database on a filesystem that cannot lock, which is what the Flatpak
 * document portal is: flock() there fails with ENOSYS (issue #466). The write
 * must succeed, and the lock must be taken in the user data dir instead of
 * being skipped, so a second OTPClient process is still kept out. */
static void
test_lock_unsupported_uses_fallback (void)
{
    gchar *dir = NULL;
    gchar *path = NULL;
    DatabaseData *db_data = make_db_data (&dir, &path);

    guint locks_before = count_fallback_locks ();
    db_test_set_lock_mode (DB_TEST_LOCK_UNSUPPORTED_BESIDE_DB);

    /* No warning at all on this path: an unexpected one is fatal under the
     * test harness, which is the assertion that the fallback really worked. */
    GError *err = NULL;
    g_assert_true (db_transaction (db_data, append_token_mutation, NULL, &err));
    g_assert_no_error (err);
    g_assert_true (g_file_test (path, G_FILE_TEST_EXISTS));
    g_assert_cmpint ((int) json_array_size (db_data->in_memory_json_data), ==, 2);
    g_assert_cmpuint (count_fallback_locks (), ==, locks_before + 1);

    /* The lock file is keyed on the database path, so a second write reuses it
     * rather than accumulating one file per save. */
    g_assert_true (db_transaction (db_data, append_token_mutation, NULL, &err));
    g_assert_no_error (err);
    g_assert_cmpint ((int) json_array_size (db_data->in_memory_json_data), ==, 3);
    g_assert_cmpuint (count_fallback_locks (), ==, locks_before + 1);

    db_test_set_lock_mode (DB_TEST_LOCK_SUPPORTED);
    cleanup_db_data (db_data, dir, path);
}

/* Nowhere can lock, e.g. an NFS home with no lock daemon. The lock is a guard
 * against a concurrent writer, not a correctness requirement, so the write must
 * still go through, with one warning and not one per save. */
static void
test_lock_unsupported_everywhere_warns_once (void)
{
    gchar *dir = NULL;
    gchar *path = NULL;
    DatabaseData *db_data = make_db_data (&dir, &path);

    db_test_set_lock_mode (DB_TEST_LOCK_UNSUPPORTED_EVERYWHERE);
    g_test_expect_message (NULL, G_LOG_LEVEL_WARNING, "*no fallback lock could be taken*");

    GError *err = NULL;
    g_assert_true (db_transaction (db_data, append_token_mutation, NULL, &err));
    g_assert_no_error (err);
    g_test_assert_expected_messages ();
    g_assert_true (g_file_test (path, G_FILE_TEST_EXISTS));
    g_assert_cmpint ((int) json_array_size (db_data->in_memory_json_data), ==, 2);

    /* Warn-once: a second warning here would be an unexpected message and fatal. */
    g_assert_true (db_transaction (db_data, append_token_mutation, NULL, &err));
    g_assert_no_error (err);
    g_assert_cmpint ((int) json_array_size (db_data->in_memory_json_data), ==, 3);

    db_test_set_lock_mode (DB_TEST_LOCK_SUPPORTED);
    cleanup_db_data (db_data, dir, path);
}

/* A v1 fixture using PBKDF2-SHA512, bytes 0..15 as IV, bytes 16..47 as
 * salt, and the 48-byte header as GCM associated data. */
static void
test_legacy_read_does_not_migrate (void)
{
    const gchar *fixture =
        "AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8gISIjJCUmJygpKissLS4v"
        "zI2BpyNcv6Gn9oe9nJ65dvAZst0UrXSt5QWzoT0lAOAsKOvoM5C+Ak59sja6XoSs"
        "SKNjRAkyHdvu2AvrleXFr7ukFWWZ4Im54BdMQ/1GCAcZMnwoR/0k0T354ewW7Aj"
        "Z5tnp/S2FFWp0TpB72mCGe0jBcb55IffhH1XrUnW2IGjlNWiUCAg=";
    gsize size;
    g_autofree guchar *bytes = g_base64_decode (fixture, &size);
    GError *err = NULL;
    gchar *dir = g_dir_make_tmp ("otpclient-legacy-XXXXXX", &err);
    g_assert_no_error (err);
    gchar *path = g_build_filename (dir, "legacy.enc", NULL);
    g_autofree gchar *bak = g_strconcat (path, ".bak", NULL);
    g_assert_true (g_file_set_contents (path, (const gchar *) bytes, size, &err));
    DatabaseData *db = database_data_new (path, DEFAULT_MEMLOCK_VALUE);
    db->key = secure_strdup ("legacy");
    load_db (db, &err);
    g_assert_no_error (err);
    g_assert_cmpint (db->current_db_version, ==, 1);
    g_assert_cmpuint (json_array_size (db->in_memory_json_data), ==, 1);
    g_autofree gchar *readback = NULL;
    gsize read_len;
    g_assert_true (g_file_get_contents (path, &readback, &read_len, &err));
    g_assert_cmpmem (readback, read_len, bytes, size);
    g_assert_false (g_file_test (bak, G_FILE_TEST_EXISTS));

    g_assert_true (db_transaction (db, append_token_mutation, NULL, &err));
    g_assert_no_error (err);
    g_assert_cmpint (db->current_db_version, ==, DB_VERSION);
    g_clear_pointer (&readback, g_free);
    g_assert_true (g_file_get_contents (bak, &readback, &read_len, &err));
    g_assert_cmpmem (readback, read_len, bytes, size);
    cleanup_db_data (db, dir, path);
}

/* The lock file next to the database cannot even be created: a read-only mount,
 * a full filesystem, an over-quota home. That is a different path from ENOSYS
 * out of flock, and it used to fail lock_db without ever reaching the fallback,
 * so the save was refused outright. It must behave like ENOSYS instead: fall
 * through to the lock in the user data dir and commit. */
static void
test_lock_open_failure_uses_fallback (void)
{
    gchar *dir = NULL;
    gchar *path = NULL;
    DatabaseData *db_data = make_db_data (&dir, &path);

    guint locks_before = count_fallback_locks ();
    db_test_set_lock_mode (DB_TEST_LOCK_OPEN_FAILS_BESIDE_DB);

    /* As above, silence is the assertion: any warning here would be fatal. */
    GError *err = NULL;
    g_assert_true (db_transaction (db_data, append_token_mutation, NULL, &err));
    g_assert_no_error (err);
    g_assert_true (g_file_test (path, G_FILE_TEST_EXISTS));
    g_assert_cmpint ((int) json_array_size (db_data->in_memory_json_data), ==, 2);
    g_assert_cmpuint (count_fallback_locks (), ==, locks_before + 1);

    db_test_set_lock_mode (DB_TEST_LOCK_SUPPORTED);
    cleanup_db_data (db_data, dir, path);
}

/* Neither location will take the lock file. Same contract as
 * test_lock_unsupported_everywhere_warns_once: the write still goes through,
 * with exactly one warning. 5.1.x saved happily with no lock at all, so
 * refusing here would lose the user's edit over a best-effort guard. */
static void
test_lock_open_failure_everywhere_warns_once (void)
{
    gchar *dir = NULL;
    gchar *path = NULL;
    DatabaseData *db_data = make_db_data (&dir, &path);

    db_test_set_lock_mode (DB_TEST_LOCK_OPEN_FAILS_EVERYWHERE);
    g_test_expect_message (NULL, G_LOG_LEVEL_WARNING, "*no fallback lock could be taken*");

    GError *err = NULL;
    g_assert_true (db_transaction (db_data, append_token_mutation, NULL, &err));
    g_assert_no_error (err);
    g_test_assert_expected_messages ();
    g_assert_true (g_file_test (path, G_FILE_TEST_EXISTS));
    g_assert_cmpint ((int) json_array_size (db_data->in_memory_json_data), ==, 2);

    g_assert_true (db_transaction (db_data, append_token_mutation, NULL, &err));
    g_assert_no_error (err);
    g_assert_cmpint ((int) json_array_size (db_data->in_memory_json_data), ==, 3);

    db_test_set_lock_mode (DB_TEST_LOCK_SUPPORTED);
    cleanup_db_data (db_data, dir, path);
}

/* L7b: a failed append while merging quarantined tokens for serialization must
 * abort the save (nothing is on disk yet) instead of silently omitting the
 * token from the encrypted file, where the next reload would lose it forever. */
static void
test_quarantine_append_failure_aborts_save (void)
{
    gchar *dir = NULL;
    gchar *path = NULL;
    DatabaseData *db_data = make_db_data (&dir, &path);

    /* A token that failed validation on load and was set aside (issue #464):
     * encrypt_db merges it back in for serialization only. */
    db_data->quarantined_tokens = json_array ();
    json_array_append_new (db_data->quarantined_tokens,
                           valid_totp ("quarantined"));

    db_test_set_fail_quarantine_append (TRUE);
    GError *err = NULL;
    update_db (db_data, &err);
    db_test_set_fail_quarantine_append (FALSE);
    g_assert_error (err, generic_error_gquark (), GENERIC_ERRCODE);
    g_clear_error (&err);
    g_assert_false (g_file_test (path, G_FILE_TEST_EXISTS));

    /* Without the injected failure the save goes through. */
    update_db (db_data, &err);
    g_assert_no_error (err);
    g_assert_true (g_file_test (path, G_FILE_TEST_EXISTS));

    cleanup_db_data (db_data, dir, path);
}

/* A failed digest calculation must preserve the baseline for retry. */
static void
test_committed_digest_baseline (void)
{
    gchar *dir = NULL;
    gchar *path = NULL;
    DatabaseData *db_data = make_db_data (&dir, &path);

    GError *err = NULL;
    update_db (db_data, &err);
    g_assert_no_error (err);
    g_assert_true (db_data->has_loaded_file_digest);

    /* Tamper with the file behind the handle's back: the baseline must match
     * what the commit actually wrote, so the next save is refused. */
    GError *write_err = NULL;
    g_assert_true (g_file_set_contents (path, "tampered", -1, &write_err));
    g_assert_no_error (write_err);
    update_db (db_data, &err);
    g_assert_nonnull (err);
    g_assert_error (err, generic_error_gquark (), GENERIC_ERRCODE);
    g_clear_error (&err);
    cleanup_db_data (db_data, dir, path);

    /* The digest is staged before the rename. A hashing failure keeps the
     * previous file and digest paired and the next save can retry. */
    db_data = make_db_data (&dir, &path);
    update_db (db_data, &err);
    g_assert_no_error (err);
    guint8 digest[32];
    memcpy (digest, db_data->loaded_file_digest, sizeof digest);
    db_test_set_fail_committed_digest (TRUE);
    update_db (db_data, &err);
    db_test_set_fail_committed_digest (FALSE);
    g_assert_error (err, generic_error_gquark (), GENERIC_ERRCODE);
    g_clear_error (&err);
    g_assert_true (db_data->has_loaded_file_digest);
    g_assert_cmpmem (digest, sizeof digest, db_data->loaded_file_digest, sizeof digest);
    update_db (db_data, &err);
    g_assert_no_error (err);

    cleanup_db_data (db_data, dir, path);
}

/* A DatabaseData for a database that does not exist yet, the way the CLI
 * builds one before --import creates it. */
static DatabaseData *
make_new_db_data (gchar **dir_out,
                  gchar **path_out)
{
    GError *err = NULL;
    gchar *dir = g_dir_make_tmp ("otpclient-db-create-XXXXXX", &err);
    g_assert_no_error (err);
    gchar *path = g_build_filename (dir, "test.enc", NULL);
    DatabaseData *db_data = database_data_new (path, DEFAULT_MEMLOCK_VALUE);
    db_data->key = secure_strdup ("new-password");
    *dir_out = dir;
    *path_out = path;
    return db_data;
}

/* No temporary file may survive a write, whether it won or lost: neither the
 * live file's staging copy nor the managed backup's. */
static void
assert_no_temp_files (const gchar *dir)
{
    GDir *d = g_dir_open (dir, 0, NULL);
    g_assert_nonnull (d);
    const gchar *name;
    while ((name = g_dir_read_name (d)) != NULL) {
        g_assert_false (g_str_has_prefix (name, ".test.enc.tmp."));
        g_assert_false (g_str_has_prefix (name, ".test.enc.bak.tmp."));
        g_assert_false (g_str_has_prefix (name, ".otpclient-export-"));
    }
    g_dir_close (d);
}

static void
write_other_file (const gchar *path,
                  gpointer     user_data)
{
    (void) user_data;
    g_assert_true (g_file_set_contents (path, "another writer's file", -1, NULL));
}

static void
assert_other_file (const gchar *path)
{
    g_autofree gchar *contents = NULL;
    g_assert_true (g_file_get_contents (path, &contents, NULL, NULL));
    g_assert_cmpstr (contents, ==, "another writer's file");
}

static void
assert_loads_with (const gchar *path,
                   const gchar *password)
{
    DatabaseData *check = database_data_new (path, DEFAULT_MEMLOCK_VALUE);
    check->key = secure_strdup (password);
    GError *err = NULL;
    load_db (check, &err);
    g_assert_no_error (err);
    g_assert_true (json_is_array (check->in_memory_json_data));
    g_assert_cmpuint (json_array_size (check->in_memory_json_data), ==, 0);
    database_data_free (check);
}

static void
cleanup_new_db (DatabaseData *db_data,
                gchar        *dir,
                gchar        *path)
{
    db_test_set_before_publish (NULL, NULL);
    db_test_set_publish_mode (DB_TEST_PUBLISH_NATIVE);
    cleanup_db_data (db_data, dir, path);
}

/* db_create publishes a new database, and never one in place of a file that
 * is already there or appears while the database is being written, in every
 * way it can publish: renameat2 (RENAME_NOREPLACE), link() where that is
 * missing, and an exclusive create where hard links are missing too. */
static void
test_db_create (gconstpointer data)
{
    DbTestPublishMode mode = GPOINTER_TO_INT (data);
    gchar *dir, *path;
    GError *err = NULL;

    /* Nothing there: created, private, and it opens with the password. */
    DatabaseData *db_data = make_new_db_data (&dir, &path);
    db_test_set_publish_mode (mode);
    g_assert_true (db_create (db_data, &err));
    g_assert_no_error (err);
    GStatBuf st;
    g_assert_cmpint (g_lstat (path, &st), ==, 0);
    g_assert_true (S_ISREG (st.st_mode));
    g_assert_cmpint (st.st_mode & 0777, ==, 0600);
    g_assert_true (db_data->has_loaded_file_digest);
    assert_no_temp_files (dir);
    assert_loads_with (path, "new-password");
    cleanup_new_db (db_data, dir, path);

    /* Another writer creates the file after the existence check, right
     * before the publish: its file stays and the create fails. */
    db_data = make_new_db_data (&dir, &path);
    db_test_set_publish_mode (mode);
    db_test_set_before_publish (write_other_file, NULL);
    g_assert_false (db_create (db_data, &err));
    g_assert_error (err, G_FILE_ERROR, G_FILE_ERROR_EXIST);
    g_clear_error (&err);
    assert_other_file (path);
    assert_no_temp_files (dir);
    g_assert_null (db_data->in_memory_json_data);
    cleanup_new_db (db_data, dir, path);
}

/* Existing entries at the path, found before anything is encrypted. A
 * dangling symlink counts: following it would create a file elsewhere. */
static void
test_db_create_existing (void)
{
    gchar *dir, *path;
    GError *err = NULL;

    DatabaseData *db_data = make_new_db_data (&dir, &path);
    write_other_file (path, NULL);
    g_assert_false (db_create (db_data, &err));
    g_assert_error (err, G_FILE_ERROR, G_FILE_ERROR_EXIST);
    g_clear_error (&err);
    assert_other_file (path);
    assert_no_temp_files (dir);
    cleanup_new_db (db_data, dir, path);

    db_data = make_new_db_data (&dir, &path);
    g_autofree gchar *target = g_build_filename (dir, "elsewhere", NULL);
    g_assert_cmpint (symlink (target, path), ==, 0);
    g_assert_false (db_create (db_data, &err));
    g_assert_error (err, G_FILE_ERROR, G_FILE_ERROR_EXIST);
    g_clear_error (&err);
    g_autofree gchar *link_target = g_file_read_link (path, NULL);
    g_assert_cmpstr (link_target, ==, target);
    g_assert_false (g_file_test (target, G_FILE_TEST_EXISTS));
    assert_no_temp_files (dir);
    cleanup_new_db (db_data, dir, path);
}

static void
test_first_update_is_exclusive (void)
{
    gchar *dir, *path;
    GError *err = NULL;
    DatabaseData *db_data = make_new_db_data (&dir, &path);
    db_test_set_before_publish (write_other_file, NULL);
    update_db (db_data, &err);
    g_assert_error (err, G_FILE_ERROR, G_FILE_ERROR_EXIST);
    g_clear_error (&err);
    assert_other_file (path);
    assert_no_temp_files (dir);
    cleanup_new_db (db_data, dir, path);
}

static void
test_create_from_import (void)
{
    gchar *dir, *path;
    GError *err = NULL;
    DatabaseData *db = make_new_db_data (&dir, &path);
    OtpImportReport report = {0};
    g_assert_false (db_create_from_otps (db, NULL, &report, &err));
    g_assert_error (err, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
    g_clear_error (&err);
    g_assert_false (g_file_test (path, G_FILE_TEST_EXISTS));

    gchar type[] = "HOTP", algorithm[] = "SHA1", account[] = "alice";
    gchar issuer[] = "Example", secret[] = "JBSWY3DPEHPK3PXP";
    otp_t imported = {
        .type = type, .algo = algorithm, .digits = 6, .counter = 1234567,
        .account_name = account, .issuer = issuer, .secret = secret
    };
    GSList list = {&imported, NULL};
    db_test_set_before_publish (write_other_file, NULL);
    g_assert_false (db_create_from_otps (db, &list, &report, &err));
    db_test_set_before_publish (NULL, NULL);
    g_assert_error (err, G_FILE_ERROR, G_FILE_ERROR_EXIST);
    g_clear_error (&err);
    assert_other_file (path);
    g_assert_cmpuint (report.added, ==, 0);
    g_assert_null (db->in_memory_json_data);
    g_assert_null (db->committed_json_data);
    g_assert_cmpint (g_unlink (path), ==, 0);

    g_assert_true (db_create_from_otps (db, &list, &report, &err));
    g_assert_no_error (err);
    g_assert_cmpuint (report.added, ==, 1);
    load_db (db, &err);
    g_assert_no_error (err);
    json_t *token = json_array_get (db->in_memory_json_data, 0);
    g_assert_cmpint (json_integer_value (json_object_get (token, "counter")), ==, 1234567);
    g_autofree gchar *bak = g_strconcat (path, ".bak", NULL);
    g_assert_false (g_file_test (bak, G_FILE_TEST_EXISTS));
    cleanup_new_db (db, dir, path);
}

static void
test_moved_database_rejects_writes (void)
{
    gchar *dir, *path;
    GError *err = NULL;
    DatabaseData *db = make_db_data (&dir, &path);
    update_db (db, &err);
    g_assert_no_error (err);
    g_autofree gchar *moved = g_strconcat (path, ".moved", NULL);
    g_assert_cmpint (g_rename (path, moved), ==, 0);
    g_assert_false (db_transaction (db, append_token_mutation, NULL, &err));
    g_assert_nonnull (err);
    g_clear_error (&err);
    update_db (db, &err);
    g_assert_nonnull (err);
    g_clear_error (&err);
    g_assert_false (g_file_test (path, G_FILE_TEST_EXISTS));
    g_assert_cmpint (g_rename (moved, path), ==, 0);
    cleanup_db_data (db, dir, path);
}

static void
test_snapshot_failure_restores_without_allocation (void)
{
    gchar *dir, *path;
    GError *err = NULL;
    DatabaseData *db = make_db_data (&dir, &path);
    update_db (db, &err);
    g_assert_no_error (err);
    guint8 digest[32];
    memcpy (digest, db->loaded_file_digest, sizeof digest);
    for (guint i = 0; i < 2; i++) {
        g_assert_true (db_prepare_direct_edit (db, &err));
        json_array_remove (db->in_memory_json_data, 0);
        db_test_set_fail_snapshot (TRUE);
        update_db (db, &err);
        db_test_set_fail_snapshot (FALSE);
        g_assert_error (err, G_IO_ERROR, G_IO_ERROR_NO_SPACE);
        g_clear_error (&err);
        g_assert_true (db->in_memory_json_data == db->committed_json_data);
        g_assert_cmpuint (json_array_size (db->in_memory_json_data), ==, 1);
        g_assert_cmpmem (digest, sizeof digest, db->loaded_file_digest, sizeof digest);
    }
    g_assert_true (db_transaction (db, append_token_mutation, NULL, &err));
    g_assert_no_error (err);
    g_assert_cmpuint (json_array_size (db->in_memory_json_data), ==, 2);
    cleanup_db_data (db, dir, path);
}

/* Secure memory too tight for a second copy of the tree must not stop the
 * database from opening: it opens without a snapshot, keeps saving, and gets
 * its snapshot back once there is room. */
static void
test_open_without_snapshot (void)
{
    gchar *dir, *path;
    GError *err = NULL;
    DatabaseData *db = make_db_data (&dir, &path);
    update_db (db, &err);
    g_assert_no_error (err);

    DatabaseData *reader = database_data_new (path, DEFAULT_MEMLOCK_VALUE);
    reader->key = secure_strdup ("old-password");
    db_test_set_fail_snapshot (TRUE);
    g_test_expect_message (NULL, G_LOG_LEVEL_WARNING, "*without a rollback snapshot*");
    load_db (reader, &err);
    g_test_assert_expected_messages ();
    g_assert_no_error (err);
    g_assert_null (reader->committed_json_data);
    g_assert_cmpuint (json_array_size (reader->in_memory_json_data), ==, 1);

    /* Still no room: the save goes through without a snapshot. */
    g_assert_true (db_transaction (reader, append_token_mutation, NULL, &err));
    g_assert_no_error (err);
    g_assert_null (reader->committed_json_data);
    db_test_set_fail_snapshot (FALSE);

    /* Room again: the next save takes its snapshot. */
    g_assert_true (db_transaction (reader, append_token_mutation, NULL, &err));
    g_assert_no_error (err);
    g_assert_nonnull (reader->committed_json_data);
    g_assert_cmpuint (json_array_size (reader->in_memory_json_data), ==, 3);
    database_data_free (reader);

    /* A handle that has a snapshot still refuses to save without one. */
    load_db (db, &err);
    g_assert_no_error (err);
    db_test_set_fail_snapshot (TRUE);
    g_assert_false (db_transaction (db, append_token_mutation, NULL, &err));
    db_test_set_fail_snapshot (FALSE);
    g_assert_error (err, G_IO_ERROR, G_IO_ERROR_NO_SPACE);
    g_clear_error (&err);
    g_assert_cmpuint (json_array_size (db->in_memory_json_data), ==, 3);
    cleanup_db_data (db, dir, path);
}

/* Setting the empty group removes the key, like removing the token from its
 * group, rather than storing "group": "". */
static void
test_empty_group_removes_key (void)
{
    gchar *dir, *path;
    GError *err = NULL;
    DatabaseData *db = make_db_data (&dir, &path);
    update_db (db, &err);
    g_assert_no_error (err);
    g_autoptr (GArray) indices = g_array_new (FALSE, FALSE, sizeof (guint));
    guint first = 0;
    g_array_append_val (indices, first);

    g_assert_true (db_set_tokens_group (db, indices, "Work", &err));
    g_assert_no_error (err);
    json_t *token = json_array_get (db->in_memory_json_data, 0);
    g_assert_cmpstr (json_string_value (json_object_get (token, "group")), ==, "Work");

    g_assert_true (db_set_tokens_group (db, indices, "", &err));
    g_assert_no_error (err);
    token = json_array_get (db->in_memory_json_data, 0);
    g_assert_null (json_object_get (token, "group"));
    cleanup_db_data (db, dir, path);
}

/* finish_staged_file accepts a NULL error and still publishes. */
static void
test_finish_staged_file_null_error (void)
{
    GError *err = NULL;
    g_autofree gchar *dir = g_dir_make_tmp ("otpclient-staged-XXXXXX", &err);
    g_assert_no_error (err);
    g_autofree gchar *destination = g_build_filename (dir, "export.txt", NULL);
    g_autofree gchar *temp_path = NULL;
    int fd = open_staged_file (destination, &temp_path, &err);
    g_assert_no_error (err);
    g_assert_cmpint (fd, >=, 0);
    g_assert_cmpint (write (fd, "data", 4), ==, 4);
    finish_staged_file (fd, temp_path, destination, NULL);
    g_assert_false (g_file_test (temp_path, G_FILE_TEST_EXISTS));
    gchar *contents = NULL;
    g_assert_true (g_file_get_contents (destination, &contents, NULL, NULL));
    g_assert_cmpstr (contents, ==, "data");
    g_free (contents);
    g_unlink (destination);
    g_rmdir (dir);
}

static void
move_live_during_backup (const gchar *publishing, gpointer data)
{
    if (!g_str_has_suffix (publishing, ".bak"))
        return;
    const gchar *live = data;
    g_autofree gchar *moved = g_strconcat (live, ".moved", NULL);
    g_assert_cmpint (g_rename (live, moved), ==, 0);
}

/* Use a real short write: even after bytes have reached the staged file,
 * the previous backup and the original source must both remain intact. */
static void
test_backup_copy_preserves_files (void)
{
    gchar *dir, *path;
    GError *err = NULL;
    DatabaseData *db = make_db_data (&dir, &path);
    update_db (db, &err);
    g_assert_no_error (err);
    g_autofree gchar *destination = g_strconcat (path, ".bak", NULL);
    g_autofree gchar *alias = g_strconcat (path, ".alias", NULL);
    g_autofree gchar *fifo = g_strconcat (path, ".fifo", NULL);
    g_assert_true (g_file_set_contents (destination, "previous backup", -1, &err));

    struct rlimit original;
    g_assert_cmpint (getrlimit (RLIMIT_FSIZE, &original), ==, 0);
    struct rlimit limit = original;
    limit.rlim_cur = 8;
    struct sigaction ignore = {.sa_handler = SIG_IGN}, previous;
    g_assert_cmpint (sigaction (SIGXFSZ, &ignore, &previous), ==, 0);
    g_assert_cmpint (setrlimit (RLIMIT_FSIZE, &limit), ==, 0);
    g_autofree gchar *error = db_copy_to (path, destination);
    g_assert_cmpint (setrlimit (RLIMIT_FSIZE, &original), ==, 0);
    g_assert_cmpint (sigaction (SIGXFSZ, &previous, NULL), ==, 0);
    g_assert_nonnull (error);
    g_autofree gchar *contents = NULL;
    g_assert_true (g_file_get_contents (destination, &contents, NULL, &err));
    g_assert_cmpstr (contents, ==, "previous backup");
    assert_no_temp_files (dir);

    g_clear_pointer (&error, g_free);
    error = db_copy_to (path, path);
    g_assert_nonnull (error);
    g_assert_cmpint (link (path, alias), ==, 0);
    g_clear_pointer (&error, g_free);
    error = db_copy_to (path, alias);
    g_assert_nonnull (error);
    g_assert_cmpint (g_unlink (alias), ==, 0);
    g_assert_cmpint (symlink (path, alias), ==, 0);
    g_clear_pointer (&error, g_free);
    error = db_copy_to (path, alias);
    g_assert_nonnull (error);

    g_assert_cmpint (mkfifo (fifo, 0600), ==, 0);
    g_clear_pointer (&error, g_free);
    error = db_copy_to (fifo, destination);
    g_assert_nonnull (error);
    g_clear_pointer (&contents, g_free);
    g_assert_true (g_file_get_contents (destination, &contents, NULL, &err));
    g_assert_cmpstr (contents, ==, "previous backup");
    g_clear_pointer (&error, g_free);
    error = db_copy_to (path, destination);
    g_assert_null (error);
    struct stat dest_stat;
    g_assert_cmpint (g_stat (destination, &dest_stat), ==, 0);
    g_assert_cmpint (dest_stat.st_mode & 0777, ==, 0600);
    DatabaseData *reader = database_data_new (destination, DEFAULT_MEMLOCK_VALUE);
    reader->key = secure_strdup ("old-password");
    load_db (reader, &err);
    g_assert_no_error (err);
    g_assert_true (json_equal (db->in_memory_json_data, reader->in_memory_json_data));
    database_data_free (reader);
    g_unlink (alias);
    g_unlink (fifo);
    assert_no_temp_files (dir);
    cleanup_db_data (db, dir, path);
}

static void
test_database_moved_while_copying_backup (void)
{
    gchar *dir, *path;
    GError *err = NULL;
    DatabaseData *db = make_db_data (&dir, &path);
    update_db (db, &err);
    g_assert_no_error (err);
    db_test_set_before_publish (move_live_during_backup, path);
    g_assert_false (db_transaction (db, append_token_mutation, NULL, &err));
    db_test_set_before_publish (NULL, NULL);
    g_assert_nonnull (err);
    g_clear_error (&err);
    g_assert_false (g_file_test (path, G_FILE_TEST_EXISTS));
    g_assert_cmpuint (json_array_size (db->in_memory_json_data), ==, 1);
    g_autofree gchar *moved = g_strconcat (path, ".moved", NULL);
    g_assert_cmpint (g_rename (moved, path), ==, 0);
    assert_no_temp_files (dir);
    cleanup_db_data (db, dir, path);
}

static void
test_password_rotation_publish_failures (void)
{
    gchar *dir, *path;
    GError *err = NULL;
    DatabaseData *db = make_db_data (&dir, &path);
    update_db (db, &err);
    g_assert_no_error (err);
    g_autofree gchar *backup = g_strconcat (path, ".bak", NULL);
    g_autofree gchar *moved = g_strconcat (path, ".moved", NULL);
    g_assert_cmpint (g_mkdir (backup, 0700), ==, 0);
    g_assert_false (db_change_password (db, "changed", &err));
    g_assert_nonnull (strstr (err->message, "not changed"));
    g_clear_error (&err);
    g_assert_cmpstr (db->key, ==, "old-password");
    g_assert_cmpint (g_rmdir (backup), ==, 0);

    db_test_set_before_publish (move_live_during_backup, path);
    g_assert_false (db_change_password (db, "changed", &err));
    db_test_set_before_publish (NULL, NULL);
    g_assert_nonnull (strstr (err->message, ".bak file uses the requested new credentials"));
    g_clear_error (&err);
    g_assert_false (g_file_test (path, G_FILE_TEST_EXISTS));
    g_assert_cmpstr (db->key, ==, "old-password");

    DatabaseData *reader = database_data_new (backup, DEFAULT_MEMLOCK_VALUE);
    reader->key = secure_strdup ("changed");
    load_db (reader, &err);
    g_assert_no_error (err);
    g_assert_true (json_equal (db->in_memory_json_data, reader->in_memory_json_data));
    database_data_free (reader);
    g_assert_cmpint (g_rename (moved, path), ==, 0);
    load_db (db, &err);
    g_assert_no_error (err);
    assert_no_temp_files (dir);
    cleanup_db_data (db, dir, path);
}

/* Remove the <data home>/otpclient/locks tree, then the data home itself. */
static void
cleanup_data_home (const gchar *data_home)
{
    g_autofree gchar *locks = g_build_filename (data_home, "otpclient", "locks", NULL);
    GDir *d = g_dir_open (locks, 0, NULL);
    if (d != NULL) {
        const gchar *name;
        while ((name = g_dir_read_name (d)) != NULL) {
            g_autofree gchar *f = g_build_filename (locks, name, NULL);
            g_unlink (f);
        }
        g_dir_close (d);
    }
    g_rmdir (locks);

    g_autofree gchar *app_dir = g_build_filename (data_home, "otpclient", NULL);
    g_rmdir (app_dir);
    g_rmdir (data_home);
}

int
main (int argc, char **argv)
{
    /* Before anything reads it: lock_db falls back to a lock file under the
     * user data dir, and that should not land in whoever is running the tests. */
    GError *tmp_err = NULL;
    g_autofree gchar *data_home = g_dir_make_tmp ("otpclient-test-data-XXXXXX", &tmp_err);
    g_assert_no_error (tmp_err);
    g_setenv ("XDG_DATA_HOME", data_home, TRUE);

    g_test_init (&argc, &argv, NULL);
    gchar *init_err = init_libs (DEFAULT_MEMLOCK_VALUE);
    g_assert_null (init_err);

    g_test_add_func ("/db-transaction/encrypt-failure", test_encrypt_failure_preserves_add_edit_delete);
    g_test_add_func ("/db-transaction/atomic-write-failure", test_atomic_write_failure_preserves_add);
    g_test_add_func ("/db-transaction/direct-delete-rollback", test_update_failure_restores_direct_delete_once);
    g_test_add_func ("/db-transaction/password-change-failure", test_password_change_failure_restores_key);
    g_test_add_func ("/db-transaction/kdf-failure", test_kdf_failure_restores_params);
    g_test_add_func ("/db-transaction/kdf-backup-failure", test_kdf_change_backup_failure);
    g_test_add_func ("/db-transaction/credential-live-rename-failure", test_credential_live_rename_failure);
    g_test_add_func ("/db-transaction/fallback-lock-path-symlinked-dir", test_fallback_lock_path_follows_dir_symlinks);
    g_test_add_func ("/db-transaction/kdf-cache-tracks-parameters", test_kdf_cache_tracks_parameters);
    g_test_add_func ("/db-transaction/open-without-snapshot", test_open_without_snapshot);
    g_test_add_func ("/db-transaction/finish-staged-null-error", test_finish_staged_file_null_error);
    g_test_add_func ("/db-transaction/empty-group-removes-key", test_empty_group_removes_key);
    g_test_add_func ("/db-transaction/stale-snapshot", test_stale_snapshot_rejected);
    g_test_add_func ("/db-transaction/backup-copy-preservation", test_backup_copy_preserves_files);
    g_test_add_func ("/db-transaction/moved-during-backup", test_database_moved_while_copying_backup);
    g_test_add_func ("/db-transaction/credential-backup-failures", test_password_rotation_publish_failures);
    g_test_add_func ("/db-transaction/moved", test_moved_database_rejects_writes);
    g_test_add_func ("/db-transaction/snapshot-failure", test_snapshot_failure_restores_without_allocation);
    g_test_add_func ("/db-transaction/lock-unsupported-fallback", test_lock_unsupported_uses_fallback);
    g_test_add_func ("/db-transaction/lock-unsupported-everywhere", test_lock_unsupported_everywhere_warns_once);
    g_test_add_func ("/db-transaction/legacy-read-only", test_legacy_read_does_not_migrate);
    g_test_add_func ("/db-transaction/lock-open-failure-fallback", test_lock_open_failure_uses_fallback);
    g_test_add_func ("/db-transaction/lock-open-failure-everywhere", test_lock_open_failure_everywhere_warns_once);
    g_test_add_func ("/db-transaction/quarantine-append-failure", test_quarantine_append_failure_aborts_save);
    g_test_add_func ("/db-transaction/quarantine-updates-are-transactional", test_quarantine_updates_are_transactional);
    g_test_add_func ("/db-transaction/group-rename-remove", test_group_rename_and_remove_are_transactional);
    g_test_add_func ("/db-transaction/batch-delete-restore", test_batch_delete_restore_is_atomic);
    g_test_add_func ("/db-transaction/import-duplicate-field-order", test_import_duplicate_ignores_field_order);
    g_test_add_func ("/db-transaction/committed-digest-baseline", test_committed_digest_baseline);
    g_test_add_data_func ("/db-transaction/create/native", GINT_TO_POINTER (DB_TEST_PUBLISH_NATIVE), test_db_create);
    g_test_add_data_func ("/db-transaction/create/link", GINT_TO_POINTER (DB_TEST_PUBLISH_LINK), test_db_create);
    g_test_add_data_func ("/db-transaction/create/exclusive-create", GINT_TO_POINTER (DB_TEST_PUBLISH_EXCLUSIVE_CREATE), test_db_create);
    g_test_add_func ("/db-transaction/create/existing", test_db_create_existing);
    g_test_add_func ("/db-transaction/create/import", test_create_from_import);
    g_test_add_func ("/db-transaction/create/first-update-exclusive", test_first_update_is_exclusive);

    int ret = g_test_run ();
    cleanup_data_home (data_home);
    return ret;
}
