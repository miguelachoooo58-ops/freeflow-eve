#pragma once

#include <cstdint>
#include <string>
#include <vector>

// The clip data itself, without anything of the game: PackImporter and its offline test use it too.
namespace TPC::Sovereign
{
	enum class ClipCategory : std::uint16_t
	{
		kIdleGuard    = 0,
		kLightAttack  = 1,
		kHeavyAttack  = 2,
		kDodgeStep    = 3,
		kDodgeRoll    = 4,
		kBlockHit     = 5,
		kParryDeflect = 6,
		kGuardCounter = 7,
		kDodgeAttack  = 8,
		kStagger      = 9,
		kGuardBreak   = 10,
		kPairedAtk    = 11,
		kPairedVic    = 12,
		kBash         = 13
	};

	enum class WeaponClassId : std::uint16_t
	{
		kAny          = 0,
		kSword1H      = 1,
		kAxeMace1H    = 2,
		kDagger       = 3,
		kDualWield    = 4,
		kGreatsword2H = 5,
		kHeavy2H      = 6,
		kUnarmed      = 7
	};

	struct BoneTransform
	{
		float pos[3]{ 0.0f, 0.0f, 0.0f };
		float rot[4]{ 0.0f, 0.0f, 0.0f, 1.0f };  // x, y, z, w (Havok order!)
		float scale[3]{ 1.0f, 1.0f, 1.0f };
	};
	static_assert(sizeof(BoneTransform) == 40);

	struct SkeletonBoneInfo
	{
		std::int16_t  parentIndex{ -1 };
		std::string   name;
		BoneTransform refPose;
		bool          isUpperBody{ false };
		bool          isSkipped{ false };
		bool          isPelvisRoot{ false };
		bool          isRootBone{ false };
	};

	struct ClipAnnotation
	{
		float       time{ 0.0f };
		std::string text;
	};

	struct ClipData
	{
		std::string                id;
		ClipCategory               category{ ClipCategory::kIdleGuard };
		WeaponClassId              weaponClass{ WeaponClassId::kAny };
		std::uint32_t              numFrames{ 0 };
		float                      duration{ 0.0f };

		// Measured by ClipForge (seconds of clip time, Skyrim units, degrees). File order matches meta[0..11].
		float                      strikeStart{ 0.25f };     // blade starts to accelerate; the windup ends here
		float                      activeStart{ 0.28f };     // hit window
		float                      activeEnd{ 0.45f };
		float                      cancelStart{ 0.55f };     // earliest natural chain point
		float                      recoveryEnd{ 0.85f };     // leave the clip here, before authored frozen follow-through poses
		float                      idealStrikeDist{ 90.0f }; // distance to the target at impact
		float                      impactTime{ 0.30f };      // blade first touches a target standing there
		float                      maxReach{ 0.0f };         // furthest target the blade touches; 0 = not an attack
		float                      totalForwardDisp{ 0.0f };
		float                      totalLateralDisp{ 0.0f };
		float                      refBlade{ 0.0f };         // blade length used for the measurement
		float                      strikeYawDeg{ 0.0f };     // bearing of the target relative to facing (+right) that the blade passes through
		std::vector<ClipAnnotation> annotations;
		std::vector<BoneTransform>  rootMotion;  // [numFrames], Havok meters + quat (cumulative from frame 0)
		std::vector<BoneTransform>  frames;      // [numFrames * numBones], local bone transforms in Havok units
	};
}
