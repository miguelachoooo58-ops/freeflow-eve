#pragma once

#include "sovereign/CreatureAttacks.h"

#include <algorithm>
#include <cmath>

// How creatures get at somebody: when an attack is worth starting, how much they step into it, and who has to hurry. Numbers in units (70 = 1 m)
// and seconds. The player runs 370 and walks 135 with a bow drawn (370 with the perk or a crossbow). No game code: see tools/test_approach.cpp.
namespace TPC::Sovereign::Approach
{
	constexpr float kPlayerBody = 35.0f;
	constexpr float kPlayerRuns = 370.0f;
	constexpr float kLetGo = 0.20f;    // no more following this long before the blow: a dodge on reaction works
	constexpr float kStepMax = 270.0f;  // units per second

	// Distance between the two at which the game counts a blow. a_reach: the race's (or the weapon's), a_bound: half the size of the body.
	inline float Strike(float a_reach, float a_bound) { return std::clamp(a_reach + kPlayerBody + 0.5f * std::clamp(a_bound, 20.0f, 120.0f), 95.0f, 380.0f); }

	// Ground a creature gains by stepping into its attack, as people do with their lunges
	inline float Budget(const Swing& a_s) { return std::min(a_s.travel > 60.0f ? 120.0f : 90.0f, std::max(0.0f, a_s.hit - kLetGo) * kStepMax); }

	// How far apart they are when the blow falls, if he goes on as he does now. a_away: his speed away from it.
	inline float GapAtBlow(float a_dist, float a_away, const Swing& a_s) { return a_dist + std::max(a_away, -80.0f) * a_s.hit - a_s.travel; }

	inline bool Lands(float a_dist, float a_away, float a_strike, const Swing& a_s) { return GapAtBlow(a_dist, a_away, a_s) - Budget(a_s) <= 0.92f * a_strike; }

	// Speed at which he will get away on average until a blow lands in a_hit seconds. Somebody who has been running (a_flee: over the last second)
	// stands still for a shot and then runs again, so a long wind-up is wasted on him.
	inline float Expect(float a_now, float a_flee, float a_hit)
	{
		const float again = std::max(a_now, std::lerp(a_now, kPlayerRuns, std::clamp((a_flee - 90.0f) / 130.0f, 0.0f, 1.0f)));
		const float soon = std::min(a_hit, 0.35f);
		return a_hit > 0.0f ? (a_now * soon + again * (a_hit - soon)) / a_hit : a_now;
	}

	// People: does a swing with this lunge get there? The clip needs 95 or so, the blade reaches a little further.
	inline bool PersonLands(float a_dist, float a_away, float a_hit, float a_lunge) { return a_dist + std::max(a_away, 0.0f) * a_hit - a_lunge <= 125.0f; }

	// Speed to add in the direction of the target during the wind-up, a_left seconds before the blow
	inline float StepIn(float a_dist, float a_away, float a_strike, float a_left, float a_travelLeft)
	{
		if (a_left <= kLetGo) return 0.0f;
		const float miss = a_dist + a_away * a_left - a_travelLeft - 0.75f * a_strike;
		return std::clamp(miss / (a_left - kLetGo + 0.05f), 0.0f, kStepMax);
	}

	// 0: keeps up with a running player by itself. 1: far too slow (troll 270, frost atronach 325, draugr 345, wolf 556).
	inline float Need(float a_run) { return std::clamp((395.0f - a_run) / 120.0f, 0.0f, 1.0f); }

	// How fast it comes after somebody who shoots and backs off. It answers what he does: whoever stands still is not run down any faster,
	// and nobody gets much beyond his running speed, so turning round and running always buys time.
	enum class Pace { kRun, kRush, kWinded };
	inline float ChaseSpeed(float a_run, float a_flee, float a_will, Pace a_pace)
	{
		const float will = std::clamp(a_will, 0.0f, 1.5f);
		if (a_run >= 395.0f || will <= 0.0f) return a_run;
		if (a_pace == Pace::kRush) return std::max(a_run, std::min(a_run * (1.0f + 0.60f * will), 440.0f));
		// Winded, it falls back behind somebody who really runs. Who shoots on the move does not shake it off that way.
		const float more = a_pace == Pace::kWinded ? 0.25f * std::clamp((348.0f - a_flee) / 40.0f, 0.0f, 1.0f) : 0.25f;
		const float top = std::max(a_run, std::min(a_run * (1.0f + more * will), kPlayerRuns + 25.0f));
		return std::clamp(a_flee * 1.12f + 60.0f, a_run, top);
	}

	// A slow body cannot run anybody down who keeps running. It charges instead: short, faster than he is, and winded afterwards. That is the
	// moment for a shot, and the charge the reason not to stand and take three.
	class Rush
	{
	public:
		static constexpr float kLasts = 1.7f, kWinded = 3.2f;

		// a_may: hunting, with room to run and nothing else to do. a_need: see Need
		Pace Step(float a_dt, bool a_may, float a_need)
		{
			_wait = std::max(0.0f, _wait - a_dt);
			if (_left > 0.0f) {
				_left -= a_dt;
				if (!a_may) _left = std::min(_left, 0.0f);
				if (_left <= 0.0f) _wait = kWinded;
			} else if (a_may && a_need > 0.15f && _wait <= 0.0f) {
				_left = kLasts;
				_been = true;
			}
			return _left > 0.0f ? Pace::kRush : _wait > 0.0f && _been ? Pace::kWinded : Pace::kRun;
		}

	private:
		float _left{ 0.0f }, _wait{ 0.6f };
		bool  _been{ false };  // the first wait is only a moment's thought
	};
}
