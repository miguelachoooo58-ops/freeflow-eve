#pragma once

namespace TPC::Sovereign
{
	// The mod Cinematic Clash locks two fighters blade to blade. While it does, both bodies, the attack button and the camera are its own.
	namespace Clash
	{
		void Tick(RE::PlayerCharacter* a_player, float a_dt);  // main thread, before anything else looks at the player
		bool Running();                                        // any thread, as everything below
		bool Holds(RE::FormID a_id);                           // this body is not ours: in a clash, or the player staggering out of one
		bool Reels(RE::FormID a_id);                           // the opponent staggers out of one: he starts nothing
		void Clear();
	}
}
