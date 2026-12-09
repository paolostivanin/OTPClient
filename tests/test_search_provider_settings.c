/* Use the real D-Bus handlers with fixture data and an isolated session. */
#define main search_provider_main
#include "../src/search-provider/search-provider.c"
#undef main
#include <glib/gstdio.h>

static GDBusConnection *test_bus;
static GVariant *reply;
static GError *call_error;
static gboolean done;

static void
call_done (GObject *source, GAsyncResult *result, gpointer data)
{
    (void) data;
    reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), result, &call_error);
    done = TRUE;
}

static GVariant *
call_method (gboolean kde, const gchar *method, GVariant *args)
{
    done = FALSE;
    reply = NULL;
    g_dbus_connection_call (test_bus, g_dbus_connection_get_unique_name (test_bus),
        kde ? KRUNNER_PATH : GNOME_PATH,
        kde ? "org.kde.krunner1" : "org.gnome.Shell.SearchProvider2",
        method, args, NULL, G_DBUS_CALL_FLAGS_NONE, 3000, NULL, call_done, NULL);
    while (!done) g_main_context_iteration (NULL, TRUE);
    g_assert_no_error (call_error);
    g_assert_nonnull (reply);
    return reply;
}

static void
seed_cached_entry (void)
{
    g_clear_pointer (&cached_entries, g_ptr_array_unref);
    cached_entries = g_ptr_array_new_with_free_func ((GDestroyNotify) otp_search_entry_free);
    OtpSearchEntry *entry = g_new0 (OtpSearchEntry, 1);
    entry->id = g_strdup ("0:0");
    entry->label = g_strdup ("alice");
    entry->issuer = g_strdup ("Example");
    entry->db_name = g_strdup ("Work");
    entry->label_fold = g_strdup ("alice");
    entry->issuer_fold = g_strdup ("example");
    entry->db_path = g_strdup ("/synthetic-test.enc");
    g_ptr_array_add (cached_entries, entry);
    cached_at = time (NULL);
}

static void
assert_result_count (gboolean kde, const gchar *query, guint expected)
{
    g_auto (GStrv) terms = g_strsplit (query, " ", -1);
    g_autoptr (GVariant) result = call_method (kde, kde ? "Match" : "GetInitialResultSet",
        kde ? g_variant_new ("(s)", query) : g_variant_new ("(^as)", terms));
    g_autoptr (GVariant) matches = g_variant_get_child_value (result, 0);
    g_assert_cmpuint (g_variant_n_children (matches), ==, expected);
}

