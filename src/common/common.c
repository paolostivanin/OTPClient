#define _GNU_SOURCE
#include <glib.h>
#include <glib/gstdio.h>
#include <glib/gi18n.h>
#include <gio/gio.h>
#include <sys/resource.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <stdlib.h>
#include <cotp.h>
#include "gcrypt.h"
#include "jansson.h"
#include "common.h"
#include "file-size.h"
#include "gquarks.h"
#include "import-diagnostics.h"

OtpImportDiagnostics *
otp_import_diagnostics_new (void)
{
    OtpImportDiagnostics *diagnostics = g_new0 (OtpImportDiagnostics, 1);
    diagnostics->issues = g_ptr_array_new_with_free_func (g_free);
    return diagnostics;
}

void
otp_import_diagnostics_free (OtpImportDiagnostics *diagnostics)
{
    if (diagnostics == NULL) return;
    g_ptr_array_unref (diagnostics->issues);
    g_free (diagnostics);
}

/* A 50 MB file of junk lines is millions of skipped entries, one diagnostic
 * string each, all concatenated into a single label nobody can read. Keep the
 * first few, which is as much as anyone looks at, and count the rest. */
#define MAX_REPORTED_ISSUES 50

void
otp_import_diagnostics_note (OtpImportDiagnostics *diagnostics, guint source_index,
                             const gchar *reason)
{
    if (diagnostics == NULL) return;
    if (diagnostics->issues->len >= MAX_REPORTED_ISSUES) {
        diagnostics->omitted++;
        return;
    }
    g_ptr_array_add (diagnostics->issues,
                     g_strdup_printf (_("Entry %u: %s"), source_index + 1, reason));
}

void
otp_import_diagnostics_add (OtpImportDiagnostics *diagnostics, guint source_index,
                            const gchar *reason)
{
    if (diagnostics == NULL) return;
    diagnostics->skipped_invalid++;
    otp_import_diagnostics_note (diagnostics, source_index, reason);
}

gchar *
otp_import_diagnostics_format (const OtpImportDiagnostics *diagnostics)
{
    GString *text = g_string_new (NULL);
    if (diagnostics != NULL) {
        for (guint i = 0; i < diagnostics->issues->len; i++) {
            if (i > 0) g_string_append_c (text, '\n');
            g_string_append (text, g_ptr_array_index (diagnostics->issues, i));
        }
        guint not_listed = diagnostics->omitted;
        if (not_listed > 0) {
            if (text->len > 0) g_string_append_c (text, '\n');
            g_string_append_printf (text, _("... and %u more."), not_listed);
        }
    }
    return g_string_free (text, FALSE);
}


gint32
secmem_pool_from_limits (guint64  memlock_budget,
                         gint32  *memlock_value)
{
    // Enough room for our full default pool plus headroom for GTK/libadwaita's
    // password-entry secure buffer: hand out the default and report OK.
    if (memlock_budget >= (guint64) DEFAULT_MEMLOCK_VALUE + SECMEM_HEADROOM_VALUE) {
        *memlock_value = DEFAULT_MEMLOCK_VALUE;
        return MEMLOCK_OK;
    }

    // Tighter budget: shrink our pool by SECMEM_HEADROOM_VALUE so the kernel still
    // has locked-memory budget left for GTK's 16 KiB GtkPasswordEntryBuffer block
    // (otherwise the app itself starves GTK and the unlock field can't be locked).
    // If the budget is so small that reserving headroom would drop us below the
    // floor, take what we can and let GTK warn rather than crippling ourselves.
    if (memlock_budget > (guint64) SECMEM_HEADROOM_VALUE + MIN_SECMEM_POOL_VALUE) {
        *memlock_value = (gint32) (memlock_budget - SECMEM_HEADROOM_VALUE);
    } else {
        *memlock_value = (gint32) memlock_budget;
    }
    return MEMLOCK_TOO_LOW;
}


