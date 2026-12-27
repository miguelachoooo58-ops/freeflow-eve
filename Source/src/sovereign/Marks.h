#pragma once

#include <algorithm>
#include <iterator>
#include <string_view>

// Who may hear a mark that is written into an animation. No game in here, tested by tools/test_marks.cpp.
namespace TPC::Sovereign::Marks
{
	enum class For
	{
		kNobody,  // it steers a swing (when it hits, when the next one may begin): that is decided here, and attack frameworks would act on it as well
		kOthers,  // scripts and plugins may wait for it, the game itself would act on it
		kAll
	};

	// a_low: the name in front of the dot, in lower case
	inline For Hears(std::string_view a_low)
	{
		// Names that borrow an attack's, as a signal of the pack's own: Kingsglaive's scripts bring out a blade each on "AttackWinEndLeft",
		// "AttackPowerStart_SprintLeftHand" ... What really asks for an attack, or opens the time for the next one, stays here.
		if (a_low.starts_with("attack")) {
			constexpr std::string_view kAsks[] = { "attackpowerstart", "attackpowerstartinplace", "attackpowerstartforward", "attackpowerstartbackward", "attackpowerstartleft", "attackpowerstartright" };
			const bool ours = a_low.starts_with("attackstart") || a_low.starts_with("attackstop") || a_low.starts_with("attackwinstart") || a_low == "attackwinend" ||
			                  std::ranges::find(kAsks, a_low) != std::end(kAsks);
			return ours ? For::kNobody : For::kOthers;
		}
		if (a_low.starts_with("castokst")) return For::kOthers;  // scripts tidy up on it
		constexpr std::string_view kEnds[] = { "2_pairedstop", "bowzoomstop", "skillstop", "meleetrace_right_stop", "meleetrace_left_stop" };
		if (std::ranges::find(kEnds, a_low) != std::end(kEnds)) return For::kOthers;
		constexpr std::string_view kAbout[] = { "hitframe", "prehitframe", "fakehit", "weaponswing", "weaponleftswing", "mco_", "bfco_", "scar_", "nextattack", "powerattack", "collision_", "skysa_", "tpc_",
			"specialframes", "animmotion", "animrotation", "bash", "tkdr", "dmco", "tdm_" };
		const bool about = std::ranges::any_of(kAbout, [&](std::string_view p) { return a_low.starts_with(p); }) || a_low.ends_with("stop") || a_low.find("iframe") != a_low.npos ||
		                   a_low.find("invulner") != a_low.npos;
		return about ? For::kNobody : For::kAll;
	}
}
