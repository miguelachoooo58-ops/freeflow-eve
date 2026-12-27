#pragma once

namespace TPC::Sovereign
{
	// Whose turn it is to move a clip on. Normally the pose does it. The game leaves out poses, now and then or for seconds, and an attack
	// must not wait for them: from the third tick without a pose the tick moves the clip on, and the next pose adds nothing on top.
	struct PoseClock
	{
		int   missed{ 0 };        // ticks since the last pose
		float owed{ 0.0f };       // game time since then that has not been used yet
		bool  alone{ false };
		float aloneSec{ 0.0f };   // since the clip began, for the log

		void Restart() { *this = {}; }

		// Seconds the clip has to move on without a pose
		float OnTick(float a_dt)
		{
			++missed;
			owed += a_dt;
			if (missed < 3) return 0.0f;
			const float sec = owed;
			owed = 0.0f;
			alone = true;
			aloneSec += sec;
			return sec;
		}

		// True if the time up to this pose has been used already
		bool OnPose()
		{
			const bool used = alone;
			missed = 0;
			owed = 0.0f;
			alone = false;
			return used;
		}
	};
}
