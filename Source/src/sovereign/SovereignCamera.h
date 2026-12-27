#pragma once

#include "sovereign/SlowBeat.h"

#include <atomic>

namespace TPC::Sovereign
{
	class SovereignCamera
	{
	public:
		static SovereignCamera& Get();

		void Clear();
		void TriggerImpactShake(float a_intensity);
		void TriggerSlowMo(float a_timeScale, float a_wallDurationSec);
		void SetDynamicZoomPullback(float a_extraZoom);
		void TriggerKillZoom(RE::FormID a_victim);  // every killmove the player starts through this mod
		void EndKillZoom();
		void Tick(RE::PlayerCharacter* a_player, float a_wallDt);
		void InstallLast();  // once in the world, when every camera mod has put its own hook in
		void BeforeCamera(RE::TESCamera* a_camera);
		void AfterCamera(RE::TESCamera* a_camera);

	private:
		void TickKillZoom(float a_wallDt);

		float _shakeRemain{ 0.0f };
		float _shakeAmp{ 0.0f };
		float _lastAppliedShakeY{ 0.0f };
		SlowBeat _beat;  // main thread
		std::atomic<float> _slowMoRequest{ 0.0f };  // timescale asked for by any thread, 0 = none
		std::atomic<float> _slowMoRequestSec{ 0.0f };
		float _targetExtraZoom{ 0.0f };
		float _curExtraZoom{ 0.0f };
		bool  _zoomActive{ false }, _zoomEnding{ false };
		float _zoomBlend{ 0.0f }, _zoomElapsed{ 0.0f }, _zoomOrig{ 0.0f };
		RE::FormID   _zoomVictim{ 0 };
		RE::NiPoint3 _zoomShift{};  // what was added to the finished camera position this frame
		bool         _lastHook{ false };
	};
}