static void
test_live_settings (void)
{
    g_settings_set_boolean (provider_settings, "secret-service", TRUE);
    g_settings_set_boolean (provider_settings, "search-provider-enabled", TRUE);
    g_settings_set_string (provider_settings, "search-provider-keyword", "otp");
    seed_cached_entry ();
    const gchar *terms[] = { "otp", "alice", NULL };
    g_autoptr (GVariant) search = call_method (FALSE, "GetInitialResultSet", g_variant_new ("(^as)", terms));
    g_auto (GStrv) ids = NULL;
    g_variant_get (search, "(^as)", &ids);
    g_assert_cmpuint (g_strv_length (ids), ==, 1);
    g_autoptr (GVariant) meta = call_method (FALSE, "GetResultMetas", g_variant_new ("(^as)", ids));
    g_autoptr (GVariant) records = g_variant_get_child_value (meta, 0);
    g_assert_cmpuint (g_variant_n_children (records), ==, 1);
    g_autoptr (GVariant) record = g_variant_get_child_value (records, 0);
    const gchar *description = NULL;
    g_assert_true (g_variant_lookup (record, "description", "&s", &description));
    g_assert_cmpstr (description, ==, "Work - Example");
    assert_result_count (TRUE, "otp alice", 1);
    g_assert_cmpuint (g_hash_table_size (g_activation_caps), ==, 2);

    DatabaseData *db = database_data_new ("/synthetic-test.enc", DEFAULT_MEMLOCK_VALUE);
    db->has_cached_key = TRUE;
    db->cached_key = gcry_calloc_secure (1, sizeof *db->cached_key);
    kdf_cache_capture_from_db_data (db, db->db_path);
    g_assert_true (gcry_is_secure (g_hash_table_lookup (g_kdf_cache, db->db_path)));
    database_data_free (db);
    guint64 before = delivery_generation;
    g_settings_set_boolean (provider_settings, "search-provider-enabled", FALSE);
    g_assert_cmpuint (delivery_generation, >, before);
    g_assert_null (cached_entries);
    g_assert_true (g_kdf_cache == NULL || g_hash_table_size (g_kdf_cache) == 0);
    g_assert_true (g_activation_caps == NULL || g_hash_table_size (g_activation_caps) == 0);
    assert_result_count (FALSE, "otp alice", 0);
    assert_result_count (TRUE, "otp alice", 0);
    g_autoptr (GVariant) ignored = call_method (TRUE, "Run", g_variant_new ("(ss)", "old-id", ""));

    g_settings_set_boolean (provider_settings, "search-provider-enabled", TRUE);
    seed_cached_entry ();
    assert_result_count (FALSE, "otp alice", 1);
    g_settings_set_string (provider_settings, "search-provider-keyword", "codes");
    seed_cached_entry ();
    assert_result_count (FALSE, "otp alice", 0);
    assert_result_count (FALSE, "codes alice", 1);
    g_settings_set_boolean (provider_settings, "secret-service", FALSE);
    assert_result_count (FALSE, "codes alice", 0);
    g_assert_null (cached_entries);
}

static void
test_revoked_reload (gconstpointer key_data)
{
    const gchar *key = key_data;
    g_settings_set_boolean (provider_settings, "secret-service", TRUE);
    g_settings_set_boolean (provider_settings, "search-provider-enabled", TRUE);
    g_settings_set_string (provider_settings, "search-provider-keyword", "otp");
    g_autoptr (GError) err = NULL;
    g_autofree gchar *dir = g_dir_make_tmp ("otpclient-reload-XXXXXX", &err);
    g_assert_no_error (err);
    g_autofree gchar *path = g_build_filename (dir, "test.enc", NULL);
    global_max_file_size = DEFAULT_MEMLOCK_VALUE;
    DatabaseData *db = database_data_new (path, global_max_file_size);
    db->key = secure_strdup ("fixture");
    db->argon2id_iter = ARGON2ID_MIN_ITER;
    db->argon2id_memcost = ARGON2ID_MIN_MC;
    db->argon2id_parallelism = ARGON2ID_MIN_PARAL;
    db->in_memory_json_data = json_array ();
    json_t *token = build_json_obj ("TOTP", NULL, "Example", "JBSWY3DPEHPK3PXP",
                                    6, "SHA1", 30, 0, NULL);
    json_object_del (token, "label");
    json_array_append_new (db->in_memory_json_data, token);
    update_db (db, &err);
    g_assert_no_error (err);
    g_autoptr (GPtrArray) warm = g_ptr_array_new_with_free_func ((GDestroyNotify) otp_search_entry_free);
    load_entries_from_db (warm, path, NULL, 0, "fixture");
    g_assert_cmpuint (warm->len, ==, 1);
    OtpSearchEntry *entry = g_ptr_array_index (warm, 0);
    g_assert_cmpstr (entry->label, ==, "Example");
    g_assert_cmpstr (entry->db_name, ==, "test.enc");
    g_assert_true (token_obj_matches_identity (token, entry->token_identity));
    g_assert_true (g_hash_table_contains (g_kdf_cache, path));
    database_data_free (db);

    EntriesReload *old = g_new0 (EntriesReload, 1);
    old->entries = g_ptr_array_new_with_free_func ((GDestroyNotify) otp_search_entry_free);
    old->generation = delivery_generation;
    old->total = 1;
    old->cur_path = path;
    entries_reload = old;
    entries_reload_arm_keyring_guard (old);
    g_autoptr (GCancellable) guard = g_object_ref (old->keyring_cancellable);

    /* A completed keyring call can deliver its password even after cancellation. */
    g_autoptr (GTask) lookup = g_task_new (NULL, NULL, NULL, NULL);
    SecretValue *secret = secret_value_new ("fixture", -1, "text/plain");
    g_task_return_pointer (lookup, secret_value_unref_to_password (secret, NULL),
                           (GDestroyNotify) secret_password_free);
    if (g_str_equal (key, "db-list"))
        g_settings_set_value (provider_settings, key, g_variant_new_parsed ("[('Other', '/other.enc')]"));
    else if (g_str_equal (key, "db-path"))
        g_settings_set_string (provider_settings, key, "/other.enc");
    else
        g_settings_set_boolean (provider_settings, key, FALSE);
    g_assert_true (g_cancellable_is_cancelled (guard));
    g_assert_null (entries_reload);
    g_assert_cmpuint (delivery_generation, >, old->generation);

    EntriesReload next = { 0 };
    entries_reload = &next;
    on_reload_password (NULL, G_ASYNC_RESULT (lookup), old);
    g_assert_true (entries_reload == &next);
    g_assert_null (cached_entries);
    g_assert_true (g_kdf_cache == NULL || g_hash_table_size (g_kdf_cache) == 0);
    entries_reload = NULL;
    g_settings_reset (provider_settings, key);
    g_autofree gchar *lock = g_strconcat (path, ".lock", NULL);
    g_unlink (lock);
    g_assert_cmpint (g_unlink (path), ==, 0);
    g_assert_cmpint (g_rmdir (dir), ==, 0);
}