gint32
set_memlock_value (gint32 *memlock_value)
{
    struct rlimit r;
    if (getrlimit (RLIMIT_MEMLOCK, &r) == -1) {
        // if memlock cannot be retrieved, return an error
        return MEMLOCK_ERR;
    }

    // Best-effort: raise the soft limit toward the hard limit so both our libgcrypt
    // pool and GTK/libadwaita's password-entry secure buffer can be locked.
    // Unprivileged processes may raise the soft limit up to the hard limit; ignore
    // failures and fall back to whatever the kernel currently reports.
    if (r.rlim_cur != RLIM_INFINITY && r.rlim_cur < r.rlim_max) {
        struct rlimit raised = r;
        raised.rlim_cur = r.rlim_max;
        if (setrlimit (RLIMIT_MEMLOCK, &raised) == 0) {
            r = raised;
        }
    }

    return secmem_pool_from_limits ((guint64) r.rlim_cur, memlock_value);
}


gchar *
init_libs (gint32 max_file_size)
{
    // Prevent secrets from leaking into core dumps if the process crashes.
    // Best-effort: a failure here is non-fatal but worth a warning.
    if (prctl (PR_SET_DUMPABLE, 0, 0, 0, 0) != 0) {
        g_warning ("Failed to disable core dumps via PR_SET_DUMPABLE; secrets may leak on crash.");
    }
    struct rlimit core_limit = { 0, 0 };
    if (setrlimit (RLIMIT_CORE, &core_limit) != 0) {
        g_warning ("Failed to set RLIMIT_CORE to 0; core dumps may still be produced on crash.");
    }

    gcry_control(GCRYCTL_SET_PREFERRED_RNG_TYPE, GCRY_RNG_TYPE_SYSTEM);
    if (!gcry_check_version ("1.10.1")) {
        return g_strdup ("The required version of GCrypt is 1.10.1 or greater.");
    }

    if (gcry_control (GCRYCTL_INIT_SECMEM, max_file_size, 0)) {
        return g_strdup ("Couldn't initialize secure memory.\n");
    }
    gcry_control (GCRYCTL_INITIALIZATION_FINISHED, 0);

    json_set_alloc_funcs (gcry_malloc_secure, gcry_free);

    return NULL;
}


gint
get_algo_int_from_str (const gchar *algo)
{
    /* Case-insensitive like otp_validate_token_object: the validator accepts
     * "sha256", so falling back to SHA1 for it would generate wrong codes. */
    if (algo != NULL && g_ascii_strcasecmp (algo, "SHA1") == 0)
        return COTP_SHA1;
    if (algo != NULL && g_ascii_strcasecmp (algo, "SHA256") == 0)
        return COTP_SHA256;
    if (algo != NULL && g_ascii_strcasecmp (algo, "SHA512") == 0)
        return COTP_SHA512;
    g_warning ("Unknown OTP algorithm '%s'; defaulting to SHA1.",
               algo != NULL ? algo : "(null)");
    return COTP_SHA1;
}


gchar *
secure_strdup (const gchar *src)
{
    if (src == NULL) {
        return NULL;
    }
    size_t len = strlen (src);
    gchar *sec_buf = gcry_calloc_secure (len + 1, 1);
    if (sec_buf == NULL) {
        return NULL;
    }
    memcpy (sec_buf, src, len + 1);
    return sec_buf;
}

void
sensitive_free (gchar *value)
{
    if (value == NULL)
        return;
    explicit_bzero (value, strlen (value));
    free (value);
}

void
sensitive_g_free (gchar *value)
{
    if (value == NULL)
        return;
    explicit_bzero (value, strlen (value));
    g_free (value);
}

void
sensitive_secure_free (gchar *value)
{
    if (value == NULL)
        return;
    explicit_bzero (value, strlen (value));
    gcry_free (value);
}


