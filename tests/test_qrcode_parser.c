#include <glib.h>
#include <glib/gstdio.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <string.h>
#include <unistd.h>
#include "qrcode-parser.h"
#include "qr-encoder.h"
#include "gquarks.h"

static gchar *
make_tmp_path (const gchar *name,
               gchar      **dir_out)
{
    GError *err = NULL;
    gchar *dir = g_dir_make_tmp ("otpclient-qr-test-XXXXXX", &err);
    g_assert_no_error (err);
    g_assert_nonnull (dir);

    *dir_out = dir;
    return g_build_filename (dir, name, NULL);
}

static void
cleanup_tmp_path (gchar *dir,
                  gchar *path)
{
    g_unlink (path);
    g_rmdir (dir);
    g_free (path);
    g_free (dir);
}

/* Draw a QR code into a memory texture. `module` and `background` are the
 * four bytes of one pixel in `format`, so callers control the channel
 * order and alpha exactly as a clipboard texture would deliver them. */
static GdkTexture *
make_qr_texture_full (const gchar     *payload,
                      GdkMemoryFormat  format,
                      const guchar     module[4],
                      const guchar     background[4])
{
    g_autoptr (GdkTexture) qr = qrcode_generate_texture (payload);
    g_assert_nonnull (qr);
    const int size = gdk_texture_get_width (qr);
    const gsize stride = (gsize) size * 4;
    guchar *pixels = g_malloc (stride * size);
    gdk_texture_download (qr, pixels, stride);
    /* The second byte is a color channel in both BGRA and ARGB. */
    for (gsize i = 0; i < stride * size; i += 4)
        memcpy (pixels + i, pixels[i + 1] == 0 ? module : background, 4);

    g_autoptr (GBytes) bytes = g_bytes_new_take (pixels, stride * size);
    return gdk_memory_texture_new (size, size, format, bytes, stride);
}

static void
assert_texture_decodes (GdkTexture *texture, const gchar *payload)
{
    GError *err = NULL;
    gchar *uri = qrcode_parse_texture (texture, &err);
    g_assert_no_error (err);
    g_assert_cmpstr (uri, ==, payload);
    g_free (uri);
}

/* A code copied with a transparent background arrives as premultiplied
 * zeroes, which read as black unless they are composited over white. */
static void
test_transparent_texture_qr (void)
{
    const gchar *payload = "otpauth://totp/Example:carol?secret=JBSWY3DPEHPK3PXP&issuer=Example";
    static const guchar black[4] = { 0, 0, 0, 0xff };
    static const guchar clear[4] = { 0, 0, 0, 0 };
    g_autoptr (GdkTexture) texture = make_qr_texture_full (payload, GDK_MEMORY_B8G8R8A8_PREMULTIPLIED,
                                                           black, clear);
    assert_texture_decodes (texture, payload);

    /* Dark modules that are themselves translucent still read as dark. */
    static const guchar dim[4] = { 0, 0, 0, 0xc0 };
    g_autoptr (GdkTexture) translucent = make_qr_texture_full (payload, GDK_MEMORY_R8G8B8A8_PREMULTIPLIED,
                                                               dim, clear);
    assert_texture_decodes (translucent, payload);
}

/* Teal modules on an amber background in both clipboard byte orders. */
static void
test_coloured_texture_qr (void)
{
    const gchar *payload = "otpauth://totp/Example:dave?secret=JBSWY3DPEHPK3PXP&issuer=Example";
    static const guchar teal_bgra[4] = { 0xff, 0x60, 0x00, 0xff };
    static const guchar amber_bgra[4] = { 0x00, 0x60, 0xff, 0xff };
    g_autoptr (GdkTexture) bgra = make_qr_texture_full (payload, GDK_MEMORY_B8G8R8A8_PREMULTIPLIED,
                                                        teal_bgra, amber_bgra);
    assert_texture_decodes (bgra, payload);

    static const guchar teal_rgba[4] = { 0x00, 0x60, 0xff, 0xff };
    static const guchar amber_rgba[4] = { 0xff, 0x60, 0x00, 0xff };
    g_autoptr (GdkTexture) rgba = make_qr_texture_full (payload, GDK_MEMORY_R8G8B8A8,
                                                        teal_rgba, amber_rgba);
    assert_texture_decodes (rgba, payload);
}

