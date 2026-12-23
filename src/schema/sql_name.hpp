#pragma once

#include <string>

namespace petrelmesh {

std::string upper_ascii(std::string s);
// An identifier between double quotes, valid whatever it contains.
std::string quote_name(const std::string& name);
// The same identifier for people to read: quoted only when Firebird needs it.
std::string readable_name(const std::string& name);
// The text between single quotes.
std::string quote_literal(const std::string& text);

} // namespace petrelmesh