guchar *
hexstr_to_bytes (const gchar *hexstr)
{
    if (hexstr == NULL) {
        return NULL;
    }
    // Hex strings should be ASCII; use strlen, not g_utf8_strlen
    size_t len = strlen (hexstr);
    if (len == 0 || (len % 2) != 0) {
        return NULL;
    }

    size_t out_len = len / 2;
    guchar *bytes = (guchar *) g_malloc (out_len + 1);
    if (bytes == NULL) {
        return NULL;
    }

    for (size_t i = 0, j = 0; j < out_len; i += 2, j++) {
        int hi = g_ascii_xdigit_value (hexstr[i]);
        int lo = g_ascii_xdigit_value (hexstr[i + 1]);
        if (hi < 0 || lo < 0) {
            g_free (bytes);
            return NULL;
        }
        bytes[j] = (guchar) ((hi << 4) | lo);
    }
    bytes[out_len] = '\0';
    return bytes;
}


guchar *
hexstr_to_bytes_exact (const gchar *hexstr,
                       gsize        expected_len)
{
    if (hexstr == NULL)
        return NULL;

    size_t hex_len = strlen (hexstr);
    if (expected_len > (G_MAXSIZE / 2) || hex_len != expected_len * 2)
        return NULL;

    return hexstr_to_bytes (hexstr);
}


gchar *
bytes_to_hexstr (const guchar *data, size_t datalen)
{
    gchar hex_str[]= "0123456789abcdef";

    if (data == NULL && datalen > 0) {
        return NULL;
    }
    if (datalen > (G_MAXSIZE - 1) / 2) {
        return NULL;
    }

    gchar *result = g_malloc0(datalen * 2 + 1);
    if (result == NULL) {
        g_printerr ("Error while allocating memory for bytes_to_hexstr.\n");
        return result;
    }

    for (guint i = 0; i < datalen; i++)
    {
        result[i * 2 + 0] = hex_str[(data[i] >> 4) & 0x0F];
        result[i * 2 + 1] = hex_str[(data[i]     ) & 0x0F];
    }

    result[datalen * 2] = 0;

    return result;
}


gcry_cipher_hd_t
open_cipher_and_set_data (guchar *derived_key,
                          guchar *iv,
                          gsize   iv_len)
{
    gcry_cipher_hd_t hd;
    gpg_error_t gpg_err = gcry_cipher_open (&hd, GCRY_CIPHER_AES256, GCRY_CIPHER_MODE_GCM, GCRY_CIPHER_SECURE);
    if (gpg_err) {
        g_printerr ("%s\n", _("Error while opening the cipher handle."));
        return NULL;
    }

    gpg_err = gcry_cipher_setkey (hd, derived_key, gcry_cipher_get_algo_keylen (GCRY_CIPHER_AES256));
    if (gpg_err) {
        g_printerr ("%s\n", _("Error while setting the cipher key."));
        gcry_cipher_close (hd);
        return NULL;
    }

    gpg_err = gcry_cipher_setiv (hd, iv, iv_len);
    if (gpg_err) {
        g_printerr ("%s\n", _("Error while setting the cipher iv."));
        gcry_cipher_close (hd);
        return NULL;
    }

    return hd;
}


