#define _DEFAULT_SOURCE
#include <glib/gi18n.h>
#include <string.h>
#include <ZXing/ZXingC.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include "qrcode-parser.h"
#include "gquarks.h"

G_DEFINE_AUTOPTR_CLEANUP_FUNC (ZXing_ImageView, ZXing_ImageView_delete)
G_DEFINE_AUTOPTR_CLEANUP_FUNC (ZXing_ReaderOptions, ZXing_ReaderOptions_delete)
G_DEFINE_AUTOPTR_CLEANUP_FUNC (ZXing_Barcodes, ZXing_Barcodes_delete)
G_DEFINE_AUTOPTR_CLEANUP_FUNC (ZXing_CreatorOptions, ZXing_CreatorOptions_delete)
G_DEFINE_AUTOPTR_CLEANUP_FUNC (ZXing_Barcode, ZXing_Barcode_delete)
G_DEFINE_AUTOPTR_CLEANUP_FUNC (ZXing_WriterOptions, ZXing_WriterOptions_delete)
G_DEFINE_AUTOPTR_CLEANUP_FUNC (ZXing_Image, ZXing_Image_delete)

static void
free_qr_image (gpointer data)
{
    ZXing_Image_delete (data);
}

GdkTexture *
qrcode_generate_texture (const gchar *payload)
{
    if (payload == NULL || *payload == '\0')
        return NULL;
    gsize length = strlen (payload);
    if (length > G_MAXINT)
        return NULL;

    g_autoptr (ZXing_CreatorOptions) creator = ZXing_CreatorOptions_new (ZXing_BarcodeFormat_QRCode);
    g_autoptr (ZXing_WriterOptions) writer = ZXing_WriterOptions_new ();
    if (creator == NULL || writer == NULL)
        return NULL;

    ZXing_CreatorOptions_setOptions (creator, "{\"ecLevel\":\"M\"}");
    g_autoptr (ZXing_Barcode) code = ZXing_CreateBarcodeFromBytes (payload, length, creator);
    if (code == NULL || !ZXing_Barcode_isValid (code))
        return NULL;

    ZXing_WriterOptions_setScale (writer, 8);
    ZXing_WriterOptions_setAddQuietZones (writer, TRUE);
    g_autoptr (ZXing_Image) image = ZXing_WriteBarcodeToImage (code, writer);
    if (image == NULL || ZXing_Image_format (image) != ZXing_ImageFormat_Lum)
        return NULL;

    /* The texture keeps the packed grayscale image alive until the dialog
     * releases it. No intermediate RGBA copy of the secret is needed. */
    gint width = ZXing_Image_width (image);
    gint height = ZXing_Image_height (image);
    const guchar *pixels = ZXing_Image_data (image);
    if (pixels == NULL || width <= 0 || height <= 0 ||
        width > MAX_QR_IMAGE_DIM || height > MAX_QR_IMAGE_DIM)
        return NULL;
    g_autoptr (GBytes) bytes = g_bytes_new_with_free_func (
        pixels, (gsize) width * height, free_qr_image, g_steal_pointer (&image));
    return gdk_memory_texture_new (width, height, GDK_MEMORY_G8, bytes, width);
}

static gboolean
checked_mul_size (gsize   a,
                  gsize   b,
                  gsize  *out)
{
    if (a != 0 && b > G_MAXSIZE / a)
        return FALSE;
    *out = a * b;
    return TRUE;
}

/* Transparency has to be resolved against something before the image is
 * flattened to luminance, and white is the only sane choice for a QR code: a
 * code exported with an alpha background is a common export, and taking the
 * colour channels on their own turns it into a solid block that never scans.
 * Premultiplied transparent pixels are plain zeroes, which read as black;
 * straight-alpha ones hold whatever the encoder happened to leave behind. */
static inline guint
over_white_straight (guint c, guint a)
{
    /* GdkPixbuf stores straight RGBA, so the colour has to be scaled first. */
    return (c * a + 255u * (255u - a) + 127u) / 255u;
}

static inline guint
over_white_premul (guint c, guint a)
{
    /* The downloader requests premultiplied colour, already scaled by
     * alpha, so compositing is one addition and needs no divide. */
    return MIN (255u, c + (255u - a));
}

