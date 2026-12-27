#pragma once

#include <algorithm>
#include <cmath>

namespace TPC::Sovereign
{
	// Keeps the view where the player pointed it while something else turns the character. The game knows two kinds of camera: one that turns freely
	// around the character, and one that hangs on its back, as always with a drawn weapon. Only the first kind has an angle of its own. So holding
	// the view takes the angle and the free kind, every frame, whoever else has an opinion about it (True Directional Movement keeps the camera
	// free most of the time, but not while blocking, and without it nobody does).
	class CameraHold
	{
	public:
		// What becomes of the camera once we stop
		enum class After
		{
			kFree,  // it stays free: nothing to do
			kSoon,  // somebody is about to take it over
			kBack   // it goes back to hanging on the character, who therefore has to face the way it looks first
		};

		static constexpr float kPi = 3.14159265358979323846f;
		static constexpr float kSoonSec = 0.25f;
		static constexpr float kTurnSpeed = 14.0f;  // rad/s
		static constexpr float kTurnSec = 0.60f;    // longest time for the way back
		static constexpr float kBusySec = 3.0f;     // an animation may keep the character from turning for this long

		static float Wrap(float a) { return std::remainder(a, 2.0f * kPi); }

		bool  On() const { return _on; }
		bool  LettingGo() const { return _on && _letting; }
		float Yaw() const { return _yaw; }

		void Take(float a_viewYaw)
		{
			if (!_on) _yaw = Wrap(a_viewYaw);
			_on = true;
			_letting = false;
		}
		void LetGo()
		{
			if (!_on || _letting) return;
			_letting = true;
			_since = 0.0f;
		}
		void Drop() { _on = _letting = false; }
		void Look(float a_delta)
		{
			if (_on) _yaw = Wrap(_yaw + a_delta);
		}

		void Apply(float a_bodyYaw, float& a_angle, bool& a_free) const
		{
			if (!_on) return;
			a_angle = Wrap(_yaw - a_bodyYaw);
			a_free = true;
		}

		// Once a tick while letting go. True: turn the character to a_bodyYaw, then Apply once more. Drops the hold by itself when it is done;
		// a_last says so, for that last time the angle is nothing.
		bool Step(float a_dt, After a_after, bool a_canTurn, float& a_bodyYaw, bool& a_last)
		{
			a_last = false;
			if (!LettingGo()) return false;
			if (a_after == After::kFree) {
				Drop();
				return false;
			}
			_since += a_dt;
			if (a_after == After::kSoon && _since < kSoonSec) return false;
			if (!a_canTurn && _since < kBusySec) return false;
			const float rest = Wrap(_yaw - a_bodyYaw);
			const float step = kTurnSpeed * std::max(a_dt, 0.0f);
			if (std::abs(rest) <= std::max(step, 0.03f) || _since >= (a_canTurn ? kTurnSec : kBusySec)) {
				a_bodyYaw = _yaw;
				a_last = true;
				Drop();
			} else {
				a_bodyYaw = Wrap(a_bodyYaw + std::copysign(step, rest));
			}
			return true;
		}

	private:
		bool  _on{ false }, _letting{ false };
		float _yaw{ 0.0f };
		float _since{ 0.0f };
	};
}