static void
test_valid_texture_qr (void)
{
    const gchar *payload = "otpauth://totp/Example:alice?secret=JBSWY3DPEHPK3PXP&issuer=Example";
    g_autoptr (GdkTexture) texture = qrcode_generate_texture (payload);
    g_assert_nonnull (texture);
    assert_texture_decodes (texture, payload);
}

/* Fixed QR matrices from libqrencode, the encoder before 5.5.0 (level M,
 * bit 0 at the left), so the reader tests do not depend on our encoder. */
static gchar *
read_qr_fixture (const guint32 *rows, int modules, gboolean angled, GError **error)
{
    enum { size = 256, stride = size + 8 };
    /* A camera buffer may end at the last pixel, without final row padding. */
    guchar pixels[(size - 1) * stride + size];
    memset (pixels, 255, sizeof pixels);
    for (int x = 0; x < size; x++) {
        /* Vary the projected module size across the image to simulate tilt. */
        double pitch = 6.0 + (angled ? (x - size / 2) * 0.01 : 0.0);
        double col = (x - size / 2) / pitch + modules / 2.0;
        if (col < 0 || col >= modules)
            continue;
        for (int y = 0; y < size; y++) {
            double row = (y - size / 2) / pitch + modules / 2.0;
            if (row >= 0 && row < modules && (rows[(int) row] & (1u << (int) col)))
                pixels[y * stride + x] = 0;
        }
    }
    return qrcode_parse_grayscale (pixels, sizeof pixels, size, size, stride, error);
}

static void
test_legacy_qr (void)
{
    static const guint32 rows[] = {
        0x1fc5bb7f, 0x104ede41, 0x1757805d, 0x1744395d, 0x1741db5d,
        0x104e7341, 0x1fd5557f, 0x000b8f00, 0x13eac9d1, 0x17e4d130,
        0x1356f842, 0x1b7fd729, 0x00235c66, 0x1df0bda8, 0x12e682d6,
        0x1a729292, 0x088f7ed1, 0x1dc3d40d, 0x1116617c, 0x030e3f1c,
        0x1bff2c5f, 0x13147b00, 0x115a117f, 0x0119ca41, 0x11fc655d,
        0x0a34b05d, 0x1c890a5d, 0x19573441, 0x0a92277f
    };
    g_autoptr (GError) error = NULL;
    g_autofree gchar *uri = read_qr_fixture (rows, G_N_ELEMENTS (rows), TRUE, &error);
    g_assert_no_error (error);
    g_assert_cmpstr (uri, ==, "otpauth://totp/test?secret=JBSWY3DPEHPK3PXP");
}

static void
test_embedded_nul_rejected (void)
{
    /* The three bytes A, NUL, B must never be returned as the string "A". */
    static const guint32 rows[] = {
        0x001fc27f, 0x00105241, 0x00175f5d, 0x0017495d, 0x0017535d,
        0x00104f41, 0x001fd57f, 0x00000300, 0x0007ce7d, 0x0004798e,
        0x0004d344, 0x000e7e16, 0x0004905f, 0x00049300, 0x00092a7f,
        0x001d8741, 0x00052d5d, 0x0002795d, 0x0000d35d, 0x00027841,
        0x000c957f
    };
    g_autoptr (GError) error = NULL;
    g_assert_null (read_qr_fixture (rows, G_N_ELEMENTS (rows), FALSE, &error));
    g_assert_error (error, generic_error_gquark (), GENERIC_ERRCODE);
}