static inline guchar
luminance (guint r, guint g, guint b)
{
    return (guchar) (0.299 * r + 0.587 * g + 0.114 * b);
}

gchar *
qrcode_parse_grayscale (const guchar *gray,
                        gsize         size,
                        guint         width,
                        guint         height,
                        gsize         stride,
                        GError      **error)
{
    /* Check the last row without overflowing a stride * height calculation.
     * The last row need not be followed by padding. */
    if (gray == NULL || width == 0 || height == 0 ||
        width > MAX_QR_IMAGE_DIM || height > MAX_QR_IMAGE_DIM ||
        stride < width || stride > G_MAXINT / height ||
        size < width || (size - width) / stride < height - 1) {
        g_set_error_literal (error, generic_error_gquark (), GENERIC_ERRCODE,
                             _("Invalid grayscale image layout"));
        return NULL;
    }

    /* ZXing borrows the frame and accepts row padding directly. Use raw
     * bytes to preserve URI escaping and reject embedded NULs. */
    g_autoptr (ZXing_ImageView) image = ZXing_ImageView_new (
        gray, width, height, ZXing_ImageFormat_Lum, stride, 1);
    g_autoptr (ZXing_ReaderOptions) options = ZXing_ReaderOptions_new ();
    if (image == NULL || options == NULL) {
        g_set_error_literal (error, generic_error_gquark (), GENERIC_ERRCODE,
                             _("Failed to initialize the QR reader"));
        return NULL;
    }

    const ZXing_BarcodeFormat format = ZXing_BarcodeFormat_QRCode;
    ZXing_ReaderOptions_setFormats (options, &format, 1);
    ZXing_ReaderOptions_setMaxNumberOfSymbols (options, 1);
    g_autoptr (ZXing_Barcodes) codes = ZXing_ReadBarcodes (image, options);
#if ZXING_VERSION_MAJOR == 3 && ZXING_VERSION_MINOR == 0
    /* Colored modules aligned with the local threshold grid can leave
     * every block uniform. ZXing 3.1 added its own global fallback. */
    if (codes != NULL && ZXing_Barcodes_size (codes) == 0) {
        g_clear_pointer (&codes, ZXing_Barcodes_delete);
        ZXing_ReaderOptions_setBinarizer (options, ZXing_Binarizer_GlobalHistogram);
        codes = ZXing_ReadBarcodes (image, options);
    }
#endif
    const ZXing_Barcode *code = codes != NULL ? ZXing_Barcodes_at (codes, 0) : NULL;
    if (code == NULL || !ZXing_Barcode_isValid (code)) {
        g_set_error_literal (error, generic_error_gquark (), GENERIC_ERRCODE,
                             _("No QR code found in the image"));
        return NULL;
    }

    gint length = 0;
    guchar *bytes = ZXing_Barcode_bytes (code, &length);
    gchar *uri = NULL;
    if (bytes != NULL && length > 0) {
        if (g_utf8_validate ((const gchar *) bytes, length, NULL))
            uri = g_strndup ((const gchar *) bytes, length);
        explicit_bzero (bytes, length);
    }
    ZXing_free (bytes);
    if (uri == NULL)
        g_set_error_literal (error, generic_error_gquark (), GENERIC_ERRCODE,
                             _("The QR code does not contain valid text"));
    return uri;
}

/* File and clipboard conversions own their pixel buffers. Camera frames
 * remain borrowed from GStreamer and are never modified. */
static gchar *
decode_and_clear (guchar *gray, guint width, guint height, GError **error)
{
    gsize length = (gsize) width * height;
    gchar *uri = qrcode_parse_grayscale (gray, length, width, height, width, error);
    explicit_bzero (gray, length);
    g_free (gray);
    return uri;
}

