// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef DORIAX_EXPORT_H
#define DORIAX_EXPORT_H

#if defined(_WIN32)
    #ifdef DORIAX_SHARED
        #ifdef DORIAX_EXPORTS
            #define DORIAX_API __declspec(dllexport)
        #else
            #define DORIAX_API __declspec(dllimport)
        #endif
    #else
        #define DORIAX_API
    #endif
#else
    #define DORIAX_API
#endif

// for small functions of the loops over every entity
#if defined(_MSC_VER)
    #define DORIAX_FORCE_INLINE __forceinline
#else
    #define DORIAX_FORCE_INLINE inline __attribute__((always_inline))
#endif

#endif // DORIAX_EXPORT_H