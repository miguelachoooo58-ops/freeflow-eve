#include "sovereign/SovereignCamera.h"
#include "sovereign/PerilMark.h"
#include "sovereign/SovereignFSM.h"
#include "sovereign/SovereignHitEngine.h"
#include "sovereign/SovereignPoseDriver.h"
#include "sovereign/Stillness.h"
#include "Config.h"
#include "sovereign/GameVersion.h"
#include "sovereign/WorldTime.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <cmath>

namespace TPC::Sovereign
{
	namespace
	{
		// SmoothCam or CinemaCam owns the third-person camera when either module is loaded. Sovereign then writes
		// nothing to the camera (no shake, no zoom). Slow-mo is a time effect and still runs.
		bool ExternalCameraPresent()
		{
			static const bool present = (::GetModuleHandleA("SmoothCam.dll") != nullptr) ||
			                            (::GetModuleHandleA("Cinemacam.dll") != nullptr);
			static bool logged = false;
			if (present && !logged) {
				logged = true;
				logger::info("SovereignCamera: SmoothCam or CinemaCam is loaded, Sovereign camera effects are disabled");
			}
			return present;
		}

	}

	namespace
	{
		// The camera of this frame is worked out in here: by the game, or by CinemaCam or SmoothCam, which put themselves into the same place
		struct CameraDoneHook
		{
			static void thunk(RE::TESCamera* a_camera)
			{
				SovereignCamera::Get().BeforeCamera(a_camera);
				func(a_camera);
				SovereignCamera::Get().AfterCamera(a_camera);
				PerilMark::Get().Place(a_camera);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		void MoveView(RE::TESCamera* a_camera, const RE::NiPoint3& a_by)
		{
			auto* root = a_camera ? a_camera->cameraRoot.get() : nullptr;
			if (!root) return;
			root->local.translate += a_by;
			root->world.translate += a_by;
			for (auto& child : root->GetChildren()) {
				auto* cam = child ? netimmerse_cast<RE::NiCamera*>(child.get()) : nullptr;
				if (!cam) continue;
				cam->world.translate += a_by;
				auto& m = cam->GetRuntimeData().worldToCam;  // what screen positions are worked out with
				for (auto& row : m) row[3] -= row[0] * a_by.x + row[1] * a_by.y + row[2] * a_by.z;
			}
		}
	}

	SovereignCamera& SovereignCamera::Get()
	{
		static SovereignCamera instance;
		return instance;
	}

	void SovereignCamera::Clear()
	{
		if (_lastAppliedShakeY != 0.0f) {
			if (auto* cam = RE::PlayerCamera::GetSingleton();
			    cam && cam->currentState && cam->currentState->id == RE::CameraState::kThirdPerson) {
				auto* tps = static_cast<RE::ThirdPersonState*>(cam->currentState.get());
				tps->freeRotation.y -= _lastAppliedShakeY;
			}
			_lastAppliedShakeY = 0.0f;
		}
		_shakeRemain = 0.0f;
		_shakeAmp = 0.0f;
		_slowMoRequest.store(0.0f);
		if (const float back = _beat.Stop(); back > 0.0f) SetWorldTime(back);
		Stillness::Get().Release();
		PerilMark::Get().Clear();
		_targetExtraZoom = 0.0f;
		_curExtraZoom = 0.0f;
		_zoomActive = false;
		_zoomBlend = 0.0f;
		_zoomShift = {};
	}

	void SovereignCamera::TriggerImpactShake(float a_intensity)
	{
		// In slow motion a shake that keeps its real speed reads as an earthquake
		if (!GetSettings().enabled || !GetSettings().impactEnabled || ExternalCameraPresent() || _beat.On() || _slowMoRequest.load() > 0.0f) return;
		_shakeAmp = std::max(_shakeAmp, std::clamp(a_intensity, 0.05f, 0.70f));
		_shakeRemain = std::max(_shakeRemain, 0.16f);
	}

	void SovereignCamera::TriggerSlowMo(float a_timeScale, float a_wallDurationSec)
	{
		if (!GetSettings().enabled) return;
		const float reqScale = std::clamp(a_timeScale, 0.15f, 1.0f);
		if (reqScale >= 0.98f) return;
		// Parries are resolved inside Precision's hit callback, in the middle of a frame. Changing the world's clock there mixes two
		// frame times (likely why some perfect parries threw the player for a moment). Tick() starts the beat instead.
		_slowMoRequestSec.store(std::clamp(a_wallDurationSec, 0.10f, 2.00f));
		_slowMoRequest.store(reqScale);
	}

	void SovereignCamera::InstallLast()
	{
		if (_lastHook) return;
		const auto site = RELOCATION_ID(49852, 50784).address() + REL::Relocate(0x1A6, 0x1A6);
		if (!GameVersion::CallLooksRight(site)) {
			logger::warn("SovereignCamera: the camera update looks different in this game version, killmove zoom only without a camera mod");
			return;
		}
		CameraDoneHook::func = SKSE::GetTrampoline().write_call<5>(site, CameraDoneHook::thunk);
		_lastHook = true;
		logger::info("SovereignCamera: killmove zoom comes after the camera of {}", ExternalCameraPresent() ? "the camera mod" : "the game");
	}

