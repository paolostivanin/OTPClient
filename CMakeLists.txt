cmake_minimum_required(VERSION 3.25)
project(OTPClient VERSION "5.5.0" LANGUAGES "C")
include(GNUInstallDirs)
include(CTest)

configure_file("src/common/version.h.in" "version.h")

set(GETTEXT_PACKAGE ${PROJECT_NAME})

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(IS_FLATPAK "Use Flatpak storage and desktop portals" OFF)
option(ENABLE_MINIMIZE_TO_TRAY "Enable minimize to tray feature" ON)
option(BUILD_GUI "Build the GUI" ON)
option(BUILD_CLI "Build the CLI" ON)
option(BUILD_SEARCH_PROVIDER "Build the D-Bus search provider" ON)
option(POST_INSTALL_CACHES "Refresh the GSettings schema and icon caches on install (skipped when DESTDIR is set)" ON)

# The GUI reads QR codes through ZXing-C++'s C++ API, in one small source
# file. Enable C++ before the LTO check below so that check covers it too.
if(BUILD_GUI)
    enable_language(CXX)
    set(CMAKE_CXX_STANDARD 17)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)
endif()

# The C-only warnings are limited to C sources so the same options also
# build the QR reader.
set(COMMON_C_OPTIONS
        -Wall -Wextra "$<$<CONFIG:Release>:-O3>" "$<$<CONFIG:Debug>:-Og>" -Wformat=2 -Wmissing-format-attribute -fstack-protector-strong
        -Wundef -fdiagnostics-color=always
        "$<$<COMPILE_LANGUAGE:C>:-Wstrict-prototypes>" -Wunreachable-code -Wchar-subscripts
        -Wwrite-strings -Wpointer-arith "$<$<COMPILE_LANGUAGE:C>:-Wbad-function-cast>" -Wcast-align
        -Werror=format-security "$<$<COMPILE_LANGUAGE:C>:-Werror=implicit-function-declaration>" -Wno-sign-compare
        -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=3
)

set(COMMON_COMPILE_DEFINITIONS
        GETTEXT_PACKAGE=\"${GETTEXT_PACKAGE}\"
)

set(COMMON_LINK_OPTIONS)

if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    list(APPEND COMMON_C_OPTIONS -fPIE)
    list(APPEND COMMON_LINK_OPTIONS -pie)
endif()

# Optional hardening flags - gated on compiler support so older toolchains
# (e.g. the GCC shipped on Ubuntu 24.04 LTS) keep building cleanly. The C++
# compiler is checked separately, since CC=clang still builds C++ with g++.
include(CheckCCompilerFlag)
if(BUILD_GUI)
    include(CheckCXXCompilerFlag)
endif()
foreach(_hardening_flag
        -fcf-protection=full
        -fzero-call-used-regs=used-gpr
        -fstrict-flex-arrays=2
        -ftrivial-auto-var-init=zero)
    string(MAKE_C_IDENTIFIER "HAVE${_hardening_flag}" _hardening_var)
    check_c_compiler_flag("${_hardening_flag}" ${_hardening_var})
    if(${_hardening_var})
        list(APPEND COMMON_C_OPTIONS "$<$<COMPILE_LANGUAGE:C>:${_hardening_flag}>")
    endif()
    if(BUILD_GUI)
        check_cxx_compiler_flag("${_hardening_flag}" ${_hardening_var}_CXX)
        if(${_hardening_var}_CXX)
            list(APPEND COMMON_C_OPTIONS "$<$<COMPILE_LANGUAGE:CXX>:${_hardening_flag}>")
        endif()
    endif()
endforeach()

