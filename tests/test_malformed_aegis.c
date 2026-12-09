#include <glib.h>
#include <glib/gstdio.h>
#include <string.h>
#include "common.h"
#include "import-export.h"
#include "get-providers-data.h"
#include "gquarks.h"

static gchar *
write_tmp_json (const gchar *name,
                const gchar *contents,
                gchar      **dir_out)
{
    GError *err = NULL;
    gchar *dir = g_dir_make_tmp ("otpclient-aegis-test-XXXXXX", &err);
    g_assert_no_error (err);
    g_assert_nonnull (dir);

    gchar *path = g_build_filename (dir, name, NULL);
    g_assert_true (g_file_set_contents (path, contents, -1, &err));
    g_assert_no_error (err);

    *dir_out = dir;
    return path;
}

static void
cleanup_tmp_json (gchar *dir,
                  gchar *path)
{
    g_unlink (path);
    g_rmdir (dir);
    g_free (path);
    g_free (dir);
}

static void
assert_encrypted_aegis_rejected (const gchar *contents)
{
    gchar *dir = NULL;
    gchar *path = write_tmp_json ("aegis-encrypted.json", contents, &dir);

    GError *err = NULL;
    GSList *otps = get_aegis_data (path, "password", DEFAULT_MEMLOCK_VALUE, 0, &err);
    g_assert_null (otps);
    g_assert_error (err, generic_error_gquark (), GENERIC_ERRCODE);
    g_clear_error (&err);

    cleanup_tmp_json (dir, path);
}

static void
test_aegis_missing_entries_rejected (void)
{
    gchar *dir = NULL;
    gchar *path = write_tmp_json ("aegis.json", "{\"db\":{}}", &dir);

    GError *err = NULL;
    GSList *otps = get_aegis_data (path, NULL, DEFAULT_MEMLOCK_VALUE, 0, &err);
    g_assert_null (otps);
    g_assert_error (err, generic_error_gquark (), GENERIC_ERRCODE);
    g_clear_error (&err);

    cleanup_tmp_json (dir, path);
}

static void
test_aegis_bad_scrypt_n_rejected (void)
{
    assert_encrypted_aegis_rejected (
        "{\"header\":{\"slots\":[{\"type\":1,\"n\":1000,\"p\":1}],\"params\":{}},\"db\":\"\"}");
}

static void
test_aegis_bad_scrypt_p_rejected (void)
{
    assert_encrypted_aegis_rejected (
        "{\"header\":{\"slots\":[{\"type\":1,\"n\":1024,\"p\":17}],\"params\":{}},\"db\":\"\"}");
}

static void
test_aegis_short_hex_rejected (void)
{
    assert_encrypted_aegis_rejected (
        "{\"header\":{\"slots\":[{\"type\":1,\"n\":1024,\"p\":1,"
        "\"salt\":\"00\","
        "\"key\":\"0000000000000000000000000000000000000000000000000000000000000000\","
        "\"key_params\":{\"nonce\":\"000000000000000000000000\",\"tag\":\"00000000000000000000000000000000\"}}],"
        "\"params\":{\"nonce\":\"000000000000000000000000\",\"tag\":\"00000000000000000000000000000000\"}},"
        "\"db\":\"\"}");
}

static void
test_aegis_missing_token_fields_skipped (void)
{
    gchar *dir = NULL;
    gchar *path = write_tmp_json (
        "aegis-bad-token.json",
        "{\"db\":{\"entries\":[{\"type\":\"TOTP\",\"issuer\":\"Example\",\"name\":\"alice\","
        "\"info\":{\"digits\":6,\"period\":30}}]}}",
        &dir);

    GError *err = NULL;
    GSList *otps = get_aegis_data (path, NULL, DEFAULT_MEMLOCK_VALUE, 0, &err);
    g_assert_null (otps);
    g_assert_no_error (err);

    cleanup_tmp_json (dir, path);
}

