# Static x86-64 uniOS C11 toolchain. Use the copy in <sysroot>/share/cmake,
# or pass -DUNIOS_SYSROOT=/absolute/sysroot when using the source-tree copy.
if(NOT UNIOS_SYSROOT)
    get_filename_component(_UNIOS_STAGED_SYSROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
    if(EXISTS "${_UNIOS_STAGED_SYSROOT}/bin/x86_64-unios-cc")
        set(UNIOS_SYSROOT "${_UNIOS_STAGED_SYSROOT}")
    endif()
endif()
if(NOT UNIOS_SYSROOT OR NOT EXISTS "${UNIOS_SYSROOT}/lib/crt0.o")
    message(FATAL_ERROR "UNIOS_SYSROOT must name a staged uniOS sysroot containing lib/crt0.o")
endif()
get_filename_component(UNIOS_SYSROOT "${UNIOS_SYSROOT}" ABSOLUTE)

set(CMAKE_SYSTEM_NAME uniOS)
set(CMAKE_SYSTEM_PROCESSOR x86_64)
set(CMAKE_SYSROOT "${UNIOS_SYSROOT}")
set(CMAKE_C_COMPILER "${UNIOS_SYSROOT}/bin/x86_64-unios-cc")
set(CMAKE_AR "${UNIOS_SYSROOT}/bin/x86_64-unios-ar")
set(CMAKE_RANLIB "${UNIOS_SYSROOT}/bin/x86_64-unios-ranlib")
set(CMAKE_STRIP "${UNIOS_SYSROOT}/bin/x86_64-unios-strip")

# Compiler detection must not execute target programs. Static-library try
# compiles also avoid depending on a dynamic loader that uniOS does not have.
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
set(CMAKE_C_FLAGS_INIT "-std=c11")
set(CMAKE_EXE_LINKER_FLAGS_INIT "-static")
set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
set(BUILD_SHARED_LIBS OFF CACHE BOOL "uniOS currently supports static libraries only" FORCE)
set_property(GLOBAL PROPERTY TARGET_SUPPORTS_SHARED_LIBS FALSE)

set(CMAKE_FIND_ROOT_PATH "${UNIOS_SYSROOT}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
