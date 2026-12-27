#include "sovereign/SovereignHitEngine.h"
#include "sovereign/Blows.h"
#include "sovereign/Clash.h"
#include "sovereign/Damage.h"
#include "sovereign/GameVersion.h"
#include "sovereign/Poise.h"
#include "Config.h"
#include "sovereign/PerilMark.h"
#include "PrecisionAPI.h"
#include "sovereign/PlayerFacing.h"
#include "sovereign/SovereignCamera.h"
#include "sovereign/SovereignEnemyDirector.h"
#include "sovereign/SovereignInput.h"
#include "sovereign/SovereignPairedFinisher.h"
#include "sovereign/SovereignPoseDriver.h"
#include "sovereign/Marks.h"

namespace TPC::Sovereign
{
	namespace
	{
		constexpr float kPi = 3.14159265358979323846f;
		constexpr float kDeg = kPi / 180.0f;

		constexpr RE::FormID kSndSwingUnarmed = 0x000C06D1, kSndSwing2H = 0x000E4CAC, kSndSwingBlade = 0x0003C730, kSndSwingBlunt = 0x00105D43;
		constexpr RE::FormID kSndBlockShield = 0x0003C744, kSndBlade = 0x0003C73C, kSndBlade2H = 0x00097783, kSndBash = 0x0003C7CA;
		constexpr RE::FormID kSndSteelRing2H = 0x000F69C3, kSndPerilous = 0x0003D11B;
		constexpr const char* kSparks = "Effects\\ImpactEffects\\FXMetalSparkImpact01.nif";
		constexpr const char* kRing = "Effects\\ImpactEffects\\FreeflowCombat\\TPC_ParryRing.nif";

		float Wrap(float a) { return std::remainder(a, 2.0f * kPi); }

		// Seconds both bodies hang in the blow, by the weapon that struck (or parried): that is most of what makes a hammer heavy
		struct HitWeight
		{
			float light, heavy, parry;
		};
		HitWeight Weight(RE::Actor* a_actor)
		{
			switch (SovereignFSM::ClassifyWeapon(a_actor)) {
			case WeaponClassId::kDagger:
			case WeaponClassId::kUnarmed:      return { 0.036f, 0.060f, 0.065f };
			case WeaponClassId::kAxeMace1H:    return { 0.050f, 0.082f, 0.076f };
			case WeaponClassId::kDualWield:    return { 0.040f, 0.068f, 0.068f };
			case WeaponClassId::kGreatsword2H: return { 0.058f, 0.094f, 0.080f };
			case WeaponClassId::kHeavy2H:      return { 0.066f, 0.104f, 0.085f };
			default:                           return { 0.044f, 0.072f, 0.072f };
			}
		}

		float SegSegDist3D(const RE::NiPoint3& p1, const RE::NiPoint3& q1, const RE::NiPoint3& p2, const RE::NiPoint3& q2, RE::NiPoint3& a_midOut)
		{
			const RE::NiPoint3 d1 = q1 - p1;
			const RE::NiPoint3 d2 = q2 - p2;
			const RE::NiPoint3 r = p1 - p2;
			const float a = d1.Dot(d1);
			const float e = d2.Dot(d2);
			const float f = d2.Dot(r);
			float s = 0.0f, t = 0.0f;
			if (a <= 1e-5f && e <= 1e-5f) {
				a_midOut = (p1 + p2) * 0.5f;
				return (p1 - p2).Length();
			}
			if (a <= 1e-5f) {
				t = std::clamp(f / e, 0.0f, 1.0f);
			} else {
				const float c = d1.Dot(r);
				if (e <= 1e-5f) {
					s = std::clamp(-c / a, 0.0f, 1.0f);
				} else {
					const float b = d1.Dot(d2);
					const float denom = a * e - b * b;
					s = (denom != 0.0f) ? std::clamp((b * f - c * e) / denom, 0.0f, 1.0f) : 0.0f;
					t = (b * s + f) / e;
					if (t < 0.0f) {
						t = 0.0f;
						s = std::clamp(-c / a, 0.0f, 1.0f);
					} else if (t > 1.0f) {
						t = 1.0f;
						s = std::clamp((b - c) / a, 0.0f, 1.0f);
					}
				}
			}
			const RE::NiPoint3 c1 = p1 + d1 * s;
			const RE::NiPoint3 c2 = p2 + d2 * t;
			a_midOut = (c1 + c2) * 0.5f;
			return (c1 - c2).Length();
		}

		// Populate authentic race BGSAttackData so Precision.dll's HitActor delivers full Skyrim + perk + weapon + power-attack damage!
		// Uses exact vanilla Skyrim attackDataMap keys (NO underscore: attackPowerStartInPlace / attackPowerStartForward / attackPowerStartStanding)
		// with automatic flag-scan fallback for custom/modded races!
		void SetActorAttackData(RE::Actor* a_actor, bool a_isHeavy, bool a_isBash)
		{
			if (!a_actor) return;
			auto* proc = a_actor->GetActorRuntimeData().currentProcess;
			if (!proc || !proc->high) return;
			auto* race = a_actor->GetRace();
			auto* map = race ? race->attackDataMap.get() : nullptr;
			if (map && map->attackDataMap.empty() && map->defaultDataRace) {
				map = map->defaultDataRace->attackDataMap.get();
			}
			if (!map) return;

			static bool s_loggedPowerKey = false;
			const char* keys[6] = {
				a_isBash ? "bashStart" : (a_isHeavy ? "attackPowerStartInPlace" : "attackStart"),
				a_isBash ? "bashPowerStart" : (a_isHeavy ? "attackPowerStartForward" : "attackStart"),
				a_isHeavy ? "attackPowerStartStanding" : "attackStart",
				a_isHeavy ? "attackPowerStart_InPlace" : "attackStart",
				a_isHeavy ? "attackPowerStart_Standing" : "attackStart",
				"attackStart"
			};
			for (const char* k : keys) {
				auto it = map->attackDataMap.find(RE::BSFixedString(k));
				if (it != map->attackDataMap.end() && it->second) {
					proc->high->attackData = it->second;
					if (a_isHeavy && !s_loggedPowerKey) {
						s_loggedPowerKey = true;
						logger::info("SovereignHitEngine: resolved Power Attack BGSAttackData key='{}' (dmgMult={:.2f}, power={})",
							k, it->second->data.damageMult,
							it->second->data.flags.any(RE::AttackData::AttackFlag::kPowerAttack));
					}
					return;
				}
			}
			// Fallback: scan race attackDataMap directly by AttackFlag so modded/custom races always get real Power/Bash data!
			if (a_isHeavy || a_isBash) {
				const auto wantFlag = a_isBash ? RE::AttackData::AttackFlag::kBashAttack : RE::AttackData::AttackFlag::kPowerAttack;
				for (auto& [evKey, ad] : map->attackDataMap) {
					if (ad && ad->data.flags.any(wantFlag)) {
						proc->high->attackData = ad;
						if (a_isHeavy && !s_loggedPowerKey) {
							s_loggedPowerKey = true;
							logger::info("SovereignHitEngine: fallback-resolved Power Attack key='{}' (dmgMult={:.2f})",
								evKey.c_str() ? evKey.c_str() : "", ad->data.damageMult);
						}
						return;
					}
				}
			}
		}

		void ClearActorAttackData(RE::Actor* a_actor)
		{
			if (!a_actor) return;
			if (auto* proc = a_actor->GetActorRuntimeData().currentProcess; proc && proc->high) {
				proc->high->attackData.reset();
			}
		}

		// Set while the game works out one blow: the player got away from it, or stopped it
		thread_local bool t_stopped = false;

