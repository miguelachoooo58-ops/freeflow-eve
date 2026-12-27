#pragma once

#include "sovereign/CameraHold.h"
#include "sovereign/SovereignInput.h"

#include <chrono>

namespace TPC::Sovereign
{
	// Single owner of the player's yaw, ported from FreeFlowCombatPrototype (intent soft lock, block facing, attack targeting,
	// camera-relative stick). Two rules hold whenever Sovereign turns the player:
	//   1. the camera's world yaw changes only through the player's own look input;
	//   2. the stick keeps meaning "camera relative" although the character faces something else.
	class PlayerFacing
	{
	public:
		enum class Owner
		{
			kNone,
			kSoftLock,  // face the soft-lock target, stick strafes
			kBlock,     // face the attacker about to hit
			kAction,    // attack / bash / dodge / reaction: the pose driver turns the player through ApplyYaw
			kClash,     // another mod turns the player: we only keep everybody else from it
			kKillmove   // the engine's paired animation turns the player; only the camera is held
		};

		struct AttackAim
		{
			RE::Actor* target{ nullptr };
			float      yaw{ 0.0f };  // where to face when there is no target
			bool       hasYaw{ false };
		};

		static PlayerFacing& Get();

		void Install();
		void Clear();
		void Tick(RE::PlayerCharacter* a_player, float a_dt);

		// Turn the player to a world yaw this frame. The camera stays where the player pointed it.
		void ApplyYaw(RE::PlayerCharacter* a_player, float a_yaw);

		AttackAim  AimAttack(RE::PlayerCharacter* a_player, const InputSnapshot& a_in, float a_range, bool a_counter = false, bool a_air = false);
		RE::Actor* AimShot(RE::PlayerCharacter* a_player, float a_range, float& a_yaw);  // who a spell from afar is meant for: by where the camera looks, not the stick
		void       PinTarget(RE::Actor* a_actor, float a_seconds);  // the enemy just parried, blocked or dodged
		void       NotifyKill();
		RE::Actor* SoftTarget() const;
		Owner      GetOwner() const { return _owner; }
		bool       TDMConnected() const;

		// Camera world yaw (rad) right now, false outside the third-person state
		static bool CameraYaw(float& a_out);

		// hooks
		bool StickIsCameraRelative() const { return _stickRemap; }
		void OnLookInput(float a_yawDelta);
		void EnforceCamera(RE::ThirdPersonState* a_state);
		bool FreeCamera(RE::ThirdPersonState* a_state, bool a_sheathed);  // true: done, the game's own rule must not run

	private:
		using Clock = std::chrono::steady_clock;

		void       WatchHold(float a_dt);
		void       Decide(RE::PlayerCharacter* a_player, float a_dt);
		void       LetCameraGo(RE::PlayerCharacter* a_player, float a_dt);
		void       SetOwner(RE::PlayerCharacter* a_player, Owner a_owner);
		RE::Actor* PickTarget(RE::PlayerCharacter* a_player, const InputSnapshot& a_in, float a_range, bool a_counter) const;
		void       TickSoftLock(RE::PlayerCharacter* a_player, const InputSnapshot& a_in, float a_camYaw);
		void       SwitchTarget(RE::ActorHandle a_handle);
		RE::Actor* FindBlockThreat(RE::PlayerCharacter* a_player) const;
		RE::Actor* FindTarget(RE::PlayerCharacter* a_player, float a_yaw, bool a_neutral, float a_range) const;
		bool       CandidateValid(RE::PlayerCharacter* a_player, RE::Actor* a_actor, float a_range) const;

		bool  _installed{ false };
		Owner _owner{ Owner::kNone };
		bool  _tdmYaw{ false };
		bool  _stickRemap{ false };
		float _zReach{ 160.0f };  // height difference a target may have

		// camera hold
		CameraHold _hold;
		bool  _holdBroken{ false };
		float _lookStarve{ 0.0f };
		Clock::time_point _lookSeen{};

		// intent soft lock (FreeFlowCombatPrototype)
		RE::ActorHandle   _soft;
		RE::ActorHandle   _switchCandidate;
		RE::ActorHandle   _pin;
		Clock::time_point _awaySince{}, _switchSince{}, _pinUntil{}, _nextScan{}, _suppressUntil{};
	};
}
