#ifndef TINYRPC_NET_WINSOCK_HEADERS_HPP
#define TINYRPC_NET_WINSOCK_HEADERS_HPP

#include "tinyrpc/net/internal/io_backend.hpp"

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
// winsock2.h derives these ioctl codes with sizeof(u_long). On Cygwin LP64
// u_long is 8 bytes, while the Winsock ABI expects the 32-bit Windows codes.
#undef FIONBIO
#define FIONBIO 0x8004667e
#undef FIONREAD
#define FIONREAD 0x4004667f
#endif

namespace tinyrpc::net::internal {
// Winsock APIs use a 32-bit unsigned long; Cygwin's POSIX u_long is 64-bit, so
// the w32api headers expose the Winsock spelling as __ms_u_long on LP64.
#if defined(__CYGWIN__)
using WinsockUlong = __ms_u_long;
#else
using WinsockUlong = u_long;
#endif
}  // namespace tinyrpc::net::internal
#endif  // TINYRPC_IO_WINSOCK

#endif  // TINYRPC_NET_WINSOCK_HEADERS_HPP
