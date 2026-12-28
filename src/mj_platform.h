/*
 * mj_platform.h - one place for OS differences: feature-test macros must
 * be defined before any system header, shared-library extension, and the
 * anonymous-mmap flag spelling (MAP_ANONYMOUS on Linux, MAP_ANON on
 * macOS/BSD). Include this FIRST in every translation unit that touches
 * POSIX APIs; it is a no-op on Windows.
 */
#ifndef MJ_PLATFORM_H
#define MJ_PLATFORM_H

#if !defined(_WIN32)
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#  if defined(__linux__) && !defined(_DEFAULT_SOURCE)
#    define _DEFAULT_SOURCE 1
#  endif
#  if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#    define _DARWIN_C_SOURCE 1
#  endif
#endif

#if defined(_WIN32)
#  define MJ_SHLIB_EXT ".dll"
#elif defined(__APPLE__)
#  define MJ_SHLIB_EXT ".dylib"
#else
#  define MJ_SHLIB_EXT ".so"
#endif

#if !defined(_WIN32)
#  include <sys/mman.h>
#  if defined(MAP_ANONYMOUS)
#    define MJ_MAP_ANON MAP_ANONYMOUS
#  elif defined(MAP_ANON)
#    define MJ_MAP_ANON MAP_ANON
#  else
#    define MJ_MAP_ANON 0
#  endif
#  if defined(__APPLE__) && defined(MAP_JIT)
#    define MJ_MAP_JIT MAP_JIT
#  else
#    define MJ_MAP_JIT 0
#  endif
#endif

#endif /* MJ_PLATFORM_H */
