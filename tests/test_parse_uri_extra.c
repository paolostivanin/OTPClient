#include <glib.h>
#include <jansson.h>
#include "common.h"
#include "otp-validation.h"
#include "parse-uri.h"

static otp_t *
parse_single (const gchar *uri)
{
    GSList *otps = NULL;
    set_otps_from_uris (uri, &otps);
    if (otps == NULL)
        return NULL;
    g_assert_null (otps->next);
    otp_t *otp = otps->data;
    g_slist_free (otps);
    return otp;
}

static void
free_otp (otp_t *otp)
{
    if (otp == NULL)
        return;
    g_free (otp->type);
    g_free (otp->algo);
    g_free (otp->account_name);
    g_free (otp->issuer);
    gcry_free (otp->secret);
    g_free (otp->group);
    g_free (otp);
}

static void
test_hotp_uri_parsed (void)
{
    otp_t *otp = parse_single (
        "otpauth://hotp/Example:alice?secret=JBSWY3DPEHPK3PXP&issuer=Example&counter=42&digits=6");
    g_assert_nonnull (otp);
    g_assert_cmpstr (otp->type, ==, "HOTP");
    g_assert_cmpstr (otp->account_name, ==, "alice");
    g_assert_cmpuint ((guint64) otp->counter, ==, 42);
    g_assert_cmpuint (otp->digits, ==, 6);
    free_otp (otp);
}

static void
test_sha256_algorithm (void)
{
    otp_t *otp = parse_single (
        "otpauth://totp/Example:alice?secret=JBSWY3DPEHPK3PXP&issuer=Example&algorithm=SHA256");
    g_assert_nonnull (otp);
    g_assert_cmpstr (otp->algo, ==, "SHA256");
    free_otp (otp);
}

static void
test_sha512_algorithm (void)
{
    otp_t *otp = parse_single (
        "otpauth://totp/Example:alice?secret=JBSWY3DPEHPK3PXP&issuer=Example&algorithm=SHA512");
    g_assert_nonnull (otp);
    g_assert_cmpstr (otp->algo, ==, "SHA512");
    free_otp (otp);
}

static void
test_unknown_algorithm_is_rejected (void)
{
    otp_t *otp = parse_single (
        "otpauth://totp/Example:alice?secret=JBSWY3DPEHPK3PXP&issuer=Example&algorithm=MD5");
    g_assert_null (otp);
}

static void
test_period_out_of_bounds (void)
{
    /* Defaults apply only when optional parameters are omitted. */
    otp_t *zero = parse_single (
        "otpauth://totp/Example:alice?secret=JBSWY3DPEHPK3PXP&issuer=Example&period=0");
    g_assert_null (zero);

    otp_t *huge = parse_single (
        "otpauth://totp/Example:alice?secret=JBSWY3DPEHPK3PXP&issuer=Example&period=999");
    g_assert_null (huge);
}

static void
test_digits_out_of_bounds (void)
{
    otp_t *small = parse_single (
        "otpauth://totp/Example:alice?secret=JBSWY3DPEHPK3PXP&issuer=Example&digits=3");
    g_assert_null (small);

    otp_t *big = parse_single (
        "otpauth://totp/Example:alice?secret=JBSWY3DPEHPK3PXP&issuer=Example&digits=11");
    g_assert_null (big);
}

static void
test_digits_widened_range (void)
{
    /* digits 4-10 is libcotp's real range (issue #464). Values the old 6-8
     * clamp used to reset to 6 - 4, 5, 9, 10 - must now be preserved. */
    const guint kept[] = { 4, 5, 9, 10 };
    for (guint i = 0; i < G_N_ELEMENTS (kept); i++) {
        g_autofree gchar *uri = g_strdup_printf (
            "otpauth://totp/Example:alice?secret=JBSWY3DPEHPK3PXP&issuer=Example&digits=%u",
            kept[i]);
        otp_t *otp = parse_single (uri);
        g_assert_nonnull (otp);
        g_assert_cmpuint (otp->digits, ==, kept[i]);
        free_otp (otp);
    }
}