static void
test_aegis_v3_groups (void)
{
    gchar *dir = NULL;
    gchar *path = write_tmp_json ("groups.json",
        "{\"db\":{\"version\":3,\"groups\":[{\"uuid\":\"g1\",\"name\":\"Work\"},"
        "{\"uuid\":\"g2\",\"name\":\"Personal\"},{\"uuid\":\"g3\",\"name\":\"\"}],\"entries\":[{\"type\":\"totp\","
        "\"name\":\"alice\",\"groups\":[\"unknown\",\"g2\",\"g1\"],\"info\":{\"secret\":\"JBSWY3DPEHPK3PXP\","
        "\"digits\":6,\"period\":30,\"algo\":\"SHA1\"}},{\"type\":\"totp\","
        "\"name\":\"bob\",\"groups\":[\"g3\",\"g1\",\"g1\"],\"info\":{\"secret\":\"JBSWY3DPEHPK3PXP\","
        "\"digits\":6,\"period\":30,\"algo\":\"SHA1\"}}]}}", &dir);
    g_autoptr (OtpImportDiagnostics) diagnostics = otp_import_diagnostics_new ();
    g_autoptr (GError) err = NULL;
    GSList *otps = get_aegis_data_full (path, NULL, DEFAULT_MEMLOCK_VALUE, 0, diagnostics, &err);
    g_assert_no_error (err);
    g_assert_cmpuint (g_slist_length (otps), ==, 2);
    for (GSList *l = otps; l != NULL; l = l->next) {
        otp_t *otp = l->data;
        g_assert_cmpstr (otp->group, ==, g_strcmp0 (otp->account_name, "alice") == 0 ? "Personal" : "Work");
    }
    g_assert_cmpuint (diagnostics->skipped_invalid, ==, 0);
    /* Only alice really loses a group; bob's unnamed and repeated groups
     * leave nothing behind, so they get no note. */
    g_assert_cmpuint (diagnostics->issues->len, ==, 1);
    g_autofree gchar *details = otp_import_diagnostics_format (diagnostics);
    g_assert_true (g_str_has_prefix (details, "Entry 1:"));
    g_assert_nonnull (strstr (details, "group"));
    g_assert_null (strstr (details, "more."));
    free_otps_gslist (otps);
    cleanup_tmp_json (dir, path);
}

static void
test_aegis_separate_keys (void)
{
    gchar *dir = NULL;
    gchar *path = write_tmp_json ("encrypted.json", "", &dir);
    json_t *tokens = json_array ();
    json_array_append_new (tokens, build_json_obj ("TOTP", "alice", "A", "JBSWY3DPEHPK3PXP",
                                                   6, "SHA1", 30, 0, NULL));
    const gchar *password = "test password";
    g_autofree gchar *message = export_aegis (path, password, tokens);
    g_assert_null (message);
    json_decref (tokens);

    json_t *root = json_load_file (path, 0, NULL);
    g_assert_nonnull (root);
    json_t *slots = json_object_get (json_object_get (root, "header"), "slots");
    json_t *slot = json_array_get (slots, 0);
    json_t *params = json_object_get (slot, "key_params");
    g_autofree guchar *salt = hexstr_to_bytes_exact (json_string_value (json_object_get (slot, "salt")), 32);
    g_autofree guchar *nonce = hexstr_to_bytes_exact (json_string_value (json_object_get (params, "nonce")), 12);
    g_autofree guchar *tag = hexstr_to_bytes_exact (json_string_value (json_object_get (params, "tag")), 16);
    g_autofree guchar *wrapped = hexstr_to_bytes_exact (json_string_value (json_object_get (slot, "key")), 32);
    g_assert_nonnull (salt);
    g_assert_nonnull (nonce);
    g_assert_nonnull (tag);
    g_assert_nonnull (wrapped);
    guchar wrapping_key[32], vault_key[32];
    g_assert_cmpint (gcry_kdf_derive (password, strlen (password), GCRY_KDF_SCRYPT, 32768,
                                     salt, 32, 1, sizeof wrapping_key, wrapping_key), ==, 0);
    gcry_cipher_hd_t hd = open_cipher_and_set_data (wrapping_key, nonce, 12);
    g_assert_nonnull (hd);
    g_assert_cmpint (gcry_cipher_decrypt (hd, vault_key, sizeof vault_key, wrapped, 32), ==, 0);
    g_assert_cmpint (gcry_cipher_checktag (hd, tag, 16), ==, 0);
    g_assert_true (memcmp (vault_key, wrapping_key, sizeof vault_key) != 0);
    gcry_cipher_close (hd);
    json_decref (root);
    cleanup_tmp_json (dir, path);
}

int
main (int argc, char **argv)
{
    g_test_init (&argc, &argv, NULL);
    gchar *init_err = init_libs (DEFAULT_MEMLOCK_VALUE);
    g_assert_null (init_err);

    g_test_add_func ("/aegis/v3-groups", test_aegis_v3_groups);
    g_test_add_func ("/aegis/separate-keys", test_aegis_separate_keys);
    g_test_add_func ("/malformed-aegis/missing-entries", test_aegis_missing_entries_rejected);
    g_test_add_func ("/malformed-aegis/bad-scrypt-n", test_aegis_bad_scrypt_n_rejected);
    g_test_add_func ("/malformed-aegis/bad-scrypt-p", test_aegis_bad_scrypt_p_rejected);
    g_test_add_func ("/malformed-aegis/short-hex", test_aegis_short_hex_rejected);
    g_test_add_func ("/malformed-aegis/missing-token-fields", test_aegis_missing_token_fields_skipped);

    return g_test_run ();
}
