#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

namespace TPC::Sovereign
{
	// Where the pose of the game has the hands, seen from the chest, in units: right, then left
	struct GuardHands
	{
		std::array<float, 6> at{};
		bool                 known{ false };

		float From(const GuardHands& a_other) const
		{
			const auto part = [&](std::size_t i) { return std::hypot(at[i] - a_other.at[i], at[i + 1] - a_other.at[i + 1], at[i + 2] - a_other.at[i + 2]); };
			return part(0) + part(3);
		}
	};

	// Has the game really raised the weapon? Its graph can say that it blocks while the arms go on swinging with the walk. So we remember how the
	// arms hang without a guard and see whether they have left that for good. Measured on the game's own clips and 60 block replacers: between two
	// walks the hands differ by 6 to 9 units as a rule and 17 at most with one hand (24 with two), a guard is 18 to 94 away from the nearest walk.
	class GuardWatch
	{
	public:
		static constexpr float kRaised = 17.0f;
		static constexpr float kEvery = 0.20f;    // seconds between two memories
		static constexpr float kToUp = 0.03f;     // seconds until we believe that they are up,
		static constexpr float kDown = 0.12f;     // that they have come down again,
		static constexpr float kUpAgain = 0.20f;  // and that they are back up

		// Without a guard, weapon in hand. a_kind: other weapons, other arms
		void Rest(float a_dt, int a_kind, const GuardHands& a_hands)
		{
			if (a_kind != _kind) {
				_kind = a_kind;
				_count = _next = 0;
				_wait = 0.0f;
			}
			if (!a_hands.known || (_wait -= a_dt) > 0.0f) return;
			_wait = kEvery;
			_rest[_next] = a_hands;
			_next = (_next + 1) % _rest.size();
			_count = std::min(_count + 1, _rest.size());
		}

		void NewGuard()
		{
			_up = _fell = false;
			_flip = _far = 0.0f;
			_guard = {};
		}

		// Every tick while the game says it blocks
		bool Up(float a_dt, int a_kind, const GuardHands& a_hands)
		{
			if (!a_hands.known || !_count || a_kind != _kind) return _up = true;  // nothing to judge by
			float rest = 1e9f;
			for (std::size_t i = 0; i < _count; ++i) rest = std::min(rest, a_hands.From(_rest[i]));
			// Raised while standing and then lost in a walk we have never seen: that walk is nearer to the rest than to the guard
			const bool up = rest >= kRaised && !(_guard.known && a_hands.From(_guard) > rest);
			if (up && rest > _far) {
				_far = rest;
				_guard = a_hands;
			}
			if (up == _up) {
				_flip = 0.0f;
			} else if ((_flip += a_dt) >= (_up ? kDown : _fell ? kUpAgain : kToUp)) {
				_fell |= _up;
				_up = up;
				_flip = 0.0f;
			}
			_away = rest;
			return _up;
		}

		float Away() const { return _away; }  // for the log

	private:
		std::array<GuardHands, 16> _rest{};
		std::size_t                _count{ 0 }, _next{ 0 };
		int                        _kind{ -1 };
		float                      _wait{ 0.0f }, _flip{ 0.0f }, _far{ 0.0f }, _away{ 0.0f };
		GuardHands                 _guard{};
		bool                       _up{ false }, _fell{ false };
	};

	// Whose block pose is on screen while the player guards. The game raises a block of its own underneath ours, and that is the one block animation mods
	// replace, by whatever rules they have. So as soon as the game blocks and has the arms up, its pose is shown. Our own clip raises the guard until
	// then, and stands in when the game does not block at all (in a jump, with two weapons), stops before the button is let go, or lets the arms hang.
	class GuardPose
	{
	public:
		static constexpr float kWait = 0.15f;  // seconds the game gets to raise its block
		static constexpr float kGone = 0.10f;  // seconds without it before our clip takes over

		// Call it every tick while the guard is up. a_blocks: what the game's own graph says, a_up: whether its arms agree.
		// True when the answer of Game() or Alone() has changed.
		bool Step(float a_dt, bool a_blocks, bool a_up)
		{
			if (_who == Who::kOurs) return false;  // from here on we answer for the block ourselves, so what the graph says is only our own word
			const bool was = Game();
			if (a_blocks) {
				_without = 0.0f;
				_who = Who::kGame;
				_up = a_up;
				return Game() != was;
			}
			_without += a_dt;
			if (_without < (_who == Who::kGame ? kGone : kWait)) return false;
			_who = Who::kOurs;
			return true;
		}

		bool Game() const { return _who == Who::kGame && _up; }
		bool Alone() const { return _who == Who::kOurs; }

	private:
		enum class Who
		{
			kWaiting,
			kGame,
			kOurs
		};
		Who   _who{ Who::kWaiting };
		bool  _up{ false };
		float _without{ 0.0f };
	};
}
