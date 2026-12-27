#pragma once

// Added to Freeflow Combat 1.1.0 (GPL-3.0-or-later), December 2026: one hit window for every HitFrame mark of a clip.
// No game code here, so it can be tried outside the game.

#include "sovereign/ClipTypes.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <string_view>
#include <vector>

namespace TPC::Sovereign::Blows
{
	struct Window
	{
		float start, end, impact;
	};

	inline constexpr float kApart = 0.20f;  // marks closer than this are the same blow
	inline constexpr float kGap = 0.07f;    // the blade is off between two blows

	inline bool IsHitFrame(std::string_view a_text)
	{
		constexpr std::string_view word = "hitframe";
		if (a_text.size() < word.size()) return false;
		for (std::size_t i = 0; i < word.size(); ++i) {
			if (std::tolower(static_cast<unsigned char>(a_text[i])) != word[i]) return false;
		}
		return true;
	}

	// The measured blow as it always was, plus one window for every other mark. In order of time.
	inline std::vector<Window> Of(const ClipData& a_clip)
	{
		std::vector<float> marks;
		for (const auto& a : a_clip.annotations) {
			if (IsHitFrame(a.text)) marks.push_back(a.time);
		}
		std::ranges::sort(marks);
		std::vector<Window> w{ { a_clip.activeStart, a_clip.activeEnd, a_clip.impactTime } };
		for (float t : marks) {
			if (std::ranges::none_of(w, [&](const Window& x) { return std::abs(x.impact - t) < kApart; })) w.push_back({ std::max(0.0f, t - 0.06f), t + 0.10f, t });
		}
		std::ranges::sort(w, {}, &Window::impact);
		for (std::size_t i = 0; i + 1 < w.size(); ++i) {
			w[i].end = std::min(w[i].end, w[i + 1].start - kGap);
			w[i + 1].start = std::max(w[i + 1].start, w[i].end + kGap);
		}
		return w;
	}

	// The window that is open at this clip time, -1 between and outside them
	inline int At(const std::vector<Window>& a_w, float a_t)
	{
		for (std::size_t i = 0; i < a_w.size(); ++i) {
			if (a_t >= a_w[i].start - 0.02f && a_t <= a_w[i].end + 0.03f) return static_cast<int>(i);
		}
		return -1;
	}

	// The blow that is running or was the last one to begin
	inline Window Current(const std::vector<Window>& a_w, float a_t)
	{
		Window out = a_w.front();
		for (const auto& x : a_w) {
			if (a_t >= x.start - 0.02f) out = x;
		}
		return out;
	}
}
