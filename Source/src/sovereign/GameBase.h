#pragma once

#include "sovereign/PackImporter.h"

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

// The base set: the moves everybody has when no installed pack says otherwise. Made on the player's own machine from the animations of the player's
// own game (or whatever replaces them there), plus the step dodges and rolls that come with this mod. No game code: the offline test runs the same thing.
namespace TPC::Import
{
	using FileMap = std::map<std::string, std::vector<std::uint8_t>>;  // path below "meshes", as in BaseFiles(), and what is in it

	const std::vector<std::string>& BaseFiles();  // everything the base set can be made from. Not all of it has to be there.
	std::string                     BaseStamp(const FileMap& a_files);  // the same for the same files, skeleton and rules

	struct BaseResult
	{
		bool        ok{ false };
		int         clips{ 0 };
		double      seconds{ 0 };
		std::string error, report;  // report: every move, the file it was made from, what was changed, and what is missing
	};
	BaseResult MakeBase(const FileMap& a_files, const std::filesystem::path& a_out, int a_threads);  // never throws
}
