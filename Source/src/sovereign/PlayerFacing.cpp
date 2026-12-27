#include "sovereign/PlayerFacing.h"
#include "sovereign/Clash.h"
#include "sovereign/CreatureMotion.h"
#include "sovereign/GameVersion.h"
#include "Config.h"
#include "TrueDirectionalMovementAPI.h"
#include "sovereign/AimAssist.h"
#include "sovereign/SovereignFSM.h"
#include "sovereign/SovereignPairedFinisher.h"

namespace TPC::Sovereign
{
	namespace
	{
		constexpr float kPi = 3.14159265358979323846f;
		constexpr float kDeg = kPi / 180.0f;

		// FreeFlowCombatPrototype tuning
		constexpr float kAttackConeDeg = 70.0f;
		constexpr float kNeutralConeDeg = 90.0f;
		constexpr float kDistanceWeight = 0.60f;
		constexpr float kNearFallback = 220.0f;
		constexpr float kReleaseSec = 0.80f;
		constexpr float kSwitchSec = 0.16f;
		constexpr float kPostKillSec = 0.45f;
		constexpr float kBlockThreatRange = 350.0f;
		constexpr float kBlockThreatAngle = 80.0f * kDeg;
		constexpr float kBlockTurnSpeed = 20.0f;

		float Wrap(float a) { return std::remainder(a, 2.0f * kPi); }

		// FreeFlowCombatPrototype's CombatMath::FacingStep: a real angular cap that grows a little with the remaining angle
		float FacingStep(float a_current, float a_desired, float a_speed, float a_dt)
		{
			const float delta = Wrap(a_desired - a_current);
			const float limit = a_speed * std::max(a_dt, 0.0f) * (1.0f + 0.5f * std::abs(delta));
			return std::clamp(delta, -limit, limit);
		}

		float YawTo(const RE::NiPoint3& a_from, const RE::NiPoint3& a_to) { return std::atan2(a_to.x - a_from.x, a_to.y - a_from.y); }

		// It refuses a request for a version newer than itself, so ask only for what is used here: turning the player, there since 2.1.0
		TDM_API::IVTDM2* Tdm()
		{
			static TDM_API::IVTDM2* api = [] {
				auto* p = reinterpret_cast<TDM_API::IVTDM2*>(TDM_API::RequestPluginAPI(TDM_API::InterfaceVersion::V2));
				logger::info("PlayerFacing: True Directional Movement {}", p ? "connected" : "not found, turning the player directly");
				return p;
			}();
			return api;
		}

		// Can it be switched off altogether? Only 2.2.6 and newer say so; an older one is taken to be on
		bool TdmOn()
		{
			static auto* api = reinterpret_cast<TDM_API::IVTDM3*>(TDM_API::RequestPluginAPI(TDM_API::InterfaceVersion::V3));
			return !api || api->GetDirectionalMovementMode() != TDM_API::DirectionalMovementMode::kDisabled;
		}

		RE::ThirdPersonState* ThirdPerson()
		{
			auto* cam = RE::PlayerCamera::GetSingleton();
			if (!cam || !cam->currentState || cam->currentState->id != RE::CameraState::kThirdPerson) return nullptr;
			return static_cast<RE::ThirdPersonState*>(cam->currentState.get());
		}

		bool DeadOrDying(RE::Actor* a)
		{
			return a->IsDead() || a->AsActorState()->GetLifeState() == RE::ACTOR_LIFE_STATE::kDying;
		}

		bool Sees(RE::PlayerCharacter* a_player, RE::Actor* a_actor)
		{
			bool unused = false;
			return a_player->HasLineOfSight(a_actor, unused);
		}

		// ---- hooks -------------------------------------------------------------------------------------------------------

		// moveInputVec is relative to the character. While the lock turns the character away from the camera, rotate the
		// fresh input by the camera offset so the stick stays camera relative (FreeFlowCombatPrototype's InputHook).
		void RemapStick(RE::PlayerControlsData* a_data)
		{
			if (!a_data || !PlayerFacing::Get().StickIsCameraRelative()) return;
			const auto* tps = ThirdPerson();
			if (!tps) return;
			const float c = std::cos(tps->freeRotation.x), s = std::sin(tps->freeRotation.x);
			const auto  in = a_data->moveInputVec;
			a_data->prevMoveVec = in;
			a_data->moveInputVec = { in.x * c + in.y * s, in.y * c - in.x * s };
		}

