cmake_minimum_required(VERSION 3.20)
if(POLICY CMP0091)
    cmake_policy(SET CMP0091 NEW)
endif()
if(POLICY CMP0141)
    cmake_policy(SET CMP0141 NEW)
endif()
set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT "Embedded" CACHE STRING "" FORCE)
project(PetrelMesh VERSION 0.9.1 LANGUAGES CXX)
set(PETRELMESH_VERSION "${PROJECT_VERSION}-beta")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(WIN32)
    set(DEFAULT_FB_INCLUDE "C:/Program Files/Firebird/Firebird_5_0/include")
else()
    if(EXISTS "/usr/include/firebird/Interface.h")
        set(DEFAULT_FB_INCLUDE "/usr/include")
    elseif(EXISTS "/opt/firebird/include/firebird/Interface.h")
        set(DEFAULT_FB_INCLUDE "/opt/firebird/include")
    else()
        set(DEFAULT_FB_INCLUDE "/usr/include")
    endif()
endif()

set(FIREBIRD_INCLUDE_DIR "${DEFAULT_FB_INCLUDE}" CACHE PATH "Headers of Firebird 4 or later")

if(NOT EXISTS "${FIREBIRD_INCLUDE_DIR}/firebird/Interface.h")
    message(FATAL_ERROR "Firebird Interface.h not found in FIREBIRD_INCLUDE_DIR='${FIREBIRD_INCLUDE_DIR}'")
endif()
file(STRINGS "${FIREBIRD_INCLUDE_DIR}/firebird/IdlFbInterfaces.h" FB_HAS_INT128 REGEX "class IInt128 " LIMIT_COUNT 1)
if(NOT FB_HAS_INT128)
    message(FATAL_ERROR "The headers in '${FIREBIRD_INCLUDE_DIR}' are older than Firebird 4: they lack INT128, DECFLOAT and time zones")
endif()

if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

add_library(petrelmesh_core STATIC
    src/core/json.cpp
    src/core/config.cpp
    src/core/logger.cpp
    src/core/messages.cpp
    src/fb/fb_library.cpp
    src/fb/fb_values.cpp
    src/fb/fb_connection.cpp
    src/fb/fb_metadata.cpp
    src/schema/sql_name.cpp
    src/schema/row_key.cpp
    src/schema/control_schema.cpp
    src/schema/capture.cpp
    src/schema/schema_audit.cpp
    src/schema/permissions.cpp
    src/engine/db_session.cpp
    src/engine/schema_mapping.cpp
    src/engine/link_plan.cpp
    src/engine/node_state.cpp
    src/engine/row_json.cpp
    src/engine/link_cycle.cpp
    src/engine/compare.cpp
    src/engine/pair_sync.cpp
    src/engine/purge.cpp
    src/engine/node_admin.cpp
    src/engine/pair_claim.cpp
    src/engine/node_worker.cpp
    src/engine/link_worker.cpp
    src/engine/coordinator.cpp
    src/web/http_server.cpp
    src/service/win_service.cpp
)

target_compile_definitions(petrelmesh_core PUBLIC PETRELMESH_VERSION="${PETRELMESH_VERSION}")

target_include_directories(petrelmesh_core
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${FIREBIRD_INCLUDE_DIR}
)

if(MSVC)
    target_compile_options(petrelmesh_core PUBLIC /W4 /utf-8 /EHsc /permissive-)
    target_compile_definitions(petrelmesh_core PUBLIC
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _CRT_SECURE_NO_WARNINGS
    )
else()
    target_compile_options(petrelmesh_core PUBLIC -Wall -Wextra -Wpedantic)
endif()

if(WIN32)
    target_link_libraries(petrelmesh_core PUBLIC ws2_32 advapi32)
else()
    target_link_libraries(petrelmesh_core PUBLIC dl pthread)
endif()

if(WIN32)
    add_executable(petrelmesh src/main.cpp src/tray/petrelmesh.rc)
    target_link_libraries(petrelmesh PRIVATE petrelmesh_core)

    add_executable(petrelmesh-tray WIN32 src/tray/tray_main.cpp src/tray/petrelmesh.rc)
    target_link_libraries(petrelmesh-tray PRIVATE petrelmesh_core shell32 user32)
else()
    add_executable(petrelmesh src/main.cpp)
    target_link_libraries(petrelmesh PRIVATE petrelmesh_core)
endif()

enable_testing()

add_executable(petrelmesh_unit_tests tests/test_main.cpp)
target_link_libraries(petrelmesh_unit_tests PRIVATE petrelmesh_core)
add_test(NAME unit_tests COMMAND petrelmesh_unit_tests)

add_executable(petrelmesh_replication_tests tests/test_replication_fb.cpp)
target_link_libraries(petrelmesh_replication_tests PRIVATE petrelmesh_core)
add_test(NAME replication_tests COMMAND petrelmesh_replication_tests)

add_executable(petrelmesh_tools_tests tests/test_tools_fb.cpp)
target_link_libraries(petrelmesh_tools_tests PRIVATE petrelmesh_core)
add_test(NAME tools_tests COMMAND petrelmesh_tools_tests)

# A randomized model of the replication algorithm, without Firebird. Built on demand and not part of ctest.
add_executable(petrelmesh_model EXCLUDE_FROM_ALL tests/model.cpp)
