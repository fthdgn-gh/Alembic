cmake_minimum_required(VERSION 3.20)
project(Alembic VERSION 0.8.5 LANGUAGES C CXX)

option(ALEMBIC_BUILD_CLI "Build the alembic command-line tool" ON)
option(ALEMBIC_BUILD_TESTS "Build the unit tests" ON)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# zlib: the system's on a PC; the PS5 payload SDK and Windows have none, so
# the bundled zlib 1.3.1 (third_party/zlib, official release sources) is
# built there.
if(PS5 OR WIN32)
    set(ALEMBIC_BUNDLED_ZLIB_DEFAULT ON)
else()
    set(ALEMBIC_BUNDLED_ZLIB_DEFAULT OFF)
endif()
option(ALEMBIC_BUNDLED_ZLIB "Build the bundled zlib instead of using the system's" ${ALEMBIC_BUNDLED_ZLIB_DEFAULT})
if(ALEMBIC_BUNDLED_ZLIB)
    add_library(alembic_zlib STATIC
        third_party/zlib/adler32.c third_party/zlib/compress.c third_party/zlib/crc32.c
        third_party/zlib/deflate.c third_party/zlib/infback.c third_party/zlib/inffast.c
        third_party/zlib/inflate.c third_party/zlib/inftrees.c third_party/zlib/trees.c
        third_party/zlib/uncompr.c third_party/zlib/zutil.c)
    target_include_directories(alembic_zlib PUBLIC third_party/zlib)
    target_compile_options(alembic_zlib PRIVATE -O3)
    if(NOT WIN32)
        target_compile_definitions(alembic_zlib PRIVATE HAVE_UNISTD_H)
    endif()
    add_library(ZLIB::ZLIB ALIAS alembic_zlib)
else()
    find_package(ZLIB REQUIRED)
endif()
find_package(Threads REQUIRED)

