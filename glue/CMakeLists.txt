# SPDX-License-Identifier: MIT

project(cansub_socket_glue C)

# Global config.
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_C_VISIBILITY_PRESET hidden)

# Enforce C11 standard.
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

# mdns is a single header, so only its folder is added as an include path. Its own CMake project is left out, as it
# would also build its example and install the header and its package files along with this project.
set(MDNS_INCLUDE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/mdns-a569c4759bd47e0f2a7bfc4d4c19620445782806)

set(LIBRARY_SOURCE_FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cansub_socket_glue.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cansub_socket_glue_helpers.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/cansub_socket_glue_scan.c
)

set(LIBRARY_INCLUDE_DIRS
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

# Glue version from CANSUB_SOCKET_GLUE_VERSION in the public header (CALVER: 0xYYYYMMDD as 16.8.8 bits). The glue has a
# version of its own, see glue/README.md.
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/include/cansub/cansub_socket_glue.h" _cansub_socket_glue_version_line
        REGEX "^#define CANSUB_SOCKET_GLUE_VERSION 0x[0-9A-Fa-f]+$")
string(REGEX REPLACE "^#define CANSUB_SOCKET_GLUE_VERSION (0x[0-9A-Fa-f]+)$" "\\1" _cansub_socket_glue_version_hex "${_cansub_socket_glue_version_line}")
math(EXPR CANSUB_SOCKET_GLUE_VERSION_YEAR  "(${_cansub_socket_glue_version_hex} >> 16) & 0xFFFF")
math(EXPR CANSUB_SOCKET_GLUE_VERSION_MONTH "(${_cansub_socket_glue_version_hex} >> 8) & 0xFF")
math(EXPR CANSUB_SOCKET_GLUE_VERSION_DAY   "${_cansub_socket_glue_version_hex} & 0xFF")
set(CANSUB_SOCKET_GLUE_VERSION_STRING "${CANSUB_SOCKET_GLUE_VERSION_YEAR}.${CANSUB_SOCKET_GLUE_VERSION_MONTH}.${CANSUB_SOCKET_GLUE_VERSION_DAY}")

add_library(cansub_socket_glue STATIC ${LIBRARY_SOURCE_FILES})
add_library(cansub_socket_glue_shared SHARED ${LIBRARY_SOURCE_FILES})

# Public targets. Consumers link against these, all other targets are internal.
add_library(cansub::cansub_socket_glue ALIAS cansub_socket_glue)
add_library(cansub::cansub_socket_glue_shared ALIAS cansub_socket_glue_shared)

# Set common properties for both libraries.
set(CANSUB_SOCKET_GLUE_LIBRARIES cansub_socket_glue cansub_socket_glue_shared)
foreach (lib ${CANSUB_SOCKET_GLUE_LIBRARIES})
    target_include_directories(${lib} PUBLIC ${LIBRARY_INCLUDE_DIRS})
    # SYSTEM keeps the warning flags below off the third-party header.
    target_include_directories(${lib} SYSTEM PRIVATE ${MDNS_INCLUDE_DIR})

    # Strict C11 (-std=c11) hides the POSIX and BSD declarations the glue needs on glibc and musl, e.g. the IFF_* flags
    # in <net/if.h>, and struct ip_mreq and strncasecmp() for mdns.h. Private, so consumers keep their own mode. Other
    # platforms ignore it.
    target_compile_definitions(${lib} PRIVATE _DEFAULT_SOURCE)

    target_compile_options(${lib} PRIVATE $<$<C_COMPILER_ID:GNU,Clang,AppleClang>:-Wall -Wextra -pedantic-errors> $<$<C_COMPILER_ID:MSVC>:/W4>)
    target_link_options(${lib} PRIVATE $<$<PLATFORM_ID:Linux>:LINKER:--no-undefined>)

    if(WIN32)
        target_sources(${lib} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/cansub_socket_glue_win32.c)
        # Keep the Windows headers small and free of the min() and max() macros. Set here and not in the sources, so it
        # also holds for the files that include Winsock through mdns.h first.
        target_compile_definitions(${lib} PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
        # ws2_32 for the sockets, also those of mdns.h. iphlpapi for GetAdaptersAddresses() in the scan.
        target_link_libraries(${lib} PRIVATE ws2_32 iphlpapi)
    else()
        target_sources(${lib} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/cansub_socket_glue_posix.c)
        find_package(Threads REQUIRED)
        target_link_libraries(${lib} PRIVATE Threads::Threads)
    endif()
endforeach ()

# Each glue links the core of the same kind. The shared glue must not embed the static core: Its core functions would
# either be exported a second time (Linux) or not at all (Windows, where the static core defines CANSUB_STATIC), and a
# host would end up with two copies of the core and their separate library state.
target_link_libraries(cansub_socket_glue PUBLIC cansub::cansub)
target_link_libraries(cansub_socket_glue_shared PUBLIC cansub::cansub_shared)

# Export annotations, see CANSUB_SOCKET_GLUE_API.
target_compile_definitions(cansub_socket_glue PUBLIC CANSUB_SOCKET_GLUE_STATIC)
target_compile_definitions(cansub_socket_glue_shared PRIVATE CANSUB_SOCKET_GLUE_BUILDING_SHARED)

set_target_properties(cansub_socket_glue_shared PROPERTIES
    VERSION   ${CANSUB_SOCKET_GLUE_VERSION_STRING}
    SOVERSION ${CANSUB_SOCKET_GLUE_VERSION_STRING}
)

if(CANSUB_INSTALL)
    install(TARGETS cansub_socket_glue cansub_socket_glue_shared EXPORT cansubTargets
        INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    install(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/include/cansub DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    install(FILES THIRD_PARTY_NOTICES.md DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/doc/cansub/glue)
endif()