guchar *
get_authpro_derived_key (const gchar *password,
                         const guchar *salt)
{
    guchar *derived_key = gcry_malloc_secure (32);
    if (derived_key == NULL) {
        return NULL;
    }
    // taglen, iterations, memory_cost (65536=64MiB), parallelism
    const unsigned long params[4] = {32, 3, 65536, 4};
    gcry_kdf_hd_t hd;
    // gcry_kdf_open expects the password length in BYTES, not Unicode characters.
    if (gcry_kdf_open (&hd, GCRY_KDF_ARGON2, GCRY_KDF_ARGON2ID,
                       params, 4,
                       password, strlen (password),
                       salt, AUTHPRO_SALT_TAG,
                       NULL, 0, NULL, 0) != GPG_ERR_NO_ERROR) {
        g_printerr ("Error while opening the KDF handler\n");
        gcry_free (derived_key);
        return NULL;
    }
    if (gcry_kdf_compute (hd, NULL) != GPG_ERR_NO_ERROR) {
        g_printerr ("Error while computing the KDF\n");
        gcry_free (derived_key);
        gcry_kdf_close (hd);
        return NULL;
    }
    if (gcry_kdf_final (hd, 32, derived_key) != GPG_ERR_NO_ERROR) {
        g_printerr ("Error while finalizing the KDF handler\n");
        gcry_free (derived_key);
        gcry_kdf_close (hd);
        return NULL;
    }

    gcry_kdf_close (hd);

    return derived_key;
}


