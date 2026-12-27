#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <iterator>

namespace TPC::Sovereign
{
	// Short slow motion on a clock that others use as well. No game code in here, see tools/test_slow_beat.cpp.
	//
	// Camera mods stop the whole world for a moment on every hit (CinemaCam: half speed for up to 0.3 s), and that can begin just before our beat and
	// end inside it. Whoever simply puts back the speed he found makes such a moment last for ever. So the speed to go back to is not the one
	// of this instant but the last one that lasted.
	class SlowBeat
	{
	public:
		static constexpr float kLasts = 0.6f;   // seconds after which a speed counts as wanted by somebody, not as a hit stop
		static constexpr float kEcho = 1.5f;    // seconds after a beat in which somebody else may put back OUR speed the same way
		static constexpr float kStep = 1.75f;   // most per frame: nothing gets moved with a frame time that is several times off

		// Every frame. a_world, a_target: the engine's speed now and the one it goes to. a_spell: a slow time spell is on the player, which is always
		// wanted. Returns the speed the world should have; it only needs to be written if it is another one.
		float Step(float a_dt, float a_world, float a_target, bool a_spell)
		{
			if (!_on) {
				if (_echo > 0.0f) {
					_echo -= a_dt;
					if (Ours(a_world) || Ours(a_target)) return _seen = _base;
				}
				_held = Same(a_world, _seen) ? _held + a_dt : 0.0f;
				_seen = a_world;
				if (_held >= kLasts || a_spell || a_world >= 0.98f) _base = std::clamp(a_world, 0.15f, 1.0f);
				return a_world;
			}
			// Somebody else let time run again meanwhile: a shout that ended, for one
			if (!Same(a_world, _now) && std::max(a_world, a_target) >= 0.98f) _base = 1.0f;
			_left -= a_dt;
			const float goal = _left > 0.0f ? _scale : _base;
			_now = goal < _now ? std::max(goal, _now / kStep) : std::min(goal, _now * kStep);
			if (_count < std::size(_wrote) && (_count == 0 || !Same(_wrote[_count - 1], _now))) _wrote[_count++] = _now;
			if (_left <= 0.0f && _now == goal) {
				_on = false;
				_echo = kEcho;
				_seen = _now;
				_held = 0.0f;
			}
			return _now;
		}

		// Again during a beat: from the start. False if the world is slower than that anyway.
		bool Begin(float a_scale, float a_sec, float a_world)
		{
			if (!_on) {
				if (_base <= a_scale) return false;
				_now = std::clamp(a_world, a_scale, 1.0f);
				_on = true;
				_count = 0;
			}
			_scale = a_scale;
			_left = _sec = a_sec;
			return true;
		}

		// Loading and the like. Returns the speed to put back, or 0 if there is nothing to do.
		float Stop()
		{
			const float back = _on ? _base : 0.0f;
			*this = {};
			return back;
		}

		bool  On() const { return _on; }
		bool  Quiet() const { return _on && _left > std::min(0.12f, 0.2f * _sec); }  // the sounds come back a little before time does
		float Base() const { return _base; }

	private:
		static bool Same(float a, float b) { return std::abs(a - b) < 0.01f; }

		// One of the speeds of the last beat, on its way down, in it or on its way up
		bool Ours(float a_speed) const
		{
			return a_speed < _base - 0.02f && std::any_of(_wrote, _wrote + _count, [&](float w) { return Same(w, a_speed); });
		}

		bool  _on{ false };
		float _base{ 1.0f }, _now{ 1.0f }, _scale{ 1.0f };
		float _left{ 0.0f }, _sec{ 0.0f };
		float _seen{ 1.0f }, _held{ 0.0f }, _echo{ 0.0f };
		float _wrote[24]{};
		std::size_t _count{ 0 };
	};
}
