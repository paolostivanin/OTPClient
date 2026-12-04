#define _DEFAULT_SOURCE
#include <glib.h>
#include <gcrypt.h>
#include <string.h>
#include "common.h"
#include "password-strength.h"
#include <zxcvbn.h>

/* The test binds no text domain and never calls setlocale, so the
 * translatable strings come back as their msgids and can be compared. */
#define HINT_LONGER   "Use a longer password"
#define HINT_WORDS    "Avoid common words and names, even with letters swapped for symbols"
#define HINT_KEYBOARD "Avoid keyboard patterns like qwerty"
#define HINT_DATES    "Avoid dates and years"
#define HINT_REPEATS  "Avoid repeated characters or words"
#define HINT_SEQUENCE "Avoid sequences like abc or 123"

static const gchar generator_alphabet[] = "abcdefghijkmnpqrstuvwxyz23456789";

static gdouble
bits_of (const gchar *pwd)
{
    gdouble bits = -1;
    password_strength_estimate (pwd, &bits, NULL);
    return bits;
}

static gchar *
repeat_string (const gchar *unit, guint times)
{
    GString *s = g_string_new (NULL);
    for (guint i = 0; i < times; i++)
        g_string_append (s, unit);
    return g_string_free (s, FALSE);
}

static void
test_common_passwords_are_very_weak (void)
{
    const gchar *weak[] = { "password", "123456", "qwerty", "letmein", NULL };
    for (guint i = 0; weak[i] != NULL; i++) {
        const gchar *hint = NULL;
        PwdStrength s = password_strength_estimate (weak[i], NULL, &hint);
        g_assert_cmpint (s, ==, PWD_STRENGTH_VERY_WEAK);
        g_assert_nonnull (hint);
    }
}

/* One input per bucket. These are brute-force-only strings (no dictionary,
 * keyboard or sequence part), so their score is length times log2 of the
 * character set and sits at least 3.7 bits away from every threshold. */
static void
test_each_bucket (void)
{
    g_assert_cmpint (password_strength_estimate ("Xk9#", NULL, NULL), ==, PWD_STRENGTH_VERY_WEAK);
    g_assert_cmpint (password_strength_estimate ("Xk9#vB", NULL, NULL), ==, PWD_STRENGTH_WEAK);
    g_assert_cmpint (password_strength_estimate ("Xk9#vB7&p", NULL, NULL), ==, PWD_STRENGTH_GOOD);
    const gchar *hint = "unset";
    g_assert_cmpint (password_strength_estimate ("Xk9#vB7&pL4@", NULL, &hint), ==, PWD_STRENGTH_STRONG);
    g_assert_null (hint);
}

static void
test_bucket_boundaries (void)
{
    g_assert_cmpint (password_strength_from_bits (-1.0), ==, PWD_STRENGTH_VERY_WEAK);
    g_assert_cmpint (password_strength_from_bits (0.0), ==, PWD_STRENGTH_VERY_WEAK);
    g_assert_cmpint (password_strength_from_bits (29.999), ==, PWD_STRENGTH_VERY_WEAK);
    g_assert_cmpint (password_strength_from_bits (30.0), ==, PWD_STRENGTH_WEAK);
    g_assert_cmpint (password_strength_from_bits (49.999), ==, PWD_STRENGTH_WEAK);
    g_assert_cmpint (password_strength_from_bits (50.0), ==, PWD_STRENGTH_GOOD);
    g_assert_cmpint (password_strength_from_bits (69.999), ==, PWD_STRENGTH_GOOD);
    g_assert_cmpint (password_strength_from_bits (70.0), ==, PWD_STRENGTH_STRONG);
    g_assert_cmpint (password_strength_from_bits (1000.0), ==, PWD_STRENGTH_STRONG);
}

/* The app's own name is in zxcvbn's user dictionary. Without it these score
 * about 19 and 21.5 bits, so the assertions fail if the dictionary is lost. */
static void
test_user_dictionary (void)
{
    const gchar *hint = NULL;
    g_assert_cmpfloat (bits_of ("otpclient"), <, 5.0);
    g_assert_cmpfloat (bits_of ("0tpc1ient"), <, 5.0);
    password_strength_estimate ("otpclient", NULL, &hint);
    g_assert_cmpstr (hint, ==, HINT_WORDS);
}