	void SovereignCamera::BeforeCamera(RE::TESCamera* a_camera)
	{
		if (_zoomShift == RE::NiPoint3{}) return;
		MoveView(a_camera, -_zoomShift);  // whoever works from last frame's position must not find ours
		_zoomShift = {};
	}

	// Towards the two bodies, as far as the player likes it, but never into them. Whatever the camera itself does goes on underneath.
	void SovereignCamera::AfterCamera(RE::TESCamera* a_camera)
	{
		if (!_zoomActive || _zoomBlend <= 0.0f || !a_camera || !a_camera->cameraRoot || !a_camera->currentState || a_camera->currentState->id != RE::CameraState::kThirdPerson) return;
		const auto* player = RE::PlayerCharacter::GetSingleton();
		const auto* victim = RE::TESForm::LookupByID<RE::Actor>(_zoomVictim);
		if (!player) return;
		auto focus = player->GetPosition();
		focus.z += 88.0f;
		const float amount = std::clamp(GetSettings().killZoomAmount, 0.10f, 0.85f);
		float       closest = std::lerp(160.0f, 90.0f, std::clamp((amount - 0.52f) / 0.33f, 0.0f, 1.0f));
		if (victim && victim->GetPosition().GetDistance(player->GetPosition()) < 400.0f) {
			auto        other = victim->GetPosition() + RE::NiPoint3{ 0.0f, 0.0f, 88.0f };
			const auto* body = SovereignFSM::IsHumanoidActor(const_cast<RE::Actor*>(victim)) ? nullptr : victim->Get3D();
			if (body) {  // a wolf is low, a giant is tall, and a big body needs more room in the picture
				other = body->worldBound.center;
				closest += 0.8f * std::clamp(body->worldBound.radius - 70.0f, 0.0f, 120.0f);
			}
			focus = (focus + other) * 0.5f;
		}
		const auto  way = focus - a_camera->cameraRoot->world.translate;
		const float dist = way.Length();
		const float s = _zoomBlend * _zoomBlend * (3.0f - 2.0f * _zoomBlend);
		const float go = std::min(dist - closest, dist * amount) * s;
		if (dist < 1.0f || go <= 0.0f) return;
		_zoomShift = way * (go / dist);
		MoveView(a_camera, _zoomShift);
	}

	// The killmove zoom of Kaputt NG
	void SovereignCamera::TriggerKillZoom(RE::FormID a_victim)
	{
		if (!GetSettings().killZoomEnabled) return;
		auto* cam = RE::PlayerCamera::GetSingleton();
		if (!cam || !cam->currentState || cam->currentState->id != RE::CameraState::kThirdPerson) return;
		auto* tps = static_cast<RE::ThirdPersonState*>(cam->currentState.get());
		if (!_zoomActive) _zoomOrig = tps->targetZoomOffset;
		_zoomActive = true;
		_zoomEnding = false;
		_zoomElapsed = 0.0f;
		_zoomVictim = a_victim;
		logger::info("SovereignCamera: killmove zoom ({})", _lastHook ? "on the finished camera" : "zoom offset");
	}

	void SovereignCamera::EndKillZoom()
	{
		if (_zoomActive) _zoomEnding = true;
	}

	void SovereignCamera::TickKillZoom(float a_wallDt)
	{
		if (!_zoomActive) return;
		auto* cam = RE::PlayerCamera::GetSingleton();
		if (!cam || !cam->currentState || cam->currentState->id != RE::CameraState::kThirdPerson) {
			_zoomActive = false;
			_zoomBlend = 0.0f;
			return;
		}
		auto* tps = static_cast<RE::ThirdPersonState*>(cam->currentState.get());
		_zoomElapsed += a_wallDt;
		const auto& cfg = GetSettings();
		const float in = std::clamp(cfg.killZoomInSec, 0.05f, 1.5f), out = std::clamp(cfg.killZoomOutSec, 0.05f, 1.5f);
		if (_zoomElapsed >= in + 1.15f) _zoomEnding = true;  // however slowly it moves in, it stays there for the same moment
		const float step = _zoomEnding ? -a_wallDt / out : a_wallDt / in;
		_zoomBlend = std::clamp(_zoomBlend + step, 0.0f, 1.0f);
		static auto* minZoom = RE::INISettingCollection::GetSingleton()->GetSetting("fMinCurrentZoom:Camera");
		const float  closest = minZoom ? minZoom->GetFloat() : 0.0f;
		const float  s = _zoomBlend * _zoomBlend * (3.0f - 2.0f * _zoomBlend);
		const float  v = std::lerp(_zoomOrig, std::min(_zoomOrig, closest), std::clamp(cfg.killZoomAmount / 0.55f, 0.0f, 1.0f) * s);
		if (!_lastHook) tps->targetZoomOffset = tps->currentZoomOffset = v;
		if (_zoomEnding && _zoomBlend <= 0.0f) {
			if (!_lastHook) tps->targetZoomOffset = tps->currentZoomOffset = _zoomOrig;
			_zoomActive = false;
		}
	}