# Enable LTO for Release builds when the toolchain supports it.
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE "Release" CACHE STRING "" FORCE)
endif()
if(CMAKE_BUILD_TYPE STREQUAL "Release")
    # The GUI links C and C++ objects, and LTO objects from two different
    # compilers cannot be linked together.
    if(BUILD_GUI AND NOT (CMAKE_C_COMPILER_ID STREQUAL CMAKE_CXX_COMPILER_ID AND
                          CMAKE_C_COMPILER_VERSION VERSION_EQUAL CMAKE_CXX_COMPILER_VERSION))
        message(STATUS "LTO disabled: the C compiler (${CMAKE_C_COMPILER_ID} ${CMAKE_C_COMPILER_VERSION}) "
                "and the C++ compiler (${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}) differ")
    else()
        include(CheckIPOSupported)
        check_ipo_supported(RESULT _ipo_supported OUTPUT _ipo_error)
        if(_ipo_supported)
            set(CMAKE_INTERPROCEDURAL_OPTIMIZATION TRUE)
        else()
            message(STATUS "LTO not supported: ${_ipo_error}")
        endif()
    endif()
endif()

if(IS_FLATPAK)
    list(APPEND COMMON_COMPILE_DEFINITIONS IS_FLATPAK)
endif()

if(ENABLE_MINIMIZE_TO_TRAY)
    list(APPEND COMMON_COMPILE_DEFINITIONS ENABLE_MINIMIZE_TO_TRAY=1)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    list(APPEND COMMON_LINK_OPTIONS
            "-Wl,--no-copy-dt-needed-entries"
            "-Wl,--as-needed"
            "-Wl,--no-undefined"
            "-Wl,-z,relro,-z,now"
    )
endif()

option(SANITIZE "Enable AddressSanitizer + UndefinedBehaviorSanitizer (debug builds)" OFF)
if(SANITIZE)
    # ASan/UBSan want frame pointers, low optimization, and conflict with FORTIFY_SOURCE
    # (the fortified glibc wrappers re-enter the instrumented allocator).
    list(REMOVE_ITEM COMMON_C_OPTIONS "$<$<CONFIG:Release>:-O3>" "$<$<CONFIG:Debug>:-Og>" -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=3)
    list(APPEND COMMON_C_OPTIONS
            -O1 -g -fno-omit-frame-pointer
            -fsanitize=address,undefined
            -fno-sanitize-recover=all)
    list(APPEND COMMON_LINK_OPTIONS -fsanitize=address,undefined)
    # The sanitizer runtime resolves symbols at load time; --no-undefined trips on it.
    list(REMOVE_ITEM COMMON_LINK_OPTIONS "-Wl,--no-undefined")
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION FALSE)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(GCRYPT REQUIRED IMPORTED_TARGET libgcrypt>=1.10.1)
pkg_check_modules(COTP REQUIRED IMPORTED_TARGET cotp>=4.0.0)
pkg_check_modules(JANSSON REQUIRED IMPORTED_TARGET jansson>=2.13)
pkg_check_modules(GLIB2 REQUIRED IMPORTED_TARGET glib-2.0>=2.74.0)
pkg_check_modules(GIO REQUIRED IMPORTED_TARGET gio-2.0>=2.74.0)
pkg_check_modules(UUID REQUIRED IMPORTED_TARGET uuid>=2.30.0)
pkg_check_modules(LIBSECRET REQUIRED IMPORTED_TARGET libsecret-1>=0.20.0)