static void
assert_hint (const gchar *pwd, const gchar *expected)
{
    const gchar *hint = NULL;
    password_strength_estimate (pwd, NULL, &hint);
    if (g_strcmp0 (hint, expected) != 0)
        g_test_message ("hint for \"%s\": %s", pwd, hint);
    g_assert_cmpstr (hint, ==, expected);
}

static void
test_hints (void)
{
    assert_hint ("password", HINT_WORDS);
    assert_hint ("p@ssw0rd", HINT_WORDS);
    assert_hint ("asdfghjkl;", HINT_KEYBOARD);
    assert_hint ("12/05/1987", HINT_DATES);
    assert_hint ("zzzzzzzz", HINT_REPEATS);
    assert_hint ("abcdefgh", HINT_SEQUENCE);
    /* The longest weak part decides. */
    assert_hint ("zzz12/05/1987", HINT_DATES);
    assert_hint ("abcdefghijk1987", HINT_SEQUENCE);
    /* A repeated part is a repetition, whatever the part is. */
    assert_hint ("passwordpassword", HINT_REPEATS);
    assert_hint ("Xk9#Xk9#Xk9#Xk9#", HINT_REPEATS);
    /* One- and two-character matches inside random text do not count: the
     * trailing "!" alone is a dictionary match. */
    assert_hint ("Xk9#vB7&p!", HINT_LONGER);
}

static void
test_empty_and_null (void)
{
    const gchar *hint = NULL;
    gdouble bits = -1;
    g_assert_cmpint (password_strength_estimate (NULL, &bits, &hint), ==, PWD_STRENGTH_VERY_WEAK);
    g_assert_cmpfloat (bits, ==, 0.0);
    g_assert_cmpstr (hint, ==, HINT_LONGER);
    hint = NULL;
    bits = -1;
    g_assert_cmpint (password_strength_estimate ("", &bits, &hint), ==, PWD_STRENGTH_VERY_WEAK);
    g_assert_cmpfloat (bits, ==, 0.0);
    g_assert_cmpstr (hint, ==, HINT_LONGER);
    /* Both out-parameters are optional. */
    g_assert_cmpint (password_strength_estimate ("Xk9#vB7&pL4@", NULL, NULL), ==, PWD_STRENGTH_STRONG);
}

/* Only the first 128 bytes are evaluated. Relations rather than bit values:
 * zxcvbn 2.4 and 2.5 score inputs over 100 bytes differently. */
static void
test_long_input_is_capped (void)
{
    g_autofree gchar *a127 = g_strnfill (127, 'a');
    g_autofree gchar *a128 = g_strnfill (128, 'a');
    g_autofree gchar *a129 = g_strnfill (129, 'a');
    g_autofree gchar *a10000 = g_strnfill (10000, 'a');
    g_autofree gchar *a128_tail = g_strconcat (a128, "Z9!\xc3\xa9", NULL);

    gdouble at_cap = bits_of (a128);
    g_assert_cmpfloat (bits_of (a127), <, at_cap);
    g_assert_cmpfloat (bits_of (a129), ==, at_cap);
    g_assert_cmpfloat (bits_of (a10000), ==, at_cap);
    g_assert_cmpfloat (bits_of (a128_tail), ==, at_cap);
    g_assert_cmpint (password_strength_estimate (a10000, NULL, NULL), ==, PWD_STRENGTH_VERY_WEAK);
}

/* A cut that lands inside a multi-byte character backs up to its start, so
 * the result equals the estimate of the whole characters before it. Each
 * case puts byte 128 on a continuation byte, backing up 1, 2 and 3 bytes. */
