#include "otp-validation.h"
#include "import-diagnostics.h"
#include "get-providers-data.h"
#include <glib.h>
#include <gio/gio.h>
#include <jansson.h>
#include <time.h>
#include <unistd.h>
#include <glib/gi18n.h>

#include "common.h"
#include "file-size.h"
#include "gquarks.h"
#include "parse-uri.h"


GSList *
get_freeotpplus_data_full (const gchar  *path,
                      gint32        max_file_size,
                      gsize         db_size,
                      OtpImportDiagnostics *diagnostics, GError      **err)
{
    int safe_fd = path_open_safe_regular_file (path, err);
    if (safe_fd < 0) {
        return NULL;
    }
    goffset input_size = get_file_size (path);
    if (input_size < 0) {
        g_set_error (err, generic_error_gquark (), GENERIC_ERRCODE,
                     "Could not determine the size of the imported file.");
        close (safe_fd);
        return NULL;
    }
    if (!is_secmem_available ((db_size + input_size) * SECMEM_REQUIRED_MULTIPLIER, err)) {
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
    GSList *otps = get_otpauth_data_full (fd_path, max_file_size, diagnostics, err);
    close (safe_fd);
    return otps;
}


gchar *
export_freeotpplus (const gchar *export_path,
                    json_t      *json_db_data)
{
    gsize db_size = json_dumpb (json_db_data, NULL, 0, 0);
    if (!is_secmem_available (db_size * SECMEM_REQUIRED_MULTIPLIER, NULL)) {
        return g_strdup_printf (_(
            "Your system's secure memory limit is not enough to securely export the database.\n"
            "You need to increase your system's memlock limit by following the instructions on our "
            "<a href=\"https://github.com/paolostivanin/OTPClient/wiki/Secure-Memory-Limitations\">secure memory wiki page</a>.\n"
            "This requires administrator privileges and is a system-wide setting that OTPClient cannot change automatically."
        ));
    }

    json_t *db_obj;
    gsize index;

    GError *err = NULL;
    g_autofree gchar *temp_path = NULL;
    int fd = open_staged_file (export_path, &temp_path, &err);
    if (fd >= 0) {
        json_array_foreach (json_db_data, index, db_obj) {
            // The URI carries the seed, so wipe it rather than handing the
            // plaintext back to the allocator. The file itself is cleartext by
            // definition, but that is no reason to leave a copy in the heap.
            gchar *uri = get_otpauth_uri (db_obj);
            if (uri == NULL) {
                g_set_error (&err, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                             /* Spelled %u, not G_GSIZE_FORMAT: xgettext cannot
                              * extract a string with a macro in it. */
                             _("Could not export token %u as an OTP URI."), (guint) (index + 1));
                break;
            }
            if (!write_all_fd (fd, uri, strlen (uri), &err)) {
                sensitive_g_free (uri);
                break;
            }
            sensitive_g_free (uri);
        }
        finish_staged_file (fd, temp_path, export_path, &err);
    }

    gchar *ret = (err != NULL) ? g_strdup (err->message) : NULL;
    g_clear_error (&err);
    return ret;
}

GSList *
get_freeotpplus_data (const gchar *path, gint32 max_file_size, gsize db_size, GError **err)
{
    return get_freeotpplus_data_full (path, max_file_size, db_size, NULL, err);
}
