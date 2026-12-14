#define _DEFAULT_SOURCE
#include <glib/gi18n.h>
#include <stdlib.h>
#include <string.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include "qrcode-parser.h"
#include "qr-decoder.h"
#include "qr-encoder.h"
#include "gquarks.h"

/* The rendered code holds the token secret. Wipe it once GTK releases the
 * texture, as the decode paths do with their buffers. */
typedef struct {
    gsize size;
    guchar pixels[];
} QrPixels;

static void
qr_pixels_free (gpointer data)
{
    QrPixels *image = data;
    explicit_bzero (image->pixels, image->size);
    g_free (image);
}

GdkTexture *
qrcode_generate_texture (const gchar *payload)
{
    if (payload == NULL || *payload == '\0')
        return NULL;

    guint8 *modules = g_malloc (QR_ENCODER_MAX_MODULES);
    const guint side = qr_encode_bytes ((const guint8 *) payload, strlen (payload), modules);
    GdkTexture *texture = NULL;
    if (side > 0) {
        /* Eight pixels per module inside the four-module quiet zone the
         * standard asks for. 177 modules make 1480 pixels at most. */
        const gsize scale = 8, quiet = 4;
        const gsize width = (side + 2 * quiet) * scale;
        QrPixels *image = g_malloc (sizeof (QrPixels) + width * width);
        image->size = width * width;
        memset (image->pixels, 0xff, image->size);
        for (guint y = 0; y < side; y++) {
            for (guint x = 0; x < side; x++) {
                if (!modules[(gsize) y * side + x])
                    continue;
                guchar *block = image->pixels + ((quiet + y) * scale) * width + (quiet + x) * scale;
                for (gsize row = 0; row < scale; row++)
                    memset (block + row * width, 0x00, scale);
            }
        }
        g_autoptr (GBytes) bytes = g_bytes_new_with_free_func (image->pixels, image->size,
                                                                qr_pixels_free, image);
        texture = gdk_memory_texture_new ((int) width, (int) width, GDK_MEMORY_G8, bytes, width);
    }
    explicit_bzero (modules, QR_ENCODER_MAX_MODULES);
    g_free (modules);
    return texture;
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

    guchar *bytes = NULL;
    gsize length = 0;
    QrDecoderResult result = qr_decoder_read_luma (gray, (int) width, (int) height, (int) stride,
                                                   &bytes, &length);
    if (result == QR_DECODER_ERROR) {
        g_set_error_literal (error, generic_error_gquark (), GENERIC_ERRCODE,
                             _("Failed to initialize the QR reader"));
        return NULL;
    }
    if (result != QR_DECODER_OK) {
        g_set_error_literal (error, generic_error_gquark (), GENERIC_ERRCODE,
                             _("No QR code found in the image"));
        return NULL;
    }

    /* Raw bytes keep URI escaping intact. A length-bounded UTF-8 check also
     * rejects embedded NULs, which would otherwise truncate the URI. */
    gchar *uri = NULL;
    if (length <= G_MAXSSIZE && g_utf8_validate ((const gchar *) bytes, (gssize) length, NULL))
        uri = g_strndup ((const gchar *) bytes, length);
    explicit_bzero (bytes, length);
    free (bytes);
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