if(BUILD_GUI)
    pkg_check_modules(GTK4 REQUIRED IMPORTED_TARGET gtk4>=4.12.0)
    pkg_check_modules(ADWAITA REQUIRED IMPORTED_TARGET libadwaita-1>=1.5.0)
    pkg_check_modules(GDKPIXBUF REQUIRED IMPORTED_TARGET gdk-pixbuf-2.0)
    # Distributions ship ZXing-C++ 2.2 to 3.x, and only some build its C
    # API, so the reader uses the C++ API that all of them install. QR codes
    # are generated by OTPClient itself (src/gui/qr-encoder.c).
    set(_zxing_hint "Install libzxing-dev (Debian, Ubuntu), zxing-cpp-devel (Fedora, openSUSE) or zxing-cpp (Arch)")
    pkg_check_modules(ZXING IMPORTED_TARGET zxing>=2.2.1)
    if(NOT ZXING_FOUND)
        message(FATAL_ERROR "ZXing-C++ 2.2.1 or newer was not found. ${_zxing_hint}.")
    endif()
    # A failed probe is cached like a passed one; retry it so installing the
    # headers is enough, without wiping the build directory.
    if(NOT HAVE_ZXING_CXX_READER)
        unset(HAVE_ZXING_CXX_READER CACHE)
    endif()
    include(CheckCXXSourceCompiles)
    set(CMAKE_REQUIRED_LIBRARIES PkgConfig::ZXING)
    check_cxx_source_compiles([[
        #include <ZXing/ReadBarcode.h>
        int main() {
            const unsigned char pixel[1] = { 255 };
            ZXing::ReaderOptions options;
            options.setFormats(ZXing::BarcodeFormat::QRCode);
            options.setMaxNumberOfSymbols(1);
            options.setBinarizer(ZXing::Binarizer::GlobalHistogram);
            auto codes = ZXing::ReadBarcodes(
                ZXing::ImageView(pixel, 1, 1, ZXing::ImageFormat::Lum, 1, 1), options);
            return codes.empty() ? 0 : static_cast<int>(codes.front().bytes().size()) + codes.front().isValid();
        }
    ]] HAVE_ZXING_CXX_READER)
    unset(CMAKE_REQUIRED_LIBRARIES)
    if(NOT HAVE_ZXING_CXX_READER)
        message(FATAL_ERROR "ZXing-C++ ${ZXING_VERSION} was found, but a test program using its QR "
                "reader did not compile and link (the CMake configure log in CMakeFiles has the "
                "compiler output). ${_zxing_hint}.")
    endif()
    pkg_check_modules(PROTOC REQUIRED IMPORTED_TARGET libprotobuf-c>=1.3.0)
    pkg_check_modules(GSTREAMER REQUIRED IMPORTED_TARGET gstreamer-app-1.0>=1.10 gstreamer-video-1.0>=1.10)
    if(IS_FLATPAK)
        pkg_check_modules(GIO_UNIX REQUIRED IMPORTED_TARGET gio-unix-2.0)
        set(PORTAL_LIBS PkgConfig::GIO_UNIX)
    endif()
endif()

