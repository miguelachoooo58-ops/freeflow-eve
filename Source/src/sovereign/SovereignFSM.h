#pragma once

#include "GuardTaps.h"
#include "sovereign/ClipBank.h"
#include "sovereign/GuardPose.h"
#include "sovereign/SovereignInput.h"
#include "sovereign/SovereignPoseDriver.h"
#include "sovereign/Stamina.h"

#include <cstdint>
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace TPC::Sovereign
{
	enum class CombatState : std::int32_t
	{
		kLocomotion     = 0,
		kBlockGuard     = 1,
		kLightAttack    = 2,
		kHeavyAttack    = 3,
		kBlockHit       = 4,
		kParryDeflect   = 5,
		kDodgeStep      = 6,
		kDodgeRoll      = 7,
		kGuardCounter   = 8,
		kDodgeAttack    = 9,
		kStagger        = 10,
		kGuardBroken    = 11,
		kPairedFinisher = 12,
		kBash           = 13,
		kDuck           = 14   // NPC: head down, a volley is coming
	};

	// A hit's effect on a body: where it is pushed (world) and how hard.
	struct HitPush
	{
		float x{ 0.0f };
		float y{ 0.0f };
		int   tier{ 1 };       // 0 flinch only, 1 light, 2 heavy, 3 huge
		float twist{ 0.0f };   // -1 .. 1, blade travelling left / right across the body
	};

	enum class SwingKind
	{
		kLight,
		kHeavy,
		kQuick,    // riposte out of a guard
		kGapClose  // running attack from mid range
	};

	struct ActorCombatState
	{
		RE::FormID    formID{ 0 };
		CombatState   state{ CombatState::kLocomotion };
		float         stateElapsed{ 0.0f };
		float         stateLimit{ 0.0f };  // leave the state after this long (reactions, guards); 0 = when the clip says so
		WeaponClassId weaponClass{ WeaponClassId::kSword1H };

		int   comboIndex{ 0 };
		int   packNext[2]{ 1, 1 };  // following the packs' rules: which light and which heavy attack the string goes on with
		int   packHeavy{ 1 }, packLight{ 1 };  // the ones that were next before the running attack began
		int   chargeTo{ -1 };       // player: the power button is held, and this heavy one could be a charged attack. 0 none, -1 not asked yet
		int   packPlayed{ 0 };      // which one was picked last
		int   chargeN{ 0 };         // player: a charged attack of a pack is being drawn or held, this one of the string
		float chargeSec{ 0.0f }, chargeWait{ 0.0f };
		float comboResetTimer{ 0.0f };
		float dodgeChainTimer{ 0.0f };
		float dodgeCooldown{ 0.0f };
		float guardCounterWindow{ 0.0f };
		float perfectDodgeWindow{ 0.0f };
		float blockStartElapsed{ 99.0f };
		GuardTaps guardTaps{};       // player: what tapping block over and over costs
		float     guardLate{ 0.0f };  // player: how old the guard of another mod counted as when it went up, see guardTaps
		bool  vanillaBlockMirrored{ false };
		GuardPose guardPose{};  // player: from raising the guard until it comes down, blocked hits included
		GuardWatch guardWatch{};  // player: whether the game's own guard really lifts the weapon
		float      sinceBlock{ 0.0f };  // player: seconds since the game stopped blocking
		float      gameGuardSec{ 0.0f };  // player: seconds the game has been blocking without us, by the key of another mod for example

		std::uint32_t swingId{ 0 };
		bool          hitWindowActive{ false };
		bool          prevHitWindowActive{ false };
		bool          isHeavySwing{ false };
		bool          isCounterSwing{ false };
		bool          isShieldSwing{ false };  // shield charge: the shield hits, not the blade
		bool          isLimbSwing{ false };    // a kick or a blow with the hand while holding a weapon: the blade does not hit
		bool          isBashSwing{ false };
		bool          evades{ false };         // a sidestep out of a pack, played by the attack button: protects like a quick step
		float         safeFrom{ 0.0f }, safeTo{ 0.0f };  // seconds of this attack in which its animator lets nothing hit
		bool          ownTiming{ false };      // played as its animator timed it, so its own marks say when the next move may begin
		bool          airAttack{ false };   // started in a jump
		bool          sprintAttack{ false };  // started out of a sprint
		bool          isPerilous{ false };  // normal blocks do not hold against this swing
		RE::FormID    lockedTargetID{ 0 };
		std::unordered_set<RE::FormID> hitTargetsThisSwing;
		int                            blow{ -1 };  // which hit window of the swing was opened last

		float posture{ 100.0f };
		float maxPosture{ 100.0f };
		float postureRegenDelay{ 0.0f };
		float postureBreakCooldown{ 0.0f };

		int   staggerCount{ 0 };       // recent staggers, for the no-stunlock rule
		float staggerWindow{ 0.0f };
		float poise{ 0.0f };           // seconds during which light hits only make the actor flinch
		int   armour{ 0 };             // creature: committed to its blow. 1 light hits do not stop it, 2 heavy ones neither
		int   heavyRow{ 0 };           // heavy hits in a row without the poise running out
		bool  halfGone{ false };       // posture has just fallen below half, nobody has shown it yet
		float openWindow{ 0.0f };      // creature: broken posture, takes bonus damage (a person's is the state kGuardBroken)
		float guardRemain{ 0.0f };     // NPC guard time left
		int   blockedInRow{ 0 };       // NPC: blocks since the guard went up
		int   enemyChainRemaining{ 0 };
		bool  chained{ false };        // NPC: this swing follows another one of the same string
		float swingX{ 0.0f }, swingY{ 0.0f }, swingNeed{ 0.0f };  // NPC: where the swing began and how far it has to carry
		float wayBlocked{ 0.0f };      // NPC: seconds since a lunge got stuck during which it does not try again from afar
	};

	class SovereignFSM
	{
	public:
		static SovereignFSM& Get();

		// Nobody may wait for the game while holding our lock: other threads of the game ask for our lock while holding one of its own (the behaviour
		// graph's, the physics world's, Precision's), and then both wait for ever. So whatever only has to be told to the game is done as soon as this
		// thread has let go of the lock, in order (at once if it holds none), and whatever has to be asked of it is asked under Loose.
		static void Afterwards(std::function<void()> a_do);
		class Loose
		{
		public:
			Loose();
			~Loose();
			Loose(const Loose&) = delete;
			Loose& operator=(const Loose&) = delete;

		private:
			int _held;
		};

		void ClearAll();
		void LetGo(RE::Actor* a_actor);
		void PruneStaleActors();
		void TickPlayer(RE::PlayerCharacter* a_player, float a_dt);
		void TickNPCs(RE::PlayerCharacter* a_player, float a_dt);  // every NPC Sovereign has touched, wherever it is

		ActorCombatState GetStateCopy(RE::FormID a_id) const;
		CombatState      GetState(RE::FormID a_id) const;
		bool             IsInIFrames(RE::FormID a_id) const;
		bool             IsOpen(RE::FormID a_id) const;  // guard or posture broken: the next blow is worth more
		bool             IsPerfectDodgeActive(RE::FormID a_id) const;
		bool             IsGuardingOrParrying(RE::FormID a_id, float& a_outBlockAge) const;
		float            PlayerGuardAge() const { return _playerGuard.load(std::memory_order_acquire); }  // seconds since the guard went up, below 0 without one; never waits
		// Can this actor be driven by Sovereign clips right now? (alive, on its feet, not in a paired or scripted animation)
		static bool      CanOwnPose(RE::Actor* a_actor);

		void EnterBlockHit(RE::Actor* a_actor, bool a_heavy, const HitPush& a_push);
		void EnterParryDeflect(RE::Actor* a_defender, bool a_perfect);
		// Returns false when the actor shrugged the hit off (poise, or too heavy a body): springs only.
		bool EnterReaction(RE::Actor* a_actor, const HitPush& a_hit);
		bool ShrugsHeavy(RE::FormID a_id);  // call it once per clean heavy hit: every third one in a row does not stagger, so nobody can be held for ever
		bool HalfwayBroken(RE::FormID a_id);  // true once when a blow has taken posture below half: a boss reels then, as a sign of what is coming
		void Flinch(RE::Actor* a_actor, const HitPush& a_push);  // somebody else decides about the stagger: only the springs, and the hit counts
		void EnterGuardBroken(RE::Actor* a_actor, const HitPush& a_push);
		bool StartNPCAttack(RE::Actor* a_npc, RE::Actor* a_target, SwingKind a_kind, int a_chainMore);
		void StartNPCEvade(RE::Actor* a_npc);  // step out of a beating
		bool StartNPCHop(RE::Actor* a_npc);    // a step forward, off a ledge; the caller moves the body
		void StartNPCGuard(RE::Actor* a_npc, float a_durationSec);
		void DropNPCGuard(RE::Actor* a_npc);
		bool KeepNPCDucked(RE::Actor* a_npc);  // call it every tick; without the call it stands up again. False: busy with something else
		void EnterPairedFinisher(RE::Actor* a_actor);
		void ExitPairedFinisher(RE::Actor* a_actor, bool a_blend = false);
		void ResetPostureAfterBreak(RE::FormID a_targetID);

		// How far away this NPC may start its next swing, from the clip it would use
		float NPCCommitRange(RE::Actor* a_npc);

		static WeaponClassId ClassifyWeapon(RE::Actor* a_actor);
		static bool          Casts(RE::Actor* a_actor, const ClipData& a_clip);  // this attack is a spell, the weapon does not strike
		static bool          HoldsWand(RE::Actor* a_actor);  // a one-handed weapon by its type, a staff by its maker's word: it does not cut
		static float         GetWeaponReachUnits(RE::Actor* a_actor);
		static float         WeaponSpeed(RE::Actor* a_actor);  // 1 = ordinary weapon of its class, WeaponSpeedMult included
		static bool          HasShield(RE::Actor* a_actor);
		static bool          IsHumanoidActor(RE::Actor* a_actor);
		static float         GetActorStamina(RE::Actor* a_actor);
		static void          ModifyActorStamina(RE::Actor* a_actor, float a_delta);
		// The player's: prices by the sliders, nothing in god mode
		static Stamina::Prices StaminaPrices();
		void                   Spend(RE::Actor* a_player, Stamina::Move a_move);
		static bool            CanAfford(RE::Actor* a_player, Stamina::Move a_move);
		void                   RecoverStamina(RE::PlayerCharacter* a_player, float a_dt);  // what the slider adds to the game's own recovery

		bool RegisterSwingHit(RE::FormID a_attackerID, RE::FormID a_targetID);
		bool ApplyPostureDamage(RE::FormID a_targetID, float a_amount, bool& a_outBroken);
		void SetCreatureArmour(RE::FormID a_id, int a_level);
		void ForgetStaggers(RE::FormID a_id);  // it has answered the beating
		void SetCreaturePeril(RE::FormID a_id, bool a_on);  // the blow it is striking counts as a heavy one that no normal guard holds

	private:
		class Hold
		{
		public:
			explicit Hold(SovereignFSM& a_fsm);
			~Hold();
			Hold(const Hold&) = delete;
			Hold& operator=(const Hold&) = delete;

		private:
			SovereignFSM& _fsm;
		};

		struct AttackPlan
		{
			const ClipData* clip{ nullptr };
			float impactSec{ 0.30f };
			float maxSpeed{ 1.40f };   // faster than this and the start of the windup is trimmed instead
			float minSpeed{ 0.70f };   // slower than this and the top of the windup is held instead
			float easeFrom{ 0.0f };    // > 0: never hold. The windup starts this much slower and gathers pace; if that is not enough, the blow comes sooner
			float strikeSpeed{ 1.10f };
			float recoverSpeed{ 1.00f };
			float lunge{ 120.0f };
			float turnRate{ 16.0f };
			float commitLead{ 0.05f }; // facing is locked this long before impact
			float blend{ 0.07f };
		};

		void TransitionState(RE::Actor* a_actor, ActorCombatState& a_st, CombatState a_newState, float a_releaseHalfLife = 0.12f);
		void TickRangedDodge(RE::PlayerCharacter* a_player, float a_dt);
		PosePlayRequest BuildAttack(RE::Actor* a_actor, const AttackPlan& a_plan) const;
		static void PlayAsMade(AttackPlan& a_plan, float a_tempo);
		void KeepPlayerHonest(RE::PlayerCharacter* a_player, bool a_gameBlocks, float a_dt);
		bool UpdateCharge(RE::PlayerCharacter* a_player, ActorCombatState& a_st, const InputSnapshot& a_in, const ClipData& a_clip, float a_t, float a_dt);
		// Main thread. Where the player steers, as seen on the screen, see Directions::Quarter
	public:
		static std::pair<int, int> StickOnScreen(RE::PlayerCharacter* a_player, const InputSnapshot& a_in);
	private:
		bool HoldIntoCharge(RE::PlayerCharacter* a_player, ActorCombatState& a_st, const InputSnapshot& a_in, const ClipData& a_clip, float a_t);
		bool PlayChargePart(RE::PlayerCharacter* a_player, ActorCombatState& a_st, const InputSnapshot& a_in, char a_part, int a_n);
		void StartPlayerAttack(RE::PlayerCharacter* a_player, ActorCombatState& a_st, const InputSnapshot& a_in, bool a_heavy, bool a_guardCounter, bool a_dodgeAttack, bool a_sprint, bool a_air = false, bool a_skill = false);
		void SetFlank(RE::PlayerCharacter* a_player, RE::Actor* a_target, PosePlayRequest& a_req, float a_sideDeg, float a_arcDeg) const;
		void TrackAir(RE::PlayerCharacter* a_player, float a_dt);
		float AirImpactSec(bool a_heavy, bool a_target) const;
		void StartPlayerBash(RE::PlayerCharacter* a_player, ActorCombatState& a_st, const InputSnapshot& a_in);
		void StartPlayerDodge(RE::PlayerCharacter* a_player, ActorCombatState& a_st, const InputSnapshot& a_in, bool a_roll);
		void StartPlayerBlock(RE::PlayerCharacter* a_player, ActorCombatState& a_st);
		void PlayGuard(RE::Actor* a_actor, const ActorCombatState& a_st);
		void PublishGraphVars(RE::Actor* a_actor, const ActorCombatState& a_st);
		void UpdateHitWindow(RE::Actor* a_actor, ActorCombatState& a_st, const ClipData* a_clip, float a_clipTime, bool a_bash);
		void PlayNPCSwing(RE::Actor* a_npc, RE::Actor* a_target, ActorCombatState& a_st, SwingKind a_kind, float a_impact);

		// The player's current time off the ground
		struct AirTime
		{
			bool  on{ false };
			bool  landed{ false };  // this tick
			bool  jumped{ false };  // a jump or a real drop, not a stair
			bool  used{ false };    // one attack per jump
			float sec{ 0.0f };
			float vz{ 0.0f };
			float gravity{ 686.0f };  // measured in flight
			float carried{ 0.0f };    // seconds of sinking without falling
			float toGround{ 0.0f };   // seconds until the feet touch
			float toStrike{ 0.0f };   // seconds until the blade is low enough for somebody standing below
		} _air;

		Stamina::Recovery                                _recovery;
		mutable std::recursive_mutex                     _lock;
		std::atomic<bool>                                _playerSafe{ false };  // iframes of the player's own dodge, to be read without the lock
		std::atomic<float>                               _playerGuard{ -1.0f };
		bool                                             _ourGuard{ false };    // we told the game that the player blocks and have not taken it back
		float                                            _strayGuard{ 0.0f };   // seconds for which that has been so without a guard of ours
		std::atomic<int>                                 _loose{ 0 };           // threads that hold on to an entry of _states without the lock
		std::unordered_map<RE::FormID, ActorCombatState> _states;
	};
}
