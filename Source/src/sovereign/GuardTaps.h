#pragma once

#include <algorithm>

namespace TPC::Sovereign
{
	// Tapping block over and over would keep a parry window open nearly all the time. A short guard that met nothing is therefore a wasted one, and
	// for a while after it the next guard parries less, or not at all. Whoever parries, or holds the guard for real, never notices.
	struct GuardTaps
	{
		enum Rule : int
		{
			kGrowing = 0,      // after one wasted guard no perfect parry, after more of them none at all
			kPerfectOnly = 1,  // only perfect parries are lost
			kEvery = 2         // no parry at all, from the first one on
		};

		float cooldown{ 0.0f };  // seconds until the last wasted guard is forgotten
		int   wasted{ 0 };       // in a row
		bool  met{ false };      // a blow has met the guard that is up now

		void Tick(float a_dt) { cooldown = std::max(0.0f, cooldown - a_dt); }

		// What a guard raised now has lost: 0 nothing, 1 the perfect parry, 2 every parry
		int Raise(int a_rule)
		{
			met = false;
			if (cooldown <= 0.0f) wasted = 0;
			if (wasted == 0) return 0;
			return a_rule == kEvery ? 2 : a_rule == kPerfectOnly ? 1 : wasted >= 2 ? 2 : 1;
		}

		// How old such a guard counts as in the moment it goes up
		static float Age(int a_lost, float a_perfect, float a_normal) { return a_lost == 0 ? 0.0f : (a_lost == 1 ? a_perfect : std::max(a_perfect, a_normal)) + 0.01f; }

		// a_sec: how long it was up. True if it was a wasted one.
		bool Lower(float a_sec, float a_perfect, float a_normal, float a_cooldown)
		{
			if (met || a_cooldown <= 0.0f || a_sec >= std::max(a_perfect, a_normal) + 0.15f) return false;
			cooldown = a_cooldown;
			++wasted;
			return true;
		}

		void Blocked() { met = true; }
		void Parried() { *this = { .met = true }; }
	};
}
