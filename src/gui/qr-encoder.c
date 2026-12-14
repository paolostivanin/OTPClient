#define _DEFAULT_SOURCE
#include <string.h>
#include "qr-encoder.h"

/* A QR Code model 2 encoder (ISO/IEC 18004) limited to what the display
 * dialog needs: byte mode, error correction level M, the smallest version
 * that fits and the mask with the lowest penalty. The payload is a token's
 * otpauth URI, so the working buffers are wiped before they are freed. */

#define MAX_VERSION       40u
#define MAX_CODEWORDS     3706u  /* data and error correction, version 40 */
#define MAX_ECC_PER_BLOCK 30u

#define PENALTY_N1 3u
#define PENALTY_N2 3u
#define PENALTY_N3 40u
#define PENALTY_N4 10u

/* Level M error correction codewords per block, and the number of blocks,
 * for versions 1 to 40 (ISO/IEC 18004 Table 9). */
static const guint8 ecc_per_block[MAX_VERSION + 1] = {
    0,  10, 16, 26, 18, 24, 16, 18, 22, 22, 26,
        30, 22, 22, 24, 24, 28, 28, 26, 26, 26,
        26, 28, 28, 28, 28, 28, 28, 28, 28, 28,
        28, 28, 28, 28, 28, 28, 28, 28, 28, 28,
};

static const guint8 block_count[MAX_VERSION + 1] = {
    0,   1,  1,  1,  2,  2,  4,  4,  4,  5,  5,
         5,  8,  9,  9, 10, 10, 11, 13, 14, 16,
        17, 17, 18, 20, 21, 23, 25, 26, 28, 29,
        31, 33, 35, 37, 38, 40, 43, 45, 47, 49,
};

typedef struct {
    guint side;
    guint8 data[MAX_CODEWORDS];
    guint8 ecc[MAX_CODEWORDS];
    guint8 codewords[MAX_CODEWORDS];
    guint8 reserved[QR_ENCODER_MAX_MODULES];  /* function patterns */
    guint8 base[QR_ENCODER_MAX_MODULES];      /* before masking */
    guint8 trial[QR_ENCODER_MAX_MODULES];     /* with a candidate mask */
} QrWork;

/* Modules left for codewords and remainder bits once the function
 * patterns are placed. */
static guint
raw_data_modules (guint version)
{
    guint modules = (16 * version + 128) * version + 64;
    if (version >= 2) {
        guint align = version / 7 + 2;
        modules -= (25 * align - 10) * align - 55;
        if (version >= 7)
            modules -= 36;
    }
    return modules;
}

static guint
data_codewords (guint version)
{
    return raw_data_modules (version) / 8 - (guint) ecc_per_block[version] * block_count[version];
}

static guint
count_bits (guint version)
{
    return version < 10 ? 8 : 16;
}

static guint
choose_version (gsize length)
{
    for (guint version = 1; version <= MAX_VERSION; version++) {
        gsize capacity = (data_codewords (version) * 8 - 4 - count_bits (version)) / 8;
        if (length <= capacity)
            return version;
    }
    return 0;
}

/* Multiplication in GF(256) modulo x^8 + x^4 + x^3 + x^2 + 1. */
static guint8
gf_multiply (guint8 x, guint8 y)
{
    guint product = 0;
    for (gint i = 7; i >= 0; i--) {
        product = (product << 1) ^ ((product >> 7) * 0x11Du);
        product ^= ((y >> i) & 1u) * x;
    }
    return (guint8) product;
}

/* Coefficients of (x - 2^0)(x - 2^1)...(x - 2^(degree-1)), highest power
 * first, without the leading 1. */
static void
rs_generator (guint8 *generator, guint degree)
{
    memset (generator, 0, degree);
    generator[degree - 1] = 1;
    guint8 root = 1;
    for (guint i = 0; i < degree; i++) {
        for (guint j = 0; j < degree; j++) {
            generator[j] = gf_multiply (generator[j], root);
            if (j + 1 < degree)
                generator[j] ^= generator[j + 1];
        }
        root = gf_multiply (root, 2);
    }
}

static void
rs_remainder (const guint8 *data,
              guint         length,
              const guint8 *generator,
              guint         degree,
              guint8       *remainder)
{
    memset (remainder, 0, degree);
    for (guint i = 0; i < length; i++) {
        guint8 factor = data[i] ^ remainder[0];
        memmove (remainder, remainder + 1, degree - 1);
        remainder[degree - 1] = 0;
        for (guint j = 0; j < degree; j++)
            remainder[j] ^= gf_multiply (generator[j], factor);
    }
}

