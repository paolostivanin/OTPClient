#define _GNU_SOURCE
#include <glib.h>
#include <glib/gstdio.h>
#include <glib-unix.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <termios.h>
#include <signal.h>
#include <unistd.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include "review-fixture.h"
#include "import-export.h"
#include "get-providers-data.h"
#include "parse-uri.h"
#include "gsettings-common.h"

static void
test_hotp_transaction (void)
{
    ReviewFixture fixture;
    review_fixture_init (&fixture);
    gsize index = 0;
    GError *err = NULL;
    g_autoptr (GPtrArray) result = db_generate_hotp (fixture.db, &index, 1, &err);
    g_assert_no_error (err);
    g_assert_cmpstr (((DbHotpResult *) result->pdata[0])->code, ==, "755224");
    g_assert_cmpuint (((DbHotpResult *) result->pdata[0])->next_counter, ==, 1);

    db_test_set_fail_atomic_write (TRUE);
    g_assert_null (db_generate_hotp (fixture.db, &index, 1, &err));
    g_assert_nonnull (err);
    g_clear_error (&err);
    db_test_set_fail_atomic_write (FALSE);
    g_assert_cmpint (json_integer_value (json_object_get (json_array_get (fixture.db->in_memory_json_data, 0), "counter")), ==, 1);

    DatabaseData *other = database_data_new (fixture.path, DEFAULT_MEMLOCK_VALUE);
    other->key = secure_strdup ("test-password");
    load_db (other, &err);
    g_assert_no_error (err);
    g_clear_pointer (&result, g_ptr_array_unref);
    result = db_generate_hotp (other, &index, 1, &err);
    g_assert_no_error (err);
    g_assert_cmpstr (((DbHotpResult *) result->pdata[0])->code, ==, "287082");
    g_assert_null (db_generate_hotp (fixture.db, &index, 1, &err));
    g_assert_nonnull (err);
    g_clear_error (&err);
    database_data_free (other);
    review_fixture_clear (&fixture);
}

static void
test_exports (void)
{
    ReviewFixture fixture;
    review_fixture_init (&fixture);
    gchar *(*exporters[]) (const gchar *, const gchar *, json_t *) = {export_aegis, export_authpro, export_twofas};
    const gchar *types[] = {AEGIS_ENC_ACTION_NAME, AUTHPRO_ENC_ACTION_NAME, TWOFAS_ENC_ACTION_NAME};
    const gchar *names[] = {"aegis", "authpro", "twofas"};
    for (guint i = 0; i < G_N_ELEMENTS (exporters); i++) {
        g_autofree gchar *path = g_strdup_printf ("%s/export-%u", fixture.dir, i);
        g_autofree gchar *error = exporters[i] (path, "", fixture.db->in_memory_json_data);
        g_assert_nonnull (error);
        g_assert_false (g_file_test (path, G_FILE_TEST_EXISTS));
        g_clear_pointer (&error, g_free);
        error = exporters[i] (path, "export-password", fixture.db->in_memory_json_data);
        g_assert_null (error);
        GError *err = NULL;
        GSList *tokens = get_data_from_provider (types[i], path, "export-password", DEFAULT_MEMLOCK_VALUE, 0, &err);
        g_assert_no_error (err);
        g_assert_cmpuint (g_slist_length (tokens), ==, 1);
        g_assert_cmpstr (((otp_t *) tokens->data)->secret, ==, REVIEW_SECRET);
        free_otps_gslist (tokens);

        g_autofree gchar *legacy = g_strdup_printf ("%s/fixtures/empty-password-%s", REVIEW_TEST_SOURCE, names[i]);
        tokens = get_data_from_provider (types[i], legacy, "", DEFAULT_MEMLOCK_VALUE, 0, &err);
        g_assert_no_error (err);
        g_assert_cmpuint (g_slist_length (tokens), ==, 1);
        g_assert_cmpstr (((otp_t *) tokens->data)->secret, ==, REVIEW_SECRET);
        free_otps_gslist (tokens);
    }
    review_fixture_clear (&fixture);
}

static void
test_export_short_write (void)
{
    g_autoptr (GError) err = NULL;
    g_autofree gchar *dir = g_dir_make_tmp ("otpclient-short-write-XXXXXX", &err);
    g_assert_no_error (err);
    g_autofree gchar *path = g_build_filename (dir, "export", NULL);
    const gchar *original = "previous export";
    g_assert_true (g_file_set_contents (path, original, -1, &err));
    g_assert_no_error (err);
    json_t *tokens = json_array ();
    json_array_append_new (tokens, build_json_obj ("TOTP", "alice", "Example", REVIEW_SECRET,
                                                   6, "SHA1", 30, 0, NULL));

    /* Each staged file accepts its first bytes, then write() returns EFBIG. */
    struct rlimit original_limit;
    g_assert_cmpint (getrlimit (RLIMIT_FSIZE, &original_limit), ==, 0);
    struct rlimit limit = original_limit;
    limit.rlim_cur = 8;
    struct sigaction previous, ignore = { .sa_handler = SIG_IGN };
    sigemptyset (&ignore.sa_mask);
    g_assert_cmpint (sigaction (SIGXFSZ, &ignore, &previous), ==, 0);
    g_assert_cmpint (setrlimit (RLIMIT_FSIZE, &limit), ==, 0);
    g_autofree gchar *aegis = export_aegis (path, "fixture", tokens);
    g_autofree gchar *authpro = export_authpro (path, "fixture", tokens);
    g_autofree gchar *twofas = export_twofas (path, "fixture", tokens);
    g_autofree gchar *freeotp = export_freeotpplus (path, tokens);
    g_assert_cmpint (setrlimit (RLIMIT_FSIZE, &original_limit), ==, 0);
    g_assert_cmpint (sigaction (SIGXFSZ, &previous, NULL), ==, 0);
    json_decref (tokens);
    g_assert_nonnull (aegis);
    g_assert_nonnull (authpro);
    g_assert_nonnull (twofas);
    g_assert_nonnull (freeotp);
    g_autofree gchar *after = NULL;
    gsize length = 0;
    g_assert_true (g_file_get_contents (path, &after, &length, &err));
    g_assert_no_error (err);
    g_assert_cmpuint (length, ==, strlen (original));
    g_assert_cmpstr (after, ==, original);
    g_assert_cmpint (g_unlink (path), ==, 0);
    g_assert_cmpint (g_rmdir (dir), ==, 0);
}

static void
test_hotp_batch (void)
{
    ReviewFixture fixture;
    review_fixture_init (&fixture);
    json_array_append_new (fixture.db->in_memory_json_data,
        build_json_obj ("HOTP", "bob", "Example", REVIEW_SECRET, 6, "SHA1", 30, 1, NULL));
    GError *err = NULL;
    update_db (fixture.db, &err);
    g_assert_no_error (err);
    const gsize indices[] = {0, 1};
    db_test_set_fail_atomic_write (TRUE);
    g_assert_null (db_generate_hotp (fixture.db, indices, 2, &err));
    g_assert_nonnull (err);
    g_clear_error (&err);
    db_test_set_fail_atomic_write (FALSE);
    for (gsize i = 0; i < 2; i++)
        g_assert_cmpint (json_integer_value (json_object_get (
            json_array_get (fixture.db->in_memory_json_data, i), "counter")), ==, i);
    g_autoptr (GPtrArray) results = db_generate_hotp (fixture.db, indices, 2, &err);
    g_assert_no_error (err);
    g_assert_cmpuint (results->len, ==, 2);
    g_assert_cmpstr (((DbHotpResult *) results->pdata[0])->code, ==, "755224");
    g_assert_cmpstr (((DbHotpResult *) results->pdata[1])->code, ==, "287082");
    load_db (fixture.db, &err);
    g_assert_no_error (err);
    for (gsize i = 0; i < 2; i++)
        g_assert_cmpint (json_integer_value (json_object_get (
            json_array_get (fixture.db->in_memory_json_data, i), "counter")), ==, i + 1);
    review_fixture_clear (&fixture);
}

