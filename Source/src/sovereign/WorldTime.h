#pragma once

namespace TPC::Sovereign
{
	// The speed of the world, current and target value at once: no easing by the engine. CommandedWorldTime() is what this mod last asked for
	// (1 when idle); clip playback uses it, so enemies cannot drift apart from the world.
	void  SetWorldTime(float a_scale);
	void  NoteWorldTime(float a_scale);  // somebody else's lasting speed (a slow time shout): our clips follow it
	float CommandedWorldTime();
}