static void
test_generated_qr (void)
{
    const gchar *payload = "otpauth://totp/Caf%C3%A9%3Aalice%2Bdev?secret=JBSWY3DPEHPK3PXP&issuer=Caf%C3%A9";
    g_autoptr (GdkTexture) qr = qrcode_generate_texture (payload);
    g_assert_nonnull (qr);
    assert_texture_decodes (qr, payload);

    /* A four-module white border at scale 8 surrounds the finder patterns. */
    gint width = gdk_texture_get_width (qr);
    g_assert_cmpint (width, ==, gdk_texture_get_height (qr));
    g_assert_cmpint (width, >, 64);
    g_autoptr (GdkTextureDownloader) downloader = gdk_texture_downloader_new (qr);
    gdk_texture_downloader_set_format (downloader, GDK_MEMORY_G8);
    gsize stride;
    g_autoptr (GBytes) bytes = gdk_texture_downloader_download_bytes (downloader, &stride);
    const guchar *pixels = g_bytes_get_data (bytes, NULL);
    for (gint i = 0; i < 32; i++) {
        g_assert_cmpint (pixels[32 * stride + i], ==, 255);
        g_assert_cmpint (pixels[i * stride + 32], ==, 255);
    }
    g_assert_cmpint (pixels[32 * stride + 32], ==, 0);

    g_assert_null (qrcode_generate_texture (""));
    g_autofree gchar *oversized = g_strnfill (10000, 'A');
    g_assert_null (qrcode_generate_texture (oversized));
}

/* Byte capacity at error correction level M for versions 1 to 40
 * (ISO/IEC 18004 Table 7). */
static const guint byte_capacity_m[41] = {
    0, 14, 26, 42, 62, 84, 106, 122, 152, 180, 213, 251, 287, 331, 362, 412,
    450, 504, 560, 624, 666, 711, 779, 857, 911, 997, 1059, 1125, 1190, 1264,
    1370, 1452, 1538, 1628, 1722, 1809, 1911, 1989, 2099, 2213, 2331
};

/* Level M format information for masks 0 to 7, after the 0x5412 XOR. */
static const guint format_m[8] = {
    0x5412, 0x5125, 0x5e7c, 0x5b4b, 0x45f9, 0x40ce, 0x4f97, 0x4aa0
};

/* Renders a module matrix inside a four-module quiet zone and reads it. */
static gchar *
decode_modules (const guint8 *modules, guint side, GError **error)
{
    const guint scale = 4, quiet = 4;
    const guint width = (side + 2 * quiet) * scale;
    g_autofree guchar *gray = g_malloc ((gsize) width * width);
    memset (gray, 255, (gsize) width * width);
    for (guint y = 0; y < side; y++)
        for (guint x = 0; x < side; x++)
            if (modules[y * side + x])
                for (guint row = 0; row < scale; row++)
                    memset (gray + ((gsize) (quiet + y) * scale + row) * width + (quiet + x) * scale, 0, scale);
    return qrcode_parse_grayscale (gray, (gsize) width * width, width, width, width, error);
}

static gchar *
make_payload (gsize length)
{
    static const gchar alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789:/?=&%";
    gchar *payload = g_malloc (length + 1);
    for (gsize i = 0; i < length; i++)
        payload[i] = alphabet[(i * 7) % (sizeof alphabet - 1)];
    payload[length] = '\0';
    return payload;
}

/* Format information in the order a reader takes it, most significant bit
 * first: the copy around the top-left finder, or the split one. */
static guint
read_format (const guint8 *m, guint side, gboolean split)
{
    guint bits = 0;
    if (!split) {
        for (guint x = 0; x < 6; x++)
            bits = bits << 1 | m[8 * side + x];
        bits = bits << 1 | m[8 * side + 7];
        bits = bits << 1 | m[8 * side + 8];
        bits = bits << 1 | m[7 * side + 8];
        for (gint y = 5; y >= 0; y--)
            bits = bits << 1 | m[(guint) y * side + 8];
    } else {
        for (guint y = side - 1; y >= side - 7; y--)
            bits = bits << 1 | m[y * side + 8];
        for (guint x = side - 8; x < side; x++)
            bits = bits << 1 | m[8 * side + x];
    }
    return bits;
}

/* Each version holds exactly its level M byte capacity: the largest payload
 * reads back, and one more byte moves to the next version. */