static json_t *
make_token (const gchar *label,
            const gchar *issuer,
            const gchar *secret)
{
    return build_json_obj ("TOTP", label, issuer, secret, 6, "SHA1", 30, 0, NULL);
}

/* issuer+label alone is not unique: two different secrets may share a name.
 * The identity must distinguish them so selecting the second cannot return the
 * first token's OTP. */
static void
test_token_identity_unambiguous (void)
{
    json_t *root = json_array ();
    json_array_append_new (root, make_token ("alice", "Example", "JBSWY3DPEHPK3PXP"));
    json_array_append_new (root, make_token ("alice", "Example", "KRSXG5CTMVRXEZLU"));

    json_t *a = json_array_get (root, 0);
    json_t *b = json_array_get (root, 1);
    g_autofree gchar *ida = token_identity_from_obj (a);
    g_autofree gchar *idb = token_identity_from_obj (b);
    g_assert_nonnull (ida);
    g_assert_nonnull (idb);
    g_assert_cmpstr (ida, !=, idb);
    g_assert_true (token_obj_matches_identity (a, ida));
    g_assert_true (token_obj_matches_identity (b, idb));
    g_assert_false (token_obj_matches_identity (a, idb));
    g_assert_false (token_obj_matches_identity (b, ida));

    g_autofree gchar *failure = NULL;
    /* Selecting the second token (index 1) resolves to the second, not the
     * first, even though both share issuer+label. */
    g_assert_true (find_token_by_identity (root, idb, 1, &failure) == b);
    g_assert_null (failure);
    /* A stale index that now points at the first token must not win: the scan
     * still finds the second by its unambiguous identity. */
    g_assert_true (find_token_by_identity (root, idb, 0, &failure) == b);
    g_assert_null (failure);

    json_decref (root);
}

/* Two tokens with the same identity (a hash collision, or literally identical
 * entries) must be rejected when the preferred index no longer disambiguates
 * them - returning an arbitrary one could deliver the wrong OTP. */
