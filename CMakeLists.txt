cmake_minimum_required(VERSION 3.20)
project(arbiter VERSION 1.0.0 LANGUAGES CXX)

# CMake's project(... VERSION x.y.z) only accepts numeric semver, so the
# prerelease suffix (-beta2, -rc1, …) lives in its own variable and is
# concatenated for the display string surfaced through INDEX_VERSION.
# Leave empty (or unset) for a final release.
set(ARBITER_VERSION_SUFFIX "")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# --- Default build type ---
# Single-config generators (make, ninja) silently emit -O0 when
# CMAKE_BUILD_TYPE is unset, which we discovered costs ~20-30% on every
# hot path (TLS, JSON parse, HTML strip, markdown render).  Default to
# Release so fresh clones get optimized binaries; developers can still
# override with -DCMAKE_BUILD_TYPE=Debug or -DCMAKE_BUILD_TYPE=RelWithDebInfo.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS
        "Debug" "Release" "RelWithDebInfo" "MinSizeRel")
endif()

# --- Link-time optimization ---
# LTO is a clean win for a mostly-single-binary project; probe availability
# first since some older toolchains can't do it, and skip when sanitizers
# are enabled (they don't compose cleanly with LTO).
include(CheckIPOSupported)
check_ipo_supported(RESULT HAVE_IPO OUTPUT IPO_ERROR)

# --- Platform detection ---
if(APPLE)
    add_compile_definitions(ARBITER_MACOS)
elseif(UNIX)
    add_compile_definitions(ARBITER_LINUX)
endif()

# --- Sanitizer options (debug builds) ---
option(ARBITER_ASAN "Enable AddressSanitizer" OFF)
option(ARBITER_TSAN "Enable ThreadSanitizer" OFF)
if(ARBITER_ASAN AND ARBITER_TSAN)
    message(FATAL_ERROR "ASAN and TSAN cannot be enabled simultaneously")
endif()
if(ARBITER_ASAN)
    add_compile_options(-fsanitize=address -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address)
endif()
if(ARBITER_TSAN)
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
    add_link_options(-fsanitize=thread)
endif()

# --- OpenTUI (required) ---
include(${CMAKE_SOURCE_DIR}/cmake/BuildOpenTUI.cmake)

# --- Find system deps ---
find_package(Threads REQUIRED)

include(${CMAKE_SOURCE_DIR}/cmake/HomebrewHints.cmake)

# OpenSSL / LibreSSL for TLS (1.1+ required; deprecated init APIs removed).
# Release builds on macOS pass -DOPENSSL_USE_STATIC_LIBS=TRUE so the
# shipped binary does not depend on Homebrew's libssl/libcrypto dylibs
# (see .github/workflows/release.yml).
find_package(OpenSSL 1.1)
if(NOT OpenSSL_FOUND)
    if(APPLE)
        message(FATAL_ERROR
            "OpenSSL not found.\n"
            "  brew install openssl@3\n"
            "  cmake -B build -DOPENSSL_ROOT_DIR=\"$(brew --prefix openssl@3)\" ...")
    else()
        message(FATAL_ERROR
            "OpenSSL not found. On Debian/Ubuntu: sudo apt install libssl-dev")
    endif()
endif()

# Static OpenSSL pulls zlib; dynamic Homebrew OpenSSL already carries that
# dependency via its dylib, so only add it when linking the .a archives.
if(OPENSSL_USE_STATIC_LIBS)
    find_package(ZLIB REQUIRED)
endif()

# libcurl for safe HTTP fetching (no shell injection via popen).
# Prefer the platform curl (macOS system libcurl / distro libcurl) so
# release binaries stay portable; do not auto-select Homebrew curl.
find_package(CURL REQUIRED)

# On modern macOS, /usr/lib/libcurl*.dylib may live only in the dyld
# shared cache. FindCURL can then create CURL::libcurl without
# IMPORTED_LOCATION (EXISTS fails on the cache stub), which breaks
# generate for the Release config. Repair with an on-disk SDK .tbd.
if(TARGET CURL::libcurl)
    get_target_property(_arbiter_curl_loc CURL::libcurl IMPORTED_LOCATION)
    get_target_property(_arbiter_curl_loc_rel CURL::libcurl IMPORTED_LOCATION_RELEASE)
    if(NOT _arbiter_curl_loc AND NOT _arbiter_curl_loc_rel)
        set(_arbiter_curl_path "")
        if(CURL_LIBRARY AND EXISTS "${CURL_LIBRARY}")
            set(_arbiter_curl_path "${CURL_LIBRARY}")
        elseif(APPLE)
            execute_process(
                COMMAND xcrun --sdk macosx --show-sdk-path
                OUTPUT_VARIABLE _arbiter_macos_sdk
                OUTPUT_STRIP_TRAILING_WHITESPACE
                ERROR_QUIET
            )
            if(_arbiter_macos_sdk AND EXISTS "${_arbiter_macos_sdk}/usr/lib/libcurl.tbd")
                set(_arbiter_curl_path "${_arbiter_macos_sdk}/usr/lib/libcurl.tbd")
            endif()
        endif()
        if(_arbiter_curl_path)
            set_target_properties(CURL::libcurl PROPERTIES
                IMPORTED_LOCATION "${_arbiter_curl_path}"
                IMPORTED_LOCATION_RELEASE "${_arbiter_curl_path}"
            )
            message(STATUS "CURL::libcurl: set IMPORTED_LOCATION=${_arbiter_curl_path}")
        else()
            message(FATAL_ERROR
                "CURL::libcurl has no IMPORTED_LOCATION.\n"
                "  On macOS pass -DCURL_LIBRARY=\"$(xcrun --sdk macosx --show-sdk-path)/usr/lib/libcurl.tbd\"")
        endif()
    endif()
endif()

# SQLite3 for the tenant + usage-accounting store backing `arbiter --api`.
# Ships in the macOS SDK; on Linux the `libsqlite3-dev` package provides it.
find_package(SQLite3 REQUIRED)

# CMake's FindSQLite3 module canonicalised the imported-target name from
# `SQLite::SQLite3` to `SQLite3::SQLite3` in CMake 4.3.  Older CMake
# versions (notably Ubuntu 22.04's apt CMake 3.22, which we use in CI)
# only expose the `SQLite::` form.  Alias the new name to the old when
# only the old exists so the rest of the CMake graph can use the
# canonical `SQLite3::SQLite3` everywhere.
if(NOT TARGET SQLite3::SQLite3 AND TARGET SQLite::SQLite3)
    add_library(SQLite3::SQLite3 ALIAS SQLite::SQLite3)
endif()

include(${CMAKE_SOURCE_DIR}/cmake/FetchOnnxEmbed.cmake)
if(ARBITER_HAS_ONNXRUNTIME)
    set(ARBITER_EMBED_ONNX_SOURCE src/embed_onnx.cpp)
else()
    set(ARBITER_EMBED_ONNX_SOURCE src/embed_onnx_stub.cpp)
endif()

# --- Source files ---
set(ARBITER_SOURCES
    src/main.cpp
    src/cli_helpers.cpp
    src/repl/queues.cpp
    src/repl/prompt_attachments.cpp
    src/repl/layout.cpp
    src/repl/layout_snapshot.cpp
    src/repl/pane.cpp
    src/repl/pane_history.cpp
    src/repl/diff_proposals.cpp
    src/diff/apply.cpp
    src/repl/conversation_store.cpp
    src/repl/conversation_titling.cpp
    src/repl/transcript_replay.cpp
    src/repl/transcript_replay_predicates.cpp
    src/repl/session_internal.cpp
    src/repl/interactive.cpp
    src/repl/session_callbacks.cpp
    src/repl/slash_commands.cpp
    src/repl/pane_runtime.cpp
    src/repl/interactive_prompts.cpp
    src/repl/chords.cpp
    src/repl/conversations_ui.cpp
    src/repl/mouse_input.cpp
    src/repl/input_loop.cpp
    src/repl/remote_session.cpp
    src/remote/connect_config.cpp
    src/remote/api_client.cpp
    src/remote/sse_turn.cpp
    src/atomic_file.cpp
    src/secret_file.cpp
    src/loop_manager.cpp
    src/title_generator.cpp
    src/cli.cpp
    src/starters.cpp
    src/theme.cpp
    src/styled_text.cpp
    src/render_policy.cpp
    src/stream_renderer.cpp
    src/tui/tui.cpp
    src/tui/spinner.cpp
    src/tui/tui_design.cpp
    src/tui/style_resolver.cpp
    src/tui/block_parser.cpp
    src/tui/ansi_util.cpp
    src/tui/stream_filter.cpp
    src/tui/tty_guard.cpp
    src/tui/confirm_read.cpp
    src/api_client.cpp
    src/agent.cpp
    src/model_catalog.cpp
    src/model_context.cpp
    src/context_compaction.cpp
    src/constitution.cpp
    src/orchestrator.cpp
    src/intent.cpp
    src/decision.cpp
    src/intent_route.cpp
    src/embed_route.cpp
    ${ARBITER_EMBED_ONNX_SOURCE}
    src/reconcile.cpp
    src/core/agent_spec.cpp
    src/core/tool_registry.cpp
    src/core/builtin_tools.cpp
    src/core/jit_synthesizer.cpp
    src/core/runtime.cpp
    src/core/cli_runner.cpp
    src/advisor_gate.cpp
    src/advisor.cpp
    src/presence.cpp
    src/api/auth.cpp
    src/api/event_logger.cpp
    src/api/http_request.cpp
    src/api/http_response.cpp
    src/api/http_transport.cpp
    src/api/http_util.cpp
    src/api/in_flight.cpp
    src/api/request_id.cpp
    src/api/sse_stream.cpp
    src/api_server.cpp
    src/sandbox.cpp
    src/ssrf_guard.cpp
    src/idempotency_cache.cpp
    src/metrics.cpp
    src/circuit_breaker.cpp
    src/cors.cpp
    src/event_routing.cpp
    src/logger.cpp
    src/tenant_limiter.cpp
    src/tenant_store.cpp
    src/todo_resolve.cpp
    src/schedule_parser.cpp
    src/notification_bus.cpp
    src/request_event_bus.cpp
    src/scheduler.cpp
    src/scheduled_task_recovery.cpp
    src/json.cpp
    src/message_codec.cpp
    src/commands.cpp
    src/workspace_root.cpp
    src/workspace_map.cpp
    src/mcp/types.cpp
    src/mcp/subprocess.cpp
    src/mcp/client.cpp
    src/mcp/manager.cpp
    src/a2a/types.cpp
    src/a2a/server.cpp
    src/a2a/event_translator.cpp
    src/a2a/sse_reader.cpp
    src/a2a/http.cpp
    src/a2a/client.cpp
    src/a2a/manager.cpp
    src/markdown.cpp
    src/latex_math.cpp
    src/code_highlighter.cpp
)