gchar *
get_data_from_encrypted_backup (const gchar       *path,
                                const gchar       *password,
                                gint32             max_file_size,
                                gint32             provider,
                                GFile             *in_file,
                                GFileInputStream  *in_stream,
                                GError           **err)
{
    gint32 salt_size = 0, iv_size = 0, tag_size = 0;
    switch (provider) {
        case AUTHPRO:
            salt_size = tag_size = AUTHPRO_SALT_TAG;
            iv_size = AUTHPRO_IV;
            break;
    }

    g_autofree guchar *salt = g_malloc0 (salt_size);
    gsize bytes_done = 0;
    if (!g_input_stream_read_all (G_INPUT_STREAM (in_stream), salt, salt_size,
                                  &bytes_done, NULL, err) ||
        bytes_done != (gsize) salt_size) {
        if (err != NULL && *err == NULL)
            g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE, "Short read while reading encrypted backup salt.");
        g_object_unref (in_stream);
        g_object_unref (in_file);
        return NULL;
    }

    g_autofree guchar *iv = g_malloc0 (iv_size);
    if (!g_input_stream_read_all (G_INPUT_STREAM (in_stream), iv, iv_size,
                                  &bytes_done, NULL, err) ||
        bytes_done != (gsize) iv_size) {
        if (err != NULL && *err == NULL)
            g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE, "Short read while reading encrypted backup IV.");
        g_object_unref (in_stream);
        g_object_unref (in_file);
        return NULL;
    }

    goffset input_file_size = get_file_size (path);
    gint32 offset = 0;
    switch (provider) {
        case AUTHPRO:
            // 16 is the size of the header
            offset = 16;
            break;
    }
    // Validate size in signed math BEFORE casting to gsize. A truncated or
    // tampered backup with input_file_size < (offset+salt+iv+tag+1) would
    // otherwise produce a huge unsigned enc_buf_size that bypasses the
    // "non-encrypted" check and either OOM-aborts g_malloc0 or produces a
    // misleading "file too big" error.
    goffset min_size = (goffset) offset + salt_size + iv_size + tag_size + 1;
    if (input_file_size < min_size) {
        g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE,
                     "Selected file is too small to be a valid encrypted backup (got %" G_GOFFSET_FORMAT " bytes, need at least %" G_GOFFSET_FORMAT ").",
                     input_file_size, min_size);
        g_object_unref (in_stream);
        g_object_unref (in_file);
        return NULL;
    }
    goffset payload_size = input_file_size - offset - salt_size - iv_size - tag_size;
    if (payload_size > max_file_size) {
        g_object_unref (in_stream);
        g_object_unref (in_file);
        g_set_error (err, file_too_big_gquark (), FILE_TOO_BIG_ERRCODE, FILE_SIZE_SECMEM_MSG);
        return NULL;
    }
    gsize enc_buf_size = (gsize) payload_size;

    if (!g_seekable_seek (G_SEEKABLE (in_stream), input_file_size - tag_size, G_SEEK_SET, NULL, err)) {
        g_object_unref (in_stream);
        g_object_unref (in_file);
        return NULL;
    }
    g_autofree guchar *tag = g_malloc0 (tag_size);
    if (!g_input_stream_read_all (G_INPUT_STREAM (in_stream), tag, tag_size,
                                  &bytes_done, NULL, err) ||
        bytes_done != (gsize) tag_size) {
        if (err != NULL && *err == NULL)
            g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE, "Short read while reading encrypted backup tag.");
        g_object_unref (in_stream);
        g_object_unref (in_file);
        return NULL;
    }

    guchar *enc_buf = g_malloc0 (enc_buf_size);
    if (!g_seekable_seek (G_SEEKABLE(in_stream), offset + salt_size + iv_size, G_SEEK_SET, NULL, err)) {
        g_object_unref (in_stream);
        g_object_unref (in_file);
        g_free (enc_buf);
        return NULL;
    }
    if (!g_input_stream_read_all (G_INPUT_STREAM (in_stream), enc_buf, enc_buf_size,
                                  &bytes_done, NULL, err) ||
        bytes_done != enc_buf_size) {
        if (err != NULL && *err == NULL)
            g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE, "Short read while reading encrypted backup payload.");
        g_object_unref (in_stream);
        g_object_unref (in_file);
        g_free (enc_buf);
        return NULL;
    }
    g_object_unref (in_stream);
    g_object_unref (in_file);

    guchar *derived_key = NULL;
    switch (provider) {
        case AUTHPRO:
            derived_key = get_authpro_derived_key (password, salt);
            break;
    }

    if (derived_key == NULL) {
        g_free (enc_buf);
        return NULL;
    }

    gcry_cipher_hd_t hd = open_cipher_and_set_data (derived_key, iv, iv_size);
    if (hd == NULL) {
        gcry_free (derived_key);
        g_free (enc_buf);
        return NULL;
    }

    gchar *decrypted_data = gcry_calloc_secure (enc_buf_size + 1, 1);
    if (decrypted_data == NULL) {
        g_set_error (err, secmem_alloc_error_gquark (), SECMEM_ALLOC_ERRCODE,
                     "Couldn't allocate %" G_GSIZE_FORMAT " bytes of secure memory for decryption.",
                     enc_buf_size);
        gcry_cipher_close (hd);
        g_free (enc_buf);
        gcry_free (derived_key);
        return NULL;
    }
    gpg_error_t gpg_err = gcry_cipher_decrypt (hd, decrypted_data, enc_buf_size, enc_buf, enc_buf_size);
    if (gpg_err) {
        g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE,
                     "Decryption failed: %s/%s", gcry_strsource (gpg_err), gcry_strerror (gpg_err));
        g_free (enc_buf);
        gcry_free (derived_key);
        gcry_free (decrypted_data);
        gcry_cipher_close (hd);
        return NULL;
    }
    // Check for any tag-verification error, not just CHECKSUM. A non-CHECKSUM
    // failure (INV_LENGTH, NO_KEY, ...) would otherwise fall through and we'd
    // return unverified plaintext as if it were authentic.
    gpg_error_t tag_err = gcry_cipher_checktag (hd, tag, tag_size);
    if (tag_err != GPG_ERR_NO_ERROR) {
        if (gcry_err_code (tag_err) == GPG_ERR_CHECKSUM) {
            g_set_error (err, bad_tag_gquark (), BAD_TAG_ERRCODE, "Either the file is corrupted or the password is wrong");
        } else {
            g_set_error (err, bad_tag_gquark (), BAD_TAG_ERRCODE,
                         "Tag verification failed: %s/%s", gcry_strsource (tag_err), gcry_strerror (tag_err));
        }
        gcry_cipher_close (hd);
        g_free (enc_buf);
        gcry_free (derived_key);
        gcry_free (decrypted_data);
        return NULL;
    }

    gcry_cipher_close (hd);
    gcry_free (derived_key);
    g_free (enc_buf);

    return decrypted_data;
}


