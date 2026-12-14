/* The QR reader, and the only C++ in the tree. Distributions ship
 * ZXing-C++ from 2.2 to 3.x and only some of them build its C API, so this
 * uses the C++ calls that read the same in all of those versions. */
#include "qr-decoder.h"

#include <cstdlib>
#include <cstring>
#include <string.h>

#include <ZXing/ReadBarcode.h>
#if __has_include(<ZXing/Version.h>)
#include <ZXing/Version.h>
#else
#include <ZXing/ZXVersion.h>
#endif

#if !defined(ZXING_VERSION_MAJOR) || ZXING_VERSION_MAJOR < 2 || \
    (ZXING_VERSION_MAJOR == 2 && ZXING_VERSION_MINOR < 2)
#error "ZXing-C++ 2.2 or newer is required"
#endif

namespace {

/* The decoded result keeps its own copy of the payload, which holds the
 * token secret. Clear it before the result is freed. */
template <typename Bytes>
void
wipe (const Bytes &bytes)
{
    auto &owned = const_cast<Bytes &> (bytes);
    if (!owned.empty ())
        explicit_bzero (owned.data (), owned.size ());
}

}

extern "C" QrDecoderResult
qr_decoder_read_luma (const unsigned char  *gray,
                      int                   width,
                      int                   height,
                      int                   stride,
                      unsigned char       **out,
                      size_t               *out_len) noexcept
{
    *out = nullptr;
    *out_len = 0;
    /* Nothing may throw past this function into C. ImageView rejects bad
     * arguments with an exception, and decoding may run out of memory. */
    try {
        ZXing::ImageView image (gray, width, height, ZXing::ImageFormat::Lum, stride, 1);
        ZXing::ReaderOptions options;
        options.setFormats (ZXing::BarcodeFormat::QRCode);
        options.setMaxNumberOfSymbols (1);
        auto codes = ZXing::ReadBarcodes (image, options);
#if ZXING_VERSION_MAJOR < 3 || (ZXING_VERSION_MAJOR == 3 && ZXING_VERSION_MINOR == 0)
        /* Colored modules aligned with the local threshold grid can leave
         * every block uniform. ZXing 3.1 added its own global fallback. */
        if (codes.empty ()) {
            options.setBinarizer (ZXing::Binarizer::GlobalHistogram);
            codes = ZXing::ReadBarcodes (image, options);
        }
#endif
        QrDecoderResult result = QR_DECODER_NOT_FOUND;
        for (const auto &code : codes) {
            const auto &bytes = code.bytes ();
            if (result == QR_DECODER_NOT_FOUND && code.isValid () && !bytes.empty ()) {
                auto *copy = static_cast<unsigned char *> (std::malloc (bytes.size ()));
                if (copy != nullptr) {
                    std::memcpy (copy, bytes.data (), bytes.size ());
                    *out = copy;
                    *out_len = bytes.size ();
                    result = QR_DECODER_OK;
                } else {
                    result = QR_DECODER_ERROR;
                }
            }
            wipe (bytes);
        }
        return result;
    } catch (...) {
        return QR_DECODER_ERROR;
    }
}