		// The game's own search for whoever stands in front of a blow (GameVersion::MeleeCheck). Our swings find their victims themselves.
		struct SuppressVanillaMeleeConeHook
		{
			static RE::Actor* thunk(RE::Actor* a_attacker)
			{
				t_stopped = false;
				if (a_attacker && SovereignPoseDriver::Get().IsActorControlled(a_attacker->GetFormID())) {
					return nullptr;  // Precision.dll or Sovereign continuous swept-blade owns this actor's hits!
				}
				RE::Actor* tgt = func(a_attacker);
				// Precision only knows the blows of people, dragons and werewolves. Everybody else's come through here, with or without it.
				t_stopped = a_attacker && tgt && tgt->IsPlayerRef() && SovereignHitEngine::Get().StopsGameBlow(a_attacker, tgt);
				return t_stopped ? nullptr : tgt;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// If that finds nobody, the game looks a second time, for anything at all: a barrel, a door, and also the body of the player who has just dodged.
		// That is where the blood and the sound of a blow came from that did not hit.
		struct SuppressVanillaObjectHook
		{
			static RE::TESObjectREFR* thunk(RE::Actor* a_attacker)
			{
				if (std::exchange(t_stopped, false)) return nullptr;
				auto* ref = func(a_attacker);
				if (!ref || !ref->As<RE::Actor>()) return ref;
				if (a_attacker && SovereignPoseDriver::Get().IsActorControlled(a_attacker->GetFormID())) return nullptr;  // as above: people are hit by the blade
				return ref->IsPlayerRef() && GetSettings().enabled && SovereignFSM::Get().IsInIFrames(0x14) ? nullptr : ref;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	SovereignHitEngine& SovereignHitEngine::Get()
	{
		static SovereignHitEngine instance;
		return instance;
	}

	void SovereignHitEngine::Install()
	{
		if (_installed) return;
		_installed = true;
		const std::uintptr_t site = GameVersion::MeleeCheck();
		SuppressVanillaMeleeConeHook::func = SKSE::GetTrampoline().write_call<5>(site, SuppressVanillaMeleeConeHook::thunk);
		if (const auto second = GameVersion::ObjectCheck(); GameVersion::CallLooksRight(second)) {
			SuppressVanillaObjectHook::func = SKSE::GetTrampoline().write_call<5>(second, SuppressVanillaObjectHook::thunk);
		} else {
			logger::warn("SovereignHitEngine: the game's second look for something to hit is not where it was, a dodged blow may still be heard");
		}
		logger::info("SovereignHitEngine: hooked the game's melee hit check (patched build: multi-hit and attack voice event)");
	}

	// Sends an animation event to every listener of the actor's behaviour graph (Precision, footsteps, telemetry, the actor)
	void SovereignHitEngine::DispatchGraphEvent(RE::Actor* a_actor, const char* a_tag, const char* a_payload)
	{
		if (!a_actor || !a_tag || !*a_tag) return;
		RE::BSTSmartPointer<RE::BSAnimationGraphManager> mgr;
		if (!a_actor->GetAnimationGraphManager(mgr) || !mgr || mgr->graphs.empty()) return;
		const auto idx = mgr->GetRuntimeData().activeGraph;
		auto&      g = idx < mgr->graphs.size() ? mgr->graphs[idx] : mgr->graphs[0];
		if (!g) return;
		const RE::BSAnimationGraphEvent ev{ RE::BSFixedString(a_tag), a_actor, RE::BSFixedString(a_payload ? a_payload : "") };
		if (auto* src = g->GetEventSource<RE::BSAnimationGraphEvent>()) src->SendEvent(&ev);
	}

	namespace
	{
		std::string Lower(std::string_view a_text)
		{
			std::string s(a_text);
			std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return s;
		}

		// Sounds that clips ask for and this game does not have: their plugin is not installed
		std::mutex                      g_missingLock;
		std::unordered_set<std::string> g_missing;

		// The sound an animator wrote into a clip, by its editor ID, as the game does it
		void PlayNamedSound(RE::Actor* a_actor, const std::string& a_name)
		{
			if (a_name.empty()) return;
			auto play = [name = a_name, at = a_actor->GetPosition(), follow = RE::NiPointer<RE::NiAVObject>(a_actor->Get3D())] {
				auto* audio = RE::BSAudioManager::GetSingleton();
				if (!audio) return;
				RE::BSSoundHandle handle{};
				audio->GetSoundHandleByName(handle, name.c_str(), 0x1A);
				bool ok = handle.IsValid();
				if (ok) {
					handle.SetPosition(at);
					if (follow) handle.SetObjectToFollow(follow.get());
					handle.SetVolume(std::clamp(GetSettings().combatSoundVolume, 0.0f, 1.0f));
					ok = handle.Play();
				}
				if (!ok) {
					std::scoped_lock l(g_missingLock);
					g_missing.insert(name);
				}
				static std::unordered_set<std::string> logged;  // main thread only
				if (logged.size() < 200 && logged.insert(name).second) logger::info("Sound {} of an animation, played={}", name, ok);
			};
			if (auto* tasks = SKSE::GetTaskInterface()) tasks->AddTask(play);
			else play();
		}

		// The clip brings its own swing sound. A plain weaponSwing mark asks for the weapon's, which is what we play.
		bool SoundsItself(const ClipData& a_clip)
		{
			bool own = false;
			for (const auto& a : a_clip.annotations) {
				const auto s = Lower(a.text);
				if (s.starts_with("weaponswing")) return false;
				if (own || !s.starts_with("soundplay") || a.time > a_clip.activeEnd) continue;
				const auto       dot = a.text.find('.');
				std::scoped_lock l(g_missingLock);
				own = dot != std::string::npos && !g_missing.contains(a.text.substr(dot + 1));
			}
			return own;
		}
	}

	void SovereignHitEngine::EmitAnnotation(RE::Actor* a_actor, const std::string& a_text)
	{
		if (!a_actor || a_text.empty()) return;
		const auto  dot = a_text.find('.');
		std::string tag = a_text.substr(0, dot), payload = dot == std::string::npos ? std::string{} : a_text.substr(dot + 1);
		const auto  low = Lower(tag);
		if (low == "soundplay") return PlayNamedSound(a_actor, payload);
		// Some steer a swing: when it hits, when the next one may begin, what is untouchable. That is decided here already, and the frameworks that
		// listen for them would start attacks of their own.
		const auto hears = Marks::Hears(low);
		if (hears == Marks::For::kNobody) {
			// Payload Interpreter carries out what hangs on any mark. The mark itself stays here, its instruction does not.
			if (payload.empty() || (payload[0] != '@' && payload[0] != '$' && payload[0] != '!')) return;  // '!': the same, some seconds later
			tag = "PIE";
		}
		// Another framework's price for the move: ours is paid already
		if (payload.starts_with('$') && a_actor->IsPlayerRef() && GetSettings().staminaEnabled && Lower(payload).find("stamina") != std::string::npos) return;
		if (hears == Marks::For::kOthers) {
			// Payload Interpreter listens where the game does, so an instruction goes to it on its own
			SovereignPoseDriver::TellOthers(a_actor, tag.c_str(), "");
			if (!payload.empty() && (payload[0] == '@' || payload[0] == '$' || payload[0] == '!')) DispatchGraphEvent(a_actor, "PIE", payload.c_str());
		} else DispatchGraphEvent(a_actor, tag.c_str(), payload.c_str());
		static std::mutex                      lock;
		static std::unordered_set<std::string> logged;
		std::scoped_lock                       l(lock);
		if (logged.size() < 200 && logged.insert(a_text).second) logger::info("Animation says: {} {}", tag, payload);
	}

	// ---- sound and effects -----------------------------------------------------------------------------------------------

	void SovereignHitEngine::PlaySoundDescriptor(RE::BGSSoundDescriptorForm* a_desc, const RE::NiPoint3& a_pos, RE::NiAVObject* a_follow, float a_volume)
	{
		if (!a_desc) return;
		// The node is kept alive by the smart pointer until the main thread plays the sound
		auto play = [a_desc, a_pos, follow = RE::NiPointer<RE::NiAVObject>(a_follow), a_volume] {
			auto* audio = RE::BSAudioManager::GetSingleton();
			if (!audio) return;
			RE::BSSoundHandle handle{};
			if (audio->GetSoundHandle(handle, static_cast<RE::BSISoundDescriptor*>(a_desc), 0x1A) && handle.IsValid()) {
				handle.SetPosition(a_pos);
				if (follow) handle.SetObjectToFollow(follow.get());
				handle.SetVolume(a_volume * std::clamp(GetSettings().combatSoundVolume, 0.0f, 1.0f));
				const bool ok = handle.Play();
				static std::unordered_set<RE::FormID> logged;  // main thread only; one line per sound, so a log shows which ones were refused
				if (logged.insert(a_desc->GetFormID()).second) logger::info("Sound {:08X} played={} follow={}", a_desc->GetFormID(), ok, follow != nullptr);
				if (ok) return;
			}
			(void)audio->Play(static_cast<RE::BSISoundDescriptor*>(a_desc));
		};
		if (auto* tasks = SKSE::GetTaskInterface()) tasks->AddTask(play);
		else play();
	}

	void SovereignHitEngine::PlaySoundByFormID(RE::FormID a_id, RE::Actor* a_from, const RE::NiPoint3& a_pos, float a_volume)
	{
		auto* desc = RE::TESForm::LookupByID<RE::BGSSoundDescriptorForm>(a_id);
		if (!desc) {
			logger::warn("SovereignHitEngine: sound {:08X} is not a sound descriptor in this load order", a_id);
			return;
		}
		// Swings pass the actor to follow and are heard; blocks and parries passed nothing and were not. Same path for all now.
		PlaySoundDescriptor(desc, a_pos, a_from ? a_from->Get3D() : nullptr, a_volume);
	}

	namespace
	{
		// Sounds of our own
		RE::BGSSoundDescriptorForm* OwnSound(RE::FormID a_localID, RE::FormID a_fallback)
		{
			auto* dh = RE::TESDataHandler::GetSingleton();
			auto* own = dh ? dh->LookupForm<RE::BGSSoundDescriptorForm>(a_localID, "FreeflowCombat.esp") : nullptr;
			if (!own) logger::warn("SovereignHitEngine: sound {:X} is not in FreeflowCombat.esp, using {:08X}", a_localID, a_fallback);
			return own ? own : RE::TESForm::LookupByID<RE::BGSSoundDescriptorForm>(a_fallback);
		}
	}

	void SovereignHitEngine::PlayDodgeSound(RE::Actor* a_actor, bool a_roll)
	{
		const float volume = std::clamp(GetSettings().dodgeSoundVolume, 0.0f, 1.0f);
		if (!a_actor || volume < 0.01f) return;
		static auto* desc = OwnSound(0x800, kSndSwingUnarmed);
		PlaySoundDescriptor(desc, a_actor->GetPosition(), a_actor->Get3D(), volume * (a_roll ? 1.0f : 0.92f));
	}

	namespace
	{
		// The game's recordings of a bow being drawn are 15 dB below a sword swing, and a sound cannot be played louder than it was recorded.
		// Several at once can, and sound like what they stand for: a row of archers.
		std::array<RE::BSSoundHandle, 6> g_volleyCue{};  // main thread only
	}

	void SovereignHitEngine::PlayVolleyCue(RE::Actor* a_player)
	{
		auto* tasks = SKSE::GetTaskInterface();
		if (!a_player || !tasks) return;
		static auto* desc = OwnSound(0x801, 0x0003D9AF);  // the game's bow being drawn, a little louder; fallback: the original
		if (!desc) return;
		tasks->AddTask([at = a_player->GetPosition(), follow = RE::NiPointer<RE::NiAVObject>(a_player->Get3D())] {
			auto* audio = RE::BSAudioManager::GetSingleton();
			int   played = 0;
			for (auto& bow : g_volleyCue) {
				bow = {};
				if (!audio || !audio->GetSoundHandle(bow, static_cast<RE::BSISoundDescriptor*>(desc), 0x1A) || !bow.IsValid()) continue;
				bow.SetPosition(at);
				if (follow) bow.SetObjectToFollow(follow.get());
				bow.SetVolume(std::clamp(GetSettings().combatSoundVolume, 0.0f, 1.0f));
				played += bow.Play();
			}
			static bool logged = false;
			if (!std::exchange(logged, true)) logger::info("Volley cue {:08X}: {} of {} bows heard", desc->GetFormID(), played, g_volleyCue.size());
		});
	}

	void SovereignHitEngine::StopVolleyCue()
	{
		if (auto* tasks = SKSE::GetTaskInterface()) tasks->AddTask([] {
			for (auto& bow : g_volleyCue) {
				if (bow.IsValid()) bow.FadeOutAndRelease(120);
				bow = {};
			}
		});
	}

	namespace
	{
		void Particle(RE::Actor* a_actor, const char* a_nif, const RE::NiPoint3& a_pos, float a_scale, float a_life)
		{
			if (!GetSettings().impactEnabled) return;
			if (auto* cell = a_actor ? a_actor->GetParentCell() : nullptr) {
				RE::BSTempEffectParticle::Spawn(cell, a_life, a_nif, RE::NiMatrix3{}, a_pos, a_scale, 7, nullptr);
			}
		}

		// One ring of bent air per exchange. A perfect parry and the posture break it causes come at once or right after each other,
		// so whatever asks second within the window gets nothing.
		void Ring(RE::Actor* a_actor, const RE::NiPoint3& a_pos)
		{
			const auto& cfg = GetSettings();
			if (!cfg.shockwaveVfxEnabled) return;
			static std::chrono::steady_clock::time_point last{};
			const auto now = std::chrono::steady_clock::now();
			if (std::chrono::duration<float>(now - last).count() < 1.2f) return;
			last = now;
			Particle(a_actor, kRing, a_pos, std::clamp(cfg.shockwaveScale, 0.30f, 2.00f), 0.50f);
		}

		RE::NiPoint3 WeaponPos(RE::Actor* a_actor)
		{
			if (auto* root = a_actor->Get3D()) {
				if (auto* n = root->GetObjectByName("WEAPON")) return n->world.translate;
			}
			return a_actor->GetPosition() + RE::NiPoint3{ 0.0f, 0.0f, 95.0f };
		}
	}

	namespace
	{
		RE::TESEffectShader* PerilousGlow()
		{
			static auto* own = [] {
				auto* dh = RE::TESDataHandler::GetSingleton();
				auto* f = dh ? dh->LookupForm<RE::TESEffectShader>(0x803, "FreeflowCombat.esp") : nullptr;
				return f ? f : RE::TESForm::LookupByID<RE::TESEffectShader>(0x000D7661);
			}();
			return own;
		}

		// Our glow on this body, looked up in the game's own list. What ApplyEffectShader returns is not a pointer to it (1 on 1.6.1170),
		// so it must never be used. Main thread only.
		int GlowsOn(RE::ObjectRefHandle a_body, bool a_end)
		{
			int   n = 0;
			auto* lists = RE::ProcessLists::GetSingleton();
			auto* own = PerilousGlow();
			if (lists && own) lists->ForEachShaderEffect([&](RE::ShaderReferenceEffect* a_fx) {
				if (a_fx->effectData == own && a_fx->target == a_body && !a_fx->finished) {
					++n;
					if (a_end) a_fx->finished = true;
				}
				return RE::BSContainer::ForEachResult::kContinue;
			});
			return n;
		}
	}

	// Heavy swings announce themselves. Perilous ones (a normal block will not hold) get a red mark on the hand and a red glow from the
	// start of the wind-up until the blow, with a chime. While they last, the danger is real; broken off, they go out.
	void SovereignHitEngine::PlayTelegraph(RE::Actor* a_actor, bool a_heavy, bool a_perilous, float a_sec, const RE::BGSAttackData* a_attack)
	{
		if (!a_actor || !a_heavy) return;
		const auto pos = WeaponPos(a_actor);
		if (a_perilous && GetSettings().perilousWarningEnabled) {
			static auto* chime = OwnSound(0x802, kSndPerilous);
			PlaySoundDescriptor(chime, pos, a_actor->Get3D(), 1.0f);
			PerilMark::Get().Start(a_actor, a_attack);
			auto* own = PerilousGlow();
			if (auto* tasks = SKSE::GetTaskInterface(); own && tasks) tasks->AddTask([h = a_actor->GetHandle(), own, a_sec] {
				const auto a = h.get();
				if (!a || !a->Is3DLoaded()) return;
				a->ApplyEffectShader(own, std::clamp(a_sec, 0.3f, 2.0f));
				static bool logged = false;
				if (!std::exchange(logged, true)) logger::info("Perilous glow {:08X}, {} on this body", own->GetFormID(), GlowsOn(a->CreateRefHandle(), false));
			});
		} else if (!a_attack) {  // claws do not ring
			PlaySoundByFormID(kSndSteelRing2H, a_actor, pos, 0.35f);
		}
	}

	void SovereignHitEngine::EndTelegraph(RE::Actor* a_actor)
	{
		auto* tasks = SKSE::GetTaskInterface();
		if (a_actor) PerilMark::Get().End(a_actor->GetFormID());
		if (a_actor && tasks) tasks->AddTask([h = a_actor->CreateRefHandle()] { GlowsOn(h, true); });
	}

	void SovereignHitEngine::SpawnClashFeedback(RE::Actor* a_defender, RE::Actor* a_attacker, const RE::NiPoint3& a_pos, bool a_perfect, bool a_broken)
	{
		if (!a_defender) return;
		const auto&  cfg = GetSettings();
		RE::NiPoint3 pos = a_pos;
		const float  z = a_defender->GetPosition().z;
		pos.z = std::clamp(pos.z, z + 72.0f, z + 114.0f);

		const auto cls = SovereignFSM::ClassifyWeapon(a_defender);
		const bool two = cls == WeaponClassId::kGreatsword2H || cls == WeaponClassId::kHeavy2H;
		PlaySoundByFormID(SovereignFSM::HasShield(a_defender) ? kSndBlockShield : two ? kSndBlade2H : kSndBlade, a_defender, pos, 1.0f);
		if (a_perfect) PlaySoundByFormID(kSndSteelRing2H, a_defender, pos, 0.55f);
		if (a_broken) PlaySoundByFormID(kSndBash, a_defender, pos, 1.0f);

		const float sparks = std::clamp(cfg.parrySparkScale, 0.30f, 2.00f);
		Particle(a_defender, kSparks, pos, (a_perfect ? 0.85f : 0.55f) * sparks, 0.30f);
		if (a_perfect || a_broken) Ring(a_defender, pos);
		if (cfg.hitstopEnabled) {
			const float stop = a_broken ? 0.075f : (a_perfect ? Weight(a_defender).parry : 0.035f);
			SovereignPoseDriver::Get().TriggerHitstop(a_defender, stop);
			SovereignPoseDriver::Get().TriggerHitstop(a_attacker, stop);
		}
		if (a_defender->IsPlayerRef() || (a_attacker && a_attacker->IsPlayerRef())) {
			SovereignCamera::Get().TriggerImpactShake(a_broken ? 0.40f : (a_perfect ? 0.26f : 0.14f));
			if (a_perfect && a_defender->IsPlayerRef()) SovereignCamera::Get().TriggerSlowMo(cfg.slowMoScale, cfg.slowMoSec);
		}
	}

	// ---- contact resolution ----------------------------------------------------------------------------------------------

	HitPush SovereignHitEngine::MakePush(RE::Actor* a_attacker, RE::Actor* a_target, const RE::NiPoint3& a_bladeVel, int a_tier)
	{
		HitPush    p;
		const auto d = a_target->GetPosition() - a_attacker->GetPosition();
		const float len = std::max(1.0f, std::hypot(d.x, d.y));
		const float ux = d.x / len, uy = d.y / len;
		p.x = ux;
		p.y = uy;
		p.tier = a_tier;
		const float v = std::hypot(a_bladeVel.x, a_bladeVel.y);
		if (v > 60.0f) {
			const float bx = a_bladeVel.x / v, by = a_bladeVel.y / v;
			if (bx * ux + by * uy > -0.35f) {
				p.x = ux * 0.75f + bx * 0.45f;
				p.y = uy * 0.75f + by * 0.45f;
			}
			p.twist = std::clamp(-(ux * by - uy * bx), -1.0f, 1.0f);  // torque of a cut across the front of the body
		}
		return p;
	}

	bool SovereignHitEngine::ResolveDefense(
		RE::Actor* a_attacker, RE::Actor* a_target, const RE::NiPoint3& a_pos, const RE::NiPoint3& a_bladeVel, const ActorCombatState& a_atk)
	{
		auto&       fsm = SovereignFSM::Get();
		const auto& cfg = GetSettings();
		const bool  heavy = a_atk.isHeavySwing;
		_leftToGame.store(0, std::memory_order_relaxed);

		if (fsm.IsInIFrames(a_target->GetFormID())) {
			if (a_target->IsPlayerRef() && fsm.IsPerfectDodgeActive(a_target->GetFormID())) {
				logger::info("SovereignHitEngine: PERFECT DODGE vs {:08X}", a_attacker->GetFormID());
				SovereignCamera::Get().TriggerSlowMo(cfg.slowMoScale, cfg.slowMoSec);
				PlayerFacing::Get().PinTarget(a_attacker, cfg.softLockCounterHoldSec);
			}
			return true;
		}

		float      age = 99.0f;
		const auto st = fsm.GetState(a_target->GetFormID());
		const bool open = st == CombatState::kLightAttack || st == CombatState::kHeavyAttack || st == CombatState::kGuardCounter || st == CombatState::kDodgeAttack ||
		                  st == CombatState::kBash || st == CombatState::kStagger || st == CombatState::kGuardBroken || st == CombatState::kPairedFinisher;
		if (open || (!fsm.IsGuardingOrParrying(a_target->GetFormID(), age) && !a_target->IsBlocking())) return false;
		const auto a = a_attacker->GetPosition(), b = a_target->GetPosition();
		if (std::abs(Wrap(std::atan2(a.x - b.x, a.y - b.y) - a_target->data.angle.z)) > 105.0f * kDeg) return false;

		const bool player = a_target->IsPlayerRef();
		if (age > 90.0f && player) {  // blocking through another mod's key: that guard can parry as well
			if (const float theirs = fsm.PlayerGuardAge(); theirs >= 0.0f) age = theirs;
		}
		if (!cfg.defenseEnabled) {
			// Blocking is the game's business then: its arithmetic, its stamina, its perks. The body still shows it.
			_leftToGame.store(a_target->GetFormID(), std::memory_order_relaxed);
			fsm.EnterBlockHit(a_target, heavy, MakePush(a_attacker, a_target, a_bladeVel, heavy ? 2 : 1));
			return false;
		}
		(player ? _enemyContactCounter : _playerContactCounter).fetch_add(1, std::memory_order_relaxed);
		const HitPush push = MakePush(a_attacker, a_target, a_bladeVel, heavy ? 2 : 1);
		HitPush       back = push;  // what the attacker feels
		back.x = -push.x;
		back.y = -push.y;
		back.twist = -push.twist;

		if (player && cfg.parryEnabled) {
			const float perfect = cfg.perfectParrySec, normal = cfg.normalParrySec;
			if (age <= perfect || (age <= normal && !a_atk.isPerilous)) {
				const bool isPerfect = age <= perfect;
				bool       broken = false;
				fsm.ApplyPostureDamage(a_attacker->GetFormID(), isPerfect ? cfg.perfectParryPostureDmg : cfg.normalParryPostureDmg, broken);
				fsm.EnterParryDeflect(a_target, isPerfect);
				if (isPerfect || broken) {
					fsm.EnterGuardBroken(a_attacker, back);
				} else {
					back.tier = 2;
					fsm.EnterReaction(a_attacker, back);
				}
				PlayerFacing::Get().PinTarget(a_attacker, std::max(cfg.softLockCounterHoldSec, cfg.counterWindowSec + 0.45f));
				_lastParryPos = a_pos;
				_lastParryAttacker.store(a_attacker->GetFormID(), std::memory_order_relaxed);
				_parryCounter.fetch_add(1, std::memory_order_relaxed);
				SovereignEnemyDirector::Get().NotifyPlayerParryYield(isPerfect ? cfg.perfectParryYieldSec : 0.35f);
				if (isPerfect) SovereignEnemyDirector::Get().Repel(a_attacker->GetFormID(), cfg.repelRadius, 1.0f);
				logger::info("SovereignHitEngine: {} PARRY by {:08X} vs {:08X} (broken={})", isPerfect ? "PERFECT" : "NORMAL", a_target->GetFormID(), a_attacker->GetFormID(), broken);
				TellOfBlock(a_attacker, a_target, isPerfect);
				SpawnClashFeedback(a_target, a_attacker, a_pos, isPerfect, broken);
				return true;
			}
		}

		if (!cfg.ownBlocks) {
			// No parry, so the game takes its share off the damage, and whoever listens for blocked hits gets the real one
			_leftToGame.store(a_target->GetFormID(), std::memory_order_relaxed);
			fsm.EnterBlockHit(a_target, heavy, push);
			return false;
		}

		bool broken = false;
		if (player) {
			fsm.ApplyPostureDamage(a_target->GetFormID(), heavy ? 58.0f : 26.0f, broken);
			const auto price = heavy ? Stamina::Move::kBlockedHeavy : Stamina::Move::kBlockedLight;
			fsm.Spend(a_target, price);
			PlayerFacing::Get().PinTarget(a_attacker, 0.9f);  // the block counter goes to whoever was blocked
			broken = broken || a_atk.isPerilous || (Stamina::Cost(price, SovereignFSM::StaminaPrices()) > 0.0f && SovereignFSM::GetActorStamina(a_target) <= 0.5f);  // out of breath: the guard falls
		} else {
			// About five lights or two heavies open a regular guard
			fsm.ApplyPostureDamage(a_target->GetFormID(), a_atk.isCounterSwing ? 60.0f : heavy ? 26.0f * cfg.powerAttackPostureMult * 0.75f : 20.0f, broken);
		}
		if (broken) fsm.EnterGuardBroken(a_target, push);
		else fsm.EnterBlockHit(a_target, heavy || a_atk.isCounterSwing, push);
		SpawnClashFeedback(a_target, a_attacker, a_pos, false, broken);
		TellOfBlock(a_attacker, a_target, false);
		return true;
	}

	// A blow that is stopped here never reaches the game, so nobody else learned of it: scripts waiting for a blocked hit, and the Block skill, which
	// did not rise any more.
	void SovereignHitEngine::TellOfBlock(RE::Actor* a_attacker, RE::Actor* a_target, bool a_perfect)
	{
		auto* tasks = SKSE::GetTaskInterface();
		if (!tasks || !a_attacker || !a_target) return;
		tasks->AddTask([atk = a_attacker->GetHandle(), tgt = a_target->GetHandle(), a_perfect] {
			const auto a = atk.get(), t = tgt.get();
			if (!a || !t || a->IsDead() || t->IsDead()) return;
			auto* eq = a->GetEquippedObject(false);
			auto* w = eq ? eq->As<RE::TESObjectWEAP>() : nullptr;
			// The game names a weapon for bare hands and claws too, "Unarmed". Others look it up without a doubt that it is there, so without one nothing is said.
			const auto* source = w ? w : RE::TESForm::LookupByID<RE::TESObjectWEAP>(0x1F4);
			if (auto* events = RE::ScriptEventSourceHolder::GetSingleton(); events && source) {
				RE::TESHitEvent ev(t.get(), a.get(), source->GetFormID(), 0, RE::TESHitEvent::Flag::kHitBlocked);
				events->SendEvent(&ev);
			}
			if (auto* player = t->As<RE::PlayerCharacter>()) {
				const float blow = w ? static_cast<float>(w->GetAttackDamage()) : 8.0f;
				player->AddSkillExperience(RE::ActorValue::kBlock, std::clamp(blow, 3.0f, 30.0f) * (a_perfect ? 1.25f : 1.0f));
			}
		});
	}

	void SovereignHitEngine::OnProjectileStopped(RE::PlayerCharacter* a_player, const RE::NiPoint3& a_pos, const RE::NiPoint3& a_from, bool a_spell, int a_quality, float a_cost)
	{
		if (!a_player || a_player->IsDead()) return;
		auto&       fsm = SovereignFSM::Get();
		const auto& cfg = GetSettings();
		if (a_spell && a_cost > 0.0f) {
			if (cfg.spellBlockCost == 1) SovereignFSM::ModifyActorStamina(a_player, -a_cost);
			else a_player->AsActorValueOwner()->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, RE::ActorValue::kMagicka, -a_cost);
		} else if (!a_spell && a_quality < 2) {
			fsm.Spend(a_player, Stamina::Move::kBlockedLight);
		}
		HitPush push;
		push.x = -a_from.x;
		push.y = -a_from.y;
		if (a_quality > 0) fsm.EnterParryDeflect(a_player, a_quality == 2);
		else fsm.EnterBlockHit(a_player, false, push);
		SpawnClashFeedback(a_player, nullptr, a_pos, a_quality == 2, false);
		if (!a_spell) a_player->AddSkillExperience(RE::ActorValue::kBlock, 5.0f);
		logger::info("{} stopped by the player's guard ({}), {:.0f} {}", a_spell ? "Spell" : "Projectile", a_quality == 2 ? "perfect parry" : a_quality ? "parry" : "block", a_cost, !a_spell ? "" : cfg.spellBlockCost == 1 ? "stamina" : "magicka");
	}

	namespace
	{
		Damage::Blow Kind(RE::Actor* a_target, const ActorCombatState& a_atk, bool a_open)
		{
			auto* base = a_target->GetActorBase();
			return { a_atk.isHeavySwing, a_atk.isCounterSwing, a_open, Poise::Boss(a_target), SovereignFSM::IsHumanoidActor(a_target), base && base->IsUnique() };
		}

		float Health(RE::Actor* a) { return a->AsActorValueOwner()->GetActorValue(RE::ActorValue::kHealth); }
		float MaxHealth(RE::Actor* a) { return std::max(1.0f, a->AsActorValueOwner()->GetPermanentActorValue(RE::ActorValue::kHealth)); }

		void Multiply(PRECISION_API::PreHitCallbackReturn& a_ret, PRECISION_API::PreHitModifier::ModifierType a_type, float a_mult)
		{
			a_ret.modifiers.push_back(PRECISION_API::PreHitModifier{ a_type, PRECISION_API::PreHitModifier::ModifierOperation::Multiplicative, a_mult });
		}
	}

	// Decides how much a clean hit hurts before the game computes it. Returns the damage multiplier.
	float SovereignHitEngine::BeforeCleanHit(RE::Actor* a_attacker, RE::Actor* a_target, const ActorCombatState& a_atk)
	{
		{
			std::scoped_lock l(_bladeLock);
			_hpBefore[a_target->GetFormID()] = Health(a_target);
		}
		if (!a_attacker->IsPlayerRef() || _leftToGame.load(std::memory_order_relaxed) == a_target->GetFormID()) return 1.0f;
		bool        broken = false;
		const float mult = PlayerHitMult(a_target, a_atk, broken);
		// Would this hit kill? Then a killmove takes over; until then the victim holds on.
		_lastMult = mult;
		if (WouldKill(a_target, a_atk, broken, mult) && SovereignPairedFinisher::Get().Reserve(a_attacker, a_target, broken)) return 0.02f;
		return mult;
	}

	float SovereignHitEngine::PlayerHitMult(RE::Actor* a_target, const ActorCombatState& a_atk, bool& a_outBroken) const
	{
		a_outBroken = SovereignFSM::Get().IsOpen(a_target->GetFormID());
		return Damage::Mult(GetSettings(), Kind(a_target, a_atk, a_outBroken));
	}

	bool SovereignHitEngine::WouldKill(RE::Actor* a_target, const ActorCombatState& a_atk, bool a_broken, float a_mult) const
	{
		const auto& cfg = GetSettings();
		const auto  kind = Kind(a_target, a_atk, a_broken);
		const float share = std::max(Damage::Floor(cfg, kind), Damage::Sliver(cfg, kind.person));
		return Health(a_target) <= std::max(share * MaxHealth(a_target), _dealt[a_atk.isHeavySwing] * a_mult * 0.9f);
	}

	bool SovereignHitEngine::PredictKill(RE::Actor* a_target, const ActorCombatState& a_atk, bool& a_outBroken) const
	{
		const float mult = PlayerHitMult(a_target, a_atk, a_outBroken);
		return WouldKill(a_target, a_atk, a_outBroken, mult);
	}

	void SovereignHitEngine::AfterCleanHit(RE::Actor* a_attacker, RE::Actor* a_target, const RE::NiPoint3& a_bladeVel, const ActorCombatState& a_atk, int a_harder)
	{
		auto&      fsm = SovereignFSM::Get();
		const auto id = a_target->GetFormID();
		const bool byPlayer = a_attacker->IsPlayerRef();
		const bool heavy = a_atk.isHeavySwing, counter = a_atk.isCounterSwing;
		const bool wasBroken = fsm.IsOpen(id);
		const bool doomed = SovereignPairedFinisher::Get().IsDoomed(id);
		(byPlayer ? _playerContactCounter : _enemyContactCounter).fetch_add(1, std::memory_order_relaxed);
		if (auto left = id; _leftToGame.compare_exchange_strong(left, 0)) {  // the game has blocked it
			std::scoped_lock l(_bladeLock);
			_hpBefore.erase(id);
			return;
		}

		float share = 0.0f;  // of its health, taken by this blow
		if (byPlayer && !doomed && !a_target->IsDead() && !a_target->IsEssential()) {
			float before = Health(a_target);
			{
				std::scoped_lock l(_bladeLock);
				if (auto it = _hpBefore.find(id); it != _hpBefore.end()) before = it->second;
			}
			if (const float took = before - Health(a_target); took > 1.0f) _dealt[heavy] = took / std::max(0.1f, _lastMult);
			const float want = Damage::Floor(GetSettings(), Kind(a_target, a_atk, wasBroken)) * MaxHealth(a_target);
			const float extra = want - (before - Health(a_target));
			if (extra > 1.0f) {
				a_target->AsActorValueOwner()->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, RE::ActorValue::kHealth, -extra);
				if (Health(a_target) <= 0.0f && !a_target->IsDead()) {
					a_target->KillImpl(a_attacker, extra, true, false);
					SovereignPairedFinisher::Get().MakeSure(a_attacker, a_target);
				}
			}
			share = std::clamp((before - Health(a_target)) / MaxHealth(a_target), 0.0f, 1.0f);
		}
		{
			std::scoped_lock l(_bladeLock);
			_hpBefore.erase(id);
		}

		HitPush    push = MakePush(a_attacker, a_target, a_bladeVel, 1);
		const bool dead = a_target->IsDead();
		if (!dead) {
			// The force of the blow. What a heavy body takes off it is EnterReaction's business, for parries and shoves as well.
			const bool boss = Poise::Boss(a_target);
			push.tier = (heavy || counter ? 2 : 1) + a_harder;
			if (a_atk.state == CombatState::kDodgeAttack && heavy) push.tier = 3;
			if (a_atk.isShieldSwing) push.tier = boss || Poise::Bulk(a_target) > 0 ? 3 : 2;  // a running shield moves nearly everybody
			if (a_atk.isLimbSwing) push.tier = std::max(push.tier, 2);                         // a kick is there to push
			if (boss && !wasBroken) push.tier -= 1;
			if (doomed) push.tier = 2 + Poise::Bulk(a_target);  // whoever is about to die shows it
			// A committed swing goes through light hits: heavies always, lights once the blade is about to come down. A boss's goes through heavy hits too.
			if (!a_target->IsPlayerRef() && (!heavy || boss) && !counter && !doomed && !a_atk.isShieldSwing) {
				const auto      ts = fsm.GetState(id);
				float           t = 0.0f, dur = 0.0f;
				bool            fin = false;
				const ClipData* clip = nullptr;
				if (ts == CombatState::kHeavyAttack) push.tier = 0;
				else if (ts == CombatState::kLightAttack && SovereignPoseDriver::Get().GetPlaybackStatus(id, t, dur, fin, clip) && clip && t < clip->activeEnd &&
					SovereignPoseDriver::Get().RealTimeTo(id, clip->impactTime) < 0.26f) push.tier = 0;
				if (fsm.GetStateCopy(id).armour > (heavy ? 1 : 0)) push.tier = 0;  // creatures: the director knows when theirs are committed
			}

			if (heavy && !counter && !wasBroken && !doomed && !a_atk.isShieldSwing && !a_target->IsPlayerRef() && fsm.ShrugsHeavy(id)) push.tier = 0;

			// With another poise mod in charge a clean hit costs no posture and staggers nobody: that is its meter and its stagger.
			// What a parry or a broken guard has opened stays ours, the blow into it included.
			const bool theirs = Poise::Others() && !wasBroken && !doomed;
			bool       broken = false;
			if (!wasBroken && !theirs && !a_target->IsPlayerRef()) {
				const float cost = Poise::HitCost(a_target, heavy || a_atk.isShieldSwing, share);
				fsm.ApplyPostureDamage(id, cost, broken);
				if (boss) {
					if (!broken && fsm.HalfwayBroken(id)) push.tier = std::max(push.tier, 2);  // also out of its swing: this one was earned
					logger::info("Boss {:08X}: hit took {:.0f} % of its health and {:.0f} posture, {:.0f} % health left{}", id, 100.0f * share, cost, 100.0f * Health(a_target) / MaxHealth(a_target), broken ? ", BROKEN" : push.tier >= 2 ? ", reels" : "");
				}
			}
			if (wasBroken) fsm.ResetPostureAfterBreak(id);
			if (broken && !doomed) {
				fsm.EnterGuardBroken(a_target, push);
				const auto at = a_target->GetPosition() + RE::NiPoint3{ 0.0f, 0.0f, 95.0f };
				PlaySoundByFormID(kSndBash, a_target, at, 1.0f);
				Ring(a_target, at);
			}
			else if (theirs) fsm.Flinch(a_target, push);
			else fsm.EnterReaction(a_target, push);
		} else if (byPlayer) {
			PlayerFacing::Get().NotifyKill();
		}

		const auto& cfg = GetSettings();
		if (a_atk.isShieldSwing || a_atk.isLimbSwing) PlaySoundByFormID(kSndBash, a_target, a_target->GetPosition() + RE::NiPoint3{ 0.0f, 0.0f, 95.0f }, 1.0f);
		if (byPlayer && a_atk.state == CombatState::kGuardCounter) {
			const auto at = a_target->GetPosition() + RE::NiPoint3{ 0.0f, 0.0f, 95.0f };
			Particle(a_target, kSparks, at, 0.8f * std::clamp(cfg.parrySparkScale, 0.30f, 2.00f), 0.30f);
			PlaySoundByFormID(kSndSteelRing2H, a_target, at, 0.8f);
		}
		if (cfg.hitstopEnabled) {
			const auto wp = Weight(a_attacker);
			const float stop = dead || doomed ? cfg.killHitstopSec : (heavy || counter) ? wp.heavy : wp.light;
			SovereignPoseDriver::Get().TriggerHitstop(a_attacker, stop);
			SovereignPoseDriver::Get().TriggerHitstop(a_target, stop + 0.015f);  // the victim hangs a frame longer: weight
		}
		if (byPlayer || a_target->IsPlayerRef()) SovereignCamera::Get().TriggerImpactShake((heavy || counter || dead) ? 0.28f : 0.14f);
	}

	void SovereignHitEngine::ResolveBashContact(RE::Actor* a_attacker, RE::Actor* a_target, const RE::NiPoint3& a_pos, bool a_realHit)
	{
		if (!a_attacker || !a_target || a_target->IsDead()) return;
		auto& fsm = SovereignFSM::Get();
		if (a_attacker->IsPlayerRef()) _playerContactCounter.fetch_add(1, std::memory_order_relaxed);
		PlaySoundByFormID(kSndBash, a_attacker, a_pos, 1.0f);
		HitPush push = MakePush(a_attacker, a_target, {}, 2);
		bool       broken = false;
		const bool theirs = a_realHit && Poise::Others();
		if (!theirs) fsm.ApplyPostureDamage(a_target->GetFormID(), 45.0f, broken);
		if (broken) {
			fsm.EnterGuardBroken(a_target, push);
			SpawnClashFeedback(a_attacker, a_target, a_pos, false, true);
		} else {
			fsm.DropNPCGuard(a_target);
			if (theirs) fsm.Flinch(a_target, push);
			else fsm.EnterReaction(a_target, push);
			SovereignPoseDriver::Get().TriggerHitstop(a_attacker, 0.05f);
			SovereignPoseDriver::Get().TriggerHitstop(a_target, 0.065f);
			if (a_attacker->IsPlayerRef()) SovereignCamera::Get().TriggerImpactShake(0.22f);
		}
		logger::info("SovereignHitEngine: BASH hit by {:08X} -> {:08X} (broken={})", a_attacker->GetFormID(), a_target->GetFormID(), broken);
	}

	void SovereignHitEngine::OnDataLoaded()
	{
		if (_dataLoaded) return;
		_dataLoaded = true;
		_precisionApi = reinterpret_cast<PRECISION_API::IVPrecision4*>(PRECISION_API::RequestPluginAPI(PRECISION_API::InterfaceVersion::V4));
		if (!_precisionApi) {
			logger::info("SovereignHitEngine: Precision.dll not present, using the built-in swept blade only");
			return;
		}
		const auto handle = SKSE::GetPluginHandle();
		_precisionApi->AddPreHitCallback(handle, [](const PRECISION_API::PrecisionHitData& a_hit) -> PRECISION_API::PreHitCallbackReturn {
			PRECISION_API::PreHitCallbackReturn ret{};
			auto* atk = a_hit.attacker;
			auto* tgt = a_hit.target ? a_hit.target->As<RE::Actor>() : nullptr;
			if (!atk || !tgt || tgt->IsDead() || !GetSettings().enabled || !ClipBank::Get().IsLoaded()) return ret;  // off means off: the game's own numbers
			auto& he = Get();
			auto& fsm = SovereignFSM::Get();
			auto& fin = SovereignPairedFinisher::Get();
			if (tgt->IsPlayerRef() && !atk->IsPlayerRef()) {
				he._precisionProven.store(true, std::memory_order_relaxed);
				std::scoped_lock l(he._bladeLock);
				he._owed.erase(atk->GetFormID());
				he._silent.erase(atk->GetFormID());
			}
			const auto ignore = [&] {
				ret.bIgnoreHit = true;
				return ret;
			};
			if (Clash::Holds(atk->GetFormID()) || Clash::Holds(tgt->GetFormID())) return ret;  // Cinematic Clash decides about these two
			if (fin.IsParticipant(atk->GetFormID()) || fin.IsParticipant(tgt->GetFormID()) || atk->IsInKillMove() || tgt->IsInKillMove()) return ignore();
			if (atk->IsPlayerRef() && tgt->IsPlayerTeammate() && !tgt->IsHostileToActor(atk)) return ignore();

			const auto st = fsm.GetStateCopy(atk->GetFormID());
			if (st.state == CombatState::kBash) {
				if (!fsm.RegisterSwingHit(atk->GetFormID(), tgt->GetFormID())) return ignore();
				he.ResolveBashContact(atk, tgt, a_hit.hitPos, true);
				if (!Poise::Others()) Multiply(ret, PRECISION_API::PreHitModifier::ModifierType::Stagger, 0.0f);
				return ret;
			}
			const bool ours = st.state == CombatState::kLightAttack || st.state == CombatState::kHeavyAttack || st.state == CombatState::kGuardCounter || st.state == CombatState::kDodgeAttack;
			if (ours) {
				if (!fsm.RegisterSwingHit(atk->GetFormID(), tgt->GetFormID())) return ignore();
			} else {
				// creature and vanilla swings: one contact per swing for our own defence rules
				const auto now = std::chrono::steady_clock::now();
				std::scoped_lock l(he._bladeLock);
				auto it = he._nonSovDefenseCooldown.find(atk->GetFormID());
				if (it != he._nonSovDefenseCooldown.end() && std::chrono::duration<float>(now - it->second).count() < 0.35f) return ignore();
			}
			// A player in beast form fights by the game's rules alone, on both ends of the claw. In first person, on a horse or with a bow, what hits
			// the player is the game's as well: the stagger we would show instead cannot be seen there.
			if ((atk->IsPlayerRef() || tgt->IsPlayerRef()) && SovereignInput::BeastForm()) {
				static std::atomic_bool said = false;
				if (!said.exchange(true)) logger::info("SovereignHitEngine: the player is in beast form, blows follow the game's own rules");
				return ret;
			}
			if (tgt->IsPlayerRef() && !SovereignInput::Get().ShouldOwnPlayerCombat() && !fsm.IsInIFrames(0x14)) return ret;
			if (fin.IsDoomed(tgt->GetFormID())) return ignore();  // already dying: nothing may take the kill away
			if (!ours && tgt->IsPlayerRef()) SovereignEnemyDirector::Get().NotifyBlow(atk->GetFormID(), atk->GetPosition().GetDistance(tgt->GetPosition()));
			if (he.ResolveDefense(atk, tgt, a_hit.hitPos, a_hit.hitPointVelocity, st)) {
				if (!ours) {
					std::scoped_lock l(he._bladeLock);
					he._nonSovDefenseCooldown[atk->GetFormID()] = std::chrono::steady_clock::now();
				}
				return ignore();
			}
			const float mult = he.BeforeCleanHit(atk, tgt, st);
			if (std::abs(mult - 1.0f) > 0.01f) Multiply(ret, PRECISION_API::PreHitModifier::ModifierType::Damage, mult);
			// Our own reaction replaces the engine's stagger, which would play a second time. Not if somebody else is in charge of it.
			if (!Poise::Others()) Multiply(ret, PRECISION_API::PreHitModifier::ModifierType::Stagger, 0.0f);
			return ret;
		});
		_precisionApi->AddPostHitCallback(handle, [](const PRECISION_API::PrecisionHitData& a_hit, const RE::HitData&) {
			auto* atk = a_hit.attacker;
			auto* tgt = a_hit.target ? a_hit.target->As<RE::Actor>() : nullptr;
			if (!atk || !tgt || !GetSettings().enabled || !ClipBank::Get().IsLoaded() || Clash::Holds(atk->GetFormID()) || Clash::Holds(tgt->GetFormID())) return;
			if ((atk->IsPlayerRef() || tgt->IsPlayerRef()) && SovereignInput::BeastForm()) return;
			const auto st = SovereignFSM::Get().GetStateCopy(atk->GetFormID());
			if (st.state != CombatState::kBash) Get().AfterCleanHit(atk, tgt, a_hit.hitPointVelocity, st);
		});
		_precisionActive.store(true, std::memory_order_release);
		logger::info("SovereignHitEngine: hooked Precision.dll IVPrecision4");
	}

	// A blow the game itself found to reach the player. True: parried, blocked or dodged, so nothing happens. Otherwise the game deals its damage
	// and the body reacts our way.
	bool SovereignHitEngine::StopsGameBlow(RE::Actor* a_attacker, RE::Actor* a_player)
	{
		if (!GetSettings().enabled || !ClipBank::Get().IsLoaded() || Clash::Holds(a_attacker->GetFormID()) || Clash::Holds(a_player->GetFormID())) return false;
		const auto  id = a_attacker->GetFormID();
		const float dist = a_attacker->GetPosition().GetDistance(a_player->GetPosition());
		SovereignEnemyDirector::Get().NotifyBlow(id, dist);
		const bool own = SovereignInput::Get().ShouldOwnPlayerCombat();
		if (!own && !SovereignFSM::Get().IsInIFrames(0x14)) return false;  // with a bow the player has the game's own guard and reactions
		const auto now = std::chrono::steady_clock::now();
		{
			std::scoped_lock l(_bladeLock);
			const auto it = _nonSovDefenseCooldown.find(id);
			if (it != _nonSovDefenseCooldown.end() && std::chrono::duration<float>(now - it->second).count() < 0.35f) return true;
		}
		const auto st = SovereignFSM::Get().GetStateCopy(id);
		const auto mid = (a_attacker->GetPosition() + a_player->GetPosition()) * 0.5f + RE::NiPoint3{ 0.0f, 0.0f, 92.0f };
		const bool stopped = ResolveDefense(a_attacker, a_player, mid, {}, st);
		logger::info("Blow of {:08X} at {:.0f} units: {}{}", id, dist, stopped ? "stopped" : "hits", st.isPerilous ? ", perilous" : "");
		if (stopped) {
			std::scoped_lock l(_bladeLock);
			_nonSovDefenseCooldown[id] = now;
			return true;
		}
		_ownReaction.store(now.time_since_epoch().count(), std::memory_order_relaxed);
		AfterCleanHit(a_attacker, a_player, {}, st, !SovereignFSM::IsHumanoidActor(a_attacker) && Poise::Bulk(a_attacker) >= 3 ? 1 : 0);
		return false;
	}

	bool SovereignHitEngine::ReactedOurselves() const
	{
		using C = std::chrono::steady_clock;
		return C::now() - C::time_point(C::duration(_ownReaction.load(std::memory_order_relaxed))) < std::chrono::milliseconds(400);
	}

	// Used by the built-in sweep
	void SovereignHitEngine::ResolveMeleeContact(RE::Actor* a_attacker, RE::Actor* a_target, const RE::NiPoint3& a_pos, const RE::NiPoint3& a_bladeVel)
	{
		if (!a_attacker || !a_target || a_target->IsDead() || SovereignPairedFinisher::Get().IsDoomed(a_target->GetFormID())) return;
		if (a_target->IsPlayerRef() && !SovereignInput::Get().ShouldOwnPlayerCombat() && !SovereignFSM::Get().IsInIFrames(0x14)) return DeliverAuthenticHit(a_attacker, a_target, false);
		const auto st = SovereignFSM::Get().GetStateCopy(a_attacker->GetFormID());
		if (ResolveDefense(a_attacker, a_target, a_pos, a_bladeVel, st)) return;
		const float mult = BeforeCleanHit(a_attacker, a_target, st);
		if (mult > 0.1f) {
			const float before = Health(a_target);
			DeliverAuthenticHit(a_attacker, a_target, false);
			// Precision multiplies the damage itself. Without it the game has just dealt the plain one, and the difference comes on top or is given back.
			const float more = (before - Health(a_target)) * (mult - 1.0f);
			if (std::abs(more) > 0.5f && !a_target->IsDead() && !(more > 0.0f && a_target->IsEssential())) {
				a_target->AsActorValueOwner()->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, RE::ActorValue::kHealth, -more);
				if (Health(a_target) <= 0.0f) {
					a_target->KillImpl(a_attacker, more, true, false);
					SovereignPairedFinisher::Get().MakeSure(a_attacker, a_target);
				}
			}
		}
		AfterCleanHit(a_attacker, a_target, a_bladeVel, st);
	}