static guint32
jenkins_one_at_a_time_hash (const gchar *key, gsize len)
{
    guint32 hash, i;
    for (hash = i = 0; i < len; ++i) {
        hash += key[i];
        hash += (hash << 10);
        hash ^= (hash >> 6);
    }
    hash += (hash << 3);
    hash ^= (hash >> 11);
    hash += (hash << 15);

    return hash;
}


guint32
json_object_get_hash (json_t *obj)
{
    // GString grows as needed, so a long label/issuer no longer gets truncated
    // and inflates the collision rate of the 32-bit jenkins hash. The hash is
    // still only used as a fast first-pass filter - db_import_otps breaks ties
    // with json_equal so a colliding-but-distinct entry isn't silently dropped.
    static const gchar * const string_fields[] = {
        "type", "label", "issuer", "algo", "secret"
    };
    /* Size the buffer for everything it will hold. A GString that outgrows its
     * allocation frees the old block without wiping it, and that block holds
     * the secret. The three integer fields add at most 20 characters each. */
    gsize needed = 64;
    for (guint i = 0; i < G_N_ELEMENTS (string_fields); i++) {
        const gchar *value = json_string_value (json_object_get (obj, string_fields[i]));
        needed += value != NULL ? strlen (value) : 0;
    }
    GString *tmp_string = g_string_sized_new (needed);
    /* JSON object equality ignores insertion order. Hash token fields in a
     * fixed order so equal tokens always reach the same equality bucket.
     * Group and extension fields may collide; callers resolve those with
     * json_equal before treating an entry as a duplicate. */
    static const gchar * const fields[] = {
        "type", "label", "issuer", "digits", "algo", "secret", "period", "counter"
    };
    for (guint i = 0; i < G_N_ELEMENTS (fields); i++) {
        const gchar *key = fields[i];
        json_t *value = json_object_get (obj, key);
        if (g_strcmp0 (key, "period") == 0 || g_strcmp0 (key, "counter") == 0 || g_strcmp0 (key, "digits") == 0) {
            json_int_t v = json_integer_value (value);
            g_string_append_printf (tmp_string, "%" G_GINT64_FORMAT, (gint64) v);
        } else {
            const gchar *str_val = json_string_value (value);
            if (str_val != NULL)
                g_string_append (tmp_string, str_val);
        }
    }

    guint32 hash = jenkins_one_at_a_time_hash (tmp_string->str, tmp_string->len + 1);

    // Wipe before free: tmp_string holds the OTP secret as part of the hashed
    // material. GString uses regular g_malloc, so explicit_bzero is needed to
    // avoid leaving secret bytes on the freed heap page.
    if (tmp_string->str != NULL && tmp_string->allocated_len > 0)
        explicit_bzero (tmp_string->str, tmp_string->allocated_len);
    g_string_free (tmp_string, TRUE);

    return hash;
}


void
free_otps_gslist (GSList *otps)
{
    for (GSList *l = otps; l != NULL; l = l->next) {
        otp_t *otp_data = l->data;
        if (otp_data == NULL)
            continue;
        g_free (otp_data->type);
        g_free (otp_data->algo);
        g_free (otp_data->account_name);
        g_free (otp_data->issuer);
        gcry_free (otp_data->secret);
        g_free (otp_data->group);
        // The struct itself is heap-allocated by every producer (parse-uri
        // via g_memdup2, importers via g_new0). Freeing only the inner fields
        // leaked sizeof(otp_t) per parsed token on every URI / import.
        g_free (otp_data);
    }
    g_slist_free (otps);
}