# Password strength estimation for the GUI, the CLI and the tests that compile
# every common source. The search provider never sets a password, so it does
# not link it. zxcvbn-c ships no pkg-config file.
if(BUILD_GUI OR BUILD_CLI OR BUILD_TESTING)
    # Fedora installs the header in include/zxcvbn, the others in include.
    find_path(ZXCVBN_INCLUDE_DIR zxcvbn.h PATH_SUFFIXES zxcvbn)
    find_library(ZXCVBN_LIBRARY zxcvbn)
    if(NOT ZXCVBN_INCLUDE_DIR OR NOT ZXCVBN_LIBRARY)
        message(FATAL_ERROR "zxcvbn-c was not found (zxcvbn.h and libzxcvbn). Install "
                "zxcvbn-devel (openSUSE), zxcvbn-c-devel (Fedora) or libzxcvbn-dev "
                "(Debian, Ubuntu), or build it from https://github.com/tsyrogit/zxcvbn-c. "
                "Set ZXCVBN_INCLUDE_DIR and ZXCVBN_LIBRARY for a custom location.")
    endif()
    # The library uses log() and pow(). A shared libzxcvbn records that
    # itself, a static libzxcvbn.a does not, so pass libm on explicitly.
    find_library(ZXCVBN_MATH_LIBRARY m)
    set(_zxcvbn_link_libs "")
    if(ZXCVBN_MATH_LIBRARY)
        list(APPEND _zxcvbn_link_libs "${ZXCVBN_MATH_LIBRARY}")
    endif()
    # 2.5 is the oldest release with the match types password-strength.c
    # relies on; LONG_PWD_MATCH arrived with it. Compile and link a probe so
    # an older header, or a library that does not link, fails here and not
    # halfway through the build.
    include(CheckCSourceCompiles)
    # A failed probe is cached like a passed one; retry it so installing a
    # newer zxcvbn-c is enough, without wiping the build directory.
    if(NOT ZXCVBN_IS_2_5_OR_NEWER)
        unset(ZXCVBN_IS_2_5_OR_NEWER CACHE)
    endif()
    set(CMAKE_REQUIRED_INCLUDES "${ZXCVBN_INCLUDE_DIR}")
    set(CMAKE_REQUIRED_LIBRARIES "${ZXCVBN_LIBRARY}" ${_zxcvbn_link_libs})
    check_c_source_compiles("
        #include <stddef.h>
        #include <zxcvbn.h>
        int main (void) {
            ZxcMatch_t *info = NULL;
            int long_pwd = LONG_PWD_MATCH;
            double bits = ZxcvbnMatch (\"probe\", NULL, &info);
            ZxcvbnFreeInfo (info);
            return (bits < 0.0) + (long_pwd < 0);
        }" ZXCVBN_IS_2_5_OR_NEWER)
    unset(CMAKE_REQUIRED_INCLUDES)
    unset(CMAKE_REQUIRED_LIBRARIES)
    if(NOT ZXCVBN_IS_2_5_OR_NEWER)
        message(FATAL_ERROR "zxcvbn-c 2.5 or newer is required. Found the header in "
                "${ZXCVBN_INCLUDE_DIR} and the library ${ZXCVBN_LIBRARY}, but a test "
                "program using LONG_PWD_MATCH did not compile and link against them "
                "(the CMake configure log in CMakeFiles has the compiler output).")
    endif()
    add_library(ZXCVBN::ZXCVBN UNKNOWN IMPORTED)
    set_target_properties(ZXCVBN::ZXCVBN PROPERTIES
            IMPORTED_LOCATION "${ZXCVBN_LIBRARY}"
            INTERFACE_INCLUDE_DIRECTORIES "${ZXCVBN_INCLUDE_DIR}"
            INTERFACE_LINK_LIBRARIES "${_zxcvbn_link_libs}")
endif()

set(COMMON_LIBS
        PkgConfig::GCRYPT
        PkgConfig::COTP
        PkgConfig::JANSSON
        PkgConfig::LIBSECRET
        PkgConfig::GLIB2
        PkgConfig::GIO
        PkgConfig::UUID
)

function(otpclient_apply_target_settings target_name)
    target_compile_options(${target_name} PRIVATE ${COMMON_C_OPTIONS})
    target_compile_definitions(${target_name} PRIVATE ${COMMON_COMPILE_DEFINITIONS})
    target_include_directories(${target_name} PRIVATE ${PROJECT_BINARY_DIR})
    if(COMMON_LINK_OPTIONS)
        target_link_options(${target_name} PRIVATE ${COMMON_LINK_OPTIONS})
    endif()
endfunction()

if(BUILD_GUI)
    # The QR reader, the only C++ source. The GUI and its tests link it, and
    # CMake then links them with the C++ driver.
    add_library(otpclient-zxing STATIC src/gui/qr-decoder-zxing.cpp)
    otpclient_apply_target_settings(otpclient-zxing)
    target_link_libraries(otpclient-zxing PUBLIC PkgConfig::ZXING)

    add_subdirectory(src/gui)
    otpclient_apply_target_settings(${PROJECT_NAME})
    target_link_libraries(${PROJECT_NAME}
            PkgConfig::GTK4
            PkgConfig::ADWAITA
            PkgConfig::GDKPIXBUF
            otpclient-zxing
            PkgConfig::PROTOC
            PkgConfig::GSTREAMER
            ${PORTAL_LIBS}
            ZXCVBN::ZXCVBN
            ${COMMON_LIBS}
    )
    set_target_properties(${PROJECT_NAME} PROPERTIES OUTPUT_NAME "otpclient")

    install(TARGETS ${PROJECT_NAME} DESTINATION ${CMAKE_INSTALL_BINDIR})
    install(FILES data/com.github.paolostivanin.OTPClient.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
    install(FILES man/otpclient.1 DESTINATION ${CMAKE_INSTALL_MANDIR}/man1)

    set(GUI_UI_FILES
            src/gui/ui/window.ui
    )
    install(FILES ${GUI_UI_FILES} DESTINATION ${CMAKE_INSTALL_DATADIR}/otpclient)

    set(GUI_ICON_FILES
            data/icons/com.github.paolostivanin.OTPClient.svg
            data/icons/com.github.paolostivanin.OTPClient-symbolic.svg
            # Tray icon styles. Looked up by name by the tray host, which runs
            # outside the app, so they have to be in the shared theme.
            data/icons/com.github.paolostivanin.OTPClient-tray-dark.svg
            data/icons/com.github.paolostivanin.OTPClient-tray-light.svg
    )
    install(FILES ${GUI_ICON_FILES} DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)
endif ()

if(BUILD_CLI)
    add_subdirectory(src/cli)
    otpclient_apply_target_settings(${PROJECT_NAME}-cli)
    target_link_libraries(${PROJECT_NAME}-cli
            ZXCVBN::ZXCVBN
            ${COMMON_LIBS}
    )
    set_target_properties(${PROJECT_NAME}-cli PROPERTIES OUTPUT_NAME "otpclient-cli")

    install(TARGETS ${PROJECT_NAME}-cli DESTINATION ${CMAKE_INSTALL_BINDIR})
    install(FILES man/otpclient-cli.1 DESTINATION ${CMAKE_INSTALL_MANDIR}/man1)

    # Shell completions for otpclient-cli. Honour pkg-config's reported dir
    # when it lives under our install prefix; otherwise fall back to the
    # conventional relative location so DESTDIR/--prefix staging is respected
    # and we never write outside the requested install tree.
    pkg_get_variable(BASH_COMPLETION_DIR bash-completion completionsdir)
    set(_bash_completion_safe FALSE)
    if(BASH_COMPLETION_DIR AND IS_ABSOLUTE "${BASH_COMPLETION_DIR}")
        file(RELATIVE_PATH _bash_rel "${CMAKE_INSTALL_PREFIX}" "${BASH_COMPLETION_DIR}")
        if(NOT _bash_rel MATCHES "^\\.\\.")
            set(BASH_COMPLETION_DIR "${_bash_rel}")
            set(_bash_completion_safe TRUE)
        endif()
    elseif(BASH_COMPLETION_DIR)
        set(_bash_completion_safe TRUE)
    endif()
    if(NOT _bash_completion_safe)
        set(BASH_COMPLETION_DIR "${CMAKE_INSTALL_DATADIR}/bash-completion/completions")
    endif()
    install(FILES data/completions/otpclient-cli.bash
            DESTINATION ${BASH_COMPLETION_DIR}
            RENAME otpclient-cli)

    install(FILES data/completions/_otpclient-cli
            DESTINATION ${CMAKE_INSTALL_DATADIR}/zsh/site-functions)

    install(FILES data/completions/otpclient-cli.fish
            DESTINATION ${CMAKE_INSTALL_DATADIR}/fish/vendor_completions.d)
endif()

if(BUILD_SEARCH_PROVIDER)
    add_subdirectory(src/search-provider)
    otpclient_apply_target_settings(${PROJECT_NAME}-search-provider)
    target_link_libraries(${PROJECT_NAME}-search-provider
            PkgConfig::GIO
            PkgConfig::GLIB2
            ${COMMON_LIBS}
    )

    install(TARGETS ${PROJECT_NAME}-search-provider DESTINATION ${CMAKE_INSTALL_BINDIR})

    # GNOME Search Provider metadata. Its DesktopId names the GUI's desktop
    # file, which only a BUILD_GUI build installs; without it GNOME Shell's
    # Gio.DesktopAppInfo.new returns null and drops the provider anyway, so a
    # GUI-less build is better off not advertising it at all.
    if(BUILD_GUI)
        install(FILES data/gnome-shell/search-providers/com.github.paolostivanin.OTPClient.SearchProvider.ini DESTINATION ${CMAKE_INSTALL_DATADIR}/gnome-shell/search-providers)
    endif()

    # D-Bus Service activation files. These have to carry an absolute Exec:
    # dbus-daemon activates with execv and does no PATH search, so a bare
    # binary name fails with Spawn.ExecFailed on every session that is not
    # running dbus-broker with systemd to resolve it. Flatpak is unaffected
    # either way, build-export rewrites the Exec of exported service files.
    foreach(_dbus_service SearchProvider KRunner)
        configure_file(
                "data/dbus-1/services/com.github.paolostivanin.OTPClient.${_dbus_service}.service.in"
                "${CMAKE_CURRENT_BINARY_DIR}/data/dbus-1/services/com.github.paolostivanin.OTPClient.${_dbus_service}.service"
                @ONLY)
        install(FILES "${CMAKE_CURRENT_BINARY_DIR}/data/dbus-1/services/com.github.paolostivanin.OTPClient.${_dbus_service}.service"
                DESTINATION ${CMAKE_INSTALL_DATADIR}/dbus-1/services)
    endforeach()

    # KDE Plasma 6 KRunner Metadata
    install(FILES data/krunner/com.github.paolostivanin.OTPClient.KRunner.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/krunner/dbusplugins)
endif()

if(BUILD_TESTING)
    add_subdirectory(tests)
endif()

install(FILES data/com.github.paolostivanin.OTPClient.appdata.xml DESTINATION ${CMAKE_INSTALL_DATADIR}/metainfo)
install(FILES data/com.github.paolostivanin.OTPClient.gschema.xml DESTINATION ${CMAKE_INSTALL_DATADIR}/glib-2.0/schemas)

if(POST_INSTALL_CACHES)
    # Refresh the system caches only on a direct install. Under DESTDIR they
    # would cover only OTPClient's files and clash with the copies owned by
    # glib and hicolor-icon-theme, so packages run these tools from their own
    # post-install hooks instead (the same rule as Meson's gnome.post_install).
    # ${CMAKE_INSTALL_PREFIX} stays literal so `cmake --install --prefix` works.
    string(CONFIGURE [=[
        if(NOT "$ENV{DESTDIR}" STREQUAL "")
            message(STATUS "DESTDIR is set, not refreshing the GSettings schema and icon caches; the package's post-install step should do it")
        else()
            set(_otpclient_datadir "${CMAKE_INSTALL_PREFIX}/@CMAKE_INSTALL_DATADIR@")
            execute_process(COMMAND glib-compile-schemas "${_otpclient_datadir}/glib-2.0/schemas"
                    RESULT_VARIABLE _otpclient_rc)
            if(NOT _otpclient_rc EQUAL 0)
                message(WARNING "glib-compile-schemas failed (${_otpclient_rc}), run it by hand: glib-compile-schemas ${_otpclient_datadir}/glib-2.0/schemas")
            endif()
            if(@BUILD_GUI@)
                execute_process(COMMAND gtk4-update-icon-cache -t -f "${_otpclient_datadir}/icons/hicolor"
                        RESULT_VARIABLE _otpclient_rc)
                if(NOT _otpclient_rc EQUAL 0)
                    message(WARNING "gtk4-update-icon-cache failed (${_otpclient_rc}), run it by hand: gtk4-update-icon-cache -t -f ${_otpclient_datadir}/icons/hicolor")
                endif()
            endif()
        endif()
    ]=] _otpclient_post_install_code @ONLY)
    install(CODE "${_otpclient_post_install_code}")
endif()
