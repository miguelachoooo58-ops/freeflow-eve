#pragma once

#include <algorithm>

// What the player's moves cost and how stamina comes back. No game code: tools/test_stamina.cpp runs it offline.
namespace TPC::Sovereign::Stamina
{
	enum class Move { kLight, kHeavy, kCounter, kBash, kStep, kRoll, kBlockedLight, kBlockedHeavy };

	// The three sliders, 1 = as intended, 0 = free
	struct Prices
	{
		float attacks{ 1.0f }, dodges{ 1.0f }, blocks{ 1.0f };
		bool  god{ false };  // the game's god mode: nothing costs anything
	};

	inline float Share(Move a_move, const Prices& a_p)
	{
		if (a_p.god) return 0.0f;
		const float s = a_move == Move::kStep || a_move == Move::kRoll ? a_p.dodges : a_move == Move::kBlockedLight || a_move == Move::kBlockedHeavy ? a_p.blocks : a_p.attacks;
		return std::max(0.0f, s);
	}

	inline float Cost(Move a_move, const Prices& a_p)
	{
		static constexpr float kBase[] = { 5.0f, 16.0f, 5.0f, 12.0f, 8.0f, 13.0f, 8.0f, 18.0f };
		return kBase[static_cast<int>(a_move)] * Share(a_move, a_p);
	}

	// With less than this the move is refused (a heavy becomes a light, a dodge or bash does not happen). Well below the price, so the last
	// bit of stamina still buys something, and nothing at all where the move is free.
	inline float Least(Move a_move, const Prices& a_p) { return std::min(6.0f, 0.5f * Cost(a_move, a_p)); }

	// Skyrim cuts recovery to about a third while a fight is on. Here the slider counts from the full rate, in a fight as well.
	// Returns the stamina to add on top of what the game itself gives back during a_dt.
	class Recovery
	{
	public:
		static constexpr float kAfterSpending = 0.50f;

		void  Spent() { _wait = kAfterSpending; }
		// a_base: points per second outside of fights. a_games: the share of it the game gives now. a_busy: striking, dodging, sprinting.
		float Step(float a_dt, float a_missing, float a_base, float a_games, float a_mult, bool a_busy, bool a_guard)
		{
			if (a_busy) return 0.0f;
			_wait = std::max(0.0f, _wait - a_dt);
			if (_wait > 0.0f || a_missing <= 0.0f || a_base <= 0.0f) return 0.0f;
			const float want = a_base * a_mult * (a_guard ? 0.5f : 1.0f);  // a raised shield is no rest
			return std::clamp((want - a_base * a_games) * a_dt, 0.0f, a_missing);
		}

	private:
		float _wait{ 0.0f };
	};
}