static void
test_cut_respects_utf8 (void)
{
    g_autofree gchar *e_acute_100 = repeat_string ("\xc3\xa9", 100);
    g_autofree gchar *e_acute_63 = repeat_string ("\xc3\xa9", 63);
    g_autofree gchar *two_byte_long = g_strconcat ("x", e_acute_100, NULL);
    g_autofree gchar *two_byte_cut = g_strconcat ("x", e_acute_63, NULL);
    g_assert_cmpuint (strlen (two_byte_cut), ==, 127);
    g_assert_cmpfloat (bits_of (two_byte_long), ==, bits_of (two_byte_cut));

    g_autofree gchar *euro_50 = repeat_string ("\xe2\x82\xac", 50);
    g_autofree gchar *euro_42 = repeat_string ("\xe2\x82\xac", 42);
    g_assert_cmpuint (strlen (euro_42), ==, 126);
    g_assert_cmpfloat (bits_of (euro_50), ==, bits_of (euro_42));

    g_autofree gchar *emoji_40 = repeat_string ("\xf0\x9f\x98\x80", 40);
    g_autofree gchar *emoji_31 = repeat_string ("\xf0\x9f\x98\x80", 31);
    g_autofree gchar *four_byte_long = g_strconcat ("x", emoji_40, NULL);
    g_autofree gchar *four_byte_cut = g_strconcat ("x", emoji_31, NULL);
    g_assert_cmpuint (strlen (four_byte_cut), ==, 125);
    g_assert_cmpfloat (bits_of (four_byte_long), ==, bits_of (four_byte_cut));
}

/* Invalid UTF-8 (a run of continuation bytes) backs up at most three bytes
 * instead of eating the whole password. */
static void
test_invalid_utf8_backoff_is_bounded (void)
{
    g_autofree gchar *junk = g_strnfill (200, '\xbf');
    g_autofree gchar *pwd = g_strconcat ("A", junk, NULL);
    g_autofree gchar *expected = g_strndup (pwd, 125);
    gdouble bits = bits_of (pwd);
    g_assert_cmpfloat (bits, >, 0.0);
    g_assert_cmpfloat (bits, ==, bits_of (expected));
}

static void
assert_generated_format (const gchar *pwd)
{
    g_assert_cmpuint (strlen (pwd), ==, PASSWORD_GENERATE_LEN);
    for (gsize i = 0; i < PASSWORD_GENERATE_LEN; i++) {
        if (i == 5 || i == 11 || i == 17 || i == 23)
            g_assert_cmpint (pwd[i], ==, '-');
        else
            g_assert_nonnull (strchr (generator_alphabet, pwd[i]));
    }
}

/* Beyond ASCII. zxcvbn alone counts bytes: three emoji came out at 80 bits,
 * Strong. The folded estimate prices characters instead (see
 * password-strength.c), and hints count characters. */
#define XMAS_EMOJI   "\xf0\x9f\x8e\x84\xf0\x9f\x8e\x81\xf0\x9f\x8e\x85"   /* tree, gift, Santa */
#define HELLO_WORLD  "\xe4\xbd\xa0\xe5\xa5\xbd\xe4\xb8\x96\xe7\x95\x8c"   /* four Han characters */
#define E_ACUTE      "\xc3\xa9"
#define PAROL        "\xd0\xbf\xd0\xb0\xd1\x80\xd0\xbe\xd0\xbb\xd1\x8c"   /* Russian "password" */
#define FW_PASSWORD  "\xef\xbd\x90\xef\xbd\x81\xef\xbd\x93\xef\xbd\x93\xef\xbd\x97\xef\xbd\x8f\xef\xbd\x92\xef\xbd\x84"
#define ZWJ          "\xe2\x80\x8d"
#define MAN          "\xf0\x9f\x91\xa8"
#define WOMAN        "\xf0\x9f\x91\xa9"
#define GIRL         "\xf0\x9f\x91\xa7"

static void
assert_level_and_hint (const gchar *pwd,
                       PwdStrength  level,
                       const gchar *hint)
{
    const gchar *got = NULL;
    gdouble bits = 0;
    PwdStrength strength = password_strength_estimate (pwd, &bits, &got);
    if (strength != level || g_strcmp0 (got, hint) != 0)
        g_test_message ("'%s': %.2f bits, %s, hint '%s'", pwd, bits,
                        password_strength_label (strength), got);
    g_assert_cmpint (strength, ==, level);
    g_assert_cmpstr (got, ==, hint);
}

