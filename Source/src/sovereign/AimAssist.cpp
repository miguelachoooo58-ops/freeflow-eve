#include "sovereign/AimAssist.h"
#include "sovereign/CreatureMotion.h"
#include "sovereign/GameVersion.h"
#include "Config.h"
#include "TrueDirectionalMovementAPI.h"
#include "TrueHUDAPI.h"
#include "sovereign/SovereignEngine.h"
#include "sovereign/SovereignFSM.h"
#include "sovereign/SovereignHitEngine.h"
#include "sovereign/SovereignInput.h"
#include "sovereign/SovereignPairedFinisher.h"

namespace TPC::Sovereign
{
	namespace
	{
		constexpr float kPi = 3.14159265358979323846f;
		constexpr float kDeg = kPi / 180.0f;
		constexpr float kKeepView = 70.0f * kDeg;      // a target further than this from the view direction is let go
		constexpr float kLaunchCone = 50.0f * kDeg;    // shots further off than this were meant for something else
		constexpr float kBeamCone = 50.0f * kDeg;
		constexpr float kBeamTurn = 7.0f;              // rad/s a held beam swings over to a new target
		constexpr float kGravity = 686.7f;             // 9.81 m/s2 in game units

		float Wrap(float a) { return std::remainder(a, 2.0f * kPi); }
		float YawOf(const RE::NiPoint3& v) { return std::atan2(v.x, v.y); }
		float PitchOf(const RE::NiPoint3& v) { return -std::atan2(v.z, std::hypot(v.x, v.y)); }  // the engine counts looking up as negative

		std::chrono::milliseconds Ms(float a_sec) { return std::chrono::milliseconds(static_cast<int>(a_sec * 1000.0f)); }

		TDM_API::IVTDM1* Tdm()
		{
			static auto* api = reinterpret_cast<TDM_API::IVTDM1*>(TDM_API::RequestPluginAPI(TDM_API::InterfaceVersion::V1));
			return api;
		}

		// Feet and head right now, so crouching and tall bodies are measured, not assumed
		void Body(RE::Actor* a_actor, RE::NiPoint3& a_feet, RE::NiPoint3& a_head)
		{
			a_feet = a_actor->GetPosition();
			a_head = a_feet;
			a_head.z += std::max(40.0f, a_actor->GetHeight());
			if (auto* root = a_actor->Get3D(false)) {
				if (auto* head = root->GetObjectByName("NPC Head [Head]")) a_head = head->world.translate;
				else if (root->worldBound.radius > 1.0f) a_head.z = std::max(a_feet.z + 40.0f, root->worldBound.center.z + root->worldBound.radius * 0.6f);
			}
			a_head.z = std::max(a_head.z, a_feet.z + 30.0f);
		}

		RE::NiPoint3 BodyPoint(RE::Actor* a_actor, float a_height)
		{
			RE::NiPoint3 feet, head;
			Body(a_actor, feet, head);
			return feet + (head - feet) * a_height;
		}

		RE::NiCamera* RenderCamera()
		{
			auto* cam = RE::PlayerCamera::GetSingleton();
			if (!cam || !cam->cameraRoot) return nullptr;
			for (auto& child : cam->cameraRoot->GetChildren()) {
				if (auto* c = child ? netimmerse_cast<RE::NiCamera*>(child.get()) : nullptr) return c;
			}
			return nullptr;
		}

		bool OnScreen(RE::NiCamera* a_cam, const RE::NiPoint3& a_point, float& a_x, float& a_y)
		{
			float z = 0.0f;
			return a_cam->WorldPtToScreenPt3(a_point, a_x, a_y, z, 1e-5f) && z > 0.0f && std::isfinite(a_x) && std::isfinite(a_y) &&
			       a_x >= 0.0f && a_x <= 1.0f && a_y >= 0.0f && a_y <= 1.0f;
		}

		// How far the crosshair is from this body, in screen heights, and how tall the body is on screen
		bool CrosshairMiss(RE::NiCamera* a_cam, RE::Actor* a_actor, float& a_miss, float& a_size)
		{
			const auto& fr = a_cam->GetRuntimeData2().viewFrustum;
			const float aspect = std::clamp((fr.fRight - fr.fLeft) / std::max(1e-4f, fr.fTop - fr.fBottom), 1.0f, 4.0f);
			RE::NiPoint3 feet, head;
			Body(a_actor, feet, head);
			a_miss = 9.0f;
			float lo = 9.0f, hi = -9.0f;
			for (const float h : { 0.15f, 0.40f, 0.68f, 0.95f }) {
				float x = 0.0f, y = 0.0f;
				if (!OnScreen(a_cam, feet + (head - feet) * h, x, y)) continue;
				a_miss = std::min(a_miss, std::hypot((x - 0.5f) * aspect, y - 0.5f));
				lo = std::min(lo, y);
				hi = std::max(hi, y);
			}
			a_size = std::max(0.0f, hi - lo);
			return a_miss < 9.0f;
		}

