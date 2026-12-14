#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#define QR_DECODER_NOEXCEPT noexcept
#else
#define QR_DECODER_NOEXCEPT
#endif

typedef enum {
    QR_DECODER_OK,
    QR_DECODER_NOT_FOUND,
    QR_DECODER_ERROR
} QrDecoderResult;

/* Finds one QR code in an 8-bit luminance image whose rows start stride
 * bytes apart. On QR_DECODER_OK, *out is a malloc'd copy of the raw payload
 * bytes and *out_len its length; the caller wipes and frees it. */
QrDecoderResult qr_decoder_read_luma (const unsigned char  *gray,
                                      int                   width,
                                      int                   height,
                                      int                   stride,
                                      unsigned char       **out,
                                      size_t               *out_len) QR_DECODER_NOEXCEPT;

#ifdef __cplusplus
}
#endif
