cmake_minimum_required(VERSION 3.20)
# SPDX-License-Identifier: AGPL-3.0-or-later
project(mcp_proxy VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release)
endif()

option(MCP_PROXY_WITH_TLS "Enable HTTPS (client and server) through OpenSSL" ON)
option(MCP_PROXY_USE_SYSTEM_DEPS "Use installed nlohmann_json and cpp-httplib instead of downloading them" OFF)
option(MCP_PROXY_STATIC "Link the executables statically (MinGW only)" ON)
option(MCP_PROXY_BUILD_TESTS "Register the end-to-end test (needs Python 3)" ON)

find_package(Threads REQUIRED)

if(MCP_PROXY_WITH_TLS)
    if(MINGW AND MCP_PROXY_STATIC)
        set(OPENSSL_USE_STATIC_LIBS TRUE)
    endif()
    find_package(OpenSSL 3.0)
    if(NOT OpenSSL_FOUND)
        message(WARNING "OpenSSL not found: building without HTTPS support")
        set(MCP_PROXY_WITH_TLS OFF)
    endif()
endif()

if(MCP_PROXY_USE_SYSTEM_DEPS)
    find_package(nlohmann_json 3.11 REQUIRED)
    find_package(httplib REQUIRED)
    set(MCP_PROXY_HTTPLIB_TARGET httplib::httplib)
    # A compiled cpp-httplib (as distributions ship it) has HTTPS only if it
    # was itself built with OpenSSL.
    if(MCP_PROXY_WITH_TLS AND NOT HTTPLIB_IS_USING_OPENSSL)
        message(FATAL_ERROR "the installed cpp-httplib has no OpenSSL support: "
                            "rebuild it with OpenSSL or pass -DMCP_PROXY_WITH_TLS=OFF")
    endif()
else()
    include(FetchContent)
    FetchContent_Declare(nlohmann_json
        URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
        URL_HASH SHA256=d6c65aca6b1ed68e7a182f4757257b107ae403032760ed6ef121c9d55e81757d
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
    FetchContent_Declare(cpp_httplib
        URL https://github.com/yhirose/cpp-httplib/archive/refs/tags/v0.18.3.tar.gz
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
    FetchContent_MakeAvailable(nlohmann_json)
    # Only the single header of cpp-httplib is used: TLS is wired up below.
    FetchContent_GetProperties(cpp_httplib)
    if(NOT cpp_httplib_POPULATED)
        if(POLICY CMP0169)
            cmake_policy(SET CMP0169 OLD)
        endif()
        FetchContent_Populate(cpp_httplib)
    endif()
    add_library(mcp_httplib INTERFACE)
    target_include_directories(mcp_httplib SYSTEM INTERFACE ${cpp_httplib_SOURCE_DIR})
    set(MCP_PROXY_HTTPLIB_TARGET mcp_httplib)
endif()

add_library(mcp_common STATIC
    src/common/log.cpp
    src/common/process.cpp
    src/common/url.cpp
)
target_include_directories(mcp_common PUBLIC src)
target_link_libraries(mcp_common PUBLIC nlohmann_json::nlohmann_json ${MCP_PROXY_HTTPLIB_TARGET} Threads::Threads)
target_compile_definitions(mcp_common PUBLIC
    MCP_PROXY_VERSION="${PROJECT_VERSION}"
    CPPHTTPLIB_THREAD_POOL_COUNT=16)
if(WIN32)
    target_compile_definitions(mcp_common PUBLIC WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
    target_link_libraries(mcp_common PUBLIC ws2_32)
endif()
if(MCP_PROXY_WITH_TLS)
    target_compile_definitions(mcp_common PUBLIC CPPHTTPLIB_OPENSSL_SUPPORT)
    target_link_libraries(mcp_common PUBLIC OpenSSL::SSL OpenSSL::Crypto)
    if(WIN32)
        target_link_libraries(mcp_common PUBLIC crypt32 ws2_32 bcrypt)
    endif()
endif()
if(MSVC)
    target_compile_options(mcp_common PUBLIC /W4 /utf-8 /bigobj)
else()
    target_compile_options(mcp_common PUBLIC -Wall -Wextra -Wno-unused-parameter)
    if(MINGW)
        target_compile_options(mcp_common PUBLIC -Wa,-mbig-obj)
    endif()
endif()

add_executable(mcp-proxy-server
    src/server/main.cpp
    src/server/registry.cpp
    src/server/upstream.cpp
)
target_link_libraries(mcp-proxy-server PRIVATE mcp_common)

add_executable(mcp-proxy-client
    src/client/main.cpp
    src/client/proxy_client.cpp
    src/client/remote_api.cpp
)
target_link_libraries(mcp-proxy-client PRIVATE mcp_common)

if(MINGW AND MCP_PROXY_STATIC)
    target_link_options(mcp-proxy-server PRIVATE -static)
    target_link_options(mcp-proxy-client PRIVATE -static)
endif()

install(TARGETS mcp-proxy-server mcp-proxy-client RUNTIME DESTINATION bin)

if(MCP_PROXY_BUILD_TESTS)
    enable_testing()
    find_package(Python3 COMPONENTS Interpreter)
endif()
if(MCP_PROXY_BUILD_TESTS AND Python3_FOUND)
    add_test(NAME e2e
        COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tests/e2e_test.py
                --server $<TARGET_FILE:mcp-proxy-server>
                --client $<TARGET_FILE:mcp-proxy-client>)
endif()
