#pragma once

#include <adwaita.h>
#include "password-strength.h"

G_BEGIN_DECLS

#define PASSWORD_STRENGTH_TYPE_WIDGET (password_strength_widget_get_type ())

G_DECLARE_FINAL_TYPE (PasswordStrengthWidget, password_strength_widget, PASSWORD_STRENGTH, WIDGET, GtkBox)

/* Strength feedback and a generator for a "new password" pair of entry rows:
 * a level bar with a label and hint that follow password_row, and a
 * "Generate Strong Password" button that fills both rows. The generated
 * value lives only in the rows: a note tells the user to reveal it with the
 * row's eye button and write it down, and it goes away as soon as
 * password_row changes for any other reason. Nothing puts the value on a
 * clipboard or the primary selection. Both rows must outlive the widget or
 * be destroyed together with it, as children of the same dialog. */
GtkWidget  *password_strength_widget_new          (GtkWidget *password_row,
                                                   GtkWidget *confirm_row);

/* Level of the current password_row text. VERY_WEAK while it is empty. */
PwdStrength password_strength_widget_get_strength (PasswordStrengthWidget *self);

G_END_DECLS
