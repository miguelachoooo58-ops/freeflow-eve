#include "sovereign/SovereignEngine.h"
#include "Config.h"
#include "sovereign/Clash.h"
#include "sovereign/AimAssist.h"
#include "sovereign/ClipBank.h"
#include "sovereign/GameBase.h"
#include "sovereign/GameVersion.h"
#include "sovereign/HkxFile.h"
#include "sovereign/Movesets.h"
#include "sovereign/Poise.h"
#include "sovereign/PlayerFacing.h"
#include "sovereign/SovereignPoseDriver.h"
#include "sovereign/Stillness.h"
#include "sovereign/SovereignInput.h"
#include "sovereign/SovereignFSM.h"
#include "sovereign/SovereignHitEngine.h"
#include "sovereign/SovereignPairedFinisher.h"
#include "sovereign/SovereignEnemyDirector.h"
#include "sovereign/SovereignCamera.h"

#include <Windows.h>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <thread>

namespace TPC::Sovereign
{
	namespace
	{
		std::filesystem::path GetPluginDir()
		{
			HMODULE mod = nullptr;
			::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&GetPluginDir), &mod);
			std::wstring buf(MAX_PATH * 4, L'\0');
			const DWORD n = ::GetModuleFileNameW(mod, buf.data(), static_cast<DWORD>(buf.size()));
			buf.resize(n);
			return std::filesystem::path(buf).parent_path();
		}

		// From wherever the game would take it: an archive, or a loose file of a mod that replaces it
		std::vector<std::uint8_t> ReadGameFile(const std::string& a_path)
		{
			std::vector<std::uint8_t> b;
			{
				RE::BSResourceNiBinaryStream s("meshes\\" + a_path);
				if (s.good() && s.stream->totalSize > 64 && s.stream->totalSize < 32u << 20) {
					b.resize(s.stream->totalSize);
					if (s.read(b.data(), static_cast<std::uint32_t>(b.size()))) return b;
				}
			}
			return Import::ReadBytes(std::filesystem::path("Data") / "meshes" / a_path);
		}

		struct SovereignPlayerTickHook
		{
			static void thunk(RE::PlayerCharacter* a_this, float a_delta)
			{
				func(a_this, a_delta);
				if (a_this && SovereignEngine::Get().IsEnabled()) {
					SovereignEngine::Get().OnPlayerTick(a_this, a_delta);
				}
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	SovereignEngine& SovereignEngine::Get()
	{
		static SovereignEngine instance;
		return instance;
	}

	void SovereignEngine::OnPostLoad()
	{
		// Both plugins own the same things (attack start, combat styles, movement, facing). Two owners is how a session ends up stuck.
		if (::GetModuleHandleW(L"FreeFlowCombatPrototype.dll")) {
			_standDown = true;
			logger::error("SovereignEngine: FreeFlowCombatPrototype.dll is loaded as well. Both replace the same combat systems, so this mod installs nothing this session");
			return;
		}
		if (!GameVersion::Supported()) {
			_standDown = true;
			return;
		}
		SovereignPoseDriver::Get().Install();
		SovereignHitEngine::Get().Install();
		Stillness::Install();
	}

	void SovereignEngine::OnDataLoaded()
	{
		if (_dataLoadedInstalled || _standDown) return;
		_dataLoadedInstalled = true;

		LoadBase();
		Poise::Load();

		// What the importer makes goes next to the logs: the mod's own folder may be read-only, and with Mod Organizer it would end up in "Overwrite".
		// The folder in the mod itself is for movesets that were made elsewhere.
		std::vector<std::filesystem::path> sets{ GetPluginDir() / L"FreeflowCombat" / L"movesets" };
		const auto                         logs = SKSE::log::log_directory();
		if (logs) sets.insert(sets.begin(), *logs / L"FreeflowCombat" / L"movesets");
		Movesets::Get().LoadIndex(sets);
		if (logs) Movesets::Get().Import(sets.front(), false);
		SovereignPoseDriver::Get().InstallMotionHooks();
		SovereignHitEngine::Get().OnDataLoaded();
		{
			const auto clips = ReadGameFile("animationdatasinglefile.txt"), sets = ReadGameFile("animationsetdatasinglefile.txt");
			const auto text = [](const std::vector<std::uint8_t>& b) { return std::string_view(reinterpret_cast<const char*>(b.data()), b.size()); };
			SovereignEnemyDirector::Get().LoadAttacks(text(clips), text(sets));
		}
		SovereignEnemyDirector::Get().Install();
		SovereignInput::Get().Install();
		PlayerFacing::Get().Install();
		AimAssist::Get().Install();
		InstallPlayerTickHook();
	}

	// The moves everybody has: made from the animations of this game, and kept next to the logs until one of those files changes
	void SovereignEngine::LoadBase()
	{
		const auto      t0 = std::chrono::steady_clock::now();
		Import::FileMap files;
		for (const auto& f : Import::BaseFiles()) {
			if (auto b = ReadGameFile(f); !b.empty()) files.emplace(f, std::move(b));
		}
		const auto logs = SKSE::log::log_directory();
		const auto dir = (logs ? *logs : GetPluginDir()) / L"FreeflowCombat" / L"base";
		const auto bank = dir / L"base.tpcb", note = dir / L"base.txt";
		const auto stamp = Import::BaseStamp(files);
		std::string had;
		std::getline(std::ifstream(note), had);
		const auto ms = [&] { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count(); };
		if (had == stamp && ClipBank::Get().LoadFromFile(bank)) {
			logger::info("SovereignEngine: base moves loaded, unchanged since the last start ({} of {} files, {} ms)", files.size(), Import::BaseFiles().size(), ms());
			return;
		}
		std::error_code ec;
		std::filesystem::remove(note, ec);
		const auto made = Import::MakeBase(files, bank, std::clamp(static_cast<int>(std::thread::hardware_concurrency()), 1, 8));
		if (made.ok && ClipBank::Get().LoadFromFile(bank)) {
			std::ofstream(note, std::ios::trunc) << stamp << "\n" << made.report;
			logger::info("SovereignEngine: {} base moves made from {} of the game's animations in {} ms", made.clips, files.size(), ms());
			return;
		}
		_baseError = made.ok ? "the base moves could not be read back" : made.error;
		logger::error("SovereignEngine: no base moves ({}), vanilla combat stays active. {} of {} files were found", _baseError, files.size(), Import::BaseFiles().size());
	}

	void SovereignEngine::OnSaveGame()
	{
		// Waiting enemies run on calmer copies of their combat style. A save must never point at one of those.
		SovereignEnemyDirector::Get().RestoreStyles();
		SovereignPoseDriver::Get().HandBackUpdates();
	}

	void SovereignEngine::OnGameReset(bool a_loadStarting)
	{
		if (_standDown) {
			if (!a_loadStarting) RE::SendHUDMessage::ShowHUDMessage(GameVersion::WhyOff().empty() ? "Freeflow Combat is off: disable FreeFlowCombatPrototype to use it." : ("Freeflow Combat is off: " + GameVersion::WhyOff() + ".").c_str());
			return;
		}
		// Every hook passes straight through from here until the player is back in the world
		s_inWorld.store(false, std::memory_order_release);
		_loadStarted = std::chrono::steady_clock::now();
		logger::info("SovereignEngine: {}", a_loadStarting ? "load started, hooks passive" : "load finished, waiting for the player");
		SovereignPairedFinisher::Get().Clear();
		SovereignPoseDriver::Get().ClearAll();
		SovereignInput::Get().Clear();
		SovereignFSM::Get().ClearAll();
		Movesets::Get().Forget();
		PlayerFacing::Get().Clear();
		Clash::Clear();
		AimAssist::Get().Clear();
		SovereignEnemyDirector::Get().Clear();
		SovereignCamera::Get().Clear();
		_lastWallTick = {};
	}

	void SovereignEngine::InstallPlayerTickHook()
	{
		REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE_PlayerCharacter[0] };
		SovereignPlayerTickHook::func = vtbl.write_vfunc(0xAD, SovereignPlayerTickHook::thunk);
	}

	void SovereignEngine::OnPlayerTick(RE::PlayerCharacter* a_player, float a_delta)
	{
		if (!_enabled || !a_player) return;
		RefreshSettings();

		const auto now = std::chrono::steady_clock::now();
		float wallDt = 1.0f / 60.0f;
		if (_lastWallTick.time_since_epoch().count() != 0) {
			wallDt = std::clamp(std::chrono::duration<float>(now - _lastWallTick).count(), 0.001f, 0.05f);
		}
		_lastWallTick = now;

		const float gameDt = std::clamp(a_delta, 0.001f, 0.05f);

		// SKSE Menu Framework (our own menu too) and "tfc 1" stop the world without pausing the game: this tick goes on, the enemies do not
		const auto* world = RE::Main::GetSingleton();
		if (world && world->GetRuntimeData().freezeTime) {
			Stillness::Get().Release();
			return;
		}

		auto* ui = RE::UI::GetSingleton();
		if ((ui && (ui->GameIsPaused() || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME))) || !a_player->Is3DLoaded()) {
			return;
		}
		if (!s_inWorld.exchange(true, std::memory_order_acq_rel)) {
			SovereignCamera::Get().InstallLast();
			logger::info("SovereignEngine: player is in the world, hooks active ({:.1f} s)", std::chrono::duration<float>(now - _loadStarted).count());
		}
		// Have the moves in memory before the first blow, not after it
		static float s_prepare = 0.0f;
		if ((s_prepare -= wallDt) <= 0.0f) {
			s_prepare = 0.25f;
			// The movesets are cut differently for the animators' own timing, so changing that makes them anew
			static bool timing = GetSettings().keepAnimatorTiming;
			if (const auto now2 = Movesets::Get().GetImport(); timing != GetSettings().keepAnimatorTiming && !now2.running && !now2.out.empty()) {
				timing = GetSettings().keepAnimatorTiming;
				Movesets::Get().Import(now2.out, false);
			}
			Movesets::Get().For(a_player, SovereignFSM::ClassifyWeapon(a_player), "");
			Movesets::Get().Prepare();
		}

		// Without a usable bank every Sovereign hook stays passive and vanilla combat keeps working. Say so once, loudly.
		if (!ClipBank::Get().IsLoaded()) {
			static bool told = false;
			if (!told) {
				told = true;
				RE::SendHUDMessage::ShowHUDMessage("Freeflow Combat could not use the game's animations and is off. The log says why.");
			}
		}

		// The order matters: input, decisions, bodies, blows, camera
		Clash::Tick(a_player, gameDt);
		SovereignInput::Get().Update(wallDt);
		SovereignFSM::Get().TickPlayer(a_player, gameDt);
		if (!SovereignInput::BeastForm()) SovereignFSM::Get().RecoverStamina(a_player, gameDt);
		AimAssist::Get().Tick(a_player, gameDt);
		PlayerFacing::Get().Tick(a_player, gameDt);
		SovereignFSM::Get().TickNPCs(a_player, gameDt);
		SovereignEnemyDirector::Get().Tick(a_player, gameDt);
		SovereignPairedFinisher::Get().Tick(gameDt);
		SovereignPoseDriver::Get().TickMotionMainThread(a_player, gameDt);
		SovereignHitEngine::Get().Tick(a_player, gameDt);
		SovereignCamera::Get().Tick(a_player, wallDt);
	}
}