gchar *
qrcode_parse_image_file (const gchar *filepath, GError **error)
{
    /* Reject oversized images before allocating the decoded pixel buffer. */
    gint info_width = 0;
    gint info_height = 0;
    if (gdk_pixbuf_get_file_info (filepath, &info_width, &info_height) == NULL) {
        g_set_error_literal (error, generic_error_gquark (), GENERIC_ERRCODE,
                             _("Unsupported or corrupt image file"));
        return NULL;
    }
    if (info_width <= 0 || info_height <= 0 ||
        (guint) info_width > MAX_QR_IMAGE_DIM ||
        (guint) info_height > MAX_QR_IMAGE_DIM) {
        g_set_error (error, generic_error_gquark (), GENERIC_ERRCODE,
                     _("Image dimensions out of range (%dx%d, max %ux%u)."),
                     info_width, info_height, MAX_QR_IMAGE_DIM, MAX_QR_IMAGE_DIM);
        return NULL;
    }

    g_autoptr (GdkPixbuf) pixbuf = gdk_pixbuf_new_from_file (filepath, error);
    if (pixbuf == NULL)
        return NULL;

    int w = gdk_pixbuf_get_width (pixbuf);
    int h = gdk_pixbuf_get_height (pixbuf);
    int channels = gdk_pixbuf_get_n_channels (pixbuf);
    int rowstride = gdk_pixbuf_get_rowstride (pixbuf);
    if (w <= 0 || h <= 0 || channels < 3 ||
        (guint) w > MAX_QR_IMAGE_DIM || (guint) h > MAX_QR_IMAGE_DIM) {
        g_set_error_literal (error, generic_error_gquark (), GENERIC_ERRCODE,
                             _("Decoded image layout is invalid."));
        return NULL;
    }

    gsize gray_size = 0;
    if (!checked_mul_size ((gsize) w, (gsize) h, &gray_size)) {
        g_set_error_literal (error, generic_error_gquark (), GENERIC_ERRCODE,
                             _("Image allocation size overflow."));
        return NULL;
    }

    const guchar *pixels = gdk_pixbuf_read_pixels (pixbuf);
    guchar *gray = g_malloc (gray_size);
    for (int y = 0; y < h; y++) {
        const guchar *row = pixels + ((gsize) y * (gsize) rowstride);
        for (int x = 0; x < w; x++) {
            const guchar *px = row + ((gsize) x * (gsize) channels);
            guint r = px[0], g = px[1], b = px[2];
            if (channels >= 4) {
                const guint a = px[3];
                r = over_white_straight (r, a);
                g = over_white_straight (g, a);
                b = over_white_straight (b, a);
            }
            gray[(gsize) y * (gsize) w + (gsize) x] = luminance (r, g, b);
        }
    }

    return decode_and_clear (gray, w, h, error);
}

gchar *
qrcode_parse_texture (GdkTexture  *texture,
                      GError     **error)
{
    g_return_val_if_fail (texture != NULL, NULL);

    int w = gdk_texture_get_width (texture);
    int h = gdk_texture_get_height (texture);
    if (w <= 0 || h <= 0 ||
        (guint) w > MAX_QR_IMAGE_DIM || (guint) h > MAX_QR_IMAGE_DIM)
    {
        g_set_error (error, generic_error_gquark (), GENERIC_ERRCODE,
                     _("Image dimensions out of range (%dx%d, max %ux%u)."),
                     w, h, MAX_QR_IMAGE_DIM, MAX_QR_IMAGE_DIM);
        return NULL;
    }

    gsize stride = 0;
    gsize rgba_size = 0;
    gsize gray_size = 0;
    if (!checked_mul_size ((gsize) w, 4, &stride) ||
        !checked_mul_size ((gsize) h, stride, &rgba_size) ||
        !checked_mul_size ((gsize) w, (gsize) h, &gray_size))
    {
        g_set_error_literal (error, generic_error_gquark (), GENERIC_ERRCODE,
                             _("Image allocation size overflow."));
        return NULL;
    }
    guchar *rgba = g_malloc (rgba_size);
    g_autoptr (GdkTextureDownloader) downloader = gdk_texture_downloader_new (texture);
    gdk_texture_downloader_set_format (downloader, GDK_MEMORY_R8G8B8A8_PREMULTIPLIED);
    gdk_texture_downloader_download_into (downloader, rgba, stride);

    guchar *gray = g_malloc (gray_size);
    for (int y = 0; y < h; y++)
    {
        for (int x = 0; x < w; x++)
        {
            const guchar *px = &rgba[y * stride + x * 4];
            const guint a = px[3];
            gray[y * w + x] = luminance (over_white_premul (px[0], a),
                                         over_white_premul (px[1], a),
                                         over_white_premul (px[2], a));
        }
    }
    explicit_bzero (rgba, rgba_size);
    g_free (rgba);
    return decode_and_clear (gray, w, h, error);
}