static void
test_encoder_versions (void)
{
    g_autofree guint8 *modules = g_malloc (QR_ENCODER_MAX_MODULES);
    for (guint version = 1; version <= 40; version++) {
        const gsize fit = byte_capacity_m[version];
        g_autofree gchar *payload = make_payload (fit + 1);
        const guint side = qr_encode_bytes ((const guint8 *) payload, fit, modules);
        g_assert_cmpuint (side, ==, 17 + 4 * version);
        g_autoptr (GError) error = NULL;
        g_autofree gchar *decoded = decode_modules (modules, side, &error);
        g_assert_no_error (error);
        g_assert_cmpmem (decoded, strlen (decoded), payload, fit);
        g_assert_cmpuint (qr_encode_bytes ((const guint8 *) payload, fit + 1, modules), ==,
                          version < 40 ? side + 4 : 0);
    }
}

/* Every mask pattern reads back, with both format copies naming it. */
static void
test_encoder_masks (void)
{
    const gchar *payload = "otpauth://totp/Example:alice?secret=JBSWY3DPEHPK3PXP&issuer=Example";
    g_autofree guint8 *modules = g_malloc (QR_ENCODER_MAX_MODULES);
    for (guint mask = 0; mask < 8; mask++) {
        const guint side = qr_encode_bytes_with_mask ((const guint8 *) payload, strlen (payload), mask, modules);
        g_assert_cmpuint (side, >, 0);
        g_assert_cmphex (read_format (modules, side, FALSE), ==, format_m[mask]);
        g_assert_cmphex (read_format (modules, side, TRUE), ==, format_m[mask]);
        g_assert_cmpuint (modules[(side - 8) * side + 8], ==, 1);
        g_autoptr (GError) error = NULL;
        g_autofree gchar *decoded = decode_modules (modules, side, &error);
        g_assert_no_error (error);
        g_assert_cmpstr (decoded, ==, payload);
    }
}

typedef struct {
    const gchar *payload;
    guint mask;
    guint auto_mask;
    guint side;
    guint64 rows[49];
} ReferenceSymbol;

/* Matrices from an independent encoder (Nayuki's qrcodegen 1.8.0, one byte
 * segment, level M), one row per entry with bit 0 at the left. The reader
 * corrects errors, so a round trip alone would hide small mistakes in
 * placement or error correction. The third symbol has version information.
 * segno is no reference here: it pads byte-aligned streams with an extra
 * zero byte before the 0xEC/0x11 pad codewords. */
static const ReferenceSymbol reference_symbols[] = {
    { "OTPClient", 5, 4, 21, {
        0x1fc07f, 0x105341, 0x17575d, 0x17575d, 0x17505d, 0x104a41, 0x1fd57f,
        0x700, 0xe6b41, 0x1e3d26, 0xc55d0, 0x1ebda6, 0x51a7c, 0x53300,
        0xc0e7f, 0x1fc641, 0x158e5d, 0x5785d, 0x193a5d, 0x67841, 0x9177f } },
    { "otpauth://totp/test?secret=JBSWY3DPEHPK3PXP", 2, 6, 33, {
        0x1fcfdd87f, 0x105349a41, 0x17468455d, 0x17524815d, 0x17471d95d,
        0x105a83d41, 0x1fd55557f, 0xb94100, 0x7c9a547d, 0x6e9fee2a,
        0xcc52fb6a, 0x1fe9e29a8, 0x29f94ce9, 0x1e704bb03, 0xcd57fce1,
        0x1ed609803, 0x1f9528e69, 0x1c4e9e507, 0x4925a0d7, 0xe671fe27,
        0x102242e76, 0x14271e123, 0xcf6e554d, 0x1ff3d530d, 0x15fdb1f6d,
        0xd19e6d00, 0xf5d2d27f, 0x1f18ff341, 0xbf71ed5d, 0x170a4b95d,
        0x64f1d95d, 0x61e0f441, 0xc1d3bf7f } },
    { "otpauth://totp/Example%20Corp:alice%40example.com?secret=JBSWY3DPEHPK3PXPJBSWY3DPEHPK3PXP"
      "&issuer=Example%20Corp&algorithm=SHA256&digits=8", 7, 6, 49, {
        0x1fd37c37d3e7f, 0x105e3c1399c41, 0x1758641ce1a5d, 0x17480074d845d,
        0x1741b47c4585d, 0x10454544f6741, 0x1fd555555557f, 0x76bc7cde00,
        0xb709ff0cd69, 0x1081189a15518, 0x1e835e0f0d75c, 0x9be2b41af897,
        0x1fcbbff9ab459, 0x101b402e6ba05, 0x122a389e84c59, 0x11dbf612f1ea6,
        0xf55bc52a8cc0, 0x11a7007f62da0, 0x1d0b950631365, 0x159bb89cb7081,
        0x12c145b038d4e, 0x6099aa208a99, 0x19fbda7cc23f9, 0x19111a46f3914,
        0x115ffbd4dd15c, 0x1b1051c443f1b, 0x17f735fcbebf5, 0xa3bbf8c2fab7,
        0x16b774ff9295e, 0x13241b662231b, 0x1957315a2127b, 0x4c9dde98320c,
        0x8b5aac308444, 0x1a2b8da8aa41f, 0x19c1d5c5e1af0, 0x1712143c048d,
        0x8f379f716272, 0x682cb22e4425, 0x16ff889a31362, 0x19658ec8c568e,
        0x15f196fc87147, 0x1b1db147fdf00, 0x135b2b55bce7f, 0xd1d5bc6fb741,
        0x15f96dfea205d, 0xf6080d8bdd5d, 0x34dc0395865d, 0x125e017bea41,
        0x1b6f7f46cff7f } },
};