static void
test_period_upper_bound (void)
{
    /* 120 is the top of libcotp's range and must be kept; unsupported explicit
     * values are rejected. */
    otp_t *at_max = parse_single (
        "otpauth://totp/Example:alice?secret=JBSWY3DPEHPK3PXP&issuer=Example&period=120");
    g_assert_nonnull (at_max);
    g_assert_cmpuint (at_max->period, ==, 120);
    free_otp (at_max);

    otp_t *over = parse_single (
        "otpauth://totp/Example:alice?secret=JBSWY3DPEHPK3PXP&issuer=Example&period=150");
    g_assert_null (over);
}

static void
test_counter_at_max (void)
{
    g_autofree gchar *at_max = g_strdup_printf (
        "otpauth://hotp/Example:alice?secret=JBSWY3DPEHPK3PXP&issuer=Example&counter=%" G_GUINT64_FORMAT,
        OTP_HOTP_COUNTER_MAX - 1);
    otp_t *otp = parse_single (at_max);
    g_assert_nonnull (otp);
    g_assert_cmpuint ((guint64) otp->counter, ==, OTP_HOTP_COUNTER_MAX - 1);
    free_otp (otp);

    /* The first unsupported counter must be rejected, not reset to zero. */
    g_autofree gchar *over_max = g_strdup_printf (
        "otpauth://hotp/Example:alice?secret=JBSWY3DPEHPK3PXP&issuer=Example&counter=%" G_GUINT64_FORMAT,
        OTP_HOTP_COUNTER_MAX);
    otp_t *over = parse_single (over_max);
    g_assert_null (over);
}

static void
test_hotp_requires_counter (void)
{
    otp_t *otp = parse_single (
        "otpauth://hotp/Example:alice?secret=JBSWY3DPEHPK3PXP&issuer=Example");
    g_assert_null (otp);
}

static void
test_partial_uri_import_keeps_valid_entries (void)
{
    GSList *otps = NULL;
    g_autoptr (OtpImportDiagnostics) diagnostics = otp_import_diagnostics_new ();
    set_otps_from_uris_full (
        "otpauth://totp/Example:alice?secret=JBSWY3DPEHPK3PXP&issuer=Example\n"
        "otpauth://totp/Example:bob?secret=JBSWY3DPEHPK3PXP&issuer=Example&digits=99",
        &otps, diagnostics);
    g_assert_cmpuint (g_slist_length (otps), ==, 1);
    g_assert_cmpuint (diagnostics->issues->len, ==, 1);
    g_assert_nonnull (strstr (g_ptr_array_index (diagnostics->issues, 0), "digits"));
    g_slist_free_full (otps, (GDestroyNotify) free_otp);
}

static void
test_malformed_scheme_ignored (void)
{
    GSList *otps = NULL;
    set_otps_from_uris ("notauth://totp/Example:alice?secret=JBSWY3DPEHPK3PXP", &otps);
    g_assert_null (otps);
}

static void
test_scheme_and_type_specific_fields (void)
{
    otp_t *otp = parse_single (
        "  OTPAUTH://totp/Acme:otpauth-support?secret=JBSWY3DPEHPK3PXP&period=45&counter=1");
    g_assert_nonnull (otp);
    g_assert_cmpstr (otp->account_name, ==, "otpauth-support");
    g_assert_cmpuint (otp->period, ==, 45);
    free_otp (otp);

    otp = parse_single ("otpauth://hotp/account?secret=JBSWY3DPEHPK3PXP&counter=12&period=0");
    g_assert_nonnull (otp);
    g_assert_cmpuint (otp->counter, ==, 12);
    free_otp (otp);
}

static void
test_issuer_only_uri (void)
{
    json_t *record = build_json_obj ("TOTP", "alice", "Example", "JBSW Y3DP\nEHPK3PXP",
                                      6, "SHA1", 30, 0, NULL);
    json_object_del (record, "label");
    g_autofree gchar *uri = get_otpauth_uri (record);
    g_assert_nonnull (uri);
    otp_t *otp = parse_single (uri);
    g_assert_nonnull (otp);
    g_assert_cmpstr (otp->issuer, ==, "Example");
    g_assert_cmpstr (otp->account_name, ==, "");
    g_assert_cmpstr (otp->secret, ==, "JBSWY3DPEHPK3PXP");
    free_otp (otp);
    json_decref (record);
}

static void
test_invalid_secret_rejected (void)
{
    /* base32 character set excludes "1"/"0" (it goes A-Z, 2-7). A secret of
     * "0000" therefore must fail validation in otp_validate_import_token
     * and never produce an otp_t. */
    GSList *otps = NULL;
    set_otps_from_uris ("otpauth://totp/Example:alice?secret=0000&issuer=Example", &otps);
    g_assert_null (otps);
}

