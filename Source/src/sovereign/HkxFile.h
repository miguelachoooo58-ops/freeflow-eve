#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

// Reads the animation out of a Skyrim SE .hkx (Havok 2010.2, 64 bit; spline compressed or uncompressed). No game code involved.
namespace TPC::Import
{
	struct HkxAnimation
	{
		double duration{ 0.0 };
		int    frames{ 0 }, tracks{ 0 };
		std::vector<std::array<double, 3>>          t, s;  // [frame * tracks + track]
		std::vector<std::array<double, 4>>          q;     // x y z w
		std::vector<std::pair<double, std::string>> annotations;
	};

	struct HkxSkeleton
	{
		std::vector<std::string>           bones;
		std::vector<int>                   parents;
		std::vector<std::array<double, 12>> pose;  // position (+1 unused), rotation x y z w, scale (+1 unused)
	};

	std::vector<std::uint8_t> ReadBytes(const std::filesystem::path& a_file);  // empty if it cannot be read
	HkxAnimation              ReadHkx(const std::vector<std::uint8_t>& a_bytes);  // throws std::runtime_error: files come from anywhere
	HkxSkeleton               ReadSkeleton(const std::vector<std::uint8_t>& a_bytes);  // the one with the most bones; the other is the ragdoll's. Throws
}