static void
append_bits (guint8 *buffer, gsize *bit_length, guint value, guint count)
{
    while (count-- > 0) {
        if ((value >> count) & 1u)
            buffer[*bit_length >> 3] |= (guint8) (0x80u >> (*bit_length & 7u));
        (*bit_length)++;
    }
}

static void
build_data (QrWork *work, guint version, const guint8 *payload, gsize length)
{
    const gsize capacity = (gsize) data_codewords (version) * 8;
    gsize bits = 0;
    append_bits (work->data, &bits, 0x4, 4);  /* byte mode */
    append_bits (work->data, &bits, (guint) length, count_bits (version));
    for (gsize i = 0; i < length; i++)
        append_bits (work->data, &bits, payload[i], 8);
    /* The buffer starts zeroed, so the terminator of up to four zero bits
     * and the zero bits to the next byte boundary only move the end. */
    bits = MIN (bits + 4, capacity);
    bits = (bits + 7) & ~(gsize) 7;
    for (guint8 pad = 0xEC; bits < capacity; pad ^= 0xEC ^ 0x11)
        append_bits (work->data, &bits, pad, 8);
}

/* Splits the data into blocks, appends each block's error correction and
 * interleaves the result. Blocks differ by at most one data codeword and
 * the shorter ones come first. */
static void
add_error_correction (QrWork *work, guint version)
{
    const guint total = raw_data_modules (version) / 8;
    const guint blocks = block_count[version];
    const guint ecc_length = ecc_per_block[version];
    const guint short_blocks = blocks - total % blocks;
    const guint short_length = total / blocks - ecc_length;

    guint8 generator[MAX_ECC_PER_BLOCK];
    rs_generator (generator, ecc_length);
    gsize offset = 0;
    for (guint b = 0; b < blocks; b++) {
        guint length = short_length + (b >= short_blocks);
        rs_remainder (work->data + offset, length, generator, ecc_length,
                      work->ecc + (gsize) b * ecc_length);
        offset += length;
    }

    gsize out = 0;
    for (guint i = 0; i <= short_length; i++) {
        offset = 0;
        for (guint b = 0; b < blocks; b++) {
            guint length = short_length + (b >= short_blocks);
            if (i < length)
                work->codewords[out++] = work->data[offset + i];
            offset += length;
        }
    }
    for (guint i = 0; i < ecc_length; i++)
        for (guint b = 0; b < blocks; b++)
            work->codewords[out++] = work->ecc[(gsize) b * ecc_length + i];
}

/* Callers stay inside the symbol. The check also gives the compiler a bound
 * it cannot derive from side, which GCC 13 otherwise warns about. */
static gboolean
module_index (const QrWork *work, guint x, guint y, gsize *index)
{
    *index = (gsize) y * work->side + x;
    return x < work->side && *index < QR_ENCODER_MAX_MODULES;
}

static void
set_function (QrWork *work, guint x, guint y, gboolean dark)
{
    gsize index;
    if (!module_index (work, x, y, &index))
        return;
    work->base[index] = dark ? 1 : 0;
    work->reserved[index] = 1;
}

/* A finder pattern with its light separator, clipped to the symbol. */
static void
draw_finder (QrWork *work, gint cx, gint cy)
{
    for (gint dy = -4; dy <= 4; dy++) {
        for (gint dx = -4; dx <= 4; dx++) {
            gint x = cx + dx, y = cy + dy;
            if (x < 0 || y < 0 || x >= (gint) work->side || y >= (gint) work->side)
                continue;
            gint ring = MAX (ABS (dx), ABS (dy));
            set_function (work, (guint) x, (guint) y, ring != 2 && ring != 4);
        }
    }
}

static void
draw_alignment (QrWork *work, gint cx, gint cy)
{
    for (gint dy = -2; dy <= 2; dy++)
        for (gint dx = -2; dx <= 2; dx++)
            set_function (work, (guint) (cx + dx), (guint) (cy + dy), MAX (ABS (dx), ABS (dy)) != 1);
}

/* Centre coordinates of the alignment patterns, evenly spaced from the far
 * edge back to column 6. */
static guint
alignment_positions (guint version, guint8 positions[7])
{
    if (version == 1)
        return 0;
    const guint count = version / 7 + 2;
    const guint step = (version * 8 + count * 3 + 5) / (count * 4 - 4) * 2;
    positions[0] = 6;
    for (guint i = count - 1, pos = version * 4 + 10; i >= 1; i--, pos -= step)
        positions[i] = (guint8) pos;
    return count;
}

static void
put_module (QrWork *work, guint8 *grid, guint x, guint y, gboolean dark, gboolean reserve)
{
    gsize index;
    if (!module_index (work, x, y, &index))
        return;
    grid[index] = dark ? 1 : 0;
    if (reserve)
        work->reserved[index] = 1;
}

