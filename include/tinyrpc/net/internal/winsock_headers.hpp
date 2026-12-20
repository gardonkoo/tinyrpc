#ifndef TINYRPC_NET_WINSOCK_HEADERS_HPP
#define TINYRPC_NET_WINSOCK_HEADERS_HPP

#include "tinyrpc/net/internal/io_backend.hpp"

#include <cstdint>

#if defined(TINYRPC_IO_WINSOCK)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

// Cygwin's POSIX unistd.h declares gethostname(char*, size_t), while the
// bundled w32api winsock2.h declares the Winsock gethostname(char*, int).
// Rename the Winsock declaration while parsing the header so both can coexist
// in one translation unit; the IOCP backend does not call Winsock gethostname.
#if defined(__CYGWIN__)
#define gethostname __tinyrpc_winsock_gethostname
#endif

// clang-format off
#if defined(__CYGWIN__)
#include <mswsock.h>
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#else
// Winsock2 must precede windows.h so windows.h does not pull in winsock.h.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <mswsock.h>
#endif
// clang-format on

#if defined(__CYGWIN__)
#undef gethostname
#endif

namespace tinyrpc::net::internal {
// Winsock APIs use a 32-bit unsigned long; Cygwin's POSIX u_long is 64-bit, so
// the w32api headers expose the Winsock spelling as __ms_u_long on LP64.
#if defined(__CYGWIN__)
using WinsockUlong = __ms_u_long;
#else
using WinsockUlong = u_long;
#endif

static_assert(sizeof(WinsockUlong) == sizeof(std::uint32_t),
              "Winsock takes 32-bit u_long arguments under both ABIs");

// winsock2.h builds its ioctl codes with sizeof(u_long), so on Cygwin LP64 FIONBIO
// and FIONREAD come out as 64-bit-derived values while the Winsock ABI expects the
// 32-bit Windows codes. Redefining the macros fixed the call but handed the wrong
// spelling to every other header in the translation unit, so the correct values live
// here as scoped constants and only the call sites that need them use them.
//
// The code is a 32-bit bit pattern, not a magnitude: 0x8004667e has no positive int
// spelling, and `ioctlsocket` takes the code as `int` on Cygwin but as `long` on the
// Windows SDK. Both parameters are 32 bits wide, so the pattern is read out once as
// the signed value and passed through unchanged at the call sites.
inline constexpr std::uint32_t WINSOCK_FIONBIO_BITS = 0x8004667eu;
inline constexpr int WINSOCK_FIONBIO = static_cast<int>(WINSOCK_FIONBIO_BITS);
static_assert(static_cast<std::uint32_t>(WINSOCK_FIONBIO) == WINSOCK_FIONBIO_BITS,
              "the signed spelling must keep the ioctl code's 32 bits intact");
}  // namespace tinyrpc::net::internal
#endif  // TINYRPC_IO_WINSOCK

#endif  // TINYRPC_NET_WINSOCK_HEADERS_HPP
