#pragma once

namespace TPC::Sovereign
{
	// The mod Creature Motion lets creatures fly, climb walls and dig. While it does, it alone decides where they are, frame by frame. It tells nobody,
	// so we look at the creature: in the air without falling, tilted against a wall, or out of sight below the ground.
	enum class Carry { kNone, kAir, kWall, kUnder };

	namespace CreatureMotion
	{
		bool  Present();
		Carry Look(RE::Actor* a_actor);    // main thread, a few times a second for everybody in a fight
		Carry Of(RE::FormID a_id);         // any thread: what was last seen
		void  Clear();
	}
}
