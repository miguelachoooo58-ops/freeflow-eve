#pragma once

#include <filesystem>
#include <functional>
#include <string>

namespace TPC::Import
{
	// Which mod a file in the game's Data folder comes from. Mod Organizer: the folder the file really lies in. Vortex: its list of deployed files.
	// Installed by hand: nobody knows, the answer is empty. The returned function may be called from any thread.
	std::function<std::string(const std::filesystem::path&)> OwnerLookup(const std::filesystem::path& a_data);
}