static void
test_provider_diagnostics (void)
{
    ReviewFixture fixture;
    review_fixture_init (&fixture);
    gchar *(*exporters[]) (const gchar *, const gchar *, json_t *) = {export_aegis, export_authpro, export_twofas};
    const gchar *types[] = {AEGIS_PLAIN_ACTION_NAME, AUTHPRO_PLAIN_ACTION_NAME, TWOFAS_PLAIN_ACTION_NAME};
    for (guint i = 0; i < G_N_ELEMENTS (exporters); i++) {
        g_autofree gchar *path = g_strdup_printf ("%s/mixed-%u", fixture.dir, i);
        g_autofree gchar *export_error = exporters[i] (path, NULL, fixture.db->in_memory_json_data);
        g_assert_null (export_error);
        json_t *root = json_load_file (path, 0, NULL);
        g_assert_nonnull (root);
        json_t *entries = i == 0 ? json_object_get (json_object_get (root, "db"), "entries")
                         : json_object_get (root, i == 1 ? "Authenticators" : "services");
        g_assert_true (json_is_array (entries));
        json_t *invalid = json_deep_copy (json_array_get (entries, 0));
        json_t *fields = i == 0 ? json_object_get (invalid, "info") : invalid;
        json_object_set_new (fields, i == 1 ? "Secret" : "secret", json_string ("NOT-BASE32"));
        json_array_append_new (entries, invalid);
        g_assert_cmpint (json_dump_file (root, path, 0), ==, 0);
        json_decref (root);
        g_autoptr (OtpImportDiagnostics) diagnostics = otp_import_diagnostics_new ();
        GError *err = NULL;
        GSList *tokens = get_data_from_provider_full (types[i], path, NULL,
            DEFAULT_MEMLOCK_VALUE, 0, diagnostics, &err);
        g_assert_no_error (err);
        g_assert_cmpuint (g_slist_length (tokens), ==, 1);
        g_assert_cmpuint (diagnostics->skipped_invalid, ==, 1);
        g_autofree gchar *details = otp_import_diagnostics_format (diagnostics);
        g_assert_nonnull (strstr (details, "Entry 2:"));
        g_assert_null (strstr (details, "NOT-BASE32"));
        free_otps_gslist (tokens);
    }
    review_fixture_clear (&fixture);
}

static void
test_import_diagnostics (void)
{
    g_autoptr (OtpImportDiagnostics) diagnostics = otp_import_diagnostics_new ();
    GSList *tokens = NULL;
    set_otps_from_uris_full ("otpauth://totp/valid?secret=JBSWY3DPEHPK3PXP\n"
                             "otpauth://totp/invalid?secret=NOT-BASE32\n", &tokens, diagnostics);
    g_assert_cmpuint (g_slist_length (tokens), ==, 1);
    g_assert_cmpuint (diagnostics->skipped_invalid, ==, 1);
    g_autofree gchar *details = otp_import_diagnostics_format (diagnostics);
    g_assert_nonnull (strstr (details, "Entry 2:"));
    g_assert_null (strstr (details, "NOT-BASE32"));
    free_otps_gslist (tokens);
}

static void
test_backup_history (void)
{
    g_autoptr (GSettings) settings = gsettings_common_get_settings ();
    /* No history at all reads as no backup, rather than as a backup at the
     * epoch. The old global last-export-time is gone from the schema, so there
     * is nothing left that could be mistaken for this database's history. */
    g_assert_cmpint (gsettings_common_get_database_time (settings, OTPCLIENT_BACKUP_TIMES, "/tmp/a"), ==, 0);
    gsettings_common_set_database_time (settings, OTPCLIENT_BACKUP_TIMES, "/tmp/./a", 100);
    gsettings_common_set_database_time (settings, OTPCLIENT_BACKUP_SNOOZES, "/tmp/a", 200);
    g_assert_cmpint (gsettings_common_get_database_time (settings, OTPCLIENT_BACKUP_TIMES, "/tmp/a"), ==, 100);
    g_assert_cmpint (gsettings_common_get_database_time (settings, OTPCLIENT_BACKUP_TIMES, "/tmp/b"), ==, 0);
    g_assert_cmpint (gsettings_common_get_database_time (settings, OTPCLIENT_BACKUP_SNOOZES, "/tmp/b"), ==, 0);
    gsettings_common_relocate_backup_history ("/tmp/a", "/tmp/b");
    g_assert_cmpint (gsettings_common_get_database_time (settings, OTPCLIENT_BACKUP_TIMES, "/tmp/a"), ==, 0);
    g_assert_cmpint (gsettings_common_get_database_time (settings, OTPCLIENT_BACKUP_TIMES, "/tmp/b"), ==, 100);
    g_assert_cmpint (gsettings_common_get_database_time (settings, OTPCLIENT_BACKUP_SNOOZES, "/tmp/b"), ==, 200);
}

#ifdef REVIEW_CLI_PATH
static void
test_cli_output_and_import (void)
{
    ReviewFixture fixture;
    review_fixture_init (&fixture);
    gchar *err = NULL;
    const gchar *json_args[] = {"--show", "--account", "alice", "--output=json", NULL};
    g_autofree gchar *out = review_cli (&fixture, json_args, TRUE, &err);
    g_assert_cmpstr (err, ==, "");
    g_clear_pointer (&err, g_free);
    json_t *rows = json_loads (out, 0, NULL);
    g_assert_nonnull (rows);
    g_assert_cmpstr (json_string_value (json_object_get (json_array_get (rows, 0), "current")), ==, "755224");
    json_decref (rows);
    g_clear_pointer (&out, g_free);
    const gchar *csv_args[] = {"--show", "--account", "alice", "--output=csv", NULL};
    out = review_cli (&fixture, csv_args, TRUE, &err);
    g_assert_cmpstr (err, ==, "");
    g_clear_pointer (&err, g_free);
    g_assert_cmpstr (out, ==, "type,account,issuer,current,validity_seconds,counter,next,group\nHOTP,alice,Example,287082,,2,,\n");
    g_clear_pointer (&out, g_free);
    g_autofree gchar *input = g_build_filename (fixture.dir, "import.txt", NULL);
    g_file_set_contents (input, "otpauth://totp/bob?secret=JBSWY3DPEHPK3PXP\notpauth://totp/bad?secret=NOT-BASE32\n", -1, NULL);
    const gchar *import_args[] = {"--import", "--type", "freeotpplus_plain", "--file", input, NULL};
    out = review_cli (&fixture, import_args, TRUE, &err);
    g_assert_nonnull (strstr (out, "Added: 1, duplicates: 0, invalid: 1"));
    g_assert_nonnull (strstr (err, "Entry 2:"));
    g_clear_pointer (&err, g_free);
    g_clear_pointer (&out, g_free);
    g_file_set_contents (input, "otpauth://totp/bad?secret=NOT-BASE32\n", -1, NULL);
    out = review_cli (&fixture, import_args, FALSE, &err);
    g_assert_nonnull (strstr (err, "Entry 1:"));
    g_clear_pointer (&err, g_free);
    g_clear_pointer (&out, g_free);
    g_autofree gchar *new_path = g_build_filename (fixture.dir, "new.enc", NULL);
    ReviewFixture new_db = fixture;
    new_db.path = new_path;
    out = review_cli (&new_db, import_args, FALSE, &err);
    g_assert_false (g_file_test (new_path, G_FILE_TEST_EXISTS));
    g_assert_nonnull (strstr (err, "Entry 1:"));
    g_free (err);
    review_fixture_clear (&fixture);
}

/* --import onto a missing database creates it. Input that is not a terminal,
 * here --password-file, is read once without the confirmation prompt, and a
 * weak password only warns: scripts keep working. */
static void
test_cli_create_database (void)
{
    ReviewFixture fixture;
    review_fixture_init (&fixture);
    g_autofree gchar *input = g_build_filename (fixture.dir, "import.txt", NULL);
    g_assert_true (g_file_set_contents (input, "otpauth://totp/bob?secret=JBSWY3DPEHPK3PXP\n", -1, NULL));
    g_autofree gchar *created = g_build_filename (fixture.dir, "created.enc", NULL);
    const gchar *args[] = {
        REVIEW_CLI_PATH, "--database", created, "--password-file", fixture.password_path,
        "--import", "--type", "freeotpplus_plain", "--file", input, NULL
    };
    g_autofree gchar *out = NULL;
    g_autofree gchar *err_out = NULL;
    gint status;
    GError *err = NULL;
    g_assert_true (g_spawn_sync (NULL, (gchar **) args, NULL, 0, NULL, NULL,
                                 &out, &err_out, &status, &err));
    g_assert_no_error (err);
    if (!g_spawn_check_wait_status (status, NULL))
        g_test_message ("CLI status %d, stderr: %s, stdout: %s", status, err_out, out);
    g_assert_true (g_spawn_check_wait_status (status, NULL));
    g_assert_nonnull (strstr (out, "created successfully"));
    /* "test-password" is two dictionary words. */
    g_assert_nonnull (strstr (err_out, "this password is very weak"));
    g_assert_nonnull (strstr (err_out, "Tip: "));

    DatabaseData *reader = database_data_new (created, DEFAULT_MEMLOCK_VALUE);
    reader->key = secure_strdup ("test-password");
    load_db (reader, &err);
    g_assert_no_error (err);
    g_assert_cmpuint (json_array_size (reader->in_memory_json_data), ==, 1);
    database_data_free (reader);
    review_fixture_clear (&fixture);
}