# --- Starter agent definitions: embed agents/*.json into the binary -------
# `arbiter --init` and the first-run wizard ship the same starter agents
# users can edit on disk later.  The JSON files in agents/ are the single
# source of truth; this build step embeds them as raw-string literals so
# the binary is self-contained and the C++ side has no shadow definitions
# that could drift.  Header regenerates whenever any input JSON changes.
set(STARTERS_GENERATED_DIR "${CMAKE_BINARY_DIR}/generated")
set(STARTERS_GENERATED_HEADER "${STARTERS_GENERATED_DIR}/starters_data.h")
file(MAKE_DIRECTORY "${STARTERS_GENERATED_DIR}")
file(GLOB STARTER_JSON_INPUTS "${CMAKE_SOURCE_DIR}/agents/*.json")

add_custom_command(
    OUTPUT ${STARTERS_GENERATED_HEADER}
    COMMAND ${CMAKE_COMMAND}
        -DAGENTS_DIR=${CMAKE_SOURCE_DIR}/agents
        -DOUT_FILE=${STARTERS_GENERATED_HEADER}
        -P ${CMAKE_SOURCE_DIR}/cmake/embed_starters.cmake
    DEPENDS
        ${STARTER_JSON_INPUTS}
        ${CMAKE_SOURCE_DIR}/cmake/embed_starters.cmake
    COMMENT "Embedding agents/*.json into starters_data.h"
    VERBATIM
)

# Phony target so anything that needs the embedded header can depend on it.
add_custom_target(starters_data_header DEPENDS ${STARTERS_GENERATED_HEADER})

# --- Built-in TUI themes: embed themes/*.json into the binary ---------------
# Release tarballs and `curl | sh` installs ship a single binary without
# share/arbiter/themes.  Mirror the starters embed so `--init` and preset
# loading work without a filesystem theme tree.  themes/*.json remain the
# editable source of truth; ARBITER_THEMES_DIR still overlays for live edits.
set(THEMES_GENERATED_HEADER "${STARTERS_GENERATED_DIR}/themes_data.h")
file(GLOB THEME_JSON_INPUTS "${CMAKE_SOURCE_DIR}/themes/*.json")

add_custom_command(
    OUTPUT ${THEMES_GENERATED_HEADER}
    COMMAND ${CMAKE_COMMAND}
        -DTHEMES_DIR=${CMAKE_SOURCE_DIR}/themes
        -DOUT_FILE=${THEMES_GENERATED_HEADER}
        -P ${CMAKE_SOURCE_DIR}/cmake/embed_themes.cmake
    DEPENDS
        ${THEME_JSON_INPUTS}
        ${CMAKE_SOURCE_DIR}/cmake/embed_themes.cmake
    COMMENT "Embedding themes/*.json into themes_data.h"
    VERBATIM
)

add_custom_target(themes_data_header DEPENDS ${THEMES_GENERATED_HEADER})

# Targets that compile tui_design.cpp need the generated themes header.
function(arbiter_use_embedded_themes target)
    target_include_directories(${target} PRIVATE ${STARTERS_GENERATED_DIR})
    add_dependencies(${target} themes_data_header)
endfunction()

add_executable(arbiter ${ARBITER_SOURCES})
add_dependencies(arbiter starters_data_header)
arbiter_use_embedded_themes(arbiter)
target_include_directories(arbiter PRIVATE ${STARTERS_GENERATED_DIR})

# Surface the project version to C++ (sidebar version label, etc.).
# the bottom border.  Keep CMakeLists.txt's `project(... VERSION x.y.z)`
# and ARBITER_VERSION_SUFFIX in sync with your brew formula / release tags.
target_compile_definitions(arbiter PRIVATE
    INDEX_VERSION="${PROJECT_VERSION}${ARBITER_VERSION_SUFFIX}")

# Enable IPO/LTO on Release-ish configs when the toolchain supports it and
# no sanitizer is active.  Guarded here (not globally) so tests and dev
# builds don't pay the extra link cost.
if(HAVE_IPO AND NOT ARBITER_ASAN AND NOT ARBITER_TSAN)
    if(CMAKE_BUILD_TYPE STREQUAL "Release" OR
       CMAKE_BUILD_TYPE STREQUAL "RelWithDebInfo" OR
       CMAKE_BUILD_TYPE STREQUAL "MinSizeRel")
        set_target_properties(arbiter PROPERTIES INTERPROCEDURAL_OPTIMIZATION TRUE)
    endif()
endif()

target_include_directories(arbiter PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${OPENSSL_INCLUDE_DIR}
)

target_link_libraries(arbiter PRIVATE
    Threads::Threads
    OpenSSL::SSL
    OpenSSL::Crypto
    CURL::libcurl
    SQLite3::SQLite3
)
if(OPENSSL_USE_STATIC_LIBS)
    target_link_libraries(arbiter PRIVATE ZLIB::ZLIB)
endif()

target_sources(arbiter PRIVATE
    src/tui/opentui/engine.cpp
    src/tui/opentui/session.cpp
    src/tui/opentui/pane_scroll_view.cpp
    src/tui/opentui/diff_panel.cpp
    src/tui/opentui/ansi_scroll_append.cpp
    src/tui/opentui/span_scroll_append.cpp
    src/tui/opentui/pane_input_editor.cpp
    src/tui/clipboard.cpp
    src/tui/palette.cpp
    src/tui/sidebar.cpp
    src/tui/sidebar_format.cpp
    src/tui/history_sidebar.cpp
    src/tui/fleet.cpp
    src/tui/menu.cpp
    src/tui/opentui/sidebar_frame.cpp
    src/tui/opentui/history_sidebar_frame.cpp
    src/tui/opentui/fleet_frame.cpp
    src/tui/opentui/menu_frame.cpp
    src/tui/opentui/pane_frame.cpp
)
target_link_libraries(arbiter PRIVATE OpenTUI::core)
arbiter_link_onnxruntime(arbiter)

# OpenTUI and ONNX Runtime must sit next to the executable. The runtime
# path is only @loader_path (macOS) or $ORIGIN (Linux): no build-tree
# directories, and no trailing empty entry (an empty RUNPATH component
# makes glibc search the current working directory).
# BUILD_WITH_INSTALL_RPATH keeps the linker's automatic link-directory
# RPATH out of the binary, including the $ORIGIN-relative embed-fetch
# and opentui paths BUILD_RPATH_USE_ORIGIN used to bake in.
get_filename_component(ARBITER_OPENTUI_LIB_BASENAME
    "${ARBITER_OPENTUI_LIBRARY}" NAME)
add_custom_command(TARGET arbiter POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${ARBITER_OPENTUI_LIBRARY}"
        "$<TARGET_FILE_DIR:arbiter>/${ARBITER_OPENTUI_LIB_BASENAME}"
    COMMENT "Staging ${ARBITER_OPENTUI_LIB_BASENAME} next to arbiter"
    VERBATIM
)
arbiter_stage_onnxruntime(arbiter)

if(APPLE)
    target_link_libraries(arbiter PRIVATE
        "-framework CoreFoundation"
        "-framework CoreAudio"
        "-framework AudioToolbox"
    )
    target_link_options(arbiter PRIVATE "-Wl,-ld_classic")
    set_target_properties(arbiter PROPERTIES
        BUILD_WITH_INSTALL_RPATH TRUE
        INSTALL_RPATH "@loader_path"
        BUILD_RPATH "@loader_path"
        INSTALL_RPATH_USE_LINK_PATH FALSE
    )
elseif(UNIX)
    target_link_libraries(arbiter PRIVATE dl pthread)
    set_target_properties(arbiter PROPERTIES
        BUILD_WITH_INSTALL_RPATH TRUE
        INSTALL_RPATH "$ORIGIN"
        BUILD_RPATH "$ORIGIN"
        INSTALL_RPATH_USE_LINK_PATH FALSE
    )
endif()

