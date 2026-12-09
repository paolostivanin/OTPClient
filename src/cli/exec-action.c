#define _DEFAULT_SOURCE
#include <glib.h>
#include <glib/gi18n.h>
#include <gio/gio.h>
#include <gcrypt.h>
#include <jansson.h>
#include <termios.h>
#include <libsecret/secret.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <time.h>
#include <stdlib.h>
#include <glib/gstdio.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <signal.h>
#include "main.h"
#include "get-data.h"
#include "../common/import-export.h"
#include "../common/file-size.h"
#include "../common/secret-schema.h"
#include "../common/gquarks.h"
#include "../common/gsettings-common.h"
#include "../common/password-strength.h"

static gchar    *resolve_db_path       (const gchar *database_arg);

typedef enum {
    PASSWORD_EXISTING_DATABASE,
    PASSWORD_NEW,
    PASSWORD_IMPORT
} PasswordPurpose;

static gchar    *get_pwd (const gchar *prompt, int fd, PasswordPurpose purpose);
static gboolean  import_tokens (CmdlineOpts *opts, DatabaseData *db_data, gboolean creating);
static gboolean  export_tokens (CmdlineOpts *opts, DatabaseData *db_data);

static gchar    *get_new_db_pwd        (int password_fd);
static gchar    *confirm_new_pwd       (gchar *pwd, int password_fd);

static gboolean  import_type_is_encrypted (const gchar *type);

static volatile sig_atomic_t password_signal = 0;

static void
password_signal_handler (int signo)
{
    password_signal = signo;
}

/* Signals that interrupt a password prompt, so the terminal gets its echo
 * back before the process goes. */
static const int password_signals[] = { SIGINT, SIGTERM, SIGHUP };

typedef struct {
    struct sigaction old[G_N_ELEMENTS (password_signals)];
    gboolean installed[G_N_ELEMENTS (password_signals)];
} PasswordSignals;

/* Reads each disposition before touching it: a signal the caller ignores
 * (SIGHUP under nohup) is left ignored the whole time. Installing first and
 * putting SIG_IGN back afterwards would leave a window in which that signal
 * aborts the read. */
static void
password_signals_install (PasswordSignals *ps)
{
    struct sigaction action = {0};
    action.sa_handler = password_signal_handler;
    sigemptyset (&action.sa_mask);
    password_signal = 0;
    for (gsize i = 0; i < G_N_ELEMENTS (password_signals); i++) {
        ps->installed[i] = FALSE;
        if (sigaction (password_signals[i], NULL, &ps->old[i]) != 0)
            continue;
        if (ps->old[i].sa_handler == SIG_IGN)
            continue;
        ps->installed[i] = (sigaction (password_signals[i], &action, NULL) == 0);
    }
}

static void
password_signals_restore (PasswordSignals *ps)
{
    for (gsize i = 0; i < G_N_ELEMENTS (password_signals); i++)
        if (ps->installed[i])
            sigaction (password_signals[i], &ps->old[i], NULL);
}