static void
test_encoder_reference (void)
{
    g_autofree guint8 *modules = g_malloc (QR_ENCODER_MAX_MODULES);
    for (gsize i = 0; i < G_N_ELEMENTS (reference_symbols); i++) {
        const ReferenceSymbol *ref = &reference_symbols[i];
        const gsize length = strlen (ref->payload);
        guint side = qr_encode_bytes_with_mask ((const guint8 *) ref->payload, length, ref->mask, modules);
        g_assert_cmpuint (side, ==, ref->side);
        for (guint y = 0; y < side; y++) {
            guint64 row = 0;
            for (guint x = 0; x < side; x++)
                row |= (guint64) modules[y * side + x] << x;
            g_assert_cmphex (row, ==, ref->rows[y]);
        }
        /* The lowest-penalty mask is the one qrcodegen picks too. */
        side = qr_encode_bytes ((const guint8 *) ref->payload, length, modules);
        g_assert_cmpuint (side, ==, ref->side);
        g_assert_cmphex (read_format (modules, side, FALSE), ==, format_m[ref->auto_mask]);
    }
}

static void
test_corrupt_image_rejected (void)
{
    gchar *dir = NULL;
    gchar *path = make_tmp_path ("corrupt.png", &dir);

    GError *err = NULL;
    g_assert_true (g_file_set_contents (path, "not an image", -1, &err));
    g_assert_no_error (err);

    gchar *uri = qrcode_parse_image_file (path, &err);
    g_assert_null (uri);
    g_assert_nonnull (err);
    g_clear_error (&err);

    cleanup_tmp_path (dir, path);
}

static GdkPixbuf *
make_qr_pixbuf (const gchar *payload)
{
    g_autoptr (GdkTexture) texture = qrcode_generate_texture (payload);
    g_assert_nonnull (texture);
    g_autoptr (GdkTextureDownloader) downloader = gdk_texture_downloader_new (texture);
    gdk_texture_downloader_set_format (downloader, GDK_MEMORY_R8G8B8);
    gsize stride = 0;
    g_autoptr (GBytes) rgb = gdk_texture_downloader_download_bytes (downloader, &stride);
    return gdk_pixbuf_new_from_bytes (rgb, GDK_COLORSPACE_RGB, FALSE, 8,
                                      gdk_texture_get_width (texture),
                                      gdk_texture_get_height (texture), stride);
}

/* Skip image tests gracefully when gdk-pixbuf can't actually produce the
 * requested format in the current environment. Two failure modes show up
 * in CI:
 *  - minimal images ship without the writer plugin at all (format not
 *    writable);
 *  - the writer is glycin-image-rs which wraps itself in bwrap, and bwrap
 *    can't spawn inside an unprivileged Docker container (no user
 *    namespaces), so the format is registered as writable but the save
 *    aborts at runtime.
 * Probe with a tiny save and skip on either failure. */