static void
test_unicode (void)
{
    /* Symbols from large sets: 11 bits apiece, not 4 bytes' worth. */
    assert_level_and_hint (XMAS_EMOJI, PWD_STRENGTH_WEAK, HINT_LONGER);
    assert_level_and_hint (HELLO_WORLD, PWD_STRENGTH_WEAK, HINT_LONGER);
    /* Letters of an alphabet zxcvbn has no dictionary for: 4 bits each. */
    assert_level_and_hint (PAROL, PWD_STRENGTH_VERY_WEAK, HINT_LONGER);
    /* Two characters are too short for the repetition hint, which needs
     * three, however many bytes they take. Three are enough. */
    assert_level_and_hint (E_ACUTE E_ACUTE, PWD_STRENGTH_VERY_WEAK, HINT_LONGER);
    assert_level_and_hint (E_ACUTE E_ACUTE E_ACUTE, PWD_STRENGTH_VERY_WEAK, HINT_REPEATS);
    /* Accents and fullwidth forms fold to the word underneath. */
    assert_level_and_hint ("p\xc3\xa2ssword", PWD_STRENGTH_VERY_WEAK, HINT_WORDS);
    assert_level_and_hint (FW_PASSWORD, PWD_STRENGTH_VERY_WEAK, HINT_WORDS);
    /* A repeat is worth a bit, a repeated accent nothing. */
    g_assert_cmpfloat (bits_of (MAN MAN MAN MAN), ==, bits_of (MAN) + 3.0);
    g_autofree gchar *many_e = repeat_string (E_ACUTE, 40);
    g_assert_cmpint (password_strength_estimate (many_e, NULL, NULL), ==, PWD_STRENGTH_VERY_WEAK);
    /* Joiners only shape the emoji around them. */
    g_assert_cmpfloat (bits_of (MAN ZWJ WOMAN ZWJ GIRL), ==, bits_of (MAN WOMAN GIRL));
    /* Not UTF-8: each distinct byte is priced like a letter. */
    g_assert_cmpint (password_strength_estimate ("\xff\xfe\xfd", NULL, NULL), ==, PWD_STRENGTH_VERY_WEAK);
    g_assert_cmpfloat (bits_of ("\xff\xff\xff"), <, bits_of ("\xff\xfe\xfd"));
    /* A strong password stays strong with a symbol added, and enough
     * characters from a large set are strong on their own. */
    g_assert_cmpint (password_strength_estimate ("Tq7vN2kLp9xRw4m" XMAS_EMOJI, NULL, NULL), ==, PWD_STRENGTH_STRONG);
    g_assert_cmpint (password_strength_estimate (HELLO_WORLD XMAS_EMOJI "\xe6\x9c\x88", NULL, NULL), ==, PWD_STRENGTH_STRONG);
}

/* ASCII never takes the folded path: the estimate is zxcvbn's own. */
static void
test_ascii_is_plain_zxcvbn (void)
{
    static const char *user_dict[] = { "otpclient", NULL };
    const gchar *samples[] = { "password", "Xk9#vB7&p!", "otpclient2024", "Tq7-vN2k-Lp9x-Rw4m", "zzzzzzzz", NULL };
    for (guint i = 0; samples[i] != NULL; i++)
        g_assert_cmpfloat (bits_of (samples[i]), ==, ZxcvbnMatch (samples[i], user_dict, NULL));
}

static void
test_generated_passwords (void)
{
    g_autoptr (GHashTable) seen = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
    gboolean symbols[256] = { FALSE };
    for (guint n = 0; n < 1000; n++) {
        gchar *pwd = password_generate ();
        g_assert_nonnull (pwd);
        g_assert_true (gcry_is_secure (pwd));
        assert_generated_format (pwd);
        const gchar *hint = "unset";
        g_assert_cmpint (password_strength_estimate (pwd, NULL, &hint), ==, PWD_STRENGTH_STRONG);
        g_assert_null (hint);
        g_assert_true (g_hash_table_add (seen, g_strdup (pwd)));
        if (n < 200)
            for (const gchar *c = pwd; *c != '\0'; c++)
                symbols[(guchar) *c] = TRUE;
        explicit_bzero (pwd, PASSWORD_GENERATE_LEN);
        gcry_free (pwd);
    }
    /* Every symbol shows up within 200 passwords (4000 draws from 32), unless
     * the mask or the alphabet is wrong. A false failure is about 1e-67. */
    for (const gchar *c = generator_alphabet; *c != '\0'; c++)
        g_assert_true (symbols[(guchar) *c]);
}

