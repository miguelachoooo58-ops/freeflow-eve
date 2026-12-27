#pragma once

#include <string>
#include <string_view>

namespace TPC::Sovereign::Poise
{
	// Who gives way to a blow. Two things decide, both visible before the first hit and both there from the first dungeon on:
	// how heavy the body is (the game's own number for each race), and whether somebody is the boss of the place.
	// Never health or level: those rise with the player, and one day every bandit would stand like a rock.
	void  Load();                       // needs the game's data
	int   Bulk(RE::Actor* a_actor);     // steps a blow loses: 0 up to human size, 1 large (bear, troll), 3 huge (giant, frost atronach, dragon)
	bool  Boss(RE::Actor* a_actor);     // one more step, except when open
	float Weight(RE::Actor* a_actor);   // the game's number for the race, or the one in our list; a person is 1
	int   ListedStrength(RE::Actor* a_actor);  // power attacks go through a guard: 1 yes, 0 no, -1 not listed
	float PostureMult(RE::Actor* a_actor);
	// Posture a clean hit costs. a_share: how much of the target's health it took. A boss or a large body must lose its balance before it
	// is dead, however strong the player's weapon is, so for them the cost follows the health.
	float HitCost(RE::Actor* a_actor, bool a_heavy, float a_share);

	// Another poise mod, or the game itself, decides whom an ordinary blow staggers and for how long. We keep parries, blocks and guard breaks.
	bool               Others();
	const std::string& OtherMod();      // the one found, empty if there is none

	// The game is playing a stagger that did not come from us
	void Heard(RE::FormID a_id, std::string_view a_event);
	bool IsStaggerEvent(std::string_view a_event);
	bool Reeling(RE::Actor* a_actor);
}