		// ---- lock-on symbol ----------------------------------------------------------------------------------------------

		// The symbol is True Directional Movement's, so it looks the way the player set it up there: first its defaults, then his own choices.
		struct SymbolLook
		{
			int   style{ 0 };     // crosshair, crosshair that stays closed, dot, glow
			float scale{ 1.0f };
			float alpha{ 1.0f };  // 0 to 1
		};
		SymbolLook ReadSymbolLook()
		{
			SymbolLook look;
			bool       asHud = true;  // as opaque as the rest of the HUD
			for (const wchar_t* name : { L"Data/MCM/Config/TrueDirectionalMovement/settings.ini", L"Data/MCM/Settings/TrueDirectionalMovement.ini" }) {
				std::error_code ec;
				const auto      file = std::filesystem::absolute(name, ec);
				if (ec) continue;
				look.style = std::clamp(static_cast<int>(::GetPrivateProfileIntW(L"HUD", L"uReticleStyle", look.style, file.c_str())), 0, 3);
				asHud = ::GetPrivateProfileIntW(L"HUD", L"bReticleUseHUDOpacity", asHud, file.c_str()) != 0;
				const auto number = [&](const wchar_t* a_key, float& a_out, float a_min, float a_max) {
					wchar_t text[32]{};
					::GetPrivateProfileStringW(L"HUD", a_key, L"", text, 32, file.c_str());
					wchar_t*   end = nullptr;
					const auto v = static_cast<float>(std::wcstod(text, &end));
					if (end != text && std::isfinite(v)) a_out = std::clamp(v, a_min, a_max);
				};
				number(L"fReticleScale", look.scale, 0.2f, 3.0f);
				number(L"fReticleOpacity", look.alpha, 0.0f, 1.0f);
			}
			if (asHud) {
				auto*       prefs = RE::INIPrefSettingCollection::GetSingleton();
				const auto* hud = prefs ? prefs->GetSetting("fHUDOpacity:MAIN") : nullptr;
				look.alpha = hud ? std::clamp(hud->GetFloat(), 0.0f, 1.0f) : 1.0f;
			}
			return look;
		}

		// TrueHUD owns the clip and calls Update on its own thread; the game thread only leaves screen coordinates here.
		class Marker final : public TRUEHUD_API::WidgetBase
		{
		public:
			Marker(std::uint32_t a_id, const SymbolLook& a_look) : WidgetBase(a_id), _look(a_look) {}

			void Place(float a_x, float a_y, bool a_visible)
			{
				std::scoped_lock l(_pointLock);
				_x = a_x;
				_y = a_y;
				_visible = a_visible;
			}
			void Update(float) override
			{
				if (!_view || !_object.IsDisplayObject()) return;
				Dress();
				float x, y;
				bool  visible;
				{
					std::scoped_lock l(_pointLock);
					x = _x;
					y = _y;
					visible = _visible;
				}
				RE::GFxValue::DisplayInfo info;
				const auto                r = _view->GetVisibleFrameRect();
				if (!visible || r.right <= r.left || r.bottom <= r.top) {
					info.SetVisible(false);
				} else {
					info.SetPosition(r.left + x * (r.right - r.left), r.top + (1.0f - y) * (r.bottom - r.top));
					info.SetScale(100.0f * _look.scale, 100.0f * _look.scale);
					info.SetAlpha(100.0f);
					info.SetVisible(true);
				}
				_object.SetDisplayInfo(info);
			}
			void Initialize() override
			{
				Dress();
				SetWidgetState(WidgetState::kActive);
			}
			void Dispose() override {}

		private:
			// The file holds the parts of all styles in one place. Which of them show is only decided when it is told a style; without one all do.
			void Dress()
			{
				if (_dressed || !_object.IsDisplayObject()) return;
				_dressed = true;
				RE::GFxValue args[2];
				args[0].SetNumber(_look.style);
				args[1].SetNumber(100.0 * _look.alpha);
				const bool   told = _object.Invoke("loadConfig", nullptr, args, 2);
				RE::GFxValue up;
				const bool   late = _object.GetMember("bInitialized", &up) && up.IsBool() && up.GetBool();
				if (late) _object.Invoke("init");  // it has already put itself together without a style
				static bool once = false;
				if (!std::exchange(once, true)) logger::info("AimAssist: symbol style {} at {:.2f}, opacity {:.2f}, accepted {}, put together again {}", _look.style, _look.scale, _look.alpha, told, late);
			}

			SymbolLook _look;
			bool       _dressed{ false };
			std::mutex _pointLock;
			float      _x{ 0.5f }, _y{ 0.5f };
			bool       _visible{ false };
		};

		constexpr std::uint32_t kWidgetType = 0x54504341;  // TPCA
		constexpr std::uint32_t kWidgetID = 1;

		TRUEHUD_API::IVTrueHUD1* g_hud{ nullptr };
		std::atomic<int>         g_hudState{ 0 };  // 0 not asked, 1 loading, 2 ready, 3 not available
		std::weak_ptr<Marker>    g_marker;
		std::chrono::steady_clock::time_point g_nextAttach{};