static void
test_roundtrip_parse_emit_parse (void)
{
    /* Build a fully-specified token, emit it as a URI, parse the URI back,
     * and assert every user-visible field round-trips intact. This is the
     * only end-to-end pin on the encoder/decoder symmetry: if either side
     * loses a field, the assertions trip. */
    json_t *obj = build_json_obj ("TOTP", "alice", "Example",
                                  "JBSWY3DPEHPK3PXP", 8, "SHA256", 60, 0, NULL);
    g_autofree gchar *uri = get_otpauth_uri (obj);
    g_assert_cmpstr (uri, !=, "");

    otp_t *otp = parse_single (uri);
    g_assert_nonnull (otp);
    g_assert_cmpstr (otp->type, ==, "TOTP");
    g_assert_cmpstr (otp->account_name, ==, "alice");
    g_assert_cmpstr (otp->issuer, ==, "Example");
    g_assert_cmpstr (otp->secret, ==, "JBSWY3DPEHPK3PXP");
    g_assert_cmpstr (otp->algo, ==, "SHA256");
    g_assert_cmpuint (otp->digits, ==, 8);
    g_assert_cmpuint (otp->period, ==, 60);
    free_otp (otp);

    json_decref (obj);
}

static void
test_roundtrip_hotp_parse_emit_parse (void)
{
    json_t *obj = build_json_obj ("HOTP", "bob", "Acme",
                                  "JBSWY3DPEHPK3PXP", 6, "SHA1", 0, 7, NULL);
    g_autofree gchar *uri = get_otpauth_uri (obj);
    g_assert_cmpstr (uri, !=, "");

    otp_t *otp = parse_single (uri);
    g_assert_nonnull (otp);
    g_assert_cmpstr (otp->type, ==, "HOTP");
    g_assert_cmpstr (otp->account_name, ==, "bob");
    g_assert_cmpstr (otp->issuer, ==, "Acme");
    g_assert_cmpuint ((guint64) otp->counter, ==, 7);
    free_otp (otp);

    json_decref (obj);
}

static void
test_roundtrip_percent_in_account (void)
{
    /* A literal '%' in the account name is escaped once on the way out and has
     * to be unescaped exactly once on the way back in. Decoding it twice makes
     * "100%" a truncated escape sequence and the token is refused outright, so
     * our own export stops re-importing. */
    json_t *obj = build_json_obj ("TOTP", "alice 100%", "Example",
                                  "JBSWY3DPEHPK3PXP", 6, "SHA1", 30, 0, NULL);
    g_autofree gchar *uri = get_otpauth_uri (obj);
    g_assert_nonnull (strstr (uri, "100%25"));

    otp_t *otp = parse_single (uri);
    g_assert_nonnull (otp);
    g_assert_cmpstr (otp->account_name, ==, "alice 100%");
    g_assert_cmpstr (otp->issuer, ==, "Example");
    free_otp (otp);

    json_decref (obj);
}

static void
test_roundtrip_colon_in_issuer (void)
{
    /* The colon between issuer and account is the separator, so a colon that
     * belongs to either half has to stay encoded. Escaping the joined label
     * instead makes the separator indistinguishable from the issuer's own colon
     * and the label comes back split in the wrong place. */
    json_t *obj = build_json_obj ("TOTP", "alice", "Acme:Corp",
                                  "JBSWY3DPEHPK3PXP", 6, "SHA1", 30, 0, NULL);
    g_autofree gchar *uri = get_otpauth_uri (obj);

    otp_t *otp = parse_single (uri);
    g_assert_nonnull (otp);
    g_assert_cmpstr (otp->issuer, ==, "Acme:Corp");
    g_assert_cmpstr (otp->account_name, ==, "alice");
    free_otp (otp);

    json_decref (obj);
}

static void
test_encoded_separator_still_accepted (void)
{
    /* Exports that percent-encode the separator too, ours before 5.2.0 among
     * them, still have to import. */
    otp_t *otp = parse_single (
        "otpauth://totp/Example%3Aalice?secret=JBSWY3DPEHPK3PXP&digits=6");
    g_assert_nonnull (otp);
    g_assert_cmpstr (otp->issuer, ==, "Example");
    g_assert_cmpstr (otp->account_name, ==, "alice");
    free_otp (otp);
}