		struct ThumbstickHook
		{
			static void thunk(RE::MovementHandler* a_this, RE::ThumbstickEvent* a_event, RE::PlayerControlsData* a_data)
			{
				func(a_this, a_event, a_data);
				RemapStick(a_data);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct MoveButtonHook
		{
			static void thunk(RE::MovementHandler* a_this, RE::ButtonEvent* a_event, RE::PlayerControlsData* a_data)
			{
				func(a_this, a_event, a_data);
				RemapStick(a_data);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct LookInputHook
		{
			static void thunk(RE::ThirdPersonState* a_this, const RE::NiPoint2& a_input)
			{
				float before = 0.0f, after = 0.0f;
				const bool ok = PlayerFacing::CameraYaw(before);
				func(a_this, a_input);
				if (ok && PlayerFacing::CameraYaw(after)) PlayerFacing::Get().OnLookInput(Wrap(after - before));
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct CameraUpdateHook
		{
			static void thunk(RE::ThirdPersonState* a_this, RE::BSTSmartPointer<RE::TESCameraState>& a_next)
			{
				auto& pf = PlayerFacing::Get();
				pf.EnforceCamera(a_this);
				func(a_this, a_next);
				pf.EnforceCamera(a_this);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// Here the game decides every frame whether the camera is free or hangs on the character's back. True Directional Movement answers in its
		// place, whether it comes before or after us, but passes the question on while its own movement is off (blocking, for one).
		struct FreeCameraHook
		{
			static void thunk(RE::ThirdPersonState* a_this, bool a_sheathed)
			{
				if (!PlayerFacing::Get().FreeCamera(a_this, a_sheathed)) func(a_this, a_sheathed);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	PlayerFacing& PlayerFacing::Get()
	{
		static PlayerFacing instance;
		return instance;
	}

	bool PlayerFacing::TDMConnected() const { return Tdm() != nullptr; }

	void PlayerFacing::Install()
	{
		if (_installed) return;
		_installed = true;
		REL::Relocation<std::uintptr_t> move{ RE::VTABLE_MovementHandler[0] };
		ThumbstickHook::func = move.write_vfunc(GameVersion::InputSlot(2), ThumbstickHook::thunk);
		MoveButtonHook::func = move.write_vfunc(GameVersion::InputSlot(4), MoveButtonHook::thunk);
		REL::Relocation<std::uintptr_t> tps{ RE::VTABLE_ThirdPersonState[0] };
		CameraUpdateHook::func = tps.write_vfunc(0x03, CameraUpdateHook::thunk);
		LookInputHook::func = tps.write_vfunc(0x0F, LookInputHook::thunk);
		FreeCameraHook::func = tps.write_vfunc(0x0D, FreeCameraHook::thunk);
		(void)Tdm();
		logger::info("PlayerFacing: hooked stick re-mapping, look input and third-person camera update");
	}

	bool PlayerFacing::CameraYaw(float& a_out)
	{
		auto* player = RE::PlayerCharacter::GetSingleton();
		const auto* tps = ThirdPerson();
		if (!player || !tps) return false;
		a_out = Wrap(player->data.angle.z + tps->freeRotation.x);
		return true;
	}

	void PlayerFacing::OnLookInput(float a_yawDelta)
	{
		_lookSeen = Clock::now();
		_hold.Look(a_yawDelta);
	}

	void PlayerFacing::EnforceCamera(RE::ThirdPersonState* a_state)
	{
		if (!_hold.On() || !a_state) return;
		if (auto* player = RE::PlayerCharacter::GetSingleton()) _hold.Apply(player->data.angle.z, a_state->freeRotation.x, a_state->freeRotationEnabled);
	}

	bool PlayerFacing::FreeCamera(RE::ThirdPersonState* a_state, bool a_sheathed)
	{
		if (!_hold.On() || !a_state) return false;
		if (auto* tdm = Tdm(); tdm && tdm->GetDirectionalMovementState()) return false;  // it keeps the camera free itself, and does more besides
		auto* player = RE::PlayerCharacter::GetSingleton();
		if (!player) return false;
		_hold.Apply(player->data.angle.z, a_state->freeRotation.x, a_state->freeRotationEnabled);
		if (!a_sheathed) {  // with a weapon in hand looking up and down belongs to the character, free camera or not
			player->data.angle.x -= a_state->freeRotation.y;
			a_state->freeRotation.y = 0.0f;
		}
		// Usually set by the rule we skip. Left alone, the feet would go on turning at the last speed.
		if (auto* process = player->GetActorRuntimeData().currentProcess; process && process->middleHigh) process->middleHigh->rotationSpeed.z = 0.0f;
		return true;
	}

	void PlayerFacing::Clear()
	{
		SetOwner(RE::PlayerCharacter::GetSingleton(), Owner::kNone);
		_soft = _switchCandidate = _pin = {};
		_pinUntil = {};
		_suppressUntil = {};
		_holdBroken = false;
		_hold.Drop();
		_stickRemap = false;
	}

	void PlayerFacing::SetOwner(RE::PlayerCharacter* a_player, Owner a_owner)
	{
		if (a_owner == _owner) return;
		const bool wantYaw = a_owner != Owner::kNone && a_owner != Owner::kKillmove;
		if (auto* tdm = Tdm()) {
			const auto handle = SKSE::GetPluginHandle();
			if (wantYaw && !_tdmYaw) {
				const auto r = tdm->RequestYawControl(handle, 0.0f);
				_tdmYaw = r == TDM_API::APIResult::OK || r == TDM_API::APIResult::AlreadyGiven;
				if (!_tdmYaw) return;  // another mod turns the player right now
			} else if (!wantYaw && _tdmYaw) {
				(void)tdm->ReleaseYawControl(handle);
				_tdmYaw = false;
			}
		}

		const bool wantHold = a_owner != Owner::kNone && a_owner != Owner::kClash && !_holdBroken;
		auto* tps = ThirdPerson();
		if (wantHold && a_player && tps) {
			if (!_hold.On()) _lookStarve = 0.0f;
			_hold.Take(a_player->data.angle.z + tps->freeRotation.x);
			EnforceCamera(tps);
		} else if (a_owner == Owner::kNone && !_holdBroken) {
			_hold.LetGo();
		} else if (!wantHold) {
			_hold.Drop();
		}
		_owner = a_owner;
		_stickRemap = _owner == Owner::kSoftLock || _owner == Owner::kBlock || _hold.LettingGo();
	}

	void PlayerFacing::ApplyYaw(RE::PlayerCharacter* a_player, float a_yaw)
	{
		if (!a_player) return;
		auto* tdm = Tdm();
		if (tdm && tdm->GetTargetLockState()) return;  // TDM's own lock already turns the player to its target
		float heading = std::fmod(a_yaw, 2.0f * kPi);
		if (heading < 0.0f) heading += 2.0f * kPi;
		const float delta = Wrap(heading - a_player->data.angle.z);
		if (std::abs(delta) < 1e-4f) return;

		if (tdm && _tdmYaw) {
			(void)tdm->SetPlayerYaw(SKSE::GetPluginHandle(), heading);
			// In directional mode TDM applies it. In its vanilla-style mode it stops turning the player while yaw is
			// externally owned, so the heading is written here (same as FreeFlowCombatPrototype).
			if (tdm->GetDirectionalMovementState()) return;
		}
		a_player->SetHeading(heading);
		if (auto* tps = ThirdPerson()) {
			tps->freeRotation.x = _hold.On() ? Wrap(_hold.Yaw() - heading) : Wrap(tps->freeRotation.x - delta);
		}
	}

	RE::Actor* PlayerFacing::SoftTarget() const
	{
		auto p = _soft.get();
		return p.get();
	}

	void PlayerFacing::NotifyKill()
	{
		_suppressUntil = Clock::now() + std::chrono::milliseconds(static_cast<int>(kPostKillSec * 1000.0f));
	}

	bool PlayerFacing::CandidateValid(RE::PlayerCharacter* a_player, RE::Actor* a_actor, float a_range) const
	{
		if (!a_actor || a_actor == a_player || !a_actor->Is3DLoaded() || a_actor->IsDisabled() || DeadOrDying(a_actor) ||
		    a_actor->IsPlayerTeammate() || !a_actor->IsHostileToActor(a_player) || SovereignPairedFinisher::Get().IsDoomed(a_actor->GetFormID()) ||
		    CreatureMotion::Of(a_actor->GetFormID()) == Carry::kUnder) {
			return false;
		}
		const auto  d = a_actor->GetPosition() - a_player->GetPosition();
		const float dist = d.Length();
		// Further than a lunge away only somebody who is fighting counts. A bandit who has not noticed anything turned the player to himself.
		if (dist > 460.0f && !a_actor->IsInCombat()) return false;
		return std::abs(d.z) < _zReach && dist <= a_range && std::hypot(d.x, d.y) > 0.001f;
	}

	RE::Actor* PlayerFacing::FindTarget(RE::PlayerCharacter* a_player, float a_yaw, bool a_neutral, float a_range) const
	{
		auto* lists = RE::ProcessLists::GetSingleton();
		if (!lists) return nullptr;
		const auto  from = a_player->GetPosition();
		const float cone = (a_neutral ? kNeutralConeDeg : kAttackConeDeg) * kDeg;
		RE::Actor*  best = nullptr;
		float       bestScore = 1e9f;
		for (auto& h : lists->highActorHandles) {
			auto p = h.get();
			if (!CandidateValid(a_player, p.get(), a_range)) continue;
			const float dist = from.GetDistance(p->GetPosition());
			const float ang = std::abs(Wrap(YawTo(from, p->GetPosition()) - a_yaw));
			if (ang > cone) continue;
			// Neutral used to mean "nearest"; a small angle term makes the enemy you are looking at win a near tie
			const float score = a_neutral ? 0.75f * dist / a_range + 0.25f * ang / cone
			                              : (1.0f - kDistanceWeight) * ang / cone + kDistanceWeight * dist / a_range;
			if (score < bestScore && Sees(a_player, p.get())) {
				bestScore = score;
				best = p.get();
			}
		}
		return best;
	}

	void PlayerFacing::PinTarget(RE::Actor* a_actor, float a_seconds)
	{
		if (!a_actor) return;
		_pin = a_actor->GetHandle();
		_pinUntil = Clock::now() + std::chrono::milliseconds(static_cast<int>(a_seconds * 1000.0f));
		if (_soft != _pin) SwitchTarget(_pin);
	}

	// The one targeting rule. Attacks use it at the press, the soft lock follows it continuously, so the character already
	// faces whoever the next attack would hit.
	RE::Actor* PlayerFacing::PickTarget(RE::PlayerCharacter* a_player, const InputSnapshot& a_in, float a_range, bool a_counter) const
	{
		const auto  me = a_player->GetPosition();
		const bool  neutral = !a_in.hasMoveInput;
		float       camYaw = a_player->data.angle.z;
		(void)CameraYaw(camYaw);
		const float want = neutral ? camYaw : a_in.moveWorldYaw;
		const auto  offStick = [&](RE::Actor* a) { return std::abs(Wrap(YawTo(me, a->GetPosition()) - want)); };

		// The enemy just parried (or blocked, or dodged) stays the target. A counter always goes to him; other attacks leave
		// only if the stick clearly points away.
		if (Clock::now() < _pinUntil) {
			auto p = _pin.get();
			if (p && CandidateValid(a_player, p.get(), a_range * 1.2f) && (a_counter || neutral || offStick(p.get()) <= 115.0f * kDeg)) return p.get();
		}
		auto* soft = SoftTarget();
		if (soft && !CandidateValid(a_player, soft, a_range)) soft = nullptr;
		if (soft && (neutral || offStick(soft) <= kAttackConeDeg * kDeg)) return soft;
		if (auto* t = FindTarget(a_player, want, neutral, a_range)) return t;
		// Nobody where the stick points: stay with the current opponent, else take whoever is right in front of the camera
		if (soft && me.GetDistance(soft->GetPosition()) <= 260.0f) return soft;
		return neutral ? nullptr : FindTarget(a_player, camYaw, true, kNearFallback);
	}

	PlayerFacing::AttackAim PlayerFacing::AimAttack(RE::PlayerCharacter* a_player, const InputSnapshot& a_in, float a_range, bool a_counter, bool a_air)
	{
		AttackAim aim;
		if (!a_player) return aim;
		// From a jump the target may be further below
		_zReach = a_air ? 280.0f : 160.0f;
		struct Reset
		{
			float& v;
			~Reset() { v = 160.0f; }
		} reset{ _zReach };
		if (auto* tdm = Tdm(); tdm && tdm->GetTargetLockState()) {
			auto t = tdm->GetCurrentTarget().get();
			if (t && CandidateValid(a_player, t.get(), a_range * 1.5f)) {
				aim.target = t.get();
				return aim;
			}
		}
		aim.yaw = a_player->data.angle.z;
		(void)CameraYaw(aim.yaw);
		if (a_in.hasMoveInput) aim.yaw = a_in.moveWorldYaw;
		aim.hasYaw = true;
		if (!a_counter && Clock::now() < _suppressUntil && a_in.hasMoveInput) {
			// just killed someone: only go for an enemy the stick points at
			aim.target = FindTarget(a_player, aim.yaw, false, a_range);
		} else {
			aim.target = PickTarget(a_player, a_in, a_range, a_counter);
		}
		if (aim.target && aim.target != SoftTarget()) SwitchTarget(aim.target->GetHandle());
		return aim;
	}

	RE::Actor* PlayerFacing::AimShot(RE::PlayerCharacter* a_player, float a_range, float& a_yaw)
	{
		(void)CameraYaw(a_yaw);
		const float before = std::exchange(_zReach, 0.6f * a_range);  // also from a wall
		RE::Actor*  target = nullptr;
		if (auto* tdm = Tdm(); tdm && tdm->GetTargetLockState()) {
			if (auto t = tdm->GetCurrentTarget().get(); t && CandidateValid(a_player, t.get(), a_range)) target = t.get();
		}
		if (!target) target = FindTarget(a_player, a_yaw, false, a_range);
		_zReach = before;
		return target;
	}

	void PlayerFacing::SwitchTarget(RE::ActorHandle a_handle)
	{
		_soft = a_handle;
		_switchCandidate = {};
		_awaySince = {};
	}

	// Follows PickTarget with a short dwell so a passing stick direction does not flip the lock, plus FreeFlowCombatPrototype's two
	// extras: centring the camera on another enemy switches, and turning camera and stick away for a while lets go.
	void PlayerFacing::TickSoftLock(RE::PlayerCharacter* a_player, const InputSnapshot& a_in, float a_camYaw)
	{
		const auto  now = Clock::now();
		const auto& cfg = GetSettings();
		if (auto cur = _soft.get(); cur && !CandidateValid(a_player, cur.get(), cfg.softLockRange * 1.1f)) _soft = {};
		if (now < _nextScan) return;
		_nextScan = now + std::chrono::milliseconds(50);

		const auto me = a_player->GetPosition();
		auto*      cur = SoftTarget();
		const auto offCam = [&](RE::Actor* a) { return std::abs(Wrap(YawTo(me, a->GetPosition()) - a_camYaw)); };
		auto*      want = PickTarget(a_player, a_in, cfg.softLockRange, false);
		const bool pinned = now < _pinUntil;
		if (cur && want == cur && !pinned && offCam(cur) >= 45.0f * kDeg) {
			auto* seen = FindTarget(a_player, a_camYaw, true, cfg.softLockRange);
			if (seen && seen != cur && offCam(seen) <= 20.0f * kDeg) want = seen;
		}
		if (!cur) {
			if (want && now >= _suppressUntil) SwitchTarget(want->GetHandle());
			return;
		}
		const float release = std::max(cfg.softLockReleaseAngleDeg, cfg.softLockAcquireAngleDeg + 10.0f) * kDeg;
		if (want == cur && !pinned && offCam(cur) > release &&
			(!a_in.hasMoveInput || std::abs(Wrap(YawTo(me, cur->GetPosition()) - a_in.moveWorldYaw)) > release)) {
			if (_awaySince == Clock::time_point{}) _awaySince = now;
			if (std::chrono::duration<float>(now - _awaySince).count() >= kReleaseSec) _soft = {};
			return;
		}
		_awaySince = {};
		if (!want || want == cur) {
			_switchCandidate = {};
			return;
		}
		if (want->GetHandle() != _switchCandidate) {
			_switchCandidate = want->GetHandle();
			_switchSince = now;
		}
		if (std::chrono::duration<float>(now - _switchSince).count() >= kSwitchSec) SwitchTarget(_switchCandidate);
	}

	RE::Actor* PlayerFacing::FindBlockThreat(RE::PlayerCharacter* a_player) const
	{
		auto* lists = RE::ProcessLists::GetSingleton();
		if (!lists) return nullptr;
		RE::Actor* best = nullptr;
		float      bestDist = kBlockThreatRange;
		const auto me = a_player->GetPosition();
		for (auto& h : lists->highActorHandles) {
			auto p = h.get();
			if (!CandidateValid(a_player, p.get(), bestDist)) continue;
			const auto st = SovereignFSM::Get().GetState(p->GetFormID());
			const auto as = p->AsActorState()->GetAttackState();
			const bool attacking = st == CombatState::kLightAttack || st == CombatState::kHeavyAttack ||
			                       (as >= RE::ATTACK_STATE_ENUM::kDraw && as <= RE::ATTACK_STATE_ENUM::kHit) || as == RE::ATTACK_STATE_ENUM::kBash;
			if (!attacking) continue;
			auto tgt = p->GetActorRuntimeData().currentCombatTarget.get();
			if (tgt && tgt.get() != a_player) continue;
			if (std::abs(Wrap(YawTo(p->GetPosition(), me) - p->data.angle.z)) > kBlockThreatAngle) continue;
			const float d = me.GetDistance(p->GetPosition());
			if (d < bestDist && Sees(a_player, p.get())) {
				bestDist = d;
				best = p.get();
			}
		}
		return best;
	}

	// If the engine never routes look input through the hooked function, holding the camera would freeze it.
	// Detect that and fall back to plain per-turn compensation for the rest of the session.
	void PlayerFacing::WatchHold(float a_dt)
	{
		if (!_hold.On() || _holdBroken) return;
		if (auto* pc = RE::PlayerControls::GetSingleton()) {
			const bool looking = std::hypot(pc->data.lookInputVec.x, pc->data.lookInputVec.y) > 0.05f;
			const bool seen = std::chrono::duration<float>(Clock::now() - _lookSeen).count() < 0.25f;
			_lookStarve = (looking && !seen) ? _lookStarve + a_dt : 0.0f;
			if (_lookStarve > 0.35f) {
				_holdBroken = true;
				_hold.Drop();
				logger::warn("PlayerFacing: look input bypasses the hooked handler; camera hold disabled for this session");
			}
		}
	}

	// Nobody turns the player any more. If the camera is about to hang on the character's back again, the character first turns to where it looks,
	// or the view would jump behind him.
	void PlayerFacing::LetCameraGo(RE::PlayerCharacter* a_player, float a_dt)
	{
		auto* tps = ThirdPerson();
		auto* tdm = Tdm();
		if (!tps || (tdm && tdm->GetTargetLockState())) {
			_hold.Drop();
		} else {
			const auto after = !tdm ? CameraHold::After::kBack :
			                   tdm->GetDirectionalMovementState() ? CameraHold::After::kFree :
			                   TdmOn() ? CameraHold::After::kSoon : CameraHold::After::kBack;
			float yaw = a_player->data.angle.z;
			bool  last = false;
			if (_hold.Step(a_dt, after, !a_player->IsAnimationDriven(), yaw, last)) {
				a_player->SetHeading(yaw < 0.0f ? yaw + 2.0f * kPi : yaw);
				if (last) tps->freeRotation.x = 0.0f;
				else EnforceCamera(tps);
			}
		}
		if (!_hold.On()) _stickRemap = false;
	}

	void PlayerFacing::Tick(RE::PlayerCharacter* a_player, float a_dt)
	{
		if (!a_player) return;
		Decide(a_player, a_dt);
		if (_hold.LettingGo()) LetCameraGo(a_player, a_dt);
	}

	void PlayerFacing::Decide(RE::PlayerCharacter* a_player, float a_dt)
	{
		auto& input = SovereignInput::Get();
		if (SovereignPairedFinisher::Get().IsActive()) {
			SetOwner(a_player, Owner::kKillmove);
			return;
		}
		if (Clash::Holds(a_player->GetFormID())) {
			SetOwner(a_player, Owner::kClash);
			return;
		}
		auto* tdm = Tdm();
		const bool locked = tdm && tdm->GetTargetLockState();
		if (!locked && ThirdPerson() && !input.ShouldOwnPlayerCombat() && input.ShouldOwnDodge()) {
			// Bow, staff, spells: only for the length of a dodge, or the body would turn into its own sidestep
			const auto s = SovereignFSM::Get().GetState(a_player->GetFormID());
			SetOwner(a_player, s == CombatState::kDodgeStep || s == CombatState::kDodgeRoll ? Owner::kAction : Owner::kNone);
			return;
		}
		if (!input.ShouldOwnPlayerCombat() || !ThirdPerson() || locked) {
			SetOwner(a_player, Owner::kNone);
			return;
		}

		WatchHold(a_dt);

		const auto in = input.GetSnapshot();
		const auto st = SovereignFSM::Get().GetState(a_player->GetFormID());
		const bool guarding = st == CombatState::kBlockGuard || st == CombatState::kBlockHit || st == CombatState::kParryDeflect;
		if (st != CombatState::kLocomotion && !guarding) {
			SetOwner(a_player, Owner::kAction);
			return;
		}

		float camYaw = a_player->data.angle.z;
		(void)CameraYaw(camYaw);
		if (guarding) {
			if (auto* threat = FindBlockThreat(a_player)) {
				SetOwner(a_player, Owner::kBlock);
				if (_owner == Owner::kBlock) {
					const float cur = a_player->data.angle.z;
					ApplyYaw(a_player, cur + FacingStep(cur, YawTo(a_player->GetPosition(), threat->GetPosition()), kBlockTurnSpeed, a_dt));
				}
				return;
			}
		}

		// While aiming, the camera follows the body, so whoever turns the body aims for the player. Ranged assist only bends the shots:
		// casting next to a blade also lets go of the melee lock.
		if (!guarding && AimAssist::Get().Aiming()) {
			SetOwner(a_player, Owner::kNone);
			return;
		}

		const auto& cfg = GetSettings();
		// Sprinting always releases the lock. Point the character where the stick points first, or the sprint would start sideways.
		if (_owner == Owner::kSoftLock && input.IsSprintingOverride() && in.hasMoveInput) ApplyYaw(a_player, in.moveWorldYaw);
		if (!cfg.softLockEnabled || a_player->IsInMidair() || a_player->AsActorState()->IsSprinting() || input.IsSprintingOverride() || a_player->IsAnimationDriven()) {
			SetOwner(a_player, Owner::kNone);
			return;
		}
		TickSoftLock(a_player, in, camYaw);
		auto* target = SoftTarget();
		if (!target) {
			SetOwner(a_player, Owner::kNone);
			return;
		}
		SetOwner(a_player, Owner::kSoftLock);
		if (_owner == Owner::kSoftLock) {
			const float cur = a_player->data.angle.z;
			ApplyYaw(a_player, cur + FacingStep(cur, YawTo(a_player->GetPosition(), target->GetPosition()), std::clamp(cfg.softLockTurnSpeedMult, 1.0f, 12.0f), a_dt));
		}
	}
}
