#include "sensitive-dialog.h"
#include <glib/gi18n.h>
#include "qrcode-parser.h"
#include "qr-display-dialog.h"

struct _QrDisplayDialog
{
    AdwDialog parent;
    GtkWidget *picture;
};

G_DEFINE_FINAL_TYPE (QrDisplayDialog, qr_display_dialog, ADW_TYPE_DIALOG)

static void
qr_display_dialog_init (QrDisplayDialog *self)
{
    (void) self;
}

static void
qr_display_dialog_class_init (QrDisplayDialogClass *klass)
{
    (void) klass;
}

QrDisplayDialog *
qr_display_dialog_new (const gchar *otpauth_uri,
                        const gchar *label)
{
    QrDisplayDialog *self = g_object_new (QR_DISPLAY_TYPE_DIALOG,
                                          "title", label ? label : _("QR Code"),
                                          "content-width", 360,
                                          "content-height", 420,
                                          NULL);

    /* Build UI */
    GtkWidget *toolbar_view = adw_toolbar_view_new ();
    GtkWidget *header = adw_header_bar_new ();
    adw_toolbar_view_add_top_bar (ADW_TOOLBAR_VIEW (toolbar_view), header);

    GtkWidget *clamp = adw_clamp_new ();
    gtk_widget_set_margin_start (clamp, 12);
    gtk_widget_set_margin_end (clamp, 12);
    gtk_widget_set_margin_top (clamp, 12);
    gtk_widget_set_margin_bottom (clamp, 12);

    GdkTexture *texture = qrcode_generate_texture (otpauth_uri);
    if (texture != NULL)
    {
        self->picture = gtk_picture_new_for_paintable (GDK_PAINTABLE (texture));
        gtk_picture_set_content_fit (GTK_PICTURE (self->picture), GTK_CONTENT_FIT_CONTAIN);
        gtk_widget_set_size_request (self->picture, 256, 256);
        adw_clamp_set_child (ADW_CLAMP (clamp), self->picture);
        g_object_unref (texture);
    }
    else
    {
        GtkWidget *error_label = gtk_label_new (_("Failed to generate QR code"));
        adw_clamp_set_child (ADW_CLAMP (clamp), error_label);
    }

    adw_toolbar_view_set_content (ADW_TOOLBAR_VIEW (toolbar_view), clamp);
    adw_dialog_set_child (ADW_DIALOG (self), toolbar_view);

    sensitive_dialog_setup (ADW_DIALOG (self), NULL);
    return self;
}
