#define _GNU_SOURCE
#define _DEFAULT_SOURCE
#include "otp-validation.h"
#include "import-diagnostics.h"
#include "get-providers-data.h"
#include <string.h>
#include <stdlib.h>
#include <glib.h>
#include <glib/gi18n.h>
#include <gio/gio.h>
#include <gcrypt.h>
#include <jansson.h>
#include <time.h>
#include <unistd.h>
#include <uuid/uuid.h>
#include "gquarks.h"
#include "common.h"
#include "file-size.h"
#include "parse-uri.h"


#define AEGIS_NONCE_SIZE  12
#define AEGIS_TAG_SIZE    16
#define AEGIS_SALT_SIZE   32
#define AEGIS_KEY_SIZE    32
#define AEGIS_SCRYPT_MIN_N 1024
/* Keep a crafted backup from forcing a huge scrypt allocation/CPU burn before
 * authentication. Aegis itself uses n=32768, p=1; these bounds leave ample
 * headroom for legitimate vaults while capping n*128*8 at 128 MiB. */
#define AEGIS_SCRYPT_MAX_N 131072
#define AEGIS_SCRYPT_MIN_P 1
#define AEGIS_SCRYPT_MAX_P 16
/* n*p upper bound; prevents trading a small n for a large p to regain the
 * work the n cap removed. */
#define AEGIS_SCRYPT_MAX_WORK 1048576ULL


static GSList   *get_otps_from_plain_backup     (const gchar  *path,
                                                 OtpImportDiagnostics *diagnostics, GError      **err);

static GSList   *get_otps_from_encrypted_backup (const gchar  *path,
                                                 const gchar  *password,
                                                 gint32        max_file_size,
                                                 OtpImportDiagnostics *diagnostics, GError      **err);

static GSList   *parse_aegis_json_data          (const gchar  *data,
                                                 OtpImportDiagnostics *diagnostics, GError      **err);

static gboolean  is_file_otpauth_txt            (const gchar  *file_path,
                                                 GError      **err);

static gchar    *remove_icons_from_db           (const gchar  *decrypted_db,
                                                 gboolean      use_secure_memory);

static gboolean  valid_scrypt_n                 (json_int_t    n);


static gboolean
valid_scrypt_n (json_int_t n)
{
    if (n < AEGIS_SCRYPT_MIN_N || n > AEGIS_SCRYPT_MAX_N)
        return FALSE;
    return (n & (n - 1)) == 0;
}


GSList *
get_aegis_data_full (const gchar     *path,
                const gchar     *password,
                gint32           max_file_size,
                gsize            db_size,
                OtpImportDiagnostics *diagnostics, GError         **err)
{
    int safe_fd = path_open_safe_regular_file (path, err);
    if (safe_fd < 0) {
        return NULL;
    }

    goffset input_size = get_file_size (path);
    if (input_size < 0) {
        /* get_file_size signals failure with -1; added to the unsigned db_size
         * it used to wrap and arm the secmem-budget check with garbage. Same
         * guard as the sibling importers (authpro, twofas, freeotp). */
        g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE,
                     "Could not determine the size of the imported file.");
        close (safe_fd);
        return NULL;
    }
    if (!is_secmem_available ((db_size + input_size)  * SECMEM_REQUIRED_MULTIPLIER, err)) {
        g_autofree gchar *msg = g_strdup_printf (_(
            "Your system's secure memory limit is not enough to securely import the data.\n"
            "You need to increase your system's memlock limit by following the instructions on our "
            "<a href=\"https://github.com/paolostivanin/OTPClient/wiki/Secure-Memory-Limitations\">secure memory wiki page</a>.\n"
            "This requires administrator privileges and is a system-wide setting that OTPClient cannot change automatically."
        ));
        g_clear_error (err);
        g_set_error (err, secmem_alloc_error_gquark (), NO_SECMEM_AVAIL_ERRCODE, "%s", msg);
        close (safe_fd);
        return NULL;
    }

    g_autofree gchar *fd_path = g_strdup_printf ("/proc/self/fd/%d", safe_fd);
    GSList *otps = (password != NULL) ? get_otps_from_encrypted_backup (fd_path, password, max_file_size, diagnostics, err)
                                       : get_otps_from_plain_backup (fd_path, diagnostics, err);
    close (safe_fd);
    return otps;
}


