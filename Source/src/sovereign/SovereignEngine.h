#pragma once

#include <atomic>
#include <chrono>
#include <string>

namespace TPC::Sovereign
{
	class SovereignEngine
	{
	public:
		static SovereignEngine& Get();

		// Lifecycle hooks called cleanly from main.cpp
		void OnPostLoad();
		void OnDataLoaded();
		void OnGameReset(bool a_loadStarting);
		void OnSaveGame();

		// False from the moment a load starts until the player stands in the world again. Hooks that see every actor check it first.
		static bool InWorld() { return s_inWorld.load(std::memory_order_acquire); }

		bool IsEnabled() const { return _enabled; }
		const std::string& BaseError() const { return _baseError; }  // why there are no base moves
		void OnPlayerTick(RE::PlayerCharacter* a_player, float a_delta);

	private:
		void InstallPlayerTickHook();
		void LoadBase();

		bool                                  _enabled{ true };
		bool                                  _dataLoadedInstalled{ false };
		bool                                  _standDown{ false };  // another plugin already owns combat
		std::chrono::steady_clock::time_point _loadStarted{ std::chrono::steady_clock::now() };
		static inline std::atomic<bool>       s_inWorld{ false };
		std::chrono::steady_clock::time_point _lastWallTick{};
		std::string                           _baseError;
	};
}
