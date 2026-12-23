#pragma once

#include <string>

// Convert an HTML fragment to readable plain text. This intentionally ignores
// styling; block elements become line breaks and HTML entities are decoded.
// Converts in place: move the input in to avoid holding two copies.
std::string htmlToPlainText(std::string html);
