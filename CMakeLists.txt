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

include(GNUInstallDirs)
find_package(Threads REQUIRED)

# Configuration directory: /etc/mcp-proxy-server for a /usr prefix,
# <prefix>/etc/mcp-proxy-server otherwise.
set(MCP_PROXY_CONFDIR "${CMAKE_INSTALL_FULL_SYSCONFDIR}/mcp-proxy-server" CACHE PATH
    "Configuration directory of mcp-proxy-server")
set(MCP_PROXY_UPLOAD_DIR "${CMAKE_INSTALL_FULL_LOCALSTATEDIR}/lib/mcp-proxy-server/uploads" CACHE PATH
    "Where mcp-proxy-server stores the files uploaded by clients")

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
    src/common/crypto.cpp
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
if(NOT WIN32)
    target_compile_definitions(mcp-proxy-server PRIVATE
        MCP_PROXY_DEFAULT_CONFIG="${MCP_PROXY_CONFDIR}/mcp-proxy-server.json")
endif()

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

install(TARGETS mcp-proxy-server mcp-proxy-client RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

# Administration scripts and the configuration directory (POSIX systems).
set(MCP_PROXY_BINDIR "${CMAKE_INSTALL_FULL_BINDIR}")
set(MCP_PROXY_SCRIPTS mcp-proxy-services mcp-proxy-keygen mcp-proxy-gen-tls)
foreach(script IN LISTS MCP_PROXY_SCRIPTS)
    configure_file(scripts/${script}.in ${CMAKE_CURRENT_BINARY_DIR}/${script} @ONLY
        FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
endforeach()
if(NOT WIN32)
    foreach(script IN LISTS MCP_PROXY_SCRIPTS)
        install(PROGRAMS ${CMAKE_CURRENT_BINARY_DIR}/${script} DESTINATION ${CMAKE_INSTALL_SBINDIR})
    endforeach()
    configure_file(etc/mcp-proxy-server.json.in ${CMAKE_CURRENT_BINARY_DIR}/mcp-proxy-server.json @ONLY)
    install(FILES ${CMAKE_CURRENT_BINARY_DIR}/mcp-proxy-server.json DESTINATION ${MCP_PROXY_CONFDIR})
    # *.json.in services get the installation paths (e.g. the upload directory).
    install(DIRECTORY etc/mcp-available.d DESTINATION ${MCP_PROXY_CONFDIR} PATTERN "*.in" EXCLUDE)
    file(GLOB _service_templates RELATIVE ${CMAKE_CURRENT_SOURCE_DIR}/etc/mcp-available.d
         ${CMAKE_CURRENT_SOURCE_DIR}/etc/mcp-available.d/*.json.in)
    foreach(_t IN LISTS _service_templates)
        string(REGEX REPLACE "\\.in$" "" _out "${_t}")
        configure_file(etc/mcp-available.d/${_t} ${CMAKE_CURRENT_BINARY_DIR}/mcp-available.d/${_out} @ONLY)
        install(FILES ${CMAKE_CURRENT_BINARY_DIR}/mcp-available.d/${_out} DESTINATION ${MCP_PROXY_CONFDIR}/mcp-available.d)
    endforeach()
    install(DIRECTORY DESTINATION ${MCP_PROXY_CONFDIR}/mcp-enabled.d)
    install(DIRECTORY DESTINATION ${MCP_PROXY_UPLOAD_DIR}
        DIRECTORY_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE)
endif()

if(MCP_PROXY_BUILD_TESTS)
    enable_testing()
    find_package(Python3 COMPONENTS Interpreter)
endif()
if(MCP_PROXY_BUILD_TESTS AND Python3_FOUND)
    set(MCP_PROXY_TEST_ARGS)
    if(NOT WIN32)
        list(APPEND MCP_PROXY_TEST_ARGS --scripts-dir ${CMAKE_CURRENT_BINARY_DIR})
    endif()
    if(NOT MCP_PROXY_WITH_TLS)
        list(APPEND MCP_PROXY_TEST_ARGS --no-tls)
    endif()
    add_test(NAME e2e
        COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tests/e2e_test.py
                --server $<TARGET_FILE:mcp-proxy-server>
                --client $<TARGET_FILE:mcp-proxy-client>
                ${MCP_PROXY_TEST_ARGS})
endif()
