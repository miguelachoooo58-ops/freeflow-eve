#pragma once

#include <algorithm>

// The two sliders for how the controls and the body answer. Plain arithmetic, tested in tools/test_feel.cpp.
namespace TPC::Sovereign::Feel
{
	inline constexpr float kBufferLeast = 0.10f, kBufferMost = 0.60f;
	inline constexpr float kSmoothLeast = 0.50f, kSmoothMost = 2.00f;

	// Seconds a press is remembered. A swing takes longer than any other move, so an attack pressed in the middle of one is kept longer.
	inline float RememberSec(float a_buffer, bool a_attack)
	{
		return std::clamp(a_buffer, kBufferLeast, kBufferMost) + (a_attack ? 0.20f : 0.0f);
	}

	// Half-life of the blend into a move. a_blowSec: real seconds until its blow lands, 0 if it has none. More smoothing never costs a hit:
	// by then all but a twentieth of the old pose is gone (or as much as without the slider, where that is more).
	inline float BlendHalfLife(float a_base, float a_smoothing, float a_blowSec)
	{
		const float base = std::clamp(a_base, 0.055f, 0.25f), k = std::clamp(a_smoothing, kSmoothLeast, kSmoothMost);
		float       half = base * k;
		if (k > 1.0f && a_blowSec > 0.0f) half = std::max(base, std::min(half, 0.36f * a_blowSec));
		return std::max(0.03f, half);
	}

	// How much longer a finished move takes to fade into the game's own animation. Legs that already walk cannot wait: they would slide.
	// Below 0.8 the joints would hurry more than with the plain jump into the idle pose it replaced (tools/sim_exits.py), so that is the least.
	inline float FadeScale(float a_smoothing, bool a_walkingLegs)
	{
		return std::clamp(a_smoothing, 0.80f, a_walkingLegs ? 1.2f : kSmoothMost);
	}
}
