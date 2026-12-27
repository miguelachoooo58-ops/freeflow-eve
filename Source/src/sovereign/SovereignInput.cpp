#include "sovereign/SovereignInput.h"
#include "sovereign/Clash.h"
#include "sovereign/Feel.h"
#include "sovereign/GameVersion.h"
#include "sovereign/SovereignPairedFinisher.h"
#include "sovereign/ClipBank.h"
#include "sovereign/GameText.h"
#include "sovereign/SovereignFSM.h"
#include "Config.h"
#include "MenuUI.h"

#include <algorithm>
#include <cmath>

namespace TPC::Sovereign
{
	namespace
	{

		double GetIntentTTL(CombatIntent a_intent)
		{
			return static_cast<double>(Feel::RememberSec(GetSettings().inputBufferSec, a_intent == CombatIntent::kLightAttack || a_intent == CombatIntent::kHeavyAttack || a_intent == CombatIntent::kSkill));
		}

		// What the game's controls have on this button. Nothing here knows a key by its number, so every remapping works.
		std::string_view ControlOf(const RE::ButtonEvent* a_event)
		{
			if (const auto name = TextOf(a_event->QUserEvent().c_str()); !name.empty()) return name;
			const auto* map = RE::ControlMap::GetSingleton();
			return map && a_event->GetDevice() <= RE::INPUT_DEVICE::kGamepad ? map->GetUserEventName(a_event->GetIDCode(), a_event->GetDevice()) : std::string_view{};
		}

		int CodeOf(const RE::ButtonEvent* a_event)  // as in SKSE; -1 for what has none
		{
			const auto id = a_event->GetIDCode();
			switch (a_event->GetDevice()) {
			case RE::INPUT_DEVICE::kKeyboard: return id < 256 ? static_cast<int>(id) : -1;
			case RE::INPUT_DEVICE::kMouse: return id < 10 ? static_cast<int>(id) + 256 : -1;
			case RE::INPUT_DEVICE::kGamepad: {
				const auto code = SKSE::InputMap::GamepadMaskToKeycode(id);
				return code < SKSE::InputMap::kMaxMacros ? static_cast<int>(code) : -1;
			}
			default: return -1;
			}
		}

		bool DodgeOnSprint() { return GetSettings().dodgeEnabled && GetSettings().dodgeKey == 0; }

		// The guard: the game's own control for it, or a key of its own. Then the game's does nothing while we fight, so the two can no longer get in
		// each other's way (a power attack on the right mouse button used to raise the guard first).
		bool IsGuardKey(int a_code, std::string_view a_control)
		{
			const int own = GetSettings().blockKey;
			return own > 0 ? a_code == own : SameText(a_control, "Left Attack/Block");
		}

		float HoldToSprint() { return std::clamp(GetSettings().sprintHoldThresholdSec, 0.16f, 0.30f); }
		// A press up to this long was a tap, even when the sprint had just begun. Between the two there used to be a gap: a tap of 0.2 s with a
		// direction held was too long for a dodge and too short to see a sprint, so nothing seemed to happen
		// (tools/sim_dodge_taps.py: four in ten taps of 0.17 s, nine in ten of 0.20 s, at any frame rate).
		float LongestTap() { return std::max(0.30f, HoldToSprint() + 0.08f); }

		std::atomic<int*>   g_waiting{ nullptr };
		std::atomic<double> g_waitingSince{ -10.0 };

		bool HasLeftHandMagic(RE::PlayerCharacter* a_player)
		{
			if (!a_player) return false;
			if (auto* leftEq = a_player->GetEquippedObject(true)) {
				if (leftEq->As<RE::SpellItem>()) return true;
				if (auto* w = leftEq->As<RE::TESObjectWEAP>(); w && w->IsStaff()) return true;
			}
			return false;
		}

		bool IsBeastForm(RE::PlayerCharacter* a_player)
		{
			if (!a_player) return false;
			if (auto* race = a_player->GetRace()) {
				const char* edid = race->GetFormEditorID();
				if (edid) {
					const std::string_view sv(edid);
					if (HasText(sv, "Werewolf") ||
					    HasText(sv, "VampireLord") ||
					    HasText(sv, "DLC1VampireBeast")) {
						return true;
					}
				}
			}
			return false;
		}

