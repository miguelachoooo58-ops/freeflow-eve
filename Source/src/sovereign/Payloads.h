#pragma once

#include <cstdint>
#include <cstdlib>
#include <istream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// What Payload Interpreter is asked to do by a mark in an animation. Packs give their spells a name in its files ("$Firebolt = @CAST|0x12FD0|Skyrim.esm|1|1|0|...")
// and write the name into the animation. We only read along: which attack sends off a spell decides how it is played. No game in here, tested by
// tools/test_payloads.cpp.
namespace TPC::Sovereign
{
	class Payloads
	{
	public:
		struct Spell
		{
			std::string   plugin;
			std::uint32_t id{ 0 };
		};

		void Read(std::istream& a_file)
		{
			std::string line;
			while (std::getline(a_file, line)) {
				std::string_view s = line;
				if (s.starts_with("\xEF\xBB\xBF")) s.remove_prefix(3);
				s = Trim(s);
				const auto at = s.find('=');
				if (at == std::string_view::npos || s[0] != '$') continue;
				const auto name = Trim(s.substr(0, at)), what = Trim(s.substr(at + 1));
				if (name.size() > 1 && !what.empty()) _named[std::string(name)].emplace_back(what);  // a name may stand for several things
			}
		}

		bool Empty() const { return _named.empty(); }

		// The spells a mark casts at others: "PIE.$Firebolt", "PIE.@CAST|...". "SoundPlay.X" casts none. What somebody casts on himself is left out.
		std::vector<Spell> CastBy(std::string_view a_mark) const
		{
			std::vector<Spell> out;
			if (const auto dot = a_mark.find('.'); dot != std::string_view::npos) Follow(Trim(a_mark.substr(dot + 1)), 0, out);
			return out;
		}

	private:
		static std::string_view Trim(std::string_view s)
		{
			while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
			while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
			return s;
		}

		static bool IsCast(std::string_view s)
		{
			constexpr std::string_view kCast = "@CAST";
			if (s.size() < kCast.size()) return false;
			for (std::size_t i = 0; i < kCast.size(); ++i) {
				if ((s[i] >= 'a' && s[i] <= 'z' ? s[i] - 32 : s[i]) != kCast[i]) return false;
			}
			return true;
		}

		void Follow(std::string_view s, int a_deep, std::vector<Spell>& a_out) const
		{
			if (a_deep > 4 || s.empty()) return;  // names can point at each other
			if (s[0] == '!') {  // the same, some time later: ![0.5]$Firebolt
				s.remove_prefix(1);
				if (!s.empty() && s[0] == '[') {
					const auto end = s.find(']');
					if (end == std::string_view::npos) return;
					s.remove_prefix(end + 1);
				}
				return Follow(Trim(s), a_deep + 1, a_out);
			}
			if (s[0] == '$') {
				const auto it = _named.find(std::string(s.substr(0, s.find('|'))));
				if (it == _named.end()) return;
				for (const auto& x : it->second) Follow(x, a_deep + 1, a_out);
				return;
			}
			if (!IsCast(s)) return;
			// @CAST | form | plugin | effectiveness | magnitude | on oneself | ...; empty fields do not count
			std::vector<std::string_view> part;
			while (!s.empty()) {
				const auto at = s.find('|');
				if (const auto x = Trim(s.substr(0, at)); !x.empty()) part.push_back(x);
				if (at == std::string_view::npos) break;
				s.remove_prefix(at + 1);
			}
			if (part.size() < 6 || part[5][0] == '1') return;
			a_out.push_back({ std::string(part[2]), static_cast<std::uint32_t>(std::strtoul(std::string(part[1]).c_str(), nullptr, 16)) });
		}

		std::unordered_map<std::string, std::vector<std::string>> _named;
	};
}
