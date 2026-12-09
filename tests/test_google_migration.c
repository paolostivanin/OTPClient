#define _DEFAULT_SOURCE
#include <glib.h>
#include <gcrypt.h>
#include "common.h"
#include "google-migration.h"
#include "google-migration.pb-c.h"
#include "gquarks.h"

static gchar *
pack_uri (MigrationPayload *payload)
{
    gsize size = migration_payload__get_packed_size (payload);
    guchar *bytes = g_malloc (size);
    migration_payload__pack (payload, bytes);
    g_autofree gchar *base64 = g_base64_encode (bytes, size);
    explicit_bzero (bytes, size);
    g_free (bytes);
    g_autofree gchar *escaped = g_uri_escape_string (base64, NULL, FALSE);
    return g_strdup_printf ("otpauth-migration://offline?data=%s", escaped);
}

static void
test_valid_payload (void)
{
    guint8 secret[] = { 0x48, 0x65, 0x6c, 0x6c, 0x6f };
    gchar name[] = "Example:alice";
    gchar issuer[] = "Example";
    MigrationPayload__OtpParameters parameter =
        MIGRATION_PAYLOAD__OTP_PARAMETERS__INIT;
    parameter.secret.data = secret;
    parameter.secret.len = sizeof secret;
    parameter.name = name;
    parameter.issuer = issuer;
    parameter.algorithm = MIGRATION_PAYLOAD__ALGORITHM__ALGORITHM_SHA1;
    parameter.digits = MIGRATION_PAYLOAD__DIGIT_COUNT__DIGIT_COUNT_SIX;
    parameter.type = MIGRATION_PAYLOAD__OTP_TYPE__OTP_TYPE_TOTP;

    MigrationPayload payload = MIGRATION_PAYLOAD__INIT;
    MigrationPayload__OtpParameters *parameters[] = { &parameter };
    payload.n_otp_parameters = 1;
    payload.otp_parameters = parameters;
    payload.batch_size = 2;
    payload.batch_index = 0;

    g_autofree gchar *uri = pack_uri (&payload);
    guint invalid = 0, batch_size = 0, batch_index = 0;
    GError *err = NULL;
    GSList *otps = google_migration_decode (uri, &invalid, &batch_size,
                                            &batch_index, &err);
    g_assert_no_error (err);
    g_assert_nonnull (otps);
    g_assert_cmpuint (invalid, ==, 0);
    g_assert_cmpuint (batch_size, ==, 2);
    otp_t *otp = otps->data;
    g_assert_cmpstr (otp->account_name, ==, "alice");
    g_assert_cmpstr (otp->issuer, ==, "Example");
    g_assert_cmpstr (otp->secret, ==, "JBSWY3DP");
    free_otps_gslist (otps);

    MigrationPayload__OtpParameters unnamed = MIGRATION_PAYLOAD__OTP_PARAMETERS__INIT;
    MigrationPayload__OtpParameters *mixed[] = { &parameter, &unnamed };
    payload.otp_parameters = mixed;
    payload.n_otp_parameters = G_N_ELEMENTS (mixed);
    g_autofree gchar *mixed_uri = pack_uri (&payload);
    g_autoptr (OtpImportDiagnostics) diagnostics = otp_import_diagnostics_new ();
    otps = google_migration_decode_full (mixed_uri, &batch_size, &batch_index, diagnostics, &err);
    g_assert_no_error (err);
    g_assert_cmpuint (g_slist_length (otps), ==, 1);
    g_assert_cmpuint (diagnostics->skipped_invalid, ==, 1);
    g_assert_cmpuint (diagnostics->issues->len, ==, 1);
    free_otps_gslist (otps);
}

/* Third-party generators leave fields out. A token without a name keeps its
 * issuer (#458) or gets a placeholder (#462), and a payload without batch
 * metadata is one complete batch. */
static void
test_sparse_payload (void)
{
    guint8 secret[] = { 0x48, 0x65, 0x6c, 0x6c, 0x6f };
    gchar issuer[] = "GitHub";
    MigrationPayload__OtpParameters issuer_only = MIGRATION_PAYLOAD__OTP_PARAMETERS__INIT;
    issuer_only.secret.data = secret;
    issuer_only.secret.len = sizeof secret;
    issuer_only.issuer = issuer;
    issuer_only.type = MIGRATION_PAYLOAD__OTP_TYPE__OTP_TYPE_TOTP;
    MigrationPayload__OtpParameters anonymous = issuer_only;
    anonymous.issuer = NULL;

    MigrationPayload payload = MIGRATION_PAYLOAD__INIT;
    MigrationPayload__OtpParameters *parameters[] = { &issuer_only, &anonymous };
    payload.n_otp_parameters = G_N_ELEMENTS (parameters);
    payload.otp_parameters = parameters;

    g_autofree gchar *uri = pack_uri (&payload);
    guint batch_size = 0, batch_index = 7;
    g_autoptr (OtpImportDiagnostics) diagnostics = otp_import_diagnostics_new ();
    GError *err = NULL;
    GSList *otps = google_migration_decode_full (uri, &batch_size, &batch_index, diagnostics, &err);
    g_assert_no_error (err);
    g_assert_cmpuint (batch_size, ==, 1);
    g_assert_cmpuint (batch_index, ==, 0);
    g_assert_cmpuint (diagnostics->skipped_invalid, ==, 0);
    g_assert_cmpuint (g_slist_length (otps), ==, 2);
    otp_t *first = otps->data;
    g_assert_cmpstr (first->issuer, ==, "GitHub");
    g_assert_cmpstr (first->account_name, ==, "");
    otp_t *second = otps->next->data;
    g_assert_cmpstr (second->issuer, ==, "");
    g_assert_nonnull (second->account_name);
    g_assert_cmpstr (second->account_name, !=, "");
    free_otps_gslist (otps);

    /* An index without a size is still contradictory. */
    payload.batch_index = 1;
    g_autofree gchar *bad_uri = pack_uri (&payload);
    otps = google_migration_decode (bad_uri, NULL, NULL, NULL, &err);
    g_assert_null (otps);
    g_assert_error (err, generic_error_gquark (), GENERIC_ERRCODE);
    g_clear_error (&err);
}

static void
test_malformed_payload (void)
{
    GError *err = NULL;
    GSList *otps = google_migration_decode (
        "otpauth-migration://offline?data=not-protobuf",
        NULL, NULL, NULL, &err);
    g_assert_null (otps);
    g_assert_error (err, generic_error_gquark (), GENERIC_ERRCODE);
    g_clear_error (&err);
}

int
main (int argc, char **argv)
{
    g_test_init (&argc, &argv, NULL);
    gchar *init_err = init_libs (DEFAULT_MEMLOCK_VALUE);
    g_assert_null (init_err);
    g_test_add_func ("/google-migration/valid", test_valid_payload);
    g_test_add_func ("/google-migration/malformed", test_malformed_payload);
    g_test_add_func ("/google-migration/sparse", test_sparse_payload);
    return g_test_run ();
}
