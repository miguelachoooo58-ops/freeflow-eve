#pragma once

#include <algorithm>
#include <cmath>

// How bodies get where a move sends them. Plain arithmetic, tested by tools/test_body_motion.cpp.
namespace TPC::Sovereign
{
	// Compares the way a body was sent with the way it has made. The game works out no movement at all for some of those who stood and waited;
	// others are held up by something. The two need opposite answers.
	struct BodyProgress
	{
		enum class State
		{
			kFine,
			kLeftOut,  // the game does not move this body: we have to
			kBlocked   // the game tries, and something is in the way
		};

		float asked{ 0.0f }, got{ 0.0f };  // units, fading, about the last 0.08 s
		float untaken{ 0.0f };             // seconds since the game last took our speed
		int   untakenTicks{ 0 };
		float blockedSec{ 0.0f };
		float carried{ 0.0f };  // units we have moved it ourselves
		int   undone{ 0 };      // how often the game put it back

		// a_want: units it was sent since the last tick, a_made: units the game moved it that way, a_ours: units we moved it ourselves before
		State Tick(float a_want, float a_made, float a_ours, bool a_taken, float a_dt)
		{
			const float k = std::exp(-a_dt / 0.08f);
			asked = asked * k + a_want;
			got = got * k + a_made;
			untaken = a_taken ? 0.0f : untaken + a_dt;
			untakenTicks = a_taken ? 0 : untakenTicks + 1;
			if (a_ours > 0.5f && a_made < -0.5f * a_ours) ++undone;
			if (asked < 5.0f) {  // hardly sent anywhere
				blockedSec = 0.0f;
				return State::kFine;
			}
			if (untakenTicks >= 2 && untaken > 0.03f) {
				blockedSec = undone >= 3 ? blockedSec + a_dt : 0.0f;
				return undone >= 3 ? State::kBlocked : got < 0.6f * asked ? State::kLeftOut : State::kFine;
			}
			if (got < 0.3f * asked) {
				blockedSec += a_dt;
				return State::kBlocked;
			}
			blockedSec = 0.0f;
			return State::kFine;
		}

		[[nodiscard]] bool Stuck() const { return blockedSec > 0.10f; }
	};

	// Somebody stands on the straight line between us and the target. a_u: direction to the target, a_rel: from us to the other body
	inline bool InLane(float a_ux, float a_uy, float a_relX, float a_relY, float a_reach, float a_half)
	{
		const float ahead = a_relX * a_ux + a_relY * a_uy, side = a_relX * a_uy - a_relY * a_ux;
		return ahead > 15.0f && ahead < a_reach && std::abs(side) < a_half;
	}

	// Bends a velocity round a body ahead, to the side with more room. The speed stays. a_side: remembered choice for somebody dead ahead.
	inline void BendRound(float& a_vx, float& a_vy, float a_relX, float a_relY, int& a_side)
	{
		constexpr float kAhead = 130.0f, kRoom = 56.0f;
		const float speed = std::hypot(a_vx, a_vy);
		if (speed < 60.0f) return;
		const float ux = a_vx / speed, uy = a_vy / speed;
		const float ahead = a_relX * ux + a_relY * uy, side = a_relX * uy - a_relY * ux;  // side > 0: the body is to our right
		if (ahead < 0.0f || ahead > kAhead || std::abs(side) > kRoom) return;
		if (a_side == 0) a_side = side > 0.0f ? -1 : 1;
		const float need = (kRoom - (a_side < 0 ? side : -side)) / std::max(ahead, 24.0f);  // sideways per unit forward to pass it
		const float bend = std::clamp(need, 0.0f, 1.4f) * static_cast<float>(a_side), len = std::hypot(1.0f, bend);
		a_vx = (ux + uy * bend) / len * speed;
		a_vy = (uy - ux * bend) / len * speed;
	}
}