gboolean exec_action (CmdlineOpts  *cmdline_opts,
                      DatabaseData *db_data)
{
    if (cmdline_opts->list_databases) {
        g_autoptr (GPtrArray) db_list = gsettings_common_get_db_list ();
        if (cmdline_opts->output_format == OUTPUT_FORMAT_JSON) {
            json_t *arr = json_array ();
            if (db_list != NULL) {
                for (guint i = 0; i < db_list->len; i++) {
                    DbListEntry *entry = g_ptr_array_index (db_list, i);
                    json_t *row = json_object ();
                    json_object_set_new (row, "name", json_string (entry->name ? entry->name : ""));
                    json_object_set_new (row, "path", json_string (entry->path ? entry->path : ""));
                    json_array_append_new (arr, row);
                }
            }
            char *dumped = NULL;
            size_t dump_len = json_dumpb (arr, NULL, 0, JSON_INDENT (2));
            if (dump_len > 0) {
                dumped = g_malloc (dump_len + 1);
                if (json_dumpb (arr, dumped, dump_len, JSON_INDENT (2)) != dump_len) {
                    g_clear_pointer (&dumped, g_free);
                } else {
                    dumped[dump_len] = '\0';
                }
            }
            json_decref (arr);
            if (dumped == NULL) {
                g_printerr ("%s\n", _("Failed to serialize the database list to JSON."));
                return FALSE;
            }
            g_print ("%s\n", dumped);
            g_free (dumped);
            return TRUE;
        }
        if (cmdline_opts->output_format == OUTPUT_FORMAT_CSV) {
            GString *csv = g_string_new ("name,path\n");
            if (db_list != NULL) {
                for (guint i = 0; i < db_list->len; i++) {
                    DbListEntry *entry = g_ptr_array_index (db_list, i);
                    csv_append_field (csv, entry->name);
                    g_string_append_c (csv, ',');
                    csv_append_field (csv, entry->path);
                    g_string_append_c (csv, '\n');
                }
            }
            g_print ("%s", csv->str);
            g_string_free (csv, TRUE);
            return TRUE;
        }
        if (db_list == NULL || db_list->len == 0) {
            g_print ("%s", _("No databases found in the configuration.\n"));
            return TRUE;
        }
        g_print ("%s", _("Known databases:\n"));
        for (guint i = 0; i < db_list->len; i++) {
            DbListEntry *entry = g_ptr_array_index (db_list, i);
            g_autofree gchar *name = cli_printable (entry->name);
            g_autofree gchar *path = cli_printable (entry->path);
            g_print ("  %s  ->  %s\n", name, path);
        }
        return TRUE;
    }

    g_autofree gchar *selected_path = resolve_db_path (cmdline_opts->database);
    if (selected_path == NULL)
        return FALSE;
    /* Resolve directory links before "..", as filesystem lookup does, while
     * leaving the final component for the database reader's no-follow check.
     * The keyring stays keyed on selected_path, the path as configured, which
     * is what the GUI and the search provider store the password under. */
    g_autofree gchar *parent = g_path_get_dirname (selected_path);
    gchar *canonical_parent = realpath (parent, NULL);
    if (canonical_parent == NULL) {
        g_printerr (_("Cannot access database directory '%s': %s\n"), parent, g_strerror (errno));
        return FALSE;
    }
    g_autofree gchar *basename = g_path_get_basename (selected_path);
    db_data->db_path = g_build_filename (canonical_parent, basename, NULL);
    free (canonical_parent);

    if (g_file_test (db_data->db_path, G_FILE_TEST_EXISTS)) {
        if (get_file_size (db_data->db_path) > (goffset)(db_data->max_file_size_from_memlock * SECMEM_SIZE_THRESHOLD_RATIO)) {
            gchar *msg = g_strdup_printf (_(
                "Your system's secure memory limit (memlock: %d bytes) is not enough to securely load the database into memory.\n"
                "You need to increase your system's memlock limit by following the instructions on our "
                "secure memory wiki page: https://github.com/paolostivanin/OTPClient/wiki/Secure-Memory-Limitations\n"
                "This requires administrator privileges and is a system-wide setting that OTPClient cannot change automatically."
            ), db_data->max_file_size_from_memlock);
            g_printerr ("%s\n", msg);
            g_free (msg);
            return FALSE;
        }
    }

    gboolean use_secret_service = cmdline_opts->password_file == NULL && gsettings_common_get_use_secret_service ();
    int password_fd = STDIN_FILENO;
    if (cmdline_opts->password_file) {
        password_fd = g_open (cmdline_opts->password_file, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC, 0);
        if (password_fd < 0) {
            if (errno == ELOOP) {
                g_printerr (_("Refusing to open password file '%s': it is a symbolic link.\n"), cmdline_opts->password_file);
            } else {
                g_printerr (_("Failed to open password file '%s': %s\n"), cmdline_opts->password_file, g_strerror (errno));
            }
            return FALSE;
        }
        GStatBuf st;
        if (fstat (password_fd, &st) != 0) {
            g_printerr (_("Failed to stat password file '%s': %s\n"), cmdline_opts->password_file, g_strerror (errno));
            close (password_fd);
            return FALSE;
        }
        if (!S_ISREG (st.st_mode)) {
            g_printerr (_("Refusing to open password file '%s': not a regular file.\n"), cmdline_opts->password_file);
            close (password_fd);
            return FALSE;
        }
        if ((st.st_mode & 077) != 0) {
            g_printerr (_("Refusing to open password file '%s': mode %04o is readable or writable by group/other. "
                         "Run `chmod 600 %s` and retry.\n"),
                         cmdline_opts->password_file,
                         (unsigned)(st.st_mode & 0777),
                         cmdline_opts->password_file);
            close (password_fd);
            return FALSE;
        }
    }
    /* Issue #446: if the registered Secret Service provider is broken, the
     * sync lookup fails with err != NULL. Treat that as "fall back to the
     * interactive prompt" instead of looping. Don't persist secret-service=
     * false in GSettings here - a scripted CLI run through a transiently
     * broken D-Bus session shouldn't flip the user's GUI setting. */
    gboolean secret_service_runtime_ok = TRUE;
    gboolean recovered_from_legacy_keyring = FALSE;
    /* --import onto a missing file creates the database with the password
     * read below. There is no keyring entry for it yet. */
    gboolean db_exists = g_file_test (db_data->db_path, G_FILE_TEST_EXISTS);
    gboolean creating_db = cmdline_opts->import && !db_exists;
    if (creating_db) {
        /* Before asking for a password the new database would never get.
         * Open it the way every importer does (no symlinks, regular files
         * only), so an unreadable file fails here too and not after the
         * database was written. */
        GError *open_err = NULL;
        int import_fd = path_open_safe_regular_file (cmdline_opts->import_file, &open_err);
        if (import_fd < 0) {
            g_printerr (_("Cannot read the file to import: %s\n"), open_err->message);
            g_clear_error (&open_err);
            if (password_fd != STDIN_FILENO) {
                close (password_fd);
            }
            return FALSE;
        }
        close (import_fd);
    }
    if (use_secret_service && db_exists) {
        GError *ss_err = NULL;
        gchar *stored = otpclient_secret_lookup_with_legacy_fallback (selected_path,
                                                                      &recovered_from_legacy_keyring,
                                                                      &ss_err);
        if (ss_err != NULL) {
            g_printerr (_("Warning: secret service lookup failed: %s\n"
                          "Falling back to interactive password prompt.\n"), ss_err->message);
            g_clear_error (&ss_err);
            secret_service_runtime_ok = FALSE;
        }
        if (stored != NULL) {
            db_data->key = secure_strdup (stored);
            secret_password_free (stored);
            if (db_data->key == NULL) {
                g_printerr ("%s\n", _("Couldn't allocate secure memory for the password."));
                return FALSE;
            }
            db_data->key_stored = TRUE;
        }
    }
    if (db_data->key == NULL) {
        db_data->key = creating_db ? get_new_db_pwd (password_fd)
                                   : get_pwd (_("Type the DB decryption password: "), password_fd,
                                              PASSWORD_EXISTING_DATABASE);
    }
    if (password_fd != STDIN_FILENO)
        close (password_fd);
    if (db_data->key == NULL)
        return FALSE;

    GError *err = NULL;
    if (!creating_db) {
        load_db (db_data, &err);
        if (g_error_matches (err, bad_tag_gquark (), BAD_TAG_ERRCODE) && db_data->key_stored) {
            g_clear_error (&err);
            database_data_purge_secrets (db_data);
            db_data->key_stored = FALSE;
            recovered_from_legacy_keyring = FALSE;
            g_printerr ("%s\n", _("The saved password did not unlock this database."));
            db_data->key = get_pwd (_("Type the DB decryption password: "), STDIN_FILENO, PASSWORD_EXISTING_DATABASE);
            if (db_data->key == NULL)
                return FALSE;
            load_db (db_data, &err);
        }
        if (err != NULL) {
            if (err->domain == bad_tag_gquark ())
                g_printerr ("%s\n", _("Incorrect password."));
            else
                g_printerr (_("Error while loading the database: %s\n"), err->message);
            g_clear_error (&err);
            return FALSE;
        }
        /* Issue #464: broken tokens are set aside so the database still opens. */
        guint quarantined = db_get_quarantined_count (db_data);
        if (quarantined > 0)
            g_printerr (ngettext ("Warning: %u token could not be loaded and was skipped.\n",
                                  "Warning: %u tokens could not be loaded and were skipped.\n",
                                  quarantined), quarantined);
    }

    if (cmdline_opts->import && !import_tokens (cmdline_opts, db_data, creating_db))
        return FALSE;

    if (use_secret_service && secret_service_runtime_ok &&
        (!db_data->key_stored || recovered_from_legacy_keyring)) {
        /* Finish the new path-keyed store before retiring a legacy item. */
        GError *store_err = NULL;
        if (secret_password_store_sync (OTPCLIENT_SCHEMA, SECRET_COLLECTION_DEFAULT,
                                        "OTPClient database password", db_data->key, NULL, &store_err,
                                        "string", selected_path, NULL)) {
            if (recovered_from_legacy_keyring)
                otpclient_secret_clear_legacy_sync ();
        } else {
            g_printerr (_("Warning: failed to store the password in the secret service: %s\n"),
                        store_err != NULL ? store_err->message : _("unknown error"));
            g_clear_error (&store_err);
        }
    }

    if (cmdline_opts->show) {
        return show_token (db_data, cmdline_opts->account, cmdline_opts->issuer, cmdline_opts->group,
                           cmdline_opts->match_exact, cmdline_opts->show_next,
                           cmdline_opts->output_format);
    }

    if (cmdline_opts->list) {
        list_all_acc_iss (db_data, cmdline_opts->output_format);
    }

    if (cmdline_opts->export)
        return export_tokens (cmdline_opts, db_data);

    return TRUE;
}