// =========================================================================
// For test plugins that watch a fight from outside
// =========================================================================
extern "C" __declspec(dllexport) int TPC_GetSovereignState(
	std::uint32_t a_formID,
	bool*         a_outActiveHit,
	bool*         a_outInPaired,
	char*         a_outClipBuf,
	int           a_bufCap,
	bool*         a_outIFrame)
{
	auto& fsm = TPC::Sovereign::SovereignFSM::Get();
	const auto st = fsm.GetStateCopy(a_formID);
	if (a_outActiveHit) *a_outActiveHit = st.hitWindowActive;
	if (a_outInPaired) *a_outInPaired = (st.state == TPC::Sovereign::CombatState::kPairedFinisher);
	if (a_outIFrame) *a_outIFrame = fsm.IsInIFrames(a_formID);
	if (a_outClipBuf && a_bufCap > 0) {
		a_outClipBuf[0] = '\0';
		float t = 0.0f, dur = 0.0f;
		bool fin = false;
		const TPC::Sovereign::ClipData* clip = nullptr;
		if (TPC::Sovereign::SovereignPoseDriver::Get().GetPlaybackStatus(a_formID, t, dur, fin, clip) && clip) {
			const std::size_t n = std::min<std::size_t>(clip->id.size(), static_cast<std::size_t>(a_bufCap - 1));
			std::memcpy(a_outClipBuf, clip->id.data(), n);
			a_outClipBuf[n] = '\0';
		}
	}
	return static_cast<int>(st.state);
}

extern "C" __declspec(dllexport) std::uint64_t TPC_GetParryCounter(
	std::uint32_t* a_outAttackerID,
	float*         a_outX,
	float*         a_outY,
	float*         a_outZ)
{
	auto& he = TPC::Sovereign::SovereignHitEngine::Get();
	if (a_outAttackerID) *a_outAttackerID = he.GetLastParryAttacker();
	const auto p = he.GetLastParryPos();
	if (a_outX) *a_outX = p.x;
	if (a_outY) *a_outY = p.y;
	if (a_outZ) *a_outZ = p.z;
	return he.GetParryCounter();
}

extern "C" __declspec(dllexport) std::uint64_t TPC_GetPlayerContactCounter()
{
	return TPC::Sovereign::SovereignHitEngine::Get().GetPlayerContactCounter();
}

extern "C" __declspec(dllexport) std::uint64_t TPC_GetEnemyContactCounter()
{
	return TPC::Sovereign::SovereignHitEngine::Get().GetEnemyContactCounter();
}
