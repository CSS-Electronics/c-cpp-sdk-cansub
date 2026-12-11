# SPDX-License-Identifier: MIT

cmake_minimum_required(VERSION 3.27)

project(cansub)

option(CANSUB_INSTALL "Generate the install rules and the CMake package for find_package(cansub)" ON)
if (CANSUB_INSTALL)
    include(GNUInstallDirs)
endif ()

add_subdirectory(src)

# Optional socket glue: owns the sockets and an I/O thread for hosts that do not want to drive the transports.
if (WIN32 OR (UNIX AND NOT APPLE))
    set(CANSUB_SOCKET_GLUE_DEFAULT ON)
else ()
    set(CANSUB_SOCKET_GLUE_DEFAULT OFF)
endif ()
option(CANSUB_BUILD_SOCKET_GLUE "Build the socket glue library (cansub::cansub_socket_glue)" ${CANSUB_SOCKET_GLUE_DEFAULT})

if (CANSUB_BUILD_SOCKET_GLUE)
    add_subdirectory(glue)
endif ()

# CMake package: find_package(cansub) provides the same cansub:: targets as add_subdirectory() or FetchContent.
if (CANSUB_INSTALL)
    set(CANSUB_CMAKE_INSTALL_DIR ${CMAKE_INSTALL_LIBDIR}/cmake/cansub)
    install(EXPORT cansubTargets NAMESPACE cansub:: DESTINATION ${CANSUB_CMAKE_INSTALL_DIR})
    install(FILES cmake/cansubConfig.cmake DESTINATION ${CANSUB_CMAKE_INSTALL_DIR})
    install(FILES LICENSE THIRD_PARTY_NOTICES.md DESTINATION ${CMAKE_INSTALL_DATAROOTDIR}/doc/cansub)
endif ()