static gboolean
import_tokens (CmdlineOpts *opts, DatabaseData *db_data, gboolean creating)
{
    GError *err = NULL;
    gchar *pwd = NULL;
    if (import_type_is_encrypted (opts->import_type)) {
        pwd = get_pwd (_("Type the password for the file you want to import: "), STDIN_FILENO, PASSWORD_IMPORT);
        if (pwd == NULL)
            return FALSE;
    }

    g_autoptr (OtpImportDiagnostics) diagnostics = otp_import_diagnostics_new ();
    gsize db_size = creating ? 0 : json_dumpb (db_data->in_memory_json_data, NULL, 0, 0);
    GSList *otps = get_data_from_provider_full (opts->import_type, opts->import_file, pwd,
                                                db_data->max_file_size_from_memlock, db_size, diagnostics, &err);
    sensitive_secure_free (pwd);
    g_autofree gchar *details = otp_import_diagnostics_format (diagnostics);
    if (details[0] != '\0')
        g_printerr ("%s\n", details);
    if (otps == NULL || err != NULL) {
        g_printerr ("%s\n", err != NULL ? err->message : _("No valid tokens were found in the import file."));
        g_clear_error (&err);
        free_otps_gslist (otps);
        return FALSE;
    }

    OtpImportReport report = {0};
    gboolean saved = creating ? db_create_from_otps (db_data, otps, &report, &err)
                              : db_import_otps (db_data, otps, &report, &err);
    free_otps_gslist (otps);
    if (!saved) {
        g_printerr (_("Error while importing tokens into the database: %s\n"),
                    err != NULL ? err->message : _("unknown error"));
        g_clear_error (&err);
        return FALSE;
    }
    if (creating)
        g_print (_("Database '%s' created successfully.\n"), db_data->db_path);
    report.skipped_invalid += diagnostics->skipped_invalid;
    if (report.skipped_invalid > 0)
        g_printerr ("%s\n", _("Import completed with skipped invalid entries. Review the warnings before removing your original tokens."));
    g_print (_("Data successfully imported. Added: %u, duplicates: %u, invalid: %u.\n"),
             report.added, report.skipped_duplicates, report.skipped_invalid);
    return TRUE;
}