static GSList *
get_otps_from_plain_backup (const gchar  *path,
                           OtpImportDiagnostics *diagnostics, GError      **err)
{
    GSList *otps = NULL;
    if (is_file_otpauth_txt (path, err)) {
        gint32 max_file_size = 0;
        set_memlock_value (&max_file_size);
        otps = get_otpauth_data_full (path, max_file_size, diagnostics, err);
    } else {
        json_error_t j_err;
        json_t *json = json_load_file (path, JSON_DISABLE_EOF_CHECK | JSON_ALLOW_NUL, &j_err);
        if (!json) {
            gchar *msg = g_strconcat ("Error while loading the json file: ", j_err.text, NULL);
            g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE, "%s", msg);
            g_free (msg);
            return NULL;
        }

        gchar *dumped_json = json_dumps (json_object_get (json, "db"), 0);
        json_decref (json);
        if (dumped_json == NULL) {
            g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE, "The Aegis backup does not contain a valid 'db' field.");
            return NULL;
        }
        gchar *cleaned_db = remove_icons_from_db (dumped_json, FALSE);
        gcry_free (dumped_json);

        otps = parse_aegis_json_data (cleaned_db, diagnostics, err);
        g_free (cleaned_db);
    }
    return otps;
}


static GSList *
get_otps_from_encrypted_backup (const gchar          *path,
                                const gchar          *password,
                                gint32                max_file_size,
                                OtpImportDiagnostics *diagnostics, GError              **err)
{
    GSList            *otps          = NULL;
    json_t            *json          = NULL;
    guchar            *salt          = NULL;
    guchar            *enc_key       = NULL;
    guchar            *key_nonce     = NULL;
    guchar            *key_tag       = NULL;
    guchar            *keybuf        = NULL;
    guchar            *master_key    = NULL;
    guchar            *nonce         = NULL;
    guchar            *tag           = NULL;
    guchar            *b64decoded_db = NULL;
    gchar             *decrypted_db  = NULL;
    gchar             *cleaned_db    = NULL;
    gcry_cipher_hd_t   hd            = NULL;
    json_error_t j_err;
    json = json_load_file (path, JSON_DISABLE_EOF_CHECK | JSON_ALLOW_NUL, &j_err);
    if (!json) {
        g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE, "Error while loading the Aegis backup: %s", j_err.text);
        goto cleanup;
    }

    json_t *header = json_object_get (json, "header");
    if (header == NULL) {
        g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE, "Malformed Aegis backup: missing 'header' object.");
        goto cleanup;
    }
    json_t *arr = json_object_get (header, "slots");
    if (arr == NULL) {
        g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE, "Malformed Aegis backup: missing 'slots' array.");
        goto cleanup;
    }

    gint slot_index = 0;
    for (; slot_index < (gint)json_array_size (arr); slot_index++) {
        json_t *j_type = json_object_get (json_array_get (arr, slot_index), "type");
        // Be explicit: json_integer_value(NULL) returns 0 which silently fails
        // to match here, but rely on the type check rather than the magic 0
        // sentinel so future Aegis schema changes don't regress.
        if (j_type != NULL && json_is_integer (j_type) && json_integer_value (j_type) == 1) break;
    }
    if (slot_index >= (gint)json_array_size (arr)) {
        g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE, "No password slot found in the Aegis backup.");
        goto cleanup;
    }

    json_t *wanted_obj = json_array_get (arr, slot_index);
    json_t *n_obj = json_object_get (wanted_obj, "n");
    json_t *p_obj = json_object_get (wanted_obj, "p");
    if (!json_is_integer (n_obj) || !json_is_integer (p_obj) ||
        !valid_scrypt_n (json_integer_value (n_obj)) ||
        json_integer_value (p_obj) < AEGIS_SCRYPT_MIN_P ||
        json_integer_value (p_obj) > AEGIS_SCRYPT_MAX_P ||
        (guint64)json_integer_value (n_obj) * (guint64)json_integer_value (p_obj) > AEGIS_SCRYPT_MAX_WORK) {
        g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE,
                     "Malformed Aegis backup: unsupported scrypt parameters.");
        goto cleanup;
    }
    gint n  = (gint)json_integer_value (n_obj);
    gint p  = (gint)json_integer_value (p_obj);
    salt    = hexstr_to_bytes_exact (json_string_value (json_object_get (wanted_obj, "salt")), AEGIS_SALT_SIZE);
    enc_key = hexstr_to_bytes_exact (json_string_value (json_object_get (wanted_obj, "key")), AEGIS_KEY_SIZE);

    json_t *kp = json_object_get (wanted_obj, "key_params");
    key_nonce  = (kp != NULL) ? hexstr_to_bytes_exact (json_string_value (json_object_get (kp, "nonce")), AEGIS_NONCE_SIZE) : NULL;
    key_tag    = (kp != NULL) ? hexstr_to_bytes_exact (json_string_value (json_object_get (kp, "tag")), AEGIS_TAG_SIZE) : NULL;
    if (salt == NULL || enc_key == NULL || key_nonce == NULL || key_tag == NULL) {
        g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE, "Malformed Aegis backup: missing or invalid hex fields in key slot.");
        goto cleanup;
    }

    json_t *dbp = json_object_get (header, "params");
    if (dbp == NULL) {
        g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE, "Malformed Aegis backup: missing 'params' in header.");
        goto cleanup;
    }

    // The scrypt output unwraps the master key, so it is as sensitive as the
    // master key itself: secure memory keeps it off disk and wipes it on free.
    keybuf = gcry_calloc_secure (AEGIS_KEY_SIZE, 1);
    if (keybuf == NULL) {
        g_set_error (err, secmem_alloc_error_gquark (), SECMEM_ALLOC_ERRCODE,
                     "Couldn't allocate secure memory for the Aegis KDF output.");
        goto cleanup;
    }
    // gcry_kdf_derive expects the password length in BYTES, not Unicode characters.
    if (gcry_kdf_derive (password, strlen (password), GCRY_KDF_SCRYPT, n, salt, AEGIS_SALT_SIZE, p, AEGIS_KEY_SIZE, keybuf) != 0) {
        g_set_error (err, key_deriv_gquark (), KEY_DERIVATION_ERRCODE, "Error while deriving the Aegis decryption key.");
        goto cleanup;
    }

    hd = open_cipher_and_set_data (keybuf, key_nonce, AEGIS_NONCE_SIZE);
    if (hd == NULL) {
        g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE, "Error while opening the Aegis cipher handle.");
        goto cleanup;
    }

    master_key = gcry_calloc_secure (AEGIS_KEY_SIZE, 1);
    if (master_key == NULL) {
        g_set_error (err, secmem_alloc_error_gquark (), SECMEM_ALLOC_ERRCODE,
                     "Couldn't allocate secure memory for the Aegis master key.");
        goto cleanup;
    }
    if (gcry_cipher_decrypt (hd, master_key, AEGIS_KEY_SIZE, enc_key, AEGIS_KEY_SIZE) != 0) {
        g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE, "Error while decrypting the Aegis master key.");
        goto cleanup;
    }
    if (gcry_cipher_checktag (hd, key_tag, AEGIS_TAG_SIZE) != 0) {
        g_set_error (err, bad_tag_gquark (), BAD_TAG_ERRCODE, "Invalid TAG (master key). Either the password is wrong or the file is corrupted.");
        goto cleanup;
    }

    // Done with the key-decrypt cipher; reuse the handle for the database decrypt.
    gcry_cipher_close (hd);
    hd = NULL;

    nonce = hexstr_to_bytes_exact (json_string_value (json_object_get (dbp, "nonce")), AEGIS_NONCE_SIZE);
    tag   = hexstr_to_bytes_exact (json_string_value (json_object_get (dbp, "tag")), AEGIS_TAG_SIZE);
    if (nonce == NULL || tag == NULL) {
        g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE, "Malformed Aegis backup: missing or invalid nonce/tag in database params.");
        goto cleanup;
    }

    hd = open_cipher_and_set_data (master_key, nonce, AEGIS_NONCE_SIZE);
    if (hd == NULL) {
        g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE, "Error while opening the Aegis database cipher handle.");
        goto cleanup;
    }

    gsize out_len;
    const gchar *db_b64 = json_string_value (json_object_get (json, "db"));
    if (db_b64 == NULL) {
        g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE, "Malformed Aegis backup: missing or invalid 'db' field.");
        goto cleanup;
    }
    b64decoded_db = g_base64_decode (db_b64, &out_len);
    if (out_len > (gsize)(max_file_size * SECMEM_SIZE_THRESHOLD_RATIO)) {
        g_set_error (err, file_too_big_gquark (), FILE_TOO_BIG_ERRCODE, FILE_SIZE_SECMEM_MSG);
        goto cleanup;
    }

    json_decref (json);
    json = NULL;

    decrypted_db = gcry_calloc_secure (out_len + 1, 1);
    if (decrypted_db == NULL) {
        g_set_error (err, secmem_alloc_error_gquark (), SECMEM_ALLOC_ERRCODE,
                     "Couldn't allocate %" G_GSIZE_FORMAT " bytes of secure memory for the Aegis database.",
                     out_len);
        goto cleanup;
    }
    if (gcry_cipher_decrypt (hd, decrypted_db, out_len, b64decoded_db, out_len) != 0) {
        g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE, "Error while decrypting the Aegis database.");
        goto cleanup;
    }
    if (gcry_cipher_checktag (hd, tag, AEGIS_TAG_SIZE) != 0) {
        g_set_error (err, bad_tag_gquark (), BAD_TAG_ERRCODE, "Invalid TAG (database). Either the password is wrong or the file is corrupted.");
        goto cleanup;
    }

    cleaned_db = remove_icons_from_db (decrypted_db, TRUE);
    otps = parse_aegis_json_data (cleaned_db, diagnostics, err);