static void
test_encoded_separator_colon_in_account (void)
{
    /* Issue #479: FreeOTP+ encodes the separator too, and here the account
     * name holds a colon of its own. The Key URI format reserves the colon for
     * the separator, so only the first %3A splits the label and the rest stays
     * with the account, which is also how FreeOTP+ shows it. */
    otp_t *otp = parse_single (
        "otpauth://totp/Microsaft%20Computer%3Auseraccount%20created%3A10.10.2025"
        "?secret=JBSWY3DPEHPK3PXP&digits=6");
    g_assert_nonnull (otp);
    g_assert_cmpstr (otp->issuer, ==, "Microsaft Computer");
    g_assert_cmpstr (otp->account_name, ==, "useraccount created:10.10.2025");
    free_otp (otp);
}

static void
test_percent_in_issuer_param (void)
{
    /* The issuer query parameter is decoded by g_uri_parse_params and must not
     * be decoded again either: a second pass turns "50%25off" into a broken
     * escape and g_uri_parse_params fails, taking the whole token with it. */
    otp_t *otp = parse_single (
        "otpauth://totp/alice?secret=JBSWY3DPEHPK3PXP&issuer=50%25off&digits=6");
    g_assert_nonnull (otp);
    g_assert_cmpstr (otp->issuer, ==, "50%off");
    g_assert_cmpstr (otp->account_name, ==, "alice");
    free_otp (otp);
}

static void
test_steam_uri_has_one_issuer (void)
{
    /* Steam tokens used to get the issuer parameter twice, once from the Steam
     * special case and once from the generic branch. Lossless for us, since the
     * two agree bar the capitalisation, but a strict parser is entitled to
     * reject the duplicate. */
    json_t *obj = build_json_obj ("TOTP", "alice", "steam",
                                  "JBSWY3DPEHPK3PXP", 5, "SHA1", 30, 0, NULL);
    g_autofree gchar *uri = get_otpauth_uri (obj);
    g_assert_nonnull (uri);
    g_auto (GStrv) parts = g_strsplit (uri, "&issuer=", -1);
    g_assert_cmpuint (g_strv_length (parts), ==, 2);
    g_assert_true (g_str_has_prefix (uri, "otpauth://totp/Steam:alice?"));

    json_decref (obj);
}

static void
test_roundtrip_colon_in_account_without_issuer (void)
{
    /* With no issuer there is no literal separator, and a reader falls back to
     * the first %3A (the #479 rule), splitting "user:1" into issuer "user" and
     * account "1". The export leads with an empty issuer half instead. */
    json_t *obj = build_json_obj ("TOTP", "user:1", "",
                                  "JBSWY3DPEHPK3PXP", 6, "SHA1", 30, 0, NULL);
    g_autofree gchar *uri = get_otpauth_uri (obj);
    g_assert_nonnull (uri);
    g_assert_true (g_str_has_prefix (uri, "otpauth://totp/:user%3A1?"));

    otp_t *otp = parse_single (uri);
    g_assert_nonnull (otp);
    g_assert_cmpstr (otp->account_name, ==, "user:1");
    g_assert_cmpstr (otp->issuer, ==, "");
    free_otp (otp);
    json_decref (obj);

    /* A plain account name keeps its old, colon-free shape. */
    obj = build_json_obj ("TOTP", "alice", "", "JBSWY3DPEHPK3PXP", 6, "SHA1", 30, 0, NULL);
    g_autofree gchar *plain = get_otpauth_uri (obj);
    g_assert_true (g_str_has_prefix (plain, "otpauth://totp/alice?"));
    json_decref (obj);
}