static gboolean
export_tokens (CmdlineOpts *opts, DatabaseData *db_data)
{
#ifdef IS_FLATPAK
    const gchar *default_dir = g_get_user_data_dir ();
#else
    const gchar *default_dir = g_get_home_dir ();
#endif
    const gchar *directory = opts->export_dir != NULL ? opts->export_dir : default_dir;
    if (!g_file_test (directory, G_FILE_TEST_IS_DIR)) {
        g_printerr (_("Export directory '%s' does not exist or is inaccessible.\n"), directory);
        return FALSE;
    }

    const gchar *type = opts->export_type;
    const gchar *filename;
    gchar *(*exporter) (const gchar *, const gchar *, json_t *) = NULL;
    gboolean encrypted = import_type_is_encrypted (type);
    if (g_str_equal (type, FREEOTPPLUS_PLAIN_ACTION_NAME)) {
        filename = "freeotpplus-exports.txt";
    } else if (g_str_equal (type, AEGIS_PLAIN_ACTION_NAME) || g_str_equal (type, AEGIS_ENC_ACTION_NAME)) {
        exporter = export_aegis;
        filename = encrypted ? "aegis_exports.json.aes" : "aegis_exports.json";
    } else if (g_str_equal (type, TWOFAS_PLAIN_ACTION_NAME) || g_str_equal (type, TWOFAS_ENC_ACTION_NAME)) {
        exporter = export_twofas;
        filename = encrypted ? "twofas_encrypted_v4.2fas" : "twofas_plain_v4.2fas";
    } else if (g_str_equal (type, AUTHPRO_PLAIN_ACTION_NAME) || g_str_equal (type, AUTHPRO_ENC_ACTION_NAME)) {
        exporter = export_authpro;
        filename = encrypted ? "authpro_encrypted.bin" : "authpro_plain.json";
    } else {
        g_printerr (_("Unsupported export format '%s'.\n"), type);
        return FALSE;
    }
    g_autofree gchar *path = g_build_filename (directory, filename, NULL);
    if (paths_refer_to_same_file (db_data->db_path, path)) {
        g_printerr ("%s\n", _("The export destination is the active database. Choose another directory."));
        return FALSE;
    }
    gchar *pwd = NULL;
    if (encrypted) {
        pwd = confirm_new_pwd (get_pwd (_("Type the export encryption password: "), STDIN_FILENO, PASSWORD_NEW),
                               STDIN_FILENO);
        if (pwd == NULL)
            return FALSE;
    }
    g_autofree gchar *error = exporter != NULL ? exporter (path, pwd, db_data->in_memory_json_data)
                                              : export_freeotpplus (path, db_data->in_memory_json_data);
    sensitive_secure_free (pwd);
    if (error != NULL) {
        g_printerr (_("An error occurred while exporting the data: %s\n"), error);
        return FALSE;
    }
    g_print (_("Data successfully exported to: %s\n"), path);
    return TRUE;
}