static void
test_token_identity_ambiguous_rejected (void)
{
    json_t *root = json_array ();
    json_array_append_new (root, make_token ("alice", "Example", "JBSWY3DPEHPK3PXP"));
    json_array_append_new (root, make_token ("alice", "Example", "JBSWY3DPEHPK3PXP"));

    g_autofree gchar *id = token_identity_from_obj (json_array_get (root, 0));
    g_autofree gchar *failure = NULL;
    /* Index out of range forces the scan, which matches both entries. */
    g_assert_null (find_token_by_identity (root, id, 99, &failure));
    g_assert_nonnull (failure);

    json_decref (root);
}

static OtpSearchEntry *
make_alice_entry (void)
{
    OtpSearchEntry *entry = g_new0 (OtpSearchEntry, 1);
    entry->id = g_strdup ("0:0");
    entry->label = g_strdup ("alice");
    entry->issuer = g_strdup ("Example");
    entry->db_name = g_strdup ("Work");
    entry->label_fold = g_strdup ("alice");
    entry->issuer_fold = g_strdup ("example");
    entry->db_path = g_strdup ("/synthetic-test.enc");
    return entry;
}

/* Park a query on an in-flight reload that already holds a matching entry,
 * optionally change the configured databases while it waits, then let the
 * reload finish. Returns the number of results the frontend received. */
static guint
parked_query_results (gboolean kde, gboolean revoke)
{
    g_clear_pointer (&cached_entries, g_ptr_array_unref);
    cached_at = 0;
    EntriesReload *reload = g_new0 (EntriesReload, 1);
    reload->entries = g_ptr_array_new_with_free_func ((GDestroyNotify) otp_search_entry_free);
    g_ptr_array_add (reload->entries, make_alice_entry ());
    reload->generation = delivery_generation;
    reload->total = 1;
    reload->cur_path = "/synthetic-test.enc";
    entries_reload = reload;
    entries_reload_arm_keyring_guard (reload);

    done = FALSE;
    reply = NULL;
    const gchar *query = "otp alice";
    g_auto (GStrv) terms = g_strsplit (query, " ", -1);
    g_dbus_connection_call (test_bus, g_dbus_connection_get_unique_name (test_bus),
        kde ? KRUNNER_PATH : GNOME_PATH,
        kde ? "org.kde.krunner1" : "org.gnome.Shell.SearchProvider2",
        kde ? "Match" : "GetInitialResultSet",
        kde ? g_variant_new ("(s)", query) : g_variant_new ("(^as)", terms),
        NULL, G_DBUS_CALL_FLAGS_NONE, 3000, NULL, call_done, NULL);
    while (reload->waiters == NULL)
        g_main_context_iteration (NULL, TRUE);
    g_assert_false (done);

    if (revoke) {
        g_settings_set_value (provider_settings, "db-list",
                              g_variant_new_parsed ("[('Other', '/other.enc')]"));
        g_assert_null (entries_reload);
    }
    /* What the keyring callback does once the last database is through. */
    entries_reload_complete (reload);
    while (!done)
        g_main_context_iteration (NULL, TRUE);
    g_assert_no_error (call_error);
    g_autoptr (GVariant) matches = g_variant_get_child_value (reply, 0);
    guint n = (guint) g_variant_n_children (matches);
    g_clear_pointer (&reply, g_variant_unref);
    if (revoke) {
        g_assert_null (cached_entries);
        g_settings_reset (provider_settings, "db-list");
    }
    return n;
}

/* A query parked while a reload waits on the keyring must not be answered
 * with results built for a configuration that changed meanwhile. */
static void
test_parked_query_revoked (gconstpointer data)
{
    gboolean kde = GPOINTER_TO_INT (data);
    g_settings_set_boolean (provider_settings, "secret-service", TRUE);
    g_settings_set_boolean (provider_settings, "search-provider-enabled", TRUE);
    g_settings_set_string (provider_settings, "search-provider-keyword", "otp");

    g_assert_cmpuint (parked_query_results (kde, FALSE), ==, 1);
    g_assert_cmpuint (parked_query_results (kde, TRUE), ==, 0);
    g_clear_pointer (&cached_entries, g_ptr_array_unref);
    activation_capabilities_clear ();
}

/* A change notification that leaves the value as it was (the GUI rewrites
 * db-list while it fills its sidebar) keeps the caches. */