# Windows: one self-contained .exe each (no libc++ or winpthread DLLs);
# UTF-8 paths are converted to UTF-16 for the Win32 calls (src/core/os_win32.cpp).
if(WIN32)
    add_compile_definitions(UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
    add_link_options(-static)
endif()

# The PS5 build forbids exceptions and RTTI, so the host build does too.
set(ALEMBIC_COMPILE_OPTIONS -fno-exceptions -fno-rtti -Wall -Wextra -Wpedantic)

# Mbed TLS 3.6.7 (Apache-2.0): TLS for FTPS and HTTPS WebDAV, configured by
# third_party/mbedtls/alembic_config.h (see UPSTREAM.md there).
file(GLOB ALEMBIC_MBEDTLS_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/third_party/mbedtls/library/*.c)
add_library(alembic_mbedtls STATIC ${ALEMBIC_MBEDTLS_SOURCES})
target_include_directories(alembic_mbedtls PUBLIC third_party/mbedtls/include PRIVATE third_party/mbedtls/library)
target_compile_definitions(alembic_mbedtls PUBLIC MBEDTLS_USER_CONFIG_FILE="${CMAKE_CURRENT_SOURCE_DIR}/third_party/mbedtls/alembic_config.h")
target_compile_options(alembic_mbedtls PRIVATE -O2)
target_link_libraries(alembic_mbedtls PUBLIC Threads::Threads)

# LZ4 1.10.0 (BSD-2-Clause), the version ampr_emu's runtime pins.
add_library(alembic_lz4 STATIC third_party/lz4/lz4.c third_party/lz4/lz4hc.c third_party/lz4/xxhash.c)
target_include_directories(alembic_lz4 PUBLIC third_party/lz4)
target_compile_options(alembic_lz4 PRIVATE -O3)

# Zstandard 1.5.7 (BSD-3-Clause), the libzstd ps5-dump-forge writes zstd packs
# with (third_party/zstd/UPSTREAM.md). Single-threaded and without assembly:
# neither changes the bytes it makes.
file(GLOB ALEMBIC_ZSTD_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/zstd/common/*.c
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/zstd/compress/*.c
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/zstd/decompress/*.c)
add_library(alembic_zstd STATIC ${ALEMBIC_ZSTD_SOURCES})
target_include_directories(alembic_zstd PUBLIC third_party/zstd)
target_compile_definitions(alembic_zstd PRIVATE XXH_NAMESPACE=ZSTD_ ZSTD_DISABLE_ASM ZSTD_LEGACY_SUPPORT=0)
target_compile_options(alembic_zstd PRIVATE -O3)

# SQLite 3.54.1 (public domain, third_party/sqlite/UPSTREAM.md): the console's
# application databases, for the experiments build only.
add_library(alembic_sqlite STATIC third_party/sqlite/sqlite3.c)
target_include_directories(alembic_sqlite PUBLIC third_party/sqlite)
target_compile_definitions(alembic_sqlite PRIVATE SQLITE_THREADSAFE=1 SQLITE_OMIT_LOAD_EXTENSION SQLITE_DQS=0)
target_compile_options(alembic_sqlite PRIVATE -O2 -w)
target_link_libraries(alembic_sqlite PUBLIC Threads::Threads)

# The console-tested LZ4 pack profiles in profiles/lz4/, built into the binary.
set(ALEMBIC_PROFILE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/profiles/lz4)
file(GLOB ALEMBIC_PROFILE_FILES CONFIGURE_DEPENDS ${ALEMBIC_PROFILE_DIR}/*.toml)
set(ALEMBIC_PROFILE_SOURCE ${CMAKE_CURRENT_BINARY_DIR}/lz4_profiles_data.cpp)
# Copied files can be older than the generated source, so a changed file list
# must regenerate it too.
set(ALEMBIC_PROFILE_LIST ${CMAKE_CURRENT_BINARY_DIR}/lz4_profiles.list)
string(REPLACE ";" "\n" ALEMBIC_PROFILE_LIST_TEXT "${ALEMBIC_PROFILE_FILES}")
file(CONFIGURE OUTPUT ${ALEMBIC_PROFILE_LIST} CONTENT "${ALEMBIC_PROFILE_LIST_TEXT}\n")
add_custom_command(
    OUTPUT ${ALEMBIC_PROFILE_SOURCE}
    COMMAND ${CMAKE_COMMAND} -DINPUT_DIR=${ALEMBIC_PROFILE_DIR} -DOUTPUT=${ALEMBIC_PROFILE_SOURCE}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_files.cmake
    DEPENDS ${ALEMBIC_PROFILE_FILES} ${ALEMBIC_PROFILE_LIST} ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_files.cmake
    COMMENT "Embedding LZ4 pack profiles"
    VERBATIM)

add_library(alembic_core STATIC
    ${ALEMBIC_PROFILE_SOURCE}
    src/core/ampr.cpp
    src/core/ampr_emu.cpp
    src/core/fself.cpp
    src/core/convert.cpp
    src/core/crypto.cpp
    src/core/dds.cpp
    src/core/exfat_image.cpp
    src/core/exfat_reader.cpp
    src/core/ffpfsc.cpp
    src/core/fpkg.cpp
    src/core/fpkg_inner.cpp
    src/core/io.cpp
    src/core/io_win32.cpp
    src/core/resume.cpp
    src/core/json.cpp
    src/core/kraken.cpp
    src/core/kraken_encode.cpp
    src/core/lz4pack_build.cpp
    src/core/lz4pack_format.cpp
    src/core/lz4pack_profile.cpp
    src/core/lz4pack_read.cpp
    src/core/pfsc.cpp
    src/core/png.cpp
    src/core/self_extract.cpp
    src/core/rsa.cpp
    src/core/sfo.cpp
    src/core/sha256.cpp
    src/core/toml.cpp
    src/core/tree.cpp
    src/core/game_update.cpp
    src/core/ufs2.cpp
    src/core/ufs2_image.cpp
    src/core/pfs_image.cpp
    src/core/fpkg_inner_build.cpp
    src/core/fpkg_media.cpp
    src/core/fpkg_naps_build.cpp
    src/core/fpkg_outer_build.cpp
    src/core/fpkg_keys.cpp
    src/core/fpkg_playgo_build.cpp
    src/core/fpkg_ps4_build.cpp
    src/core/fpkg_ps4_keys.cpp
    src/core/fpkg_ps4_pfs.cpp
    src/core/fpkg_cnt_build.cpp
    src/core/fpkg_package_build.cpp
    src/core/fpkg_stream.cpp
    src/core/fpkg_install.cpp
    src/core/unicode.cpp
    src/core/zstdpack_build.cpp
    src/core/zstdpack_format.cpp
    src/core/zstdpack_read.cpp
)
target_include_directories(alembic_core
    PUBLIC src/core/include
    PRIVATE src/core
)
target_compile_options(alembic_core PRIVATE ${ALEMBIC_COMPILE_OPTIONS})
# libzstd is public: the zstd pack tests look at frames with it directly (linking
# it again there put it twice on the link line, which Apple's linker warns about).
target_link_libraries(alembic_core PUBLIC ZLIB::ZLIB Threads::Threads alembic_zstd PRIVATE alembic_lz4)
if(WIN32)
    target_link_libraries(alembic_core PUBLIC shell32)
endif()
# On the console every file the engine makes is executable (io.cpp): a game's
# eboot.bin and modules without the execute bit fail to start (EACCES).
if(PS5)
    target_compile_definitions(alembic_core PRIVATE ALEMBIC_PS5=1)
endif()

if(ALEMBIC_BUILD_CLI)
    add_executable(alembic src/cli/main.cpp)
    target_compile_options(alembic PRIVATE ${ALEMBIC_COMPILE_OPTIONS})
    target_link_libraries(alembic PRIVATE alembic_core)
endif()

# The engine: job queue + HTTP API + web page. alembic.elf on the PS5 (a
# payload), alembic-engine on a PC for testing.
option(ALEMBIC_BUILD_ENGINE "Build the conversion engine" ON)
if(ALEMBIC_BUILD_ENGINE)
    # The web page (src/engine/web): Preact and TypeScript, bundled by esbuild
    # into one HTML file (build.mjs, which runs npm ci when needed).
    find_program(ALEMBIC_NODE node)
    find_program(ALEMBIC_NPM npm)
    if(NOT ALEMBIC_NODE OR NOT ALEMBIC_NPM)
        message(FATAL_ERROR "The engine's web page is built with Node.js 20 or later and npm: install them "
                            "(https://nodejs.org), or configure with -DALEMBIC_BUILD_ENGINE=OFF")
    endif()
    set(ALEMBIC_WEB_DIR ${CMAKE_CURRENT_SOURCE_DIR}/src/engine/web)
    set(ALEMBIC_WEB_PAGE ${CMAKE_CURRENT_BINARY_DIR}/web/index.html)
    file(GLOB_RECURSE ALEMBIC_WEB_FILES CONFIGURE_DEPENDS ${ALEMBIC_WEB_DIR}/src/*)
    add_custom_command(
        OUTPUT ${ALEMBIC_WEB_PAGE}
        COMMAND ${ALEMBIC_NODE} ${ALEMBIC_WEB_DIR}/build.mjs --out ${ALEMBIC_WEB_PAGE}
        DEPENDS ${ALEMBIC_WEB_FILES} ${ALEMBIC_WEB_DIR}/index.html ${ALEMBIC_WEB_DIR}/build.mjs
                ${ALEMBIC_WEB_DIR}/package.json ${ALEMBIC_WEB_DIR}/package-lock.json
        WORKING_DIRECTORY ${ALEMBIC_WEB_DIR}
        COMMENT "Building the engine web page"
        VERBATIM)
    set(ALEMBIC_WEB_SOURCE ${CMAKE_CURRENT_BINARY_DIR}/engine_index_html.cpp)
    add_custom_command(
        OUTPUT ${ALEMBIC_WEB_SOURCE}
        COMMAND ${CMAKE_COMMAND} -DINPUT=${ALEMBIC_WEB_PAGE}
                -DOUTPUT=${ALEMBIC_WEB_SOURCE} -DSYMBOL=kIndexHtml -DNAMESPACE=alembic::engine
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_text.cmake
        DEPENDS ${ALEMBIC_WEB_PAGE} ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_text.cmake
        COMMENT "Embedding the engine web page"
        VERBATIM)
    # One file per language (i18n.<code>.json) and the message patterns
    # (i18n.messages.json); a new language file is picked up by itself.
    file(GLOB ALEMBIC_I18N_FILES CONFIGURE_DEPENDS ${ALEMBIC_WEB_DIR}/i18n.*.json)
    set(ALEMBIC_I18N_SOURCE ${CMAKE_CURRENT_BINARY_DIR}/engine_i18n.cpp)
    add_custom_command(
        OUTPUT ${ALEMBIC_I18N_SOURCE}
        COMMAND ${CMAKE_COMMAND} -DDIR=${ALEMBIC_WEB_DIR}
                -DOUTPUT=${ALEMBIC_I18N_SOURCE} -DNAMESPACE=alembic::engine
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_i18n.cmake
        DEPENDS ${ALEMBIC_I18N_FILES} ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_i18n.cmake
        COMMENT "Embedding the page translations"
        VERBATIM)
    set(ALEMBIC_ICON_SOURCE ${CMAKE_CURRENT_BINARY_DIR}/engine_icon_svg.cpp)
    add_custom_command(
        OUTPUT ${ALEMBIC_ICON_SOURCE}
        COMMAND ${CMAKE_COMMAND} -DINPUT=${CMAKE_CURRENT_SOURCE_DIR}/assets/icon/alembic.svg
                -DOUTPUT=${ALEMBIC_ICON_SOURCE} -DSYMBOL=kIconSvg -DNAMESPACE=alembic::engine
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_text.cmake
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/assets/icon/alembic.svg ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_text.cmake
        COMMENT "Embedding the icon"
        VERBATIM)
    set(ALEMBIC_ICON0_SOURCE ${CMAKE_CURRENT_BINARY_DIR}/engine_icon0_png.cpp)
    add_custom_command(
        OUTPUT ${ALEMBIC_ICON0_SOURCE}
        COMMAND ${CMAKE_COMMAND} -DINPUT=${CMAKE_CURRENT_SOURCE_DIR}/assets/icon/icon0.png
                -DOUTPUT=${ALEMBIC_ICON0_SOURCE} -DSYMBOL=kIcon0Png -DNAMESPACE=alembic::engine
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_text.cmake
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/assets/icon/icon0.png ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_text.cmake
        COMMENT "Embedding the home-screen icon"
        VERBATIM)
    set(ALEMBIC_NOTIFY_ICON_SOURCE ${CMAKE_CURRENT_BINARY_DIR}/engine_notify_icon_png.cpp)
    add_custom_command(
        OUTPUT ${ALEMBIC_NOTIFY_ICON_SOURCE}
        COMMAND ${CMAKE_COMMAND} -DINPUT=${CMAKE_CURRENT_SOURCE_DIR}/assets/icon/notify_icon.png
                -DOUTPUT=${ALEMBIC_NOTIFY_ICON_SOURCE} -DSYMBOL=kNotifyIconPng -DNAMESPACE=alembic::engine
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_text.cmake
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/assets/icon/notify_icon.png ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_text.cmake
        COMMENT "Embedding the notification icon"
        VERBATIM)
    if(PS5)
        set(ALEMBIC_ENGINE_PLATFORM src/engine/platform_ps5.cpp src/engine/https_ps5.cpp src/engine/selfdump_ps5.cpp)
    else()
        set(ALEMBIC_ENGINE_PLATFORM src/engine/platform_host.cpp)
    endif()
    add_library(alembic_engine_lib STATIC
        src/engine/deps.cpp
        src/engine/fs_ops.cpp
        src/engine/ftp.cpp
        src/engine/game_meta.cpp
        src/engine/games.cpp
        src/engine/job_steps.cpp
        src/engine/http.cpp
        src/engine/images.cpp
        src/engine/jobs.cpp
        src/engine/json_value.cpp
        src/engine/keys.cpp
        src/engine/l10n.cpp
        src/engine/name_formats.cpp
        src/engine/net.cpp
        src/engine/netcrypto.cpp
        src/engine/netfs.cpp
        src/engine/nfs.cpp
        src/engine/pairing.cpp
        src/engine/peer_fs.cpp
        src/engine/peers.cpp
        src/engine/places.cpp
        src/engine/probe.cpp
        src/engine/remote.cpp
        src/engine/runner.cpp
        src/engine/smb.cpp
        src/engine/smp.cpp
        src/engine/snapshot.cpp
        src/engine/text_file.cpp
        src/engine/update.cpp
        src/engine/pkg_sources.cpp
        src/engine/streamed_package.cpp
        src/engine/served_packages.cpp
        src/engine/tls.cpp
        src/engine/webdav.cpp
        ${ALEMBIC_ENGINE_PLATFORM}
    )
    # Experiments that write the console's system files and databases
    # (src/engine/experiment.hpp): never in release builds.
    option(ALEMBIC_EXPERIMENTS "Build the engine's experiment endpoints (dev payloads only)" OFF)
    if(ALEMBIC_EXPERIMENTS)
        target_sources(alembic_engine_lib PRIVATE src/engine/experiment.cpp)
        target_compile_definitions(alembic_engine_lib PUBLIC ALEMBIC_EXPERIMENTS=1)
        target_link_libraries(alembic_engine_lib PRIVATE alembic_sqlite)
    endif()
    target_include_directories(alembic_engine_lib PUBLIC src/engine)
    target_compile_options(alembic_engine_lib PRIVATE ${ALEMBIC_COMPILE_OPTIONS})
    target_link_libraries(alembic_engine_lib PUBLIC alembic_core PRIVATE alembic_mbedtls)
    if(WIN32)
        target_link_libraries(alembic_engine_lib PUBLIC ws2_32 iphlpapi bcrypt shell32 ole32) # shell32/ole32: the Downloads known folder
    endif()
    if(PS5)
        target_link_libraries(alembic_engine_lib PUBLIC SceRandom) # platform::secure_random
    endif()
    add_executable(alembic_engine src/engine/main.cpp ${ALEMBIC_WEB_SOURCE} ${ALEMBIC_I18N_SOURCE} ${ALEMBIC_ICON_SOURCE} ${ALEMBIC_ICON0_SOURCE} ${ALEMBIC_NOTIFY_ICON_SOURCE})
    target_compile_options(alembic_engine PRIVATE ${ALEMBIC_COMPILE_OPTIONS})
    # The version the engine reports and writes into its payload marker
    # (update.hpp); tests of the updater build one that says it is newer.
    # (-DALEMBIC_ENGINE_VERSION=X; not cached by default, so a version bump
    # always reaches existing build folders).
    if(NOT ALEMBIC_ENGINE_VERSION)
        set(ALEMBIC_ENGINE_VERSION "${PROJECT_VERSION}")
    endif()
    target_compile_definitions(alembic_engine PRIVATE ALEMBIC_VERSION="${ALEMBIC_ENGINE_VERSION}")
    target_link_libraries(alembic_engine PRIVATE alembic_engine_lib)
    if(PS5)
        set_target_properties(alembic_engine PROPERTIES OUTPUT_NAME alembic.elf)
        target_link_libraries(alembic_engine PRIVATE SceNotification SceSystemService SceUserService SceAppInstUtil SceNet SceSsl SceHttp)
    else()
        set_target_properties(alembic_engine PROPERTIES OUTPUT_NAME alembic-engine)
    endif()
endif()

if(ALEMBIC_BUILD_TESTS)
    enable_testing()
    add_executable(alembic_tests
        tests/test_main.cpp
        tests/test_ampr.cpp
        tests/test_ampr_emu.cpp
        tests/test_images.cpp
        tests/test_fself.cpp
        tests/test_convert.cpp
        tests/test_game_update.cpp
        tests/test_crypto.cpp
        tests/test_dds.cpp
        tests/test_self_extract.cpp
        tests/test_exfat.cpp
        tests/test_ffpfsc.cpp
        tests/test_fpkg_build.cpp
        tests/test_json.cpp
        tests/test_kraken.cpp
        tests/test_lz4pack.cpp
        tests/test_mounts.cpp
        tests/test_pfs.cpp
        tests/test_pfsc.cpp
        tests/test_ps4.cpp
        tests/test_resume.cpp
        tests/test_sha256.cpp
        tests/test_toml.cpp
        tests/test_unicode.cpp
        tests/test_zstdpack.cpp
    )
    target_compile_options(alembic_tests PRIVATE ${ALEMBIC_COMPILE_OPTIONS})
    # Tests that need reference files from .refs/ skip themselves when absent.
    target_compile_definitions(alembic_tests PRIVATE ALEMBIC_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
    if(ALEMBIC_BUILD_ENGINE)
        target_sources(alembic_tests PRIVATE tests/test_engine.cpp tests/test_games.cpp tests/test_netfs.cpp)
        target_link_libraries(alembic_tests PRIVATE alembic_engine_lib) # includes alembic_core
    else()
        target_link_libraries(alembic_tests PRIVATE alembic_core)
    endif()
    # The zstd pack tests use libzstd and zlib directly: both come with alembic_core.
    add_test(NAME alembic_tests COMMAND alembic_tests)
endif()