static gboolean
import_type_is_encrypted (const gchar *type)
{
    return g_strcmp0 (type, AEGIS_ENC_ACTION_NAME) == 0 ||
           g_strcmp0 (type, TWOFAS_ENC_ACTION_NAME) == 0 ||
           g_strcmp0 (type, AUTHPRO_ENC_ACTION_NAME) == 0;
}

static gchar *
resolve_db_path (const gchar *database_arg)
{
    /* If an explicit path or name was given on the command line */
    if (database_arg != NULL) {
        /* If it looks like a path (contains a separator), use it directly */
        if (g_path_is_absolute (database_arg) || strchr (database_arg, G_DIR_SEPARATOR) != NULL) {
            return g_strdup (database_arg);
        }
        /* Otherwise treat it as a database name and look it up */
        g_autoptr (GPtrArray) db_list = gsettings_common_get_db_list ();
        if (db_list != NULL) {
            for (guint i = 0; i < db_list->len; i++) {
                DbListEntry *entry = g_ptr_array_index (db_list, i);
                if (g_strcmp0 (entry->name, database_arg) == 0) {
                    return g_strdup (entry->path);
                }
            }
        }
        g_printerr (_("Database '%s' not found in the known database list.\n"), database_arg);
        return NULL;
    }

    /* No argument given - try GSettings / GKeyFile */
    gchar *db_path = gsettings_common_get_db_path ();
    if (db_path != NULL && db_path[0] != '\0') {
        if (!g_file_test (db_path, G_FILE_TEST_EXISTS)) {
            g_printerr (_("Database file/location (%s) does not exist.\n"), db_path);
            g_free (db_path);
            return NULL;
        }
        return db_path;
    }
    g_free (db_path);

    /* Last resort: ask interactively */
    g_printerr ("%s", _("Type the absolute path to the database: "));
    /* Passwords are read directly from the descriptor. Keep getline from
     * buffering the next line of piped input. */
    if (setvbuf (stdin, NULL, _IONBF, 0) != 0) {
        g_printerr ("%s\n", _("Could not read the database path from standard input."));
        return NULL;
    }
    gchar *typed = NULL;
    size_t typed_capacity = 0;
    ssize_t typed_len = getline (&typed, &typed_capacity, stdin);
    if (typed_len < 0) {
        g_printerr ("%s\n", _("Couldn't get db path from stdin"));
        g_free (typed);
        return NULL;
    }
    while (typed_len > 0 &&
           (typed[typed_len - 1] == '\n' || typed[typed_len - 1] == '\r'))
        typed[--typed_len] = '\0';
    if (typed_len == 0 || !g_path_is_absolute (typed)) {
        g_printerr ("%s\n", _("The database path must be a non-empty absolute path."));
        g_free (typed);
        return NULL;
    }
    if (!g_file_test (typed, G_FILE_TEST_EXISTS)) {
        g_printerr (_("File '%s' does not exist\n"), typed);
        g_free (typed);
        return NULL;
    }
    return typed;
}

