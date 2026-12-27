#pragma once

#include "sovereign/Approach.h"
#include "sovereign/CreatureBlow.h"
#include "sovereign/Pursuit.h"
#include "sovereign/Spitting.h"

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace TPC::Sovereign
{
	class SovereignEnemyDirector
	{
	public:
		static SovereignEnemyDirector& Get();

		// Hooks Character::NotifyAnimationGraph (turn and volley gates), GetAdvanceRadii (1.6.1170 spacing) and KillImpl
		void Install();
		void Clear();
		void RestoreStyles();  // give every waiting enemy its own combat style back
		void Tick(RE::PlayerCharacter* a_player, float a_dt);

		// A parry earns the player a moment without new attacks
		void NotifyPlayerParryYield(float a_yieldSec = 0.55f);

		// Drives everybody within a_radius (except a_skip) back and allows no new attack for a_calmSec. Any thread; radius 0 = calm only.
		void Repel(RE::FormID a_skip, float a_radius, float a_calmSec);

		// Which attacks creatures have and when those land: the game's animationdatasinglefile.txt and animationsetdatasinglefile.txt
		void LoadAttacks(std::string_view a_clips, std::string_view a_sets);

		// The game found a creature's blow to reach the player, whatever he does about it. Any thread.
		void NotifyBlow(RE::FormID a_id, float a_dist);

	private:
		// Power attacks of creatures, whether we chose them or the game did: warned of like the heavy blows of people, and as dangerous
		void WatchBlows(RE::PlayerCharacter* a_player, float a_dt);
		void ForgetBlows();

		struct Enemy
		{
			float         waitingSince{ 0.0f };
			float         cooldownUntil{ 0.0f };
			float         swungAt{ 0.0f };
			float         stepBackAt{ 0.0f };
			float         wayAt{ 0.0f };          // next look whether it can walk straight to the player
			float         blockedSince{ -1.0f };  // no straight way since then
			float         stuckSince{ 0.0f }, stuckX{ 0.0f }, stuckY{ 0.0f };  // blocked, and hardly moved since then
			float         hopUntil{ 0.0f }, hopYaw{ 0.0f }, hopSpeed{ 0.0f };  // on its way off a ledge
			float         nextHop{ 0.0f };
			bool          told{ false };
			bool          turn{ false };
			bool          attacked{ false };
			std::uint32_t lastSwing{ 0 };  // player swing this enemy already reacted to
			float         tryAt{ 0.0f };          // creatures: not before this again
			int           refused{ 0 };           // tries in a row that led to nothing
			RE::BSFixedString last, before;  // creatures: the two attacks used last
			float         away{ 0.0f }, flee{ 0.0f };  // how fast the player gets away from it: now, and over the last second
			float         nextRun{ 0.0f };             // people: no running attack on a shooting player before this

			// Creatures: what the body can do
			std::string    model;                 // its behaviour file; empty = not looked at yet
			RE::FormID     race{ 0 };
			float          run{ 370.0f }, lookAt{ 0.0f };
			float          base{ 200.0f };        // distance at which its blows should reach, see _reach for what they really do
			Approach::Rush rush;
			// and the attack it is in: endAt < 0 means none
			Swing          swing;
			float          hitAt{ -1.0f }, endAt{ -1.0f }, hitDist{ -1.0f }, hitFace{ 0.0f };
			bool           power{ false }, begun{ false }, touched{ false }, judged{ true }, dodged{ false };
			bool           answers{ false }, answer{ false };  // has taken enough and strikes back next; is doing so
			int            armour{ 0 };
			float          noneSince{ -1.0f };    // close enough, but no attack fits
			bool           spits{ false }, mute{ false };  // it bites and can spit too; may not spit right now
				float          fledAt{ -1.0f };       // it has been running away since then
		};
		struct Reach
		{
			float now{ 0.0f }, seen{ 0.0f };  // what we go by, and the furthest blow that touched
		};
		std::unordered_map<RE::FormID, Reach> _reach;  // by race, learnt while playing

		void  Look(RE::Actor* a_actor, Enemy& a_e, float a_dx, float a_dy, float a_pvx, float a_pvy, float a_dt);
		void  BeginBlow(RE::Actor* a_actor, Enemy& a_e, std::string_view a_event);
		bool  InBlow(RE::Actor* a_actor, Enemy& a_e, float a_dist, float a_face);
		void  LeaveFight(RE::FormID a_id, Enemy& a_e);
		float StrikeOf(const Enemy& a_e) const;

		bool  _installed{ false };
		float _clock{ 0.0f };
		float _gap{ 0.0f };      // breathing room before the next attack may start
		float _pruneIn{ 4.0f };
		float _lastSwingAt{ 0.0f };
		float _lastLullLog{ 0.0f };
		float _calmUntil{ 0.0f };
		float _nextStepBack{ 0.0f };
		Spitting _spitting;
		Pursuit _pursuit;          // the player shoots and keeps away
		float _pursuitSince{ 0.0f };
		bool  _overlap{ false };
		int   _volleyPhase{ 0 };       // 0 waiting, 1 archers draw, 2 melee ducks, 3 cue played, 4 loosed
		float _volleyAt{ 0.0f };        // when the phase began
		float _volleyNext{ 0.0f };      // earliest next volley
		float _pressure{ 0.0f };        // how much the blades keep the player busy, 0..1; the archers fill what is missing
		float _nextDraw{ 0.0f };        // next reminder to draw (or to loose)
		int   _volleyShots{ 0 };
		bool  _volleyDue{ false };      // waiting for the running swings to finish
		float _volleyDueAt{ 0.0f };
		float _nextSightLog{ 0.0f };
		std::unordered_set<RE::FormID> _volleyIds;    // archers of the running volley
		struct Archer
		{
			float lookAt{ 0.0f };    // next look for a clear line
			float clearAt{ -1.0f };  // when there last was one
			float drawn{ 0.0f };     // seconds with an arrow on the string
		};
		std::unordered_map<RE::FormID, Archer> _archers;
		std::unordered_map<RE::FormID, Enemy> _enemies;
		struct Blow
		{
			BlowWatch watch;
			bool      dangerous{ false }, seen{ false }, strong{ false };
		};
		std::unordered_map<RE::FormID, Blow> _blows;
	};
}
