#pragma once

#include "Config.h"

#include <algorithm>
#include <cmath>

// What the player's blows are worth on top of what Skyrim makes of them. No game code: tools/test_damage.cpp runs it offline.
namespace TPC::Sovereign::Damage
{
	struct Blow
	{
		bool heavy{ false }, counter{ false };
		bool open{ false };     // the target's guard is broken
		bool boss{ false };
		bool person{ true };    // not an animal or a monster
		bool named{ false };    // a character with a name of its own
	};

	// Switched off, a blow does what the game and other mods say, to the point.
	inline float Mult(const Settings& a_s, const Blow& a_b)
	{
		if (!a_s.lethalityEnabled) return 1.0f;
		const float all = std::clamp(a_s.meleeLethalityMult, 0.25f, 3.0f);
		const float light = std::clamp(a_s.lightDamageMult, 0.25f, 2.0f), heavy = std::clamp(a_s.heavyDamageMult, 0.25f, 2.0f);
		if (a_b.open) return all * (a_b.boss ? a_s.brokenMultBoss : a_s.brokenMultRegular) * (a_b.heavy || a_b.counter ? heavy : light / 0.80f);  // a light one is worth 0.8 as it comes
		if (a_b.counter) return all * (a_b.boss ? a_s.counterMultBoss : a_s.counterDamageMult);
		return all * (a_b.heavy ? heavy : light);
	}

	inline bool HasFloor(const Settings& a_s) { return a_s.lethalityEnabled && a_s.antiSpongeFloorRegular; }

	// Share of the target's health a clean blow takes at the very least. The other blows keep their distance to the light one.
	inline float Floor(const Settings& a_s, const Blow& a_b)
	{
		if (!HasFloor(a_s) || !a_b.person || (a_b.named && !a_b.boss)) return 0.0f;
		const float light = 1.05f / static_cast<float>(std::clamp(a_s.antiSpongeHits, 2, 20));  // a little over, so that the last one is the last one
		const float kind = a_b.open ? (a_b.heavy || a_b.counter ? 3.0f : 28.0f / 15.0f) : a_b.heavy ? 1.8f : a_b.counter ? 2.0f : 1.0f;
		return light * kind * std::clamp(a_s.meleeLethalityMult, 0.25f, 3.0f) / (a_b.boss ? std::clamp(a_s.antiSpongeBossMult, 1.0f, 6.0f) : 1.0f);  // the damage slider moves this as well
	}

	// With this share of health or less left the next blow is the last, so that the killmove is not wasted on a sliver. Only while the
	// damage is ours anyway; otherwise nobody dies of a blow that would not have killed.
	inline float Sliver(const Settings& a_s, bool a_person) { return !HasFloor(a_s) ? 0.0f : a_person ? 0.12f : 0.07f; }

	inline int MostHits(const Settings& a_s, const Blow& a_b)
	{
		const float f = Floor(a_s, a_b);
		return f <= 0.0f ? 0 : std::max(1, static_cast<int>(std::ceil(1.0f / f - 0.001f)));
	}
}
