#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace TPC::Sovereign
{
	// Killmoves. Planned like vanilla's, earned like Kaputt's: when a swing starts that would kill, a move is chosen (weapon, side,
	// body state) and the wind-up carries the player to where it begins. It only starts if the blow really lands and kills, right
	// at contact. If no move fits, or the two are too far apart, the victim dies on the hit itself.
	class SovereignPairedFinisher
	{
	public:
		static SovereignPairedFinisher& Get();

		struct Choice
		{
			RE::TESIdleForm* idle{ nullptr };
			float            right{ 0.0f }, fwd{ 80.0f }, yaw{ 0.0f };  // where the victim starts, seen from the attacker (units, rad)
			float            hit{ 0.5f };                             // clip time of the first contact
		};

		void Clear();
		void Tick(float a_dt);
		// This blow took the last of its health. Should the game leave it standing all the same, it dies a moment later.
		void MakeSure(RE::Actor* a_attacker, RE::Actor* a_victim);

		// Called when a player swing starts that would kill. Returns the distance it should strike from.
		float Plan(RE::Actor* a_attacker, RE::Actor* a_victim, bool a_broken, float a_strikeDist);
		// Called for a player hit that would kill. True: hold the victim alive, a killmove will take over.
		bool Reserve(RE::Actor* a_attacker, RE::Actor* a_victim, bool a_broken);

		bool IsActive() const { return _active.load(std::memory_order_relaxed); }
		bool IsPending() const { return _doomed.load(std::memory_order_relaxed) != 0 && !IsActive(); }
		bool IsDoomed(RE::FormID a_id) const { return a_id != 0 && _doomed.load(std::memory_order_relaxed) == a_id; }
		bool IsParticipant(RE::FormID a_id) const { return IsActive() && (a_id == _attackerID.load() || a_id == _doomed.load()); }

		static bool IsInPairedAnimation(RE::Actor* a_actor);

		// In a killmove (ours, the game's or another mod's) within the last seconds. Such a body only ever goes limp.
		static bool WasInKillmove(RE::FormID a_id);
		static void NoteKillmove(RE::FormID a_id, bool a_in = true);

		// Killmove blacklist, one hex FormID per line in FreeflowCombat_KillmoveBlacklist.txt next to the DLL
		static bool        IsKillmoveBlacklisted(RE::FormID a_idle);
		static bool        BlacklistLastKillmove(std::string& a_outName);
		static std::string LastKillmoveName();
		static std::vector<std::pair<RE::FormID, std::string>> Blacklist();  // id and readable name
		static void        RemoveFromBlacklist(RE::FormID a_idle);

	private:
		struct Offset
		{
			float dist, yaw, attackerYaw;
		};
		bool   Allowed(RE::Actor* a_attacker, RE::Actor* a_victim);
		bool   Roll(RE::Actor* a_attacker, RE::Actor* a_victim, bool a_broken);
		Offset SteerPair(RE::Actor* a_attacker, RE::Actor* a_victim, float a_sec);
		void Begin(RE::Actor* a_attacker, RE::Actor* a_victim);
		bool Fire(RE::Actor* a_attacker, RE::Actor* a_victim);
		void Kill(RE::Actor* a_attacker, RE::Actor* a_victim, bool a_ragdoll);
		void FinishOff(float a_dt);

		struct Leftover
		{
			RE::FormID attacker{ 0 }, victim{ 0 };
			float      age{ 0.0f };
			int        tries{ 0 };
		};
		std::mutex            _leftLock;
		std::vector<Leftover> _left;  // were killed, and it has not been seen yet that they are dead

		std::atomic<bool>       _active{ false };
		std::atomic<RE::FormID> _doomed{ 0 };
		std::atomic<RE::FormID> _attackerID{ 0 };

		std::vector<Choice> _choices;
		bool  _started{ false };
		bool  _seenPaired{ false };
		int   _tries{ 0 };
		float _elapsed{ 0.0f };
		float _unpaired{ 0.0f };
		float _hit{ 0.5f };
		bool  _rushing{ false };       // the paired clip's wind-up is being fast-forwarded
		bool  _covering{ false };      // the engine has the pair but its clip does not run yet: our swing and hit reaction play on
		float _waited{ 0.0f };         // seconds until it ran
		RE::FormID _planned{ 0 };      // victim the running swing was planned for
		bool       _planGo{ false };   // the dice allowed it
		float      _planAge{ 0.0f };
		float      _frame{ 0.016f };
		float _cooldown{ 0.0f };
	};
}
