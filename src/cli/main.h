#pragma once

#include <glib.h>
#include "../common/db-common.h"

G_BEGIN_DECLS

typedef enum {
    OUTPUT_FORMAT_TABLE = 0,
    OUTPUT_FORMAT_JSON,
    OUTPUT_FORMAT_CSV,
} OutputFormat;

typedef struct cmdline_opts_t {
    gchar *database;
    gboolean show;
    gchar *account;
    gchar *issuer;
    gchar *group;
    gboolean match_exact;
    gboolean show_next;
    gboolean list;
    gboolean list_databases;
    gboolean list_types;
    gboolean import;
    gchar *import_type;
    gchar *import_file;
    gboolean export;
    gchar *export_type;
    gchar *export_dir;
    gchar *password_file;
    gboolean export_settings;
    gboolean import_settings;
    gchar *output;            /* raw --output string, NULL when unset */
    OutputFormat output_format;
} CmdlineOpts;

gboolean exec_action (CmdlineOpts  *cmdline_opts,
                      DatabaseData *db_data);

G_END_DECLS
