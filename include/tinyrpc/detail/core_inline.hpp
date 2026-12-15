#ifndef TINYRPC_DETAIL_CORE_INLINE_HPP
#define TINYRPC_DETAIL_CORE_INLINE_HPP

// The one word that makes the two delivery modes the same source.
//
// Every definition that used to sit in a public header now lives in a
// `detail/*_impl.hpp`, written once, prefixed with TINYRPC_CORE_INLINE:
//
//   * with TINYRPC_HEADER_ONLY the macro is `inline`, the public header includes the
//     implementation at its end, and a consumer needs nothing but the include tree;
//   * otherwise the macro is empty, exactly one translation unit in `libtinyrpc.a`
//     includes the same file, and the definition reaches the consumer through the
//     archive.
//
// There is one copy of each body either way, so the two paths cannot drift. What can
// drift is a body that loses its inline and is then included twice, which is why the
// header-only path is built from two translation units in CI: a single unit would never
// produce the duplicate symbol.
#if defined(TINYRPC_HEADER_ONLY) && defined(TINYRPC_COMPILED_LIBRARY)
#error "TINYRPC_HEADER_ONLY and TINYRPC_COMPILED_LIBRARY select different delivery modes"
#endif

#if defined(TINYRPC_HEADER_ONLY)
#define TINYRPC_CORE_INLINE inline
#else
#define TINYRPC_CORE_INLINE
#endif

#endif  // TINYRPC_DETAIL_CORE_INLINE_HPP