/* On a terminal, ask for a new password a second time and free it when the
 * two differ, so a typo cannot lock a new database or an encrypted export.
 * Piped and --password-file input is read once so scripts keep working. */
static gchar *
confirm_new_pwd (gchar *pwd, int password_fd)
{
    if (pwd == NULL || !isatty (password_fd))
        return pwd;

    gchar *confirm = get_pwd (_("Confirm the password: "), password_fd, PASSWORD_NEW);
    gboolean match = confirm != NULL && strcmp (pwd, confirm) == 0;
    if (confirm != NULL) {
        explicit_bzero (confirm, strlen (confirm));
        gcry_free (confirm);
        if (!match) {
            g_printerr ("%s\n", _("Passwords do not match."));
        }
    }
    if (!match) {
        explicit_bzero (pwd, strlen (pwd));
        gcry_free (pwd);
        return NULL;
    }
    return pwd;
}

/* Reads the password for a database that is about to be created. On a
 * terminal it asks twice, because a typo here locks the user out of the new
 * database. Piped and --password-file input is read once so scripts keep
 * working. A weak password gets a warning on stderr but is never refused. */
static gchar *
get_new_db_pwd (int password_fd)
{
    /* Strict: the confirmation and the KDF see C strings, so a value the
     * reader would have to cut, at its size limit or at a NUL byte, must not
     * become the password of a database nobody has opened yet. */
    gchar *pwd = confirm_new_pwd (get_pwd (_("Choose a password for the new database: "), password_fd, PASSWORD_NEW),
                                  password_fd);
    if (pwd == NULL) {
        return NULL;
    }

    const gchar *hint = NULL;
    switch (password_strength_estimate (pwd, NULL, &hint)) {
        case PWD_STRENGTH_VERY_WEAK:
            g_printerr ("%s\n", _("Warning: this password is very weak. Anyone who gets a copy of the database file could guess it quickly."));
            break;
        case PWD_STRENGTH_WEAK:
            g_printerr ("%s\n", _("Warning: this password is weak. Anyone who gets a copy of the database file could eventually guess it."));
            break;
        default:
            hint = NULL;
            break;
    }
    if (hint != NULL) {
        g_printerr (_("Tip: %s.\n"), hint);
    }

    return pwd;
}


