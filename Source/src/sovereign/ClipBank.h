#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

#include "sovereign/ClipTypes.h"

namespace TPC::Sovereign
{
	// Maps clip skeleton bone indices to a specific actor's Havok skeleton indices (cached per skeleton ptr)
	struct SkeletonBoneMap
	{
		std::vector<std::int16_t>  clipToActorBone;  // size = bank.numBones, -1 if missing
		std::vector<bool>          actorBoneIsUpper; // size = actorNumBones
		std::vector<bool>          actorBoneIsLimb;  // the large joints one sees: spine, upper and lower arms, thighs, calves, COM
		std::vector<BoneTransform> actorRefPose;     // size = actorNumBones (preserves race/sex proportions!)
		float                      heightScale{ 1.0f };
		std::int16_t               pelvisActorBone{ -1 };
		std::int16_t               rootActorBone{ -1 };
		std::int16_t               comActorBone{ -1 };
		std::int16_t               spine1ActorBone{ -1 };
		std::int16_t               spine2ActorBone{ -1 };
		std::int16_t               headActorBone{ -1 };
		std::int16_t               lUpperArmActorBone{ -1 };
		std::int16_t               rUpperArmActorBone{ -1 };
		std::int16_t               weaponActorBone{ -1 };
		std::int16_t               shieldActorBone{ -1 };
		std::int16_t               lHandActorBone{ -1 };
		std::int16_t               rHandActorBone{ -1 };
		std::int16_t               lFootActorBone{ -1 };
		std::int16_t               rFootActorBone{ -1 };
	};

	class ClipBank
	{
	public:
		static ClipBank& Get();

		bool LoadFromFile(const std::filesystem::path& a_path);
		bool ReadClips(const std::filesystem::path& a_path, std::vector<ClipData>& a_out) const;  // the clips of another file with the same skeleton; any thread
		static void Smooth(ClipData& a_clip);  // what reading a file does to every clip in it
		void Clear();

		bool IsLoaded() const { return !_clips.empty() && !_skeleton.empty(); }
		std::uint32_t GetFps() const { return _fps; }
		const std::vector<SkeletonBoneInfo>& GetSkeleton() const { return _skeleton; }
		const std::vector<ClipData>& GetClips() const { return _clips; }

		const ClipData* FindClip(std::string_view a_id) const;

		// Build or retrieve cached bone mapping for a given Havok skeleton
		const SkeletonBoneMap& GetOrBuildBoneMap(const RE::hkaSkeleton* a_actorSkel);

		// Sample local bone transforms at a_timeSec into an hkQsTransform array (optionally upper-body only)
		void SamplePose(
			const ClipData&          a_clip,
			float                    a_timeSec,
			const SkeletonBoneMap&   a_map,
			RE::hkQsTransform*       a_outPose,
			std::int32_t             a_numActorBones,
			bool                     a_upperBodyOnly = false,
			float                    a_blendWeight = 1.0f) const;

		// Sample exact local-space root motion delta between tPrev and tCur (in Havok meters + quat)
		RE::hkQsTransform SampleRootDelta(const ClipData& a_clip, float a_tPrev, float a_tCur) const;

		// Sample cumulative root forward/lateral displacement between t0 and t1 (in Skyrim units)
		RE::NiPoint3 SampleCumulativeDispSkyrim(const ClipData& a_clip, float a_t0, float a_t1) const;

		// Helpers: hkQsTransform <-> BoneTransform + Quaternion ops
		static BoneTransform FromHkQs(const RE::hkQsTransform& a_in);
		static RE::hkQsTransform ToHkQs(const BoneTransform& a_in);
		static void QuatSlerp(const float a[4], const float b[4], float t, float out[4]);
		static void QuatMul(const float a[4], const float b[4], float out[4]);
		static void QuatConj(const float a[4], float out[4]);
		static void QuatRotateVec(const float q[4], const float v[3], float out[3]);

	private:
		void RebuildIndex();
		void ClassifyUpperBodyBones();

		std::uint32_t                                        _fps{ 60 };
		std::vector<SkeletonBoneInfo>                        _skeleton;
		std::vector<ClipData>                                _clips;
		std::unordered_map<std::string, std::size_t>         _idMap;
		std::mutex                                           _mapLock;
		std::unordered_map<const RE::hkaSkeleton*, SkeletonBoneMap> _boneMaps;
	};
}