json_t *
build_json_obj (const gchar *type,
                const gchar *acc_label,
                const gchar *acc_iss,
                const gchar *acc_key,
                guint        digits,
                const gchar *algo,
                guint        period,
                guint64      ctr,
                const gchar *group)
{
    // set_new (not set) for fresh literals: set increments the refcount, but
    // these literals have no local handle to decref afterwards, so the extra
    // reference would leak when the parent object is eventually freed. Jansson
    // consumes the value even when it fails, so on failure we only decref the
    // parent (never the value) and report the allocation failure to the caller.
    json_t *obj = json_object ();
    if (obj == NULL)
        return NULL;

    if (json_object_set_new (obj, "type", json_string (type != NULL ? type : "")) != 0 ||
        json_object_set_new (obj, "label", json_string (acc_label != NULL ? acc_label : "")) != 0 ||
        json_object_set_new (obj, "issuer", json_string (acc_iss != NULL ? acc_iss : "")) != 0 ||
        json_object_set_new (obj, "digits", json_integer (digits)) != 0 ||
        json_object_set_new (obj, "algo", json_string (algo != NULL ? algo : "")) != 0 ||
        json_object_set_new (obj, "secret", json_string (acc_key != NULL ? acc_key : "")) != 0)
    {
        json_decref (obj);
        return NULL;
    }

    if (g_ascii_strcasecmp (type, "TOTP") == 0) {
        if (json_object_set_new (obj, "period", json_integer (period)) != 0) {
            json_decref (obj);
            return NULL;
        }
    } else {
        if (json_object_set_new (obj, "counter", json_integer ((json_int_t)ctr)) != 0) {
            json_decref (obj);
            return NULL;
        }
    }

    if (group != NULL && group[0] != '\0') {
        if (json_object_set_new (obj, "group", json_string (group)) != 0) {
            json_decref (obj);
            return NULL;
        }
    }

    return obj;
}


json_t *
get_json_root (const gchar *path)
{
    json_error_t jerr;
    json_t *json = json_load_file (path, JSON_DISABLE_EOF_CHECK | JSON_ALLOW_NUL, &jerr);
    if (!json) {
        g_printerr ("Error loading the json file: %s\n", jerr.text);
        return NULL;
    }

    gchar *dumped_json = json_dumps (json, 0);
    json_decref (json);

    json_t *root = json_loads (dumped_json, JSON_DISABLE_EOF_CHECK, &jerr);
    if (root == NULL) {
        g_printerr ("Error while loading the json data: %s\n", jerr.text);
        gcry_free (dumped_json);
        return NULL;
    }
    gcry_free (dumped_json);

    return root;
}



GKeyFile *
get_kf_ptr (void)
{
    GError *err = NULL;
    GKeyFile *kf = g_key_file_new ();
    gchar *cfg_file_path;
#ifndef IS_FLATPAK
    cfg_file_path = g_build_filename (g_get_user_config_dir (), "otpclient.cfg", NULL);
#else
    cfg_file_path = g_build_filename (g_get_user_data_dir (), "otpclient.cfg", NULL);
#endif
    if (g_file_test (cfg_file_path, G_FILE_TEST_EXISTS)) {
        if (g_key_file_load_from_file (kf, cfg_file_path, G_KEY_FILE_NONE, &err)) {
            g_free (cfg_file_path);
            return kf;
        }
        g_printerr ("%s\n", err->message);
        g_clear_error (&err);
    }
    g_free (cfg_file_path);
    g_key_file_free (kf);
    return NULL;
}


gboolean
is_secmem_available (gsize    required_size,
                     GError **err)
{
    void *test = gcry_malloc_secure (required_size);
    if (test == NULL) {
        g_set_error(err, secmem_alloc_error_gquark (), NO_SECMEM_AVAIL_ERRCODE,
                   "Not enough secure memory available (%zu bytes requested).",
                   required_size);
        return FALSE;
    }
    gcry_free (test);
    return TRUE;
}


