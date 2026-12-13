# Tests

OTPClient's automated tests, run via CTest after a normal build:

```
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

CI also runs an ASan + UBSan pass (`-DSANITIZE=ON`) over the same set.

Each binary uses the GLib `g_test` framework and lives in its own file. The
sections below describe what each one is meant to catch.

## OTP code generation

**`test_otp_generation`** anchors the user-visible output of the app to the
IETF reference vectors. It calls libcotp directly with the secrets and
timestamps published in RFC 6238 (TOTP, SHA1/SHA256/SHA512) and RFC 4226
(HOTP) and asserts the exact codes. If a libcotp upgrade, a build-flag
change, or a refactor in the secret-handling path ever shifts the generated
digits, these tests fail immediately.

## Database lifecycle

**`test_db_roundtrip`** exercises the happy path of the encrypted database:
save the file, reload it, and check that the JSON survives the round-trip.
It also verifies that the wrong password is rejected, that a single corrupted
ciphertext byte trips the GCM authentication tag, that changing the password
works (and that the old password no longer unlocks), and that updated Argon2
KDF parameters are persisted in the header.

**`test_db_transaction`** covers the failure paths that complement the
round-trip tests: when encryption or the atomic file write is forced to
fail, the in-memory state must roll back to exactly what it was before the
transaction. Password and KDF-parameter changes that fail must restore the
previous key and parameters. A stale snapshot (a second handle modifying
the file in between) must be detected and rejected rather than silently
clobbering the newer save.

**`test_malformed_db`** feeds the loader hand-crafted bad files: truncated
headers, future version numbers, garbled Argon2 parameters, payloads above
the secure-memory cap. None of them should crash or load partial state.

## Import formats

**`test_malformed_aegis`** and **`test_malformed_importers`** poke the
backup importers (Aegis, Authenticator Pro, 2FAS, FreeOTP+) with
deliberately broken JSON: missing required fields, unknown enum values for
algorithm and token type, malformed encrypted payloads, mixed-validity
URI files. Valid entries should still come through; invalid ones should be
skipped or rejected cleanly rather than crashing on a NULL lookup.

## URI parsing

**`test_parse_uri`** covers the basic `otpauth://` parser. **`test_parse_uri_extra`**
adds the branches the first file does not touch: HOTP URIs, SHA256 and
SHA512 algorithms, out-of-bounds period/digits/counter values, malformed
schemes, and the parse -> emit -> parse round-trip (a token built in code,
serialised to a URI, and parsed back must keep all its fields intact).

## QR codes

**`test_qrcode_parser`** checks the displayed QR code's quiet zone, URI
round trips, colored and transparent textures, JPEG and PNG import, invalid
data, and image bounds. Fixed matrices from the previous encoder test a
tilted QR code with padded rows and rejection of an embedded NUL. Tests
that require a missing image writer skip.

**`test_webcam`** feeds synthetic frames into the same GStreamer pipeline
used by the GUI. It checks raw video with padded rows, MJPEG, timeouts
and cancellation without opening a device.

With `-DIS_FLATPAK=ON`, **`test_portals`** uses a private session bus to
check camera permission grants, denial, cancellation, invalid descriptors and
a libsecret store/lookup/clear round trip through a mock Secret portal.
The tray tests simulate GTK's Inhibit portal monitor in this build.

## Common helpers and validation

**`test_otp_validation`** and **`test_common_utils`** cover the small
utilities that everything else builds on: the JSON validator for stored
token records, the hex string helpers, `secure_strdup`, and the algorithm
name -> integer mapping. The validator tests pin every required-field and
range check so a refactor of the validation policy can't silently relax it.

**`test_field_bounds_roundtrip`** is the regression guard for the database-load
lockout class (#458/#462/#464). It pins the parity invariant that every digit
count and TOTP period libcotp can actually generate (4 to 10, 1 to 120) passes
both the load-time and import validators, so nothing a producer emits is later
rejected on open; that the validators still reject values the engine cannot use;
and that a database file which does contain such a token still opens - the valid
tokens load while the broken ones are set aside and preserved across a
save/reload instead of bricking the whole database.

**`test_memlock_sizing`** is the regression guard for the locked-memory
budgeting (Debian #1141809). It pins `secmem_pool_from_limits()`, the pure part
of `set_memlock_value()`, so that otpclient never sizes its libgcrypt secure
pool to the whole `RLIMIT_MEMLOCK` budget: it must always leave
`SECMEM_HEADROOM_VALUE` unlocked so GTK/libadwaita can still mlock its 16 KiB
password-entry buffer. It covers a generous budget (full 64 MiB pool), the
`RLIM_INFINITY` case (no overflow), the threshold and floor boundaries, and the
typical 8 MiB systemd limit that triggered the report.

## CLI, GUI, and desktop-search regressions

These tests need Python 3, `dbus-daemon`, and `glib-compile-schemas`; the GUI one
also needs `Xvfb`. A missing tool skips the affected test rather than failing the
CMake configure step, so a build without them still works. The integration runner
creates a private session bus without
service activation directories, a virtual display for GTK, and temporary
configuration/data directories. It never uses the developer's keyring,
clipboard, databases, or desktop services.

`test_review_flows` verifies HOTP generation and persistence as one transaction,
including failed writes and stale database snapshots; encrypted export password
validation and round trips; partial-import diagnostics; per-database backup
history; and actual CLI JSON/CSV output and import exit statuses.

`test_gui_flows` checks that an upgrade opens What's New once and that the
last page offers Done, including for a single-page release. It also exercises
the real GTK application. Selecting a row consumes no
HOTP, explicit generation persists before copying, switching to the CLI produces
the next code, external clipboard changes cancel OTPClient's ownership, locking
clears sensitive dialogs even when references remain, cross-database HOTP
activation opens the owning database, a page change lands keyboard focus on the
page's primary widget even when the token list is enabled only after it appears
(#445), and searching never moves focus out of the search bar.

`test_tray_session` covers desktop locking and tray recovery (#473) using fake
screensaver and StatusNotifierWatcher services. CTest runs each scenario in its
own isolated session. It checks that locked sessions stay hidden with Auto-Lock
on and off, recovery restarts after unlock, startup keeps its longer deadline,
stale state queries cannot override signals, and explicit activation and cleanup
still work. It runs only when minimize-to-tray support is built.

`test_search_provider_settings` calls both real D-Bus interfaces against synthetic
cached metadata. Disabling search or Secret Service immediately revokes results
and cached keys; re-enabling and changing the keyword work without a restart.

`fixtures/empty-password-aegis`, `-authpro`, and `-twofas` were generated using the
pre-fix Aegis, Authenticator Pro, and 2FAS exporters. They contain only the public
RFC 4226 HOTP test secret and verify that existing empty-password exports remain
importable now that new encrypted exports require a password.

The GUI sanitizer test uses `gui-lsan.supp` for process-lifetime Fontconfig and
Mesa allocations. Application, GLib, and GTK leaks remain unsuppressed; address
and undefined-behavior checks stay enabled throughout.
