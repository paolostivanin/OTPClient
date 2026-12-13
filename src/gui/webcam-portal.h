#pragma once

#include <gio/gio.h>

/* Request access on the worker thread. The caller owns the PipeWire fd. */
gint webcam_portal_open (GCancellable *cancellable, GError **error);