		bool MarkerReady()
		{
			if (g_hudState.load() == 0) {
				g_hud = static_cast<TRUEHUD_API::IVTrueHUD1*>(TRUEHUD_API::RequestPluginAPI(TRUEHUD_API::InterfaceVersion::V1));
				if (!g_hud) {
					g_hudState.store(3);
					logger::info("AimAssist: TrueHUD not found, no symbol on the target");
					return false;
				}
				g_hudState.store(1);
				g_hud->LoadCustomWidgets(SKSE::GetPluginHandle(), "TrueDirectionalMovement/TDM_Widgets.swf"sv, [](TRUEHUD_API::APIResult a_result) {
					const bool ok = a_result == TRUEHUD_API::APIResult::OK;
					if (ok) g_hud->RegisterNewWidgetType(SKSE::GetPluginHandle(), kWidgetType);
					g_hudState.store(ok ? 2 : 3);
					logger::info("AimAssist: lock-on symbol {}", ok ? "loaded" : "not available (True Directional Movement missing?)");
				});
			}
			return g_hudState.load() == 2;
		}

		// ---- projectile hooks -----------------------------------------------------------------------------------------------

		// One instantiation per hooked class, so every original is kept apart
		template <int N>
		struct FlightHook
		{
			static void thunk(RE::Projectile* a_this, float a_delta)
			{
				AimAssist::Get().SteerFlight(a_this, a_delta);
				func(a_this, a_delta);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		// What a projectile touched is handed over in one of three kinds of list. All keep the entries at 0x10 and their number at 0x18; the fixed one has
		// the room for them at 0x0C. The tables are compared by name once at the start (Install), here only by address.
		std::uintptr_t g_growing{ 0 }, g_passing{ 0 }, g_fixed{ 0 };  // arrows use the second

		bool IsTouchList(const RE::hkpAllCdPointCollector* a_list)
		{
			const auto table = *reinterpret_cast<const std::uintptr_t*>(a_list);
			const int  n = a_list->hits.size(), room = *reinterpret_cast<const std::int32_t*>(reinterpret_cast<std::uintptr_t>(a_list) + 0x0C);
			const bool fixed = table == g_fixed && g_fixed, known = fixed || (table && (table == g_growing || table == g_passing));
			const bool ok = known && n >= 0 && n <= (fixed ? std::min(room, 4096) : 4096) && (n == 0 || a_list->hits.data());
			static std::atomic<int> told{ 0 };
			if (told.load(std::memory_order_relaxed) < 1 && told.fetch_add(1) < 1) {
				logger::info("AimAssist: projectiles hand over what they touched in {} list ({:X}, {} entries, room for {}): a dodge {} them", fixed ? "a fixed" : known ? "a growing" : "an unknown", table - REL::Module::get().base(), n, fixed ? room : -1, ok ? "avoids" : "does NOT avoid");
			}
			return ok;
		}

		struct Guarded
		{
			int   quality{ -1 };  // 2 perfect parry, 1 parry, 0 block, -1 it gets through
			bool  spell{ false };
			float cost{ 0.0f };
		};

		// Runs in the middle of the game's physics: nothing here may wait for a lock
		Guarded Guards(RE::Projectile* a_shot)
		{
			Guarded     g;
			const float age = SovereignFSM::Get().PlayerGuardAge();
			auto*       player = RE::PlayerCharacter::GetSingleton();
			if (age < 0.0f || !player) return g;
			const auto& cfg = GetSettings();
			const auto& rt = a_shot->GetProjectileRuntimeData();
			if (rt.shooter && rt.shooter.native_handle() == player->GetHandle().native_handle()) return g;
			g.spell = !rt.ammoSource && rt.spell;
			const bool perfect = age <= cfg.perfectParrySec, parry = age <= std::max(cfg.perfectParrySec, cfg.normalParrySec);
			const int  mode = g.spell ? cfg.blockSpells : cfg.blockProjectiles;  // 0 off, 1 perfect parry, 2 any parry, 3 whenever the guard is up
			if (mode == 0 || (mode == 1 && !perfect) || (mode == 2 && !parry)) return g;
			auto from = -rt.linearVelocity;
			if (std::hypot(from.x, from.y) < 1.0f) from = a_shot->GetPosition() - player->GetPosition();
			if (std::abs(Wrap(YawOf(from) - player->data.angle.z)) > 85.0f * kDeg) return g;
			if (g.spell && !perfect && !RE::PlayerCharacter::IsGodMode()) {
				float power = 0.0f;
				for (const auto* e : rt.spell->effects) power += e ? std::abs(e->GetMagnitude()) : 0.0f;
				g.cost = std::clamp(0.6f * power, 8.0f, 60.0f);
				const auto what = cfg.spellBlockCost == 1 ? RE::ActorValue::kStamina : RE::ActorValue::kMagicka;
				if (player->AsActorValueOwner()->GetActorValue(what) < g.cost) return g;
			}
			g.quality = perfect ? 2 : parry ? 1 : 0;
			return g;
		}

		void Stopped(RE::Projectile* a_shot, const Guarded& a_g)
		{
			// It may touch the player again before it is gone
			static std::atomic<std::uint32_t> last{ 0 };
			const auto                        handle = a_shot->GetHandle();
			if (last.exchange(handle.native_handle()) == handle.native_handle()) return;
			auto from = -a_shot->GetProjectileRuntimeData().linearVelocity;
			from.z = 0.0f;
			const float len = std::hypot(from.x, from.y);
			from = len > 1.0f ? from / len : RE::NiPoint3{ 0.0f, 1.0f, 0.0f };
			if (auto* tasks = SKSE::GetTaskInterface()) tasks->AddTask([handle, a_g, from] {
				auto* player = RE::PlayerCharacter::GetSingleton();
				const auto ref = handle.get();
				if (auto* shot = ref ? ref->As<RE::Projectile>() : nullptr) shot->Kill();
				if (player) SovereignHitEngine::Get().OnProjectileStopped(player, player->GetPosition() + from * 40.0f + RE::NiPoint3{ 0.0f, 0.0f, 95.0f }, from, a_g.spell, a_g.quality, a_g.cost);
			});
		}

		// A dodge lets arrows, bolts and flying spells pass as well. The game hands over everything the projectile touched in this step; the player
		// is taken off that list and the rest stays: what stands behind him is still hit.
		template <int N>
		struct ImpactHook
		{
			static bool thunk(RE::Projectile* a_this, RE::hkpAllCdPointCollector* a_touched)
			{
				const bool    look = a_this && a_touched && SovereignEngine::InWorld() && GetSettings().enabled && IsTouchList(a_touched) && a_touched->hits.size() > 0;
				const bool    dodged = look && SovereignFSM::Get().IsInIFrames(0x14);
				const Guarded guard = look && !dodged ? Guards(a_this) : Guarded{};
				if (dodged || guard.quality >= 0) {
					if (auto& hits = a_touched->hits; hits.size() > 0) {
						const auto player = [](const RE::hkpCollidable* a_c) {
							const auto* ref = a_c ? RE::TESHavokUtilities::FindCollidableRef(*a_c) : nullptr;
							return ref && ref->IsPlayerRef();
						};
						int left = 0;
						for (int i = 0; i < hits.size(); ++i) {
							if (player(hits[i].rootCollidableA) || player(hits[i].rootCollidableB)) continue;
							if (left != i) hits[left] = hits[i];
							++left;
						}
						if (left < hits.size()) {
							if (dodged) logger::info("Dodge: projectile {:08X} passes", a_this->GetFormID());
							else Stopped(a_this, guard);
							hits._size = left;
							if (left == 0) return false;
						}
					}
				}
				return func(a_this, a_touched);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		template <int N>
		struct BeamUpdateHook
		{
			static void thunk(RE::Projectile* a_this, float a_delta)
			{
				AimAssist::Get().SteerBeam(a_this, false);
				func(a_this, a_delta);
				AimAssist::Get().SteerBeam(a_this, true);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		// The pick decides what a beam or stream touches, from the projectile's own angles. It runs again for as long as one is held.
		template <int N>
		struct BeamPickHook
		{
			static bool thunk(RE::Projectile* a_this)
			{
				AimAssist::Get().SteerBeam(a_this, false);
				return func(a_this);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		bool ByPlayer(const RE::ObjectRefHandle& a_shooter)
		{
			auto* player = RE::PlayerCharacter::GetSingleton();
			return player && a_shooter && a_shooter.native_handle() == player->GetHandle().native_handle();
		}
	}

	AimAssist& AimAssist::Get()
	{
		static AimAssist instance;
		return instance;
	}

	void AimAssist::Install()
	{
		if (_installed) return;
		_installed = true;
		if (GameVersion::IsClass(RE::VTABLE_hkpAllCdPointCollector[0], "hkpAllCdPointCollector")) g_growing = RE::VTABLE_hkpAllCdPointCollector[0].address();
		if (GameVersion::IsClass(RE::VTABLE_hkpAllCdPointTempCollector[0], "hkpAllCdPointTempCollector")) g_passing = RE::VTABLE_hkpAllCdPointTempCollector[0].address();
		if (GameVersion::IsClass(RE::VTABLE_hkpFixedBufferCdPointCollector[0], "hkpFixedBufferCdPointCollector")) g_fixed = RE::VTABLE_hkpFixedBufferCdPointCollector[0].address();
		REL::Relocation<std::uintptr_t> arrow{ RE::VTABLE_ArrowProjectile[0] }, missile{ RE::VTABLE_MissileProjectile[0] };
		FlightHook<0>::func = arrow.write_vfunc(0xAB, FlightHook<0>::thunk);
		FlightHook<1>::func = missile.write_vfunc(0xAB, FlightHook<1>::thunk);
		ImpactHook<0>::func = arrow.write_vfunc(0xBE, ImpactHook<0>::thunk);
		ImpactHook<1>::func = missile.write_vfunc(0xBE, ImpactHook<1>::thunk);
		REL::Relocation<std::uintptr_t> beam{ RE::VTABLE_BeamProjectile[0] }, flame{ RE::VTABLE_FlameProjectile[0] }, cone{ RE::VTABLE_ConeProjectile[0] };
		BeamUpdateHook<0>::func = beam.write_vfunc(0xAB, BeamUpdateHook<0>::thunk);
		BeamUpdateHook<1>::func = flame.write_vfunc(0xAB, BeamUpdateHook<1>::thunk);
		BeamUpdateHook<2>::func = cone.write_vfunc(0xAB, BeamUpdateHook<2>::thunk);
		BeamPickHook<0>::func = beam.write_vfunc(0xB7, BeamPickHook<0>::thunk);
		BeamPickHook<1>::func = flame.write_vfunc(0xB7, BeamPickHook<1>::thunk);
		BeamPickHook<2>::func = cone.write_vfunc(0xB7, BeamPickHook<2>::thunk);
		logger::info("AimAssist: hooked arrows, bolts, beams, streams and cones");
	}

	void AimAssist::Clear()
	{
		// Runs while a load is starting: TrueHUD rebuilds its menu then and must not be called. Hiding the symbol is enough.
		if (auto marker = g_marker.lock()) marker->Place(0.5f, 0.5f, false);
		_fresh = true;
		std::scoped_lock l(_lock);
		_target = _released = _candidate = _cast = {};
		_releasedUntil = _castUntil = {};
		_shots.clear();
		_beams.clear();
		_aiming = false;
	}

	// Aimed at somebody, and bad for him. Self casts, wards, healing (own or others), summons and runes all fail one of the two.
	bool AimAssist::InView(const RE::NiPoint3& a_point)
	{
		auto* cam = RenderCamera();
		float x = 0.0f, y = 0.0f;
		return cam && OnScreen(cam, a_point, x, y);
	}

	bool AimAssist::Harmful(const RE::MagicItem* a_spell)
	{
		if (!a_spell) return false;
		const auto delivery = a_spell->GetDelivery();
		if (delivery != RE::MagicSystem::Delivery::kAimed && delivery != RE::MagicSystem::Delivery::kTargetActor) return false;
		for (const auto* e : a_spell->effects) {
			const auto* base = e ? e->baseEffect : nullptr;
			if (!base) continue;
			using A = RE::EffectSetting::Archetype;
			const auto a = base->GetArchetype();
			if (base->IsHostile() || base->IsDetrimental() || a == A::kCalm || a == A::kDemoralize || a == A::kFrenzy || a == A::kParalysis) return true;
		}
		return false;
	}

	// a_has: something in hand that aims at enemies. a_aiming: it is being drawn, held or cast right now.
	void AimAssist::ReadTools(RE::PlayerCharacter* a_player, bool& a_has, bool& a_aiming) const
	{
		a_has = a_aiming = false;
		if (auto* eq = a_player->GetEquippedObject(false)) {
			if (auto* w = eq->As<RE::TESObjectWEAP>(); w && (w->IsBow() || w->IsCrossbow())) {
				const auto st = a_player->AsActorState()->GetAttackState();
				a_has = true;
				a_aiming = st >= RE::ATTACK_STATE_ENUM::kBowDraw && st <= RE::ATTACK_STATE_ENUM::kBowReleased;
				return;
			}
		}
		if (!GetSettings().aimSpellsEnabled) return;
		for (const bool left : { false, true }) {
			auto* eq = a_player->GetEquippedObject(left);
			auto* spell = eq ? eq->As<RE::MagicItem>() : nullptr;
			if (auto* w = eq ? eq->As<RE::TESObjectWEAP>() : nullptr; w && w->IsStaff()) spell = w->formEnchanting;
			if (!Harmful(spell)) continue;
			a_has = true;
			const auto source = left ? RE::MagicSystem::CastingSource::kLeftHand : RE::MagicSystem::CastingSource::kRightHand;
			const auto* caster = a_player->GetActorRuntimeData().magicCasters[static_cast<std::size_t>(source)];
			if (!caster || !Harmful(caster->currentSpell)) continue;  // the hand may be busy with something else
			const auto st = caster->state.get();
			a_aiming |= st == RE::MagicCaster::State::kReady || st == RE::MagicCaster::State::kCharging || st == RE::MagicCaster::State::kCasting;
		}
	}

	bool AimAssist::Usable(RE::PlayerCharacter* a_player) const
	{
		const auto& cfg = GetSettings();
		if (!cfg.enabled || !cfg.aimAssistEnabled || SovereignInput::BlockingMenu()) return false;
		if (a_player->IsDead() || a_player->IsOnMount() || a_player->IsInKillMove() || SovereignPairedFinisher::Get().IsActive() ||
			a_player->AsActorState()->GetWeaponState() != RE::WEAPON_STATE::kDrawn) {
			return false;
		}
		auto* cam = RE::PlayerCamera::GetSingleton();
		if (!cam || !cam->currentState || cam->currentState->id != RE::CameraState::kThirdPerson) return false;
		auto* tdm = Tdm();
		return !tdm || !tdm->GetTargetLockState();  // its own lock already aims
	}

	bool AimAssist::Valid(RE::PlayerCharacter* a_player, RE::Actor* a_actor, float a_range) const
	{
		return a_actor && a_actor != a_player && a_actor->Is3DLoaded() && !a_actor->IsDisabled() && !a_actor->IsDead() &&
		       a_actor->AsActorState()->GetLifeState() != RE::ACTOR_LIFE_STATE::kDying && !a_actor->IsPlayerTeammate() &&
		       a_actor->IsHostileToActor(a_player) && a_player->GetPosition().GetDistance(a_actor->GetPosition()) <= a_range && CreatureMotion::Of(a_actor->GetFormID()) != Carry::kUnder;
	}

	void AimAssist::AimCast(RE::Actor* a_target, float a_sec)
	{
		const auto       who = a_target ? a_target->GetHandle() : RE::ActorHandle{};
		std::scoped_lock l(_lock);
		_cast = who;
		_castUntil = Clock::now() + Ms(a_sec);
	}

	RE::ActorHandle AimAssist::SteerTarget() const
	{
		std::scoped_lock l(_lock);
		if (_cast && Clock::now() < _castUntil) return _cast;
		if (_target) return _target;
		return Clock::now() < _releasedUntil ? _released : RE::ActorHandle{};
	}

	// The enemy last under the crosshair. Looking around does not lose him; resting the crosshair on another one switches.
	void AimAssist::Select(RE::PlayerCharacter* a_player, float, bool a_aiming)
	{
		const auto  now = Clock::now();
		const float range = std::clamp(GetSettings().aimRange, 500.0f, 8000.0f);
		auto*       cam = RenderCamera();
		auto*       lists = RE::ProcessLists::GetSingleton();
		if (!cam || !lists) return;

		auto held = _target.get();
		if (held) {
			bool       unused = false;
			const auto d = held->GetPosition() - a_player->GetPosition();
			const auto* tps = static_cast<RE::ThirdPersonState*>(RE::PlayerCamera::GetSingleton()->currentState.get());
			if (std::abs(Wrap(YawOf(d) - a_player->data.angle.z - tps->freeRotation.x)) <= kKeepView) _lastInView = now;
			if (a_player->HasLineOfSight(held.get(), unused)) _lastSeen = now;
			const bool gone = !Valid(a_player, held.get(), range * 1.1f);
			if (gone || now - _lastSeen > Ms(1.5f) || now - _lastInView > Ms(0.6f)) {
				std::scoped_lock l(_lock);
				if (!gone) {  // a shot already leaving still belongs to him
					_released = _target;
					_releasedUntil = now + Ms(0.4f);
				}
				_target = {};
				held = nullptr;
			}
		}

		RE::NiPointer<RE::Actor> best;
		float                    bestScore = 1.0f;
		for (auto& h : lists->highActorHandles) {
			auto p = h.get();
			if (!p || p == held || !Valid(a_player, p.get(), range)) continue;
			float miss = 0.0f, size = 0.0f;
			if (!CrosshairMiss(cam, p.get(), miss, size)) continue;
			// Taking over from somebody needs the crosshair on the body; with nobody selected yet the closest one near it will do
			const float reach = held ? std::max(0.018f, 0.24f * size) : 0.16f;
			bool        unused = false;
			if (miss / reach < bestScore && a_player->HasLineOfSight(p.get(), unused)) {
				bestScore = miss / reach;
				best = p;
			}
		}
		// Still on the selected one as well (two bodies behind each other): stay
		if (float miss = 0.0f, size = 0.0f; best && held && CrosshairMiss(cam, held.get(), miss, size) && miss <= std::max(0.018f, 0.24f * size) * std::max(bestScore, 0.5f)) best = nullptr;
		if (!best) {
			_candidate = {};
			return;
		}
		const auto handle = best->GetHandle();
		if (handle != _candidate) {
			_candidate = handle;
			_candidateSince = now;
		}
		if (held && now - _candidateSince < Ms(0.09f)) return;  // the crosshair only passed over him
		logger::info("AimAssist: target {:08X} at {:.0f} units (aiming={})", best->GetFormID(), a_player->GetPosition().GetDistance(best->GetPosition()), a_aiming);
		_lastSeen = _lastInView = now;
		std::scoped_lock l(_lock);
		_target = handle;
		_candidate = {};
	}

	void AimAssist::ShowMarker(bool a_show)
	{
		if (Clock::now() < _hudAfter) return;
		if (!a_show) {
			if (g_marker.lock() && g_hud) g_hud->RemoveWidget(SKSE::GetPluginHandle(), kWidgetType, kWidgetID, TRUEHUD_API::WidgetRemovalMode::Immediate);
			g_marker.reset();
			return;
		}
		if (!MarkerReady()) return;
		auto marker = g_marker.lock();
		if (!marker) {
			// The symbol can come a moment after the file; a widget that could not attach is dropped by TrueHUD and tried again
			if (Clock::now() < g_nextAttach) return;
			g_nextAttach = Clock::now() + Ms(0.25f);
			marker = std::make_shared<Marker>(kWidgetID, ReadSymbolLook());
			g_hud->AddWidget(SKSE::GetPluginHandle(), kWidgetType, kWidgetID, "TDM_TargetLockReticle"sv, marker);
			g_marker = marker;
		}
		float x = 0.5f, y = 0.5f;
		auto  target = _target.get();
		auto* cam = RenderCamera();
		const bool visible = target && target->Is3DLoaded() && cam && OnScreen(cam, BodyPoint(target.get(), 0.68f), x, y);
		marker->Place(x, y, visible);
	}

	void AimAssist::Tick(RE::PlayerCharacter* a_player, float a_dt)
	{
		bool has = false, aiming = false;
		if (a_player && Usable(a_player)) ReadTools(a_player, has, aiming);
		const auto now = Clock::now();
		if (_fresh) {
			_fresh = false;
			_hudAfter = now + Ms(2.0f);
		}
		{
			std::scoped_lock l(_lock);
			std::erase_if(_shots, [&](const auto& kv) { return now - kv.second.seen > Ms(3.0f); });
			std::erase_if(_beams, [&](const auto& kv) { return now - kv.second.seen > Ms(1.0f); });
		}
		if (!has) {
			if (_target) {
				std::scoped_lock l(_lock);
				_target = {};
			}
			_aiming = false;
			_candidate = {};
			ShowMarker(false);
			return;
		}
		_aiming = aiming;
		if (aiming) _lastAim = now;
		Select(a_player, a_dt, aiming);

		auto target = _target.get();
		ShowMarker(target && GetSettings().aimMarkerEnabled && now - _lastAim < Ms(1.2f));
	}

	// ---- in flight -----------------------------------------------------------------------------------------------------------

	void AimAssist::SteerFlight(RE::Projectile* a_proj, float a_dt)
	{
		if (!a_proj || !SovereignEngine::InWorld()) return;
		auto& rt = a_proj->GetProjectileRuntimeData();
		const auto& cfg = GetSettings();
		if (!cfg.enabled || !cfg.aimAssistEnabled || cfg.aimSteerDegPerSec < 1.0f || !ByPlayer(rt.shooter)) return;
		const float speed = std::max(rt.linearVelocity.Length(), rt.velocity.Length());
		if (speed < 50.0f || !std::isfinite(speed)) return;  // not under way yet, or stuck in something

		const auto id = a_proj->GetFormID();
		const auto now = Clock::now();
		Shot       shot;
		bool       first = false;
		{
			std::scoped_lock l(_lock);
			auto it = _shots.find(id);
			first = it == _shots.end() || now - it->second.seen > Ms(0.5f);  // form ids are used again
			if (!first) {
				it->second.seen = now;
				shot = it->second;
			}
		}
		if (!first && shot.free) return;
		const auto remember = [&](bool a_free) {
			shot.free = a_free;
			shot.seen = now;
			std::scoped_lock l(_lock);
			_shots[id] = shot;
		};
		if (first) {
			const bool ranged = rt.weaponSource && (rt.weaponSource->IsBow() || rt.weaponSource->IsCrossbow());
			shot.target = SteerTarget();
			if (!shot.target || !(ranged || (cfg.aimSpellsEnabled && Harmful(rt.spell)))) return remember(true);
		}
		auto target = shot.target.get();
		if (!target || !target->Is3DLoaded() || target->IsDead() || !rt.impacts.empty()) return remember(true);

		RE::NiPoint3 feet, head;
		Body(target.get(), feet, head);
		const auto from = a_proj->GetPosition();
		auto       dir = (rt.linearVelocity.Length() > 1.0f ? rt.linearVelocity : rt.velocity);
		dir /= std::max(1e-3f, dir.Length());

		const float flat = std::hypot(feet.x - from.x, feet.y - from.y);
		if (first) {
			// Aimed at the head or the legs on purpose? Then that is where it goes. Otherwise the chest.
			const float dirFlat = std::max(1e-3f, std::hypot(dir.x, dir.y));
			const float side = std::abs((feet.x - from.x) * dir.y - (feet.y - from.y) * dir.x) / dirFlat;
			const float z = from.z + dir.z / dirFlat * flat, h = (z - feet.z) / std::max(30.0f, head.z - feet.z);
			shot.height = side < 45.0f && h > -0.2f && h < 1.3f ? std::clamp(h, 0.20f, 1.0f) : 0.68f;
		}

		// Where he will be, plus what the arrow drops on the way
		const float t = std::min(from.GetDistance(feet + (head - feet) * shot.height) / speed, 1.5f);
		RE::NiPoint3 run{};
		target->GetLinearVelocity(run);
		if (const float v = run.Length(); !std::isfinite(v)) run = {};
		else if (v > 500.0f) run *= 500.0f / v;
		const auto* base = a_proj->GetProjectileBase();
		const float drop = 0.5f * (base ? std::clamp(base->data.gravity, 0.0f, 3.0f) : 0.0f) * kGravity * t * t;
		auto        aim = feet + (head - feet) * shot.height + run * (0.9f * t) - from;
		aim.z += drop;
		const float dist = aim.Length();
		if (dist < 40.0f) return remember(true);
		aim /= dist;
		const float angle = std::acos(std::clamp(dir.Dot(aim), -1.0f, 1.0f));
		if (angle > kLaunchCone) {  // meant for something else, or already past him
			if (first) logger::info("AimAssist: shot leaves {:.0f} deg away from the target, not steered", angle / kDeg);
			return remember(true);
		}

		const float step = first ? angle : std::min(angle, cfg.aimSteerDegPerSec * kDeg * std::clamp(a_dt, 0.0f, 0.05f));
		if (first) logger::info("AimAssist: {} -> {:08X}, {:.0f} units, turned {:.1f} deg at launch, height {:.2f}, drop {:.0f}", rt.spell ? "spell" : "arrow", target->GetFormID(), dist, angle / kDeg, shot.height, drop);
		if (angle > 1e-4f && step > 1e-5f) {
			// rotate dir towards aim within their plane
			auto side = aim - dir * dir.Dot(aim);
			side /= std::max(1e-6f, side.Length());
			const auto next = dir * std::cos(step) + side * std::sin(step);
			for (auto* v : { &rt.linearVelocity, &rt.velocity }) {
				if (const float len = v->Length(); len > 1.0f) *v = next * len;
			}
			a_proj->data.angle.z = YawOf(next);
			a_proj->data.angle.x = PitchOf(next);
		}
		remember(false);
	}

	// ---- beams, streams, cones -------------------------------------------------------------------------------------------------

	// The engine points a held stream along the player's aim again and again, so the correction is made again and again too: before its
	// update and right before each target pick. The angle moves at a limited rate, so changing targets sweeps instead of jumping.
	void AimAssist::SteerBeam(RE::Projectile* a_proj, bool a_afterUpdate)
	{
		if (!a_proj || !SovereignEngine::InWorld()) return;
		auto& rt = a_proj->GetProjectileRuntimeData();
		const auto& cfg = GetSettings();
		if (!cfg.enabled || !cfg.aimAssistEnabled || !cfg.aimSpellsEnabled || cfg.aimSteerDegPerSec < 1.0f || !ByPlayer(rt.shooter) || !Harmful(rt.spell)) return;
		const auto handle = SteerTarget();
		auto       target = handle.get();
		if (!target || !target->Is3DLoaded() || target->IsDead()) return;

		const auto aim = BodyPoint(target.get(), 0.66f) - a_proj->GetPosition();
		if (aim.Length() < 30.0f) return;
		const float wantYaw = YawOf(aim), wantPitch = PitchOf(aim);
		auto&       angle = a_proj->data.angle;
		const auto  now = Clock::now();

		std::scoped_lock l(_lock);
		auto [it, first] = _beams.try_emplace(a_proj->GetFormID());
		auto& b = it->second;
		if (first || now - b.seen > Ms(0.35f)) {
			b = Beam{};
			if (std::abs(Wrap(wantYaw - angle.z)) > kBeamCone || std::abs(wantPitch - angle.x) > kBeamCone) {
				_beams.erase(it);
				return;  // looking somewhere else entirely
			}
			// A single bolt goes straight there; a held stream starts where the player aims and swings over
			const bool held = rt.spell->GetCastingType() == RE::MagicSystem::CastingType::kConcentration;
			b.yaw = held ? angle.z : wantYaw;
			b.pitch = held ? angle.x : wantPitch;
			b.seen = now;
			logger::info("AimAssist: {} {} -> {:08X}, off by {:.1f} / {:.1f} deg", held ? "held" : "instant", rt.spell->GetName(), target->GetFormID(), Wrap(wantYaw - angle.z) / kDeg, (wantPitch - angle.x) / kDeg);
		}
		if (a_afterUpdate && !b.loggedAfter) {
			b.loggedAfter = true;  // tells a playtest log whether the update keeps our angle or puts the player's aim back
			logger::info("AimAssist: after its update the beam is {:.1f} / {:.1f} deg away from the angle set here", Wrap(angle.z - b.yaw) / kDeg, (angle.x - b.pitch) / kDeg);
		}
		const float step = kBeamTurn * std::clamp(std::chrono::duration<float>(now - b.seen).count(), 0.0f, 0.05f);
		b.seen = now;
		b.yaw = Wrap(b.yaw + std::clamp(Wrap(wantYaw - b.yaw), -step, step));
		b.pitch += std::clamp(wantPitch - b.pitch, -step, step);
		angle.z = b.yaw < 0.0f ? b.yaw + 2.0f * kPi : b.yaw;
		angle.x = b.pitch;
	}
}
