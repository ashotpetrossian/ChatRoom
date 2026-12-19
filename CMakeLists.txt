cmake_minimum_required(VERSION 3.24)
project(ChatRoom VERSION 2.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 11)

include(FetchContent)

function(apply_strict_warnings target_name)
    if (MSVC)
        target_compile_options(${target_name} PRIVATE /W4 /permissive- /utf-8)
    else()
        target_compile_options(${target_name} PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endfunction()

# ---------------------------------------------------------------------------
# 1. Standalone Asio (Header-Only Async Networking — Zero Boost Required)
# ---------------------------------------------------------------------------
FetchContent_Declare(
    asio
    URL https://github.com/chriskohlhoff/asio/archive/refs/tags/asio-1-32-0.zip
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_MakeAvailable(asio)

add_library(asio_standalone INTERFACE)
target_include_directories(asio_standalone SYSTEM INTERFACE "${asio_SOURCE_DIR}/asio/include")
target_compile_definitions(asio_standalone INTERFACE
    ASIO_STANDALONE
    ASIO_NO_DEPRECATED
)
if (WIN32)
    target_compile_definitions(asio_standalone INTERFACE
        _WIN32_WINNT=0x0A00
        WIN32_LEAN_AND_MEAN
        NOMINMAX
    )
    target_link_libraries(asio_standalone INTERFACE ws2_32 mswsock)
endif()

# ---------------------------------------------------------------------------
# 2. SQLite3 Amalgamation (Embedded WAL Persistence for Rooms, History & Bans)
# ---------------------------------------------------------------------------
FetchContent_Declare(
    sqlite3_amalgamation
    URL https://www.sqlite.org/2025/sqlite-amalgamation-3500400.zip
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_MakeAvailable(sqlite3_amalgamation)

add_library(sqlite3 STATIC
    "${sqlite3_amalgamation_SOURCE_DIR}/sqlite3.c"
)
target_include_directories(sqlite3 SYSTEM PUBLIC "${sqlite3_amalgamation_SOURCE_DIR}")
target_compile_definitions(sqlite3 PUBLIC
    SQLITE_THREADSAFE=1
    SQLITE_ENABLE_FTS5
)
if (UNIX AND NOT APPLE)
    target_link_libraries(sqlite3 PUBLIC dl pthread)
endif()

# ---------------------------------------------------------------------------
# 3. Core Library: chat_core (Protocol + SQLite3 Store + Async Server/Client)
# ---------------------------------------------------------------------------
add_library(chat_core STATIC
    src/core/protocol.cpp
    src/core/sqlite_store.cpp
    src/core/websocket.cpp
    src/core/server.cpp
    src/core/client.cpp
)
target_include_directories(chat_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
find_package(Threads REQUIRED)
target_link_libraries(chat_core PUBLIC asio_standalone sqlite3 Threads::Threads)
apply_strict_warnings(chat_core)

# ---------------------------------------------------------------------------
# 4. Headless CLI Binaries: chat_server & chat_client
# ---------------------------------------------------------------------------
add_executable(chat_server src/cli/server_main.cpp)
target_link_libraries(chat_server PRIVATE chat_core)
apply_strict_warnings(chat_server)

add_executable(chat_client src/cli/client_main.cpp)
target_link_libraries(chat_client PRIVATE chat_core)
apply_strict_warnings(chat_client)

# ---------------------------------------------------------------------------
# 5. Native Multi-Window Desktop GUIs (Dear ImGui + GLFW + OpenGL3)
#    - chat_server_gui : Interactive Server Control Center & Packet Inspector
#    - chat_client_gui : Multi-Room & DM Chat Client Window
# ---------------------------------------------------------------------------
option(BUILD_GUI "Build native Dear ImGui + GLFW server and client desktop windows" ON)
if (BUILD_GUI)
    find_package(OpenGL REQUIRED)

    set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(GLFW_INSTALL OFF CACHE BOOL "" FORCE)
    if (UNIX AND NOT APPLE)
        set(GLFW_BUILD_WAYLAND OFF CACHE BOOL "" FORCE)
        set(GLFW_BUILD_X11 ON CACHE BOOL "" FORCE)
    endif()

    FetchContent_Declare(
        glfw
        URL https://github.com/glfw/glfw/archive/refs/tags/3.4.zip
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    FetchContent_Declare(
        imgui
        URL https://github.com/ocornut/imgui/archive/refs/tags/v1.91.8.zip
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    FetchContent_MakeAvailable(glfw imgui)

    add_library(imgui_glfw_gl3 STATIC
        "${imgui_SOURCE_DIR}/imgui.cpp"
        "${imgui_SOURCE_DIR}/imgui_draw.cpp"
        "${imgui_SOURCE_DIR}/imgui_tables.cpp"
        "${imgui_SOURCE_DIR}/imgui_widgets.cpp"
        "${imgui_SOURCE_DIR}/backends/imgui_impl_glfw.cpp"
        "${imgui_SOURCE_DIR}/backends/imgui_impl_opengl3.cpp"
    )
    target_include_directories(imgui_glfw_gl3 SYSTEM PUBLIC
        "${imgui_SOURCE_DIR}"
        "${imgui_SOURCE_DIR}/backends"
    )
    target_link_libraries(imgui_glfw_gl3 PUBLIC glfw OpenGL::GL)

    add_library(chat_gui_common STATIC
        src/gui/common/gui_window.cpp
        src/gui/common/process_launcher.cpp
    )
    target_include_directories(chat_gui_common PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src/gui/common")
    target_link_libraries(chat_gui_common PUBLIC chat_core imgui_glfw_gl3)
    apply_strict_warnings(chat_gui_common)

    add_executable(chat_server_gui
        src/gui/server_app/main.cpp
        src/gui/server_app/server_view.cpp
    )
    target_link_libraries(chat_server_gui PRIVATE chat_gui_common)
    apply_strict_warnings(chat_server_gui)

    add_executable(chat_client_gui
        src/gui/client_app/main.cpp
        src/gui/client_app/client_view.cpp
    )
    target_link_libraries(chat_client_gui PRIVATE chat_gui_common)
    apply_strict_warnings(chat_client_gui)
endif()

# ---------------------------------------------------------------------------
# 6. GoogleTest Suite: chat_tests
# ---------------------------------------------------------------------------
option(BUILD_TESTING "Build GoogleTest suite" ON)
if (BUILD_TESTING)
    enable_testing()
    set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
    FetchContent_Declare(
        googletest
        URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.zip
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    FetchContent_MakeAvailable(googletest)

    add_executable(chat_tests
        tests/protocol_test.cpp
        tests/sqlite_store_test.cpp
        tests/websocket_test.cpp
        tests/server_client_test.cpp
        tests/stress_test.cpp
    )
    target_link_libraries(chat_tests PRIVATE chat_core GTest::gtest_main)
    apply_strict_warnings(chat_tests)

    include(GoogleTest)
    gtest_discover_tests(chat_tests)
endif()