static gboolean
pixbuf_save_works (const gchar *format,
                   const gchar *suffix)
{
    g_autoptr (GdkPixbuf) probe = gdk_pixbuf_new (GDK_COLORSPACE_RGB, FALSE, 8, 8, 8);
    g_assert_nonnull (probe);
    gdk_pixbuf_fill (probe, 0xffffffff);

    gchar *template = g_strdup_printf ("otpclient-pixbuf-probe-XXXXXX%s", suffix);
    gchar *tmpfile = NULL;
    GError *err = NULL;
    gint fd = g_file_open_tmp (template, &tmpfile, &err);
    g_free (template);
    if (fd < 0) {
        g_clear_error (&err);
        g_free (tmpfile);
        return FALSE;
    }
    close (fd);

    gboolean ok = gdk_pixbuf_save (probe, tmpfile, format, &err, NULL);
    g_clear_error (&err);
    g_unlink (tmpfile);
    g_free (tmpfile);
    return ok;
}

static void
test_valid_jpeg_qr (void)
{
    if (!pixbuf_save_works ("jpeg", ".jpg")) {
        g_test_skip ("gdk-pixbuf JPEG writer unusable in this environment");
        return;
    }

    const gchar *payload = "otpauth://totp/Example:bob?secret=JBSWY3DPEHPK3PXP&issuer=Example";
    gchar *dir = NULL;
    gchar *path = make_tmp_path ("qr.jpg", &dir);

    g_autoptr (GdkPixbuf) pixbuf = make_qr_pixbuf (payload);

    GError *err = NULL;
    if (!gdk_pixbuf_save (pixbuf, path, "jpeg", &err, "quality", "95", NULL))
        g_error ("gdk_pixbuf_save(jpeg) failed: %s",
                 err != NULL ? err->message : "(no error message)");

    gchar *uri = qrcode_parse_image_file (path, &err);
    g_assert_no_error (err);
    g_assert_cmpstr (uri, ==, payload);
    g_free (uri);

    cleanup_tmp_path (dir, path);
}

/* A valid PNG with no QR code. */
static void
test_image_without_qr_rejected (void)
{
    if (!pixbuf_save_works ("png", ".png")) {
        g_test_skip ("gdk-pixbuf PNG writer unusable in this environment");
        return;
    }

    gchar *dir = NULL;
    gchar *path = make_tmp_path ("plain.png", &dir);

    const int size = 128;
    g_autoptr (GdkPixbuf) pixbuf = gdk_pixbuf_new (GDK_COLORSPACE_RGB, FALSE, 8, size, size);
    g_assert_nonnull (pixbuf);

    const int rowstride = gdk_pixbuf_get_rowstride (pixbuf);
    const int channels = gdk_pixbuf_get_n_channels (pixbuf);
    guchar *pixels = gdk_pixbuf_get_pixels (pixbuf);
    for (int y = 0; y < size; y++)
        memset (pixels + (gsize) y * rowstride, 0xff, (gsize) size * channels);

    GError *err = NULL;
    g_assert_true (gdk_pixbuf_save (pixbuf, path, "png", &err, NULL));
    g_assert_no_error (err);

    gchar *uri = qrcode_parse_image_file (path, &err);
    g_assert_null (uri);
    g_assert_nonnull (err);
    g_clear_error (&err);

    cleanup_tmp_path (dir, path);
}

/* A PNG with a transparent background holds straight alpha, and the colour
 * under a fully transparent pixel is whatever the encoder left, here black.
 * It has to be composited over white before it is flattened. */