/* Level M (00) and the mask, with BCH(15,5) error correction. */
static guint
format_bits (guint mask)
{
    guint rem = mask;
    for (guint i = 0; i < 10; i++)
        rem = (rem << 1) ^ ((rem >> 9) * 0x537u);
    return (mask << 10 | rem) ^ 0x5412u;
}

/* Both copies of the format information, and the dark module. */
static void
place_format (QrWork *work, guint8 *grid, guint bits, gboolean reserve)
{
    const guint side = work->side;
    for (guint i = 0; i < 15; i++) {
        gboolean dark = (bits >> i) & 1u;
        /* Up column 8 next to the top-left finder, then left along row 8,
         * stepping over the timing patterns. */
        if (i < 6)
            put_module (work, grid, 8, i, dark, reserve);
        else if (i < 8)
            put_module (work, grid, 8, i + 1, dark, reserve);
        else if (i == 8)
            put_module (work, grid, 7, 8, dark, reserve);
        else
            put_module (work, grid, 14 - i, 8, dark, reserve);
        /* Split between the top-right and bottom-left finders. */
        if (i < 8)
            put_module (work, grid, side - 1 - i, 8, dark, reserve);
        else
            put_module (work, grid, 8, side - 15 + i, dark, reserve);
    }
    put_module (work, grid, 8, side - 8, TRUE, reserve);
}

/* Versions 7 and up carry their number with BCH(18,6) error correction. */
static void
draw_version (QrWork *work, guint version)
{
    if (version < 7)
        return;
    guint rem = version;
    for (guint i = 0; i < 12; i++)
        rem = (rem << 1) ^ ((rem >> 11) * 0x1F25u);
    const guint bits = version << 12 | rem;
    for (guint i = 0; i < 18; i++) {
        gboolean dark = (bits >> i) & 1u;
        guint a = work->side - 11 + i % 3;
        guint b = i / 3;
        set_function (work, a, b, dark);
        set_function (work, b, a, dark);
    }
}

static void
draw_function_patterns (QrWork *work, guint version)
{
    const guint side = work->side;
    for (guint i = 0; i < side; i++) {
        set_function (work, 6, i, i % 2 == 0);
        set_function (work, i, 6, i % 2 == 0);
    }
    draw_finder (work, 3, 3);
    draw_finder (work, (gint) side - 4, 3);
    draw_finder (work, 3, (gint) side - 4);

    guint8 positions[7];
    const guint count = alignment_positions (version, positions);
    for (guint i = 0; i < count; i++) {
        for (guint j = 0; j < count; j++) {
            /* These three would overlap the finder patterns. */
            if ((i == 0 && j == 0) || (i == 0 && j == count - 1) || (i == count - 1 && j == 0))
                continue;
            draw_alignment (work, positions[i], positions[j]);
        }
    }
    /* Reserve the format areas; each mask writes its own bits there. */
    place_format (work, work->base, 0, TRUE);
    draw_version (work, version);
}

/* Fills the free modules two columns at a time, right to left, alternately
 * upwards and downwards, skipping the vertical timing pattern. Remainder
 * modules after the last codeword stay light. */
static void
place_codewords (QrWork *work, guint version)
{
    const guint side = work->side;
    const gsize total_bits = (gsize) (raw_data_modules (version) / 8) * 8;
    gsize bit = 0;
    for (gint right = (gint) side - 1; right >= 1; right -= 2) {
        if (right == 6)
            right = 5;
        const gboolean upward = ((right + 1) & 2) == 0;
        for (guint vert = 0; vert < side; vert++) {
            const guint y = upward ? side - 1 - vert : vert;
            for (guint j = 0; j < 2; j++) {
                const gsize index = (gsize) y * side + (guint) right - j;
                if (work->reserved[index])
                    continue;
                if (bit < total_bits)
                    work->base[index] = (work->codewords[bit >> 3] >> (7 - (bit & 7))) & 1u;
                bit++;
            }
        }
    }
}

static gboolean
mask_applies (guint mask, guint x, guint y)
{
    switch (mask) {
    case 0: return (x + y) % 2 == 0;
    case 1: return y % 2 == 0;
    case 2: return x % 3 == 0;
    case 3: return (x + y) % 3 == 0;
    case 4: return (x / 3 + y / 2) % 2 == 0;
    case 5: return x * y % 2 + x * y % 3 == 0;
    case 6: return (x * y % 2 + x * y % 3) % 2 == 0;
    default: return ((x + y) % 2 + x * y % 3) % 2 == 0;
    }
}

static void
apply_mask (QrWork *work, guint mask)
{
    const guint side = work->side;
    memcpy (work->trial, work->base, (gsize) side * side);
    for (guint y = 0; y < side; y++) {
        for (guint x = 0; x < side; x++) {
            const gsize index = (gsize) y * side + x;
            if (!work->reserved[index] && mask_applies (mask, x, y))
                work->trial[index] ^= 1;
        }
    }
    place_format (work, work->trial, format_bits (mask), FALSE);
}

