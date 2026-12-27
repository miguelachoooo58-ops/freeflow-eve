#include "sovereign/SovereignPoseDriver.h"
#include "sovereign/AimAssist.h"
#include "sovereign/Feel.h"
#include "Config.h"
#include "sovereign/WorldProbe.h"
#include "sovereign/WorldTime.h"
#include "sovereign/GameText.h"
#include "sovereign/PlayerFacing.h"
#include "sovereign/SovereignEngine.h"
#include "sovereign/SovereignHitEngine.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace TPC::Sovereign
{
	namespace
	{
		constexpr float kHavokToSkyrim = 69.99125f;
		constexpr float kSkyrimToHavok = 1.0f / kHavokToSkyrim;
		constexpr float kPi            = 3.14159265358979323846f;
		constexpr float kTwoPi         = 6.28318530717958647692f;

		float WrapRad(float a)
		{
			while (a > kPi) a -= kTwoPi;
			while (a < -kPi) a += kTwoPi;
			return a;
		}

		// Quaternion log-map: converts unit quaternion q (xyzw) to axis-angle vector (rad)
		void QuatToAxisAngle(const float q[4], float out[3])
		{
			float qx = q[0], qy = q[1], qz = q[2], qw = q[3];
			if (qw < 0.0f) { qx = -qx; qy = -qy; qz = -qz; qw = -qw; }
			const float sinHalf = std::sqrt(qx*qx + qy*qy + qz*qz);
			if (sinHalf < 1e-5f) {
				out[0] = 2.0f * qx;
				out[1] = 2.0f * qy;
				out[2] = 2.0f * qz;
			} else {
				const float angle = 2.0f * std::atan2(sinHalf, std::clamp(qw, -1.0f, 1.0f));
				const float s = angle / sinHalf;
				out[0] = qx * s;
				out[1] = qy * s;
				out[2] = qz * s;
			}
		}

		// Quaternion exp-map: converts axis-angle vector (rad) to unit quaternion (xyzw)
		void AxisAngleToQuat(const float aa[3], float out[4])
		{
			const float angle = std::sqrt(aa[0]*aa[0] + aa[1]*aa[1] + aa[2]*aa[2]);
			if (angle < 1e-5f) {
				out[0] = 0.5f * aa[0];
				out[1] = 0.5f * aa[1];
				out[2] = 0.5f * aa[2];
				out[3] = 1.0f;
			} else {
				const float half = 0.5f * angle;
				const float s = std::sin(half) / angle;
				out[0] = aa[0] * s;
				out[1] = aa[1] * s;
				out[2] = aa[2] * s;
				out[3] = std::cos(half);
			}
			const float inv = 1.0f / std::max(1e-6f, std::sqrt(out[0]*out[0] + out[1]*out[1] + out[2]*out[2] + out[3]*out[3]));
			out[0] *= inv; out[1] *= inv; out[2] *= inv; out[3] *= inv;
		}

		// Exact mathematical half-life critically-damped spring decay (C1-continuous!):
		// f(t) = (1 + w*t)*exp(-w*t) reaches 0.50 at w*t = 1.67834699
		inline float DecaySpring(float x0, float v0, float t, float halfLife)
		{
			const float hl = std::max(0.03f, halfLife);
			const float w = 1.678347f / hl;
			const float e = std::exp(-w * t);
			return e * (x0 + (v0 + w * x0) * t);
		}

		// Binary-verified hkbGeneratorOutput track extractor (verified from MISLocomotion.dll 0x18006A4A0!)
		RE::hkQsTransform* GetValidatedQsTrack(
			RE::hkbGeneratorOutput& a_output,
			RE::hkbGeneratorOutput::StandardTracks a_trackId,
			std::int32_t& a_outCount)
		{
			a_outCount = 0;
			auto* tracks = a_output.tracks;
			if (!tracks) return nullptr;
			const std::int32_t numTracks = tracks->masterHeader.numTracks;
			const std::int32_t numBytes = tracks->masterHeader.numBytes;
			const std::int32_t tid = static_cast<std::int32_t>(a_trackId);
			if (numTracks < 3 || numTracks > 128 || tid < 0 || tid >= numTracks) return nullptr;
			const std::int32_t headerEnd = (numTracks + 1) * 16;
			if (numBytes < headerEnd || numBytes > 0x2000000) return nullptr;

			const auto& hdr = tracks->trackHeaders[tid];
			if (hdr.type != RE::hkbGeneratorOutput::TrackType::kQsTransform) return nullptr;
			if (hdr.elementSizeBytes != static_cast<std::int16_t>(sizeof(RE::hkQsTransform))) return nullptr;
			if (hdr.numData <= 0 || hdr.numData > 512) return nullptr;
			if (hdr.dataOffset < headerEnd) return nullptr;
			const std::int32_t endByte = static_cast<std::int32_t>(hdr.dataOffset) +
			                             static_cast<std::int32_t>(hdr.numData) * static_cast<std::int32_t>(sizeof(RE::hkQsTransform));
			if (endByte > numBytes) return nullptr;

			a_outCount = hdr.numData;
			return reinterpret_cast<RE::hkQsTransform*>(
				reinterpret_cast<std::uint8_t*>(tracks) + hdr.dataOffset);
		}

		// Collision-aware Havok Character Controller velocity override table!
		// Hooks bhkCharProxyController[1]:0x07 and bhkCharRigidBodyController[0]:0x07 (verified on 1.6.1170!)
		struct VelOverride
		{
			float vxHavok{ 0.0f };
			float vyHavok{ 0.0f };
			bool  additive{ false };
			std::chrono::steady_clock::time_point expires{};
			int  used{ 0 };  // how often the game has asked for it
			std::uint32_t spared{ 0 };  // what the game wanted to save on this body, see SimulationHook
		};
		std::mutex g_velLock;
		std::unordered_map<RE::bhkCharacterController*, VelOverride> g_velOverrides;

		using VelocityFn = void (*)(RE::bhkCharacterController*, const RE::hkVector4&);
		VelocityFn g_origProxyVel{ nullptr };
		VelocityFn g_origRigidVel{ nullptr };

		RE::hkVector4 ApplyVelOverride(RE::bhkCharacterController* a_ctrl, const RE::hkVector4& a_vel)
		{
			if (!a_ctrl) return a_vel;
			std::scoped_lock l(g_velLock);
			auto it = g_velOverrides.find(a_ctrl);
			if (it == g_velOverrides.end()) return a_vel;
			if (std::chrono::steady_clock::now() > it->second.expires) {
				g_velOverrides.erase(it);
				return a_vel;
			}
			++it->second.used;
			alignas(16) float v[4]{};
			_mm_store_ps(v, a_vel.quad);
			if (it->second.additive) {
				return RE::hkVector4(v[0] + it->second.vxHavok, v[1] + it->second.vyHavok, v[2], v[3]);
			}
			// Replace horizontal velocity with Sovereign root motion / warp / 8-way dodge while preserving gravity v[2]!
			return RE::hkVector4(it->second.vxHavok, it->second.vyHavok, v[2], v[3]);
		}

		std::atomic<RE::bhkCharacterController*> g_playerCtrl{ nullptr };
		std::atomic<std::int64_t>                g_guardUntil{ 0 };  // steady_clock ticks
		std::atomic<int>                         g_guardHits{ 0 };
		std::atomic<std::int64_t>                g_jumpUntil{ 0 };

		std::int64_t NowTicks() { return std::chrono::steady_clock::now().time_since_epoch().count(); }

		// Around a slow-motion beat the player may not leave the ground or exceed a sprint, whatever the solver came up with
		RE::hkVector4 GuardVelocity(RE::bhkCharacterController* a_c, const RE::hkVector4& a_v)
		{
			if (a_c != g_playerCtrl.load(std::memory_order_relaxed) || NowTicks() > g_guardUntil.load(std::memory_order_relaxed)) return a_v;
			// A jump the player asked for may of course leave the ground
			if (a_c->wantState == RE::hkpCharacterStateType::kJumping || a_c->context.currentState == RE::hkpCharacterStateType::kJumping) {
				g_jumpUntil.store(NowTicks() + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::milliseconds(1200)).count(), std::memory_order_relaxed);
			}
			const bool jumping = NowTicks() < g_jumpUntil.load(std::memory_order_relaxed);
			alignas(16) float v[4]{};
			_mm_store_ps(v, a_v.quad);
			constexpr float kMaxFlat = 680.0f * kSkyrimToHavok, kMaxUp = 170.0f * kSkyrimToHavok;  // above every dodge, lunge and counter
			const float flat = std::hypot(v[0], v[1]), k = flat > kMaxFlat ? kMaxFlat / flat : 1.0f;
			if (k == 1.0f && (jumping || v[2] <= kMaxUp)) return a_v;
			g_guardHits.fetch_add(1, std::memory_order_relaxed);
			return RE::hkVector4(v[0] * k, v[1] * k, jumping ? v[2] : std::min(v[2], kMaxUp), v[3]);
		}

		void ProxyVelHook(RE::bhkCharacterController* a_c, const RE::hkVector4& a_v)
		{
			g_origProxyVel(a_c, GuardVelocity(a_c, ApplyVelOverride(a_c, a_v)));
		}

		void RigidVelHook(RE::bhkCharacterController* a_c, const RE::hkVector4& a_v)
		{
			g_origRigidVel(a_c, GuardVelocity(a_c, ApplyVelOverride(a_c, a_v)));
		}

		// Here the game decides how thoroughly somebody is simulated. Those who stand and wait may get next to nothing, and a body that is not
		// simulated never asks for a speed. Whoever is in the middle of one of our moves is simulated in full.
		struct SimulationHook
		{
			static void thunk(RE::Actor* a_this, RE::bhkCharacterController& a_ctrl)
			{
				func(a_this, a_ctrl);
				using F = RE::CHARACTER_FLAGS;
				constexpr auto kSpared = static_cast<std::uint32_t>(F::kNoSim) | static_cast<std::uint32_t>(F::kFarAway) | static_cast<std::uint32_t>(F::kQuickSimulate);
				const auto has = a_ctrl.flags.underlying() & kSpared;
				if (!has) return;
				std::scoped_lock l(g_velLock);
				const auto it = g_velOverrides.find(&a_ctrl);
				if (it == g_velOverrides.end() || it->second.additive || std::chrono::steady_clock::now() > it->second.expires) return;
				it->second.spared |= has;
				a_ctrl.flags.reset(F::kNoSim, F::kFarAway, F::kQuickSimulate);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		int TimesTaken(RE::bhkCharacterController* a_ctrl)
		{
			std::scoped_lock l(g_velLock);
			const auto it = g_velOverrides.find(a_ctrl);
			return it != g_velOverrides.end() ? it->second.used : 0;
		}

		void PublishOverrideInternal(RE::bhkCharacterController* a_ctrl, float a_vxSkyrim, float a_vySkyrim, bool a_additive, float a_ttlSec)
		{
			if (!a_ctrl) return;
			// Safety clamp to realistic human sprint/lunge envelope (max 620 u/s ~ 8.8 m/s)
			const float spd = std::hypot(a_vxSkyrim, a_vySkyrim);
			float vx = a_vxSkyrim;
			float vy = a_vySkyrim;
			if (spd > 620.0f) {
				const float s = 620.0f / spd;
				vx *= s;
				vy *= s;
			}
			const auto exp = std::chrono::steady_clock::now() +
				std::chrono::milliseconds(static_cast<int>(std::clamp(a_ttlSec * 1000.0f, 30.0f, 250.0f)));
			std::scoped_lock l(g_velLock);
			auto& o = g_velOverrides[a_ctrl];
			o = VelOverride{ vx * kSkyrimToHavok, vy * kSkyrimToHavok, a_additive, exp, o.used, o.spared };
		}

		// How much ground a flanking attack may cover between two clip times: everything while both feet are free, next to nothing while
		// one is planted (TPC_Plant / TPC_Free, measured by ClipForge).
		float Travel(const ClipData& a_clip, float a_from, float a_to)
		{
			constexpr float kStep = 1.0f / 120.0f;
			float           sum = 0.0f;
			for (float t = a_from; t < a_to; t += kStep) {
				const float dt = std::min(kStep, a_to - t), mid = t + 0.5f * dt;
				float       g = 1.0f, plant = -1.0f;
				for (const auto& a : a_clip.annotations) {
					if (a.text == "TPC_Plant") plant = a.time;
					else if (a.text == "TPC_Free" && plant >= 0.0f) {
						const float x = std::clamp(std::max({ plant - mid, mid - a.time, 0.0f }) / 0.05f, 0.0f, 1.0f);
						g = std::min(g, 0.12f + 0.88f * x * x * (3.0f - 2.0f * x));
						plant = -1.0f;
					}
				}
				sum += g * dt;
			}
			return sum;
		}

		// Two AE callsites (63566+0x26, 63568+0x33C), one SE callsite (62625+0x26)
		struct ProcessPoseHookA
		{
			static void thunk(RE::BShkbAnimationGraph* a_graph, RE::hkbGeneratorOutput& a_output)
			{
				SovereignPoseDriver::Get().OnProcessPose(a_graph, a_output);
				func(a_graph, a_output);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct ProcessPoseHookB
		{
			static void thunk(RE::BShkbAnimationGraph* a_graph, RE::hkbGeneratorOutput& a_output)
			{
				SovereignPoseDriver::Get().OnProcessPose(a_graph, a_output);
				func(a_graph, a_output);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	SovereignPoseDriver& SovereignPoseDriver::Get()
	{
		static SovereignPoseDriver instance;
		return instance;
	}

	void SovereignPoseDriver::Install()
	{
		if (_installed) return;
		_installed = true;

		auto& trampoline = SKSE::GetTrampoline();
		if (REL::Module::IsAE()) {
			const std::uintptr_t siteA = REL::ID(63566).address() + 0x26;
			const std::uintptr_t siteB = REL::ID(63568).address() + 0x33C;
			ProcessPoseHookA::func = trampoline.write_call<5>(siteA, ProcessPoseHookA::thunk);
			ProcessPoseHookB::func = trampoline.write_call<5>(siteB, ProcessPoseHookB::thunk);
			logger::info("SovereignPoseDriver: hooked BShkbAnimationGraph::ProcessPose AE (63566+0x26 & 63568+0x33C)");
		} else if (REL::Module::IsSE()) {
			const std::uintptr_t siteA = REL::ID(62625).address() + 0x26;
			ProcessPoseHookA::func = trampoline.write_call<5>(siteA, ProcessPoseHookA::thunk);
			logger::info("SovereignPoseDriver: hooked BShkbAnimationGraph::ProcessPose SE (62625+0x26)");
		}
	}

	namespace
	{
		thread_local bool t_ownStep = false, t_notForGame = false;

		// Under a move of ours the game goes on with its own animation, unseen: walking, usually. Its steps must not be heard on top of ours.
		template <int N>
		struct StepHook
		{
			static RE::BSEventNotifyControl thunk(RE::BSTEventSink<RE::BSAnimationGraphEvent>* a_this, const RE::BSAnimationGraphEvent* a_event, RE::BSTEventSource<RE::BSAnimationGraphEvent>* a_source)
			{
				if (t_notForGame) return RE::BSEventNotifyControl::kContinue;
				if (!t_ownStep && a_event && a_event->holder && a_event->tag.c_str() && std::string_view(a_event->tag.c_str()).starts_with("Foot") &&
					SovereignPoseDriver::Get().OwnsWholeBody(a_event->holder->GetFormID())) {
					return RE::BSEventNotifyControl::kContinue;
				}
				return func(a_this, a_event, a_source);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void SovereignPoseDriver::TellOthers(RE::Actor* a_actor, const char* a_tag, const char* a_payload)
	{
		if (!Get()._motionHooksInstalled) return;  // nothing would keep it from the game
		const bool before = std::exchange(t_notForGame, true);
		SovereignHitEngine::DispatchGraphEvent(a_actor, a_tag, a_payload);
		t_notForGame = before;
	}

	void SovereignPoseDriver::InstallMotionHooks()
	{
		if (_motionHooksInstalled) return;
		_motionHooksInstalled = true;
		REL::Relocation<std::uintptr_t> proxy{ RE::VTABLE_bhkCharProxyController[1] };
		REL::Relocation<std::uintptr_t> rigid{ RE::VTABLE_bhkCharRigidBodyController[0] };
		if (proxy.address() && rigid.address()) {
			g_origProxyVel = reinterpret_cast<VelocityFn>(proxy.write_vfunc(0x07, ProxyVelHook));
			g_origRigidVel = reinterpret_cast<VelocityFn>(rigid.write_vfunc(0x07, RigidVelHook));
			REL::Relocation<std::uintptr_t> character{ RE::VTABLE_Character[0] };
			SimulationHook::func = character.write_vfunc(0x0AF, SimulationHook::thunk);  // UpdateCharacterControllerSimulationSettings
			REL::Relocation<std::uintptr_t> npcSteps{ RE::VTABLE_Character[2] }, playerSteps{ RE::VTABLE_PlayerCharacter[2] };
			StepHook<0>::func = npcSteps.write_vfunc(0x01, StepHook<0>::thunk);
			StepHook<1>::func = playerSteps.write_vfunc(0x01, StepHook<1>::thunk);
			logger::info("SovereignPoseDriver: hooked Havok bhkCharacterController SetLinearVelocityImpl (portable SE/AE)");
		}
	}

	namespace
	{
		// The game does not work out a new pose for everybody in every frame: for others than the player it makes one now and then and glides
		// from one to the next (bAnimInterpEnable). A wind-up of half a second is then a handful of poses. While somebody fights us, everybody
		// gets one per frame; afterwards the setting is what it was.
		void EveryFrame(bool a_on)
		{
			static bool found = false, taken = false;
			static RE::Setting* rate = nullptr;
			if (!found) {
				found = true;
				auto*      ini = RE::INISettingCollection::GetSingleton();
				const auto num = [&](const char* a_name) {
					const auto* s = ini ? ini->GetSetting(a_name) : nullptr;
					return s ? s->data.f : -1.0f;
				};
				rate = ini ? ini->GetSetting("bAnimInterpEnable:Animation") : nullptr;
				logger::info("Animation rate of others: spread out {}, near {:.0f}, far {:.0f}, every {:.3f} to {:.3f} s, seen within {:.3f} s", rate ? (rate->data.b ? "on" : "off") : "MISSING",
					num("fAnimInterpNearDist:Animation"), num("fAnimInterpFarDist:Animation"), num("fAnimInterpMinTime:Animation"), num("fAnimInterpMaxTime:Animation"), num("fMaxFrameCounterDifferenceToConsiderVisible:Animation"));
			}
			if (!rate) return;
			if (a_on && rate->data.b) {
				rate->data.b = false;
				taken = true;
			} else if (!a_on && taken) {
				rate->data.b = true;
				taken = false;
			}
		}
	}

	// The game can also leave a body out altogether. If that happens to somebody on screen who is busy with one of our moves, it is asked to
	// carry on, and only until the move is over.
	void SovereignPoseDriver::KeepPosing(RE::Actor* a_actor, Slot& a_slot)
	{
		auto& flags = a_actor->GetActorRuntimeData().boolFlags;
		if (flags.none(RE::Actor::BOOL_FLAGS::kShouldAnimGraphUpdate)) ++a_slot.unposedNotDue;
		if (a_slot.forced) {
			++a_slot.pushed;
			return;
		}
		if (flags.any(RE::Actor::BOOL_FLAGS::kForceAnimGraphUpdate)) return;  // somebody else's
		flags.set(RE::Actor::BOOL_FLAGS::kForceAnimGraphUpdate);
		a_slot.forced = true;
	}

	void SovereignPoseDriver::LetGo(Slot& a_slot)
	{
		if (!a_slot.forced) return;
		a_slot.forced = false;
		if (auto* a = RE::TESForm::LookupByID<RE::Actor>(a_slot.formID)) a->GetActorRuntimeData().boolFlags.reset(RE::Actor::BOOL_FLAGS::kForceAnimGraphUpdate);
	}

	void SovereignPoseDriver::HandBackUpdates()
	{
		std::scoped_lock l(_lock);
		for (auto& [_, s] : _slots) LetGo(s);
		EveryFrame(false);
		_fightSec = 0.0f;
	}

	void SovereignPoseDriver::ClearAll()
	{
		HandBackUpdates();
		{
			std::scoped_lock l(_lock);
			_slots.clear();
		}
		{
			std::scoped_lock vl(g_velLock);
			g_velOverrides.clear();
		}
	}

	void SovereignPoseDriver::PruneStaleActors()
	{
		std::scoped_lock l(_lock);
		for (auto it = _slots.begin(); it != _slots.end();) {
			if (it->first == 0x14) { ++it; continue; }
			auto* form = RE::TESForm::LookupByID(it->first);
			auto* act = form ? form->As<RE::Actor>() : nullptr;
			if (act && act->Is3DLoaded() && it->second.dying && std::chrono::steady_clock::now() - it->second.lastWallTick < std::chrono::seconds(1)) { ++it; continue; }
			if (!act || act->IsDead() || !act->Is3DLoaded()) {
				LetGo(it->second);
				it = _slots.erase(it);
			} else {
				++it;
			}
		}
	}

	SovereignPoseDriver::DriverStats SovereignPoseDriver::GetStats()
	{
		DriverStats st;
		st.installed = _installed;
		st.motionHooksInstalled = _motionHooksInstalled;
		st.tdmConnected = PlayerFacing::Get().TDMConnected();
		std::scoped_lock l(_lock);
		st.totalSlots = static_cast<std::uint32_t>(_slots.size());
		for (const auto& [_, slot] : _slots) {
			if (slot.active) ++st.activeSlots;
		}
		return st;
	}

	// If the game skips pose updates for somebody who is on screen, his moves stutter however smooth the clip is. One line shows it.
	void SovereignPoseDriver::ReportGaps(Slot& a_slot)
	{
		if (a_slot.req.clip && a_slot.drawn >= 20 && a_slot.posed * 5 < a_slot.drawn * 4) {
			logger::info("Pose of {:08X} in {} updated in only {} of {} frames, {:.2f} s went by without one, {} gaps; left out {}, of them in view {}, marked not visible {}, not due {}, asked for {}", a_slot.formID, a_slot.req.clip->id, a_slot.posed, a_slot.drawn,
				a_slot.clock.aloneSec, a_slot.gaps, a_slot.unposed, a_slot.unposedInView, a_slot.unposedMarked, a_slot.unposedNotDue, a_slot.pushed);
		}
		a_slot.drawn = a_slot.posed = a_slot.gaps = a_slot.unposed = a_slot.unposedInView = a_slot.unposedMarked = a_slot.unposedNotDue = a_slot.pushed = 0;
	}

	namespace
	{
		bool Contains(const std::string& a_text, std::string_view a_lower)
		{
			return std::ranges::search(a_text, a_lower, [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == b; }).begin() != a_text.end();
		}

		bool IsRouteMark(const std::string& a_text) { return Contains(a_text, ".@sgv"); }
	}

	std::vector<std::string> SovereignPoseDriver::TakeRouteMarks(RE::FormID a_formID)
	{
		std::vector<std::string> out;
		std::scoped_lock         l(_lock);
		const auto               it = _slots.find(a_formID);
		if (it == _slots.end() || !it->second.active || !it->second.req.clip || it->second.routeTaken) return out;
		auto& s = it->second;
		// What comes after the window for the next attack has closed is the clean-up for a string that ended here
		float until = s.req.clip->recoveryEnd;
		for (const auto& a : s.req.clip->annotations) {
			if (Contains(a.text, "winclose")) until = std::max(until, a.time);
		}
		for (const auto& a : s.req.clip->annotations) {
			if (a.time > s.eventTime && a.time <= until && IsRouteMark(a.text)) out.push_back(a.text);
		}
		s.routeTaken = true;
		return out;
	}

	bool SovereignPoseDriver::OwnsWholeBody(RE::FormID a_formID)
	{
		std::scoped_lock l(_lock);
		const auto       it = _slots.find(a_formID);
		return it != _slots.end() && it->second.active && !it->second.req.upperBodyOnly && !it->second.req.gamePose;
	}

	void SovereignPoseDriver::PlayClip(RE::Actor* a_actor, const PosePlayRequest& a_req)
	{
		if (!a_actor || !a_req.clip) return;
		std::scoped_lock l(_lock);
		auto& slot = _slots[a_actor->GetFormID()];
		slot.formID = a_actor->GetFormID();
		ReportGaps(slot);
		slot.req = a_req;
		auto& r = slot.req;
		r.speed = std::clamp(r.speed, 0.15f, 3.0f);
		r.windupSpeed = std::clamp(r.windupSpeed, 0.2f, 3.0f);
		r.strikeSpeed = std::clamp(r.strikeSpeed, 0.2f, 3.0f);
		r.recoverSpeed = std::clamp(r.recoverSpeed, 0.2f, 3.0f);
		slot.active = true;
		slot.returningToVanilla = false;
		slot.dying = false;
		slot.fade.clip = nullptr;
		slot.clipFinished = false;
		slot.timeSec = std::clamp(r.startTime, 0.0f, std::max(0.0f, r.clip->duration));
		slot.motionTime = slot.timeSec;
		slot.eventTime = -1.0f;  // a mark on the very first frame counts too
		slot.routeTaken = false;
		slot.clock.Restart();
		slot.holdRemain = r.holdTime >= slot.timeSec ? std::max(0.0f, r.holdSec) : 0.0f;
		slot.lungeUsed = 0.0f;
		slot.kickAge = 0.0f;
		slot.progress = {};
		slot.measured = false;
		slot.sentX = slot.sentY = slot.ours = 0.0f;
		slot.roundSide = 0;
		slot.bodyYaw = a_actor->data.angle.z;
		slot.airborne = r.air;
		slot.airWeight = r.air ? 1.0f : 0.0f;
		slot.airVx = slot.airVy = 0.0f;
		if (r.air) {
			if (auto* ctrl = a_actor->GetCharController()) {
				alignas(16) float v[4]{};
				RE::hkVector4     hv{};
				ctrl->GetLinearVelocityImpl(hv);
				_mm_store_ps(v, hv.quad);
				slot.airVx = std::clamp(v[0] * kHavokToSkyrim, -620.0f, 620.0f);
				slot.airVy = std::clamp(v[1] * kHavokToSkyrim, -620.0f, 620.0f);
			}
		}
		slot.inertHalfLife = Feel::BlendHalfLife(r.blendHalfLife, GetSettings().animationSmoothing, r.blowSec);
		slot.inertializePending = true;
		slot.inertElapsed = 0.0f;
	}

	void SovereignPoseDriver::ReleaseToLocomotion(RE::Actor* a_actor, float a_halfLifeSec, bool a_keepClip)
	{
		if (!a_actor) return;
		std::scoped_lock l(_lock);
		auto it = _slots.find(a_actor->GetFormID());
		if (it == _slots.end() || !it->second.active) return;
		auto& slot = it->second;
		ReportGaps(slot);
		slot.active = false;
		slot.fade = slot.req;
		if (!a_keepClip || slot.req.gamePose) slot.fade.clip = nullptr;  // a clip that was not on screen has nothing to fade out
		slot.fadeLegs = slot.fadeArms = 0.0f;
		slot.req.clip = nullptr;
		slot.returningToVanilla = true;
		slot.inertHalfLife = slot.fadeHalf = std::clamp(a_halfLifeSec, 0.06f, 0.25f);
		slot.fadeSmoothing = 1.0f;
		if (a_keepClip) {  // whoever takes over right now has a timing of his own
			slot.fadeSmoothing = GetSettings().animationSmoothing;
			slot.inertHalfLife = Feel::BlendHalfLife(slot.fadeHalf, slot.fadeSmoothing, 0.0f);
		}
		slot.inertializePending = true;
		slot.inertElapsed = 0.0f;
		if (auto* ctrl = a_actor->GetCharController()) {
			std::scoped_lock vl(g_velLock);
			g_velOverrides.erase(ctrl);
		}
	}

	void SovereignPoseDriver::ForceReleaseImmediate(RE::Actor* a_actor)
	{
		if (!a_actor) return;
		{
			std::scoped_lock l(_lock);
			auto it = _slots.find(a_actor->GetFormID());
			if (it != _slots.end()) {
				auto& slot = it->second;
				slot.active = false;
				slot.req.clip = slot.fade.clip = nullptr;
				if (!slot.dying) slot.returningToVanilla = slot.inertActive = slot.inertializePending = false;
				slot.hitstopRemain = 0.0f;
			}
		}
		if (auto* ctrl = a_actor->GetCharController()) {
			std::scoped_lock vl(g_velLock);
			g_velOverrides.erase(ctrl);
		}
	}

	void SovereignPoseDriver::ShowGamePose(RE::Actor* a_actor, bool a_on)
	{
		if (!a_actor) return;
		std::scoped_lock l(_lock);
		auto it = _slots.find(a_actor->GetFormID());
		if (it == _slots.end() || !it->second.active || it->second.req.gamePose == a_on) return;
		it->second.req.gamePose = a_on;
		it->second.inertializePending = true;
		it->second.inertElapsed = 0.0f;
	}

	GuardHands SovereignPoseDriver::GameHands()
	{
		std::scoped_lock l(_lock);
		const auto it = _slots.find(0x14);
		return it != _slots.end() ? it->second.gameHands : GuardHands{};
	}

	void SovereignPoseDriver::PlayInPlace(RE::Actor* a_actor)
	{
		if (!a_actor) return;
		std::scoped_lock l(_lock);
		auto it = _slots.find(a_actor->GetFormID());
		if (it == _slots.end() || !it->second.active) return;
		it->second.req.extractRootMotion = false;
		it->second.steer = {};
		if (auto* ctrl = a_actor->GetCharController()) {
			std::scoped_lock vl(g_velLock);
			g_velOverrides.erase(ctrl);
		}
	}

	void SovereignPoseDriver::BlendIntoDeath(RE::Actor* a_actor)
	{
		if (!a_actor) return;
		{
			std::scoped_lock l(_lock);
			auto it = _slots.find(a_actor->GetFormID());
			if (it == _slots.end() || !it->second.hasPrevFinalPose) return;  // never touched by us: the game blends by itself
			auto& slot = it->second;
			if (!slot.active && !slot.returningToVanilla) return;
			slot.active = false;
			slot.req.clip = slot.fade.clip = nullptr;
			slot.returningToVanilla = slot.dying = slot.inertializePending = true;
			slot.inertHalfLife = 0.08f;
			slot.inertElapsed = 0.0f;
			slot.hitstopRemain = 0.0f;
		}
		if (auto* ctrl = a_actor->GetCharController()) {  // from here the death animation moves the body
			std::scoped_lock vl(g_velLock);
			g_velOverrides.erase(ctrl);
		}
	}

	void SovereignPoseDriver::EndDeathBlend(RE::FormID a_formID)
	{
		std::scoped_lock l(_lock);
		auto it = _slots.find(a_formID);
		if (it == _slots.end() || !it->second.dying) return;
		it->second.dying = it->second.returningToVanilla = it->second.inertActive = it->second.inertializePending = false;
	}

	void SovereignPoseDriver::TriggerHitstop(RE::Actor* a_actor, float a_durationSec)
	{
		if (!a_actor) return;
		std::scoped_lock l(_lock);
		auto it = _slots.find(a_actor->GetFormID());
		if (it != _slots.end()) it->second.hitstopRemain = std::max(it->second.hitstopRemain, a_durationSec);
	}

	void SovereignPoseDriver::TriggerHitSpring(RE::Actor* a_actor, float a_dirX, float a_dirY, float a_strength, float a_twist)
	{
		if (!a_actor) return;
		const float len = std::hypot(a_dirX, a_dirY);
		if (len < 1e-3f) return;
		// world push -> actor space (x right, y forward)
		const float yaw = a_actor->data.angle.z;
		const float dx = a_dirX / len, dy = a_dirY / len;
		const float ax = dx * std::cos(yaw) - dy * std::sin(yaw);
		const float ay = dx * std::sin(yaw) + dy * std::cos(yaw);
		// axis = up x push, so a positive angle leans the upright bone along the push
		const float axis[3] = { -ay, ax, 0.0f };
		std::scoped_lock l(_lock);
		auto& slot = _slots[a_actor->GetFormID()];
		slot.formID = a_actor->GetFormID();
		const float s = std::clamp(a_strength, 0.1f, 2.5f);
		for (int k = 0; k < 3; ++k) {
			slot.torso.v[k] = std::clamp(slot.torso.v[k] + axis[k] * 5.2f * s, -13.0f, 13.0f);
			slot.head.v[k] = std::clamp(slot.head.v[k] - axis[k] * 4.0f * s, -13.0f, 13.0f);  // the head lags, then whips after the torso
			slot.arms.v[k] = std::clamp(slot.arms.v[k] - axis[k] * 5.0f * s, -13.0f, 13.0f);
		}
		slot.torso.v[2] = std::clamp(slot.torso.v[2] + a_twist * 5.0f * s, -13.0f, 13.0f);
		slot.head.v[2] = std::clamp(slot.head.v[2] - a_twist * 2.5f * s, -13.0f, 13.0f);
		slot.springAge = 0.0f;
	}

	bool SovereignPoseDriver::IsActorControlled(RE::FormID a_formID)
	{
		std::scoped_lock l(_lock);
		auto it = _slots.find(a_formID);
		return it != _slots.end() && it->second.active;
	}

	bool SovereignPoseDriver::GetPlaybackStatus(
		RE::FormID a_formID, float& a_outTime, float& a_outDur, bool& a_outFinished, const ClipData*& a_outClip)
	{
		std::scoped_lock l(_lock);
		auto it = _slots.find(a_formID);
		if (it == _slots.end() || !it->second.active || !it->second.req.clip) return false;
		a_outTime = it->second.timeSec;
		a_outDur = it->second.req.clip->duration;
		a_outFinished = it->second.clipFinished;
		a_outClip = it->second.req.clip;
		return true;
	}

	namespace
	{
		float Ease(const PosePlayRequest& r, float a_time)
		{
			if (r.easeFrom >= 1.0f || r.easeFull <= 0.0f || a_time >= r.easeFull) return 1.0f;
			const float x = std::clamp(a_time / r.easeFull, 0.0f, 1.0f);
			return r.easeFrom + (1.0f - r.easeFrom) * x * x * (3.0f - 2.0f * x);
		}

		// Real seconds the windup needs between two clip times
		float WindupSpan(const PosePlayRequest& r, float a_from, float a_to)
		{
			a_from = std::max(0.0f, a_from);
			a_to = std::min(a_to, r.strikeStart);
			if (a_to <= a_from) return 0.0f;
			if (r.easeFrom >= 1.0f) return (a_to - a_from) / r.windupSpeed;
			const int   n = std::clamp(static_cast<int>((a_to - a_from) * 120.0f) + 1, 1, 400);
			const float h = (a_to - a_from) / static_cast<float>(n);
			float       sec = 0.0f;
			for (int i = 0; i < n; ++i) sec += h / (r.windupSpeed * Ease(r, a_from + h * (static_cast<float>(i) + 0.5f)));
			return sec;
		}
	}

	float SovereignPoseDriver::WindupSec(const PosePlayRequest& a_req) { return WindupSpan(a_req, a_req.startTime, a_req.strikeStart); }

	float SovereignPoseDriver::PhaseSpeed(const Slot& a_slot, float a_time)
	{
		const auto& r = a_slot.req;
		if (r.strikeEnd <= 0.0f) return r.speed;
		return a_time < r.strikeStart ? r.windupSpeed * Ease(r, a_time) : (a_time < r.strikeEnd ? r.strikeSpeed : r.recoverSpeed);
	}

	float SovereignPoseDriver::RealSpan(const Slot& a_slot, float a_from, float a_to)
	{
		if (a_to <= a_from) return 0.0f;
		const auto& r = a_slot.req;
		float       sec = 0.0f;
		if (r.strikeEnd <= 0.0f) {
			sec = (a_to - a_from) / r.speed;
		} else {
			const auto part = [&](float lo, float hi, float spd) { return std::max(0.0f, std::min(a_to, hi) - std::max(a_from, lo)) / spd; };
			sec = WindupSpan(r, a_from, a_to) + part(r.strikeStart, r.strikeEnd, r.strikeSpeed) + part(r.strikeEnd, 1e6f, r.recoverSpeed);
		}
		if (a_slot.holdRemain > 0.0f && r.holdTime <= a_to) sec += a_slot.holdRemain;
		return sec;
	}

	float SovereignPoseDriver::RealTimeTo(RE::FormID a_formID, float a_clipTime)
	{
		std::scoped_lock l(_lock);
		auto it = _slots.find(a_formID);
		if (it == _slots.end() || !it->second.active) return 0.0f;
		return RealSpan(it->second, it->second.timeSec, a_clipTime) + it->second.hitstopRemain;
	}

	void SovereignPoseDriver::RetimeImpact(RE::FormID a_formID, float a_sec)
	{
		std::scoped_lock l(_lock);
		auto it = _slots.find(a_formID);
		if (it == _slots.end() || !it->second.active) return;
		auto& s = it->second;
		if (s.req.holdTime < 0.0f || s.timeSec > s.req.holdTime + 0.03f) return;
		s.holdRemain = 0.0f;
		s.holdRemain = std::clamp(a_sec - RealSpan(s, s.timeSec, s.req.impactTime), 0.0f, 1.5f);
	}

	float SovereignPoseDriver::FreeFootTime(const PosePlayRequest& a_req)
	{
		const auto& c = *a_req.clip;
		return Travel(c, a_req.startTime, a_req.strikeStart) / std::max(0.2f, a_req.windupSpeed) +
		       Travel(c, a_req.strikeStart, a_req.impactTime) / std::max(0.2f, a_req.strikeSpeed) + 0.5f * a_req.holdSec;
	}

	void SovereignPoseDriver::PublishAdditiveVelocity(RE::Actor* a_actor, float a_vxSkyrim, float a_vySkyrim, float a_ttlSec)
	{
		if (!a_actor) return;
		if (auto* ctrl = a_actor->GetCharController()) {
			PublishOverrideInternal(ctrl, a_vxSkyrim, a_vySkyrim, true, a_ttlSec);
		}
	}

	bool SovereignPoseDriver::Velocity(RE::Actor* a_actor, float& a_vx, float& a_vy)
	{
		auto* ctrl = a_actor ? a_actor->GetCharController() : nullptr;
		if (!ctrl) return false;
		RE::hkVector4 v{};
		ctrl->GetLinearVelocityImpl(v);
		alignas(16) float is[4]{};
		_mm_store_ps(is, v.quad);
		a_vx = is[0] * kHavokToSkyrim;
		a_vy = is[1] * kHavokToSkyrim;
		return std::isfinite(a_vx) && std::isfinite(a_vy);
	}

	std::string SovereignPoseDriver::MotionState(RE::Actor* a_actor)
	{
		auto* ctrl = a_actor ? a_actor->GetCharController() : nullptr;
		if (!ctrl) return "no controller";
		RE::hkVector4 v{};
		ctrl->GetLinearVelocityImpl(v);
		std::string more;
		{
			auto& self = Get();
			std::scoped_lock l(self._lock);
			if (const auto it = self._slots.find(a_actor->GetFormID()); it != self._slots.end()) more = std::format(", carried {:.0f} units, put back {} times, blocked for {:.2f} s", it->second.progress.carried, it->second.progress.undone, it->second.progress.blockedSec);
		}
		alignas(16) float is[4]{};
		_mm_store_ps(is, v.quad);
		float want = -1.0f;
		int   used = 0;
		std::uint32_t spared = 0;
		{
			std::scoped_lock l(g_velLock);
			if (const auto it = g_velOverrides.find(ctrl); it != g_velOverrides.end()) {
				want = std::hypot(it->second.vxHavok, it->second.vyHavok) * kHavokToSkyrim;
				used = it->second.used;
				spared = it->second.spared;
			}
		}
		return std::format("speed wanted {:.0f}, taken {} times, real {:.0f}, in the air {}, spared {:X}, flags {:X}{}", want, used, std::hypot(is[0], is[1]) * kHavokToSkyrim, a_actor->IsInMidair(), spared, ctrl->flags.underlying(), more);
	}

	bool SovereignPoseDriver::Stuck(RE::FormID a_formID)
	{
		std::scoped_lock l(_lock);
		const auto it = _slots.find(a_formID);
		return it != _slots.end() && it->second.active && it->second.progress.Stuck();
	}

	void SovereignPoseDriver::Steer(RE::Actor* a_actor, float a_vx, float a_vy, float a_yaw, float a_sec)
	{
		if (!a_actor) return;
		std::scoped_lock l(_lock);
		auto it = _slots.find(a_actor->GetFormID());
		if (it != _slots.end() && it->second.active) it->second.steer = { true, a_vx, a_vy, a_yaw, a_sec };
	}

	void SovereignPoseDriver::GuardPlayerVelocity(float a_wallSec)
	{
		using namespace std::chrono;
		g_guardUntil.store(NowTicks() + duration_cast<steady_clock::duration>(duration<float>(a_wallSec)).count(), std::memory_order_relaxed);
	}

	// Writes a line whenever the player moved further in one frame than any clip, lunge or sprint can explain
	void SovereignPoseDriver::ProbePlayer(RE::PlayerCharacter* a_player, float a_dt)
	{
		static RE::NiPoint3 last{};
		static bool         have = false;
		static float        quiet = 0.0f;
		auto* ctrl = a_player->GetCharController();
		g_playerCtrl.store(ctrl, std::memory_order_relaxed);
		const auto pos = a_player->GetPosition();
		const auto d = pos - last;
		last = pos;
		quiet = std::max(0.0f, quiet - a_dt);
		const float flat = std::hypot(d.x, d.y);
		const int   clamps = g_guardHits.exchange(0, std::memory_order_relaxed);
		const bool  jump = have && flat < 1500.0f && (flat > std::max(9.0f, 900.0f * a_dt) || d.z > std::max(9.0f, 600.0f * a_dt));
		have = true;
		if ((!jump && clamps == 0) || quiet > 0.0f || !a_player->AsActorState()->IsWeaponDrawn()) return;
		float           t = 0.0f, dur = 0.0f;
		bool            fin = false;
		const ClipData* clip = nullptr;
		// Only our own movement is of interest: not a fast-travel flight, a teleport or another mod moving the player
		if (!GetPlaybackStatus(0x14, t, dur, fin, clip) && clamps == 0) return;
		quiet = 0.05f;
		alignas(16) float v[4]{};
		if (ctrl) {
			RE::hkVector4 hv{};
			ctrl->GetLinearVelocityImpl(hv);
			_mm_store_ps(v, hv.quad);
		}
		logger::warn("Player moved ({:.0f}, {:.0f}, {:.0f}) in {:.4f} s, velocity ({:.0f}, {:.0f}, {:.0f}), guard clamps {}, timescale {:.2f}, clip {} at {:.2f}",
			d.x, d.y, d.z, a_dt, v[0] * kHavokToSkyrim, v[1] * kHavokToSkyrim, v[2] * kHavokToSkyrim, clamps, RE::BSTimer::QGlobalTimeMultiplier(), clip ? clip->id : "-", t);
	}

	void SovereignPoseDriver::TickMotionMainThread(RE::PlayerCharacter* a_player, float a_dt)
	{
		if (a_dt <= 0.0001f) return;
		if (a_player) ProbePlayer(a_player, a_dt);
		auto& bank = ClipBank::Get();
		if (!bank.IsLoaded()) return;

		struct Job
		{
			RE::FormID      id;
			PosePlayRequest r;
			float           t0, t1;           // clip time covered since the last tick
			float           toImpact, toTrack;  // real seconds
			float           lungeLeft, kickAge, bodyYaw;
			bool            frozen;
			SteerCmd        steer;
			float           airVx, airVy;
		};
		std::vector<Job> jobs;
		std::vector<std::pair<RE::FormID, const std::string*>> steps;
		{
			std::scoped_lock l(_lock);
			jobs.reserve(_slots.size());
			for (auto& [fid, s] : _slots) {
				if (s.fade.clip) {
					const auto* a = RE::TESForm::LookupByID<RE::Actor>(fid);
					const auto* as = a ? a->AsActorState() : nullptr;
					s.moving = as && (as->actorState1.movingForward || as->actorState1.movingBack || as->actorState1.movingLeft || as->actorState1.movingRight || as->actorState1.sprinting);
				}
				if (!s.active || !s.req.clip) {
					LetGo(s);
					continue;
				}
				if (fid != 0x14) _fightSec = 4.0f;
				++s.drawn;
				if (const float sec = s.clock.OnTick(a_dt); sec > 0.0f) AdvanceClip(s, sec);
				if (s.clock.missed == 3) ++s.gaps;
				if (s.clock.missed >= 2) {
					++s.unposed;
					if (auto* a = RE::TESForm::LookupByID<RE::Actor>(fid)) {
						if (AimAssist::InView(a->GetPosition() + RE::NiPoint3{ 0.0f, 0.0f, 80.0f })) {
							++s.unposedInView;
							if (fid != 0x14 && s.clock.missed >= 3) KeepPosing(a, s);
						}
						if (const auto* root = a->Get3D(); root && root->GetFlags().any(RE::NiAVObject::Flag::kNotVisible)) ++s.unposedMarked;
					}
				}
				if (s.timeSec < s.motionTime) {  // looped
					s.motionTime = s.timeSec;
					s.eventTime = -1.0f;
				}
				for (const auto& a : s.req.clip->annotations) {
					if (a.time <= s.eventTime || a.time > s.timeSec) continue;
					const bool foot = a.text.starts_with("Foot");
					if (foot ? s.req.upperBodyOnly || a.time < s.req.startTime : s.routeTaken && IsRouteMark(a.text)) continue;
					if (a.time < s.req.startTime - 0.10f && Contains(a.text, "soundplay")) continue;  // of a wind-up that was skipped
					steps.emplace_back(fid, &a.text);
				}
				s.eventTime = s.timeSec;
				if (s.req.upperBodyOnly || !s.req.extractRootMotion) continue;
				const bool frozen = s.hitstopRemain > 0.0f;
				jobs.push_back(Job{ fid, s.req, s.motionTime, s.timeSec, RealSpan(s, s.timeSec, s.req.impactTime), RealSpan(s, s.timeSec, s.req.trackUntil),
					std::max(0.0f, s.req.maxLunge - s.lungeUsed), s.kickAge, s.bodyYaw, frozen, s.steer, s.airVx, s.airVy });
				s.steer = {};
				s.motionTime = s.timeSec;
				if (!frozen) s.kickAge += a_dt;
			}
		}
		if (_fightSec > 0.0f) {
			_fightSec -= a_dt;
			EveryFrame(_fightSec > 0.0f);
		}
		// The pose path bypasses the behaviour graph, so what is written into the animations is sent from here: footsteps, sounds, and everything
		// other mods wait for
		for (const auto& [fid, text] : steps) {
			auto* a = RE::TESForm::LookupByID<RE::Actor>(fid);
			if (!a) continue;
			if (!text->starts_with("Foot")) SovereignHitEngine::EmitAnnotation(a, *text);
			else if (!a->IsInMidair()) {
				t_ownStep = true;
				SovereignHitEngine::DispatchGraphEvent(a, text->c_str());
				t_ownStep = false;
			}
		}

		// Everybody who could stand in somebody's way
		std::vector<std::pair<RE::FormID, RE::NiPoint3>> bodies;
		if (std::any_of(jobs.begin(), jobs.end(), [](const Job& j) { return j.id != 0x14; })) {
			if (auto* pl = RE::ProcessLists::GetSingleton()) {
				for (auto& h : pl->highActorHandles) {
					if (const auto a = h.get(); a && !a->IsDead() && a->Is3DLoaded()) bodies.emplace_back(a->GetFormID(), a->GetPosition());
				}
			}
		}

		for (const auto& job : jobs) {
			auto* actor = RE::TESForm::LookupByID<RE::Actor>(job.id);
			if (!actor || actor->IsDead() || !actor->Is3DLoaded()) continue;
			auto* ctrl = actor->GetCharController();
			if (!ctrl) continue;
			const bool isPlayer = actor == a_player;
			if (!isPlayer) actor->SetHeading(WrapRad(job.bodyYaw));
			// How far did it get with what it was given last time?
			auto  state = BodyProgress::State::kFine;
			float short_ = 0.0f;  // units the game still owes it from the last tick
			if (!isPlayer) {
				const auto me = actor->GetPosition();
				const int  taken = TimesTaken(ctrl);
				std::scoped_lock l(_lock);
				if (auto it = _slots.find(job.id); it != _slots.end()) {
					auto&       s = it->second;
					const float sent = std::hypot(s.sentX, s.sentY);
					if (s.measured) {
						const float made = sent > 0.01f ? ((me.x - s.leftX) * s.sentX + (me.y - s.leftY) * s.sentY) / sent : 0.0f;
						state = s.progress.Tick(sent, made, s.ours, taken != s.takenBefore, a_dt);
						short_ = std::clamp(sent - made, 0.0f, sent);
					}
					s.takenBefore = taken;
					s.sentX = s.sentY = s.ours = 0.0f;
					s.leftX = me.x;
					s.leftY = me.y;
					s.measured = true;
				}
			}
			if (job.frozen && !job.steer.on) {
				PublishOverrideInternal(ctrl, 0.0f, 0.0f, false, 0.08f);
				continue;
			}
			const auto& r = job.r;
			const auto  turn = [&](float a_goal, float a_remaining) {
                const float cur = actor->data.angle.z;
                const float err = WrapRad(a_goal - cur);
                // spread the turn over the time that is left, front loaded, with a hard rate limit
                const float want = err * std::clamp(a_dt * 1.8f / std::max(a_remaining, a_dt), 0.0f, 1.0f);
                const float step = std::clamp(want, -r.maxTurnRate * a_dt, r.maxTurnRate * a_dt);
                if (std::abs(step) < 1e-4f) return;
                if (isPlayer) {
                    PlayerFacing::Get().ApplyYaw(a_player, cur + step);
                } else {
                    actor->SetHeading(WrapRad(cur + step));
                    std::scoped_lock l(_lock);
                    if (auto it = _slots.find(job.id); it != _slots.end()) it->second.bodyYaw = WrapRad(cur + step);
                }
			};

			// On the way into a killmove: the pose keeps playing, the bodies drift to where the paired animation starts
			if (job.steer.on) {
				turn(job.steer.yaw, job.steer.sec);
				PublishOverrideInternal(ctrl, job.steer.vx, job.steer.vy, false, 0.08f);
				continue;
			}

			const auto  local = bank.SampleCumulativeDispSkyrim(*r.clip, job.t0, job.t1);
			const float right = std::clamp(local.x / a_dt, -520.0f, 520.0f);
			const float fwd = std::clamp(local.y / a_dt, -520.0f, 620.0f);

			float vx = 0.0f, vy = 0.0f;
			const auto toWorld = [&](float f, float s) {
				const float yaw = actor->data.angle.z;
				vx = std::sin(yaw) * f + std::cos(yaw) * s;
				vy = std::cos(yaw) * f - std::sin(yaw) * s;
			};

			auto* tgt = r.warpTargetID ? RE::TESForm::LookupByID<RE::Actor>(r.warpTargetID) : nullptr;
			if (tgt && (tgt->IsDead() || !tgt->Is3DLoaded())) tgt = nullptr;
			if (tgt) {
				const auto  a = actor->GetPosition();
				const auto  b = tgt->GetPosition();
				const float dx = b.x - a.x, dy = b.y - a.y;
				const float dist = std::max(1.0f, std::hypot(dx, dy));
				const float ux = dx / dist, uy = dy / dist;
				// A flanking attack faces where the target will be seen from the end of the path, so the body turns once and smoothly
				if (job.t1 < r.trackUntil) turn((r.flank ? std::atan2(-r.flankX, -r.flankY) : std::atan2(dx, dy)) - r.strikeYaw, job.toTrack);
				toWorld(fwd, right);
				if (r.air && isPlayer && actor->IsInMidair()) {
					// In the air: bend the jump towards the target, never more than a body in flight plausibly could
					if (job.t1 < r.impactTime) {
						const float want = std::clamp((dist - r.strikeDist) / std::max(job.toImpact, 0.05f), -120.0f, 620.0f);
						const float ex = ux * want - job.airVx, ey = uy * want - job.airVy, e = std::hypot(ex, ey), most = 1500.0f * a_dt;
						const float k = e > most ? most / e : 1.0f;
						vx = job.airVx + ex * k;
						vy = job.airVy + ey * k;
					} else {
						vx = job.airVx;
						vy = job.airVy;
					}
				} else if (r.flank && job.t1 < r.impactTime && std::abs(b.z - a.z) < 130.0f) {
					const float gx = dx + r.flankX * r.strikeDist, gy = dy + r.flankY * r.strikeDist, left = std::max(1e-3f, std::hypot(gx, gy));
					const float all = Travel(*r.clip, job.t0, r.impactTime), now = Travel(*r.clip, job.t0, job.t1);
					const float step = std::min(left, job.lungeLeft) * (all > 1e-4f ? std::min(1.0f, now / all) : 1.0f);
					const float speed = std::min(step / a_dt, 600.0f);
					vx = gx / left * speed;
					vy = gy / left * speed;
					std::scoped_lock l(_lock);
					if (auto it = _slots.find(job.id); it != _slots.end()) it->second.lungeUsed += speed * a_dt;
				} else if (job.t1 < r.impactTime && std::abs(b.z - a.z) < 130.0f) {
					const float remClip = bank.SampleCumulativeDispSkyrim(*r.clip, job.t1, r.impactTime).y;
					const float gap = dist - r.strikeDist;                        // still to travel
					const float extra = std::clamp(gap - remClip, -std::max(70.0f, remClip + 20.0f), job.lungeLeft);  // may cancel a long authored run-up
					const float toward = std::clamp(fwd + extra / std::max(job.toImpact, a_dt), -160.0f, 600.0f);
					// Move on the line to the target; the authored sideways step would only add a whiff
					vx = ux * toward;
					vy = uy * toward;
					const float added = (toward - std::max(fwd, 0.0f)) * a_dt;
					if (added > 0.0f) {
						std::scoped_lock l(_lock);
						if (auto it = _slots.find(job.id); it != _slots.end()) it->second.lungeUsed += added;
					}
				} else {
					// After impact: follow through, but never into or past the target
					const float toward = vx * ux + vy * uy;
					if (dist < r.strikeDist && toward > 0.0f) {
						vx -= ux * toward;
						vy -= uy * toward;
					}
				}
			} else {
				if (r.useTurnTo && job.t1 < r.trackUntil) turn(r.turnToYaw, job.toTrack);
				toWorld(fwd, right);
				if (r.air && isPlayer && actor->IsInMidair()) {
					vx = job.airVx;
					vy = job.airVy;
				}
			}
			if (r.air && isPlayer) {
				const bool mid = actor->IsInMidair();
				if (!mid) {  // touched down: the flight speed turns into the clip's own steps, not from one frame to the next
					const float ex = vx - job.airVx, ey = vy - job.airVy, e = std::hypot(ex, ey), most = 2600.0f * a_dt;
					if (e > most) {
						vx = job.airVx + ex * most / e;
						vy = job.airVy + ey * most / e;
					}
				}
				std::scoped_lock l(_lock);
				if (auto it = _slots.find(job.id); it != _slots.end()) {
					it->second.airborne = mid;
					it->second.airVx = vx;
					it->second.airVy = vy;
				}
			}

			if (r.kickTau > 0.0f) {
				const float k = std::exp(-job.kickAge / r.kickTau);
				vx += r.kickX * k;
				vy += r.kickY * k;
			}
			if (!isPlayer) {
				const auto me = actor->GetPosition();
				// Attackers run round their friends, not into their backs
				if (tgt && job.t1 < r.impactTime) {
					const std::pair<RE::FormID, RE::NiPoint3>* near_ = nullptr;
					float best = 1e9f;
					const auto  goal = tgt->GetPosition();
					const float gx = goal.x - me.x, gy = goal.y - me.y, far_ = std::hypot(gx, gy);
					for (const auto& b : bodies) {
						if (b.first == job.id || b.first == r.warpTargetID || std::abs(b.second.z - me.z) > 110.0f) continue;
						const float bx = b.second.x - me.x, by = b.second.y - me.y, d = std::hypot(bx, by);
						if (d >= best || d > far_ - 35.0f || bx * gx + by * gy <= 0.0f) continue;
						best = d;
						near_ = &b;
					}
					if (near_) {
						std::scoped_lock l(_lock);
						if (auto it = _slots.find(job.id); it != _slots.end()) BendRound(vx, vy, near_->second.x - me.x, near_->second.y - me.y, it->second.roundSide);
					}
				}
				// The game leaves this body standing: take the step for it, on the ground, not through walls or people
				float ours = 0.0f;
				const float speed = std::hypot(vx, vy), step = std::min({ speed * a_dt, short_ + 2.0f, 30.0f });
				if (state == BodyProgress::State::kLeftOut && speed > 20.0f && step > 0.05f && !actor->IsInMidair()) {
					const float ux = vx / speed, uy = vy / speed;
					bool        room = true;
					for (const auto& b : bodies) {
						if (b.first == job.id || std::abs(b.second.z - me.z) > 110.0f) continue;
						const float bx = b.second.x - me.x, by = b.second.y - me.y;
						if (std::hypot(bx, by) < 44.0f && bx * ux + by * uy > 0.0f) room = false;
					}
					RE::NiPoint3 to;
					if (room && StepAlong(actor, ux * step, uy * step, to)) {
						actor->SetPosition(to, true);
						ours = step;
					}
				}
				const auto now = actor->GetPosition();
				std::scoped_lock l(_lock);
				if (auto it = _slots.find(job.id); it != _slots.end()) {
					auto& s = it->second;
					if (ours > 0.0f && s.progress.carried == 0.0f) logger::info("NPC {:08X} is not moved by the game in {}, so we do it: {}", job.id, r.clip->id, MotionState(actor));
					s.progress.carried += ours;
					s.ours = ours;
					s.sentX = vx * a_dt;
					s.sentY = vy * a_dt;
					s.leftX = now.x;
					s.leftY = now.y;
				}
			}
			PublishOverrideInternal(ctrl, vx, vy, false, 0.08f);
		}
	}

	// The hands as seen from the chest: only the bones between the two count, so neither the walk of the legs nor a turn of the body matters
	static GuardHands HandsOf(const RE::hkaSkeleton* a_skel, const RE::hkQsTransform* a_pose, std::int32_t a_count)
	{
		GuardHands out;
		if (!a_skel || !ClipBank::Get().IsLoaded()) return out;
		const auto& map = ClipBank::Get().GetOrBuildBoneMap(a_skel);
		const int   chest = map.spine2ActorBone, parents = a_skel->parentIndices.size();
		int         side = 0;
		for (int bone : { static_cast<int>(map.rHandActorBone), static_cast<int>(map.lHandActorBone) }) {
			float p[3]{};
			int   steps = 0;
			for (; bone >= 0 && bone != chest && bone < a_count && bone < parents && steps < 16; ++steps, bone = a_skel->parentIndices[bone]) {
				const auto t = ClipBank::FromHkQs(a_pose[bone]);
				float      r[3];
				ClipBank::QuatRotateVec(t.rot, p, r);
				for (int k = 0; k < 3; ++k) p[k] = r[k] + t.pos[k];
			}
			if (chest < 0 || bone != chest || !steps) return out;
			for (int k = 0; k < 3; ++k) out.at[static_cast<std::size_t>(3 * side + k)] = p[k] / map.heightScale;
			++side;
		}
		out.known = true;
		for (const float v : out.at) out.known &= std::isfinite(v);
		return out;
	}

	void SovereignPoseDriver::OnProcessPose(RE::BShkbAnimationGraph* a_graph, RE::hkbGeneratorOutput& a_output)
	{
		if (!a_graph || !a_graph->holder || !SovereignEngine::InWorld()) return;
		auto* actor = a_graph->holder;
		const bool dead = actor->IsDead();
		if (dead) {
			std::scoped_lock l(_lock);
			auto it = _slots.find(actor->GetFormID());
			if (it == _slots.end() || !it->second.dying) return;
		}

		auto* setup = a_graph->characterInstance.setup.get();
		if (!setup || !setup->animationSkeleton) return;
		const auto* skel = setup->animationSkeleton.get();

		std::int32_t poseCount = 0;
		auto* poseTrack = GetValidatedQsTrack(a_output, RE::hkbGeneratorOutput::StandardTracks::kPose, poseCount);
		if (!poseTrack || poseCount <= 0) return;

		// The player has two bodies. The first-person one must never get here: it would share the blend memory with the third-person one, and
		// every blend would start from the wrong pose, so that moves snap. Its bone count says nothing, some skeletons give it 99.
		if (poseCount < 90) return;
		const auto project = TextOf(a_graph->projectName.c_str()), skeleton = TextOf(skel->name.c_str());
		const auto firstPerson = [](std::string_view s) { return HasText(s, "1st") || HasText(s, "first"); };
		if (firstPerson(project) || firstPerson(skeleton) || (actor->IsPlayerRef() && a_graph->rootNode && static_cast<const void*>(a_graph->rootNode) == static_cast<const void*>(actor->Get3D1(true)))) {
			static std::atomic<bool> told{ false };
			if (actor->IsPlayerRef() && !told.exchange(true)) logger::info("SovereignPoseDriver: the player's first-person body ('{}', skeleton '{}', {} bones) is active and left alone", project, skeleton, poseCount);
			return;
		}

		std::int32_t motionCount = 0;
		auto* motionTrack = GetValidatedQsTrack(a_output, RE::hkbGeneratorOutput::StandardTracks::kExtractedMotion, motionCount);
		if (motionCount <= 0) motionTrack = nullptr;

		const auto fid = actor->GetFormID();
		const auto now = std::chrono::steady_clock::now();
		// Commanded scale, not the engine's eased value: enemy clip time can't drift when the engine eases its multiplier
		const float timeScale = std::clamp(CommandedWorldTime(), 0.15f, 1.0f);

		std::scoped_lock l(_lock);
		auto it = _slots.find(fid);
		if (it == _slots.end()) {
			// Maintain rolling 3P vanilla pose snapshot for the Player so first combat entry inertializes with 0° snap!
			if (actor->IsPlayerRef()) {
				auto& slot = _slots[fid];
				slot.formID = fid;
				slot.lastWallTick = now;
				slot.prevFinalPose.resize(static_cast<std::size_t>(poseCount));
				for (std::int32_t b = 0; b < poseCount; ++b) {
					slot.prevFinalPose[b] = ClipBank::FromHkQs(poseTrack[b]);
				}
				slot.prevPrevFinalPose = slot.prevFinalPose;
				slot.hasPrevFinalPose = true;
				slot.prevDt = 1.0f / 60.0f;
			}
			return;
		}

		auto& slot = it->second;
		bool  used = false;  // the tick has moved the clip on up to now
		float dt = 1.0f / 60.0f;
		// The engine's frame time, the same for every body and for its movement. Poses are made on several threads at uneven moments within a
		// frame, so the time between two calls jitters although the picture does not.
		const auto*         timer = RE::BSTimer::GetSingleton();
		const std::uint32_t ms = timer->runTimeMS;
		// In slow motion the milliseconds can stand still from one frame to the next: only a call shortly after the last one is the same frame.
		if (slot.lastFrameMs != 0 && ms == slot.lastFrameMs && std::chrono::duration<float>(now - slot.lastWallTick).count() < 0.4f * timer->realTimeDelta) {
			dt = 0.0f;  // ProcessPose may fire twice in one frame (site A and site B)
		} else {
			if (slot.lastFrameMs != 0) {
				const float gone = static_cast<float>(ms - slot.lastFrameMs) * 0.001f;
				float       frame = timer->realTimeDelta;
				if (frame <= 0.0f || (gone > 1.6f * frame + 0.002f && gone < 0.25f)) frame = gone;  // frames were left out for this one
				dt = std::clamp(frame * timeScale, 0.0004f, 0.10f);
			}
			slot.lastFrameMs = ms;
			slot.lastWallTick = now;
			if (fid == 0x14) slot.gameHands = HandsOf(skel, poseTrack, poseCount);  // before ours goes on top
			if (slot.active) {
				++slot.posed;
				if ((used = slot.clock.OnPose())) dt = 0.0f;
			}
		}

		// A blend can only start from a pose of the same skeleton. If this ever shows up, two graphs share the actor and blends get lost.
		if (actor->IsPlayerRef() && (slot.active || slot.returningToVanilla) && slot.hasPrevFinalPose && slot.prevFinalPose.size() != static_cast<std::size_t>(poseCount)) {
			static int told = 0;
			if (told++ < 5) logger::warn("Player pose changed from {} to {} bones in the middle of a blend ({})", slot.prevFinalPose.size(), poseCount, a_graph->projectName.c_str() ? a_graph->projectName.c_str() : "");
		}

		// After a gap the clip is further on than the body on screen. Blend over from there: a hard cut would run into the limit per joint and
		// frame below, and the limbs would arrive one after the other.
		if (used && slot.hasPrevFinalPose && !slot.inertializePending) {
			slot.inertializePending = true;
			slot.inertHalfLife = std::min(slot.inertHalfLife, 0.07f);
			slot.prevPrevFinalPose = slot.prevFinalPose;
		}
		StepSlot(slot, skel, poseTrack, poseCount, motionTrack, dt);
		if (used) slot.prevPrevFinalPose = slot.prevFinalPose;  // the way from the pose before the gap is not a speed
		if (slot.dying && !slot.returningToVanilla) slot.dying = false;

		// Suppress Skyrim's post-ProcessPose Foot-IK and Hand-IK ONLY while Sovereign owns the pose
		// (or is actively blending back to locomotion). Afterwards the graph gets back what it, or another mod, had set.
		const bool suppressIk = slot.active || slot.returningToVanilla;
		if (suppressIk) {
			if (slot.footIkBefore < 0 || a_graph->doFootIK) slot.footIkBefore = a_graph->doFootIK ? 1 : 0;
			a_graph->doFootIK = 0;
		} else if (slot.footIkBefore >= 0) {
			a_graph->doFootIK = static_cast<std::uint8_t>(slot.footIkBefore);
			slot.footIkBefore = -1;
		}
		if (suppressIk && a_output.tracks) {
			const auto numT = a_output.tracks->masterHeader.numTracks;
			const auto footIkId = static_cast<std::int32_t>(RE::hkbGeneratorOutput::StandardTracks::kFootIkControls);
			if (footIkId < numT) {
				a_output.tracks->trackHeaders[footIkId].numData = 0;
			}
			const auto handFirst = static_cast<std::int32_t>(RE::hkbGeneratorOutput::StandardTracks::kHandIkControls0);
			const auto handLast  = static_cast<std::int32_t>(RE::hkbGeneratorOutput::StandardTracks::kHandIkControlsNonBlendable3);
			for (std::int32_t tid = handFirst; tid <= handLast && tid < numT; ++tid) {
				a_output.tracks->trackHeaders[tid].numData = 0;
			}
		}
	}

	void SovereignPoseDriver::AdvanceClip(Slot& a_slot, float a_dt)
	{
		const auto& r = a_slot.req;
		if (a_dt <= 0.0f || !r.clip) return;
		float step = a_dt;
		if (a_slot.hitstopRemain > 0.0f) {
			a_slot.hitstopRemain = std::max(0.0f, a_slot.hitstopRemain - a_dt);
			return;
		}
		// Telegraph hold: the body keeps creeping instead of freezing, so it reads as tension rather than as a hitch
		if (a_slot.holdRemain > 0.0f && a_slot.timeSec >= r.holdTime && step > 0.0f) {
			const float h = std::min(step, a_slot.holdRemain);
			a_slot.holdRemain -= h;
			step -= h;
			a_slot.timeSec += h * 0.05f;
		}
		// In small steps, so that an eased windup takes the same time at 30 and at 144 fps
		for (float left = step; left > 0.0f;) {
			const float h = std::min(left, 1.0f / 120.0f);
			a_slot.timeSec += h * PhaseSpeed(a_slot, a_slot.timeSec);
			left -= h;
		}
		if (a_slot.timeSec >= r.clip->duration) {
			if (r.looping) {
				a_slot.timeSec = std::fmod(a_slot.timeSec, std::max(0.016f, r.clip->duration));
			} else {
				a_slot.timeSec = r.clip->duration;
				a_slot.clipFinished = true;
			}
		}
	}

	void SovereignPoseDriver::StepSlot(
		Slot& a_slot, const RE::hkaSkeleton* a_skel, RE::hkQsTransform* a_poseTrack, std::int32_t a_numBones, RE::hkQsTransform* a_motionTrack, float a_dt)
	{
		const auto nBones = static_cast<std::size_t>(a_numBones);
		auto& bank = ClipBank::Get();

		// 1) If inactive and not returning, record 3P vanilla locomotion pose for next transition's C1 dead-blend!
		if (!a_slot.active && !a_slot.returningToVanilla) {
			if (a_slot.prevFinalPose.size() != nBones) {
				a_slot.prevFinalPose.resize(nBones);
				a_slot.prevPrevFinalPose.resize(nBones);
				a_slot.hasPrevFinalPose = false;
			} else if (a_slot.hasPrevFinalPose && a_dt > 0.0f) {
				a_slot.prevPrevFinalPose = a_slot.prevFinalPose;
			}
			for (std::size_t b = 0; b < nBones; ++b) {
				a_slot.prevFinalPose[b] = ClipBank::FromHkQs(a_poseTrack[b]);
			}
			if (!a_slot.hasPrevFinalPose) a_slot.prevPrevFinalPose = a_slot.prevFinalPose;
			a_slot.hasPrevFinalPose = true;
			if (a_dt > 0.0f) a_slot.prevDt = a_dt;
			ApplyHitSprings(a_slot, a_skel, a_poseTrack, a_numBones, a_dt);
			return;
		}

		// An NPC's first action has no recorded pose yet. The vanilla pose in the track right now is what was on screen, so
		// blend from that instead of snapping.
		if (a_slot.inertializePending && (!a_slot.hasPrevFinalPose || a_slot.prevFinalPose.size() != nBones)) {
			a_slot.prevFinalPose.resize(nBones);
			for (std::size_t b = 0; b < nBones; ++b) a_slot.prevFinalPose[b] = ClipBank::FromHkQs(a_poseTrack[b]);
			a_slot.prevPrevFinalPose = a_slot.prevFinalPose;
			a_slot.hasPrevFinalPose = true;
			a_slot.prevDt = 1.0f / 60.0f;
		}

		const SkeletonBoneMap* boneMap = bank.IsLoaded() ? &bank.GetOrBuildBoneMap(a_skel) : nullptr;

		const auto sample = [&](const PosePlayRequest& r, RE::hkQsTransform* a_out) {
			bank.SamplePose(*r.clip, a_slot.timeSec, *boneMap, a_out, a_numBones, r.upperBodyOnly, 1.0f);
			// The jump already lifts the body. Whatever the clip's own leap adds above standing height would be a second jump.
			if (!r.air) return;
			const float goal = a_slot.airborne ? 1.0f : 0.0f;
			a_slot.airWeight += std::clamp(goal - a_slot.airWeight, -a_dt / 0.12f, a_dt / 0.12f);
			const auto com = boneMap->comActorBone;
			if (a_slot.airWeight > 0.0f && com >= 0 && com < a_numBones && static_cast<std::size_t>(com) < boneMap->actorRefPose.size()) {
				auto        t = ClipBank::FromHkQs(a_out[com]);
				const float over = t.pos[2] - boneMap->actorRefPose[static_cast<std::size_t>(com)].pos[2];
				if (over > 0.0f) {
					t.pos[2] -= 0.85f * over * a_slot.airWeight;
					a_out[com] = ClipBank::ToHkQs(t);
				}
			}
		};

		if (a_slot.active && a_slot.req.clip && boneMap) {
			const auto& r = a_slot.req;
			AdvanceClip(a_slot, a_dt);
			if (!r.gamePose) sample(r, a_poseTrack);

			// Zero out kExtractedMotion so Havok doesn't fight our collision-aware bhkCharacterController velocity hook!
			if (a_motionTrack && !a_slot.req.upperBodyOnly) {
				a_motionTrack->translation.quad = _mm_setzero_ps();
				a_motionTrack->rotation.vec.quad = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
			}
		}

		if (!a_slot.active) a_slot.hitstopRemain = std::max(0.0f, a_slot.hitstopRemain - a_dt);

		// Handing over to the game. The clip plays on and is faded out bone by bone: the rest of the recovery was authored to settle the
		// body, and a fade starts and ends gently. Legs go first when the player walks off (a planted foot would slide), the arms follow.
		const bool fading = !a_slot.active && a_slot.returningToVanilla && a_slot.fade.clip && boneMap;
		if (fading) {
			const auto& r = a_slot.fade;
			const auto  left = [](float x) { return 1.0f - x * x * (3.0f - 2.0f * x); };
			if (a_slot.inertializePending) {
				a_slot.offLegs = a_slot.offArms = 0.0f;
				for (std::size_t b = 0; b < nBones && b < boneMap->actorBoneIsLimb.size() && a_slot.prevFinalPose.size() == nBones; ++b) {
					if (!boneMap->actorBoneIsLimb[b]) continue;
					const auto  v = ClipBank::FromHkQs(a_poseTrack[b]);
					const auto& p = a_slot.prevFinalPose[b];
					const float dot = std::abs(v.rot[0] * p.rot[0] + v.rot[1] * p.rot[1] + v.rot[2] * p.rot[2] + v.rot[3] * p.rot[3]);
					float&      off = boneMap->actorBoneIsUpper[b] ? a_slot.offArms : a_slot.offLegs;
					off = std::max(off, 2.0f * std::acos(std::clamp(dot, 0.0f, 1.0f)) * 180.0f / kPi);
				}
			}
			// As long as the joint with the longest way needs at a calm speed. Legs in motion hurry, or they would slide.
			const float scale = std::clamp(a_slot.fadeHalf / 0.14f, 0.60f, 1.30f);
			const auto  seconds = [&](float a_deg, float a_speed, float a_least, float a_most, bool a_walking = false) { return scale * Feel::FadeScale(a_slot.fadeSmoothing, a_walking) * std::clamp(1.5f * a_deg / a_speed, a_least, a_most); };
			const float legSec = a_slot.moving ? seconds(a_slot.offLegs, 330.0f, 0.22f, 0.45f, true) : seconds(a_slot.offLegs, 220.0f, 0.30f, 0.80f);
			const float armSec = seconds(a_slot.offArms, 220.0f, 0.30f, 0.80f);
			if (a_slot.inertializePending && a_slot.formID == 0x14) {
				logger::info("Player leaves {} at {:.2f} of {:.2f} s (recovery {:.2f}): legs {:.0f} deg in {:.2f} s, arms {:.0f} deg in {:.2f} s, {}, {} bones", r.clip->id, a_slot.timeSec,
					r.clip->duration, r.clip->recoveryEnd, a_slot.offLegs, legSec, a_slot.offArms, armSec, a_slot.moving ? "moving" : "standing", nBones);
			}
			a_slot.fadeLegs = std::min(1.0f, a_slot.fadeLegs + a_dt / legSec);
			a_slot.fadeArms = std::min(1.0f, a_slot.fadeArms + a_dt / armSec);
			a_slot.timeSec += a_dt * PhaseSpeed(a_slot, a_slot.timeSec) * left(std::max(a_slot.fadeLegs, a_slot.fadeArms));  // runs down, or it would start the next move
			if (a_slot.timeSec >= r.clip->duration) a_slot.timeSec = r.looping ? std::fmod(a_slot.timeSec, std::max(0.016f, r.clip->duration)) : r.clip->duration;
			thread_local std::vector<RE::hkQsTransform> clipPose;
			clipPose.assign(a_poseTrack, a_poseTrack + a_numBones);
			sample(r, clipPose.data());
			const float legs = left(a_slot.fadeLegs), arms = left(a_slot.fadeArms);
			for (std::size_t b = 0; b < nBones; ++b) {
				const float w = b < boneMap->actorBoneIsUpper.size() && boneMap->actorBoneIsUpper[b] ? arms : legs;
				if (w <= 1e-4f) continue;
				const auto c = ClipBank::FromHkQs(clipPose[b]);
				auto       v = ClipBank::FromHkQs(a_poseTrack[b]);
				float      q[4];
				ClipBank::QuatSlerp(v.rot, c.rot, w, q);
				std::memcpy(v.rot, q, sizeof(q));
				for (int k = 0; k < 3; ++k) v.pos[k] += w * (c.pos[k] - v.pos[k]);
				a_poseTrack[b] = ClipBank::ToHkQs(v);
			}
			if (a_slot.fadeLegs >= 1.0f && a_slot.fadeArms >= 1.0f) a_slot.fade.clip = nullptr;
		}

		// 3) C1-CONTINUOUS CRITICALLY-DAMPED DEAD-BLENDING INERTIALIZATION!
		// Eliminates 100% of bone snaps on EVERY transition (into combat, combo chain, parry cancel, or back to locomotion!)
		if (a_slot.inertializePending) {
			a_slot.inertializePending = false;
			if (a_slot.hasPrevFinalPose && a_slot.prevFinalPose.size() == nBones) {
				a_slot.inertBones.resize(nBones);
				const float invPrevDt = 1.0f / std::max(0.004f, a_slot.prevDt);
				for (std::size_t b = 0; b < nBones; ++b) {
					const BoneTransform dst = ClipBank::FromHkQs(a_poseTrack[b]);
					const BoneTransform& prev = a_slot.prevFinalPose[b];
					const BoneTransform& prev2 = (b < a_slot.prevPrevFinalPose.size()) ? a_slot.prevPrevFinalPose[b] : prev;
					auto& ib = a_slot.inertBones[b];

					for (int k = 0; k < 3; ++k) {
						ib.x0Pos[k] = prev.pos[k] - dst.pos[k];
						float vp = std::clamp((prev.pos[k] - prev2.pos[k]) * invPrevDt, -2.5f, 2.5f);
						// Overshoot clamp: damp velocity pushing away from target
						if (vp * ib.x0Pos[k] > 0.0f) vp *= 0.20f;
						ib.v0Pos[k] = fading ? 0.0f : vp;  // the clip itself carries the motion on
					}
					// Rotation offset qDelta = prev * inv(dst)
					float invDst[4], qDelta[4];
					ClipBank::QuatConj(dst.rot, invDst);
					ClipBank::QuatMul(prev.rot, invDst, qDelta);
					QuatToAxisAngle(qDelta, ib.x0Rot);

					// Outgoing angular velocity from prev2 -> prev (overshoot-clamped)
					float invPrev2[4], qStep[4], stepAA[3];
					ClipBank::QuatConj(prev2.rot, invPrev2);
					ClipBank::QuatMul(prev.rot, invPrev2, qStep);
					QuatToAxisAngle(qStep, stepAA);
					for (int k = 0; k < 3; ++k) {
						float vr = std::clamp(stepAA[k] * invPrevDt, -12.0f, 12.0f);
						if (vr * ib.x0Rot[k] > 0.0f) vr *= 0.20f;
						ib.v0Rot[k] = fading ? 0.0f : vr;
					}
				}
				a_slot.inertActive = true;
				a_slot.inertElapsed = 0.0f;
			}
		}

		if (a_slot.inertActive && a_slot.inertBones.size() == nBones) {
			a_slot.inertElapsed += a_dt;
			const float maxT = a_slot.inertHalfLife * 5.0f;
			if (a_slot.inertElapsed >= maxT) {
				a_slot.inertActive = false;
				if (a_slot.returningToVanilla && !a_slot.fade.clip) {
					a_slot.returningToVanilla = false;
				}
			} else {
				const float t = a_slot.inertElapsed;
				const float hl = a_slot.inertHalfLife;
				for (std::size_t b = 0; b < nBones; ++b) {
					const auto& ib = a_slot.inertBones[b];
					BoneTransform dst = ClipBank::FromHkQs(a_poseTrack[b]);
					for (int k = 0; k < 3; ++k) {
						dst.pos[k] += DecaySpring(ib.x0Pos[k], ib.v0Pos[k], t, hl);
					}
					float aa[3];
					for (int k = 0; k < 3; ++k) {
						aa[k] = DecaySpring(ib.x0Rot[k], ib.v0Rot[k], t, hl);
					}
					float qOff[4], qOut[4];
					AxisAngleToQuat(aa, qOff);
					ClipBank::QuatMul(qOff, dst.rot, qOut);
					std::memcpy(dst.rot, qOut, sizeof(qOut));
					a_poseTrack[b] = ClipBank::ToHkQs(dst);
				}
			}
		} else if (a_slot.returningToVanilla && !a_slot.fade.clip) {
			a_slot.returningToVanilla = false;
		}

		// 4) Emergency glitch-only geodesic sanity cap (34 deg/frame = ~2,040 deg/s at 60 FPS —
		//    preserves 100% of authentic 2H hand grips & fast sword whips while eliminating >36 deg wrist/hand pops!)
		if (a_slot.hasPrevFinalPose && a_slot.prevFinalPose.size() == nBones) {
			constexpr float kEmergencyMaxRad = 34.0f * (kPi / 180.0f);
			for (std::size_t b = 0; b < nBones; ++b) {
				BoneTransform cur = ClipBank::FromHkQs(a_poseTrack[b]);
				const BoneTransform& prev = a_slot.prevFinalPose[b];
				float dot = std::clamp(
					std::abs(cur.rot[0]*prev.rot[0] + cur.rot[1]*prev.rot[1] + cur.rot[2]*prev.rot[2] + cur.rot[3]*prev.rot[3]),
					0.0f, 1.0f);
				const float ang = 2.0f * std::acos(dot);
				if (ang > kEmergencyMaxRad) {
					const float frac = (ang > 1e-5f) ? (kEmergencyMaxRad / ang) : 0.0f;
					float clampedRot[4];
					ClipBank::QuatSlerp(prev.rot, cur.rot, frac, clampedRot);
					std::memcpy(cur.rot, clampedRot, sizeof(clampedRot));
					a_poseTrack[b] = ClipBank::ToHkQs(cur);
				}
			}
		}

		// 5) Snapshot FINAL written 3P pose for next frame's velocity & future transitions!
		if (a_slot.prevFinalPose.size() != nBones) {
			a_slot.prevFinalPose.resize(nBones);
			a_slot.prevPrevFinalPose.resize(nBones);
			a_slot.hasPrevFinalPose = false;
		} else if (a_slot.hasPrevFinalPose && a_dt > 0.0f) {
			a_slot.prevPrevFinalPose = a_slot.prevFinalPose;
		}
		for (std::size_t b = 0; b < nBones; ++b) {
			a_slot.prevFinalPose[b] = ClipBank::FromHkQs(a_poseTrack[b]);
		}
		if (!a_slot.hasPrevFinalPose) a_slot.prevPrevFinalPose = a_slot.prevFinalPose;
		a_slot.hasPrevFinalPose = true;
		if (a_dt > 0.0f) a_slot.prevDt = a_dt;

		// 6) Hit springs go on last and are not part of the snapshot, so blends never double count them
		ApplyHitSprings(a_slot, a_skel, a_poseTrack, a_numBones, a_dt);
	}

	void SovereignPoseDriver::ApplyHitSprings(
		Slot& a_slot, const RE::hkaSkeleton* a_skel, RE::hkQsTransform* a_pose, std::int32_t a_numBones, float a_dt)
	{
		if (a_slot.springAge > 1.2f || !a_skel) return;
		const auto step = [&](Spring3& s, float w, float z) {
			// semi-implicit steps keep the spring stable on long frames
			const int   n = std::max(1, static_cast<int>(std::ceil(a_dt / 0.006f)));
			const float h = a_dt / static_cast<float>(n);
			for (int i = 0; i < n; ++i) {
				for (int k = 0; k < 3; ++k) {
					s.v[k] += (-w * w * s.x[k] - 2.0f * z * w * s.v[k]) * h;
					s.x[k] = std::clamp(s.x[k] + s.v[k] * h, -0.75f, 0.75f);
				}
			}
		};
		if (a_dt > 0.0f) {
			a_slot.springAge += a_dt;
			step(a_slot.torso, 15.0f, 0.42f);
			step(a_slot.head, 19.0f, 0.36f);
			step(a_slot.arms, 13.0f, 0.40f);
		}

		const auto& map = ClipBank::Get().GetOrBuildBoneMap(a_skel);
		const struct { std::int16_t bone; const Spring3* s; float w; } layers[] = {
			{ map.spine1ActorBone, &a_slot.torso, 0.40f }, { map.spine2ActorBone, &a_slot.torso, 0.60f }, { map.headActorBone, &a_slot.head, 1.0f },
			{ map.lUpperArmActorBone, &a_slot.arms, 0.55f }, { map.rUpperArmActorBone, &a_slot.arms, 0.35f }
		};
		for (const auto& L : layers) {
			if (L.bone < 0 || L.bone >= a_numBones) continue;
			const float aa[3] = { L.s->x[0] * L.w, L.s->x[1] * L.w, L.s->x[2] * L.w };
			if (std::abs(aa[0]) + std::abs(aa[1]) + std::abs(aa[2]) < 1e-4f) continue;
			// parent model rotation: product of local rotations from the root down
			std::int16_t chain[32];
			int          n = 0;
			for (std::int32_t p = a_skel->parentIndices[L.bone]; p >= 0 && p < a_numBones && n < 32; p = a_skel->parentIndices[p]) chain[n++] = static_cast<std::int16_t>(p);
			float pm[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
			while (n > 0) {
				const auto bt = ClipBank::FromHkQs(a_pose[chain[--n]]);
				float      m[4];
				ClipBank::QuatMul(pm, bt.rot, m);
				std::memcpy(pm, m, sizeof(m));
			}
			// local' = inv(parent) * dq * parent * local
			float dq[4], inv[4], a[4], b[4], c[4];
			AxisAngleToQuat(aa, dq);
			ClipBank::QuatConj(pm, inv);
			auto bone = ClipBank::FromHkQs(a_pose[L.bone]);
			ClipBank::QuatMul(pm, bone.rot, a);
			ClipBank::QuatMul(dq, a, b);
			ClipBank::QuatMul(inv, b, c);
			std::memcpy(bone.rot, c, sizeof(c));
			a_pose[L.bone] = ClipBank::ToHkQs(bone);
		}
	}
}
