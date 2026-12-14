#pragma once

#include <glib.h>

G_BEGIN_DECLS

/* A version 40 symbol, the largest QR Code, is 177 modules wide. */
#define QR_ENCODER_MAX_SIDE 177u
#define QR_ENCODER_MAX_MODULES (QR_ENCODER_MAX_SIDE * QR_ENCODER_MAX_SIDE)

/* Encodes data as a QR Code in byte mode with error correction level M,
 * using the smallest version that fits and the mask with the lowest
 * penalty. modules must hold QR_ENCODER_MAX_MODULES bytes; the first
 * side * side are filled row by row, 1 for a dark module. Returns the side
 * length, or 0 when the data does not fit in a version 40 symbol. */
guint qr_encode_bytes (const guint8 *data,
                       gsize         length,
                       guint8       *modules);

#ifdef OTPCLIENT_TESTING
/* The same with a fixed mask pattern, 0 to 7. */
guint qr_encode_bytes_with_mask (const guint8 *data,
                                 gsize         length,
                                 guint         mask,
                                 guint8       *modules);
#endif

G_END_DECLS
