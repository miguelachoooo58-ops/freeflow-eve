#pragma once

#include "sovereign/ClipTypes.h"

#include <atomic>
#include <filesystem>
#include <functional>
#include <string>
#include <utility>
#include <vector>

// Builds movesets, dodges, blocked hits and hit reactions from whatever animation packs are installed. Reads their files, never changes them.
// No game code in here, so it can be tested outside the game.
namespace TPC::Import
{
	struct Options
	{
		std::filesystem::path                    data;  // the folder that holds "meshes", as the game sees it
		std::filesystem::path                    mods;  // offline instead: a folder with one folder per mod
		std::filesystem::path                    out;
		std::vector<Sovereign::SkeletonBoneInfo> bones;
		// Which mod a file comes from; empty if that cannot be told. Any thread.
		std::function<std::string(const std::filesystem::path&)> owner;
		int  threads{ 4 };
		bool force{ false };  // even if nothing has changed since the last time
		bool plain{ false };  // attacks keep the timing and the way their animator gave them
	};

	struct Progress
	{
		std::atomic<int>  stage{ 0 };  // 0 looking for packs, 1 reading, 2 measuring, 3 writing
		std::atomic<int>  done{ 0 }, total{ 0 };
		std::atomic<bool> stop{ false };
	};

	struct Result
	{
		bool        ok{ false }, changed{ false };
		int         files{ 0 }, sets{ 0 }, attacks{ 0 }, repaired{ 0 }, refused{ 0 };
		double      seconds{ 0 };
		std::string error;
	};

	Result Run(const Options& a_options, Progress& a_progress);  // never throws

	// For playing exactly what the packs' rules pick (Movesets::Attack): all attacks of one folder, made while the game runs. A folder often holds
	// one animation under many names, and those share a clip.
	struct FolderMove
	{
		std::string name;             // L3 light, P2 heavy, PA PB PL PR heavy with a direction, S1 sprint, T1 heavy sprint, BS B0 ... out of a guard
		std::size_t clip{ kNone };    // in FolderMoves::clips
		int         light{ 0 }, heavy{ 0 };  // what the file says comes next, 0: nothing
		std::string error;
		static constexpr std::size_t kNone = static_cast<std::size_t>(-1);
	};
	struct FolderMoves
	{
		std::vector<Sovereign::ClipData> clips;  // id: the name, "_charge" behind it if the shield does the hitting, "_kick" if a foot or a hand does, "_spell" if a spell does
		std::vector<std::uint64_t>       hashes; // of the files the clips are from
		std::vector<FolderMove>          moves;
	};
	FolderMoves MakeFolder(const std::vector<Sovereign::SkeletonBoneInfo>& a_bones, const std::filesystem::path& a_dir, const std::vector<std::pair<std::string, std::string>>& a_files, int a_weapon, bool a_plain = false,
		const std::function<bool(const std::string&)>& a_spell = {});  // never throws. a_spell: does this mark send off a spell that harms others?
	// "PIE.@SGVI|MCO_nextattack|3", "BFCO_NextIsPowerAttack2": how the packs say what a string goes on with
	std::pair<int, int> NextIn(const std::vector<std::uint8_t>& a_file);
}