cleanup:
    g_free (salt);
    g_free (enc_key);
    g_free (key_nonce);
    g_free (key_tag);
    g_free (nonce);
    g_free (tag);
    g_free (b64decoded_db);

    if (json != NULL) {
        json_decref (json);
    }

    if (hd != NULL)           gcry_cipher_close (hd);
    if (keybuf != NULL)       gcry_free (keybuf);
    if (master_key != NULL)   gcry_free (master_key);
    if (decrypted_db != NULL) gcry_free (decrypted_db);
    if (cleaned_db != NULL)   gcry_free (cleaned_db);

    return otps;
}


gchar *
export_aegis (const gchar   *export_path,
              const gchar   *password,
              json_t        *json_db_data)
{
    if (password != NULL && password[0] == '\0')
        return g_strdup (_("Encryption password must not be empty."));

    GError *err = NULL;
    json_t *root = NULL;
    json_t *aegis_header_obj = NULL;
    json_t *aegis_db_obj = NULL;
    json_t *array = NULL;
    g_autofree gchar *temp_path = NULL;
    int fd = -1;
    guchar *salt = NULL, *key_nonce = NULL, *key_tag = NULL;
    guchar *db_nonce = NULL, *db_tag = NULL;
    guchar *wrapping_key = NULL, *vault_key = NULL, *enc_master_key = NULL;
    guchar *enc_db = NULL;
    gchar *dumped_db = NULL;
    gchar *b64enc_db = NULL;
    gchar *jbuf = NULL;
    gsize jbuf_size = 0;
    gcry_cipher_hd_t hd = NULL;

    gsize db_size = json_dumpb (json_db_data, NULL, 0, 0);
    if (!is_secmem_available (db_size * SECMEM_REQUIRED_MULTIPLIER, &err)) {
        g_autofree gchar *msg = g_strdup_printf (_(
            "Your system's secure memory limit is not enough to securely export the database.\n"
            "You need to increase your system's memlock limit by following the instructions on our "
            "<a href=\"https://github.com/paolostivanin/OTPClient/wiki/Secure-Memory-Limitations\">secure memory wiki page</a>.\n"
            "This requires administrator privileges and is a system-wide setting that OTPClient cannot change automatically."
        ));
        g_clear_error (&err);
        return g_strdup (msg);
    }

    // set_new for fresh literals throughout: it transfers ownership to the
    // parent so the cleanup at the bottom only needs to decref `root`.
    root = json_object ();
    json_object_set_new (root, "version", json_integer (1));

    aegis_header_obj = json_object ();
    if (password == NULL) {
        json_object_set_new (aegis_header_obj, "slots", json_null ());
        json_object_set_new (aegis_header_obj, "params", json_null ());
    } else {
        json_t *slots_arr = json_array ();
        json_t *slot_1 = json_object ();
        json_array_append_new (slots_arr, slot_1);
        json_object_set_new (slot_1, "type", json_integer (1));

        uuid_t binuuid;
        uuid_generate_random (binuuid);
        gchar *uuid = g_malloc0 (37);
        uuid_unparse_lower (binuuid, uuid);
        json_object_set_new (slot_1, "uuid", json_string (uuid));
        g_free (uuid);

        salt = g_malloc0 (AEGIS_SALT_SIZE);
        gcry_create_nonce (salt, AEGIS_SALT_SIZE);

        key_nonce = g_malloc0 (AEGIS_NONCE_SIZE);
        gcry_create_nonce (key_nonce, AEGIS_NONCE_SIZE);

        /* gcry_random_bytes_secure aborts instead of returning NULL when the
         * secure pool is exhausted, so allocate and fill in two steps. */
        wrapping_key = gcry_calloc_secure (AEGIS_KEY_SIZE, 1);
        vault_key = gcry_calloc_secure (AEGIS_KEY_SIZE, 1);
        if (wrapping_key == NULL || vault_key == NULL) {
            json_decref (slots_arr);
            g_set_error (&err, secmem_alloc_error_gquark (), SECMEM_ALLOC_ERRCODE,
                         "Couldn't allocate secure memory for Aegis encryption keys.");
            goto cleanup_and_exit;
        }
        gcry_randomize (vault_key, AEGIS_KEY_SIZE, GCRY_STRONG_RANDOM);
        // gcry_kdf_derive expects the password length in BYTES, not Unicode characters.
        gpg_error_t gpg_err = gcry_kdf_derive (password, strlen (password), GCRY_KDF_SCRYPT, 32768, salt, AEGIS_SALT_SIZE,  1, AEGIS_KEY_SIZE, wrapping_key);
        if (gpg_err) {
            json_decref (slots_arr);
            g_set_error (&err, key_deriv_gquark (), KEY_DERIVATION_ERRCODE,
                         "Error while deriving the master key: %s/%s",
                         gcry_strsource (gpg_err), gcry_strerror (gpg_err));
            goto cleanup_and_exit;
        }

        hd = open_cipher_and_set_data (wrapping_key, key_nonce, AEGIS_NONCE_SIZE);
        if (hd == NULL) {
            json_decref (slots_arr);
            g_set_error (&err, generic_error_gquark (), GENERIC_ERRCODE,
                         "Couldn't open cipher for master key encryption.");
            goto cleanup_and_exit;
        }

        enc_master_key = gcry_malloc (AEGIS_KEY_SIZE);
        if (enc_master_key == NULL) {
            json_decref (slots_arr);
            gcry_cipher_close (hd);
            hd = NULL;
            g_set_error (&err, secmem_alloc_error_gquark (), SECMEM_ALLOC_ERRCODE,
                         "Couldn't allocate secure memory for the encrypted master key.");
            goto cleanup_and_exit;
        }
        if (gcry_cipher_encrypt (hd, enc_master_key, AEGIS_KEY_SIZE, vault_key, AEGIS_KEY_SIZE)) {
            json_decref (slots_arr);
            gcry_cipher_close (hd);
            hd = NULL;
            g_set_error (&err, generic_error_gquark (), GENERIC_ERRCODE, "Error while encrypting the master key.");
            goto cleanup_and_exit;
        }

        key_tag = g_malloc0 (AEGIS_TAG_SIZE);
        if (gcry_cipher_gettag (hd, key_tag, AEGIS_TAG_SIZE) != 0) {
            json_decref (slots_arr);
            g_set_error_literal (&err, generic_error_gquark (), GENERIC_ERRCODE,
                                 "Could not authenticate the wrapped Aegis vault key.");
            goto cleanup_and_exit;
        }
        gchar *hex_tmp = bytes_to_hexstr (enc_master_key, AEGIS_KEY_SIZE);
        json_object_set_new (slot_1, "key", json_string (hex_tmp));
        g_free (hex_tmp);
        gcry_cipher_close (hd);
        hd = NULL;

        json_t *kp = json_object ();
        hex_tmp = bytes_to_hexstr (key_nonce, AEGIS_NONCE_SIZE);
        json_object_set_new (kp, "nonce", json_string (hex_tmp));
        g_free (hex_tmp);
        hex_tmp = bytes_to_hexstr (key_tag, AEGIS_TAG_SIZE);
        json_object_set_new (kp, "tag", json_string (hex_tmp));
        g_free (hex_tmp);
        json_object_set_new (slot_1, "key_params", kp);
        json_object_set_new (slot_1, "n", json_integer (32768));
        json_object_set_new (slot_1, "r", json_integer (8));
        json_object_set_new (slot_1, "p", json_integer (1));
        hex_tmp = bytes_to_hexstr (salt, AEGIS_SALT_SIZE);
        json_object_set_new (slot_1, "salt", json_string (hex_tmp));
        g_free (hex_tmp);
        json_object_set_new (aegis_header_obj, "slots", slots_arr);

        json_t *db_params_obj = json_object ();
        db_nonce = g_malloc0 (AEGIS_NONCE_SIZE);
        gcry_create_nonce (db_nonce, AEGIS_NONCE_SIZE);
        hex_tmp = bytes_to_hexstr (db_nonce, AEGIS_NONCE_SIZE);
        json_object_set_new (db_params_obj, "nonce", json_string (hex_tmp));
        g_free (hex_tmp);

        db_tag = g_malloc0 (AEGIS_TAG_SIZE);
        // tag is computed after encryption, so we just put a placeholder here
        json_object_set_new (db_params_obj, "tag", json_null ());
        json_object_set_new (aegis_header_obj, "params", db_params_obj);
    }
    json_object_set_new (root, "header", aegis_header_obj);
    aegis_header_obj = NULL;  // ownership transferred to root

    aegis_db_obj = json_object ();
    array = json_array ();
    json_object_set_new (aegis_db_obj, "version", json_integer (2));
    json_object_set_new (aegis_db_obj, "entries", array);
    /* `array` is now owned by aegis_db_obj; keep the local handle so we can
     * append, but DO NOT decref it. */

    json_t *db_obj;
    gsize index;
    json_array_foreach (json_db_data, index, db_obj) {
        const gchar *type_str = json_string_value (json_object_get (db_obj, "type"));
        if (type_str == NULL) {
            g_warning ("Skipping export of OTP entry without 'type' field");
            continue;
        }

        json_t *export_obj = json_object ();
        json_t *info_obj = json_object ();

        const gchar *issuer = json_string_value (json_object_get (db_obj, "issuer"));
        if (issuer != NULL && g_ascii_strcasecmp (issuer, "steam") == 0) {
            json_object_set_new (export_obj, "type", json_string ("steam"));
        } else {
            gchar *type_lower = g_utf8_strdown (type_str, -1);
            json_object_set_new (export_obj, "type", json_string (type_lower));
            g_free (type_lower);
        }

        // json_object_get returns a borrowed ref; use plain set (not set_new)
        // to bump the refcount of the value we don't own.
        json_object_set (export_obj, "name", json_object_get (db_obj, "label"));
        const gchar *issuer_from_db = json_string_value (json_object_get (db_obj, "issuer"));
        if (issuer_from_db != NULL && g_utf8_strlen (issuer_from_db, -1) > 0) {
            json_object_set_new (export_obj, "issuer", json_string (issuer_from_db));
        } else {
            json_object_set_new (export_obj, "issuer", json_null ());
        }

        json_object_set_new (export_obj, "icon", json_null ());

        const gchar *group = json_string_value (json_object_get (db_obj, "group"));
        if (group != NULL)
            json_object_set_new (export_obj, "group", json_string (group));
        else
            json_object_set_new (export_obj, "group", json_null ());

        json_object_set (info_obj, "secret", json_object_get (db_obj, "secret"));
        json_object_set (info_obj, "digits", json_object_get (db_obj, "digits"));
        json_object_set (info_obj, "algo", json_object_get (db_obj, "algo"));
        if (g_ascii_strcasecmp (type_str, "TOTP") == 0) {
            json_object_set (info_obj, "period", json_object_get (db_obj, "period"));
        } else {
            json_object_set (info_obj, "counter", json_object_get (db_obj, "counter"));
        }

        json_object_set_new (export_obj, "info", info_obj);

        json_array_append_new (array, export_obj);
    }

    if (password != NULL) {
        hd = open_cipher_and_set_data (vault_key, db_nonce, AEGIS_NONCE_SIZE);
        if (hd == NULL) {
            g_set_error (&err, generic_error_gquark (), GENERIC_ERRCODE,
                         "Couldn't open cipher for database encryption.");
            goto cleanup_and_exit;
        }
        db_size = json_dumpb (aegis_db_obj, NULL, 0, 0);
        if (db_size == 0) {
            g_set_error (&err, generic_error_gquark (), GENERIC_ERRCODE,
                         "Couldn't determine serialized database size.");
            goto cleanup_and_exit;
        }
        enc_db = g_malloc0 (db_size);
        // M3: dumped_db holds plaintext OTP secrets - keep it in secure memory
        // so it can't be paged to swap.
        dumped_db = gcry_calloc_secure (db_size, 1);
        if (dumped_db == NULL) {
            g_set_error (&err, secmem_alloc_error_gquark (), SECMEM_ALLOC_ERRCODE,
                         "Couldn't allocate secure memory for the serialized database.");
            goto cleanup_and_exit;
        }
        if (json_dumpb (aegis_db_obj, dumped_db, db_size, 0) != db_size) {
            /* The allocation above trusted the first dump's size; a failed
             * second dump returns 0 and the zeroed buffer would be encrypted
             * and exported as a "successful" corrupt payload. */
            g_set_error (&err, generic_error_gquark (), GENERIC_ERRCODE,
                         "Couldn't serialize the database into a buffer.");
            goto cleanup_and_exit;
        }
        if (gcry_cipher_encrypt (hd, enc_db, db_size, dumped_db, db_size)) {
            g_set_error (&err, generic_error_gquark (), GENERIC_ERRCODE, "Error while encrypting the database.");
            goto cleanup_and_exit;
        }
        if (gcry_cipher_gettag (hd, db_tag, AEGIS_TAG_SIZE) != 0) {
            g_set_error_literal (&err, generic_error_gquark (), GENERIC_ERRCODE,
                                 "Could not authenticate the encrypted Aegis vault.");
            goto cleanup_and_exit;
        }
        // root owns aegis_header_obj at this point; reach in via root.
        json_t *db_params = json_object_get (json_object_get (root, "header"), "params");
        gchar *tag_hex = bytes_to_hexstr (db_tag, AEGIS_TAG_SIZE);
        json_object_set_new (db_params, "tag", json_string (tag_hex));
        g_free (tag_hex);
        b64enc_db = g_base64_encode (enc_db, db_size);
        json_object_set_new (root, "db", json_string (b64enc_db));
        // aegis_db_obj has now been replaced under root["db"]; the parent
        // dropped its reference, so our local handle is the only one left and
        // it'll be decref'd at cleanup_and_exit.
    } else {
        json_object_set_new (root, "db", aegis_db_obj);
        aegis_db_obj = NULL;  // ownership transferred
    }

    fd = open_staged_file (export_path, &temp_path, &err);
    if (fd < 0)
        goto cleanup_and_exit;

    jbuf_size = json_dumpb (root, NULL, 0, JSON_COMPACT);
    if (jbuf_size == 0) {
        g_set_error (&err, generic_error_gquark (), GENERIC_ERRCODE,
                     "Couldn't determine serialized root size.");
        goto cleanup_and_exit;
    }
    jbuf = g_malloc0 (jbuf_size);
    if (json_dumpb (root, jbuf, jbuf_size, JSON_COMPACT) != jbuf_size) {
        g_set_error (&err, generic_error_gquark (), GENERIC_ERRCODE, "couldn't dump json data to buffer");
        goto cleanup_and_exit;
    }
    if (!write_all_fd (fd, jbuf, jbuf_size, &err)) {
        goto cleanup_and_exit;
    }

cleanup_and_exit:
    if (jbuf != NULL) {
        explicit_bzero (jbuf, jbuf_size);
        g_free (jbuf);
    }
    g_free (b64enc_db);
    g_free (enc_db);
    if (dumped_db != NULL) {
        explicit_bzero (dumped_db, db_size);
        gcry_free (dumped_db);
    }
    if (hd != NULL) gcry_cipher_close (hd);
    if (wrapping_key != NULL) {
        explicit_bzero (wrapping_key, AEGIS_KEY_SIZE);
        gcry_free (wrapping_key);
    }
    gcry_free (vault_key);
    if (enc_master_key != NULL) gcry_free (enc_master_key);
    g_free (key_nonce);
    g_free (key_tag);
    g_free (db_nonce);
    g_free (db_tag);
    g_free (salt);
    if (aegis_db_obj != NULL) json_decref (aegis_db_obj);  // only when not transferred
    if (aegis_header_obj != NULL) json_decref (aegis_header_obj);
    if (root != NULL) json_decref (root);
    finish_staged_file (fd, temp_path, export_path, &err);

    gchar *ret = (err != NULL ? g_strdup (err->message) : NULL);
    g_clear_error (&err);
    return ret;
}


