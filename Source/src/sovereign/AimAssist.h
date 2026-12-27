#pragma once

#include <chrono>
#include <mutex>
#include <unordered_map>

namespace TPC::Sovereign
{
	// Bows, crossbows, staves and aimed harmful spells in third person, after FreeFlowCombatPrototype's ranged aim:
	//   - the enemy last under the crosshair stays selected and wears the lock-on symbol, the camera stays free to pick another;
	//   - body and camera belong to the player alone: turning the body while aiming drags the camera along;
	//   - arrows and bolts leave towards him and bend a little on the way, beams and streams are re-aimed on every target pick.
	// Self casts, healing, summons, wards and runes never take part (see Harmful).
	class AimAssist
	{
	public:
		static AimAssist& Get();

		void Install();
		void Clear();
		void Tick(RE::PlayerCharacter* a_player, float a_dt);

		// Drawing or casting something that takes part, main thread
		bool Aiming() const { return _aiming; }

		// hooks
		void SteerFlight(RE::Projectile* a_proj, float a_dt);
		void SteerBeam(RE::Projectile* a_proj, bool a_afterUpdate);

		// An attack of a pack that is a spell: whatever it sends off in the next a_sec seconds is meant for this one
		void AimCast(RE::Actor* a_target, float a_sec);

		static bool Harmful(const RE::MagicItem* a_spell);
		static bool InView(const RE::NiPoint3& a_point);  // inside the picture, walls ignored; main thread

	private:
		using Clock = std::chrono::steady_clock;

		struct Shot
		{
			RE::ActorHandle   target;
			float             height{ 0.68f };  // aim point between the feet (0) and the head (1)
			bool              free{ false };    // left alone from here on
			Clock::time_point seen{};
		};
		struct Beam
		{
			RE::FormID        id{ 0 };
			float             yaw{ 0.0f }, pitch{ 0.0f };  // as written last
			bool              logged{ false }, loggedAfter{ false };
			Clock::time_point seen{};
		};

		bool            Usable(RE::PlayerCharacter* a_player) const;
		void            ReadTools(RE::PlayerCharacter* a_player, bool& a_has, bool& a_aiming) const;
		bool            Valid(RE::PlayerCharacter* a_player, RE::Actor* a_actor, float a_range) const;
		void            Select(RE::PlayerCharacter* a_player, float a_dt, bool a_aiming);
		void            ShowMarker(bool a_show);
		RE::ActorHandle SteerTarget() const;  // selected, or selected until a moment ago

		bool              _installed{ false };
		mutable std::mutex _lock;  // guards everything the projectile hooks read
		RE::ActorHandle   _target;
		RE::ActorHandle   _released;
		Clock::time_point _releasedUntil{};
		RE::ActorHandle   _cast;
		Clock::time_point _castUntil{};
		std::unordered_map<RE::FormID, Shot> _shots;
		std::unordered_map<RE::FormID, Beam> _beams;

		// main thread
		RE::ActorHandle   _candidate;
		bool              _fresh{ true };       // first tick after a load
		Clock::time_point _hudAfter{};          // TrueHUD is left alone until then
		Clock::time_point _candidateSince{}, _lastSeen{}, _lastInView{}, _lastAim{};
		bool              _aiming{ false };
	};
}
