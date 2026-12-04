#define _DEFAULT_SOURCE
#include <glib/gi18n.h>
#include <gcrypt.h>
#include <string.h>
#include <zxcvbn.h>
#include "password-strength.h"

/* Only this many bytes are evaluated. zxcvbn allocates per input byte, and
 * before 2.5 its repeat matching also grew super-linearly with length, so a
 * huge paste must not reach it whole. A password this long that still scores
 * low is low because of its first 128 bytes anyway. */
#define PWD_STRENGTH_MAX_BYTES 128

/* Matches shorter than this are too weak a signal to drive the hint: in a
 * random password, a lone "a" or "7!" is still a dictionary match. Three is
 * zxcvbn's own minimum for sequence and keyboard-pattern matches. */
#define PWD_STRENGTH_HINT_MIN_MATCH 3

/* Thresholds, in bits of zxcvbn guess entropy. The database key comes from
 * Argon2id at 128 MiB and 4 passes by default, which keeps an offline
 * attacker to very roughly a thousand guesses per second per GPU:
 *  - below 30 bits falls within days on a single GPU;
 *  - below 50 bits is within reach of a large, patient cluster;
 *  - 70 bits and above is out of reach for any realistic attacker.
 * Rough numbers, but the buckets only need to be in the right ballpark.
 * The export dialog reuses the same buckets although some export formats
 * use a cheaper KDF (2FAS: PBKDF2, 10000 iterations), so for those the
 * labels are optimistic by about ten bits. */
#define PWD_STRENGTH_WEAK_BITS   30.0
#define PWD_STRENGTH_GOOD_BITS   50.0
#define PWD_STRENGTH_STRONG_BITS 70.0

/* zxcvbn works on bytes and knows only ASCII: every byte of a multibyte
 * character counts as a symbol of its own, and its dictionaries never match
 * through an accent. Three emoji scored 80 bits that way, Strong, and
 * "password" with a circumflex on the a escaped the dictionary entirely. So
 * text beyond ASCII also gets a second estimate, on a folded copy, and the
 * lower of the two wins:
 *  - a character that is ASCII plus accents, or a width or compatibility
 *    variant of ASCII (fullwidth input, ligatures), is replaced by that
 *    ASCII text, worth PWD_STRENGTH_FOLD_BITS extra the first time;
 *  - any other character is left out and priced by itself, the first time
 *    it appears, then PWD_STRENGTH_REPEAT_BITS for every repeat:
 *    PWD_STRENGTH_LARGE_SET_BITS for one from a set of thousands (Han,
 *    Hangul and Yi characters, emoji and other pictographs: people pick
 *    from the 2,000 to 4,000 they can type, and 11 bits is the low end, on
 *    purpose, since a guesser tries the popular ones first);
 *    PWD_STRENGTH_LETTER_BITS for a letter of any other script, or a byte
 *    that is not valid UTF-8: about what a letter of a 26 to 40 letter
 *    alphabet is worth, rounded down because no dictionary here knows
 *    those languages; nothing for joiners and variation selectors, which
 *    only shape the character before them. */
#define PWD_STRENGTH_LARGE_SET_BITS 11.0
#define PWD_STRENGTH_LETTER_BITS    4.0
#define PWD_STRENGTH_REPEAT_BITS    1.0
#define PWD_STRENGTH_FOLD_BITS      2.0

/* Stands for a byte that is not valid UTF-8, one value per byte value (most
 * likely a letter in a legacy 8-bit charset). Above the last code point, so
 * no character can collide with it. */
#define PWD_STRENGTH_INVALID_BYTE(b) (0x110000u + (guchar) (b))

#define PASSWORD_GENERATE_CHARS 25
#define PASSWORD_GENERATE_GROUP 5

static const gchar *
hint_for_match_type (int type)
{
    /* zxcvbn adds MULTIPLE_MATCH to the base type when a part repeats,
     * whatever that part is ("Xk9#Xk9#" comes back as a repeated brute
     * force match), so the repetition is what the user should fix. */
    if (type & MULTIPLE_MATCH)
        return _("Avoid repeated characters or words");

    switch (type) {
        case DICTIONARY_MATCH:
        case DICT_LEET_MATCH:
        case USER_MATCH:
        case USER_LEET_MATCH:
            return _("Avoid common words and names, even with letters swapped for symbols");
        case SPATIAL_MATCH:
            return _("Avoid keyboard patterns like qwerty");
        case DATE_MATCH:
        case YEAR_MATCH:
            return _("Avoid dates and years");
        case REPEATS_MATCH:
            return _("Avoid repeated characters or words");
        case SEQUENCE_MATCH:
            return _("Avoid sequences like abc or 123");
        default:
            return NULL;
    }
}

/* What a character outside ASCII that does not fold is worth the first time
 * it appears. */
