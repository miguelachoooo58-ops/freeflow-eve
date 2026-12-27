#pragma once

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>

// Power attacks of creatures: which limb strikes, and from when to when a blow is dangerous. No game code: tools/test_creature_blow.cpp runs it offline.
namespace TPC::Sovereign
{
	enum class Limb { kNone, kRight, kLeft, kHead, kFoot };

	inline std::string LowerCase(std::string_view a_text)
	{
		std::string s(a_text);
		std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return s;
	}

	// Every skeleton has names of its own: "NPC R Hand [RHnd]", "Mcrab_LClaw", "ArmLClaw", "Canine_Head", "HorseJaw". What stands in brackets is often
	// wrong (a giant's left hand is "NPC L Hand [RHnd]"). a_rank: the smaller, the better a point to put a mark on; the first of equals wins.
	inline Limb LimbOf(std::string_view a_name, int& a_rank)
	{
		const auto name = a_name.substr(0, a_name.find('['));
		auto       low = LowerCase(name);
		while (!low.empty() && low.back() == ' ') low.pop_back();
		const auto ends = [&](std::string_view s) { return low.ends_with(s); };
		const auto side = [&](std::size_t a_until) {
			if (low.substr(0, a_until).find("right") != std::string::npos) return Limb::kRight;
			if (low.substr(0, a_until).find("left") != std::string::npos) return Limb::kLeft;
			// a single R or L: a capital that starts a word of one letter
			for (std::size_t i = 0; i < a_until; ++i) {
				if ((name[i] != 'R' && name[i] != 'L') || (i && std::isupper(static_cast<unsigned char>(name[i - 1])))) continue;
				if (i + 1 < name.size() && std::islower(static_cast<unsigned char>(name[i + 1]))) continue;
				return name[i] == 'R' ? Limb::kRight : Limb::kLeft;
			}
			return Limb::kNone;
		};
		int rank = 0;
		for (const char* part : { "hand", "claw", "forearm", "forarm" }) {
			if (ends(part)) {
				a_rank = rank < 2 ? 0 : 1;
				return side(low.size() - std::string_view(part).size());
			}
			++rank;
		}
		if (ends("foot") && low.find("leg") == std::string::npos) {
			a_rank = 0;
			return side(low.size() - 4) == Limb::kRight ? Limb::kFoot : Limb::kNone;
		}
		if (ends("head") || ends("head_xyz")) {
			a_rank = 0;
			return Limb::kHead;
		}
		if (ends("jaw") || ends("jawbone")) {
			a_rank = 1;
			return Limb::kHead;
		}
		return Limb::kNone;
	}

	// The limb an attack uses, from its name in the race record. On four legs the head leads in a charge.
	inline Limb StrikingLimb(std::string_view a_event, bool a_hasHands)
	{
		const auto low = LowerCase(a_event);
		const auto has = [&](const char* s) { return low.find(s) != std::string::npos; };
		if (has("stomp")) return Limb::kFoot;
		if (has("bite") || has("lunge") || has("dive") || !a_hasHands) return Limb::kHead;
		return has("left") || low.ends_with("_l1") ? Limb::kLeft : Limb::kRight;
	}

	// Whose power attacks go through a guard: a body that would throw over somebody who braces for it. A small animal bites, it does not do that.
	// Whoever fights with a weapon is judged like a person: a two-hander, or the boss of the place.
	// a_listed: from FreeflowCombat_Bodies.ini, 1 yes, 0 no, -1 nothing said. a_weight: the game's own number, a person is 1, a bear 3.5.
	inline bool Overpowers(int a_listed, float a_weight, bool a_armed, bool a_twoHanded, bool a_boss)
	{
		if (a_listed >= 0) return a_listed > 0;
		return a_weight >= 3.0f || (a_armed && (a_twoHanded || a_boss));
	}

	// Follows one creature through its attacks, one step per frame. The game's own attack states: 1 and 2 the wind-up, 3 and more the blow and after.
	class BlowWatch
	{
	public:
		static constexpr float kFair = 0.25f;     // so long it has to be announced before it breaks a guard
		static constexpr float kLinger = 0.35f;   // the claw may touch a little after the game calls it a hit
		static constexpr float kLongest = 3.0f;   // nothing winds up for longer: an attack that got stuck

		enum class Sign { kNone, kBegin, kEnd };

		Sign Step(float a_dt, int a_state, bool a_power, const void* a_attack)
		{
			_age += a_dt;
			_linger = std::max(0.0f, _linger - a_dt);
			const bool raising = a_power && (a_state == 1 || a_state == 2);
			const bool fresh = raising && (!_raising || a_attack != _attack);
			_raising = raising;
			if (fresh) {
				_attack = a_attack;
				_age = _linger = 0.0f;
				_shown = true;
				return Sign::kBegin;
			}
			if (!_shown || (raising && _age <= kLongest)) return Sign::kNone;
			if (!raising && a_power && a_state >= 3 && a_state <= 5 && a_attack == _attack && _age >= kFair) _linger = kLinger;
			_shown = false;
			return Sign::kEnd;
		}
		bool Shown() const { return _shown; }
		bool Dangerous() const { return (_shown && _age >= kFair) || _linger > 0.0f; }  // a normal guard will not hold

	private:
		const void* _attack{ nullptr };
		float       _age{ 0.0f }, _linger{ 0.0f };
		bool        _raising{ false }, _shown{ false };
	};
}
