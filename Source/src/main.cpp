#include "Config.h"
#include "MenuUI.h"
#include "RuntimeCheck.h"
#include "Version.h"
#include "sovereign/SovereignEngine.h"

SKSEPluginInfo(
	.Version = TPC::kModVersion,
	.Name = "FreeflowCombat"sv,
	.Author = "Praisetheford"sv,
	.SupportEmail = ""sv,
	.StructCompatibility = SKSE::StructCompatibility::Independent,
	.RuntimeCompatibility = SKSE::VersionIndependence::AddressLibrary,
	.MinimumSKSEVersion = REL::Version{ 0, 0, 0, 0 })

namespace
{
	void OnMessage(SKSE::MessagingInterface::Message* a_msg)
	{
		if (!a_msg) return;
		auto& engine = TPC::Sovereign::SovereignEngine::Get();
		switch (a_msg->type) {
		case SKSE::MessagingInterface::kPostLoad:
			TPC::LoadSettings();
			engine.OnPostLoad();
			break;
		case SKSE::MessagingInterface::kDataLoaded:
			engine.OnDataLoaded();
			TPC::MenuUI::Register();
			logger::info("Freeflow Combat {} on Skyrim {}", TPC::kModVersionText, REL::Module::get().version().string("."));
			break;
		case SKSE::MessagingInterface::kSaveGame:
			engine.OnSaveGame();
			break;
		case SKSE::MessagingInterface::kPreLoadGame:
		case SKSE::MessagingInterface::kPostLoadGame:
		case SKSE::MessagingInterface::kNewGame:
			engine.OnGameReset(a_msg->type == SKSE::MessagingInterface::kPreLoadGame);
			break;
		default:
			break;
		}
	}

	bool RuntimeIsNewEnough()
	{
		const auto v = TPC::RuntimeCheck::Loaded();
		if (!TPC::RuntimeCheck::TooOld(v)) return true;
		wchar_t text[640]{};
		::swprintf_s(text,
			L"Freeflow Combat needs a newer Microsoft Visual C++ Redistributable.\n\nFound: %u.%u\nNeeded: %u.%u or later (x64)\n\n"
			L"Install the current \"Visual C++ v14 Redistributable (x64)\" from Microsoft, then start the game again. Until then this mod stays off, and the game runs without it.",
			v.major, v.minor, TPC::RuntimeCheck::kMajor, TPC::RuntimeCheck::kMinor);
		::MessageBoxW(nullptr, text, L"Freeflow Combat", MB_OK | MB_ICONWARNING | MB_SETFOREGROUND | MB_TOPMOST);
		return false;
	}

	// FreeflowCombat.log becomes FreeflowCombat.prev.log, so starting the game again does not lose the log of a crash
	void KeepPreviousLog()
	{
		const auto dir = SKSE::log::log_directory();
		if (!dir) return;
		std::error_code ec;
		if (std::filesystem::exists(*dir / L"FreeflowCombat.log", ec)) {
			std::filesystem::copy_file(*dir / L"FreeflowCombat.log", *dir / L"FreeflowCombat.prev.log", std::filesystem::copy_options::overwrite_existing, ec);
		}
	}
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
	if (!RuntimeIsNewEnough()) return true;  // before anything that locks, which includes the log
	KeepPreviousLog();                       // before Init, which empties the file
	SKSE::Init(a_skse, { .trampoline = true, .trampolineSize = 1024 });
	if (auto* msg = SKSE::GetMessagingInterface()) msg->RegisterListener(OnMessage);
	return true;
}
