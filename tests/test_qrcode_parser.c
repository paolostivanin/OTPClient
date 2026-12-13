#include <glib.h>
#include <glib/gstdio.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <string.h>
#include <unistd.h>
#include "qrcode-parser.h"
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

/* Fixed QR matrices from the previous encoder (level M, bit 0 at the left).
 * Keep the reader tests independent of the writer used by the app. */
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
