#pragma once

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <istream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Which way the player steers, in the words the packs' rules use. The keys W, A, S and D or a stick, it is the same to them. No game in here, tested by
// tools/test_directions.cpp.
namespace TPC::Sovereign::Directions
{
	// Counted like Movesets::Moment::way: 0 nowhere, 1 ahead, 2 right, 3 back, 4 left. The second is the neighbour for a stick close to the diagonal, else 0.
	inline std::pair<int, int> Quarter(float a_deg)  // -180 to 180, to the right is more
	{
		const int   main = std::abs(a_deg) <= 45.0f ? 1 : std::abs(a_deg) >= 135.0f ? 3 : a_deg > 0.0f ? 2 : 4;
		const float off = main == 1 ? a_deg : main == 2 ? a_deg - 90.0f : main == 4 ? a_deg + 90.0f : a_deg > 0.0f ? a_deg - 180.0f : a_deg + 180.0f;
		if (std::abs(off) <= 22.5f) return { main, 0 };
		return { main, off > 0.0f ? main % 4 + 1 : (main + 2) % 4 + 1 };
	}

	// The same in eighths of a turn, 1 ahead to 8 ahead on the left
	inline int Eighth(int a_way, int a_side)
	{
		if (!a_way) return 0;
		const int a = 2 * a_way - 1, b = 2 * a_side - 1;
		return !a_side ? a : std::abs(a - b) == 6 ? 8 : (a + b) / 2;
	}

	// A variable that Key Utils sets for a key that is down
	inline int OfVariable(std::string_view a_name)
	{
		const auto is = [&](std::string_view b) {
			if (a_name.size() != b.size()) return false;
			for (std::size_t i = 0; i < b.size(); ++i) {
				if ((a_name[i] >= 'A' && a_name[i] <= 'Z' ? a_name[i] + 32 : a_name[i]) != b[i]) return false;
			}
			return true;
		};
		return is("kdforward") ? 1 : is("kdright") ? 2 : is("kdback") ? 3 : is("kdleft") ? 4 : 0;
	}

	// Key Utils puts a spell on the player while a key is down. Which one, its files say: "spell_left = 0X807|Keytrace.esp", and for other keys
	// "name = Strafe Left|0X5EB2|My.esp" by what the game calls the key or "name = 30|0X5EB2|My.esp" by its number.
	struct KeySpell
	{
		std::string   plugin;
		std::uint32_t id{ 0 };
		int           way{ 0 };
	};

	inline void ReadKeySpells(std::istream& a_file, std::vector<KeySpell>& a_out)
	{
		const auto trim = [](std::string_view s) {
			while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
			while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
			return s;
		};
		const auto lower = [](std::string_view s) {
			std::string o(s);
			for (auto& c : o) {
				if (c >= 'A' && c <= 'Z') c += 32;
			}
			return o;
		};
		std::string line, section;
		while (std::getline(a_file, line)) {
			std::string_view s = line;
			if (s.starts_with("\xEF\xBB\xBF")) s.remove_prefix(3);
			s = trim(s);
			if (s.empty() || s[0] == ';' || s[0] == '#') continue;
			if (s[0] == '[') {
				section = lower(s.substr(1, s.find(']') - 1));
				continue;
			}
			const auto at = s.find('=');
			if (at == std::string_view::npos) continue;
			const auto                    name = lower(trim(s.substr(0, at)));
			std::vector<std::string_view> part;
			for (auto v = s.substr(at + 1); ; ) {
				const auto bar = v.find('|');
				part.push_back(trim(v.substr(0, bar)));
				if (bar == std::string_view::npos) break;
				v.remove_prefix(bar + 1);
			}
			int         way = 0;
			std::size_t form = 0;
			if (section == "movementinputtrace") {
				way = name == "spell_forward" ? 1 : name == "spell_right" ? 2 : name == "spell_backward" ? 3 : name == "spell_left" ? 4 : 0;
			} else if (section == "keytrace_userevent") {
				const auto e = lower(part[0]);
				way = e == "forward" ? 1 : e == "strafe right" ? 2 : e == "back" ? 3 : e == "strafe left" ? 4 : 0;
				form = 1;
			} else if (section == "keytrace_eventid_keyboard") {
				const int k = std::atoi(std::string(part[0]).c_str());
				way = k == 17 || k == 200 ? 1 : k == 32 || k == 205 ? 2 : k == 31 || k == 208 ? 3 : k == 30 || k == 203 ? 4 : 0;
				form = 1;
			}
			if (!way || part.size() < form + 2 || part[form + 1].empty()) continue;
			if (const auto id = static_cast<std::uint32_t>(std::strtoul(std::string(part[form]).c_str(), nullptr, 16))) a_out.push_back({ std::string(part[form + 1]), id, way });
		}
	}
}