# --- Install ---
# Payload lives in lib/arbiter. bin/arbiter is a symlink so $ORIGIN and
# @loader_path (the real binary's directory) find the shared libraries.
install(TARGETS arbiter RUNTIME DESTINATION lib/arbiter)
install(FILES "${ARBITER_OPENTUI_LIBRARY}" DESTINATION lib/arbiter)
if(ARBITER_HAS_ONNXRUNTIME)
    install(CODE "
        set(_prefix \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}\")
        execute_process(COMMAND \"${CMAKE_COMMAND}\"
            -DSRC=${ARBITER_ONNXRUNTIME_LIBDIR}
            -DDEST=\${_prefix}/lib/arbiter
            -P \"${CMAKE_SOURCE_DIR}/cmake/stage_onnxruntime.cmake\"
            COMMAND_ERROR_IS_FATAL ANY)
    ")
endif()
install(CODE "
    set(_prefix \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}\")
    set(_bindir \"\${_prefix}/bin\")
    file(MAKE_DIRECTORY \"\${_bindir}\")
    file(REMOVE \"\${_bindir}/arbiter\")
    file(CREATE_LINK \"../lib/arbiter/arbiter\" \"\${_bindir}/arbiter\" SYMBOLIC)
")
install(DIRECTORY agents/ DESTINATION share/arbiter/agents
        FILES_MATCHING PATTERN "*.json")
install(DIRECTORY themes/ DESTINATION share/arbiter/themes
        FILES_MATCHING PATTERN "*.json")

target_compile_definitions(arbiter PRIVATE
    ARBITER_THEMES_DIR="${CMAKE_SOURCE_DIR}/themes")

# Manual live check for the Luna logprob decision backend. Not a unit test:
# it calls OpenRouter only when OPENROUTER_API_KEY is set, and exits 2
# otherwise without inventing a distribution.
add_executable(arbiter-decision-smoke
    src/decision_smoke.cpp
    src/decision.cpp
    src/api_client.cpp
    src/circuit_breaker.cpp
    src/metrics.cpp
    src/json.cpp
    src/logger.cpp
)
target_include_directories(arbiter-decision-smoke PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${OPENSSL_INCLUDE_DIR}
)
target_link_libraries(arbiter-decision-smoke PRIVATE
    Threads::Threads
    OpenSSL::SSL
    OpenSSL::Crypto
    CURL::libcurl
)

# Local embedding router bench. Prints accuracy, Brier, ECE, and warm
# latency when the pinned model is present. Exits 0 without the model so
# an offline configure still builds and ctest stays green.
add_executable(arbiter-embed-bench
    src/embed_bench.cpp
    src/embed_route.cpp
    ${ARBITER_EMBED_ONNX_SOURCE}
    src/intent.cpp
    src/decision.cpp
    src/api_client.cpp
    src/circuit_breaker.cpp
    src/metrics.cpp
    src/json.cpp
    src/logger.cpp
)
target_include_directories(arbiter-embed-bench PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${OPENSSL_INCLUDE_DIR}
)
target_compile_definitions(arbiter-embed-bench PRIVATE
    ARBITER_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(arbiter-embed-bench PRIVATE
    Threads::Threads
    OpenSSL::SSL
    OpenSSL::Crypto
    CURL::libcurl
)
arbiter_link_onnxruntime(arbiter-embed-bench)

# --- Minimal v2 core static library -----------------------------------------
# Clean-break v2 runtime: native JSON tool calling, latency-first intent
# routing, capability-attenuated JIT agent synthesis, and reconcile ΔS waves.
# Zero dependency on legacy constitutions, advisor gates, presence, or Writ DSL.
add_library(arbiter_core STATIC
    src/core/agent_spec.cpp
    src/core/tool_registry.cpp
    src/core/builtin_tools.cpp
    src/core/jit_synthesizer.cpp
    src/core/runtime.cpp
    src/core/cli_runner.cpp
    src/api_client.cpp
    src/circuit_breaker.cpp
    src/metrics.cpp
    src/message_codec.cpp
    src/intent.cpp
    src/intent_route.cpp
    src/embed_route.cpp
    ${ARBITER_EMBED_ONNX_SOURCE}
    src/decision.cpp
    src/reconcile.cpp
    src/commands.cpp
    src/ssrf_guard.cpp
    src/workspace_root.cpp
    src/workspace_map.cpp
    src/json.cpp
    src/logger.cpp
)
target_include_directories(arbiter_core PUBLIC
    ${CMAKE_SOURCE_DIR}/include
    ${OPENSSL_INCLUDE_DIR}
)
target_link_libraries(arbiter_core PUBLIC
    Threads::Threads
    OpenSSL::SSL
    OpenSSL::Crypto
    CURL::libcurl
)
if(OPENSSL_USE_STATIC_LIBS)
    target_link_libraries(arbiter_core PUBLIC ZLIB::ZLIB)
endif()
arbiter_link_onnxruntime(arbiter_core)

# --- Tests ---
# PTY-based integration tests that drive the real `arbiter` binary through
# a pseudo-terminal.  Enabled by default; disable with -DINDEX_BUILD_TESTS=OFF
# if you're cross-compiling or just don't want the extra target.
option(INDEX_BUILD_TESTS "Build PTY integration tests" ON)
if(INDEX_BUILD_TESTS)
    enable_testing()

    # Tracks project(arbiter VERSION ...), including a suffix when one is set.
    add_test(NAME arbiter_version COMMAND arbiter --version)
    set_tests_properties(arbiter_version PROPERTIES
        PASS_REGULAR_EXPRESSION "^arbiter ${PROJECT_VERSION}")
    add_test(NAME arbiter_version_short COMMAND arbiter -V)
    set_tests_properties(arbiter_version_short PROPERTIES
        PASS_REGULAR_EXPRESSION "^arbiter ${PROJECT_VERSION}")

    add_executable(line_editor_tests
        tests/pty_harness.cpp
        tests/test_line_editor.cpp
    )
    target_include_directories(line_editor_tests PRIVATE
        ${CMAKE_SOURCE_DIR}/tests
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    # Absolute path so tests find the binary regardless of CWD when ctest runs.
    target_compile_definitions(line_editor_tests PRIVATE
        INDEX_TEST_BINARY="$<TARGET_FILE:arbiter>"
    )
    # forkpty() lives in libutil on Linux; Darwin has it in libSystem so no
    # link flag needed, but target_link_libraries for libutil is a no-op
    # there — safe either way.
    if(UNIX AND NOT APPLE)
        target_link_libraries(line_editor_tests PRIVATE util)
    endif()

    add_test(NAME line_editor COMMAND line_editor_tests)
    # The tests spawn arbiter; they'll fail fast if the binary isn't built yet.
    add_dependencies(line_editor_tests arbiter)

    add_executable(sidebar_tui_tests
        tests/pty_harness.cpp
        tests/test_sidebar_tui.cpp
    )
    target_include_directories(sidebar_tui_tests PRIVATE
        ${CMAKE_SOURCE_DIR}/tests
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    target_compile_definitions(sidebar_tui_tests PRIVATE
        INDEX_TEST_BINARY="$<TARGET_FILE:arbiter>"
    )
    if(UNIX AND NOT APPLE)
        target_link_libraries(sidebar_tui_tests PRIVATE util)
    endif()
    add_test(NAME sidebar_tui COMMAND sidebar_tui_tests)

    add_executable(transcript_replay_tui_tests
        tests/pty_harness.cpp
        tests/test_transcript_replay_tui.cpp
    )
    target_include_directories(transcript_replay_tui_tests PRIVATE
        ${CMAKE_SOURCE_DIR}/tests
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    target_compile_definitions(transcript_replay_tui_tests PRIVATE
        INDEX_TEST_BINARY="$<TARGET_FILE:arbiter>"
    )
    if(UNIX AND NOT APPLE)
        target_link_libraries(transcript_replay_tui_tests PRIVATE util)
    endif()
    add_test(NAME transcript_replay_tui COMMAND transcript_replay_tui_tests)
    add_dependencies(transcript_replay_tui_tests arbiter)
    add_dependencies(sidebar_tui_tests arbiter)

    add_executable(chat_command_tui_tests
        tests/pty_harness.cpp
        tests/test_chat_command_tui.cpp
    )
    target_include_directories(chat_command_tui_tests PRIVATE
        ${CMAKE_SOURCE_DIR}/tests
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    target_compile_definitions(chat_command_tui_tests PRIVATE
        INDEX_TEST_BINARY="$<TARGET_FILE:arbiter>"
    )
    if(UNIX AND NOT APPLE)
        target_link_libraries(chat_command_tui_tests PRIVATE util)
    endif()
    add_test(NAME chat_command_tui COMMAND chat_command_tui_tests)
    add_dependencies(chat_command_tui_tests arbiter)

    add_executable(tui_log_bleed_tests
        tests/pty_harness.cpp
        tests/test_tui_log_bleed.cpp
    )
    target_include_directories(tui_log_bleed_tests PRIVATE
        ${CMAKE_SOURCE_DIR}/tests
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    target_compile_definitions(tui_log_bleed_tests PRIVATE
        INDEX_TEST_BINARY="$<TARGET_FILE:arbiter>"
    )
    if(UNIX AND NOT APPLE)
        target_link_libraries(tui_log_bleed_tests PRIVATE util)
    endif()
    add_test(NAME tui_log_bleed COMMAND tui_log_bleed_tests)
    add_dependencies(tui_log_bleed_tests arbiter)

    # PTY integration tests drive the full arbiter binary (links prebuilt
    # OpenTUI).  Label them so TSan CI can exclude the set — TSan + an
    # unsanitized OpenTUI .so is timing-flaky and outside what unit TSan
    # covers.  ASan CI still runs the full suite including these.
    set_tests_properties(
        line_editor sidebar_tui transcript_replay_tui chat_command_tui
        tui_log_bleed
        PROPERTIES LABELS "pty")

    # --- Unit tests for security-critical command functions ---
    add_executable(unit_commands
        tests/test_commands.cpp
        src/commands.cpp
        src/workspace_root.cpp
        src/workspace_map.cpp
        src/ssrf_guard.cpp
        src/styled_text.cpp
        src/theme.cpp
        src/tui/tui_design.cpp
        src/json.cpp
    )
    target_include_directories(unit_commands PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    target_compile_definitions(unit_commands PRIVATE
        ARBITER_THEMES_DIR="${CMAKE_SOURCE_DIR}/themes")
    target_link_libraries(unit_commands PRIVATE
        CURL::libcurl
        OpenSSL::SSL
        OpenSSL::Crypto
    )
    add_test(NAME unit_commands COMMAND unit_commands)

    # --- Unit tests for TUI prompt image-drop /attach helpers ---
    add_executable(unit_prompt_attachments
        tests/test_prompt_attachments.cpp
        src/repl/prompt_attachments.cpp
        src/commands.cpp
        src/workspace_root.cpp
        src/workspace_map.cpp
        src/ssrf_guard.cpp
        src/styled_text.cpp
        src/theme.cpp
        src/tui/tui_design.cpp
        src/json.cpp
    )
    target_include_directories(unit_prompt_attachments PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    target_compile_definitions(unit_prompt_attachments PRIVATE
        ARBITER_THEMES_DIR="${CMAKE_SOURCE_DIR}/themes")
    target_link_libraries(unit_prompt_attachments PRIVATE
        CURL::libcurl
        OpenSSL::SSL
        OpenSSL::Crypto
    )
    add_test(NAME unit_prompt_attachments COMMAND unit_prompt_attachments)

    # --- Unit tests for API client parsing logic ---
    # Links the real ApiClient + json so the new vision-related tests exercise
    # the actual build_body_* static methods (rather than mirroring the logic
    # like parse_host has to, since it's file-static in api_client.cpp).
    add_executable(unit_api_client
        tests/test_api_client.cpp
        src/api_client.cpp
        src/circuit_breaker.cpp
        src/metrics.cpp
        src/json.cpp
    )
    target_include_directories(unit_api_client PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    target_link_libraries(unit_api_client PRIVATE
        OpenSSL::SSL
        OpenSSL::Crypto
        CURL::libcurl
    )
    add_test(NAME unit_api_client COMMAND unit_api_client)

    # Concurrency regression test for issue #48 — its own binary so the
    # provider registry initializes against this test's loopback OLLAMA_HOST
    # rather than a default already pinned by unit_api_client.
    add_executable(unit_api_client_pool
        tests/test_api_client_pool.cpp
        src/api_client.cpp
        src/circuit_breaker.cpp
        src/metrics.cpp
        src/json.cpp
    )
    target_include_directories(unit_api_client_pool PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    target_link_libraries(unit_api_client_pool PRIVATE
        OpenSSL::SSL
        OpenSSL::Crypto
        CURL::libcurl
    )
    add_test(NAME unit_api_client_pool COMMAND unit_api_client_pool)

    # Pool-cap cancel: own binary so provider_for() pins OLLAMA_HOST to this
    # file's HoldServer rather than unit_api_client_pool's overlap port.
    add_executable(unit_api_client_pool_cancel
        tests/test_api_client_pool_cancel.cpp
        src/api_client.cpp
        src/circuit_breaker.cpp
        src/metrics.cpp
        src/json.cpp
    )
    target_include_directories(unit_api_client_pool_cancel PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    target_link_libraries(unit_api_client_pool_cancel PRIVATE
        OpenSSL::SSL
        OpenSSL::Crypto
        CURL::libcurl
    )
    add_test(NAME unit_api_client_pool_cancel COMMAND unit_api_client_pool_cancel)

    # --- Unit tests for the tool-call stream filter ---
    # Exercises line-buffered reassembly, /cmd swallow rules, and the
    # verbose pass-through path without needing a TUI or the real orchestrator.
    add_executable(unit_stream_filter
        tests/test_stream_filter.cpp
        src/tui/stream_filter.cpp
        src/tui/block_parser.cpp
    )
    target_include_directories(unit_stream_filter PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    add_test(NAME unit_stream_filter COMMAND unit_stream_filter)

    add_executable(unit_markdown_diff
        tests/test_markdown_diff.cpp
        src/markdown.cpp
        src/latex_math.cpp
        src/styled_text.cpp
        src/render_policy.cpp
        src/theme.cpp
        src/tui/tui_design.cpp
        src/tui/style_resolver.cpp
        src/json.cpp
    )
    target_include_directories(unit_markdown_diff PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    target_compile_definitions(unit_markdown_diff PRIVATE
        ARBITER_THEMES_DIR="${CMAKE_SOURCE_DIR}/themes")
    add_test(NAME unit_markdown_diff COMMAND unit_markdown_diff)

    add_executable(unit_workspace_map
        tests/test_workspace_map.cpp
        src/workspace_map.cpp
        src/workspace_root.cpp
    )
    target_include_directories(unit_workspace_map PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    add_test(NAME unit_workspace_map COMMAND unit_workspace_map)

    add_executable(unit_diff_apply
        tests/test_diff_apply.cpp
        src/diff/apply.cpp
        src/workspace_root.cpp
        src/repl/diff_proposals.cpp
    )
    target_include_directories(unit_diff_apply PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    add_test(NAME unit_diff_apply COMMAND unit_diff_apply)

    add_executable(unit_code_highlighter
        tests/test_code_highlighter.cpp
        src/code_highlighter.cpp
        src/styled_text.cpp
        src/theme.cpp
        src/tui/tui_design.cpp
        src/tui/style_resolver.cpp
        src/json.cpp
    )
    target_include_directories(unit_code_highlighter PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    add_test(NAME unit_code_highlighter COMMAND unit_code_highlighter)

    add_executable(unit_tui_theme_json
        tests/test_tui_theme_json.cpp
        src/tui/tui_design.cpp
        src/json.cpp
    )
    target_include_directories(unit_tui_theme_json PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    target_compile_definitions(unit_tui_theme_json PRIVATE
        ARBITER_THEMES_DIR="${CMAKE_SOURCE_DIR}/themes")
    add_test(NAME unit_tui_theme_json COMMAND unit_tui_theme_json)

    # ToolCallIndicator arm/bump/finalize counting (nullptr TUI — no paint).
    add_executable(unit_tool_indicator
        tests/test_tool_indicator.cpp
        tests/term_size_stub.cpp
        src/tui/tui.cpp
        src/tui/spinner.cpp
        src/theme.cpp
        src/tui/tui_design.cpp
        src/json.cpp
    )
    target_include_directories(unit_tool_indicator PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    target_compile_definitions(unit_tool_indicator PRIVATE
        ARBITER_THEMES_DIR="${CMAKE_SOURCE_DIR}/themes")
    add_test(NAME unit_tool_indicator COMMAND unit_tool_indicator)

    add_executable(unit_spinner
        tests/test_spinner.cpp
        src/tui/spinner.cpp
    )
    target_include_directories(unit_spinner PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    add_test(NAME unit_spinner COMMAND unit_spinner)

    # PaneScrollView ToolSegment / ThinkingSegment geometry + toggle.
    add_executable(unit_pane_scroll_segments
        tests/test_pane_scroll_segments.cpp
        tests/term_size_stub.cpp
        src/tui/opentui/pane_scroll_view.cpp
        src/tui/opentui/ansi_scroll_append.cpp
        src/tui/opentui/span_scroll_append.cpp
        src/tui/opentui/diff_panel.cpp
        src/tui/tui.cpp
        src/tui/spinner.cpp
        src/tui/tui_design.cpp
        src/tui/style_resolver.cpp
        src/tui/ansi_util.cpp
        src/code_highlighter.cpp
        src/markdown.cpp
        src/latex_math.cpp
        src/styled_text.cpp
        src/render_policy.cpp
        src/theme.cpp
        src/json.cpp
    )
    target_include_directories(unit_pane_scroll_segments PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    target_compile_definitions(unit_pane_scroll_segments PRIVATE
        ARBITER_THEMES_DIR="${CMAKE_SOURCE_DIR}/themes")
    target_link_libraries(unit_pane_scroll_segments PRIVATE OpenTUI::core)
    # Match arbiter's Apple OpenTUI link flags — the modern ld rejects
    # ADRP/___dso_handle fixups from doctest + libopentui without -ld_classic.
    if(APPLE)
        target_link_libraries(unit_pane_scroll_segments PRIVATE
            "-framework CoreFoundation"
            "-framework CoreAudio"
            "-framework AudioToolbox"
        )
        target_link_options(unit_pane_scroll_segments PRIVATE "-Wl,-ld_classic")
        set_target_properties(unit_pane_scroll_segments PROPERTIES
            BUILD_RPATH "${ARBITER_OPENTUI_LIB_DIR}")
    elseif(UNIX)
        target_link_libraries(unit_pane_scroll_segments PRIVATE dl pthread)
        set_target_properties(unit_pane_scroll_segments PROPERTIES
            BUILD_RPATH "${ARBITER_OPENTUI_LIB_DIR}")
    endif()
    add_test(NAME unit_pane_scroll_segments COMMAND unit_pane_scroll_segments)

    add_executable(unit_palette
        tests/test_palette.cpp
        src/tui/palette.cpp
    )
    target_include_directories(unit_palette PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    add_test(NAME unit_palette COMMAND unit_palette)

    add_executable(unit_kitty_key_decode
        tests/test_kitty_key_decode.cpp
    )
    target_include_directories(unit_kitty_key_decode PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    add_test(NAME unit_kitty_key_decode COMMAND unit_kitty_key_decode)

    add_executable(unit_confirm_keys
        tests/test_confirm_keys.cpp
    )
    target_include_directories(unit_confirm_keys PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    add_test(NAME unit_confirm_keys COMMAND unit_confirm_keys)

    add_executable(unit_prompt_bridge
        tests/test_prompt_bridge.cpp
    )
    target_include_directories(unit_prompt_bridge PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    add_test(NAME unit_prompt_bridge COMMAND unit_prompt_bridge)

    add_executable(unit_interactive_prompt
        tests/test_interactive_prompt.cpp
    )
    target_include_directories(unit_interactive_prompt PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    add_test(NAME unit_interactive_prompt COMMAND unit_interactive_prompt)

    add_executable(unit_mouse_decode
        tests/test_mouse_decode.cpp
    )
    target_include_directories(unit_mouse_decode PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    add_test(NAME unit_mouse_decode COMMAND unit_mouse_decode)

    # Pane layout snapshot JSON + LayoutTree capture/restore (#42).
    add_executable(unit_layout_snapshot
        tests/test_layout_snapshot.cpp
        tests/term_size_stub.cpp
        src/repl/layout.cpp
        src/repl/layout_snapshot.cpp
        src/repl/pane.cpp
        src/repl/queues.cpp
        src/repl/diff_proposals.cpp
        src/diff/apply.cpp
        src/workspace_root.cpp
        src/atomic_file.cpp
        src/json.cpp
        src/api_client.cpp
        src/circuit_breaker.cpp
        src/metrics.cpp
        src/tui/opentui/pane_input_editor.cpp
        src/tui/opentui/pane_scroll_view.cpp
        src/tui/opentui/ansi_scroll_append.cpp
        src/tui/opentui/span_scroll_append.cpp
        src/tui/opentui/diff_panel.cpp
        src/tui/palette.cpp
        src/tui/tui.cpp
        src/tui/spinner.cpp
        src/tui/tui_design.cpp
        src/tui/style_resolver.cpp
        src/tui/ansi_util.cpp
        src/code_highlighter.cpp
        src/markdown.cpp
        src/latex_math.cpp
        src/styled_text.cpp
        src/render_policy.cpp
        src/theme.cpp
    )
    target_include_directories(unit_layout_snapshot PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    target_compile_definitions(unit_layout_snapshot PRIVATE
        ARBITER_THEMES_DIR="${CMAKE_SOURCE_DIR}/themes")
    target_link_libraries(unit_layout_snapshot PRIVATE
        OpenTUI::core
        Threads::Threads
        CURL::libcurl
        OpenSSL::SSL
        OpenSSL::Crypto
    )
    if(APPLE)
        target_link_libraries(unit_layout_snapshot PRIVATE
            "-framework CoreFoundation"
            "-framework CoreAudio"
            "-framework AudioToolbox"
        )
        target_link_options(unit_layout_snapshot PRIVATE "-Wl,-ld_classic")
        set_target_properties(unit_layout_snapshot PROPERTIES
            BUILD_RPATH "${ARBITER_OPENTUI_LIB_DIR}")
    elseif(UNIX)
        target_link_libraries(unit_layout_snapshot PRIVATE dl pthread)
        set_target_properties(unit_layout_snapshot PROPERTIES
            BUILD_RPATH "${ARBITER_OPENTUI_LIB_DIR}")
    endif()
    add_test(NAME unit_layout_snapshot COMMAND unit_layout_snapshot)

    add_executable(unit_sidebar_format
        tests/test_sidebar_format.cpp
        src/tui/sidebar_format.cpp
        src/model_catalog.cpp
        src/model_context.cpp
    )
    target_include_directories(unit_sidebar_format PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    add_test(NAME unit_sidebar_format COMMAND unit_sidebar_format)

    add_executable(unit_sidebar
        tests/test_sidebar.cpp
        src/tui/sidebar.cpp
        src/tui/sidebar_format.cpp
        src/todo_resolve.cpp
        src/model_catalog.cpp
        src/model_context.cpp
    )
    target_include_directories(unit_sidebar PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    add_test(NAME unit_sidebar COMMAND unit_sidebar)

    # Fleet tree state machine: SSE/event → rows, JIT teardown, tokens.
    add_executable(unit_fleet
        tests/test_fleet.cpp
        src/tui/fleet.cpp
        src/tui/sidebar_format.cpp
        src/model_catalog.cpp
        src/model_context.cpp
        src/styled_text.cpp
        src/theme.cpp
        src/tui/tui_design.cpp
        src/json.cpp
    )
    target_include_directories(unit_fleet PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    target_compile_definitions(unit_fleet PRIVATE
        ARBITER_THEMES_DIR="${CMAKE_SOURCE_DIR}/themes")
    add_test(NAME unit_fleet COMMAND unit_fleet)

    add_executable(unit_todo_resolve
        tests/test_todo_resolve.cpp
        src/todo_resolve.cpp
    )
    target_include_directories(unit_todo_resolve PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    add_test(NAME unit_todo_resolve COMMAND unit_todo_resolve)

    # --- Unit tests for the history sidebar (id-pinned selection across
    # reorder, key->action table including rename/delete/PgUp/PgDn). Same
    # dependency set as unit_conversation_store since HistorySidebarState
    # holds a ConversationStore reference.
    add_executable(unit_history_sidebar
        tests/test_history_sidebar.cpp
        tests/orchestrator_session_stub.cpp
        src/tui/history_sidebar.cpp
        src/repl/conversation_store.cpp
        src/repl/conversation_titling.cpp
        src/repl/layout_snapshot.cpp
        src/tenant_store.cpp
        src/atomic_file.cpp
        src/workspace_root.cpp
        src/json.cpp
        src/api_client.cpp
        src/circuit_breaker.cpp
        src/metrics.cpp
        src/styled_text.cpp
        src/theme.cpp
        src/tui/tui_design.cpp
        src/tui/style_resolver.cpp
    )
    target_include_directories(unit_history_sidebar PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
        ${SQLite3_INCLUDE_DIRS}
    )
    target_link_libraries(unit_history_sidebar PRIVATE
        Threads::Threads
        CURL::libcurl
        OpenSSL::SSL
        OpenSSL::Crypto
        SQLite3::SQLite3
    )
    add_test(NAME unit_history_sidebar COMMAND unit_history_sidebar)

    add_executable(unit_menu
        tests/test_menu.cpp
        src/tui/menu.cpp
        src/model_catalog.cpp
    )
    target_include_directories(unit_menu PRIVATE
        ${CMAKE_SOURCE_DIR}/include
    )
    add_test(NAME unit_menu COMMAND unit_menu)

    # --- Unit tests for the conversation-history store (SQLite-backed TUI
    # threads, soft delete, titling, JSON→SQLite migration). Links a stub for
    # Orchestrator session methods — see tests/orchestrator_session_stub.cpp.
    add_executable(unit_conversation_store
        tests/test_conversation_store.cpp
        tests/orchestrator_session_stub.cpp
        src/repl/conversation_store.cpp
        src/repl/conversation_titling.cpp
        src/repl/layout_snapshot.cpp
        src/tenant_store.cpp
        src/atomic_file.cpp
        src/workspace_root.cpp
        src/json.cpp
        src/api_client.cpp
        src/circuit_breaker.cpp
        src/metrics.cpp
        src/styled_text.cpp
        src/theme.cpp
        src/tui/tui_design.cpp
        src/tui/style_resolver.cpp
    )
    target_include_directories(unit_conversation_store PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
        ${SQLite3_INCLUDE_DIRS}
    )
    target_link_libraries(unit_conversation_store PRIVATE
        Threads::Threads
        CURL::libcurl
        OpenSSL::SSL
        OpenSSL::Crypto
        SQLite3::SQLite3
    )
    add_test(NAME unit_conversation_store COMMAND unit_conversation_store)

    add_executable(unit_conversation_folders
        tests/test_conversation_folders.cpp
        tests/orchestrator_session_stub.cpp
        src/repl/conversation_store.cpp
        src/repl/conversation_titling.cpp
        src/repl/layout_snapshot.cpp
        src/tenant_store.cpp
        src/atomic_file.cpp
        src/workspace_root.cpp
        src/json.cpp
        src/api_client.cpp
        src/circuit_breaker.cpp
        src/metrics.cpp
        src/styled_text.cpp
        src/theme.cpp
        src/tui/tui_design.cpp
        src/tui/style_resolver.cpp
    )
    target_include_directories(unit_conversation_folders PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
        ${SQLite3_INCLUDE_DIRS}
    )
    target_link_libraries(unit_conversation_folders PRIVATE
        Threads::Threads
        CURL::libcurl
        OpenSSL::SSL
        OpenSSL::Crypto
        SQLite3::SQLite3
    )
    add_test(NAME unit_conversation_folders COMMAND unit_conversation_folders)

    # --- Autosave tests: exercise save_async/flush against a real (but
    # network-inert) Orchestrator. Needs ApiClient's real constructor, so
    # this links api_client.cpp + its own deps — see
    # tests/orchestrator_constructible_stub.cpp for why that's still far
    # short of the full orchestrator.cpp dependency chain.
    add_executable(unit_conversation_store_autosave
        tests/test_conversation_store_autosave.cpp
        tests/orchestrator_constructible_stub.cpp
        src/repl/conversation_store.cpp
        src/repl/conversation_titling.cpp
        src/repl/layout_snapshot.cpp
        src/tenant_store.cpp
        src/atomic_file.cpp
        src/workspace_root.cpp
        src/json.cpp
        src/api_client.cpp
        src/circuit_breaker.cpp
        src/metrics.cpp
        src/intent.cpp
        src/intent_route.cpp
        src/embed_route.cpp
        src/embed_onnx_stub.cpp
        src/decision.cpp
        src/logger.cpp
        src/styled_text.cpp
        src/theme.cpp
        src/tui/tui_design.cpp
        src/tui/style_resolver.cpp
    )
    target_include_directories(unit_conversation_store_autosave PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
        ${SQLite3_INCLUDE_DIRS}
    )
    target_link_libraries(unit_conversation_store_autosave PRIVATE
        Threads::Threads
        CURL::libcurl
        OpenSSL::SSL
        OpenSSL::Crypto
        SQLite3::SQLite3
    )
    add_test(NAME unit_conversation_store_autosave COMMAND unit_conversation_store_autosave)

    # --- Unit tests for conversation titling (deterministic title, model-
    # reply sanitizer) — pure string functions, no Orchestrator needed.
    add_executable(unit_conversation_titling
        tests/test_conversation_titling.cpp
        src/repl/conversation_titling.cpp
        src/styled_text.cpp
        src/theme.cpp
        src/tui/tui_design.cpp
        src/tui/style_resolver.cpp
        src/json.cpp
    )
    target_include_directories(unit_conversation_titling PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    add_test(NAME unit_conversation_titling COMMAND unit_conversation_titling)

    # --- Unit tests for transcript-replay's pure logic (tail-window math,
    # tool-result/pane-result noise filtering) — no OpenTUI dependency.
    add_executable(unit_transcript_replay_predicates
        tests/test_transcript_replay_predicates.cpp
        src/repl/transcript_replay_predicates.cpp
    )
    target_include_directories(unit_transcript_replay_predicates PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    add_test(NAME unit_transcript_replay_predicates COMMAND unit_transcript_replay_predicates)

    # Session JSON ↔ scroll rebuild round-trip (thinking + tool_trace).
    add_executable(unit_message_replay_roundtrip
        tests/test_message_replay_roundtrip.cpp
        tests/term_size_stub.cpp
        src/message_codec.cpp
        src/json.cpp
        src/repl/queues.cpp
        src/repl/transcript_replay_predicates.cpp
        src/stream_renderer.cpp
        src/tui/block_parser.cpp
        src/tui/stream_filter.cpp
        src/tui/opentui/pane_scroll_view.cpp
        src/tui/opentui/ansi_scroll_append.cpp
        src/tui/opentui/span_scroll_append.cpp
        src/tui/opentui/diff_panel.cpp
        src/tui/tui.cpp
        src/tui/spinner.cpp
        src/tui/tui_design.cpp
        src/tui/style_resolver.cpp
        src/tui/ansi_util.cpp
        src/code_highlighter.cpp
        src/markdown.cpp
        src/latex_math.cpp
        src/styled_text.cpp
        src/render_policy.cpp
        src/theme.cpp
    )
    target_include_directories(unit_message_replay_roundtrip PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}  # message_codec.h → api_client.h → openssl/ssl.h
    )
    target_compile_definitions(unit_message_replay_roundtrip PRIVATE
        ARBITER_THEMES_DIR="${CMAKE_SOURCE_DIR}/themes")
    target_link_libraries(unit_message_replay_roundtrip PRIVATE OpenTUI::core)
    if(APPLE)
        target_link_libraries(unit_message_replay_roundtrip PRIVATE
            "-framework CoreFoundation"
            "-framework CoreAudio"
            "-framework AudioToolbox"
        )
        target_link_options(unit_message_replay_roundtrip PRIVATE "-Wl,-ld_classic")
        set_target_properties(unit_message_replay_roundtrip PROPERTIES
            BUILD_RPATH "${ARBITER_OPENTUI_LIB_DIR}")
    elseif(UNIX)
        target_link_libraries(unit_message_replay_roundtrip PRIVATE dl pthread)
        set_target_properties(unit_message_replay_roundtrip PROPERTIES
            BUILD_RPATH "${ARBITER_OPENTUI_LIB_DIR}")
    endif()
    add_test(NAME unit_message_replay_roundtrip COMMAND unit_message_replay_roundtrip)

    # Session JSON message array decode (no OpenTUI).
    add_executable(unit_message_codec
        tests/test_message_codec.cpp
        src/message_codec.cpp
        src/json.cpp
    )
    target_include_directories(unit_message_codec PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}  # message_codec.h → api_client.h → openssl/ssl.h
    )
    add_test(NAME unit_message_codec COMMAND unit_message_codec)

    # --- Unit tests for the natural-language schedule parser ---
    add_executable(unit_schedule_parser
        tests/test_schedule_parser.cpp
        src/schedule_parser.cpp
    )
    target_include_directories(unit_schedule_parser PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    add_test(NAME unit_schedule_parser COMMAND unit_schedule_parser)

    # --- Unit tests for the agent-facing todo store ---
    add_executable(unit_todos
        tests/test_todos.cpp
        src/tenant_store.cpp
    )
    target_include_directories(unit_todos PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    target_link_libraries(unit_todos PRIVATE
        OpenSSL::SSL
        OpenSSL::Crypto
        SQLite3::SQLite3
    )
    add_test(NAME unit_todos COMMAND unit_todos)

    # --- Unit tests for the agent-scoped lesson store ---
    add_executable(unit_lessons
        tests/test_lessons.cpp
        src/tenant_store.cpp
    )
    target_include_directories(unit_lessons PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    target_link_libraries(unit_lessons PRIVATE
        OpenSSL::SSL
        OpenSSL::Crypto
        SQLite3::SQLite3
    )
    add_test(NAME unit_lessons COMMAND unit_lessons)

    # --- Unit tests for the durable request log (resubscribe surface) ---
    add_executable(unit_request_log
        tests/test_request_log.cpp
        src/tenant_store.cpp
        src/scheduled_task_recovery.cpp
        src/schedule_parser.cpp
    )
    target_include_directories(unit_request_log PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    target_link_libraries(unit_request_log PRIVATE
        OpenSSL::SSL
        OpenSSL::Crypto
        SQLite3::SQLite3
    )
    add_test(NAME unit_request_log COMMAND unit_request_log)

    # --- Unit tests for the per-tenant rate / concurrency limiter ---
    add_executable(unit_tenant_limiter
        tests/test_tenant_limiter.cpp
        src/tenant_limiter.cpp
    )
    target_include_directories(unit_tenant_limiter PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    add_test(NAME unit_tenant_limiter COMMAND unit_tenant_limiter)

    # Inter-iteration pause must wake on /kill /inject /suspend — the
    # helper is header-only so this target does not pull Orchestrator.
    add_executable(unit_loop_manager
        tests/test_loop_manager.cpp
    )
    target_include_directories(unit_loop_manager PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    target_link_libraries(unit_loop_manager PRIVATE
        Threads::Threads
    )
    add_test(NAME unit_loop_manager COMMAND unit_loop_manager)

    # --- Unit tests for the Idempotency-Key dedup cache ---
    add_executable(unit_idempotency_cache
        tests/test_idempotency_cache.cpp
        src/idempotency_cache.cpp
        src/tenant_store.cpp
    )
    target_include_directories(unit_idempotency_cache PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    target_link_libraries(unit_idempotency_cache PRIVATE
        OpenSSL::SSL
        OpenSSL::Crypto
        SQLite3::SQLite3
    )
    add_test(NAME unit_idempotency_cache COMMAND unit_idempotency_cache)

    # --- Unit tests for the Prometheus-style metrics registry ---
    add_executable(unit_metrics
        tests/test_metrics.cpp
        src/metrics.cpp
    )
    target_include_directories(unit_metrics PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    add_test(NAME unit_metrics COMMAND unit_metrics)

    # --- Unit tests for the provider circuit breaker ---
    add_executable(unit_circuit_breaker
        tests/test_circuit_breaker.cpp
        src/circuit_breaker.cpp
        src/metrics.cpp
    )
    target_include_directories(unit_circuit_breaker PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    add_test(NAME unit_circuit_breaker COMMAND unit_circuit_breaker)

    # --- Unit tests for inbound HTTP/1.1 request framing ---
    add_executable(unit_http_request
        tests/test_http_request.cpp
        src/api/http_request.cpp
    )
    target_include_directories(unit_http_request PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    add_test(NAME unit_http_request COMMAND unit_http_request)

    # --- Unit tests for CORS allowlist policy ---
    add_executable(unit_cors
        tests/test_cors.cpp
        src/cors.cpp
    )
    target_include_directories(unit_cors PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    add_test(NAME unit_cors COMMAND unit_cors)

    # --- Unit tests for query-string decode (list handlers share parse_query) ---
    add_executable(unit_http_util
        tests/test_http_util.cpp
        src/api/http_util.cpp
    )
    target_include_directories(unit_http_util PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    add_test(NAME unit_http_util COMMAND unit_http_util)

    add_executable(unit_sse_mailbox tests/test_sse_mailbox.cpp)
    target_include_directories(unit_sse_mailbox PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    target_link_libraries(unit_sse_mailbox PRIVATE Threads::Threads)
    add_test(NAME unit_sse_mailbox COMMAND unit_sse_mailbox)

    # --- Unit tests for RFC 6750 / RFC 9110 Bearer field parsing ---
    add_executable(unit_auth
        tests/test_auth.cpp
        src/api/http_util.cpp
    )
    target_include_directories(unit_auth PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    add_test(NAME unit_auth COMMAND unit_auth)

    # --- Unit tests for /v1/events agent routing ---
    add_executable(unit_route_event
        tests/test_route_event.cpp
        src/event_routing.cpp
        src/constitution.cpp
        src/api_client.cpp
        src/circuit_breaker.cpp
        src/metrics.cpp
        src/json.cpp
    )
    target_include_directories(unit_route_event PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    target_link_libraries(unit_route_event PRIVATE
        OpenSSL::SSL
        OpenSSL::Crypto
        CURL::libcurl
    )
    add_test(NAME unit_route_event COMMAND unit_route_event)

    # --- Unit tests for the structured logger ---
    add_executable(unit_logger
        tests/test_logger.cpp
        src/logger.cpp
    )
    target_include_directories(unit_logger PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    add_test(NAME unit_logger COMMAND unit_logger)

    # JSON \u escapes including UTF-16 surrogate pairs (emoji via
    # Python json.dumps / MCP-A2A peers).  Own binary so it stays
    # independently mergeable vs unit_mcp framing tests.
    add_executable(unit_json
        tests/test_json.cpp
        src/json.cpp
    )
    target_include_directories(unit_json PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    add_test(NAME unit_json COMMAND unit_json)

    # --- Unit tests for the structured-memory store ---
    # Pins the tenant_store CRUD contract that backs both /v1/memory/entries
    # and the agent-side /mem entries|entry|search reader.
    add_executable(unit_memory_entries
        tests/test_memory_entries.cpp
        src/tenant_store.cpp
    )
    target_include_directories(unit_memory_entries PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    target_link_libraries(unit_memory_entries PRIVATE
        OpenSSL::SSL
        OpenSSL::Crypto
        SQLite3::SQLite3
        Threads::Threads
    )
    add_test(NAME unit_memory_entries COMMAND unit_memory_entries)

    # Per-tenant agent catalog (POST/GET/PATCH/DELETE /v1/agents storage).
    add_executable(unit_tenant_agents
        tests/test_tenant_agents.cpp
        src/tenant_store.cpp
    )
    target_include_directories(unit_tenant_agents PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    target_link_libraries(unit_tenant_agents PRIVATE
        OpenSSL::SSL
        OpenSSL::Crypto
        SQLite3::SQLite3
    )
    add_test(NAME unit_tenant_agents COMMAND unit_tenant_agents)

    add_executable(unit_tenant_primary
        tests/test_tenant_primary.cpp
        src/tenant_store.cpp
    )
    target_include_directories(unit_tenant_primary PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    target_link_libraries(unit_tenant_primary PRIVATE
        Threads::Threads
        OpenSSL::SSL
        OpenSSL::Crypto
        SQLite3::SQLite3
    )
    add_test(NAME unit_tenant_primary COMMAND unit_tenant_primary)

    add_executable(unit_file_cap tests/test_file_cap.cpp)
    target_include_directories(unit_file_cap PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    target_link_libraries(unit_file_cap PRIVATE Threads::Threads)
    add_test(NAME unit_file_cap COMMAND unit_file_cap)

    # Crash-safe writes must not follow a planted <path>.tmp symlink.
    add_executable(unit_atomic_file
        tests/test_atomic_file.cpp
        src/atomic_file.cpp
    )
    target_include_directories(unit_atomic_file PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    add_test(NAME unit_atomic_file COMMAND unit_atomic_file)

    # Per-tenant + per-conversation artifact store (POST/GET/DELETE
    # /v1/.../artifacts and the agent /write --persist surface).
    add_executable(unit_artifacts
        tests/test_artifacts.cpp
        src/tenant_store.cpp
    )
    target_include_directories(unit_artifacts PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    target_link_libraries(unit_artifacts PRIVATE
        OpenSSL::SSL
        OpenSSL::Crypto
        SQLite3::SQLite3
        Threads::Threads
    )
    add_test(NAME unit_artifacts COMMAND unit_artifacts)

    # Secret dest writes (API keys / admin token): O_NOFOLLOW + regular file.
    add_executable(unit_secret_file
        tests/test_secret_file.cpp
        src/secret_file.cpp
    )
    target_include_directories(unit_secret_file PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    add_test(NAME unit_secret_file COMMAND unit_secret_file)

    # MCP layer (JSON-RPC framing, subprocess wrapper, /mcp dispatch).
    # Live-server tests are intentionally not wired here — manual smoke
    # via `arbiter --api` covers the playwright path.
    add_executable(unit_mcp
        tests/test_mcp.cpp
        src/mcp/types.cpp
        src/mcp/subprocess.cpp
        src/mcp/manager.cpp
        src/mcp/client.cpp
        src/commands.cpp
        src/workspace_root.cpp
        src/workspace_map.cpp
        src/ssrf_guard.cpp
        src/json.cpp
    )
    target_include_directories(unit_mcp PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    target_link_libraries(unit_mcp PRIVATE
        CURL::libcurl
        OpenSSL::SSL
        OpenSSL::Crypto
        Threads::Threads
    )
    add_test(NAME unit_mcp COMMAND unit_mcp)

    # Sandbox workspace path safety (symlink escape) + SSRF denylist.
    add_executable(unit_sandbox_ssrf
        tests/test_sandbox_ssrf.cpp
        src/sandbox.cpp
        src/workspace_root.cpp
        src/ssrf_guard.cpp
        src/metrics.cpp
        src/logger.cpp
    )
    target_include_directories(unit_sandbox_ssrf PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    target_link_libraries(unit_sandbox_ssrf PRIVATE
        CURL::libcurl
        Threads::Threads
    )
    add_test(NAME unit_sandbox_ssrf COMMAND unit_sandbox_ssrf)

    add_executable(unit_sandbox_quota
        tests/test_sandbox_quota.cpp
        src/sandbox.cpp
        src/workspace_root.cpp
        src/ssrf_guard.cpp
        src/metrics.cpp
        src/logger.cpp
    )
    target_include_directories(unit_sandbox_quota PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    target_link_libraries(unit_sandbox_quota PRIVATE
        CURL::libcurl
        Threads::Threads
    )
    add_test(NAME unit_sandbox_quota COMMAND unit_sandbox_quota)

    # A2A protocol layer.  Five slices exercised in-process:
    #   • wire-type round-trips for every public struct;
    #   • JSON-RPC envelope serialise + parse + error shaping;
    #   • SSE parser handling chunked feeds and field syntax;
    #   • agent-card builder (Constitution → AgentCard);
    #   • event translator emitting JSON-RPC-wrapped status/artifact frames.
    # Live conformance against the upstream a2a-tck suite lives outside CMake
    # — it talks to a running `arbiter --api` and is run manually.
    add_executable(unit_a2a
        tests/test_a2a.cpp
        src/a2a/types.cpp
        src/a2a/server.cpp
        src/a2a/event_translator.cpp
        src/a2a/sse_reader.cpp
        src/constitution.cpp
        src/api_client.cpp
        src/circuit_breaker.cpp
        src/metrics.cpp
        src/json.cpp
    )
    target_include_directories(unit_a2a PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    target_link_libraries(unit_a2a PRIVATE
        OpenSSL::SSL
        OpenSSL::Crypto
        CURL::libcurl
    )
    add_test(NAME unit_a2a COMMAND unit_a2a)

    # Unary A2A HTTP body cap.  Separate binary so the in-process unit_a2a
    # suite stays network-free; this one stands up a loopback server.
    add_executable(unit_a2a_http
        tests/test_a2a_http.cpp
        src/a2a/http.cpp
        src/a2a/sse_reader.cpp
        src/ssrf_guard.cpp
    )
    target_include_directories(unit_a2a_http PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    target_link_libraries(unit_a2a_http PRIVATE
        CURL::libcurl
        Threads::Threads
    )
    add_test(NAME unit_a2a_http COMMAND unit_a2a_http)

    # Constitution / prompt composer.  Pins the capability-bundle resolution
    # and verifies that empty-capabilities still emits the legacy surface
    # (back-compat for the master orchestrator).
    add_executable(unit_constitution
        tests/test_constitution.cpp
        src/constitution.cpp
        src/api_client.cpp
        src/circuit_breaker.cpp
        src/metrics.cpp
        src/json.cpp
    )
    target_include_directories(unit_constitution PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    target_link_libraries(unit_constitution PRIVATE
        OpenSSL::SSL
        OpenSSL::Crypto
        CURL::libcurl
    )
    add_test(NAME unit_constitution COMMAND unit_constitution)

    # Per-conversation Agent history isolation (ConversationScope / #40).
    add_executable(unit_agent_conversation
        tests/test_agent_conversation.cpp
        src/agent.cpp
        src/context_compaction.cpp
        src/model_catalog.cpp
        src/model_context.cpp
        src/constitution.cpp
        src/api_client.cpp
        src/circuit_breaker.cpp
        src/metrics.cpp
        src/json.cpp
    )
    target_include_directories(unit_agent_conversation PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    target_link_libraries(unit_agent_conversation PRIVATE
        OpenSSL::SSL
        OpenSSL::Crypto
        CURL::libcurl
        Threads::Threads
    )
    add_test(NAME unit_agent_conversation COMMAND unit_agent_conversation)

    # Intent reroute history mirror: per-turn RAII + ConversationScope
    # isolation so concurrent panes cannot clobber restore backups.
    add_executable(unit_intent_history_mirror
        tests/test_intent_history_mirror.cpp
        src/agent.cpp
        src/context_compaction.cpp
        src/model_catalog.cpp
        src/model_context.cpp
        src/constitution.cpp
        src/api_client.cpp
        src/circuit_breaker.cpp
        src/metrics.cpp
        src/json.cpp
    )
    target_include_directories(unit_intent_history_mirror PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    target_link_libraries(unit_intent_history_mirror PRIVATE
        OpenSSL::SSL
        OpenSSL::Crypto
        CURL::libcurl
        Threads::Threads
    )
    add_test(NAME unit_intent_history_mirror COMMAND unit_intent_history_mirror)

    # Context compaction: model-facing view, cut rules, threshold, session v2.
    add_executable(unit_context_compaction
        tests/test_context_compaction.cpp
        src/context_compaction.cpp
        src/model_catalog.cpp
        src/model_context.cpp
        src/api_client.cpp
        src/circuit_breaker.cpp
        src/metrics.cpp
        src/json.cpp
    )
    target_include_directories(unit_context_compaction PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    target_link_libraries(unit_context_compaction PRIVATE
        OpenSSL::SSL
        OpenSSL::Crypto
        CURL::libcurl
        Threads::Threads
    )
    add_test(NAME unit_context_compaction COMMAND unit_context_compaction)

    # Shared model catalogue: id/provider/context_window consistency with
    # compaction helpers and the GET /v1/models contract.
    add_executable(unit_model_catalog
        tests/test_model_catalog.cpp
        src/model_catalog.cpp
        src/model_context.cpp
    )
    target_include_directories(unit_model_catalog PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    add_test(NAME unit_model_catalog COMMAND unit_model_catalog)

    # Advisor gate signal parser + provider-error sanitization.  The
    # parser is the only thing translating an advisor's reply into a
    # CONTINUE/REDIRECT/HALT decision; format drift here means the
    # runtime gate silently misroutes.  run_advisor_gate is linked so
    # the offline/dummy-key path can pin that provider bodies never
    # leak into gate text/raw.
    add_executable(unit_advisor_gate
        tests/test_advisor_gate.cpp
        src/advisor_gate.cpp
        src/advisor.cpp
        src/api_client.cpp
        src/circuit_breaker.cpp
        src/metrics.cpp
        src/json.cpp
    )
    target_include_directories(unit_advisor_gate PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    target_link_libraries(unit_advisor_gate PRIVATE
        OpenSSL::SSL
        OpenSSL::Crypto
        CURL::libcurl
    )
    add_test(NAME unit_advisor_gate COMMAND unit_advisor_gate)

    # Tool-loop budget: partial delegation results, the one final-answer
    # call, constitution/env/depth precedence, and plans that continue
    # past a capped phase. Scripted transport — no provider sockets.
    add_executable(unit_tool_budget
        tests/test_tool_budget.cpp
        src/orchestrator.cpp
        src/agent.cpp
        src/api_client.cpp
        src/circuit_breaker.cpp
        src/metrics.cpp
        src/json.cpp
        src/constitution.cpp
        src/commands.cpp
        src/advisor.cpp
        src/advisor_gate.cpp
        src/presence.cpp
        src/intent.cpp
        src/decision.cpp
        src/intent_route.cpp
        src/embed_route.cpp
        src/embed_onnx_stub.cpp
        src/logger.cpp
        src/context_compaction.cpp
        src/model_context.cpp
        src/model_catalog.cpp
        src/message_codec.cpp
        src/atomic_file.cpp
        src/tui/stream_filter.cpp
        src/tui/block_parser.cpp
        src/ssrf_guard.cpp
        src/workspace_map.cpp
        src/workspace_root.cpp
    )
    target_include_directories(unit_tool_budget PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    target_link_libraries(unit_tool_budget PRIVATE
        OpenSSL::SSL
        OpenSSL::Crypto
        CURL::libcurl
        Threads::Threads
    )
    add_test(NAME unit_tool_budget COMMAND unit_tool_budget)

    # Always-on presence: signal parser, watch globs, injection framing.
    # Tiny target — run_presence_review is linked but not exercised here.
    add_executable(unit_presence
        tests/test_presence.cpp
        src/presence.cpp
        src/api_client.cpp
        src/circuit_breaker.cpp
        src/metrics.cpp
        src/json.cpp
    )
    target_include_directories(unit_presence PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    target_link_libraries(unit_presence PRIVATE
        OpenSSL::SSL
        OpenSSL::Crypto
        CURL::libcurl
    )
    add_test(NAME unit_presence COMMAND unit_presence)

    # Pre-dispatch intent classifier: cue matcher, LLM signal parser,
    # fail-open, apply_routing.  Tiny target — no provider client.
    add_executable(unit_intent
        tests/test_intent.cpp
        src/intent.cpp
    )
    target_include_directories(unit_intent PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    add_test(NAME unit_intent COMMAND unit_intent)

    # Logprob decision interface and the Luna backend. Mocked completions
    # only — live calls are arbiter-decision-smoke.
    add_executable(unit_decision
        tests/test_decision.cpp
        src/decision.cpp
        src/api_client.cpp
        src/circuit_breaker.cpp
        src/metrics.cpp
        src/json.cpp
        src/logger.cpp
    )
    target_include_directories(unit_decision PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    target_link_libraries(unit_decision PRIVATE
        OpenSSL::SSL
        OpenSSL::Crypto
        CURL::libcurl
        Threads::Threads
    )
    add_test(NAME unit_decision COMMAND unit_decision)

    # Live intent router: heuristic tier, one Luna call, timeout, cache,
    # and overlap with context loading. Mocked decide(); no network.
    add_executable(unit_intent_route
        tests/test_intent_route.cpp
        src/intent.cpp
        src/intent_route.cpp
        src/embed_route.cpp
        src/embed_onnx_stub.cpp
        src/decision.cpp
        src/api_client.cpp
        src/circuit_breaker.cpp
        src/metrics.cpp
        src/json.cpp
        src/logger.cpp
    )
    target_include_directories(unit_intent_route PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    target_link_libraries(unit_intent_route PRIVATE
        OpenSSL::SSL
        OpenSSL::Crypto
        CURL::libcurl
        Threads::Threads
    )
    add_test(NAME unit_intent_route COMMAND unit_intent_route)

    add_executable(unit_embed_route
        tests/test_embed_route.cpp
        src/embed_route.cpp
        src/embed_onnx_stub.cpp
        src/decision.cpp
        src/api_client.cpp
        src/circuit_breaker.cpp
        src/metrics.cpp
        src/json.cpp
        src/logger.cpp
    )
    target_include_directories(unit_embed_route PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    target_compile_definitions(unit_embed_route PRIVATE
        ARBITER_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
    target_link_libraries(unit_embed_route PRIVATE
        OpenSSL::SSL
        OpenSSL::Crypto
        CURL::libcurl
        Threads::Threads
    )
    add_test(NAME unit_embed_route COMMAND unit_embed_route)
    add_test(NAME embed_bench COMMAND arbiter-embed-bench)

    # Intent reconcile: admit, contract compile, observe ΔS, JIT ensure
    # waves, verification mandate, implement stub, snapshot rollback.
    # No provider client.
    add_executable(unit_reconcile
        tests/test_reconcile.cpp
        src/reconcile.cpp
        src/json.cpp
        src/workspace_root.cpp
    )
    target_include_directories(unit_reconcile PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    add_test(NAME unit_reconcile COMMAND unit_reconcile)

    # Remote TUI (--connect): URL/token resolution + SSE→renderer consumption.
    add_executable(unit_remote_connect
        tests/test_remote_connect.cpp
        src/remote/connect_config.cpp
        src/remote/sse_turn.cpp
        src/a2a/sse_reader.cpp
        src/stream_renderer.cpp
        src/render_policy.cpp
        src/styled_text.cpp
        src/markdown.cpp
        src/latex_math.cpp
        src/code_highlighter.cpp
        src/theme.cpp
        src/tui/tui_design.cpp
        src/tui/style_resolver.cpp
        src/tui/block_parser.cpp
        src/repl/queues.cpp
        src/json.cpp
    )
    target_include_directories(unit_remote_connect PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    target_compile_definitions(unit_remote_connect PRIVATE
        ARBITER_THEMES_DIR="${CMAKE_SOURCE_DIR}/themes")
    target_link_libraries(unit_remote_connect PRIVATE
        Threads::Threads
        OpenSSL::SSL
        OpenSSL::Crypto
    )
    add_test(NAME unit_remote_connect COMMAND unit_remote_connect)

    # JSON number grammar (incomplete frac/exp). Separate from #342's
    # unit_json (surrogate pairs in parse_string) so the two PRs do not
    # share tests/test_json.cpp or the CMake insert after unit_logger.
    add_executable(unit_json_numbers
        tests/test_json_numbers.cpp
        src/json.cpp
    )
    target_include_directories(unit_json_numbers PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    add_test(NAME unit_json_numbers COMMAND unit_json_numbers)

    # Unary --connect DELETE/PATCH body cap.  Separate binary so
    # unit_remote_connect stays network-free; this one stands up a
    # loopback server against RemoteApiClient's one-shot curl handles.
    add_executable(unit_remote_http
        tests/test_remote_http.cpp
        src/remote/api_client.cpp
        src/a2a/http.cpp
        src/a2a/sse_reader.cpp
        src/ssrf_guard.cpp
        src/json.cpp
    )
    target_include_directories(unit_remote_http PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    target_link_libraries(unit_remote_http PRIVATE
        CURL::libcurl
        Threads::Threads
    )
    add_test(NAME unit_remote_http COMMAND unit_remote_http)

    # Minimal v2 core: AgentSpec, fail-closed ToolRegistry, native JSON tool
    # loop, capability-attenuated JIT spawning, intent dispatch, and reconcile.
    add_executable(unit_core_v2
        tests/test_core_v2.cpp
    )
    target_include_directories(unit_core_v2 PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
    )
    target_link_libraries(unit_core_v2 PRIVATE
        arbiter_core
    )
    if(APPLE)
        set_target_properties(unit_core_v2 PROPERTIES
            BUILD_WITH_INSTALL_RPATH TRUE
            INSTALL_RPATH "@loader_path")
    else()
        set_target_properties(unit_core_v2 PROPERTIES
            BUILD_WITH_INSTALL_RPATH TRUE
            INSTALL_RPATH "$ORIGIN")
    endif()
    arbiter_stage_onnxruntime(unit_core_v2)
    add_test(NAME unit_core_v2 COMMAND unit_core_v2)

    # Hermetic loopback HTTP + SSE integration tests for the v2 CoreRuntime
    # API server endpoints (/v1/agents, /v1/agents/:id/chat, /v1/orchestrate,
    # /v1/intent, /v1/reconcile, /v1/conversations/:id/messages).
    add_executable(unit_api_v2
        tests/test_api_v2.cpp
        src/api_server.cpp
        src/api/auth.cpp
        src/api/event_logger.cpp
        src/api/http_request.cpp
        src/api/http_response.cpp
        src/api/http_transport.cpp
        src/api/http_util.cpp
        src/api/in_flight.cpp
        src/api/request_id.cpp
        src/api/sse_stream.cpp
        src/agent.cpp
        src/orchestrator.cpp
        src/constitution.cpp
        src/advisor.cpp
        src/advisor_gate.cpp
        src/presence.cpp
        src/context_compaction.cpp
        src/model_catalog.cpp
        src/model_context.cpp
        src/decision.cpp
        src/sandbox.cpp
        src/idempotency_cache.cpp
        src/metrics.cpp
        src/cors.cpp
        src/event_routing.cpp
        src/tenant_limiter.cpp
        src/tenant_store.cpp
        src/todo_resolve.cpp
        src/schedule_parser.cpp
        src/notification_bus.cpp
        src/request_event_bus.cpp
        src/scheduler.cpp
        src/scheduled_task_recovery.cpp
        src/atomic_file.cpp
        src/secret_file.cpp
        src/tui/stream_filter.cpp
        src/tui/block_parser.cpp
        src/mcp/types.cpp
        src/mcp/subprocess.cpp
        src/mcp/client.cpp
        src/mcp/manager.cpp
        src/a2a/types.cpp
        src/a2a/server.cpp
        src/a2a/event_translator.cpp
        src/a2a/sse_reader.cpp
        src/a2a/http.cpp
        src/a2a/client.cpp
        src/a2a/manager.cpp
    )
    target_include_directories(unit_api_v2 PRIVATE
        ${CMAKE_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/third_party/doctest
        ${OPENSSL_INCLUDE_DIR}
    )
    target_link_libraries(unit_api_v2 PRIVATE
        arbiter_core
        Threads::Threads
        OpenSSL::SSL
        OpenSSL::Crypto
        CURL::libcurl
        SQLite3::SQLite3
    )
    if(OPENSSL_USE_STATIC_LIBS)
        target_link_libraries(unit_api_v2 PRIVATE ZLIB::ZLIB)
    endif()
    if(APPLE)
        set_target_properties(unit_api_v2 PROPERTIES
            BUILD_WITH_INSTALL_RPATH TRUE
            INSTALL_RPATH "@loader_path")
    else()
        set_target_properties(unit_api_v2 PROPERTIES
            BUILD_WITH_INSTALL_RPATH TRUE
            INSTALL_RPATH "$ORIGIN")
    endif()
    arbiter_stage_onnxruntime(unit_api_v2)
    add_test(NAME unit_api_v2 COMMAND unit_api_v2)

    # tui_design.cpp includes themes_data.h — wire every unit target that
    # compiles it to the embed generator (same header as the main binary).
    foreach(_t
        unit_commands
        unit_prompt_attachments
        unit_markdown_diff
        unit_code_highlighter
        unit_tui_theme_json
        unit_tool_indicator
        unit_pane_scroll_segments
        unit_layout_snapshot
        unit_history_sidebar
        unit_conversation_store
        unit_conversation_folders
        unit_conversation_store_autosave
        unit_conversation_titling
        unit_message_replay_roundtrip
        unit_remote_connect
        unit_fleet
    )
        arbiter_use_embedded_themes(${_t})
    endforeach()

    # Offline: a matching digest is accepted and a mismatch deletes the
    # file and fails. Same helper the OpenTUI and Zig downloads use.
    add_test(NAME sha256_pin
        COMMAND bash ${CMAKE_SOURCE_DIR}/cmake/test_sha256_pin.sh)
endif()