static gdouble
symbol_bits (gunichar c)
{
    if (c > 0x10FFFF)
        return PWD_STRENGTH_LETTER_BITS;
    if (g_unichar_ismark (c) || g_unichar_type (c) == G_UNICODE_FORMAT)
        return 0.0;
    switch (g_unichar_get_script (c)) {
        case G_UNICODE_SCRIPT_HAN:
        case G_UNICODE_SCRIPT_HANGUL:
        case G_UNICODE_SCRIPT_YI:
            return PWD_STRENGTH_LARGE_SET_BITS;
        default:
            break;
    }
    if (g_unichar_type (c) == G_UNICODE_OTHER_SYMBOL)
        return PWD_STRENGTH_LARGE_SET_BITS;
    return PWD_STRENGTH_LETTER_BITS;
}

/* Builds the folded copy described above into folded (folded_size bytes,
 * NUL-terminated, cut if it would overflow) and returns the extra bits.
 * Every buffer holding password characters is wiped before returning. */
static gdouble
fold_non_ascii (const gchar *input,
                gsize        len,
                gchar       *folded,
                gsize        folded_size)
{
    /* Each character takes at least one input byte, so len bounds them. */
    gunichar seen[PWD_STRENGTH_MAX_BYTES];
    gsize n_seen = 0;
    gsize out = 0;
    gdouble extra = 0.0;
    const gchar *p = input;
    const gchar *end = input + len;
    while (p < end) {
        gunichar c;
        if ((guchar) *p < 0x80) {
            c = (guchar) *p++;
        } else {
            c = g_utf8_get_char_validated (p, end - p);
            if (c == (gunichar) -1 || c == (gunichar) -2) {
                c = PWD_STRENGTH_INVALID_BYTE (*p);
                p++;
            } else {
                p = g_utf8_next_char (p);
            }
        }
        if (c < 0x80) {
            if (out + 1 < folded_size)
                folded[out++] = (gchar) c;
            continue;
        }

        gunichar dec[G_UNICHAR_MAX_DECOMPOSITION_LENGTH];
        gsize n_dec = c > 0x10FFFF ? 0 : g_unichar_fully_decompose (c, TRUE, dec, G_N_ELEMENTS (dec));
        gboolean foldable = FALSE;
        for (gsize i = 0; i < n_dec; i++) {
            if (dec[i] < 0x80) {
                foldable = TRUE;
            } else if (!g_unichar_ismark (dec[i])) {
                foldable = FALSE;
                break;
            }
        }
        if (foldable)
            for (gsize i = 0; i < n_dec; i++)
                if (dec[i] < 0x80 && out + 1 < folded_size)
                    folded[out++] = (gchar) dec[i];
        explicit_bzero (dec, sizeof (dec));

        gboolean repeat = FALSE;
        for (gsize i = 0; i < n_seen && !repeat; i++)
            repeat = (seen[i] == c);
        if (!repeat && n_seen < G_N_ELEMENTS (seen))
            seen[n_seen++] = c;
        gdouble first = foldable ? PWD_STRENGTH_FOLD_BITS : symbol_bits (c);
        if (!repeat)
            extra += first;
        else if (!foldable && first > 0.0)
            extra += PWD_STRENGTH_REPEAT_BITS;
    }
    folded[out] = '\0';
    explicit_bzero (seen, sizeof (seen));
    return extra;
}

PwdStrength
password_strength_from_bits (gdouble bits)
{
    if (bits < PWD_STRENGTH_WEAK_BITS)
        return PWD_STRENGTH_VERY_WEAK;
    if (bits < PWD_STRENGTH_GOOD_BITS)
        return PWD_STRENGTH_WEAK;
    if (bits < PWD_STRENGTH_STRONG_BITS)
        return PWD_STRENGTH_GOOD;
    return PWD_STRENGTH_STRONG;
}

