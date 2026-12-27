#pragma once

#include "sovereign/SovereignFSM.h"

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace PRECISION_API
{
	class IVPrecision4;
}

namespace TPC::Sovereign
{
	class SovereignHitEngine
	{
	public:
		static SovereignHitEngine& Get();

		void Install();
		void OnDataLoaded();
		void Tick(RE::PlayerCharacter* a_player, float a_dt);

		void OnSwingWindowBegin(RE::Actor* a_actor, bool a_isBash);
		void OnSwingWindowEnd(RE::Actor* a_actor);
		// a_sec: until the blow lands. A perilous one glows for that long, or until EndTelegraph (any thread).
		// a_attack: for creatures, which attack of theirs it is.
		void PlayTelegraph(RE::Actor* a_actor, bool a_heavy, bool a_perilous, float a_sec, const RE::BGSAttackData* a_attack = nullptr);
		void EndTelegraph(RE::Actor* a_actor);
		bool StopsGameBlow(RE::Actor* a_attacker, RE::Actor* a_player);
		bool ReactedOurselves() const;  // to a blow of the game a moment ago: its own stagger would come on top
		void ResolveMeleeContact(RE::Actor* a_attacker, RE::Actor* a_target, const RE::NiPoint3& a_pos, const RE::NiPoint3& a_bladeVel);

		// Would a clean hit of this player swing kill the target? Same numbers as the hit itself uses.
		bool PredictKill(RE::Actor* a_target, const ActorCombatState& a_atk, bool& a_outBroken) const;

		bool IsPrecisionActive() const { return _precisionActive.load(std::memory_order_relaxed); }

		static void DispatchGraphEvent(RE::Actor* a_actor, const char* a_tag, const char* a_payload = "");
		// Something written into the animation that is playing: a sound is played, everything that is not about the swing itself is passed on
		static void EmitAnnotation(RE::Actor* a_actor, const std::string& a_text);
		// An arrow or spell met the player's guard. a_quality: 2 perfect parry, 1 parry, 0 block. Main thread.
		void OnProjectileStopped(RE::PlayerCharacter* a_player, const RE::NiPoint3& a_pos, const RE::NiPoint3& a_from, bool a_spell, int a_quality, float a_cost);
		static void PlaySoundByFormID(RE::FormID a_soundFormID, RE::Actor* a_from, const RE::NiPoint3& a_pos, float a_volume = 1.0f);
		static void PlayVolleyCue(RE::Actor* a_player);  // the archers are about to loose
		static void StopVolleyCue();                     // they loosed or gave up: the recording is longer than the wait
		static void PlayDodgeSound(RE::Actor* a_actor, bool a_roll);
		static void PlaySoundDescriptor(RE::BGSSoundDescriptorForm* a_desc, const RE::NiPoint3& a_pos, RE::NiAVObject* a_follow, float a_volume);

		// for logs and tests
		std::uint64_t GetParryCounter() const { return _parryCounter.load(std::memory_order_relaxed); }
		RE::FormID    GetLastParryAttacker() const { return _lastParryAttacker.load(std::memory_order_relaxed); }
		RE::NiPoint3  GetLastParryPos() const { return _lastParryPos; }
		std::uint64_t GetPlayerContactCounter() const { return _playerContactCounter.load(std::memory_order_relaxed); }
		std::uint64_t GetEnemyContactCounter() const { return _enemyContactCounter.load(std::memory_order_relaxed); }

	private:
		struct PrevBladeSeg
		{
			RE::NiPoint3 hilt{};
			RE::NiPoint3 tip{};
			bool         valid{ false };
		};

		static HitPush MakePush(RE::Actor* a_attacker, RE::Actor* a_target, const RE::NiPoint3& a_bladeVel, int a_tier);
		bool  ResolveDefense(RE::Actor* a_attacker, RE::Actor* a_target, const RE::NiPoint3& a_pos, const RE::NiPoint3& a_bladeVel, const ActorCombatState& a_atk);
		float PlayerHitMult(RE::Actor* a_target, const ActorCombatState& a_atk, bool& a_outBroken) const;
		bool  WouldKill(RE::Actor* a_target, const ActorCombatState& a_atk, bool a_broken, float a_mult) const;
		float BeforeCleanHit(RE::Actor* a_attacker, RE::Actor* a_target, const ActorCombatState& a_atk);
		void  AfterCleanHit(RE::Actor* a_attacker, RE::Actor* a_target, const RE::NiPoint3& a_bladeVel, const ActorCombatState& a_atk, int a_harder = 0);
		void  ResolveBashContact(RE::Actor* a_attacker, RE::Actor* a_target, const RE::NiPoint3& a_pos, bool a_realHit);  // real: the game hits as well, so other mods hear of it
		void  SpawnClashFeedback(RE::Actor* a_defender, RE::Actor* a_attacker, const RE::NiPoint3& a_pos, bool a_perfect, bool a_broken);
		void  DeliverAuthenticHit(RE::Actor* a_attacker, RE::Actor* a_target, bool a_isLeftHand);
		void  EvaluateActorSwing(RE::Actor* a_attacker, RE::PlayerCharacter* a_player);
		static void TellOfBlock(RE::Actor* a_attacker, RE::Actor* a_target, bool a_perfect);

		bool                         _installed{ false };
		bool                         _dataLoaded{ false };
		std::atomic<bool>            _precisionActive{ false };
		PRECISION_API::IVPrecision4* _precisionApi{ nullptr };

		std::mutex                                                            _bladeLock;
		std::unordered_map<RE::FormID, PrevBladeSeg>                          _prevBlades;
		std::unordered_map<RE::FormID, std::chrono::steady_clock::time_point> _nonSovDefenseCooldown;
		std::unordered_map<RE::FormID, float>                                 _hpBefore;       // under _bladeLock
		float                                                                 _dealt[2]{};     // recent clean player damage, light / heavy, before our multiplier
		float                                                                 _lastMult{ 1.0f };

		std::atomic<RE::FormID>    _leftToGame{ 0 };  // whose guard the game itself is dealing with right now (our defence is switched off)
		// Does Precision report enemies' blows at all? Switched off in its own menu it is still there, and then nothing could hurt the player.
		std::atomic<bool>              _precisionProven{ false };
		int                            _precisionSilent{ 0 };
		std::unordered_set<RE::FormID> _owed;  // under _bladeLock: the blade went through the player and Precision has not said so
		// The same for a single enemy: how many such blows in a row. From kSilent on the built-in blade decides for this one, until Precision reports it again.
		static constexpr int                _kSilent = 2;
		std::unordered_map<RE::FormID, int> _silent;  // under _bladeLock
		bool                                Unreported(RE::FormID a_attacker);
		std::atomic<std::int64_t>  _ownReaction{ 0 };  // steady_clock ticks
		std::atomic<std::uint64_t> _parryCounter{ 0 };
		std::atomic<RE::FormID>    _lastParryAttacker{ 0 };
		RE::NiPoint3               _lastParryPos{};
		std::atomic<std::uint64_t> _playerContactCounter{ 0 };
		std::atomic<std::uint64_t> _enemyContactCounter{ 0 };
	};
}
