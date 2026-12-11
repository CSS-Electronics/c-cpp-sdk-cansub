# SPDX-License-Identifier: MIT

# The static libraries link Threads::Threads on POSIX, see src/CMakeLists.txt and glue/CMakeLists.txt.
include(CMakeFindDependencyMacro)
if(NOT WIN32)
    find_dependency(Threads)
endif()

include(${CMAKE_CURRENT_LIST_DIR}/cansubTargets.cmake)
