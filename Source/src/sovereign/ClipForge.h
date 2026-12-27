#pragma once

#include "sovereign/ClipTypes.h"

#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// Turns an animation file into a clip of ours: measures where and when it hits, repairs what does not fit, and writes the timing data.
// No game code: this also runs in the offline test.
namespace TPC::Import
{
	using Sovereign::BoneTransform;
	using Sovereign::ClipData;

	struct Skeleton
	{
		std::vector<std::string>   names;  // as in the clip bank
		std::vector<int>           parent;
		std::vector<BoneTransform> ref;
		std::map<std::string, int> index;  // lower case

		int Find(const std::string& a_lower) const
		{
			const auto it = index.find(a_lower);
			return it == index.end() ? -1 : it->second;
		}
	};
	Skeleton MakeSkeleton(const std::vector<Sovereign::SkeletonBoneInfo>& a_bones);

	enum class Group { kLight, kHeavy, kCounter, kRun };
	Group                   GroupOf(const std::string& a_slot);     // l1, hL, counter2, sprint ...
	Sovereign::ClipCategory CategoryOf(const std::string& a_slot);

	// Skyrim's own animations do not say how far the body travels: the behaviour files know. kFromFeet: a file without that information gets it from
	// the feet, because the ground under a planted foot stands still. Only for animations made that way; packs state it or mean to stay in place.
	enum class Travel { kAsStated, kFromFeet };

	struct Blow
	{
		double yaw{ 0 }, reach{ 0 }, plant{ 0 }, hit{ 0 }, start{ 0 }, a0{ 0 }, a1{ 0 };
	};

	struct Attack
	{
		std::string              error;  // why it was refused; empty: usable
		ClipData                 clip;
		Blow                     blow;
		std::vector<std::string> fixed;  // what was changed
		bool                     charge{ false };  // the shield does the hitting
		double                   turned{ 0 };      // degrees the body was turned so that the blow lands straight ahead
		bool                     limb{ false };    // a foot or a hand does
		bool                     step{ false };    // nothing does, and it is meant so
		bool                     evades{ false };  // a step its author calls a dodge
		bool                     spell{ false };   // a spell does, at the author's mark
	};
	struct Style
	{
		bool limb{ false };   // judge feet and hands instead of the weapon. Only where the author has marked a blow
		bool plain{ false };  // measure only: keep the timing and the way as they are
		bool step{ false };   // no blow at all: a sidestep, a stance. Its author says when the next attack may begin
		int  part{ 0 };       // with step: a piece of a charged attack. 1 its start or loop, played to the end: what fills the charge may be written behind the mark. 2 its ending. Those need no mark for the next attack
		bool asMade{ false };  // last resort where a pack's own choice is followed: played as it is, wherever it lands. With step: without a word on when the next attack may begin
		bool trust{ false };  // with limb: nothing that could be measured lands the blow (a shield, a shoulder, the hilt), so the author's mark says when it does
		const std::function<bool(const std::string&)>* spell{ nullptr };  // not the weapon but a spell, if this says that one of the marks sends one off and none is for a blow
	};
	// a_charge: judge the shield instead of the weapon
	Attack FitAttack(const Skeleton& a_sk, const std::vector<std::uint8_t>& a_file, int a_weapon, Group a_group, bool a_charge = false, Travel a_travel = Travel::kAsStated, Style a_style = {});

	// What a body does in a dodge, a blocked hit or a stagger, before any change
	struct Look
	{
		std::string error;
		double      dur{ 0 }, travel{ 0 }, ang{ 0 }, upmin{ 0 }, headmin{ 0 }, go{ 0 }, done{ 0 }, hands{ 0 };  // hands: how far apart in the first moments
	};
	Look LookAtBody(const Skeleton& a_sk, const std::vector<std::uint8_t>& a_file, Travel a_travel = Travel::kAsStated);

	// a_slot: dodge_step_f, bh_sword_n1, rb_m2, open_parried, thrown_weapon_1, parry_shield_1 ... a_way: wanted direction of a dodge in degrees
	ClipData MakeBody(const Skeleton& a_sk, const std::vector<std::uint8_t>& a_file, const std::string& a_slot, const Look& a_look, std::optional<double> a_way, std::vector<std::string>& a_notes, Travel a_travel = Travel::kAsStated);
	ClipData MakePose(const Skeleton& a_sk, const std::vector<std::uint8_t>& a_file, const std::string& a_id, double a_until);  // a guard, a crouch: stays where it is
	ClipData MakeBash(const Skeleton& a_sk, const std::vector<std::uint8_t>& a_file, const std::string& a_id, int a_weapon, bool a_shield, bool a_pack = false);  // throws if nothing hits

	// Joints that spin nearly all the way round within a few frames take the short way instead
	int           Unwind(const Skeleton& a_sk, ClipData& a_clip);
	std::uint64_t PoseHash(const Skeleton& a_sk, const ClipData& a_clip);  // the same for the same moves
	bool          WriteClips(const std::filesystem::path& a_file, const Skeleton& a_sk, const std::vector<ClipData>& a_clips);  // packed, as ClipBank reads it
}