	void SovereignCamera::SetDynamicZoomPullback(float a_extraZoom)
	{
		_targetExtraZoom = std::clamp(a_extraZoom, 0.0f, 0.45f);
	}

	void SovereignCamera::Tick(RE::PlayerCharacter* a_player, float a_wallDt)
	{
		// 1) Slow-mo. The change is spread over three frames (never more than 1.75x per frame): still reads as instant, but no
		//    velocity computed with the old frame time is used with a five times shorter or longer one.
		//    Others use this clock too (CinemaCam's hit stops, slow time shouts): SlowBeat knows which speed to go back to.
		{
			const float world = RE::BSTimer::QGlobalTimeMultiplier(), target = RE::BSTimer::QGlobalTimeMultiplierTarget();
			if (const float want = _slowMoRequest.exchange(0.0f); want > 0.0f && _beat.Begin(want, _slowMoRequestSec.load(), world) && world < 0.98f) {
				logger::info("SovereignCamera: slow-mo begins while somebody else has the world at {:.2f}, afterwards it goes back to {:.2f}", world, _beat.Base());
			}
			auto* const magic = a_player ? a_player->AsMagicTarget() : nullptr;
			const bool  spell = !_beat.On() && world < 0.98f && magic && magic->HasEffectWithArchetype(RE::MagicTarget::Archetype::kSlowTime);
			const bool  was = _beat.On();
			const float now = _beat.Step(a_wallDt, world, target, spell);
			if (std::abs(now - world) > 0.001f || (was && std::abs(now - target) > 0.001f)) {
				if (!was) logger::info("SovereignCamera: somebody put back our slow-mo speed {:.2f} after it had ended, world is at {:.2f} again", world, now);
				SetWorldTime(now);
			}
			if (!_beat.On()) NoteWorldTime(_beat.Base());
			if (was) {
				SovereignPoseDriver::Get().GuardPlayerVelocity(0.40f);
				if (!_beat.On()) logger::info("SovereignCamera: slow-mo ended, restoring world timescale to {:.2f}", now);
			}
		}

		// The sounds come back a little before time does
		Stillness::Get().Tick(_beat.Quiet(), a_wallDt);

		// Stray-timescale diagnostic: the engine value should match what this mod last commanded
		{
			static float s_strayAccum = 0.0f;
			const float worldScale = RE::BSTimer::QGlobalTimeMultiplier();
			const float cmdScale = CommandedWorldTime();
			if (std::abs(worldScale - cmdScale) > 0.02f) {
				s_strayAccum += a_wallDt;
				if (s_strayAccum >= 5.0f) {
					s_strayAccum = 0.0f;
					logger::warn("SovereignCamera: engine timescale {:.2f} differs from commanded {:.2f} for 5 s (external writer?)", worldScale, cmdScale);
				}
			} else {
				s_strayAccum = 0.0f;
			}
		}

		// Killmove zoom runs with any camera mod, see AfterCamera
		TickKillZoom(a_wallDt);
		if (!_lastHook) PerilMark::Get().Place(RE::PlayerCamera::GetSingleton());

		// 2) Camera: yield entirely to SmoothCam or CinemaCam when either is loaded
		if (ExternalCameraPresent()) {
			_lastAppliedShakeY = 0.0f;
			return;
		}

		auto* cam = RE::PlayerCamera::GetSingleton();
		if (!a_player || !cam || !cam->currentState || cam->currentState->id != RE::CameraState::kThirdPerson) {
			_lastAppliedShakeY = 0.0f;
			return;
		}
		auto* tps = static_cast<RE::ThirdPersonState*>(cam->currentState.get());

		// 2a) Smooth delta-only dynamic combat zoom pullback
		if (GetSettings().dynamicCameraEnabled) {
			const float diff = _targetExtraZoom - _curExtraZoom;
			if (std::abs(diff) > 0.002f) {
				const float step = diff * std::min(1.0f, a_wallDt * 1.65f);
				_curExtraZoom += step;
				tps->targetZoomOffset = std::clamp(tps->targetZoomOffset + step, -0.2f, 1.0f);
			}
		}

		// 2b) Zero-mean damped camera punch on parry and impact (no permanent pitch drift)
		if (_lastAppliedShakeY != 0.0f) {
			tps->freeRotation.y -= _lastAppliedShakeY;
			_lastAppliedShakeY = 0.0f;
		}
		if (_shakeRemain > 0.0f) {
			_shakeRemain = std::max(0.0f, _shakeRemain - a_wallDt);
			const float env = _shakeRemain / 0.16f;
			const float offsetY = std::sin(_shakeRemain * 140.0f) * _shakeAmp * env * 0.012f;
			tps->freeRotation.y += offsetY;
			_lastAppliedShakeY = offsetY;
		} else {
			_shakeAmp = 0.0f;
		}
	}
}