	void SovereignHitEngine::DeliverAuthenticHit(RE::Actor* a_attacker, RE::Actor* a_target, bool a_isLeftHand)
	{
		if (!a_attacker || !a_target || a_target->IsDead()) return;
		using func_t = void (*)(RE::Actor*, RE::Actor*, RE::Projectile*, bool);
		static REL::Relocation<func_t> dealDamage{ RELOCATION_ID(37673, 38627) };
		dealDamage(a_attacker, a_target, nullptr, a_isLeftHand);
	}

	// ---- swings ----------------------------------------------------------------------------------------------------------

	void SovereignHitEngine::OnSwingWindowBegin(RE::Actor* a_actor, bool a_isBash)
	{
		if (!a_actor || a_actor->IsDead()) return;
		{
			std::scoped_lock l(_bladeLock);
			_prevBlades.erase(a_actor->GetFormID());
		}
		a_actor->AsActorState()->actorState1.meleeAttackState = a_isBash ? RE::ATTACK_STATE_ENUM::kBash : RE::ATTACK_STATE_ENUM::kSwing;
		const auto st = SovereignFSM::Get().GetStateCopy(a_actor->GetFormID());
		SetActorAttackData(a_actor, st.isHeavySwing, a_isBash);

		float           t = 0.0f, dur = 0.0f;
		bool            fin = false;
		const ClipData* clip = nullptr;
		if (!SovereignPoseDriver::Get().GetPlaybackStatus(a_actor->GetFormID(), t, dur, fin, clip)) clip = nullptr;

		const auto cls = SovereignFSM::ClassifyWeapon(a_actor);
		if (!a_isBash && st.isLimbSwing) {
			if (!clip || !SoundsItself(*clip)) PlaySoundByFormID(kSndSwingUnarmed, a_actor, WeaponPos(a_actor), 1.0f);
		} else if (!a_isBash && !(clip && SoundsItself(*clip))) {
			auto* eq = a_actor->GetEquippedObject(false);
			auto* w = eq ? eq->As<RE::TESObjectWEAP>() : nullptr;
			auto* own = w ? w->attackSound : nullptr;
			const bool two = cls == WeaponClassId::kGreatsword2H || cls == WeaponClassId::kHeavy2H;
			const RE::FormID id = cls == WeaponClassId::kUnarmed ? kSndSwingUnarmed : (two || st.isHeavySwing) ? kSndSwing2H : st.isShieldSwing ? kSndSwingBlunt : cls == WeaponClassId::kAxeMace1H ? kSndSwingBlunt : kSndSwingBlade;
			PlaySoundDescriptor(own && !st.isShieldSwing ? own : RE::TESForm::LookupByID<RE::BGSSoundDescriptorForm>(id), WeaponPos(a_actor), a_actor->Get3D(), 1.0f);
		}
		// A shield charge is ours alone (EvaluateActorSwing): Precision would book it as a blow of the left hand
		if (!_precisionActive.load(std::memory_order_relaxed) || st.isShieldSwing || st.isLimbSwing) return;

		// Keep the blade live for exactly as long as the clip's window lasts in real time, whatever the playback speed
		const float live = clip ? std::clamp(SovereignPoseDriver::Get().RealTimeTo(a_actor->GetFormID(),
			a_actor->IsPlayerRef() && !a_isBash && GetSettings().multiHit ? Blows::Current(Blows::Of(*clip), t).end : clip->activeEnd) + 0.05f, 0.08f, 0.60f) : 0.22f;
		DispatchGraphEvent(a_actor, "Collision_AttackStart", "");
		if (a_isBash && SovereignFSM::HasShield(a_actor)) {
			DispatchGraphEvent(a_actor, "Collision_Add", std::format("node(SHIELD)|id(1)|duration({:.2f})|NoRecoil", live).c_str());
		} else if (cls == WeaponClassId::kUnarmed) {
			for (const auto& [node, id] : { std::pair{ "NPC R Hand [RHnd]", 1 }, std::pair{ "NPC L Hand [LHnd]", 2 } }) {
				DispatchGraphEvent(a_actor, "Collision_Add", std::format("node({})|id({})|radius(14)|length(24)|duration({:.2f})|NoRecoil", node, id, live).c_str());
			}
		} else {
			DispatchGraphEvent(a_actor, "Collision_Add", std::format("node(WEAPON)|id(1)|duration({:.2f})|NoRecoil|LengthMult(1.08)|RadiusMult(1.15)", live).c_str());
			if (cls == WeaponClassId::kDualWield) DispatchGraphEvent(a_actor, "Collision_Add", std::format("node(SHIELD)|id(2)|duration({:.2f})|NoRecoil|LengthMult(1.08)|RadiusMult(1.15)", live).c_str());
		}
	}

