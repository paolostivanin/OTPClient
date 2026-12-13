#pragma once

#include <glib.h>
#include <gdk/gdk.h>

G_BEGIN_DECLS

#define MAX_QR_IMAGE_DIM 4096u

GdkTexture *qrcode_generate_texture (const gchar *payload);

/* One byte per pixel. Camera frames may have padding between rows. */
gchar *qrcode_parse_grayscale (const guchar *gray,
                               gsize         size,
                               guint         width,
                               guint         height,
                               gsize         stride,
                               GError      **error);

gchar *qrcode_parse_image_file (const gchar  *filepath,
                                 GError      **error);

gchar *qrcode_parse_texture    (GdkTexture   *texture,
                                 GError      **error);

G_END_DECLS