static void
test_cli_group_selection (void)
{
    ReviewFixture fixture;
    review_fixture_init (&fixture);
    json_array_append_new (fixture.db->in_memory_json_data,
        build_json_obj ("HOTP", "alice", "Example", REVIEW_SECRET, 6, "SHA1", 30, 7, "Work"));
    GError *error = NULL;
    update_db (fixture.db, &error);
    g_assert_no_error (error);

    gchar *err = NULL;
    const gchar *args[] = {"--show", "--issuer", "example", "--account", "ALICE",
                           "--group", "work", "--output=json", NULL};
    g_autofree gchar *out = review_cli (&fixture, args, TRUE, &err);
    g_assert_cmpstr (err, ==, "");
    g_clear_pointer (&err, g_free);
    json_auto_t *rows = json_loads (out, 0, NULL);
    g_assert_cmpuint (json_array_size (rows), ==, 1);
    json_t *row = json_array_get (rows, 0);
    g_assert_cmpstr (json_string_value (json_object_get (row, "group")), ==, "Work");
    g_assert_cmpint (json_integer_value (json_object_get (row, "counter")), ==, 8);

    const gchar *table_args[] = {"--show", "--issuer", "Example", "--group", "Work", NULL};
    g_autofree gchar *table = review_cli (&fixture, table_args, TRUE, &err);
    g_assert_cmpstr (err, ==, "");
    g_assert_nonnull (strstr (table, "\nGroup: Work\n"));
    g_clear_pointer (&err, g_free);

    const gchar *csv_args[] = {"--show", "--issuer", "Example", "--group", "Work", "--output=csv", NULL};
    g_autofree gchar *csv = review_cli (&fixture, csv_args, TRUE, &err);
    g_assert_cmpstr (err, ==, "");
    g_assert_true (g_str_has_prefix (csv, "type,account,issuer,current,validity_seconds,counter,next,group\n"));
    g_assert_true (g_str_has_suffix (csv, ",10,,Work\n"));
    g_free (err);

    DatabaseData *reader = database_data_new (fixture.path, DEFAULT_MEMLOCK_VALUE);
    reader->key = secure_strdup ("test-password");
    load_db (reader, &error);
    g_assert_no_error (error);
    for (guint i = 0; i < 2; i++) {
        json_t *token = json_array_get (reader->in_memory_json_data, i);
        g_assert_cmpint (json_integer_value (json_object_get (token, "counter")), ==, i == 0 ? 0 : 10);
    }
    database_data_free (reader);
    review_fixture_clear (&fixture);
}

/* CSV output is often opened in a spreadsheet. A name that would read as a
 * formula there gets a leading apostrophe; other fields are unchanged. */
static void
test_cli_csv_neutralises_formulas (void)
{
    ReviewFixture fixture;
    review_fixture_init (&fixture);
    json_array_append_new (fixture.db->in_memory_json_data,
        build_json_obj ("TOTP", "=SUM(A1,A2)", "@Example", REVIEW_SECRET, 6, "SHA1", 30, 0, "+Work"));
    GError *error = NULL;
    update_db (fixture.db, &error);
    g_assert_no_error (error);

    gchar *err = NULL;
    const gchar *list_args[] = {"--list", "--output=csv", NULL};
    g_autofree gchar *list = review_cli (&fixture, list_args, TRUE, &err);
    g_assert_cmpstr (err, ==, "");
    g_clear_pointer (&err, g_free);
    g_assert_nonnull (strstr (list, "\nalice,Example,,HOTP\n"));
    g_assert_nonnull (strstr (list, "\n\"'=SUM(A1,A2)\",'@Example,'+Work,TOTP\n"));

    const gchar *show_args[] = {"--show", "--issuer=@Example", "--output=csv", NULL};
    g_autofree gchar *show = review_cli (&fixture, show_args, TRUE, &err);
    g_assert_cmpstr (err, ==, "");
    g_clear_pointer (&err, g_free);
    g_assert_true (g_str_has_prefix (show, "type,account,issuer,current,validity_seconds,counter,next,group\n"
                                           "TOTP,\"'=SUM(A1,A2)\",'@Example,"));
    g_assert_true (g_str_has_suffix (show, ",'+Work\n"));
    review_fixture_clear (&fixture);
}

/* Table output goes to a terminal, so an escape sequence planted in a token
 * name is shown as replacement characters instead of being run. JSON keeps
 * the name as stored. */
static void
test_cli_table_hides_control_characters (void)
{
    ReviewFixture fixture;
    review_fixture_init (&fixture);
    json_array_append_new (fixture.db->in_memory_json_data,
        build_json_obj ("TOTP", "carol\x1b]0;pwned\x07", "Evil\xc2\x9b" "2J", REVIEW_SECRET, 6, "SHA1", 30, 0, "\rWork"));
    GError *error = NULL;
    update_db (fixture.db, &error);
    g_assert_no_error (error);

#define REPLACEMENT "\xef\xbf\xbd"
    gchar *err = NULL;
    const gchar *list_args[] = {"--list", NULL};
    g_autofree gchar *list = review_cli (&fixture, list_args, TRUE, &err);
    g_assert_cmpstr (err, ==, "");
    g_clear_pointer (&err, g_free);
    g_assert_nonnull (strstr (list, "\ncarol" REPLACEMENT "]0;pwned" REPLACEMENT " | Evil" REPLACEMENT "2J | "
                                    REPLACEMENT "Work\n"));
    g_assert_nonnull (strstr (list, "\nalice | Example | \n"));

    const gchar *show_args[] = {"--show", "--account", "carol\x1b]0;pwned\x07", "--output=table", NULL};
    g_autofree gchar *show = review_cli (&fixture, show_args, TRUE, &err);
    g_assert_cmpstr (err, ==, "");
    g_clear_pointer (&err, g_free);
    g_assert_nonnull (strstr (show, "Group: " REPLACEMENT "Work\n"));
    for (const gchar *out = list; out != NULL; out = out == list ? show : NULL)
        for (const gchar *p = out; *p != '\0'; p++)
            g_assert_true (*p == '\n' || !g_ascii_iscntrl (*p));
#undef REPLACEMENT

    const gchar *json_args[] = {"--list", "--output=json", NULL};
    g_autofree gchar *json = review_cli (&fixture, json_args, TRUE, &err);
    g_assert_cmpstr (err, ==, "");
    g_free (err);
    json_auto_t *rows = json_loads (json, 0, NULL);
    g_assert_cmpstr (json_string_value (json_object_get (json_array_get (rows, 1), "account")), ==, "carol\x1b]0;pwned\x07");
    review_fixture_clear (&fixture);
}

/* A private keyfile backend enables Secret Service for the subprocess;
 * an explicit password file must avoid both lookup and storage. */
