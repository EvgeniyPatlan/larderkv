#pragma once
#include <string_view>

namespace larderkv {

// OBJECT ENCODING of a string value, as Redis picks it: "int" when it is exactly the decimal form of an
// int64 (Redis string2ll), "embstr" up to 44 bytes, else "raw".
std::string_view StringEncoding(std::string_view value);

}  // namespace larderkv