static gchar *
get_pwd (const gchar *pwd_msg, int password_fd, PasswordPurpose purpose)
{
    gboolean strict = purpose == PASSWORD_NEW;
    const size_t BUFFER_SIZE = 512;
    gchar *pwd = gcry_calloc_secure (BUFFER_SIZE, 1);
    if (!pwd) {
        g_printerr ("%s\n", _("Secure memory is exhausted"));
        return NULL;
    }

    if (isatty (password_fd)) {
        g_printerr ("%s", pwd_msg);
    }

    struct termios old, new;
    gboolean term_fixed = FALSE;
    PasswordSignals signals;
    password_signals_install (&signals);
    if (isatty (password_fd) && tcgetattr (password_fd, &old) == 0) {
        new = old;
        new.c_lflag &= ~(ECHO | ECHOE | ECHOK | ECHONL);
        if (tcsetattr (password_fd, TCSAFLUSH, &new) == 0) {
            term_fixed = TRUE;
        }
    }

    size_t len = 0;
    gboolean read_failed = FALSE;
    int read_errno = 0;
    gboolean too_long = FALSE;
    gboolean has_nul = FALSE;
    gboolean ended_line = FALSE;
    gboolean cr_past_end = FALSE;
    gchar past_end = '\0';
    /* Consume the whole line even for a historical, truncated password. Its
     * suffix must never become the encryption password of the next prompt. */
    for (;;) {
        gchar *dest = (len < BUFFER_SIZE - 1) ? &pwd[len] : &past_end;
        ssize_t n = read (password_fd, dest, 1);
        if (n < 0) {
            if (errno == EINTR && password_signal == 0) continue;
            /* Distinguish error from EOF: breaking the loop on a transient
             * read error used to pass the partial password on as-is, which
             * surfaced later as a baffling "Incorrect password". Fail the
             * read explicitly instead. */
            read_failed = TRUE;
            read_errno = errno;
            break;
        }
        if (n == 0 || *dest == '\n') {
            ended_line = n > 0;
            *dest = '\0';
            break;
        }
        if (dest != &past_end) {
            if (*dest == '\0')
                has_nul = TRUE;
            len++;
        } else if (past_end == '\r' && !cr_past_end && !too_long) {
            /* A CR right before the newline ends the line, it is not part
             * of the password. Anything after it is. */
            cr_past_end = TRUE;
        } else {
            too_long = TRUE;
        }
    }
    explicit_bzero (&past_end, sizeof (past_end));
    /* With the line's CR past the end, a CR still in the buffer is part of
     * the password. */
    if ((!strict || !cr_past_end) && len > 0 && pwd[len - 1] == '\r')
        len--;
    pwd[len] = '\0';

    if (term_fixed) {
        tcsetattr (password_fd, TCSAFLUSH, &old);
    }
    if (isatty (password_fd)) {
        g_printerr ("\n");
    }
    password_signals_restore (&signals);

    if (password_signal != 0) {
        int signo = password_signal;
        password_signal = 0;
        explicit_bzero (pwd, BUFFER_SIZE);
        gcry_free (pwd);
        raise (signo);
        return NULL;
    }

    if (read_failed) {
        explicit_bzero (pwd, BUFFER_SIZE);
        gcry_free (pwd);
        g_printerr (_("Failed to read the password: %s\n"), g_strerror (read_errno));
        return NULL;
    }

    if (strict && too_long) {
        explicit_bzero (pwd, BUFFER_SIZE);
        gcry_free (pwd);
        g_printerr (_("The password is longer than %zu bytes. Choose a shorter one.\n"), BUFFER_SIZE - 1);
        return NULL;
    }

    if (strict && has_nul) {
        explicit_bzero (pwd, BUFFER_SIZE);
        gcry_free (pwd);
        g_printerr ("%s\n", _("The password contains a NUL byte, which is not allowed."));
        return NULL;
    }

    if (too_long && !strict) {
        g_printerr (_("Warning: password was truncated at %zu bytes.\n"), BUFFER_SIZE - 1);
    }

    if (len == 0 && !(purpose == PASSWORD_IMPORT && ended_line)) {
        g_printerr ("%s\n", _("Empty password not allowed"));
        explicit_bzero (pwd, BUFFER_SIZE);
        gcry_free (pwd);
        return NULL;
    }

    return pwd;
}