static void
test_bom_crlf_and_prefixed_lines (void)
{
    GSList *otps = NULL;
    g_autoptr (OtpImportDiagnostics) diagnostics = otp_import_diagnostics_new ();
    set_otps_from_uris_full (
        /* BOM on the first line, CRLF endings, the secret and period last. */
        "\xEF\xBB\xBF" "otpauth://totp/Example:alice?issuer=Example&secret=JBSWY3DPEHPK3PXP\r\n"
        "otpauth://totp/Example:bob?secret=JBSWY3DPEHPK3PXP&issuer=Example&period=45\r\n"
        /* A list marker and a caption in front of the URI. */
        "- otpauth://totp/Example:carol?secret=JBSWY3DPEHPK3PXP&issuer=Example\r\n"
        "URI: OTPAUTH://totp/Example:dave?secret=JBSWY3DPEHPK3PXP&issuer=Example\r\n"
        /* A comment and blank lines stay silent; a line with no URI is reported. */
        "# exported by hand\r\n"
        "\r\n"
        "not a token\r\n",
        &otps, diagnostics);

    g_assert_cmpuint (g_slist_length (otps), ==, 4);
    const gchar *expected[] = { "alice", "bob", "carol", "dave" };
    guint i = 0;
    for (GSList *it = otps; it != NULL; it = it->next, i++) {
        otp_t *otp = it->data;
        g_assert_cmpstr (otp->account_name, ==, expected[i]);
        g_assert_cmpstr (otp->issuer, ==, "Example");
        g_assert_cmpstr (otp->secret, ==, "JBSWY3DPEHPK3PXP");
    }
    g_assert_cmpuint (((otp_t *) otps->next->data)->period, ==, 45);
    g_assert_cmpuint (diagnostics->issues->len, ==, 1);
    g_slist_free_full (otps, (GDestroyNotify) free_otp);
}

int
main (int argc, char **argv)
{
    g_test_init (&argc, &argv, NULL);
    gchar *init_err = init_libs (1024 * 1024);
    g_assert_null (init_err);

    g_test_add_func ("/parse-uri-extra/hotp",                  test_hotp_uri_parsed);
    g_test_add_func ("/parse-uri-extra/sha256",                test_sha256_algorithm);
    g_test_add_func ("/parse-uri-extra/sha512",                test_sha512_algorithm);
    g_test_add_func ("/parse-uri-extra/unknown-algorithm",     test_unknown_algorithm_is_rejected);
    g_test_add_func ("/parse-uri-extra/period-out-of-bounds",  test_period_out_of_bounds);
    g_test_add_func ("/parse-uri-extra/digits-out-of-bounds",  test_digits_out_of_bounds);
    g_test_add_func ("/parse-uri-extra/digits-widened-range",  test_digits_widened_range);
    g_test_add_func ("/parse-uri-extra/period-upper-bound",    test_period_upper_bound);
    g_test_add_func ("/parse-uri-extra/counter-at-max",        test_counter_at_max);
    g_test_add_func ("/parse-uri-extra/hotp-counter-required", test_hotp_requires_counter);
    g_test_add_func ("/parse-uri-extra/partial-import",        test_partial_uri_import_keeps_valid_entries);
    g_test_add_func ("/parse-uri-extra/scheme-and-type-specific-fields", test_scheme_and_type_specific_fields);
    g_test_add_func ("/parse-uri-extra/issuer-only", test_issuer_only_uri);
    g_test_add_func ("/parse-uri-extra/malformed-scheme",      test_malformed_scheme_ignored);
    g_test_add_func ("/parse-uri-extra/invalid-secret",        test_invalid_secret_rejected);
    g_test_add_func ("/parse-uri-extra/roundtrip-totp",        test_roundtrip_parse_emit_parse);
    g_test_add_func ("/parse-uri-extra/roundtrip-hotp",        test_roundtrip_hotp_parse_emit_parse);
    g_test_add_func ("/parse-uri-extra/roundtrip-percent",     test_roundtrip_percent_in_account);
    g_test_add_func ("/parse-uri-extra/roundtrip-colon",       test_roundtrip_colon_in_issuer);
    g_test_add_func ("/parse-uri-extra/encoded-separator",     test_encoded_separator_still_accepted);
    g_test_add_func ("/parse-uri-extra/encoded-separator-colon-account", test_encoded_separator_colon_in_account);
    g_test_add_func ("/parse-uri-extra/percent-issuer-param",  test_percent_in_issuer_param);
    g_test_add_func ("/parse-uri-extra/steam-single-issuer",   test_steam_uri_has_one_issuer);
    g_test_add_func ("/parse-uri-extra/roundtrip-colon-account-no-issuer", test_roundtrip_colon_in_account_without_issuer);
    g_test_add_func ("/parse-uri-extra/bom-crlf-prefixed-lines", test_bom_crlf_and_prefixed_lines);

    return g_test_run ();
}
