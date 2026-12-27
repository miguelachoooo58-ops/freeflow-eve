#pragma once

#include <algorithm>
#include <cmath>

namespace TPC::Sovereign
{
	// A player with a bow, a staff or a spell who keeps everybody at a distance. Circling and taking turns are answers to a sword; to a
	// bow they only hand out free shots. But not everybody needs the same help. A troll is slower than he is and gets no breather between
	// its blows; people, wolves and cats are as fast as he is or faster and leap besides, so they leave him time for a shot after each attack.
	// Which of the two somebody is says Approach::Need. No game code in here, see tools/test_pursuit.cpp and tools/test_approach.cpp.
	class Pursuit
	{
	public:
		static constexpr float kFar = 300.0f;  // nobody nearer than this: he is keeping them away

		// a_nearest: distance of the nearest one who can get to him. a_will: 0 = never, 1 = as intended.
		void Step(float a_dt, bool a_shooter, float a_nearest, float a_will)
		{
			_will = std::clamp(a_will, 0.0f, 1.5f);
			if (a_shooter && a_nearest > kFar && a_nearest < 1.0e6f && _will > 0.0f) _seen += a_dt / 0.8f;
			else _seen -= a_dt / (a_shooter ? 4.0f : 1.2f);  // keeps at him for a moment once it has caught up, lets go soon when he takes a blade
			_seen = std::clamp(_seen, 0.0f, 1.0f);
			_on = _will > 0.0f && (_on ? _seen > 0.15f : _seen >= 0.5f);
		}
		void Reset() { *this = {}; }
		bool On() const { return _on; }

		// Share of the rest after an attack
		float Rest(float a_need) const { return _on ? std::max(0.2f, 1.0f - 0.6f * _will * a_need) : 1.0f; }

		// Seconds before the next attack, from what they would be against a sword. a_many: how many can get at him. A shot takes one to one and a half seconds: whoever is quick
		// leaves room for that, whoever is slow has given him that already on the way in. A higher will makes the quick ones come sooner as well.
		float Pause(float a_sec, bool a_shooter, float a_need, int a_many) const
		{
			if (!a_shooter) return a_sec;
			const float room = (3.10f - 0.50f * _will) * (a_many >= 3 ? 0.70f : a_many == 2 ? 0.84f : 1.0f);  // 2.60 alone, 1.80 in a group
			return std::lerp(std::max(a_sec, room), a_sec * (_on ? std::max(0.4f, 1.0f - 0.35f * _will) : 1.0f), a_need);
		}

		// Seconds until the same one may come with a running attack again
		static constexpr float kNextRun = 4.5f;

	private:
		float _seen{ 0.0f }, _will{ 1.0f };
		bool  _on{ false };
	};
}
