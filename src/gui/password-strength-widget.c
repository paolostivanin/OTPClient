#define _DEFAULT_SOURCE
#include <glib/gi18n.h>
#include <gcrypt.h>
#include <string.h>
#include "password-strength-widget.h"

struct _PasswordStrengthWidget
{
    GtkBox parent;

    GtkWidget *password_row;
    GtkWidget *confirm_row;

    GtkWidget *meter_box;
    GtkWidget *level_bar;
    GtkWidget *strength_label;
    GtkWidget *hint_label;

    GtkWidget *generated_note;

    PwdStrength strength;
};

G_DEFINE_FINAL_TYPE (PasswordStrengthWidget, password_strength_widget, GTK_TYPE_BOX)

/* One offset per level, named after it. GtkLevelBar puts the name of the
 * offset at or above the current value on every filled block. The theme's
 * own low/high/full offsets don't work here: libadwaita paints every filled
 * block with the accent colour regardless of them. */
static const struct {
    const gchar *name;
    gdouble value;
} level_offsets[] = {
    { "pwd-very-weak", 1.0 },
    { "pwd-weak",      2.0 },
    { "pwd-good",      3.0 },
    { "pwd-strong",    4.0 },
};

static void
ensure_css (void)
{
    static gsize installed = 0;
    if (!g_once_init_enter (&installed))
        return;
    GdkDisplay *display = gdk_display_get_default ();
    if (display != NULL) {
        GtkCssProvider *provider = gtk_css_provider_new ();
        gtk_css_provider_load_from_string (provider,
            "levelbar.password-strength trough block.pwd-very-weak { background-color: @error_bg_color; }"
            "levelbar.password-strength trough block.pwd-weak { background-color: @warning_bg_color; }"
            "levelbar.password-strength trough block.pwd-good { background-color: @accent_bg_color; }"
            "levelbar.password-strength trough block.pwd-strong { background-color: @success_bg_color; }");
        gtk_style_context_add_provider_for_display (display, GTK_STYLE_PROVIDER (provider),
                                                    GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
        g_object_unref (provider);
    }
    g_once_init_leave (&installed, 1);
}

static void
on_password_changed (GtkEditable            *editable,
                     PasswordStrengthWidget *self)
{
    const gchar *text = gtk_editable_get_text (editable);

    /* The note is about the generated value. Any change to the row, typing,
     * a paste, or a dialog wiping it, means it is gone. on_generate_clicked
     * shows the note again after its own change, so no copy of the value
     * is needed to tell the two apart. */
    gtk_widget_set_visible (self->generated_note, FALSE);

    if (text == NULL || text[0] == '\0') {
        self->strength = PWD_STRENGTH_VERY_WEAK;
        gtk_widget_set_visible (self->meter_box, FALSE);
        return;
    }

    const gchar *hint = NULL;
    self->strength = password_strength_estimate (text, NULL, &hint);
    const gchar *level = password_strength_label (self->strength);
    gtk_level_bar_set_value (GTK_LEVEL_BAR (self->level_bar), (gdouble) self->strength + 1.0);
    /* Screen readers announce the level name instead of "2 of 4". */
    gtk_accessible_update_property (GTK_ACCESSIBLE (self->level_bar),
                                    GTK_ACCESSIBLE_PROPERTY_VALUE_TEXT, level,
                                    -1);
    gtk_label_set_text (GTK_LABEL (self->strength_label), level);
    gtk_label_set_text (GTK_LABEL (self->hint_label), hint != NULL ? hint : "");
    gtk_widget_set_visible (self->hint_label, hint != NULL);
    gtk_widget_set_visible (self->meter_box, TRUE);
}

static void
on_generate_clicked (GtkButton              *button,
                     PasswordStrengthWidget *self)
{
    (void) button;
    gchar *pwd = password_generate ();
    if (pwd == NULL)
        return;

    /* Only the two entry rows ever hold the value. No label shows it: a
     * GtkLabel keeps copies of its text that cannot be wiped, one of them
     * published as its accessible name. The row's own eye button reveals
     * it, as an explicit step, and only in the row. */
    gtk_editable_set_text (GTK_EDITABLE (self->password_row), pwd);
    if (self->confirm_row != NULL)
        gtk_editable_set_text (GTK_EDITABLE (self->confirm_row), pwd);
    gtk_widget_set_visible (self->generated_note, TRUE);

    explicit_bzero (pwd, strlen (pwd));
    gcry_free (pwd);
}

static void
password_strength_widget_init (PasswordStrengthWidget *self)
{
    self->strength = PWD_STRENGTH_VERY_WEAK;
}

static void
password_strength_widget_class_init (PasswordStrengthWidgetClass *klass)
{
    (void) klass;
}

GtkWidget *
password_strength_widget_new (GtkWidget *password_row,
                              GtkWidget *confirm_row)
{
    g_return_val_if_fail (GTK_IS_EDITABLE (password_row), NULL);
    g_return_val_if_fail (confirm_row == NULL || GTK_IS_EDITABLE (confirm_row), NULL);

    PasswordStrengthWidget *self = g_object_new (PASSWORD_STRENGTH_TYPE_WIDGET,
                                                 "orientation", GTK_ORIENTATION_VERTICAL,
                                                 "spacing", 12,
                                                 NULL);
    self->password_row = password_row;
    self->confirm_row = confirm_row;

    /* Meter: bar, level and hint. Hidden while the password is empty. */
    self->meter_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 4);
    gtk_widget_set_visible (self->meter_box, FALSE);

    /* One block per level, coloured by ensure_css. */
    ensure_css ();
    self->level_bar = gtk_level_bar_new_for_interval (0.0, 4.0);
    gtk_level_bar_set_mode (GTK_LEVEL_BAR (self->level_bar), GTK_LEVEL_BAR_MODE_DISCRETE);
    gtk_widget_add_css_class (self->level_bar, "password-strength");
    gtk_level_bar_remove_offset_value (GTK_LEVEL_BAR (self->level_bar), GTK_LEVEL_BAR_OFFSET_LOW);
    gtk_level_bar_remove_offset_value (GTK_LEVEL_BAR (self->level_bar), GTK_LEVEL_BAR_OFFSET_HIGH);
    gtk_level_bar_remove_offset_value (GTK_LEVEL_BAR (self->level_bar), GTK_LEVEL_BAR_OFFSET_FULL);
    for (gsize i = 0; i < G_N_ELEMENTS (level_offsets); i++)
        gtk_level_bar_add_offset_value (GTK_LEVEL_BAR (self->level_bar),
                                        level_offsets[i].name, level_offsets[i].value);
    gtk_accessible_update_property (GTK_ACCESSIBLE (self->level_bar),
                                    GTK_ACCESSIBLE_PROPERTY_LABEL, _("Password strength"),
                                    -1);
    gtk_box_append (GTK_BOX (self->meter_box), self->level_bar);

    self->strength_label = gtk_label_new (NULL);
    gtk_label_set_xalign (GTK_LABEL (self->strength_label), 0.0f);
    gtk_widget_add_css_class (self->strength_label, "caption-heading");
    gtk_box_append (GTK_BOX (self->meter_box), self->strength_label);

    self->hint_label = gtk_label_new (NULL);
    gtk_label_set_xalign (GTK_LABEL (self->hint_label), 0.0f);
    gtk_label_set_wrap (GTK_LABEL (self->hint_label), TRUE);
    gtk_widget_add_css_class (self->hint_label, "caption");
    gtk_widget_add_css_class (self->hint_label, "dim-label");
    gtk_box_append (GTK_BOX (self->meter_box), self->hint_label);

    gtk_box_append (GTK_BOX (self), self->meter_box);

    /* Shown after Generate, while password_row still holds the generated
     * value. Static text: the value itself is never shown outside the rows,
     * and never put on a clipboard or the primary selection. */
    self->generated_note = gtk_label_new (_("A strong password was generated and filled in. "
                                            "Use the eye button in the password field to see it, "
                                            "then write it down or store it in a password manager."));
    gtk_label_set_wrap (GTK_LABEL (self->generated_note), TRUE);
    gtk_label_set_justify (GTK_LABEL (self->generated_note), GTK_JUSTIFY_CENTER);
    gtk_widget_add_css_class (self->generated_note, "caption");
    gtk_widget_add_css_class (self->generated_note, "dim-label");
    gtk_widget_set_visible (self->generated_note, FALSE);
    gtk_box_append (GTK_BOX (self), self->generated_note);

    GtkWidget *generate_button = gtk_button_new_with_label (_("Generate Strong Password"));
    gtk_widget_add_css_class (generate_button, "flat");
    gtk_widget_set_halign (generate_button, GTK_ALIGN_CENTER);
    g_signal_connect (generate_button, "clicked", G_CALLBACK (on_generate_clicked), self);
    gtk_box_append (GTK_BOX (self), generate_button);

    g_signal_connect_object (password_row, "changed", G_CALLBACK (on_password_changed), self, 0);

    return GTK_WIDGET (self);
}

PwdStrength
password_strength_widget_get_strength (PasswordStrengthWidget *self)
{
    g_return_val_if_fail (PASSWORD_STRENGTH_IS_WIDGET (self), PWD_STRENGTH_VERY_WEAK);
    return self->strength;
}
