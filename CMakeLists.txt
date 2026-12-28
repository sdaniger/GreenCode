cmake_minimum_required(VERSION 3.24)
project(GreenCode VERSION 0.2.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(APPLE)
    enable_language(OBJCXX)
    set(CMAKE_OBJCXX_STANDARD 20)
    set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
endif()

execute_process(
    COMMAND git rev-parse HEAD
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    OUTPUT_VARIABLE GREENCODE_GIT_COMMIT
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
)
if(NOT GREENCODE_GIT_COMMIT)
    set(GREENCODE_GIT_COMMIT "unknown")
endif()

find_package(Threads REQUIRED)
find_package(CURL REQUIRED)
find_package(SQLite3 REQUIRED)

# Find OpenSSL explicitly on every platform. Apple does not ship OpenSSL
# headers, so prefer the standard Homebrew prefix locations when the
# caller has not supplied OPENSSL_ROOT_DIR. Non-Apple core crypto still
# requires OpenSSL; Apple can fall back to the plain-HTTP TLS stub.
if(APPLE AND NOT OPENSSL_ROOT_DIR)
    foreach(_gc_openssl_root
            /opt/homebrew/opt/openssl@3
            /opt/homebrew/opt/openssl
            /usr/local/opt/openssl@3
            /usr/local/opt/openssl)
        if(EXISTS "${_gc_openssl_root}/include/openssl/ssl.h")
            set(OPENSSL_ROOT_DIR "${_gc_openssl_root}")
            break()
        endif()
    endforeach()
endif()
find_package(OpenSSL 1.1.0 MODULE QUIET)
if(NOT APPLE AND NOT OpenSSL_FOUND)
    message(FATAL_ERROR "OpenSSL >= 1.1.0 is required on non-Apple platforms")
endif()
if(APPLE AND NOT OpenSSL_FOUND)
    message(WARNING "OpenSSL >= 1.1.0 was not found; GreenCode serve TLS is disabled (plain HTTP only). Set OPENSSL_ROOT_DIR to an OpenSSL installation to enable HTTPS.")
endif()

# ---------------------------------------------------------------------------
# Compiler flags & LTO / dead-stripping for minimal binary & memory footprint
# ---------------------------------------------------------------------------
add_library(greencode_build_opts INTERFACE)
# Compile and link one explicit TLS mode through the common interface. Both
# greencode-cli and greencode_tests inherit these settings via greencode_core;
# the test translation unit includes serve.cpp and must never probe a different
# mode from the CLI. Headers and libraries therefore always travel together.
if(OpenSSL_FOUND)
    target_compile_definitions(greencode_build_opts INTERFACE GREENCODE_TLS_USE_OPENSSL=1)
    target_link_libraries(greencode_build_opts INTERFACE OpenSSL::SSL OpenSSL::Crypto)
else()
    target_compile_definitions(greencode_build_opts INTERFACE GREENCODE_TLS_USE_OPENSSL=0)
endif()
target_include_directories(greencode_build_opts INTERFACE "${CMAKE_SOURCE_DIR}/include")
target_compile_definitions(greencode_build_opts INTERFACE
    GREENCODE_VERSION="${PROJECT_VERSION}"
    GREENCODE_BUILD_COMMIT="${GREENCODE_GIT_COMMIT}"
    GREENCODE_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
)
target_compile_options(greencode_build_opts INTERFACE
    -Wall
    -Wextra
    -Wno-unused-parameter
    $<$<CONFIG:Release>:-O3>
)

if(CMAKE_BUILD_TYPE STREQUAL "Release" OR DEFINED CMAKE_CONFIGURATION_TYPES)
    if(APPLE)
        target_compile_options(greencode_build_opts INTERFACE $<$<CONFIG:Release>:-flto=thin>)
        target_link_options(greencode_build_opts INTERFACE $<$<CONFIG:Release>:-flto=thin -Wl,-dead_strip>)
    else()
        target_link_options(greencode_build_opts INTERFACE $<$<CONFIG:Release>:-Wl,--gc-sections>)
    endif()
endif()

# ---------------------------------------------------------------------------
# greencode_core: zero-GUI agent engine, providers, tools, sessions, git, db
# ---------------------------------------------------------------------------
set(GREENCODE_CORE_SOURCES
    src/core/json.cpp
    src/core/toml.cpp
    src/core/crypto.cpp
    src/core/config.cpp
    src/core/auth.cpp
    src/core/session.cpp
    src/core/side_chat.cpp
    src/core/git.cpp
    src/core/pr_watch.cpp
    src/core/workspace_meta.cpp
    src/core/task_delegation.cpp
    src/core/provider/http.cpp
    src/core/provider/anthropic.cpp
    src/core/provider/openai.cpp
    src/core/provider/mistral.cpp
    src/core/provider/gemini.cpp
    src/core/provider/acp.cpp
    src/core/provider/external_cli.cpp
    src/core/provider/registry.cpp
    src/core/provider/compact.cpp
    src/core/tools/registry.cpp
    src/core/tools/fs_tools.cpp
    src/core/tools/bash.cpp
    src/core/tools/search.cpp
    src/core/tools/web.cpp
    src/core/tools/mcp.cpp
    src/core/tools/lsp.cpp
    src/core/tools/sandbox.cpp
    src/core/tools/computer.cpp
    src/core/agent/permission.cpp
    src/core/agent/context.cpp
    src/core/agent/agent_loop.cpp
    src/core/agent/slash_commands.cpp
    src/core/agent/orchestrator.cpp
    src/core/agent/workflow.cpp
    src/core/agent/triage.cpp
    src/core/agent/helper_bridge.cpp
    src/core/config_edit.cpp
    src/core/export.cpp
    src/core/guest_links.cpp
    src/core/monitors.cpp
    src/core/hubs.cpp
)

if(APPLE)
    list(APPEND GREENCODE_CORE_SOURCES src/core/tools/computer_macos.mm)
    set_source_files_properties(src/core/tools/computer_macos.mm PROPERTIES
        COMPILE_FLAGS "-fobjc-arc"
    )
else()
    list(APPEND GREENCODE_CORE_SOURCES src/core/tools/computer_stub.cpp)
endif()

add_library(greencode_core STATIC ${GREENCODE_CORE_SOURCES})
target_link_libraries(greencode_core
    PUBLIC
        greencode_build_opts
        Threads::Threads
        CURL::libcurl
        SQLite3::SQLite3
)
if(APPLE)
    target_link_libraries(greencode_core PUBLIC
        "-framework Security"
        "-framework CoreFoundation"
        "-framework Foundation"
        "-framework ApplicationServices"
        "-framework CoreGraphics"
        "-framework ImageIO"
        "-framework AppKit"
        "-framework UniformTypeIdentifiers"
        "-framework ScreenCaptureKit"
    )
endif()

# ---------------------------------------------------------------------------
# greencode-cli: headless runner, ANSI/VT TUI, ACP & MCP servers
# ---------------------------------------------------------------------------
set(GREENCODE_CLI_SOURCES
    src/cli/main.cpp
    src/cli/pr_watch.cpp
    src/cli/cli_shared.cpp
    src/cli/headless.cpp
    src/cli/tui.cpp
    src/cli/acp_server.cpp
    src/cli/mcp_server.cpp
    src/cli/mcp_computer.cpp
    src/cli/mcp_helpers.cpp
    src/cli/subcommands.cpp
    src/cli/serve.cpp
    src/cli/service.cpp
    src/cli/side_chat.cpp
    src/cli/monitors.cpp
    src/cli/hubs.cpp
)

add_executable(greencode-cli ${GREENCODE_CLI_SOURCES})
target_link_libraries(greencode-cli PRIVATE greencode_core)

# ---------------------------------------------------------------------------
# greencode_ui_engine: GPUI-class Metal + CoreText + AppKit 2D GPU engine
# ---------------------------------------------------------------------------
set(GREENCODE_UI_ENGINE_SOURCES
    src/ui/engine/arena.cpp
    src/ui/engine/theme.cpp
    src/ui/engine/font_atlas.cpp
    src/ui/engine/icons.cpp
    src/ui/engine/renderer.cpp
)

if(APPLE)
    list(APPEND GREENCODE_UI_ENGINE_SOURCES src/ui/engine/platform_macos.mm)
    set_source_files_properties(src/ui/engine/platform_macos.mm PROPERTIES
        COMPILE_FLAGS "-fobjc-arc"
    )
else()
    list(APPEND GREENCODE_UI_ENGINE_SOURCES src/ui/engine/platform_stub.cpp)
endif()

add_library(greencode_ui_engine STATIC ${GREENCODE_UI_ENGINE_SOURCES})
target_link_libraries(greencode_ui_engine PUBLIC greencode_core)
if(APPLE)
    target_link_libraries(greencode_ui_engine PUBLIC
        "-framework AppKit"
        "-framework AVFoundation"
        "-framework AVKit"
        "-framework Metal"
        "-framework QuartzCore"
        "-framework CoreText"
        "-framework CoreGraphics"
        "-framework Foundation"
        "-framework UniformTypeIdentifiers"
        "-framework WebKit"
    )
endif()

# ---------------------------------------------------------------------------
# greencode: Synara-style native C++20 Metal desktop app
# ---------------------------------------------------------------------------
set(GREENCODE_UI_SOURCES
    src/ui/main.cpp
    src/ui/shell/app_state.cpp
    src/ui/shell/pr_watch_desktop.cpp
    src/ui/shell/top_strip.cpp
    src/ui/shell/rail.cpp
    src/ui/shell/sidebar.cpp
    src/ui/shell/palette.cpp
    src/ui/shell/capture_scene.cpp
    src/ui/shell/toasts.cpp
    src/ui/shell/shortcuts_modal.cpp
    src/ui/chat/markdown.cpp
    src/ui/chat/transcript.cpp
    src/ui/chat/work_log.cpp
    src/ui/chat/composer.cpp
    src/ui/chat/model_picker.cpp
    src/ui/chat/chat_view.cpp
    src/ui/chat/selection.cpp
    src/ui/chat/find.cpp
    src/ui/inspector/pty.cpp
    src/ui/inspector/vt100.cpp
    src/ui/inspector/terminal_view.cpp
    src/ui/inspector/file_explorer.cpp
    src/ui/inspector/diff_viewer.cpp
    src/ui/inspector/source_control.cpp
    src/ui/inspector/file_preview.cpp
    src/ui/inspector/inspector_dock.cpp
    src/ui/routes/settings_view.cpp
    src/ui/routes/secondary_views.cpp
)

add_executable(greencode ${GREENCODE_UI_SOURCES})
target_link_libraries(greencode PRIVATE greencode_ui_engine greencode_core)

# ---------------------------------------------------------------------------
# greencode_tests: unit & integration tests
# ---------------------------------------------------------------------------
enable_testing()
add_executable(greencode_tests
    tests/greencode_tests.cpp
    src/ui/shell/pr_watch_desktop.cpp
    src/ui/inspector/pty.cpp
    src/ui/inspector/terminal_view.cpp
    src/ui/inspector/file_explorer.cpp
    src/ui/inspector/diff_viewer.cpp
    src/ui/inspector/source_control.cpp
    src/ui/inspector/file_preview.cpp
    src/ui/inspector/inspector_dock.cpp
)
target_link_libraries(greencode_tests PRIVATE greencode_ui_engine greencode_core)
add_dependencies(greencode_tests greencode-cli)  # the orchestration test starts it
foreach(shard RANGE 3)
    add_test(NAME greencode_tests_${shard} COMMAND greencode_tests)
    set_tests_properties(greencode_tests_${shard} PROPERTIES ENVIRONMENT "GC_TEST_SHARD=${shard}/4")
endforeach()

# AppState's real integration references the project picker and shell views.
# Link the same UI sources as the app (minus main) rather than maintaining a
# fragile subset that fails only at link time.
set(GREENCODE_UI_TEST_SOURCES ${GREENCODE_UI_SOURCES})
list(REMOVE_ITEM GREENCODE_UI_TEST_SOURCES src/ui/main.cpp)
add_executable(greencode_pr_watch_desktop_tests
    tests/pr_watch_desktop_tests.cpp
    ${GREENCODE_UI_TEST_SOURCES}
)
target_link_libraries(greencode_pr_watch_desktop_tests PRIVATE greencode_ui_engine greencode_core)
add_test(NAME greencode_pr_watch_desktop_tests COMMAND greencode_pr_watch_desktop_tests)