PwdStrength
password_strength_estimate (const gchar  *pwd,
                            gdouble      *bits_out,
                            const gchar **hint_out)
{
    if (bits_out != NULL)
        *bits_out = 0.0;
    if (hint_out != NULL)
        *hint_out = NULL;

    if (pwd == NULL || pwd[0] == '\0') {
        if (hint_out != NULL)
            *hint_out = _("Use a longer password");
        return PWD_STRENGTH_VERY_WEAK;
    }

    /* zxcvbn needs a NUL-terminated string, so a password over the cap is
     * copied up to it, backing up at most three continuation bytes so the
     * cut never splits a valid UTF-8 sequence. The copy goes to secure
     * memory when the pool has room, otherwise to a stack buffer that is
     * wiped right after: running out of secure memory must not turn a
     * strong password into "very weak". Shorter passwords are evaluated in
     * place; both callers already hold them in secure memory. */
    const gchar *input = pwd;
    gchar *secure_copy = NULL;
    gchar stack_copy[PWD_STRENGTH_MAX_BYTES + 1];
    gsize len = strlen (pwd);
    if (len > PWD_STRENGTH_MAX_BYTES) {
        len = PWD_STRENGTH_MAX_BYTES;
        for (guint k = 0; k < 3 && (((guchar) pwd[len]) & 0xC0) == 0x80; k++)
            len--;
        secure_copy = gcry_calloc_secure (len + 1, 1);
        gchar *copy = secure_copy != NULL ? secure_copy : stack_copy;
        memcpy (copy, pwd, len);
        copy[len] = '\0';
        input = copy;
    }

    gboolean ascii = TRUE;
    for (gsize i = 0; i < len && ascii; i++)
        ascii = ((guchar) input[i] < 0x80);

    /* The match list holds offsets and entropies, not substrings. For ASCII
     * its lengths are characters; for anything else the hint comes from the
     * folded copy, whose lengths are characters too. */
    static const char *user_dict[] = { "otpclient", NULL };
    ZxcMatch_t *info = NULL;
    gdouble bits = ZxcvbnMatch (input, user_dict, ascii ? &info : NULL);
    if (!ascii) {
        gchar *folded_secure = gcry_calloc_secure (PWD_STRENGTH_MAX_BYTES + 1, 1);
        gchar folded_stack[PWD_STRENGTH_MAX_BYTES + 1];
        gchar *folded = folded_secure != NULL ? folded_secure : folded_stack;
        gdouble folded_bits = fold_non_ascii (input, len, folded, PWD_STRENGTH_MAX_BYTES + 1);
        if (folded[0] != '\0')
            folded_bits += ZxcvbnMatch (folded, user_dict, &info);
        bits = MIN (bits, folded_bits);
        explicit_bzero (folded, PWD_STRENGTH_MAX_BYTES + 1);
        gcry_free (folded_secure);
    }

    const gchar *hint = NULL;
    int longest = PWD_STRENGTH_HINT_MIN_MATCH - 1;
    for (ZxcMatch_t *m = info; m != NULL; m = m->Next) {
        const gchar *candidate = hint_for_match_type (m->Type);
        if (candidate != NULL && m->Length > longest) {
            longest = m->Length;
            hint = candidate;
        }
    }
    ZxcvbnFreeInfo (info);
    if (input != pwd) {
        explicit_bzero ((gchar *) input, len);
        gcry_free (secure_copy);
    }

    PwdStrength strength = password_strength_from_bits (bits);

    if (bits_out != NULL)
        *bits_out = bits;
    if (hint_out != NULL && strength != PWD_STRENGTH_STRONG)
        *hint_out = hint != NULL ? hint : _("Use a longer password");

    return strength;
}

const gchar *
password_strength_label (PwdStrength strength)
{
    switch (strength) {
        case PWD_STRENGTH_VERY_WEAK:
            return _("Very weak");
        case PWD_STRENGTH_WEAK:
            return _("Weak");
        case PWD_STRENGTH_GOOD:
            return _("Good");
        case PWD_STRENGTH_STRONG:
            return _("Strong");
        default:
            return "";
    }
}

gchar *
password_generate (void)
{
    /* 32 symbols, so a random byte masked to 5 bits picks one without bias
     * (256 is a multiple of 32). No l, o, 0 or 1, which are easy to misread
     * when the password is written down. */
    static const gchar alphabet[] = "abcdefghijkmnpqrstuvwxyz23456789";
    G_STATIC_ASSERT (sizeof (alphabet) - 1 == 32);
    G_STATIC_ASSERT (PASSWORD_GENERATE_CHARS + PASSWORD_GENERATE_CHARS / PASSWORD_GENERATE_GROUP - 1
                     == PASSWORD_GENERATE_LEN);

    guchar *rnd = gcry_malloc_secure (PASSWORD_GENERATE_CHARS);
    gchar *out = gcry_calloc_secure (PASSWORD_GENERATE_LEN + 1, 1);
    if (rnd == NULL || out == NULL) {
        gcry_free (rnd);
        gcry_free (out);
        return NULL;
    }

    gcry_randomize (rnd, PASSWORD_GENERATE_CHARS, GCRY_STRONG_RANDOM);
    gsize pos = 0;
    for (gsize i = 0; i < PASSWORD_GENERATE_CHARS; i++) {
        if (i > 0 && i % PASSWORD_GENERATE_GROUP == 0)
            out[pos++] = '-';
        out[pos++] = alphabet[rnd[i] & 31];
    }
    out[pos] = '\0';

    explicit_bzero (rnd, PASSWORD_GENERATE_CHARS);
    gcry_free (rnd);
    return out;
}
