// The single definition site for the JSON value and parser bodies.
//
// The implementation lives in the detail header so that the header-only build can
// include the very same text: this unit is what the compiled library compiles once.
//
// Nothing is used directly here, which is what include-what-you-use reads as an unused
// include: the header's only effect is to define members that were declared elsewhere.
// The definitions are the use, so the include is kept explicitly.
#include "tinyrpc/detail/config_json_impl.hpp"  // IWYU pragma: keep