	bool SovereignHitEngine::Unreported(RE::FormID a_attacker)
	{
		std::scoped_lock l(_bladeLock);
		const auto       it = _silent.find(a_attacker);
		return it != _silent.end() && it->second >= _kSilent;
	}

	void SovereignHitEngine::OnSwingWindowEnd(RE::Actor* a_actor)
	{
		if (!a_actor) return;
		bool owed = false, leave = false;
		{
			std::scoped_lock l(_bladeLock);
			_prevBlades.erase(a_actor->GetFormID());
			owed = _owed.erase(a_actor->GetFormID()) > 0;
			if (_silent.size() > 200) _silent.clear();
			leave = owed && ++_silent[a_actor->GetFormID()] == _kSilent;
		}
		if (leave) {
			const auto* pc = RE::PlayerCharacter::GetSingleton();
			auto*       root = a_actor->Get3D();
			logger::warn("SovereignHitEngine: Precision does not report the blows of {:08X} that go through the player, so the built-in blade decides for this one (weapon node {}, same cell {}, scale {:.2f}, killmove {})",
				a_actor->GetFormID(), root && root->GetObjectByName("WEAPON"), pc && pc->GetParentCell() == a_actor->GetParentCell(), a_actor->GetScale(), a_actor->IsInKillMove());
		}
		if (owed && !_precisionProven.load(std::memory_order_relaxed) && ++_precisionSilent >= 3) {
			_precisionActive.store(false, std::memory_order_release);
			logger::warn("SovereignHitEngine: Precision is installed but does not report a single blow (switched off in its menu?). The built-in hit detection takes over");
			DispatchGraphEvent(a_actor, "Collision_AttackEnd", "");
		}
		if (_precisionActive.load(std::memory_order_relaxed)) {
			// This ends every blade of the actor. Never send Collision_Remove with an id: if that blade is already gone while another one
			// (the game's own, or another mod's) is still there, Precision 2.0.6 erases past the end of its list and takes the game down.
			DispatchGraphEvent(a_actor, "Collision_AttackEnd", "");
		}
		ClearActorAttackData(a_actor);
		a_actor->AsActorState()->actorState1.meleeAttackState = RE::ATTACK_STATE_ENUM::kNone;
	}