static void
test_transparent_png_qr (void)
{
    if (!pixbuf_save_works ("png", ".png")) {
        g_test_skip ("gdk-pixbuf PNG writer unusable in this environment");
        return;
    }

    const gchar *payload = "otpauth://totp/Example:erin?secret=JBSWY3DPEHPK3PXP&issuer=Example";
    static const guchar black[4] = { 0, 0, 0, 0xff };
    static const guchar clear[4] = { 0, 0, 0, 0 };
    g_autoptr (GdkTexture) texture = make_qr_texture_full (payload, GDK_MEMORY_R8G8B8A8, black, clear);
    g_autoptr (GdkTextureDownloader) downloader = gdk_texture_downloader_new (texture);
    gdk_texture_downloader_set_format (downloader, GDK_MEMORY_R8G8B8A8);
    gsize stride = 0;
    g_autoptr (GBytes) rgba = gdk_texture_downloader_download_bytes (downloader, &stride);
    g_autoptr (GdkPixbuf) pixbuf = gdk_pixbuf_new_from_bytes (rgba, GDK_COLORSPACE_RGB, TRUE, 8,
        gdk_texture_get_width (texture), gdk_texture_get_height (texture), stride);

    gchar *dir = NULL;
    gchar *path = make_tmp_path ("transparent.png", &dir);
    GError *err = NULL;
    g_assert_true (gdk_pixbuf_save (pixbuf, path, "png", &err, NULL));
    g_assert_no_error (err);

    gchar *uri = qrcode_parse_image_file (path, &err);
    g_assert_no_error (err);
    g_assert_cmpstr (uri, ==, payload);
    g_free (uri);

    cleanup_tmp_path (dir, path);
}

static void
test_grayscale_bounds (void)
{
    const guchar frame[16] = { 0 };
    g_assert_null (qrcode_parse_grayscale (frame, sizeof frame, 0, 4, 0, NULL));
    g_assert_null (qrcode_parse_grayscale (frame, sizeof frame, 4, 0, 4, NULL));
    g_assert_null (qrcode_parse_grayscale (frame, sizeof frame, 4, 4, 3, NULL));
    g_assert_null (qrcode_parse_grayscale (frame, sizeof frame, 4, 4, G_MAXSIZE, NULL));
    g_assert_null (qrcode_parse_grayscale (frame, 15, 4, 4, 4, NULL));
    g_assert_null (qrcode_parse_grayscale (frame, sizeof frame, 4, 4, 5, NULL));
}

static void
test_oversized_texture_rejected (void)
{
    const int width = 4097;
    const int height = 1;
    const gsize stride = (gsize) width * 4;
    guchar *pixels = g_malloc0 (stride * height);
    GBytes *bytes = g_bytes_new_take (pixels, stride * height);
    g_autoptr (GdkTexture) texture = gdk_memory_texture_new (width, height,
                                                             GDK_MEMORY_B8G8R8A8_PREMULTIPLIED,
                                                             bytes, stride);
    g_bytes_unref (bytes);

    GError *err = NULL;
    gchar *uri = qrcode_parse_texture (texture, &err);
    g_assert_null (uri);
    g_assert_nonnull (err);
    g_clear_error (&err);
}

int
main (int argc, char **argv)
{
    g_test_init (&argc, &argv, NULL);
    g_test_add_func ("/qrcode/valid-texture", test_valid_texture_qr);
    g_test_add_func ("/qrcode/legacy-angled", test_legacy_qr);
    g_test_add_func ("/qrcode/embedded-nul", test_embedded_nul_rejected);
    g_test_add_func ("/qrcode/generate", test_generated_qr);
    g_test_add_func ("/qrcode/encoder-versions", test_encoder_versions);
    g_test_add_func ("/qrcode/encoder-masks", test_encoder_masks);
    g_test_add_func ("/qrcode/encoder-reference", test_encoder_reference);
    g_test_add_func ("/qrcode/transparent-texture", test_transparent_texture_qr);
    g_test_add_func ("/qrcode/coloured-texture", test_coloured_texture_qr);
    g_test_add_func ("/qrcode/transparent-png", test_transparent_png_qr);
    g_test_add_func ("/qrcode/valid-jpeg", test_valid_jpeg_qr);
    g_test_add_func ("/qrcode/image-without-qr", test_image_without_qr_rejected);
    g_test_add_func ("/qrcode/corrupt-image", test_corrupt_image_rejected);
    g_test_add_func ("/qrcode/oversized-texture", test_oversized_texture_rejected);
    g_test_add_func ("/qrcode/grayscale-bounds", test_grayscale_bounds);
    return g_test_run ();
}