static GSList *
parse_aegis_json_data (const gchar *data,
                       OtpImportDiagnostics *diagnostics, GError     **err)
{
    json_error_t jerr;
    json_t *root = json_loads (data, JSON_DISABLE_EOF_CHECK | JSON_ALLOW_NUL, &jerr);
    if (root == NULL) {
        g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE, "%s", jerr.text);
        return NULL;
    }

    json_t *array = json_object_get (root, "entries");
    if (!json_is_array (array)) {
        g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE, "Malformed Aegis backup: missing 'entries' array.");
        json_decref (root);
        return NULL;
    }

    /* The strings in this lookup belong to the decoded vault. */
    g_autoptr (GHashTable) group_names = g_hash_table_new (g_str_hash, g_str_equal);
    gsize index;
    json_t *group;
    json_array_foreach (json_object_get (root, "groups"), index, group) {
        const gchar *id = json_string_value (json_object_get (group, "uuid"));
        const gchar *name = json_string_value (json_object_get (group, "name"));
        if (id != NULL && name != NULL && name[0] != '\0')
            g_hash_table_insert (group_names, (gpointer) id, (gpointer) name);
    }

    GSList *otps = NULL;
    for (guint i = 0; i < json_array_size (array); i++) {
        json_t *obj = json_array_get (array, i);

        otp_t *otp = g_new0 (otp_t, 1);
        otp->issuer = g_strdup (json_string_value (json_object_get (obj, "issuer")));
        otp->account_name = g_strdup (json_string_value (json_object_get (obj, "name")));

        json_t *info_obj = json_object_get (obj, "info");
        if (info_obj == NULL) {
            g_printerr ("Skipping malformed Aegis entry (missing 'info' object)\n");
            g_free (otp->issuer);
            g_free (otp->account_name);
            g_free (otp);
            otp_import_diagnostics_add (diagnostics, i, _("Missing required Aegis token fields."));
            continue;
        }
        otp->secret = secure_strdup (json_string_value (json_object_get (info_obj, "secret")));
        otp->digits = (guint32) json_integer_value (json_object_get(info_obj, "digits"));

        gboolean skip = FALSE;
        const gchar *type = json_string_value (json_object_get (obj, "type"));
        if (type == NULL) {
            g_printerr ("Skipping token due to missing type field\n");
            skip = TRUE;
        } else if (g_ascii_strcasecmp (type, "TOTP") == 0) {
            otp->type = g_strdup (type);
            otp->period = (guint32)json_integer_value (json_object_get (info_obj, "period"));
        } else if (g_ascii_strcasecmp (type, "HOTP") == 0) {
            otp->type = g_strdup (type);
            otp->counter = json_integer_value (json_object_get (info_obj, "counter"));
        } else if (g_ascii_strcasecmp (type, "Steam") == 0) {
            otp->type = g_strdup ("TOTP");
            otp->period = (guint32)json_integer_value (json_object_get (info_obj, "period"));
            if (otp->period == 0) {
                // Aegis exported backup for Steam might not contain the period field,
                otp->period = 30;
            }
            g_free (otp->issuer);
            otp->issuer = g_strdup ("Steam");
        } else {
            g_printerr ("Skipping token due to unsupported type: %s\n", type);
            skip = TRUE;
        }

        const gchar *algo = json_string_value (json_object_get (info_obj, "algo"));
        if (algo == NULL) {
            g_printerr ("Skipping token due to missing algo field\n");
            skip = TRUE;
        } else if (g_ascii_strcasecmp (algo, "SHA1") == 0 ||
            g_ascii_strcasecmp (algo, "SHA256") == 0 ||
            g_ascii_strcasecmp (algo, "SHA512") == 0) {
                otp->algo = g_ascii_strup (algo, -1);
        } else {
            g_printerr ("Skipping token due to unsupported algo: %s\n", algo);
            skip = TRUE;
        }

        GError *validation_error = NULL;
        otp_repair_anonymous_import_token (otp, i);
        if (!skip && !otp_validate_import_token (otp, &validation_error))
            skip = TRUE;
        if (skip)
            otp_import_diagnostics_add (diagnostics, i, validation_error != NULL
                ? validation_error->message : _("Missing or unsupported token type/algorithm."));
        g_clear_error (&validation_error);
        if (!skip) {
            json_t *memberships = json_object_get (obj, "groups");
            if (json_is_array (memberships)) {
                gboolean lost_membership = FALSE;
                json_t *member;
                json_array_foreach (memberships, index, member) {
                    const gchar *id = json_string_value (member);
                    const gchar *name = id ? g_hash_table_lookup (group_names, id) : NULL;
                    /* Unnamed or unknown groups carry nothing to keep, and a
                     * repeat of the group already chosen loses nothing. */
                    if (name == NULL)
                        continue;
                    if (otp->group == NULL)
                        otp->group = g_strdup (name);
                    else if (g_strcmp0 (otp->group, name) != 0)
                        lost_membership = TRUE;
                }
                if (lost_membership)
                    otp_import_diagnostics_note (diagnostics, i,
                        _("Some Aegis group memberships could not be retained. OTPClient supports one group per token."));
            } else {
                otp->group = g_strdup (json_string_value (json_object_get (obj, "group")));
            }
            otps = g_slist_prepend (otps, otp);
        } else {
            gcry_free (otp->secret);
            g_free (otp->issuer);
            g_free (otp->account_name);
            g_free (otp->algo);
            g_free (otp->type);
            g_free (otp);
        }
    }

    json_decref (root);

    return g_slist_reverse (otps);
}