static void
test_unchanged_setting_keeps_cache (void)
{
    g_settings_set_boolean (provider_settings, "secret-service", TRUE);
    g_settings_set_boolean (provider_settings, "search-provider-enabled", TRUE);
    seed_cached_entry ();
    DatabaseData *db = database_data_new ("/synthetic-test.enc", DEFAULT_MEMLOCK_VALUE);
    db->has_cached_key = TRUE;
    db->cached_key = gcry_calloc_secure (1, sizeof *db->cached_key);
    kdf_cache_capture_from_db_data (db, db->db_path);
    database_data_free (db);

    guint64 before = delivery_generation;
    g_autoptr (GVariant) list = g_settings_get_value (provider_settings, "db-list");
    g_settings_set_value (provider_settings, "db-list", list);
    on_provider_settings_changed (provider_settings, "db-list", NULL);
    g_assert_cmpuint (delivery_generation, ==, before);
    g_assert_nonnull (cached_entries);
    g_assert_cmpuint (g_hash_table_size (g_kdf_cache), ==, 1);

    g_settings_set_value (provider_settings, "db-list",
                          g_variant_new_parsed ("[('Other', '/other.enc')]"));
    g_assert_cmpuint (delivery_generation, >, before);
    g_assert_null (cached_entries);
    g_assert_true (g_kdf_cache == NULL || g_hash_table_size (g_kdf_cache) == 0);
    g_settings_reset (provider_settings, "db-list");
}

int
main (int argc, char **argv)
{
    g_test_init (&argc, &argv, NULL);
    g_assert_null (init_libs (DEFAULT_MEMLOCK_VALUE));
    GError *err = NULL;
    test_bus = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, &err);
    g_assert_no_error (err);
    watch_provider_settings ();
    GDBusNodeInfo *gnome = g_dbus_node_info_new_for_xml (gnome_introspection_xml, &err);
    g_assert_no_error (err);
    GDBusNodeInfo *kde = g_dbus_node_info_new_for_xml (krunner_introspection_xml, &err);
    g_assert_no_error (err);
    guint gn = g_dbus_connection_register_object (test_bus, GNOME_PATH, gnome->interfaces[0], &g_vtable, NULL, NULL, &err);
    g_assert_no_error (err);
    guint kn = g_dbus_connection_register_object (test_bus, KRUNNER_PATH, kde->interfaces[0], &k_vtable, NULL, NULL, &err);
    g_assert_no_error (err);
    g_test_add_func ("/search-provider/live-settings", test_live_settings);
    g_test_add_data_func ("/search-provider/reload/disable", "search-provider-enabled", test_revoked_reload);
    g_test_add_data_func ("/search-provider/reload/db-list", "db-list", test_revoked_reload);
    g_test_add_data_func ("/search-provider/reload/db-path", "db-path", test_revoked_reload);
    g_test_add_func ("/search-provider/token-identity", test_token_identity_unambiguous);
    g_test_add_func ("/search-provider/token-identity-ambiguous", test_token_identity_ambiguous_rejected);
    g_test_add_data_func ("/search-provider/parked-query/gnome", GINT_TO_POINTER (FALSE), test_parked_query_revoked);
    g_test_add_data_func ("/search-provider/parked-query/krunner", GINT_TO_POINTER (TRUE), test_parked_query_revoked);
    g_test_add_func ("/search-provider/unchanged-setting-keeps-cache", test_unchanged_setting_keeps_cache);
    int result = g_test_run ();
    g_dbus_connection_unregister_object (test_bus, gn);
    g_dbus_connection_unregister_object (test_bus, kn);
    g_dbus_node_info_unref (gnome);
    g_dbus_node_info_unref (kde);
    g_clear_object (&provider_settings);
    g_clear_object (&test_bus);
    g_free (g_keyword);
    g_free (g_keyword_fold);
    activation_capabilities_clear ();
    kdf_cache_clear ();
    return result;
}
