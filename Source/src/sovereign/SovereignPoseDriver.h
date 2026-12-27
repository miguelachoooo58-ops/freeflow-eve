#pragma once

#include "sovereign/BodyMotion.h"
#include "sovereign/ClipBank.h"
#include "sovereign/GuardPose.h"
#include "sovereign/PoseClock.h"

#include <chrono>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace TPC::Sovereign
{
	struct PosePlayRequest
	{
		const ClipData* clip{ nullptr };
		float           speed{ 1.0f };           // used when no strike phase is given
		float           startTime{ 0.0f };
		bool            looping{ false };
		bool            upperBodyOnly{ false };
		bool            gamePose{ false };        // the game plays this move itself: its pose is shown, the clip only stands by
		float           blendHalfLife{ 0.085f }; // critically damped inertialization half-life (s), before the player's smoothing
		float           blowSec{ 0.0f };         // real seconds until the blow lands, 0 = none
		bool            extractRootMotion{ true };

		// Attack phases in clip time: windup until strikeStart, strike until strikeEnd, then recovery.
		// strikeEnd = 0 means "no phases, play everything at `speed`".
		float strikeStart{ 0.0f };
		float strikeEnd{ 0.0f };
		float windupSpeed{ 1.0f };
		float strikeSpeed{ 1.0f };
		float recoverSpeed{ 1.0f };
		float holdTime{ -1.0f };  // clip time of the telegraph hold
		float holdSec{ 0.0f };
		float easeFrom{ 1.0f };   // the windup starts at this share of windupSpeed ...
		float easeFull{ 0.0f };   // ... and has all of it from this clip time on

		// Motion warping: be `strikeDist` away from the target, with it at bearing `strikeYaw`, when the clip reaches impactTime.
		RE::FormID warpTargetID{ 0 };
		float      strikeDist{ 90.0f };
		float      strikeYaw{ 0.0f };     // rad, +right
		float      impactTime{ 0.30f };
		float      trackUntil{ 0.30f };   // clip time after which the facing is committed
		float      maxLunge{ 120.0f };    // extra travel the warp may add
		float      maxTurnRate{ 14.0f };  // rad/s

		// Flanking: be at strikeDist from the target in this world direction (seen from the target) at impact, travelling only while
		// the clip's feet are off the ground
		bool  flank{ false };
		float flankX{ 0.0f }, flankY{ 0.0f };

		// Started in a jump: the body keeps its momentum, bent towards the target, and the clip's own hop is flattened
		bool air{ false };

		// Turn to a fixed world yaw instead (free swings, reactions)
		bool  useTurnTo{ false };
		float turnToYaw{ 0.0f };

		// Decaying world-space push on top of the root motion (units/s, seconds)
		float kickX{ 0.0f };
		float kickY{ 0.0f };
		float kickTau{ 0.0f };
	};

	class SovereignPoseDriver
	{
	public:
		static SovereignPoseDriver& Get();

		void Install();             // ProcessPose hooks
		// An animation event for every listener but the game itself, which would act on it
		static void TellOthers(RE::Actor* a_actor, const char* a_tag, const char* a_payload = "");
		void InstallMotionHooks();  // character controller velocity hooks
		void ClearAll();

		void PlayClip(RE::Actor* a_actor, const PosePlayRequest& a_req);
		// Marks still to come in the running animation that set a variable for the next attack ("PIE.@SGVI|Branch|2"). Taken once.
		std::vector<std::string> TakeRouteMarks(RE::FormID a_formID);
		bool OwnsWholeBody(RE::FormID a_formID);  // legs included, so the steps the game hears in its own animation are not taken
		// Hands the body back to the game. The clip keeps playing its own recovery underneath while it fades out, so the body never drops
		// from the end of a cut into an idle pose. a_keepClip = false: somebody else's animation takes over right now.
		void ReleaseToLocomotion(RE::Actor* a_actor, float a_halfLifeSec = 0.12f, bool a_keepClip = true);
		void ForceReleaseImmediate(RE::Actor* a_actor);
		// Blend from the clip that is playing to the pose the game has underneath, or back (a guard)
		void ShowGamePose(RE::Actor* a_actor, bool a_on);
		// The clip plays on but no longer moves the body: somebody else is about to place it
		void PlayInPlace(RE::Actor* a_actor);
		// The body has just begun its death animation: blend from the last pose into it. EndDeathBlend when it goes limp.
		void BlendIntoDeath(RE::Actor* a_actor);
		void EndDeathBlend(RE::FormID a_formID);

		void TriggerHitstop(RE::Actor* a_actor, float a_durationSec);
		// Additive, physical body reaction. a_dir = world push direction, a_strength 0.3 (graze) .. 2 (huge).
		// Works on any actor, with or without a clip playing.
		void TriggerHitSpring(RE::Actor* a_actor, float a_dirX, float a_dirY, float a_strength, float a_twist);

		bool IsActorControlled(RE::FormID a_formID);
		// Where the game itself has the player's hands right now, whatever we show instead
		GuardHands GameHands();
		bool GetPlaybackStatus(RE::FormID a_formID, float& a_outTime, float& a_outDur, bool& a_outFinished, const ClipData*& a_outClip);
		// Real seconds until the clip reaches a_clipTime (phases, hold and hitstop included); 0 when already past it
		float RealTimeTo(RE::FormID a_formID, float a_clipTime);

		void OnProcessPose(RE::BShkbAnimationGraph* a_graph, RE::hkbGeneratorOutput& a_output);
		void TickMotionMainThread(RE::PlayerCharacter* a_player, float a_dt);
		// For this tick, move an actor that plays a clip at this velocity and turn it to this yaw within a_sec, instead of the clip's own motion
		void Steer(RE::Actor* a_actor, float a_vx, float a_vy, float a_yaw, float a_sec);
		// Stretch or drop the hold at the top of the wind-up so that the blow lands in a_sec (only before that point)
		void RetimeImpact(RE::FormID a_formID, float a_sec);
		// Real seconds before impact during which this attack's feet are free to travel
		static float FreeFootTime(const PosePlayRequest& a_req);
		static float WindupSec(const PosePlayRequest& a_req);  // real seconds until strikeStart, without a hold
		void GuardPlayerVelocity(float a_wallSec);  // cap the player's speed for this long (around timescale changes)
		static bool Velocity(RE::Actor* a_actor, float& a_vx, float& a_vy);  // what the body does right now, units per second
		void PublishAdditiveVelocity(RE::Actor* a_actor, float a_vxSkyrim, float a_vySkyrim, float a_ttlSec = 0.10f);
		void PruneStaleActors();
		static std::string MotionState(RE::Actor* a_actor);  // for the log: what the game makes of the speed we ask for
		bool Stuck(RE::FormID a_formID);  // sent somewhere, and something holds it up
		void HandBackUpdates();  // the game's own rules for whose animation is updated, before a save and after a fight

		struct DriverStats
		{
			bool          installed{ false };
			bool          motionHooksInstalled{ false };
			std::uint32_t activeSlots{ 0 };
			std::uint32_t totalSlots{ 0 };
			bool          tdmConnected{ false };
		};
		DriverStats GetStats();

		struct Spring3
		{
			float x[3]{};
			float v[3]{};
		};

		struct SteerCmd
		{
			bool  on{ false };
			float vx{ 0.0f }, vy{ 0.0f }, yaw{ 0.0f }, sec{ 0.1f };
		};

		struct Slot
		{
			RE::FormID      formID{ 0 };
			PosePlayRequest req{};
			bool            active{ false };
			bool            returningToVanilla{ false };
			std::int8_t     footIkBefore{ -1 };  // the graph's own setting while ours is in force
			bool            dying{ false };  // blending into the death animation: the only time a dead body is touched
			float           timeSec{ 0.0f };
			bool            clipFinished{ false };
			float           holdRemain{ 0.0f };
			float           hitstopRemain{ 0.0f };

			// main-thread motion bookkeeping
			float           motionTime{ 0.0f };  // clip time already turned into movement
			float           eventTime{ -1.0f };  // clip time up to which its annotations have been sent
			bool            routeTaken{ false };  // see TakeRouteMarks
			float           lungeUsed{ 0.0f };
			float           kickAge{ 0.0f };
			float           bodyYaw{ 0.0f };     // NPCs: heading owned by the clip, so the AI cannot keep steering a committed swing

			// others than the player: is the body getting where it is sent?
			BodyProgress    progress{};
			float           sentX{ 0.0f }, sentY{ 0.0f };          // units, since the last tick
			float           leftX{ 0.0f }, leftY{ 0.0f }, ours{ 0.0f };  // where we left it, and how much of that was our own step
			int             takenBefore{ 0 }, roundSide{ 0 };
			bool            measured{ false };

			SteerCmd        steer{};
			bool            airborne{ false };   // jump attacks only
			float           airWeight{ 0.0f };
			float           airVx{ 0.0f }, airVy{ 0.0f };

			std::chrono::steady_clock::time_point lastWallTick{};
			std::uint32_t   lastFrameMs{ 0 };            // the engine's clock at the last pose
			PoseClock       clock{};
			int             gaps{ 0 }, unposed{ 0 }, unposedInView{ 0 }, unposedMarked{ 0 }, unposedNotDue{ 0 }, pushed{ 0 };  // for the log
			bool            forced{ false };              // we asked the game to update this body's animation, see KeepPosing
			int             drawn{ 0 }, posed{ 0 };      // frames since the clip began, and how many of them the game asked for a pose

			// handing over: the released clip plays on and fades out, legs and upper body each at their own pace
			PosePlayRequest fade{};
			float           fadeHalf{ 0.12f };
			float           fadeSmoothing{ 1.0f };
			float           fadeLegs{ 1.0f }, fadeArms{ 1.0f };  // 0 = all clip, 1 = all game
			float           offLegs{ 0.0f }, offArms{ 0.0f };    // deg, how far the furthest joint has to go
			bool            moving{ false };

			// inertialization
			bool  hasPrevFinalPose{ false };
			bool  inertializePending{ false };
			bool  inertActive{ false };
			float inertElapsed{ 0.0f };
			float inertHalfLife{ 0.085f };
			float prevDt{ 1.0f / 60.0f };
			std::vector<BoneTransform> prevFinalPose;
			std::vector<BoneTransform> prevPrevFinalPose;
			struct BoneInertState
			{
				float x0Pos[3]{}, v0Pos[3]{}, x0Rot[3]{}, v0Rot[3]{};
			};
			std::vector<BoneInertState> inertBones;

			GuardHands gameHands{};  // player only

			// hit springs, axis-angle in actor space: torso, head, arms
			Spring3 torso, head, arms;
			float   springAge{ 99.0f };
		};

	private:
		void ProbePlayer(RE::PlayerCharacter* a_player, float a_dt);
		static void  ReportGaps(Slot& a_slot);
		static void  KeepPosing(RE::Actor* a_actor, Slot& a_slot);
		static void  LetGo(Slot& a_slot);
		static void  AdvanceClip(Slot& a_slot, float a_dt);  // hitstop, hold and phase speeds included
		static float PhaseSpeed(const Slot& a_slot, float a_time);
		static float RealSpan(const Slot& a_slot, float a_from, float a_to);
		void StepSlot(Slot& a_slot, const RE::hkaSkeleton* a_skel, RE::hkQsTransform* a_pose, std::int32_t a_numBones, RE::hkQsTransform* a_motion, float a_dt);
		void ApplyHitSprings(Slot& a_slot, const RE::hkaSkeleton* a_skel, RE::hkQsTransform* a_pose, std::int32_t a_numBones, float a_dt);

		float                _fightSec{ 0.0f };  // full animation rate for this much longer
		bool                 _installed{ false };
		bool                 _motionHooksInstalled{ false };
		std::recursive_mutex _lock;
		std::unordered_map<RE::FormID, Slot> _slots;
	};
}