static gboolean
is_file_otpauth_txt (const gchar  *file_path,
                     GError      **err)
{
    gboolean result = FALSE;

    GFile *file = g_file_new_for_path (file_path);
    GFileInputStream *input_stream = g_file_read (file, NULL, err);
    if (input_stream == NULL) {
        if (err != NULL && *err == NULL)
            g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE,
                         "Could not open the file to inspect its format.");
        g_object_unref (file);
        return result;
    }

    const gchar *expected_string = "otpauth://";
    gsize expected_string_len = g_utf8_strlen (expected_string, -1);
    gchar buffer[expected_string_len + 1];
    gsize bytes_read = 0;
    if (g_input_stream_read_all (G_INPUT_STREAM(input_stream), buffer, expected_string_len,
                                 &bytes_read, NULL, err) &&
        bytes_read == expected_string_len) {
        buffer[expected_string_len] = '\0';
        result = (g_ascii_strcasecmp (buffer, expected_string) == 0);
    }
    g_object_unref (input_stream);
    g_object_unref (file);

    return result;
}


static gchar *
remove_icons_from_db (const gchar *decrypted_db,
                      gboolean     use_secure_memory)
{
    typedef gchar* (*StrDupFunc)(const gchar*);
    StrDupFunc strdup_func = use_secure_memory == TRUE ? secure_strdup : g_strdup;

    // we remove the icon field (and the icon_mime while at it too) because it uses lots of secure memory for nothing
    GRegex *regex = g_regex_new (".*\"icon\":(\\s)*\".*\",\\n|.*\"icon_mime\":(\\s)*\".*\",\\n", G_REGEX_MULTILINE, 0, NULL);
    gchar *regex_result = g_regex_replace (regex, decrypted_db, -1, 0, "", 0, NULL);
    gchar *cleaned_db = strdup_func (regex_result);
    g_free (regex_result);
    g_regex_unref (regex);

    return cleaned_db;
}

GSList *
get_aegis_data (const gchar *path, const gchar *password, gint32 max_file_size, gsize db_size, GError **err)
{
    return get_aegis_data_full (path, password, max_file_size, db_size, NULL, err);
}