static void
test_cli_password_file_precedence (void)
{
    ReviewFixture fixture;
    review_fixture_init (&fixture);
    g_autofree gchar *glib_dir = g_build_filename (fixture.dir, "glib-2.0", NULL);
    g_autofree gchar *settings_dir = g_build_filename (glib_dir, "settings", NULL);
    g_autofree gchar *keyfile = g_build_filename (settings_dir, "keyfile", NULL);
    g_assert_cmpint (g_mkdir_with_parents (settings_dir, 0700), ==, 0);
    g_assert_true (g_file_set_contents (keyfile, "[com/github/paolostivanin/OTPClient]\nsecret-service=true\n", -1, NULL));
    g_autoptr (GSubprocessLauncher) launcher = g_subprocess_launcher_new (
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
    g_subprocess_launcher_setenv (launcher, "XDG_CONFIG_HOME", fixture.dir, TRUE);
    g_subprocess_launcher_setenv (launcher, "GSETTINGS_BACKEND", "keyfile", TRUE);
    g_autofree gchar *missing_bus = g_strdup_printf ("unix:path=%s/no-bus", fixture.dir);
    g_subprocess_launcher_setenv (launcher, "DBUS_SESSION_BUS_ADDRESS", missing_bus, TRUE);
    GError *err = NULL;
    g_autoptr (GSubprocess) settings = g_subprocess_launcher_spawn (launcher, &err,
        REVIEW_CLI_PATH, "--export-settings", NULL);
    g_assert_no_error (err);
    g_autofree gchar *out = NULL, *diagnostic = NULL;
    g_assert_true (g_subprocess_communicate_utf8 (settings, NULL, NULL, &out, &diagnostic, &err));
    g_assert_no_error (err);
    g_assert_true (g_subprocess_get_successful (settings));
    json_auto_t *preferences = json_loads (out, 0, NULL);
    g_assert_true (json_is_true (json_object_get (preferences, "secret-service")));
    g_clear_pointer (&out, g_free);
    g_clear_pointer (&diagnostic, g_free);

    g_autoptr (GSubprocess) child = g_subprocess_launcher_spawn (launcher, &err,
        REVIEW_CLI_PATH, "--database", fixture.path, "--password-file", fixture.password_path,
        "--list", "--output=json", NULL);
    g_assert_no_error (err);
    g_assert_true (g_subprocess_communicate_utf8 (child, NULL, NULL, &out, &diagnostic, &err));
    g_assert_no_error (err);
    g_assert_true (g_subprocess_get_successful (child));
    g_assert_cmpstr (diagnostic, ==, "");
    json_auto_t *rows = json_loads (out, 0, NULL);
    g_assert_cmpuint (json_array_size (rows), ==, 1);
    g_remove (keyfile);
    g_rmdir (settings_dir);
    g_rmdir (glib_dir);
    review_fixture_clear (&fixture);
}

static void
test_cli_export_destinations (void)
{
    ReviewFixture fixture;
    review_fixture_init (&fixture);
    g_autoptr (GSubprocessLauncher) launcher = g_subprocess_launcher_new (
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
    g_subprocess_launcher_setenv (launcher, "HOME", fixture.dir, TRUE);
    g_subprocess_launcher_setenv (launcher, "XDG_DATA_HOME", fixture.dir, TRUE);
    g_subprocess_launcher_set_cwd (launcher, fixture.dir);
    const gchar *extra[][3] = {{"--output-dir", "missing", NULL}, {"--file", "ignored", NULL},
                                {"--output-dir", ".", NULL}};
    g_autofree gchar *output = g_build_filename (fixture.dir, "freeotpplus-exports.txt", NULL);
    for (guint i = 0; i < G_N_ELEMENTS (extra); i++) {
        GError *err = NULL;
        g_autoptr (GSubprocess) child = g_subprocess_launcher_spawn (launcher, &err,
            REVIEW_CLI_PATH, "--database", "./tokens.enc", "--password-file", fixture.password_path,
            "--export", "--type", "freeotpplus_plain", extra[i][0], extra[i][1], NULL);
        g_assert_no_error (err);
        g_autofree gchar *out = NULL, *diagnostic = NULL;
        g_assert_true (g_subprocess_communicate_utf8 (child, NULL, NULL, &out, &diagnostic, &err));
        g_assert_no_error (err);
        g_assert_cmpint (g_subprocess_get_successful (child), ==, i == 2);
        g_assert_cmpint (g_file_test (output, G_FILE_TEST_EXISTS), ==, i == 2);
        if (i < 2) {
            g_assert_cmpstr (out, ==, "");
            g_assert_nonnull (strstr (diagnostic, i == 0 ? "missing" : "--file"));
        }
    }
    review_fixture_clear (&fixture);
}

/* ---- The CLI on a real terminal. A pseudo-terminal stands in for the
 * user's: the CLI sees isatty() on stdin, prints its prompts on stderr and turns
 * echo off while reading. ---- */

typedef struct {
    gint status;
    GString *tty;     /* everything the CLI printed on the terminal */
    GString *err;     /* its stderr, kept apart */
} CliRun;

static void
cli_run_clear (CliRun *run)
{
    g_string_free (run->tty, TRUE);
    g_string_free (run->err, TRUE);
}

static gboolean
drain (int fd, GString *into)
{
    gchar buf[512];
    ssize_t n = read (fd, buf, sizeof buf);
    if (n > 0) {
        g_string_append_len (into, buf, n);
        return TRUE;
    }
    /* EIO on the master: every slave descriptor is closed, the CLI is gone. */
    return n < 0 && (errno == EAGAIN || errno == EINTR);
}

static gboolean
echo_is_off (int master)
{
    struct termios t;
    return tcgetattr (master, &t) == 0 && (t.c_lflag & ECHO) == 0;
}

/* Called at each prompt, once echo is off and right before the answer is
 * typed: the CLI is blocked reading the password. */
typedef void (*AtPromptFunc) (GPid pid, guint index, gpointer user_data);

/* Runs the CLI with its stdin and stdout on a pseudo-terminal. For each
 * answer, waits for its prompt and for the CLI to switch echo off (it
 * flushes pending input when it does, so typing early would be lost), then
 * types the answer and Enter. NULL prompts: answer nothing. child_setup runs
 * in the child before exec, at_prompt in the test at each prompt. */
static void
run_cli_on_tty_full (const gchar * const *args,
                     const gchar * const *prompts,
                     const gchar * const *answers,
                     GSpawnChildSetupFunc  child_setup,
                     AtPromptFunc          at_prompt,
                     gpointer              user_data,
                     CliRun               *run)
{
    run->tty = g_string_new (NULL);
    run->err = g_string_new (NULL);
    int master = posix_openpt (O_RDWR | O_NOCTTY | O_CLOEXEC);
    g_assert_cmpint (master, >=, 0);
    g_assert_cmpint (grantpt (master), ==, 0);
    g_assert_cmpint (unlockpt (master), ==, 0);
    int slave = g_open (ptsname (master), O_RDWR | O_NOCTTY | O_CLOEXEC, 0);
    g_assert_cmpint (slave, >=, 0);
    int err_pipe[2];
    g_assert_true (g_unix_open_pipe (err_pipe, FD_CLOEXEC, NULL));
    g_assert_cmpint (fcntl (master, F_SETFL, O_NONBLOCK), ==, 0);
    g_assert_cmpint (fcntl (err_pipe[0], F_SETFL, O_NONBLOCK), ==, 0);

    GPid pid;
    GError *error = NULL;
    g_assert_true (g_spawn_async_with_fds (NULL, (gchar **) args, NULL, G_SPAWN_DO_NOT_REAP_CHILD,
                                           child_setup, NULL, &pid, slave, slave, err_pipe[1], &error));
    g_assert_no_error (error);
    close (slave);
    close (err_pipe[1]);

    gsize searched = 0;
    guint next = 0;
    gboolean tty_open = TRUE, err_open = TRUE;
    gint64 deadline = g_get_monotonic_time () + 30 * G_USEC_PER_SEC;
    while ((tty_open || err_open) && g_get_monotonic_time () < deadline) {
        struct pollfd fds[2] = {
            { tty_open ? master : -1, POLLIN, 0 },
            { err_open ? err_pipe[0] : -1, POLLIN, 0 },
        };
        poll (fds, 2, 20);
        if (tty_open && (fds[0].revents & (POLLIN | POLLHUP | POLLERR)))
            tty_open = drain (master, run->tty);
        if (err_open && (fds[1].revents & (POLLIN | POLLHUP | POLLERR)))
            err_open = drain (err_pipe[0], run->err);
        if (prompts != NULL && prompts[next] != NULL && tty_open) {
            const gchar *at = strstr (run->err->str + searched, prompts[next]);
            if (at != NULL && echo_is_off (master)) {
                searched = (gsize) (at - run->err->str) + strlen (prompts[next]);
                if (at_prompt != NULL)
                    at_prompt (pid, next, user_data);
                g_autofree gchar *line = g_strconcat (answers[next], "\n", NULL);
                g_assert_cmpint (write (master, line, strlen (line)), ==, (gssize) strlen (line));
                next++;
            }
        }
    }
    g_assert_false (tty_open || err_open);
    g_assert_cmpint (waitpid (pid, &run->status, 0), ==, pid);
    g_spawn_close_pid (pid);
    close (master);
    close (err_pipe[0]);
    if (prompts != NULL && prompts[next] != NULL)
        g_test_message ("CLI never asked \"%s\". Terminal: %s\nStderr: %s",
                        prompts[next], run->tty->str, run->err->str);
    g_assert_true (prompts == NULL || prompts[next] == NULL);
}

static void
run_cli_on_tty (const gchar * const *args,
                const gchar * const *prompts,
                const gchar * const *answers,
                CliRun              *run)
{
    run_cli_on_tty_full (args, prompts, answers, NULL, NULL, NULL, run);
}

static void
test_cli_json_with_tty_password (void)
{
    ReviewFixture fixture;
    review_fixture_init (&fixture);
    const gchar *args[] = { REVIEW_CLI_PATH, "--database", fixture.path, "--list", "--output=json", NULL };
    const gchar *prompts[] = { "Type the DB decryption password: ", NULL };
    const gchar *answers[] = { "test-password", NULL };
    CliRun run;
    run_cli_on_tty (args, prompts, answers, &run);
    g_assert_true (g_spawn_check_wait_status (run.status, NULL));
    json_auto_t *rows = json_loads (run.tty->str, 0, NULL);
    g_assert_cmpuint (json_array_size (rows), ==, 1);
    cli_run_clear (&run);
    review_fixture_clear (&fixture);
}

/* Runs the CLI with input_len bytes of input on a pipe as stdin, so no
 * terminal at all. run->tty receives its stdout. */
static void
run_cli_piped (const gchar * const *args,
               const gchar         *input,
               gsize                input_len,
               CliRun              *run)
{
    gint in_fd, out_fd, err_fd;
    GPid pid;
    GError *error = NULL;
    g_assert_true (g_spawn_async_with_pipes (NULL, (gchar **) args, NULL, G_SPAWN_DO_NOT_REAP_CHILD,
                                             NULL, NULL, &pid, &in_fd, &out_fd, &err_fd, &error));
    g_assert_no_error (error);
    g_assert_cmpint (write (in_fd, input, input_len), ==, (gssize) input_len);
    close (in_fd);
    g_autoptr (GIOChannel) out_ch = g_io_channel_unix_new (out_fd);
    g_autoptr (GIOChannel) err_ch = g_io_channel_unix_new (err_fd);
    g_io_channel_set_close_on_unref (out_ch, TRUE);
    g_io_channel_set_close_on_unref (err_ch, TRUE);
    gchar *out = NULL, *err_out = NULL;
    gsize out_len = 0, err_len = 0;
    g_assert_cmpint (g_io_channel_read_to_end (out_ch, &out, &out_len, NULL), ==, G_IO_STATUS_NORMAL);
    g_assert_cmpint (g_io_channel_read_to_end (err_ch, &err_out, &err_len, NULL), ==, G_IO_STATUS_NORMAL);
    g_assert_cmpint (waitpid (pid, &run->status, 0), ==, pid);
    g_spawn_close_pid (pid);
    run->tty = g_string_new_len (out, out_len);
    run->err = g_string_new_len (err_out, err_len);
    g_free (out);
    g_free (err_out);
}

static void
assert_db_password (const gchar *path, const gchar *password, guint tokens)
{
    DatabaseData *reader = database_data_new (path, DEFAULT_MEMLOCK_VALUE);
    reader->key = secure_strdup (password);
    GError *err = NULL;
    load_db (reader, &err);
    g_assert_no_error (err);
    g_assert_cmpuint (json_array_size (reader->in_memory_json_data), ==, tokens);
    database_data_free (reader);
}

#define CHOOSE_PROMPT  "Choose a password for the new database: "
#define CONFIRM_PROMPT "Confirm the password: "
#define STRONG_PASSWORD "Tq7-vN2k-Lp9x-Rw4m"

/* On a terminal: asked twice, created only when both match, and a weak
 * password is warned about but accepted. */
static void
test_cli_create_database_tty (gconstpointer data)
{
    guint mode = GPOINTER_TO_UINT (data); /* 0 weak, 1 strong, 2 mismatch, 3 empty confirmation */
    ReviewFixture fixture;
    review_fixture_init (&fixture);
    g_autofree gchar *input = g_build_filename (fixture.dir, "import.txt", NULL);
    g_assert_true (g_file_set_contents (input, "otpauth://totp/bob?secret=JBSWY3DPEHPK3PXP\n", -1, NULL));
    g_autofree gchar *created = g_build_filename (fixture.dir, "created.enc", NULL);
    const gchar *args[] = {
        REVIEW_CLI_PATH, "--database", created,
        "--import", "--type", "freeotpplus_plain", "--file", input, NULL
    };
    const gchar *password = mode == 1 ? STRONG_PASSWORD : "hunter2";
    const gchar *confirmation = mode == 2 ? "hunter3" : mode == 3 ? "" : password;
    const gchar *prompts[] = { CHOOSE_PROMPT, CONFIRM_PROMPT, NULL };
    const gchar *answers[] = { password, confirmation, NULL };
    CliRun run;
    run_cli_on_tty (args, prompts, answers, &run);
    /* Echo was off: nothing typed shows on the terminal. */
    g_assert_null (strstr (run.tty->str, "hunter"));
    g_assert_null (strstr (run.tty->str, STRONG_PASSWORD));

    if (mode >= 2) {
        g_assert_false (g_spawn_check_wait_status (run.status, NULL));
        g_assert_true (g_str_has_suffix (run.err->str, mode == 2 ? "Passwords do not match.\n"
                                                                 : "Empty password not allowed\n"));
        g_assert_false (g_file_test (created, G_FILE_TEST_EXISTS));
    } else {
        if (!g_spawn_check_wait_status (run.status, NULL))
            g_test_message ("Terminal: %s\nStderr: %s", run.tty->str, run.err->str);
        g_assert_true (g_spawn_check_wait_status (run.status, NULL));
        g_assert_nonnull (strstr (run.tty->str, "created successfully"));
        if (mode == 0) {
            g_assert_nonnull (strstr (run.err->str, "Warning: this password is very weak."));
            g_assert_nonnull (strstr (run.err->str, "Tip: "));
        } else {
            g_assert_null (strstr (run.err->str, "weak"));
            g_assert_null (strstr (run.err->str, "Tip: "));
        }
        assert_db_password (created, password, 1);
    }
    cli_run_clear (&run);
    review_fixture_clear (&fixture);
}

/* An encrypted export typed on a terminal is asked twice: a typo would
 * otherwise lock the export behind a password nobody knows. */
static void
test_cli_export_password_tty (gconstpointer data)
{
    gboolean mismatch = GPOINTER_TO_UINT (data);
    ReviewFixture fixture;
    review_fixture_init (&fixture);
    const gchar *args[] = { REVIEW_CLI_PATH, "--database", fixture.path, "--password-file", fixture.password_path,
                            "--export", "--type", "aegis_encrypted", "--output-dir", fixture.dir, NULL };
    const gchar *prompts[] = { "Type the export encryption password: ", CONFIRM_PROMPT, NULL };
    const gchar *answers[] = { STRONG_PASSWORD, mismatch ? "Tq7-vN2k-Lp9x-Rw4n" : STRONG_PASSWORD, NULL };
    CliRun run;
    run_cli_on_tty (args, prompts, answers, &run);
    g_assert_null (strstr (run.tty->str, STRONG_PASSWORD));
    g_autofree gchar *exported = g_build_filename (fixture.dir, "aegis_exports.json.aes", NULL);
    if (mismatch) {
        g_assert_false (g_spawn_check_wait_status (run.status, NULL));
        g_assert_true (g_str_has_suffix (run.err->str, "Passwords do not match.\n"));
        g_assert_false (g_file_test (exported, G_FILE_TEST_EXISTS));
    } else {
        if (!g_spawn_check_wait_status (run.status, NULL))
            g_test_message ("Terminal: %s\nStderr: %s", run.tty->str, run.err->str);
        g_assert_true (g_spawn_check_wait_status (run.status, NULL));
        GError *err = NULL;
        GSList *tokens = get_data_from_provider (AEGIS_ENC_ACTION_NAME, exported, STRONG_PASSWORD,
                                                 DEFAULT_MEMLOCK_VALUE, 0, &err);
        g_assert_no_error (err);
        g_assert_cmpuint (g_slist_length (tokens), ==, 1);
        free_otps_gslist (tokens);
    }
    cli_run_clear (&run);
    review_fixture_clear (&fixture);
}

/* What does not change on a terminal: an existing database asks once with
 * the decryption prompt, --password-file is read once without a prompt, and
 * an import file that cannot be read fails before any prompt, without a
 * database: missing, unreadable, or a symlink (every importer refuses
 * those). */
static void
test_cli_tty_single_prompt (gconstpointer data)
{
    /* 0 existing database, 1 --password-file, 2 missing import file,
     * 3 unreadable import file, 4 import file is a symlink */
    guint mode = GPOINTER_TO_UINT (data);
    if (mode == 3 && geteuid () == 0) {
        g_test_skip ("root can read a mode 000 file");
        return;
    }
    ReviewFixture fixture;
    review_fixture_init (&fixture);
    g_autofree gchar *input = g_build_filename (fixture.dir, "import.txt", NULL);
    g_autofree gchar *real_input = g_build_filename (fixture.dir, "real-import.txt", NULL);
    if (mode == 4) {
        g_assert_true (g_file_set_contents (real_input, "otpauth://totp/bob?secret=JBSWY3DPEHPK3PXP\n", -1, NULL));
        g_assert_cmpint (symlink (real_input, input), ==, 0);
    } else if (mode != 2) {
        g_assert_true (g_file_set_contents (input, "otpauth://totp/bob?secret=JBSWY3DPEHPK3PXP\n", -1, NULL));
    }
    if (mode == 3)
        g_assert_cmpint (g_chmod (input, 0), ==, 0);
    g_autofree gchar *created = g_build_filename (fixture.dir, "created.enc", NULL);
    const gchar *db = mode == 0 ? fixture.path : created;
    g_autoptr (GPtrArray) args = g_ptr_array_new ();
    g_ptr_array_add (args, (gpointer) REVIEW_CLI_PATH);
    g_ptr_array_add (args, (gpointer) "--database");
    g_ptr_array_add (args, (gpointer) db);
    if (mode == 1) {
        g_ptr_array_add (args, (gpointer) "--password-file");
        g_ptr_array_add (args, fixture.password_path);
    }
    const gchar *rest[] = { "--import", "--type", "freeotpplus_plain", "--file", input, NULL };
    for (guint i = 0; rest[i] != NULL; i++)
        g_ptr_array_add (args, (gpointer) rest[i]);
    g_ptr_array_add (args, NULL);
    const gchar *prompts[] = { "Type the DB decryption password: ", NULL };
    const gchar *answers[] = { "test-password", NULL };
    CliRun run;
    run_cli_on_tty ((const gchar * const *) args->pdata, mode == 0 ? prompts : NULL, answers, &run);
    g_assert_null (strstr (run.err->str, CHOOSE_PROMPT));
    g_assert_null (strstr (run.err->str, CONFIRM_PROMPT));
    if (mode >= 2) {
        g_assert_false (g_spawn_check_wait_status (run.status, NULL));
        g_assert_nonnull (strstr (run.err->str, "Cannot read the file to import: "));
        const gchar *reason = mode == 2 ? "No such file" : mode == 3 ? "Permission denied" : "is a symlink";
        if (strstr (run.err->str, reason) == NULL)
            g_test_message ("Stderr: %s", run.err->str);
        g_assert_nonnull (strstr (run.err->str, reason));
        g_assert_null (strstr (run.tty->str, "password"));
        g_assert_false (g_file_test (created, G_FILE_TEST_EXISTS));
        if (mode == 3)
            g_assert_cmpint (g_chmod (input, 0600), ==, 0);
    } else {
        if (!g_spawn_check_wait_status (run.status, NULL))
            g_test_message ("Terminal: %s\nStderr: %s", run.tty->str, run.err->str);
        g_assert_true (g_spawn_check_wait_status (run.status, NULL));
        g_assert_nonnull (strstr (run.tty->str, "Added: 1"));
        assert_db_password (db, "test-password", mode == 0 ? 2 : 1);
        if (mode == 0)
            g_assert_null (strstr (run.err->str, "weak"));
    }
    cli_run_clear (&run);
    review_fixture_clear (&fixture);
}

/* Piped input is read once, with no prompt: an empty line is refused, a
 * strong password creates the database without a warning. */
static void
test_cli_create_database_piped (gconstpointer data)
{
    gboolean empty = GPOINTER_TO_UINT (data);
    ReviewFixture fixture;
    review_fixture_init (&fixture);
    g_autofree gchar *input = g_build_filename (fixture.dir, "import.txt", NULL);
    g_assert_true (g_file_set_contents (input, "otpauth://totp/bob?secret=JBSWY3DPEHPK3PXP\n", -1, NULL));
    g_autofree gchar *created = g_build_filename (fixture.dir, "created.enc", NULL);
    const gchar *args[] = {
        REVIEW_CLI_PATH, "--database", created,
        "--import", "--type", "freeotpplus_plain", "--file", input, NULL
    };
    gint in_fd, out_fd, err_fd;
    GPid pid;
    GError *error = NULL;
    g_assert_true (g_spawn_async_with_pipes (NULL, (gchar **) args, NULL, G_SPAWN_DO_NOT_REAP_CHILD,
                                             NULL, NULL, &pid, &in_fd, &out_fd, &err_fd, &error));
    g_assert_no_error (error);
    const gchar *line = empty ? "\n" : STRONG_PASSWORD "\n";
    g_assert_cmpint (write (in_fd, line, strlen (line)), ==, (gssize) strlen (line));
    close (in_fd);
    g_autoptr (GIOChannel) out_ch = g_io_channel_unix_new (out_fd);
    g_autoptr (GIOChannel) err_ch = g_io_channel_unix_new (err_fd);
    g_io_channel_set_close_on_unref (out_ch, TRUE);
    g_io_channel_set_close_on_unref (err_ch, TRUE);
    g_autofree gchar *out = NULL;
    g_autofree gchar *err_out = NULL;
    g_assert_cmpint (g_io_channel_read_to_end (out_ch, &out, NULL, NULL), ==, G_IO_STATUS_NORMAL);
    g_assert_cmpint (g_io_channel_read_to_end (err_ch, &err_out, NULL, NULL), ==, G_IO_STATUS_NORMAL);
    gint status;
    g_assert_cmpint (waitpid (pid, &status, 0), ==, pid);
    g_spawn_close_pid (pid);
    g_assert_null (strstr (out, CHOOSE_PROMPT));
    g_assert_null (strstr (out, CONFIRM_PROMPT));
    if (empty) {
        g_assert_false (g_spawn_check_wait_status (status, NULL));
        g_assert_cmpstr (err_out, ==, "Empty password not allowed\n");
        g_assert_false (g_file_test (created, G_FILE_TEST_EXISTS));
    } else {
        g_assert_true (g_spawn_check_wait_status (status, NULL));
        g_assert_null (strstr (err_out, "weak"));
        g_assert_null (strstr (err_out, "Tip: "));
        assert_db_password (created, STRONG_PASSWORD, 1);
    }
    review_fixture_clear (&fixture);
}

/* A 511-byte password from a pattern that is not one repeated character. */
static gchar *
long_password (gsize len)
{
    gchar *pwd = g_malloc (len + 1);
    for (gsize i = 0; i < len; i++)
        pwd[i] = "Tq7vN2kLp9xRw4m"[i % 15];
    pwd[len] = '\0';
    return pwd;
}

static void
test_cli_encrypted_import_and_export_passwords (void)
{
    ReviewFixture fixture;
    review_fixture_init (&fixture);
    const gchar *names[] = {"aegis", "authpro", "twofas"};
    for (guint i = 0; i < G_N_ELEMENTS (names); i++) {
        g_autofree gchar *type = g_strconcat (names[i], "_encrypted", NULL);
        g_autofree gchar *legacy = g_strdup_printf ("%s/fixtures/empty-password-%s", REVIEW_TEST_SOURCE, names[i]);
        g_autofree gchar *created = g_build_filename (fixture.dir, names[i], NULL);
        const gchar *args[] = { REVIEW_CLI_PATH, "--database", created, "--password-file", fixture.password_path,
                                "--import", "--type", type, "--file", legacy, NULL };
        CliRun run;
        run_cli_piped (args, "wrong\n", 6, &run);
        g_assert_false (g_spawn_check_wait_status (run.status, NULL));
        g_assert_false (g_file_test (created, G_FILE_TEST_EXISTS));
        cli_run_clear (&run);
        run_cli_piped (args, "", 0, &run);
        g_assert_false (g_spawn_check_wait_status (run.status, NULL));
        g_assert_false (g_file_test (created, G_FILE_TEST_EXISTS));
        cli_run_clear (&run);
        run_cli_piped (args, "\n", 1, &run);
        g_assert_true (g_spawn_check_wait_status (run.status, NULL));
        assert_db_password (created, "test-password", 1);
        cli_run_clear (&run);
    }

    const gchar *args[] = { REVIEW_CLI_PATH, "--database", fixture.path, "--password-file", fixture.password_path,
                            "--export", "--type", "aegis_encrypted", "--output-dir", fixture.dir, NULL };
    g_autofree gchar *path = g_build_filename (fixture.dir, "aegis_exports.json.aes", NULL);
    g_autofree gchar *overlong = long_password (512);
    const gchar with_nul[] = "prefix\0suffix\n";
    const gchar *invalid[] = {"\n", overlong, with_nul};
    const gsize lengths[] = {1, 512, sizeof with_nul - 1};
    for (guint i = 0; i < G_N_ELEMENTS (invalid); i++) {
        CliRun run;
        run_cli_piped (args, invalid[i], lengths[i], &run);
        g_assert_false (g_spawn_check_wait_status (run.status, NULL));
        g_assert_false (g_file_test (path, G_FILE_TEST_EXISTS));
        cli_run_clear (&run);
    }
    review_fixture_clear (&fixture);
}

/* Creating a database reads the password strictly, piped or not: a line
 * longer than the 511 bytes the reader holds, or one with a NUL byte, is
 * refused instead of cut down to something the user never typed. The exact
 * limit still works, and a CR before the newline is not counted. */
static void
test_cli_create_database_strict (gconstpointer data)
{
    /* 0 exactly 511 bytes, 1 512 bytes, 2 511 bytes + CRLF,
     * 3 510 bytes + CR + CRLF (the first CR is part of the password),
     * 4 embedded NUL */
    guint mode = GPOINTER_TO_UINT (data);
    ReviewFixture fixture;
    review_fixture_init (&fixture);
    g_autofree gchar *import = g_build_filename (fixture.dir, "import.txt", NULL);
    g_assert_true (g_file_set_contents (import, "otpauth://totp/bob?secret=JBSWY3DPEHPK3PXP\n", -1, NULL));
    g_autofree gchar *created = g_build_filename (fixture.dir, "created.enc", NULL);
    const gchar *args[] = {
        REVIEW_CLI_PATH, "--database", created,
        "--import", "--type", "freeotpplus_plain", "--file", import, NULL
    };
    g_autofree gchar *pwd511 = long_password (511);
    g_autofree gchar *pwd510 = long_password (510);
    g_autoptr (GString) input = g_string_new (NULL);
    g_autofree gchar *expected = NULL;
    switch (mode) {
        case 0:
            g_string_append_printf (input, "%s\n", pwd511);
            expected = g_strdup (pwd511);
            break;
        case 1:
            g_string_append_printf (input, "%sX\n", pwd511);
            break;
        case 2:
            g_string_append_printf (input, "%s\r\n", pwd511);
            expected = g_strdup (pwd511);
            break;
        case 3:
            g_string_append_printf (input, "%s\r\r\n", pwd510);
            expected = g_strconcat (pwd510, "\r", NULL);
            break;
        default:
            g_string_append_len (input, "Tq7-vN2k\0-Lp9x-Rw4m\n", 20);
            break;
    }
    CliRun run;
    run_cli_piped (args, input->str, input->len, &run);
    g_assert_null (strstr (run.err->str, "truncated"));
    if (expected != NULL) {
        if (!g_spawn_check_wait_status (run.status, NULL))
            g_test_message ("Stdout: %s\nStderr: %s", run.tty->str, run.err->str);
        g_assert_true (g_spawn_check_wait_status (run.status, NULL));
        assert_db_password (created, expected, 1);
    } else {
        g_assert_false (g_spawn_check_wait_status (run.status, NULL));
        g_assert_cmpstr (run.err->str, ==, mode == 4
                         ? "The password contains a NUL byte, which is not allowed.\n"
                         : "The password is longer than 511 bytes. Choose a shorter one.\n");
        g_assert_false (g_file_test (created, G_FILE_TEST_EXISTS));
    }
    cli_run_clear (&run);
    review_fixture_clear (&fixture);
}

/* On a terminal, two 512-byte entries that differ only in their last byte
 * used to be cut to the same 511 bytes and accepted. The first one is
 * refused now, before the confirmation is asked for. */
static void
test_cli_create_database_tty_too_long (void)
{
    ReviewFixture fixture;
    review_fixture_init (&fixture);
    g_autofree gchar *import = g_build_filename (fixture.dir, "import.txt", NULL);
    g_assert_true (g_file_set_contents (import, "otpauth://totp/bob?secret=JBSWY3DPEHPK3PXP\n", -1, NULL));
    g_autofree gchar *created = g_build_filename (fixture.dir, "created.enc", NULL);
    const gchar *args[] = {
        REVIEW_CLI_PATH, "--database", created,
        "--import", "--type", "freeotpplus_plain", "--file", import, NULL
    };
    g_autofree gchar *pwd511 = long_password (511);
    g_autofree gchar *first = g_strconcat (pwd511, "A", NULL);
    const gchar *prompts[] = { CHOOSE_PROMPT, NULL };
    const gchar *answers[] = { first, NULL };
    CliRun run;
    run_cli_on_tty (args, prompts, answers, &run);
    g_assert_false (g_spawn_check_wait_status (run.status, NULL));
    g_assert_null (strstr (run.err->str, CONFIRM_PROMPT));
    g_assert_true (g_str_has_suffix (run.err->str, "The password is longer than 511 bytes. Choose a shorter one.\n"));
    g_assert_false (g_file_test (created, G_FILE_TEST_EXISTS));
    cli_run_clear (&run);
    review_fixture_clear (&fixture);
}

/* An existing database keeps the old reader: a longer line is cut at 511
 * bytes with a warning, so a password that was always entered that way
 * still opens the database. */
static void
test_cli_existing_database_truncates (void)
{
    ReviewFixture fixture;
    review_fixture_init (&fixture);
    g_autofree gchar *pwd511 = long_password (511);
    gcry_free (fixture.db->key);
    fixture.db->key = secure_strdup (pwd511);
    GError *err = NULL;
    g_assert_true (db_change_password (fixture.db, pwd511, &err));
    g_assert_no_error (err);
    g_autofree gchar *import = g_build_filename (fixture.dir, "import.txt", NULL);
    g_assert_true (g_file_set_contents (import, "otpauth://totp/bob?secret=JBSWY3DPEHPK3PXP\n", -1, NULL));
    const gchar *args[] = {
        REVIEW_CLI_PATH, "--database", fixture.path,
        "--import", "--type", "freeotpplus_plain", "--file", import, NULL
    };
    g_autofree gchar *input = g_strconcat (pwd511, "EXTRA\n", NULL);
    CliRun run;
    run_cli_piped (args, input, strlen (input), &run);
    if (!g_spawn_check_wait_status (run.status, NULL))
        g_test_message ("Stdout: %s\nStderr: %s", run.tty->str, run.err->str);
    g_assert_true (g_spawn_check_wait_status (run.status, NULL));
    g_assert_nonnull (strstr (run.err->str, "Warning: password was truncated at 511 bytes."));
    g_assert_nonnull (strstr (run.tty->str, "Added: 1"));
    cli_run_clear (&run);
    const gchar *export_args[] = { REVIEW_CLI_PATH, "--database", fixture.path,
        "--export", "--type", "aegis_encrypted", "--output-dir", fixture.dir, NULL };
    g_autofree gchar *both_passwords = g_strconcat (input, "export-password\n", NULL);
    run_cli_piped (export_args, both_passwords, strlen (both_passwords), &run);
    g_assert_true (g_spawn_check_wait_status (run.status, NULL));
    cli_run_clear (&run);
    g_autofree gchar *exported = g_build_filename (fixture.dir, "aegis_exports.json.aes", NULL);
    GSList *tokens = get_data_from_provider (AEGIS_ENC_ACTION_NAME, exported, "export-password",
                                             DEFAULT_MEMLOCK_VALUE, 0, &err);
    g_assert_no_error (err);
    g_assert_cmpuint (g_slist_length (tokens), ==, 2);
    free_otps_gslist (tokens);
    review_fixture_clear (&fixture);
}

static void
ignore_sighup (gpointer user_data)
{
    (void) user_data;
    signal (SIGHUP, SIG_IGN);
}

static guint64
proc_signal_mask (GPid         pid,
                  const gchar *field)
{
    g_autofree gchar *status_path = g_strdup_printf ("/proc/%d/status", (int) pid);
    g_autofree gchar *status = NULL;
    g_assert_true (g_file_get_contents (status_path, &status, NULL, NULL));
    g_autofree gchar *key = g_strconcat ("\n", field, ":", NULL);
    const gchar *at = strstr (status, key);
    g_assert_nonnull (at);
    at += strlen (key);
    while (*at == ' ' || *at == '\t')
        at++;
    return g_ascii_strtoull (at, NULL, 16);
}

#define SIG_BIT(s) (G_GUINT64_CONSTANT (1) << ((s) - 1))

typedef struct {
    gboolean hup_ignored;
    gboolean checked;
} SignalCheck;

/* While the password is read, SIGINT, SIGTERM and SIGHUP are caught so the
 * terminal gets its echo back, except one the caller ignores: that stays
 * ignored (SIGHUP under nohup), and delivering it changes nothing. */
static void
check_prompt_signals (GPid     pid,
                      guint    index,
                      gpointer user_data)
{
    (void) index;
    SignalCheck *check = user_data;
    guint64 caught = proc_signal_mask (pid, "SigCgt");
    guint64 ignored = proc_signal_mask (pid, "SigIgn");
    g_assert_true (caught & SIG_BIT (SIGINT));
    g_assert_true (caught & SIG_BIT (SIGTERM));
    if (check->hup_ignored) {
        g_assert_false (caught & SIG_BIT (SIGHUP));
        g_assert_true (ignored & SIG_BIT (SIGHUP));
        g_assert_cmpint (kill (pid, SIGHUP), ==, 0);
    } else {
        g_assert_true (caught & SIG_BIT (SIGHUP));
        g_assert_false (ignored & SIG_BIT (SIGHUP));
    }
    check->checked = TRUE;
}

static void
test_cli_prompt_signals (gconstpointer data)
{
    SignalCheck check = { GPOINTER_TO_UINT (data), FALSE };
    ReviewFixture fixture;
    review_fixture_init (&fixture);
    g_autofree gchar *import = g_build_filename (fixture.dir, "import.txt", NULL);
    g_assert_true (g_file_set_contents (import, "otpauth://totp/bob?secret=JBSWY3DPEHPK3PXP\n", -1, NULL));
    const gchar *args[] = {
        REVIEW_CLI_PATH, "--database", fixture.path,
        "--import", "--type", "freeotpplus_plain", "--file", import, NULL
    };
    const gchar *prompts[] = { "Type the DB decryption password: ", NULL };
    const gchar *answers[] = { "test-password", NULL };
    CliRun run;
    run_cli_on_tty_full (args, prompts, answers, check.hup_ignored ? ignore_sighup : NULL,
                         check_prompt_signals, &check, &run);
    g_assert_true (check.checked);
    if (!g_spawn_check_wait_status (run.status, NULL))
        g_test_message ("Terminal: %s\nStderr: %s", run.tty->str, run.err->str);
    g_assert_true (g_spawn_check_wait_status (run.status, NULL));
    g_assert_nonnull (strstr (run.tty->str, "Added: 1"));
    cli_run_clear (&run);
    review_fixture_clear (&fixture);
}
#endif

int
main (int argc, char **argv)
{
    g_setenv ("GSETTINGS_BACKEND", "memory", TRUE);
    g_test_init (&argc, &argv, NULL);
    gchar *error = init_libs (DEFAULT_MEMLOCK_VALUE);
    g_assert_null (error);
    g_test_add_func ("/flows/hotp-transaction", test_hotp_transaction);
    g_test_add_func ("/flows/hotp-batch", test_hotp_batch);
    g_test_add_func ("/flows/exports", test_exports);
    g_test_add_func ("/flows/exports-short-write", test_export_short_write);
    g_test_add_func ("/flows/provider-diagnostics", test_provider_diagnostics);
    g_test_add_func ("/flows/import-diagnostics", test_import_diagnostics);
    g_test_add_func ("/flows/backup-history", test_backup_history);
#ifdef REVIEW_CLI_PATH
    g_test_add_func ("/flows/cli-password-file-precedence", test_cli_password_file_precedence);
    g_test_add_func ("/flows/cli-group-selection", test_cli_group_selection);
    g_test_add_func ("/flows/cli-csv-neutralises-formulas", test_cli_csv_neutralises_formulas);
    g_test_add_func ("/flows/cli-table-hides-control-characters", test_cli_table_hides_control_characters);
    g_test_add_func ("/flows/cli-export-destinations", test_cli_export_destinations);
    g_test_add_data_func ("/flows/cli-export-password-tty/match", GUINT_TO_POINTER (0), test_cli_export_password_tty);
    g_test_add_data_func ("/flows/cli-export-password-tty/mismatch", GUINT_TO_POINTER (1), test_cli_export_password_tty);
    g_test_add_func ("/flows/cli-json-with-tty-password", test_cli_json_with_tty_password);
    g_test_add_func ("/flows/cli-encrypted-import-and-export-passwords", test_cli_encrypted_import_and_export_passwords);
    g_test_add_func ("/flows/cli-output-and-import", test_cli_output_and_import);
    g_test_add_func ("/flows/cli-create-database", test_cli_create_database);
    g_test_add_data_func ("/flows/cli-create-database-tty/weak", GUINT_TO_POINTER (0), test_cli_create_database_tty);
    g_test_add_data_func ("/flows/cli-create-database-tty/strong", GUINT_TO_POINTER (1), test_cli_create_database_tty);
    g_test_add_data_func ("/flows/cli-create-database-tty/mismatch", GUINT_TO_POINTER (2), test_cli_create_database_tty);
    g_test_add_data_func ("/flows/cli-create-database-tty/empty-confirmation", GUINT_TO_POINTER (3), test_cli_create_database_tty);
    g_test_add_data_func ("/flows/cli-tty-single-prompt/existing-database", GUINT_TO_POINTER (0), test_cli_tty_single_prompt);
    g_test_add_data_func ("/flows/cli-tty-single-prompt/password-file", GUINT_TO_POINTER (1), test_cli_tty_single_prompt);
    g_test_add_data_func ("/flows/cli-tty-single-prompt/missing-import-file", GUINT_TO_POINTER (2), test_cli_tty_single_prompt);
    g_test_add_data_func ("/flows/cli-tty-single-prompt/unreadable-import-file", GUINT_TO_POINTER (3), test_cli_tty_single_prompt);
    g_test_add_data_func ("/flows/cli-tty-single-prompt/symlink-import-file", GUINT_TO_POINTER (4), test_cli_tty_single_prompt);
    g_test_add_data_func ("/flows/cli-create-database-strict/exact-limit", GUINT_TO_POINTER (0), test_cli_create_database_strict);
    g_test_add_data_func ("/flows/cli-create-database-strict/too-long", GUINT_TO_POINTER (1), test_cli_create_database_strict);
    g_test_add_data_func ("/flows/cli-create-database-strict/crlf-at-limit", GUINT_TO_POINTER (2), test_cli_create_database_strict);
    g_test_add_data_func ("/flows/cli-create-database-strict/cr-in-password", GUINT_TO_POINTER (3), test_cli_create_database_strict);
    g_test_add_data_func ("/flows/cli-create-database-strict/nul-byte", GUINT_TO_POINTER (4), test_cli_create_database_strict);
    g_test_add_func ("/flows/cli-create-database-tty/too-long", test_cli_create_database_tty_too_long);
    g_test_add_func ("/flows/cli-existing-database-truncates", test_cli_existing_database_truncates);
    g_test_add_data_func ("/flows/cli-prompt-signals/default", GUINT_TO_POINTER (FALSE), test_cli_prompt_signals);
    g_test_add_data_func ("/flows/cli-prompt-signals/sighup-ignored", GUINT_TO_POINTER (TRUE), test_cli_prompt_signals);
    g_test_add_data_func ("/flows/cli-create-database-piped/empty", GUINT_TO_POINTER (1), test_cli_create_database_piped);
    g_test_add_data_func ("/flows/cli-create-database-piped/strong", GUINT_TO_POINTER (0), test_cli_create_database_piped);
#endif
    return g_test_run ();
}