	namespace
	{
		// Another mod's dodge, a ghost, a jump or a killmove: Precision lets blows pass then, and so do we
		bool Untouched(RE::PlayerCharacter* a_player)
		{
			if (a_player->IsGhost() || a_player->IsInKillMove()) {
				static int said = 0;
				if (said < 5) {
					++said;
					logger::info("SovereignHitEngine: a blow goes through the player, who cannot be hit (ghost {}, killmove {})", a_player->IsGhost(), a_player->IsInKillMove());
				}
				return true;
			}
			return a_player->IsInMidair();
		}
	}

	// Built-in sweep. Without Precision it is the hit detection. With Precision it only covers the player's chosen target at the
	// moment of impact, so "I swung right at him" never turns into a silent miss. Enemies get no such help.
	void SovereignHitEngine::EvaluateActorSwing(RE::Actor* a_attacker, RE::PlayerCharacter* a_player)
	{
		if (!a_attacker || a_attacker->IsDead()) return;
		const auto st = SovereignFSM::Get().GetStateCopy(a_attacker->GetFormID());
		if (!st.hitWindowActive) return;
		const bool player = a_attacker->IsPlayerRef();
		const bool precision = _precisionActive.load(std::memory_order_relaxed) && !st.isShieldSwing && !st.isLimbSwing && (player || !Unreported(a_attacker->GetFormID()));
		const bool watch = precision && !player;  // Precision's to decide, our blade only looks on: it can lose sight of a single enemy without a word

		float           t = 0.0f, dur = 0.0f;
		bool            fin = false;
		const ClipData* clip = nullptr;
		if (!SovereignPoseDriver::Get().GetPlaybackStatus(a_attacker->GetFormID(), t, dur, fin, clip) || !clip) return;
		const float blowAt = player && !st.isBashSwing && GetSettings().multiHit ? Blows::Current(Blows::Of(*clip), t).impact : clip->impactTime;
		const bool  impactNow = t >= blowAt + 0.03f;
		if (precision && !watch && !impactNow) return;

		const auto  a = a_attacker->GetPosition();
		const float yaw = a_attacker->data.angle.z;
		const auto  cls = SovereignFSM::ClassifyWeapon(a_attacker);
		const float blade = cls == WeaponClassId::kUnarmed ? 14.0f : std::max(30.0f, clip->refBlade);
		RE::NiPoint3 hilt = a + RE::NiPoint3{ 0.0f, 0.0f, 92.0f }, tip = hilt + RE::NiPoint3{ std::sin(yaw) * blade, std::cos(yaw) * blade, 0.0f };
		if (auto* root = a_attacker->Get3D()) {
			if (auto* n = root->GetObjectByName(cls == WeaponClassId::kUnarmed ? "NPC R Hand [RHnd]" : "WEAPON")) {
				const auto& w = n->world;
				hilt = w.translate;
				tip = hilt + RE::NiPoint3{ w.rotate.entry[0][1], w.rotate.entry[1][1], w.rotate.entry[2][1] } * blade;
			}
			if (auto* n = st.isShieldSwing ? root->GetObjectByName("SHIELD") : nullptr) {  // the disc, as a line through its middle
				const auto&        w = n->world;
				const RE::NiPoint3 up{ w.rotate.entry[0][1], w.rotate.entry[1][1], w.rotate.entry[2][1] };
				hilt = w.translate - up * 16.0f;
				tip = w.translate + up * 16.0f;
			}
		}
		PrevBladeSeg prev{};
		{
			std::scoped_lock l(_bladeLock);
			auto& slot = _prevBlades[a_attacker->GetFormID()];
			prev = slot.valid ? slot : PrevBladeSeg{ hilt, tip, true };
			slot = PrevBladeSeg{ hilt, tip, true };
		}

		const auto check = [&](RE::Actor* tgt) {
			if (!tgt || tgt == a_attacker || tgt->IsDead() || !tgt->Is3DLoaded() || st.hitTargetsThisSwing.contains(tgt->GetFormID())) return;
			if (player ? (tgt->IsPlayerTeammate() || !tgt->IsHostileToActor(a_attacker)) : tgt != a_player) return;
			const auto  b = tgt->GetPosition();
			const float dist = std::hypot(b.x - a.x, b.y - a.y);
			if (std::abs(b.z - a.z) > 105.0f || dist > 240.0f) return;
			const float off = std::abs(Wrap(std::atan2(b.x - a.x, b.y - a.y) - yaw));
			const auto  mid = (a + b) * 0.5f + RE::NiPoint3{ 0.0f, 0.0f, 92.0f };
			const bool  chosen = player && tgt->GetFormID() == st.lockedTargetID;

			if (st.isShieldSwing && off > 55.0f * kDeg) return;
			if (st.isLimbSwing) {  // no blade to follow: where the foot or fist lands was measured in the clip
				if (impactNow && dist <= clip->maxReach + 15.0f && off <= (std::abs(clip->strikeYawDeg) + 40.0f) * kDeg && SovereignFSM::Get().RegisterSwingHit(a_attacker->GetFormID(), tgt->GetFormID())) {
					ResolveMeleeContact(a_attacker, tgt, mid, {});
				}
				return;
			}
			if (st.isBashSwing) {
				if (impactNow && dist <= 125.0f && off <= 60.0f * kDeg && SovereignFSM::Get().RegisterSwingHit(a_attacker->GetFormID(), tgt->GetFormID())) {
					ResolveBashContact(a_attacker, tgt, mid, false);
				}
				return;
			}
			RE::NiPoint3 lo = b + RE::NiPoint3{ 0.0f, 0.0f, 38.0f }, hi = b + RE::NiPoint3{ 0.0f, 0.0f, 114.0f };
			float        best = 9999.0f;
			RE::NiPoint3 contact = mid;
			for (int s = 0; s <= 3; ++s) {
				const float  u = static_cast<float>(s) / 3.0f;
				RE::NiPoint3 m{};
				const float  d = SegSegDist3D(prev.hilt + (hilt - prev.hilt) * u, prev.tip + (tip - prev.tip) * u, lo, hi, m);
				if (d < best) {
					best = d;
					contact = m;
				}
			}
			if (watch) {
				// Well inside the body, and nobody untouchable: that is passed over on purpose
				if (best <= 14.0f && !SovereignFSM::Get().IsInIFrames(0x14) && !Untouched(a_player)) {
					std::scoped_lock l(_bladeLock);
					_owed.insert(a_attacker->GetFormID());
				}
				return;
			}
			// The chosen target within the clip's measured reach and in front counts at the impact frame
			const bool inReach = chosen && impactNow && dist <= clip->maxReach + 12.0f && off <= (std::abs(clip->strikeYawDeg) + 40.0f) * kDeg;
			if ((precision && !chosen) || (best > (chosen ? 44.0f : 30.0f) && !inReach)) return;
			if (!SovereignFSM::Get().RegisterSwingHit(a_attacker->GetFormID(), tgt->GetFormID())) return;
			ResolveMeleeContact(a_attacker, tgt, best < 60.0f ? contact : mid, (tip - prev.tip) * 60.0f);
		};

		if (!player) {
			check(a_player);
			return;
		}
		if (auto* pl = RE::ProcessLists::GetSingleton()) {
			for (auto& h : pl->highActorHandles) {
				auto p = h.get();
				check(p.get());
			}
		}
	}

	void SovereignHitEngine::Tick(RE::PlayerCharacter* a_player, float)
	{
		if (!a_player || !ClipBank::Get().IsLoaded()) return;
		EvaluateActorSwing(a_player, a_player);
		if (auto* pl = RE::ProcessLists::GetSingleton()) {
			for (auto& h : pl->highActorHandles) {
				auto p = h.get();
				if (p && p.get() != a_player && SovereignPoseDriver::Get().IsActorControlled(p->GetFormID())) EvaluateActorSwing(p.get(), a_player);
			}
		}
	}
}