static void
push_run (guint history[7], guint run, guint side)
{
    /* The first run extends into the light quiet zone. */
    if (history[0] == 0)
        run += side;
    memmove (history + 1, history, 6 * sizeof history[0]);
    history[0] = run;
}

/* A dark 1:1:3:1:1 run pattern with four light modules on one side and at
 * least one on the other, counted once for each side that qualifies. */
static guint
finder_like (const guint history[7])
{
    const guint n = history[1];
    const gboolean core = n > 0 && history[2] == n && history[3] == 3 * n &&
                          history[4] == n && history[5] == n;
    return (guint) (core && history[0] >= 4 * n && history[6] >= n) +
           (guint) (core && history[6] >= 4 * n && history[0] >= n);
}

/* Rules N1 (runs of five or more) and N3 (finder-like patterns) for one row
 * or column. The quiet zone around the symbol counts as light. */
static guint
line_penalty (const guint8 *line, gsize step, guint side)
{
    guint penalty = 0;
    guint history[7] = { 0 };
    guint8 color = 0;
    guint run = 0;
    for (guint i = 0; i < side; i++) {
        const guint8 module = line[i * step];
        if (module == color) {
            run++;
            if (run == 5)
                penalty += PENALTY_N1;
            else if (run > 5)
                penalty++;
        } else {
            push_run (history, run, side);
            if (!color)
                penalty += finder_like (history) * PENALTY_N3;
            color = module;
            run = 1;
        }
    }
    if (color) {
        push_run (history, run, side);
        run = 0;
    }
    push_run (history, run + side, side);
    return penalty + finder_like (history) * PENALTY_N3;
}

static guint
penalty_score (const QrWork *work)
{
    const guint side = work->side;
    const guint8 *grid = work->trial;
    guint penalty = 0;
    for (guint i = 0; i < side; i++) {
        penalty += line_penalty (grid + (gsize) i * side, 1, side);
        penalty += line_penalty (grid + i, side, side);
    }
    /* N2: 2x2 blocks of one color. */
    for (guint y = 0; y + 1 < side; y++) {
        for (guint x = 0; x + 1 < side; x++) {
            const guint8 *p = grid + (gsize) y * side + x;
            if (p[0] == p[1] && p[0] == p[side] && p[0] == p[side + 1])
                penalty += PENALTY_N2;
        }
    }
    /* N4: each full 5% step of dark modules away from 45-55%. The side is
     * odd, so the share is never exactly half. */
    const gsize total = (gsize) side * side;
    gsize dark = 0;
    for (gsize i = 0; i < total; i++)
        dark += grid[i];
    const gsize deviation = dark * 20 > total * 10 ? dark * 20 - total * 10 : total * 10 - dark * 20;
    penalty += (guint) ((deviation + total - 1) / total - 1) * PENALTY_N4;
    return penalty;
}

static guint
encode (const guint8 *payload, gsize length, gint forced_mask, guint8 *modules)
{
    const guint version = choose_version (length);
    if (version == 0)
        return 0;

    QrWork *work = g_malloc0 (sizeof *work);
    work->side = 17 + 4 * version;
    build_data (work, version, payload, length);
    add_error_correction (work, version);
    draw_function_patterns (work, version);
    place_codewords (work, version);

    guint best = 0;
    if (forced_mask >= 0) {
        best = (guint) forced_mask;
    } else {
        guint best_penalty = G_MAXUINT;
        for (guint mask = 0; mask < 8; mask++) {
            apply_mask (work, mask);
            guint penalty = penalty_score (work);
            if (penalty < best_penalty) {
                best_penalty = penalty;
                best = mask;
            }
        }
    }
    apply_mask (work, best);

    const guint side = work->side;
    memcpy (modules, work->trial, (gsize) side * side);
    explicit_bzero (work, sizeof *work);
    g_free (work);
    return side;
}

guint
qr_encode_bytes (const guint8 *data,
                 gsize         length,
                 guint8       *modules)
{
    g_return_val_if_fail (data != NULL || length == 0, 0);
    g_return_val_if_fail (modules != NULL, 0);
    return encode (data, length, -1, modules);
}

#ifdef OTPCLIENT_TESTING
guint
qr_encode_bytes_with_mask (const guint8 *data,
                           gsize         length,
                           guint         mask,
                           guint8       *modules)
{
    g_return_val_if_fail (data != NULL || length == 0, 0);
    g_return_val_if_fail (modules != NULL && mask < 8, 0);
    return encode (data, length, (gint) mask, modules);
}
#endif
