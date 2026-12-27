#pragma once

#include <algorithm>
#include <string_view>

// Names that come from the game must never be compared letter by letter. The game keeps one copy of every name and ignores case, so the spelling
// we get is that of whoever used it first in this session: "FirstPerson" one day, "firstPerson" the next.
namespace TPC::Sovereign
{
	inline bool SameLetter(char a, char b)
	{
		const auto low = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; };
		return low(a) == low(b);
	}
	inline bool SameText(std::string_view a, std::string_view b) { return std::ranges::equal(a, b, SameLetter); }
	inline bool HasText(std::string_view a_text, std::string_view a_part) { return !std::ranges::search(a_text, a_part, SameLetter).empty(); }
	inline std::string_view TextOf(const char* a_text) { return a_text ? std::string_view(a_text) : std::string_view(); }
}