		void SetPlayerSprintState(RE::PlayerCharacter* a_player, bool a_sprint)
		{
			if (!a_player) return;
			auto* st = a_player->AsActorState();
			if (!st) return;
			const bool cur = (st->actorState1.sprinting != 0);
			if (cur == a_sprint) return;
			st->actorState1.sprinting = a_sprint ? 1 : 0;
			SovereignFSM::Afterwards([=] { a_player->NotifyAnimationGraph(a_sprint ? "sprintStart" : "sprintStop"); });
		}

		// Suppress vanilla AttackBlockHandler::ProcessButton when Sovereign owns 3P melee combat,
		// EXCEPT let Left Attack/Block pass through when player holds a Spell or Staff in their left hand (Spellsword!)
		struct AttackBlockButtonHook
		{
			static void thunk(RE::AttackBlockHandler* a_this, RE::ButtonEvent* a_event, RE::PlayerControlsData* a_data)
			{
				if (SovereignInput::Get().ShouldOwnPlayerCombat()) {
					if (a_event && HasLeftHandMagic(RE::PlayerCharacter::GetSingleton())) {
						if (SameText(ControlOf(a_event), "Left Attack/Block")) {
							func(a_this, a_event, a_data);
							return;
						}
					}
					return;
				}
				func(a_this, a_event, a_data);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// One button: tap to dodge, hold to sprint
		// - Tap (up to LongestTap): suppressed here until holdThresh, queued as 8-way Dodge on release.
		// - Hold (>= holdThresh while moving): synthesizes a clean IsDown() edge into vanilla SprintHandler::ProcessButton
		//   so 100% native Skyrim sprint (380+ u/s, sprint anim, TDM/SmoothCam sprint camera, stamina, perks) engages!
		struct SprintButtonHook
		{
			static inline bool s_sprintForwarded{ false };

			static void thunk(RE::SprintHandler* a_this, RE::ButtonEvent* a_event, RE::PlayerControlsData* a_data)
			{
				if (a_event && DodgeOnSprint() && SovereignInput::Get().ShouldOwnDodge()) {  // with a dodge key of its own, sprint is the game's alone
					const float holdThresh = HoldToSprint();
					if (a_event->IsDown()) {
						s_sprintForwarded = false;
						return;
					}
					if (a_event->IsPressed()) {
						if (!s_sprintForwarded) {
							const auto snap = SovereignInput::Get().GetSnapshot();
							if (a_event->HeldDuration() >= holdThresh && snap.hasMoveInput) {
								s_sprintForwarded = true;
								const float savedHeld = a_event->heldDownSecs;
								a_event->heldDownSecs = 0.0f;  // Native IsDown() edge!
								func(a_this, a_event, a_data);
								a_event->heldDownSecs = savedHeld;
								return;
							}
							return;
						}
						func(a_this, a_event, a_data);
						return;
					}
					if (a_event->IsUp()) {
						if (s_sprintForwarded) {
							s_sprintForwarded = false;
							func(a_this, a_event, a_data);
						}
						return;
					}
					return;
				}
				s_sprintForwarded = false;
				func(a_this, a_event, a_data);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	SovereignInput& SovereignInput::Get()
	{
		static SovereignInput instance;
		return instance;
	}

	double SovereignInput::NowSec()
	{
		using namespace std::chrono;
		static const auto t0 = steady_clock::now();
		return duration<double>(steady_clock::now() - t0).count();
	}

	void SovereignInput::WaitForKey(int* a_setting)
	{
		g_waiting = a_setting;
		g_waitingSince = NowSec();
	}

	bool SovereignInput::WaitsForKey(const int* a_setting) { return a_setting && g_waiting == a_setting && NowSec() - g_waitingSince < 0.5; }

	void SovereignInput::AssignKey(int* a_setting, int a_code)
	{
		auto& s = GetMutableSettings();
		for (int* other : { &s.dodgeKey, &s.powerAttackKey, &s.skillKey, &s.blockKey }) {
			if (other != a_setting && a_code != 0 && *other == a_code) *other = 0;
		}
		*a_setting = a_code;
		g_waiting = nullptr;
	}

	int SovereignInput::PriorityOf(CombatIntent a_i)
	{
		switch (a_i) {
		case CombatIntent::kBlock:       return 50;
		case CombatIntent::kBash:        return 45;
		case CombatIntent::kDodge:       return 40;
		case CombatIntent::kFinisher:    return 35;
		case CombatIntent::kSkill:       return 32;
		case CombatIntent::kHeavyAttack: return 30;
		case CombatIntent::kLightAttack: return 20;
		default:                         return 0;
		}
	}

	void SovereignInput::Install()
	{
		if (_installed) return;
		_installed = true;

		if (auto* mgr = RE::BSInputDeviceManager::GetSingleton()) {
			mgr->AddEventSink(this);
		}
		InstallHandlerSuppressionHooks();
		logger::info("SovereignInput: installed raw input sink + AttackBlock/Sprint combat suppression hooks");
	}

	void SovereignInput::InstallHandlerSuppressionHooks()
	{
		{
			REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE_AttackBlockHandler[0] };
			AttackBlockButtonHook::func = vtbl.write_vfunc(GameVersion::InputSlot(4), AttackBlockButtonHook::thunk);
		}
		{
			REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE_SprintHandler[0] };
			SprintButtonHook::func = vtbl.write_vfunc(GameVersion::InputSlot(4), SprintButtonHook::thunk);
		}
	}

	void SovereignInput::Clear()
	{
		std::scoped_lock l(_lock);
		_snap = InputSnapshot{};
		_wDown = _sDown = _aDown = _dDown = false;
		_padX = _padY = 0.0f;
		_heavyPromotedThisPress = false;
		_dodgeBtnDown = false;
		_dodgeHoldSec = 0.0f;
		_sprintEngagedThisHold = false;
		_wasOwningCombat = false;
		_queueCount = 0;
	}

	bool SovereignInput::BlockingMenu()
	{
		auto* ui = RE::UI::GetSingleton();
		if (!ui || ui->GameIsPaused() || ui->IsApplicationMenuOpen()) return true;
		if (ui->IsMenuOpen("Dialogue Menu") || ui->IsMenuOpen("InventoryMenu") ||
		    ui->IsMenuOpen("MagicMenu") || ui->IsMenuOpen("ContainerMenu") ||
		    ui->IsMenuOpen("FavoritesMenu") || ui->IsMenuOpen("TweenMenu") ||
		    ui->IsMenuOpen("Console") || ui->IsMenuOpen("Main Menu") ||
		    ui->IsMenuOpen("Loading Menu") || ui->IsMenuOpen("MessageBoxMenu") ||
		    ui->IsMenuOpen("BarterMenu") || ui->IsMenuOpen("GiftMenu") ||
		    ui->IsMenuOpen("Crafting Menu") || ui->IsMenuOpen("Lockpicking Menu") ||
		    ui->IsMenuOpen("Sleep/Wait Menu") || ui->IsMenuOpen("Book Menu") ||
		    ui->IsMenuOpen("MapMenu") || ui->IsMenuOpen("StatsMenu") ||
		    ui->IsMenuOpen("Journal Menu") || ui->IsMenuOpen("Training Menu") ||
		    ui->IsMenuOpen("RaceSex Menu") || ui->IsMenuOpen("CustomMenu") ||
		    ui->IsMenuOpen("Mod Manager Menu") || ui->IsMenuOpen("SKSEMenuFramework")) {
			return true;
		}
		return false;
	}

	const char* SovereignInput::WhyNotReady()
	{
		const auto& s = GetSettings();
		if (!s.enabled) return "the mod is switched off";
		if (!ClipBank::Get().IsLoaded()) return "the animations are not loaded";
		if (BlockingMenu()) return "a menu is open";

		auto* player = RE::PlayerCharacter::GetSingleton();
		if (!player || player->IsDead()) return "no living player";
		if (player->IsOnMount()) return "riding";
		if (player->AsActorState()->IsSwimming()) return "swimming";
		if (player->IsSneaking()) return "sneaking";
		if (!s.jumpAttacksEnabled && player->IsInMidair()) return "in the air";
		if (IsBeastForm(player)) return "in beast form";
		if (player->AsActorState()->GetWeaponState() != RE::WEAPON_STATE::kDrawn) return "no weapon drawn";
		// A killmove somebody else started (Kaputt NG, the game itself): its paired animation owns the body. Our state machine, pose
		// and graph events stay out until it is over.
		if (!SovereignPairedFinisher::Get().IsActive() && (player->IsInKillMove() || SovereignPairedFinisher::IsInPairedAnimation(player))) return "in a killmove or another paired animation";

		if (Clash::Holds(0x14)) return "in a weapon clash";

		auto* cam = RE::PlayerCamera::GetSingleton();
		if (!cam || !cam->IsInThirdPerson()) return "not in third person";
		return nullptr;
	}

	bool SovereignInput::RangedInHand()
	{
		auto* player = RE::PlayerCharacter::GetSingleton();
		auto* eqR = player ? player->GetEquippedObject(false) : nullptr;
		if (!eqR) return HasLeftHandMagic(player);  // empty right hand and a spell or staff in the left: the game casts
		if (auto* w = eqR->As<RE::TESObjectWEAP>()) return w->IsBow() || w->IsCrossbow() || w->IsStaff();
		return eqR->As<RE::SpellItem>() != nullptr;
	}

	bool SovereignInput::BeastForm() { return IsBeastForm(RE::PlayerCharacter::GetSingleton()); }

	bool SovereignInput::ShouldOwnPlayerCombat() const { return PlayerReady() && !RangedInHand(); }

	bool SovereignInput::ShouldOwnDodge() const { return PlayerReady(); }

	void SovereignInput::QueueIntent(CombatIntent a_intent)
	{
		if (a_intent == CombatIntent::kNone) return;
		std::scoped_lock l(_lock);
		const double now = NowSec();
		// Purge expired or duplicate entries
		int dst = 0;
		for (int i = 0; i < _queueCount; ++i) {
			if ((now - _queue[i].timestampSec) <= GetIntentTTL(_queue[i].intent) && _queue[i].intent != a_intent) {
				_queue[dst++] = _queue[i];
			}
		}
		_queueCount = dst;
		if (_queueCount < 8) {
			_queue[_queueCount++] = QueuedItem{ a_intent, now };
			if (a_intent == CombatIntent::kDodge) {
				_dodgeAskedAt = now;
				_dodgeWhy = nullptr;
			}
		}
	}

	void SovereignInput::NoteDodge(const char* a_why, bool a_wait)
	{
		std::scoped_lock l(_lock);
		if (_dodgeAskedAt < 0.0) return;
		_dodgeWhy = a_why;
		const double now = NowSec();
		if (!a_wait || now - _dodgeAskedAt > 0.80) return;
		for (int i = 0; i < _queueCount; ++i) {
			if (_queue[i].intent == CombatIntent::kDodge && now - _queue[i].timestampSec <= GetIntentTTL(CombatIntent::kDodge)) _queue[i].timestampSec = now;
		}
	}

	CombatIntent SovereignInput::PeekIntent() const
	{
		std::scoped_lock l(_lock);
		const double now = NowSec();
		CombatIntent best = CombatIntent::kNone;
		int bestPri = -1;
		for (int i = 0; i < _queueCount; ++i) {
			if ((now - _queue[i].timestampSec) > GetIntentTTL(_queue[i].intent)) continue;
			const int p = PriorityOf(_queue[i].intent);
			if (p > bestPri) {
				bestPri = p;
				best = _queue[i].intent;
			}
		}
		return best;
	}

	CombatIntent SovereignInput::ConsumeIntent()
	{
		std::scoped_lock l(_lock);
		const double now = NowSec();
		int bestIdx = -1;
		int bestPri = -1;
		for (int i = 0; i < _queueCount; ++i) {
			if ((now - _queue[i].timestampSec) > GetIntentTTL(_queue[i].intent)) continue;
			const int p = PriorityOf(_queue[i].intent);
			if (p > bestPri) {
				bestPri = p;
				bestIdx = i;
			}
		}
		if (bestIdx < 0) return CombatIntent::kNone;
		const CombatIntent out = _queue[bestIdx].intent;
		_queue[bestIdx] = _queue[--_queueCount];
		return out;
	}

	bool SovereignInput::ConsumeSpecificIntent(CombatIntent a_intent)
	{
		std::scoped_lock l(_lock);
		const double now = NowSec();
		for (int i = 0; i < _queueCount; ++i) {
			if ((now - _queue[i].timestampSec) <= GetIntentTTL(_queue[i].intent) && _queue[i].intent == a_intent) {
				_queue[i] = _queue[--_queueCount];
				if (a_intent == CombatIntent::kDodge) _dodgeAskedAt = -1.0;
				return true;
			}
		}
		return false;
	}

	void SovereignInput::ClearIntents()
	{
		std::scoped_lock l(_lock);
		_queueCount = 0;
	}

	void SovereignInput::EndSprintForAttack()
{
	{
		std::scoped_lock l(_lock);
		if (_sprintEngagedThisHold) _dodgeHoldSec = std::max(_dodgeHoldSec, 1.0f);  // it has become an attack: letting go is no tap any more
	}
	SetPlayerSprintState(RE::PlayerCharacter::GetSingleton(), false);
}

	void SovereignInput::EndSprintForGuard()
	{
		{
			std::scoped_lock l(_lock);
			_sprintEngagedThisHold = _dodgeBtnDown = false;
			_dodgeHoldSec = 0.0f;
		}
		SetPlayerSprintState(RE::PlayerCharacter::GetSingleton(), false);
	}

	void SovereignInput::ClearAttackIntents()
	{
		std::scoped_lock l(_lock);
		int dst = 0;
		for (int i = 0; i < _queueCount; ++i) {
			const auto it = _queue[i].intent;
			if (it != CombatIntent::kLightAttack && it != CombatIntent::kHeavyAttack && it != CombatIntent::kSkill) {
				_queue[dst++] = _queue[i];
			}
		}
		_queueCount = dst;
	}

	InputSnapshot SovereignInput::GetSnapshot() const
	{
		std::scoped_lock l(_lock);
		return _snap;
	}

	void SovereignInput::Update(float a_dt)
	{
		const char* const notReady = WhyNotReady();
		const bool ownNow = !notReady, melee = ownNow && !RangedInHand();
		auto* player = RE::PlayerCharacter::GetSingleton();
		bool startSprintNow = false;
		bool stopSprintNow = false;

		{
			std::scoped_lock l(_lock);
			// A button that is down says so in every frame. One that has gone quiet was let go where we could not see it: in a menu, or while
			// another window was in front. Sprint used to stay on like that, and every guard fell in the frame it was raised until the next dodge.
			// Three ticks as well, so that neither a stutter nor the first frame after a pause drops a button that is still held.
			const auto quiet = [now = NowSec()](Seen& a_seen) { return ++a_seen.ticks > 3 && now - a_seen.at > 0.20; };
			const bool blockQuiet = quiet(_blockSeen), attackQuiet = quiet(_attackSeen), sprintQuiet = quiet(_sprintSeen);
			if (_snap.blockHeld && blockQuiet) _snap.blockHeld = false;
			if (_snap.attackHeld && attackQuiet) _snap.attackHeld = false;
			_snap.powerHeld = _powerAt >= 0.0 && NowSec() - _powerAt < 0.15;
			_snap.powerHoldSec = _snap.powerHeld && _powerSince >= 0.0 ? static_cast<float>(NowSec() - _powerSince) : 0.0f;
			if (_dodgeBtnDown && sprintQuiet) {
				logger::info("Input: the sprint button was let go unseen, {:.1f} s ago", NowSec() - _sprintSeen.at);
				if (_sprintEngagedThisHold && DodgeOnSprint()) stopSprintNow = true;
				_dodgeBtnDown = _sprintEngagedThisHold = _snap.dodgeHeld = false;
				_dodgeHoldSec = 0.0f;
			}
			if (_dodgeAskedAt >= 0.0) {
				if (!ownNow) _dodgeWhy = notReady;
				bool open = ownNow;
				if (open) {
					const double now = NowSec();
					open = std::any_of(_queue, _queue + _queueCount, [&](const QueuedItem& a_item) {
						return a_item.intent == CombatIntent::kDodge && now - a_item.timestampSec <= GetIntentTTL(CombatIntent::kDodge);
					});
				}
				if (!open) {
					logger::info("Dodge refused: {}, for {:.2f} s after the press", _dodgeWhy ? _dodgeWhy : "something else came first", NowSec() - _dodgeAskedAt);
					_dodgeAskedAt = -1.0;
				}
			}
			// Clean transition out of Sovereign ownership (menu opened, weapon sheathed, crouched, 1P, etc.)
			if (!ownNow) {
				if (_wasOwningCombat) {
					_snap.attackHeld = false;
					_snap.attackHoldSec = 0.0f;
					_snap.blockHeld = false;
					_snap.blockHoldSec = 0.0f;
					_snap.dodgeHeld = false;
					_heavyPromotedThisPress = false;
					if (_sprintEngagedThisHold && DodgeOnSprint()) {
						stopSprintNow = true;
					}
					_dodgeBtnDown = false;
					_dodgeHoldSec = 0.0f;
					_sprintEngagedThisHold = false;
					_queueCount = 0;
					_wasOwningCombat = false;
				}
			} else {
				_wasOwningCombat = true;
			}
			if (ownNow && !melee) {  // bow, staff, spell: attack and block belong to the game
				_snap.attackHeld = _snap.blockHeld = false;
				_heavyPromotedThisPress = false;
			}

			if (_snap.attackHeld) {
				_snap.attackHoldSec += a_dt;
				if (GetSettings().holdAttack == 0 && !_heavyPromotedThisPress && _snap.attackHoldSec >= std::clamp(GetSettings().heavyHoldSec, 0.12f, 0.40f)) {
					_heavyPromotedThisPress = true;
					// Promote held LMB/RT into Heavy Attack intent seamlessly (zero dropped holds!)
					if (_queueCount < 8) {
						_queue[_queueCount++] = QueuedItem{ CombatIntent::kHeavyAttack, NowSec() };
					}
				}
			} else {
				_snap.attackHoldSec = 0.0f;
				_heavyPromotedThisPress = false;
			}
			if (_snap.blockHeld) {
				_snap.blockHoldSec += a_dt;
			} else {
				_snap.blockHoldSec = 0.0f;
			}

			// Combine keyboard WASD + Gamepad left stick
			float mx = (_dDown ? 1.0f : 0.0f) - (_aDown ? 1.0f : 0.0f);
			float my = (_wDown ? 1.0f : 0.0f) - (_sDown ? 1.0f : 0.0f);
			if (std::hypot(_padX, _padY) > 0.22f) {
				mx = _padX;
				my = _padY;
			}
			const float len = std::hypot(mx, my);
			_snap.hasMoveInput = (len > 0.15f);
			if (_snap.hasMoveInput) {
				_snap.moveX = mx / len;
				_snap.moveY = my / len;
			} else {
				_snap.moveX = 0.0f;
				_snap.moveY = 0.0f;
			}

			// Track hold time so release knows whether this was a short tap (Dodge) or hold (Sprint!)
			if (_dodgeBtnDown) _dodgeHoldSec += a_dt;
			if (ownNow && _dodgeBtnDown) {
				const float holdThresh = HoldToSprint();
				if (!_sprintEngagedThisHold && _dodgeHoldSec >= holdThresh && _snap.hasMoveInput) {
					_sprintEngagedThisHold = true;
					// If SprintButtonHook didn't receive a userEvent-bound Sprint event (e.g. remapped key or raw hardware injection),
					// engage sprint directly as fallback!
					if (DodgeOnSprint() && !SprintButtonHook::s_sprintForwarded) {
						startSprintNow = true;
					}
				} else if (DodgeOnSprint() && _sprintEngagedThisHold && !_snap.hasMoveInput && !SprintButtonHook::s_sprintForwarded) {
					stopSprintNow = true;
				}
			}

			// Compute exact camera-relative 360-degree movement heading in world space
			float camYaw = 0.0f;
			if (player) {
				camYaw = player->GetAngleZ();
				if (auto* cam = RE::PlayerCamera::GetSingleton();
				    cam && cam->currentState && cam->currentState->id == RE::CameraState::kThirdPerson) {
					auto* tps = static_cast<RE::ThirdPersonState*>(cam->currentState.get());
					camYaw = player->GetAngleZ() + tps->freeRotation.x;
				}
			}
			if (_snap.hasMoveInput) {
				// Local (+X right, +Y forward) -> world angle (0 = +Y north, +pi/2 = +X east)
				_snap.moveWorldYaw = camYaw + std::atan2(_snap.moveX, _snap.moveY);
			} else {
				_snap.moveWorldYaw = camYaw;
			}
		}

		if (startSprintNow && player && !player->IsInMidair()) {
			const float stam = player->AsActorValueOwner()
				? player->AsActorValueOwner()->GetActorValue(RE::ActorValue::kStamina)
				: 100.0f;
			if (stam > 2.0f) {
				SetPlayerSprintState(player, true);
			}
		} else if (stopSprintNow && player) {
			SetPlayerSprintState(player, false);
		}
	}

	RE::BSEventNotifyControl SovereignInput::ProcessEvent(RE::InputEvent* const* a_event, RE::BSTEventSource<RE::InputEvent*>*)
	{
		if (!a_event) return RE::BSEventNotifyControl::kContinue;

		const bool ownDodge = ShouldOwnDodge(), ownCombat = ownDodge && !RangedInHand();

		for (auto* ev = *a_event; ev != nullptr; ev = ev->next) {
			if (ev->eventType == RE::INPUT_EVENT_TYPE::kThumbstick) {
				auto* ts = ev->AsThumbstickEvent();
				if (ts && ts->IsLeft()) {
					std::scoped_lock l(_lock);
					_padX = ts->xValue;
					_padY = ts->yValue;
				}
				continue;
			}
			if (ev->eventType != RE::INPUT_EVENT_TYPE::kButton) continue;
			auto* btn = ev->AsButtonEvent();
			if (!btn) continue;

			const int  code = CodeOf(btn);
			const auto ue = ControlOf(btn);
			const bool isDown = btn->IsDown();
			const bool isUp = btn->IsUp();
			const bool isPressed = btn->IsPressed();

			// The menu asks the devices itself. Should a gamepad's press come through to the game, it counts as well
			if (int* setting = g_waiting; isDown && code >= SKSE::InputMap::kMacro_GamepadOffset && WaitsForKey(setting)) {
				AssignKey(setting, code);
				continue;
			}

			// Always tracked, so that a release is never missed
			{
				std::scoped_lock l(_lock);
				if (SameText(ue, "Forward")) _wDown = isPressed;
				else if (SameText(ue, "Back")) _sDown = isPressed;
				else if (SameText(ue, "Strafe Left")) _aDown = isPressed;
				else if (SameText(ue, "Strafe Right")) _dDown = isPressed;
			}

			if (!ownCombat) {
				if (isUp) {
					std::scoped_lock l(_lock);
					if (SameText(ue, "Right Attack/Block")) _snap.attackHeld = false;
					if (IsGuardKey(code, ue)) _snap.blockHeld = false;
				}
				if (!ownDodge) {
					// Pressed in the last moments of a killmove, let go after it: that is a dodge too, so the press is noted here already
					if (SameText(ue, "Sprint")) {
						const char* const why = WhyNotReady();
						std::scoped_lock  l(_lock);
						_sprintSeen = { NowSec(), 0 };
						if (isDown) {
							_dodgeBtnDown = true;
							_dodgeHoldSec = 0.0f;
							_sprintEngagedThisHold = false;
						} else if (isUp) {
							auto* player = RE::PlayerCharacter::GetSingleton();
							if (DodgeOnSprint() && _dodgeBtnDown && _dodgeHoldSec < LongestTap() && player && player->IsInCombat()) logger::info("Dodge refused: {}", why ? why : "not ready");
							_dodgeBtnDown = _sprintEngagedThisHold = false;
							_dodgeHoldSec = 0.0f;
						}
					}
					continue;
				}
			}

			// Attack:  tap light, hold heavy; while the guard is up, a bash
			// Power:   a key of its own (menu): a heavy at once, out of a run or a jump too
			// Dodge:   a key of its own (menu), else a tap of the sprint button, which sprints when held
			const auto& cfg = GetSettings();
			const bool  isPower = ownCombat && code > 0 && code == cfg.powerAttackKey;
			const bool  isSkill = ownCombat && !isPower && code > 0 && code == cfg.skillKey;
			const bool  isDodgeKey = !isPower && !isSkill && cfg.dodgeEnabled && code > 0 && code == cfg.dodgeKey;
			const bool  isBlock = ownCombat && !isPower && !isSkill && !HasLeftHandMagic(RE::PlayerCharacter::GetSingleton()) && IsGuardKey(code, ue);
			const bool  isLightAttack = ownCombat && !isBlock && SameText(ue, "Right Attack/Block");
			// Another mod may have a guard key of its own (Dual Wield Parrying): attacking out of that guard is a bash as well
			const auto  guardOfOthers = [] { return SovereignFSM::Get().GetStateCopy(0x14).gameGuardSec >= 0.08f; };
			const bool  isSprint = SameText(ue, "Sprint");

			if (isPower) {
				{
					std::scoped_lock l(_lock);
					_powerAt = isPressed ? NowSec() : -1.0;
					if (isDown) _powerSince = _powerAt;
					if (!isPressed) _powerSince = -1.0;
				}
				if (isDown) {
					bool guard = false;
					{
						std::scoped_lock l(_lock);
						guard = _snap.blockHeld && _snap.blockHoldSec >= 0.08f;
					}
					QueueIntent(guard || guardOfOthers() ? CombatIntent::kBash : CombatIntent::kHeavyAttack);
				}
			} else if (isSkill) {
				{
					std::scoped_lock l(_lock);
					_powerAt = isPressed ? NowSec() : -1.0;  // held as well: some of them can be charged
					_powerSince = -1.0;
				}
				if (isDown) QueueIntent(CombatIntent::kSkill);
			} else if (isDodgeKey) {
				if (isDown) QueueIntent(CombatIntent::kDodge);
			} else if (isLightAttack) {
				bool blockHeldNow = false;
				float blockHoldSecNow = 0.0f;
				{
					std::scoped_lock l(_lock);
					_snap.attackHeld = isPressed;
					_attackSeen = { NowSec(), 0 };
					blockHeldNow = _snap.blockHeld;
					blockHoldSecNow = _snap.blockHoldSec;
					if (isDown) {
						_snap.attackHoldSec = 0.0f;
						_heavyPromotedThisPress = false;
					}
				}
				if (isDown) {
					if ((blockHeldNow && blockHoldSecNow >= 0.08f) || (!blockHeldNow && guardOfOthers())) {
						// Deliberate LT+RT / RMB+LMB (>=80ms guard hold) = crisp Shield / Weapon Bash!
						// Prevents accidental bashes on rapid parry-release -> counter-slash swaps!
						QueueIntent(CombatIntent::kBash);
					} else {
						QueueIntent(CombatIntent::kLightAttack);  // at once; holding on turns it into a heavy
					}
				}
			} else if (isBlock) {
				{
					std::scoped_lock l(_lock);
					_snap.blockHeld = isPressed;
					_blockSeen = { NowSec(), 0 };
					if (isDown) _snap.blockHoldSec = 0.0f;
				}
				if (isDown) {
					QueueIntent(CombatIntent::kBlock);
				}
			} else if (isSprint) {
				const bool taps = DodgeOnSprint();
				bool queueDodgeNow = false;
				bool stopSprintNow = false;
				{
					std::scoped_lock l(_lock);
					_snap.dodgeHeld = isPressed;
					_sprintSeen = { NowSec(), 0 };
					if (isDown) {
						_dodgeBtnDown = true;
						_dodgeHoldSec = 0.0f;
						_sprintEngagedThisHold = false;
					} else if (isUp) {
						stopSprintNow = taps && _sprintEngagedThisHold;
						queueDodgeNow = taps && _dodgeBtnDown && _dodgeHoldSec < LongestTap();
						_dodgeBtnDown = false;
						_dodgeHoldSec = 0.0f;
						_sprintEngagedThisHold = false;
					}
				}
				if (stopSprintNow) {
					SetPlayerSprintState(RE::PlayerCharacter::GetSingleton(), false);
				}
				if (queueDodgeNow) {
					QueueIntent(CombatIntent::kDodge);
				}
			}
		}
		return RE::BSEventNotifyControl::kContinue;
	}
}