static void
test_labels (void)
{
    g_autoptr (GHashTable) labels = g_hash_table_new (g_str_hash, g_str_equal);
    for (PwdStrength s = PWD_STRENGTH_VERY_WEAK; s <= PWD_STRENGTH_STRONG; s++) {
        const gchar *label = password_strength_label (s);
        g_assert_nonnull (label);
        g_assert_cmpstr (label, !=, "");
        g_assert_true (g_hash_table_add (labels, (gpointer) label));
    }
    g_assert_cmpstr (password_strength_label ((PwdStrength) 42), ==, "");
}

/* With the secure memory pool full, the estimate is unchanged (short input
 * in place, long input through the stack fallback) and the generator
 * reports failure instead of returning ordinary memory. */
static void
test_secure_memory_exhausted (void)
{
    if (g_test_subprocess ()) {
        const gchar *short_input = "Xk9#vB7&pL4@";
        g_autofree gchar *pad = g_strnfill (150, 'q');
        g_autofree gchar *long_input = g_strconcat (short_input, pad, NULL);
        /* Folded on a secure buffer too, which falls back the same way. */
        const gchar *unicode_input = "p\xc3\xa2ssword";
        PwdStrength short_before = password_strength_estimate (short_input, NULL, NULL);
        gdouble long_before = bits_of (long_input);
        gdouble unicode_before = bits_of (unicode_input);

        g_autoptr (GPtrArray) hold = g_ptr_array_new_with_free_func (gcry_free);
        for (gsize size = 64 * 1024 * 1024; size > 0; ) {
            gpointer p = gcry_malloc_secure (size);
            if (p != NULL)
                g_ptr_array_add (hold, p);
            else
                size /= 2;
        }
        g_assert_null (gcry_malloc_secure (1));

        const gchar *hint = "unset";
        g_assert_cmpint (password_strength_estimate (short_input, NULL, &hint), ==, short_before);
        g_assert_null (hint);
        g_assert_cmpfloat (bits_of (long_input), ==, long_before);
        g_assert_cmpfloat (bits_of (unicode_input), ==, unicode_before);
        hint = NULL;
        password_strength_estimate (unicode_input, NULL, &hint);
        g_assert_cmpstr (hint, ==, HINT_WORDS);
        g_assert_null (password_generate ());
        return;
    }
    g_test_trap_subprocess (NULL, 0, G_TEST_SUBPROCESS_DEFAULT);
    g_test_trap_assert_passed ();
}

int
main (int argc, char **argv)
{
    g_test_init (&argc, &argv, NULL);
    gchar *error = init_libs (DEFAULT_MEMLOCK_VALUE);
    g_assert_null (error);

    g_test_add_func ("/password-strength/common-very-weak", test_common_passwords_are_very_weak);
    g_test_add_func ("/password-strength/each-bucket", test_each_bucket);
    g_test_add_func ("/password-strength/bucket-boundaries", test_bucket_boundaries);
    g_test_add_func ("/password-strength/user-dictionary", test_user_dictionary);
    g_test_add_func ("/password-strength/hints", test_hints);
    g_test_add_func ("/password-strength/empty-and-null", test_empty_and_null);
    g_test_add_func ("/password-strength/long-input-capped", test_long_input_is_capped);
    g_test_add_func ("/password-strength/cut-respects-utf8", test_cut_respects_utf8);
    g_test_add_func ("/password-strength/invalid-utf8-bounded", test_invalid_utf8_backoff_is_bounded);
    g_test_add_func ("/password-strength/unicode", test_unicode);
    g_test_add_func ("/password-strength/ascii-is-plain-zxcvbn", test_ascii_is_plain_zxcvbn);
    g_test_add_func ("/password-strength/generated", test_generated_passwords);
    g_test_add_func ("/password-strength/labels", test_labels);
    g_test_add_func ("/password-strength/secure-memory-exhausted", test_secure_memory_exhausted);

    return g_test_run ();
}
