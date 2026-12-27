#pragma once

#include <algorithm>
#include <cstdint>
#include <span>
#include <unordered_map>

namespace TPC::Sovereign
{
	// Spiders, chaurus and their like bite. They can spit as well, and left to themselves a whole room of them does nothing else from afar.
	// So spitting is handed out like a turn: one at a time, to one that cannot bite right now. Everybody else has to come closer.
	// No game code in here, see tools/test_spitting.cpp.
	class Spitting
	{
	public:
		using ID = std::uint32_t;
		struct One
		{
			ID    id{ 0 };
			float dist{ 0.0f }, strike{ 0.0f };
			bool  turn{ false };     // it is meant to go in and bite
			bool  sees{ false };
			bool  casting{ false };  // it is spitting right now
		};
		static constexpr float kWindow = 4.0f;  // to take the spit out and use it
		static constexpr float kRest = 7.0f;    // for the same one

		// What fights with its body, whatever else it can do. a_melee and a_magic: how much its combat style likes either.
		static bool Biter(bool a_known, float a_melee, float a_magic) { return a_known || a_melee >= 1.5f * std::max(a_magic, 0.05f); }

		// Who may spit now; 0 is nobody
		ID Step(float a_now, std::span<const One> a_all)
		{
			if (a_all.empty()) {
				_who = 0;
				_next = -1.0f;
				return 0;
			}
			if (_next < 0.0f) _next = a_now + 1.5f;
			if (_who) {
				const auto it = std::ranges::find(a_all, _who, &One::id);
				const bool gone = it == a_all.end();
				if (!gone && it->casting) _began = true;
				if (gone || (_began ? !it->casting : a_now >= _until || !Fits(*it))) {
					if (_began) _last[_who] = a_now;
					_next = a_now + (!_began ? 0.8f : a_all.size() >= 3 ? 3.0f : 4.5f);
					_tried[_who] = a_now;
					_who = 0;
				}
				return _who;
			}
			if (a_now < _next) return 0;
			const One* best = nullptr;
			float      bestScore = 0.0f;
			for (const auto& o : a_all) {
				if (!Fits(o) || Since(_last, o.id, a_now) < kRest) continue;
				const float score = std::min(Since(_tried, o.id, a_now), 20.0f) * 30.0f + o.dist * 0.2f - (o.turn ? 200.0f : 0.0f);
				if (!best || score > bestScore) {
					best = &o;
					bestScore = score;
				}
			}
			if (best) {
				_who = best->id;
				_until = a_now + kWindow;
				_began = false;
			}
			return _who;
		}
		void Reset() { *this = {}; }
		ID   Who() const { return _who; }

	private:
		// Whoever is close enough to bite does. Whoever is on its way in goes on, unless there is a lot of way left.
		static bool Fits(const One& a_o) { return a_o.sees && a_o.dist > a_o.strike + (a_o.turn ? 260.0f : 60.0f); }
		static float Since(const std::unordered_map<ID, float>& a_m, ID a_id, float a_now)
		{
			const auto it = a_m.find(a_id);
			return it == a_m.end() ? 1.0e6f : a_now - it->second;
		}
		std::unordered_map<ID, float> _last, _tried;
		ID    _who{ 0 };
		float _until{ 0.0f }, _next{ -1.0f };
		bool  _began{ false };
	};
}