gboolean
write_all_fd (int           fd,
              const void   *buf,
              gsize         len,
              GError      **err)
{
    const guint8 *p = buf;
    gsize written = 0;
    while (written < len) {
        ssize_t n = write (fd, p + written, len - written);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE,
                         "Failed to write file: %s", g_strerror (errno));
            return FALSE;
        }
        if (n == 0) {
            g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE,
                         "Short write while writing file.");
            return FALSE;
        }
        written += (gsize) n;
    }
    return TRUE;
}


gboolean
paths_refer_to_same_file (const gchar *first, const gchar *second)
{
    if (g_str_equal (first, second))
        return TRUE;
    GStatBuf a, b;
    return g_stat (first, &a) == 0 && g_stat (second, &b) == 0 &&
           a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

gboolean
fsync_parent_dir (const gchar *path)
{
    g_autofree gchar *dir = g_path_get_dirname (path);
    int dir_fd = g_open (dir, O_RDONLY | O_CLOEXEC, 0);
    if (dir_fd < 0)
        return FALSE;
    if (fsync (dir_fd) != 0) {
        int saved_errno = errno;
        close (dir_fd);
        errno = saved_errno;
        return FALSE;
    }
    return close (dir_fd) == 0;
}


/* Stage backups and migration exports beside their destination for atomic replacement. */
int
open_staged_file (const gchar *destination, gchar **temp_path, GError **err)
{
    g_autofree gchar *dir = g_path_get_dirname (destination);
    g_autofree gchar *path = g_build_filename (dir, ".otpclient-export-XXXXXX", NULL);
    int fd = g_mkstemp_full (path, O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0) {
        g_set_error (err, G_FILE_ERROR, g_file_error_from_errno (errno),
                     _("Could not create a temporary file in '%s': %s"), dir, g_strerror (errno));
        return -1;
    }
    *temp_path = g_steal_pointer (&path);
    return fd;
}

void
finish_staged_file (int fd, const gchar *temp_path, const gchar *destination, GError **error)
{
    if (fd < 0)
        return;

    /* An error already set by the caller means "discard": the staged file is
     * removed and the destination left alone. A NULL `error` is allowed and
     * still gets the same cleanup. */
    GError *local = NULL;
    GError **err = error != NULL ? error : &local;

    if (*err == NULL && fsync (fd) != 0)
        g_set_error (err, G_FILE_ERROR, g_file_error_from_errno (errno),
                     _("Could not flush the temporary file: %s"), g_strerror (errno));
    if (close (fd) != 0 && *err == NULL)
        g_set_error (err, G_FILE_ERROR, g_file_error_from_errno (errno),
                     _("Could not close the temporary file: %s"), g_strerror (errno));
    if (*err == NULL && g_rename (temp_path, destination) != 0)
        g_set_error (err, G_FILE_ERROR, g_file_error_from_errno (errno),
                     _("Could not save the file to '%s': %s"), destination, g_strerror (errno));

    if (*err != NULL) {
        if (g_unlink (temp_path) != 0)
            g_warning ("Could not remove temporary file '%s': %s", temp_path, g_strerror (errno));
    } else if (!fsync_parent_dir (destination)) {
        g_warning ("Could not sync the directory for '%s': %s", destination, g_strerror (errno));
    }
    g_clear_error (&local);
}


int
path_open_safe_regular_file (const gchar  *path,
                             GError      **err)
{
    if (path == NULL) {
        g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE, "No path supplied.");
        return -1;
    }
    int fd = open (path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE,
                     "Refusing to open '%s': %s", path,
                     errno == ELOOP ? "is a symlink" : g_strerror (errno));
        return -1;
    }
    struct stat st;
    if (fstat (fd, &st) < 0) {
        int saved_errno = errno;
        close (fd);
        g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE,
                     "Cannot stat '%s': %s", path, g_strerror (saved_errno));
        return -1;
    }
    if (!S_ISREG (st.st_mode)) {
        close (fd);
        g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE,
                     "'%s' is not a regular file.", path);
        return -1;
    }
    return fd;
}
