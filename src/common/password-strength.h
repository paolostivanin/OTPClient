#pragma once

#include <glib.h>

G_BEGIN_DECLS

/* Strength buckets for a database or export password, from the zxcvbn
 * estimate of how many guesses an attacker needs. The thresholds live in
 * password-strength.c next to the reasoning behind them. */
typedef enum {
    PWD_STRENGTH_VERY_WEAK,
    PWD_STRENGTH_WEAK,
    PWD_STRENGTH_GOOD,
    PWD_STRENGTH_STRONG
} PwdStrength;

/* Length of password_generate()'s result, not counting the NUL: five groups
 * of five characters joined by four dashes. */
#define PASSWORD_GENERATE_LEN 29

/* Estimates the strength of pwd. bits_out (optional) receives the zxcvbn
 * estimate in bits. hint_out (optional) receives a translated, static
 * suggestion for improving the password, or NULL when it is already strong.
 * NULL or empty pwd is VERY_WEAK. Only the first 128 bytes are evaluated.
 * Never fails: a full secure memory pool does not change the result. */
PwdStrength  password_strength_estimate (const gchar  *pwd,
                                         gdouble      *bits_out,
                                         const gchar **hint_out);

/* The level for a zxcvbn estimate of bits. password_strength_estimate()
 * uses it; exposed so the bucket boundaries can be tested exactly. */
PwdStrength  password_strength_from_bits (gdouble       bits);

/* Translated, static label for a strength level ("Very weak", ...). */
const gchar *password_strength_label    (PwdStrength   strength);

/* Returns a random password of PASSWORD_GENERATE_LEN characters from a
 * 32-symbol alphabet without look-alike characters (125 bits), in
 * libgcrypt secure memory. The caller wipes it and frees it with
 * gcry_free(). NULL if secure memory is exhausted. */
gchar       *password_generate          (void);

G_END_DECLS
