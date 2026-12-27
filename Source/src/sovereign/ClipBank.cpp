#include "sovereign/ClipBank.h"
#include "sovereign/Movesets.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>

namespace TPC::Sovereign
{
	namespace
	{
		constexpr char          kMagic[4] = { 'T', 'P', 'C', 'B' };
		constexpr std::uint32_t kVersion  = 1;
		constexpr std::uint32_t kContent  = 2;  // header flags: every bone of every frame
		constexpr std::uint32_t kPacked   = 3;  // the same, but only what moves is stored per frame
		constexpr float         kHavokToSkyrim = 69.99125f;

		struct FileHeader
		{
			char          magic[4];
			std::uint32_t version;
			std::uint32_t numBones;
			std::uint32_t numClips;
			std::uint32_t fps;
			std::uint32_t flags;
			std::uint64_t reserved;
		};
		static_assert(sizeof(FileHeader) == 32);

		template <class T>
		bool ReadVal(std::istream& is, T& v)
		{
			return static_cast<bool>(is.read(reinterpret_cast<char*>(&v), sizeof(T)));
		}

		bool ReadStr16(std::istream& is, std::string& s)
		{
			std::uint16_t len = 0;
			if (!ReadVal(is, len)) return false;
			s.resize(len);
			if (len > 0 && !is.read(s.data(), len)) return false;
			return true;
		}

		std::string ToLowerAscii(std::string_view a_sv)
		{
			std::string out;
			out.reserve(a_sv.size());
			for (char c : a_sv) {
				out.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c);
			}
			return out;
		}

		bool ContainsCI(std::string_view a_haystackLower, std::string_view a_needleLower)
		{
			return a_haystackLower.find(a_needleLower) != std::string_view::npos;
		}
	}

	ClipBank& ClipBank::Get()
	{
		static ClipBank instance;
		return instance;
	}

	void ClipBank::Clear()
	{
		_skeleton.clear();
		_clips.clear();
		_idMap.clear();
		std::scoped_lock l(_mapLock);
		_boneMaps.clear();
	}

	void ClipBank::RebuildIndex()
	{
		_idMap.clear();
		for (std::size_t i = 0; i < _clips.size(); ++i) {
			_idMap[_clips[i].id] = i;
		}
	}

	void ClipBank::ClassifyUpperBodyBones()
	{
		// Classify upper-body mask, skipped non-combat/physics/camera/sheath bones, and pelvis/COM retargeting bones.
		int spineIdx = -1;
		for (std::size_t i = 0; i < _skeleton.size(); ++i) {
			const auto low = ToLowerAscii(_skeleton[i].name);
			if (low == "npc spine [spn0]" || low == "npc spine1 [spn1]") {
				if (spineIdx < 0 || low == "npc spine [spn0]") {
					spineIdx = static_cast<int>(i);
				}
			}
			_skeleton[i].isRootBone = (low == "npc root [root]" || low == "npc");
			_skeleton[i].isPelvisRoot = (low == "npc com [com ]" || low == "npc pelvis [pelv]");
			_skeleton[i].isSkipped =
				ContainsCI(low, "camera") ||
				ContainsCI(low, "weaponsword") || ContainsCI(low, "weaponaxe") ||
				ContainsCI(low, "weaponback") || ContainsCI(low, "weaponbow") ||
				ContainsCI(low, "weapondagger") || ContainsCI(low, "weaponmace") ||
				ContainsCI(low, "weaponstaff") || ContainsCI(low, "quiver") ||
				ContainsCI(low, "skirt") || ContainsCI(low, "belly") ||
				ContainsCI(low, "wing") || ContainsCI(low, "anus") ||
				ContainsCI(low, "breast") || ContainsCI(low, "butt") ||
				ContainsCI(low, "tail") || ContainsCI(low, "cloak") ||
				ContainsCI(low, "cape") || ContainsCI(low, "hair") ||
				ContainsCI(low, "hdt") || ContainsCI(low, "smp") ||
				ContainsCI(low, "braid") || ContainsCI(low, "pony") ||
				ContainsCI(low, "cme ");
		}
		for (std::size_t i = 0; i < _skeleton.size(); ++i) {
			bool upper = false;
			int cur = static_cast<int>(i);
			for (int hop = 0; hop < 32 && cur >= 0 && cur < static_cast<int>(_skeleton.size()); ++hop) {
				const auto low = ToLowerAscii(_skeleton[cur].name);
				if (cur == spineIdx || ContainsCI(low, "spine") ||
				    ContainsCI(low, "clavicle") || ContainsCI(low, "upperarm") ||
				    ContainsCI(low, "forearm") || ContainsCI(low, "hand") ||
				    ContainsCI(low, "neck") || ContainsCI(low, "head") ||
				    low == "weapon" || low == "shield") {
					upper = true;
					break;
				}
				cur = _skeleton[cur].parentIndex;
			}
			_skeleton[i].isUpperBody = upper;
		}
	}

	static bool ReadPackedFrames(std::istream& is, ClipData& c, std::uint32_t a_bones)
	{
		std::vector<std::uint8_t>  moves(a_bones);
		std::vector<BoneTransform> first(a_bones);
		if (c.numFrames == 0 || c.numFrames > 20000 || !is.read(reinterpret_cast<char*>(moves.data()), a_bones) ||
		    !is.read(reinterpret_cast<char*>(first.data()), static_cast<std::streamsize>(a_bones * sizeof(BoneTransform)))) return false;
		c.frames.resize(static_cast<std::size_t>(c.numFrames) * a_bones);
		for (std::uint32_t f = 0; f < c.numFrames; ++f) std::copy(first.begin(), first.end(), c.frames.begin() + static_cast<std::ptrdiff_t>(f) * a_bones);
		std::vector<std::uint32_t> bones;
		const auto                 pick = [&](std::uint8_t a_bit) {
			bones.clear();
			for (std::uint32_t b = 0; b < a_bones; ++b) {
				if (moves[b] & a_bit) bones.push_back(b);
			}
		};
		std::vector<float>        v;
		std::vector<std::int16_t> q;
		const auto                three = [&](std::uint8_t a_bit, float (BoneTransform::*a_part)[3]) {
			pick(a_bit);
			v.resize(bones.size() * c.numFrames * 3);
			if (v.empty()) return true;
			if (!is.read(reinterpret_cast<char*>(v.data()), static_cast<std::streamsize>(v.size() * sizeof(float)))) return false;
			const float* p = v.data();
			for (std::uint32_t f = 0; f < c.numFrames; ++f) {
				for (auto b : bones) {
					for (float& x : c.frames[static_cast<std::size_t>(f) * a_bones + b].*a_part) x = *p++;
				}
			}
			return true;
		};
		if (!three(1, &BoneTransform::pos)) return false;
		pick(2);
		q.resize(bones.size() * c.numFrames * 4);
		if (!q.empty() && !is.read(reinterpret_cast<char*>(q.data()), static_cast<std::streamsize>(q.size() * sizeof(std::int16_t)))) return false;
		const std::int16_t* p = q.data();
		for (std::uint32_t f = 0; f < c.numFrames; ++f) {
			for (auto b : bones) {
				auto& r = c.frames[static_cast<std::size_t>(f) * a_bones + b].rot;
				float n = 0.0f;
				for (float& x : r) {
					x = static_cast<float>(*p++) / 32767.0f;
					n += x * x;
				}
				n = 1.0f / std::sqrt(std::max(n, 1e-6f));
				for (float& x : r) x *= n;
			}
		}
		return three(4, &BoneTransform::scale);
	}

	// Many animations were made at 30 frames a second and brought to 60 with straight lines in between. At full speed nobody sees that. Slowed
	// down for a readable wind-up, every joint visibly changes its speed at each key, and the enemy seems to run at half the frame rate.
	// The frames in between are put on a curve through the keys, and what still flickers from one frame to the next is evened out.
	// a_first, a_last: the numbers of a BoneTransform (position 0..2, rotation 3..6) that show where the keys are
	static bool SmoothFrames(std::vector<BoneTransform>& a_rows, std::size_t n, std::size_t a_tracks, int a_first, int a_last)
	{
		constexpr int kNumbers = 7;
		static_assert(sizeof(BoneTransform) == 10 * sizeof(float));
		if (n < 8 || a_rows.size() != n * a_tracks) return false;
		const auto at = [&](std::size_t f, std::size_t b) { return a_rows[f * a_tracks + b].pos; };
		double     bend[2]{};
		for (std::size_t b = 0; b < a_tracks; ++b) {
			for (std::size_t f = 1; f < n; ++f) {  // q and -q are the same turn: keep to one side
				float *p = at(f - 1, b) + 3, *q = at(f, b) + 3;
				if (p[0] * q[0] + p[1] * q[1] + p[2] * q[2] + p[3] * q[3] < 0.0f) {
					for (int k = 0; k < 4; ++k) q[k] = -q[k];
				}
			}
			for (std::size_t f = 1; f + 1 < n; ++f) {
				float sum = 0.0f;
				for (int k = a_first; k < a_last; ++k) {
					const float x = at(f + 1, b)[k] - 2.0f * at(f, b)[k] + at(f - 1, b)[k];
					sum += x * x;
				}
				bend[f & 1] += std::sqrt(sum);
			}
		}
		const std::size_t  key = bend[1] > bend[0] ? 1 : 0;  // straight lines bend only at the keys
		const bool         keyed = bend[key] > 3.0 * bend[1 - key] && bend[key] > 1e-3;
		std::vector<float> x(n * kNumbers);
		for (std::size_t b = 0; b < a_tracks; ++b) {
			for (std::size_t f = 0; f < n; ++f) std::copy_n(at(f, b), kNumbers, x.data() + f * kNumbers);
			if (keyed) {
				for (std::size_t f = 1; f + 1 < n; ++f) {
					if ((f & 1) == key) continue;
					const float *k0 = &x[(f >= 3 ? f - 3 : f - 1) * kNumbers], *k1 = &x[(f - 1) * kNumbers], *k2 = &x[(f + 1) * kNumbers], *k3 = &x[(f + 3 < n ? f + 3 : f + 1) * kNumbers];
					float*       o = &x[f * kNumbers];
					for (int k = 0; k < kNumbers; ++k) o[k] = (9.0f * (k1[k] + k2[k]) - k0[k] - k3[k]) / 16.0f;
					const float len = std::sqrt(o[3] * o[3] + o[4] * o[4] + o[5] * o[5] + o[6] * o[6]);
					for (int k = 3; k < 7 && len > 1e-4f; ++k) o[k] /= len;
				}
			}
			for (std::size_t f = 1; f + 1 < n; ++f) {
				const float *a = &x[(f >= 2 ? f - 2 : 0) * kNumbers], *c = &x[(f - 1) * kNumbers], *d = &x[f * kNumbers], *e = &x[(f + 1) * kNumbers], *g = &x[std::min(f + 2, n - 1) * kNumbers];
				float*       o = at(f, b);
				for (int k = 0; k < kNumbers; ++k) o[k] = (10.0f * d[k] + 4.0f * (c[k] + e[k]) - a[k] - g[k]) / 16.0f;
				const float len = std::sqrt(o[3] * o[3] + o[4] * o[4] + o[5] * o[5] + o[6] * o[6]);
				if (len > 1e-4f) {
					for (int k = 3; k < 7; ++k) o[k] /= len;
				} else {
					std::copy_n(d + 3, 4, o + 3);
				}
			}
		}
		return keyed;
	}

	static bool SmoothClip(ClipData& c, std::uint32_t a_bones)
	{
		SmoothFrames(c.rootMotion, c.rootMotion.size(), 1, 0, 3);
		return SmoothFrames(c.frames, c.numFrames, a_bones, 3, 7);
	}

	static bool ReadBank(const std::filesystem::path& a_path, FileHeader& hdr, std::vector<SkeletonBoneInfo>& skel, std::vector<ClipData>& clips)
	{
		std::ifstream is(a_path, std::ios::binary);
		if (!is.is_open()) return false;

		if (!ReadVal(is, hdr)) return false;
		if (std::memcmp(hdr.magic, kMagic, 4) != 0 || hdr.version != kVersion) return false;
		if (hdr.numBones == 0 || hdr.numBones > 1024 || hdr.numClips > 4096) return false;
		if (hdr.flags != kContent && hdr.flags != kPacked) {
			logger::error("ClipBank: {} is an old or foreign clip bank (content {}, need {}); not loading it", a_path.string(), hdr.flags, kContent);
			return false;
		}

		skel.assign(hdr.numBones, {});
		for (auto& b : skel) {
			if (!ReadVal(is, b.parentIndex) || !ReadStr16(is, b.name) || !ReadVal(is, b.refPose)) {
				return false;
			}
		}

		int keyed = 0;
		clips.clear();
		clips.reserve(hdr.numClips);
		for (std::uint32_t i = 0; i < hdr.numClips; ++i) {
			ClipData c;
			std::uint16_t cat = 0, wcls = 0;
			if (!ReadStr16(is, c.id) || !ReadVal(is, cat) || !ReadVal(is, wcls) ||
			    !ReadVal(is, c.numFrames) || !ReadVal(is, c.duration)) {
				return false;
			}
			c.category = static_cast<ClipCategory>(cat);
			c.weaponClass = static_cast<WeaponClassId>(wcls);

			float meta[12]{};
			if (!is.read(reinterpret_cast<char*>(meta), sizeof(meta))) return false;
			c.strikeStart = meta[0];
			c.activeStart = meta[1];
			c.activeEnd = meta[2];
			c.cancelStart = meta[3];
			c.recoveryEnd = meta[4];
			c.idealStrikeDist = meta[5];
			c.impactTime = meta[6];
			c.maxReach = meta[7];
			c.totalForwardDisp = meta[8];
			c.totalLateralDisp = meta[9];
			c.refBlade = meta[10];
			c.strikeYawDeg = meta[11];

			std::uint32_t nAnn = 0;
			if (!ReadVal(is, nAnn) || nAnn > 4096) return false;
			c.annotations.resize(nAnn);
			for (auto& a : c.annotations) {
				if (!ReadVal(is, a.time) || !ReadStr16(is, a.text)) return false;
			}

			c.rootMotion.resize(c.numFrames);
			if (c.numFrames > 0) {
				if (!is.read(reinterpret_cast<char*>(c.rootMotion.data()),
					static_cast<std::streamsize>(c.rootMotion.size() * sizeof(BoneTransform)))) {
					return false;
				}
			}
			if (hdr.flags == kPacked) {
				if (!ReadPackedFrames(is, c, hdr.numBones)) return false;
				keyed += SmoothClip(c, hdr.numBones);
				clips.push_back(std::move(c));
				continue;
			}
			const std::size_t totalTransforms = static_cast<std::size_t>(c.numFrames) * hdr.numBones;
			c.frames.resize(totalTransforms);
			if (totalTransforms > 0) {
				if (!is.read(reinterpret_cast<char*>(c.frames.data()),
					static_cast<std::streamsize>(totalTransforms * sizeof(BoneTransform)))) {
					return false;
				}
			}
			keyed += SmoothClip(c, hdr.numBones);
			clips.push_back(std::move(c));
		}
		logger::info("ClipBank: {}: {} clips, {} of them made at half the frame rate and filled in", a_path.filename().string(), clips.size(), keyed);
		return true;
	}

	void ClipBank::Smooth(ClipData& a_clip)
	{
		if (a_clip.numFrames > 0) SmoothClip(a_clip, static_cast<std::uint32_t>(a_clip.frames.size() / a_clip.numFrames));
	}

	bool ClipBank::ReadClips(const std::filesystem::path& a_path, std::vector<ClipData>& a_out) const
	{
		FileHeader                    hdr{};
		std::vector<SkeletonBoneInfo> skel;
		if (!ReadBank(a_path, hdr, skel, a_out)) return false;
		// The poses are lists of bones in the order of the bank; with another order they would be nonsense
		return hdr.fps == _fps && std::ranges::equal(skel, _skeleton, [](const auto& a, const auto& b) { return a.name == b.name && a.parentIndex == b.parentIndex; });
	}

	bool ClipBank::LoadFromFile(const std::filesystem::path& a_path)
	{
		FileHeader                    hdr{};
		std::vector<SkeletonBoneInfo> skel;
		std::vector<ClipData>         clips;
		if (!ReadBank(a_path, hdr, skel, clips)) return false;

		_fps = hdr.fps > 0 ? hdr.fps : 60;
		_skeleton = std::move(skel);
		_clips = std::move(clips);
		ClassifyUpperBodyBones();
		RebuildIndex();
		{
			std::scoped_lock l(_mapLock);
			_boneMaps.clear();
		}
		logger::info("ClipBank loaded {} clips ({} bones @ {} fps) from {}",
			_clips.size(), _skeleton.size(), _fps, a_path.string());
		return true;
	}

	const ClipData* ClipBank::FindClip(std::string_view a_id) const
	{
		if (Movesets::IsKey(a_id)) return Movesets::Get().Find(std::string(a_id));
		auto it = _idMap.find(std::string(a_id));
		if (it == _idMap.end()) return nullptr;
		return &_clips[it->second];
	}

	const SkeletonBoneMap& ClipBank::GetOrBuildBoneMap(const RE::hkaSkeleton* a_actorSkel)
	{
		std::scoped_lock l(_mapLock);
		auto it = _boneMaps.find(a_actorSkel);
		if (it != _boneMaps.end()) return it->second;

		SkeletonBoneMap map;
		map.clipToActorBone.assign(_skeleton.size(), -1);
		if (a_actorSkel) {
			const auto nActor = a_actorSkel->bones.size();
			const auto nActorSz = static_cast<std::size_t>(std::max(0, nActor));
			map.actorBoneIsUpper.assign(nActorSz, false);
			map.actorBoneIsLimb.assign(nActorSz, false);
			map.actorRefPose.resize(nActorSz);
			const auto nRef = a_actorSkel->referencePose.size();
			for (std::int32_t i = 0; i < nActor; ++i) {
				if (i < nRef) {
					map.actorRefPose[static_cast<std::size_t>(i)] = FromHkQs(a_actorSkel->referencePose[i]);
				}
			}

			std::unordered_map<std::string, std::int16_t> actorNameToIdx;
			actorNameToIdx.reserve(nActorSz);
			for (std::int32_t i = 0; i < nActor; ++i) {
				const char* nm = a_actorSkel->bones[i].name.c_str();
				if (!nm) continue;
				const std::string low = ToLowerAscii(nm);
				actorNameToIdx[low] = static_cast<std::int16_t>(i);
				if (low == "npc root [root]") map.rootActorBone = static_cast<std::int16_t>(i);
				else if (low == "npc com [com ]") map.comActorBone = static_cast<std::int16_t>(i);
				else if (low == "npc pelvis [pelv]") map.pelvisActorBone = static_cast<std::int16_t>(i);
				else if (low == "npc spine1 [spn1]") map.spine1ActorBone = static_cast<std::int16_t>(i);
				else if (low == "npc spine2 [spn2]") map.spine2ActorBone = static_cast<std::int16_t>(i);
				else if (low == "npc head [head]") map.headActorBone = static_cast<std::int16_t>(i);
				else if (low == "npc l upperarm [luar]") map.lUpperArmActorBone = static_cast<std::int16_t>(i);
				else if (low == "npc r upperarm [ruar]") map.rUpperArmActorBone = static_cast<std::int16_t>(i);
				else if (low == "weapon") map.weaponActorBone = static_cast<std::int16_t>(i);
				else if (low == "shield") map.shieldActorBone = static_cast<std::int16_t>(i);
				else if (low == "npc l hand [lhnd]") map.lHandActorBone = static_cast<std::int16_t>(i);
				else if (low == "npc r hand [rhnd]") map.rHandActorBone = static_cast<std::int16_t>(i);
				else if (low == "npc l foot [lft ]") map.lFootActorBone = static_cast<std::int16_t>(i);
				else if (low == "npc r foot [rft ]") map.rFootActorBone = static_cast<std::int16_t>(i);
			}

			float bankComZ = 0.0f;
			float actorComZ = 0.0f;
			for (std::size_t cb = 0; cb < _skeleton.size(); ++cb) {
				const std::string low = ToLowerAscii(_skeleton[cb].name);
				auto ait = actorNameToIdx.find(low);
				if (ait != actorNameToIdx.end()) {
					map.clipToActorBone[cb] = ait->second;
					for (const char* part : { "spine1", "spine2", "upperarm [", "forearm [", "thigh [", "calf [", "com [" }) {
						if (ait->second >= 0 && ait->second < nActor && low.find(part) != std::string::npos) map.actorBoneIsLimb[static_cast<std::size_t>(ait->second)] = true;
					}
					if (_skeleton[cb].isUpperBody && ait->second >= 0 && ait->second < nActor) {
						map.actorBoneIsUpper[static_cast<std::size_t>(ait->second)] = true;
					}
					if (low == "npc com [com ]" && ait->second >= 0 && static_cast<std::size_t>(ait->second) < map.actorRefPose.size()) {
						bankComZ = _skeleton[cb].refPose.pos[2];
						actorComZ = map.actorRefPose[static_cast<std::size_t>(ait->second)].pos[2];
					}
				}
			}
			if (bankComZ > 10.0f && actorComZ > 10.0f) {
				map.heightScale = std::clamp(actorComZ / bankComZ, 0.72f, 1.32f);
			}
		}
		auto [ins, _] = _boneMaps.emplace(a_actorSkel, std::move(map));
		return ins->second;
	}

	BoneTransform ClipBank::FromHkQs(const RE::hkQsTransform& a_in)
	{
		BoneTransform out;
		alignas(16) float t[4], r[4], s[4];
		_mm_store_ps(t, a_in.translation.quad);
		_mm_store_ps(r, a_in.rotation.vec.quad);
		_mm_store_ps(s, a_in.scale.quad);
		out.pos[0] = t[0]; out.pos[1] = t[1]; out.pos[2] = t[2];
		out.rot[0] = r[0]; out.rot[1] = r[1]; out.rot[2] = r[2]; out.rot[3] = r[3];
		const float n = std::sqrt(r[0]*r[0] + r[1]*r[1] + r[2]*r[2] + r[3]*r[3]);
		if (n > 1e-6f) {
			out.rot[0] /= n; out.rot[1] /= n; out.rot[2] /= n; out.rot[3] /= n;
		} else {
			out.rot[0] = 0.0f; out.rot[1] = 0.0f; out.rot[2] = 0.0f; out.rot[3] = 1.0f;
		}
		out.scale[0] = s[0]; out.scale[1] = s[1]; out.scale[2] = s[2];
		return out;
	}

	RE::hkQsTransform ClipBank::ToHkQs(const BoneTransform& a_in)
	{
		RE::hkQsTransform out{};
		out.translation.quad = _mm_set_ps(0.0f, a_in.pos[2], a_in.pos[1], a_in.pos[0]);
		out.rotation.vec.quad = _mm_set_ps(a_in.rot[3], a_in.rot[2], a_in.rot[1], a_in.rot[0]);
		out.scale.quad = _mm_set_ps(0.0f, a_in.scale[2], a_in.scale[1], a_in.scale[0]);
		return out;
	}

	void ClipBank::QuatSlerp(const float a[4], const float b[4], float t, float out[4])
	{
		float bx = b[0], by = b[1], bz = b[2], bw = b[3];
		float dot = a[0]*bx + a[1]*by + a[2]*bz + a[3]*bw;
		if (dot < 0.0f) {
			dot = -dot;
			bx = -bx; by = -by; bz = -bz; bw = -bw;
		}
		if (dot > 0.9995f) {
			out[0] = a[0] + t * (bx - a[0]);
			out[1] = a[1] + t * (by - a[1]);
			out[2] = a[2] + t * (bz - a[2]);
			out[3] = a[3] + t * (bw - a[3]);
		} else {
			const float theta0 = std::acos(std::clamp(dot, -1.0f, 1.0f));
			const float sinT0 = std::sin(theta0);
			const float s0 = std::sin((1.0f - t) * theta0) / sinT0;
			const float s1 = std::sin(t * theta0) / sinT0;
			out[0] = s0 * a[0] + s1 * bx;
			out[1] = s0 * a[1] + s1 * by;
			out[2] = s0 * a[2] + s1 * bz;
			out[3] = s0 * a[3] + s1 * bw;
		}
		const float inv = 1.0f / std::max(1e-6f, std::sqrt(out[0]*out[0] + out[1]*out[1] + out[2]*out[2] + out[3]*out[3]));
		out[0] *= inv; out[1] *= inv; out[2] *= inv; out[3] *= inv;
	}

	void ClipBank::QuatMul(const float a[4], const float b[4], float out[4])
	{
		const float ax = a[0], ay = a[1], az = a[2], aw = a[3];
		const float bx = b[0], by = b[1], bz = b[2], bw = b[3];
		out[0] = aw*bx + ax*bw + ay*bz - az*by;
		out[1] = aw*by - ax*bz + ay*bw + az*bx;
		out[2] = aw*bz + ax*by - ay*bx + az*bw;
		out[3] = aw*bw - ax*bx - ay*by - az*bz;
	}

	void ClipBank::QuatConj(const float a[4], float out[4])
	{
		out[0] = -a[0]; out[1] = -a[1]; out[2] = -a[2]; out[3] = a[3];
	}

	void ClipBank::QuatRotateVec(const float q[4], const float v[3], float out[3])
	{
		const float qx = q[0], qy = q[1], qz = q[2], qw = q[3];
		const float tx = 2.0f * (qy*v[2] - qz*v[1]);
		const float ty = 2.0f * (qz*v[0] - qx*v[2]);
		const float tz = 2.0f * (qx*v[1] - qy*v[0]);
		out[0] = v[0] + qw*tx + (qy*tz - qz*ty);
		out[1] = v[1] + qw*ty + (qz*tx - qx*tz);
		out[2] = v[2] + qw*tz + (qx*ty - qy*tx);
	}

	namespace
	{
		// The four frames around a moment and their shares, on a curve: the speed does not jump at a frame, however slowly the clip is played
		struct Around
		{
			std::size_t f[4];
			float       w[4];
			Around(float a_frame, std::size_t a_count)
			{
				const std::size_t last = a_count - 1, i = std::min(last, static_cast<std::size_t>(std::max(0.0f, a_frame)));
				const float       a = std::clamp(a_frame - static_cast<float>(i), 0.0f, 1.0f), aa = a * a, aaa = aa * a;
				f[0] = i > 0 ? i - 1 : 0;
				f[1] = i;
				f[2] = std::min(last, i + 1);
				f[3] = std::min(last, i + 2);
				w[0] = 0.5f * (-a + 2.0f * aa - aaa);
				w[1] = 0.5f * (2.0f - 5.0f * aa + 3.0f * aaa);
				w[2] = 0.5f * (a + 4.0f * aa - 3.0f * aaa);
				w[3] = 0.5f * (aaa - aa);
			}
			void Position(const BoneTransform* const (&r)[4], float (&o)[3]) const
			{
				for (int k = 0; k < 3; ++k) o[k] = w[0] * r[0]->pos[k] + w[1] * r[1]->pos[k] + w[2] * r[2]->pos[k] + w[3] * r[3]->pos[k];
			}
			void Rotation(const BoneTransform* const (&r)[4], float (&o)[4]) const
			{
				float        sum[4]{};
				const float* near1 = r[1]->rot;
				for (int i = 0; i < 4; ++i) {
					const float* q = r[i]->rot;
					const float  s = q[0] * near1[0] + q[1] * near1[1] + q[2] * near1[2] + q[3] * near1[3] < 0.0f ? -w[i] : w[i];
					for (int k = 0; k < 4; ++k) sum[k] += s * q[k];
				}
				const float len = std::sqrt(sum[0] * sum[0] + sum[1] * sum[1] + sum[2] * sum[2] + sum[3] * sum[3]);
				for (int k = 0; k < 4; ++k) o[k] = len > 1e-4f ? sum[k] / len : near1[k];
			}
		};
	}

	void ClipBank::SamplePose(
		const ClipData&        a_clip,
		float                  a_timeSec,
		const SkeletonBoneMap& a_map,
		RE::hkQsTransform*     a_outPose,
		std::int32_t           a_numActorBones,
		bool                   a_upperBodyOnly,
		float                  a_blendWeight) const
	{
		if (!a_outPose || a_clip.numFrames == 0 || _skeleton.empty() || a_blendWeight <= 1e-4f) return;

		const std::size_t nClipBones = _skeleton.size();
		const float clampedT = std::clamp(a_timeSec, 0.0f, std::max(0.0f, a_clip.duration));
		const float fExact = clampedT * static_cast<float>(_fps);
		const Around around(fExact, a_clip.numFrames);
		const float w = std::clamp(a_blendWeight, 0.0f, 1.0f);

		for (std::size_t cb = 0; cb < nClipBones; ++cb) {
			const auto& binfo = _skeleton[cb];
			// Never overwrite Camera3rd, holstered weapon/quiver/skirt/physics bones!
			if (binfo.isSkipped) continue;
			if (a_upperBodyOnly && !binfo.isUpperBody) continue;
			const std::int16_t ab = (cb < a_map.clipToActorBone.size()) ? a_map.clipToActorBone[cb] : -1;
			if (ab < 0 || ab >= a_numActorBones) continue;

			const BoneTransform* const rows[4] = { &a_clip.frames[around.f[0] * nClipBones + cb], &a_clip.frames[around.f[1] * nClipBones + cb],
				&a_clip.frames[around.f[2] * nClipBones + cb], &a_clip.frames[around.f[3] * nClipBones + cb] };
			float sampledRot[4];
			around.Rotation(rows, sampledRot);

			// Retargeting: preserve each actor's live bone lengths & scales (female/elf/orc/RaceMenu safe!).
			// Apply rotation only on normal child bones; apply height-scaled relative delta ONLY on COM/Pelvis.
			BoneTransform cur = FromHkQs(a_outPose[ab]);
			BoneTransform out = cur;

			if (binfo.isPelvisRoot && !a_upperBodyOnly) {
				float sampledPos[3];
				around.Position(rows, sampledPos);
				const auto abSz = static_cast<std::size_t>(ab);
				const BoneTransform& actorRef = (abSz < a_map.actorRefPose.size()) ? a_map.actorRefPose[abSz] : cur;
				for (int k = 0; k < 3; ++k) {
					const float delta = (sampledPos[k] - binfo.refPose.pos[k]) * a_map.heightScale;
					const float tgtPos = actorRef.pos[k] + delta;
					out.pos[k] = (w >= 0.999f) ? tgtPos : (cur.pos[k] + w * (tgtPos - cur.pos[k]));
				}
			}
			// Root bone never injects translation (root motion is driven collision-safely by bhkCharacterController)
			if (!binfo.isRootBone) {
				if (w >= 0.999f) {
					std::memcpy(out.rot, sampledRot, sizeof(sampledRot));
				} else {
					QuatSlerp(cur.rot, sampledRot, w, out.rot);
				}
			}
			a_outPose[ab] = ToHkQs(out);
		}
	}

	RE::hkQsTransform ClipBank::SampleRootDelta(const ClipData& a_clip, float a_tPrev, float a_tCur) const
	{
		RE::hkQsTransform ident{};
		ident.translation.quad = _mm_setzero_ps();
		ident.rotation.vec.quad = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
		ident.scale.quad = _mm_set_ps(0.0f, 1.0f, 1.0f, 1.0f);

		if (a_clip.rootMotion.size() < 2 || a_tCur <= a_tPrev) return ident;

		auto sampleAt = [&](float tSec) -> BoneTransform {
			const float ct = std::clamp(tSec, 0.0f, std::max(0.0f, a_clip.duration));
			const float fExact = ct * static_cast<float>(_fps);
			const Around               around(fExact, a_clip.rootMotion.size());
			const BoneTransform* const rows[4] = { &a_clip.rootMotion[around.f[0]], &a_clip.rootMotion[around.f[1]], &a_clip.rootMotion[around.f[2]], &a_clip.rootMotion[around.f[3]] };
			BoneTransform              out;
			around.Position(rows, out.pos);
			around.Rotation(rows, out.rot);
			return out;
		};

		const BoneTransform m0 = sampleAt(a_tPrev);
		const BoneTransform m1 = sampleAt(a_tCur);

		// Local-space delta: dPos = inv(R0) * (P1 - P0), dRot = inv(R0) * R1
		float invR0[4], dRot[4], diff[3], localDiff[3];
		QuatConj(m0.rot, invR0);
		QuatMul(invR0, m1.rot, dRot);
		for (int k = 0; k < 3; ++k) diff[k] = m1.pos[k] - m0.pos[k];
		QuatRotateVec(invR0, diff, localDiff);

		BoneTransform delta;
		delta.pos[0] = localDiff[0]; delta.pos[1] = localDiff[1]; delta.pos[2] = localDiff[2];
		delta.rot[0] = dRot[0]; delta.rot[1] = dRot[1]; delta.rot[2] = dRot[2]; delta.rot[3] = dRot[3];
		return ToHkQs(delta);
	}

	RE::NiPoint3 ClipBank::SampleCumulativeDispSkyrim(const ClipData& a_clip, float a_t0, float a_t1) const
	{
		// Skyrim hkaAnimation::GetExtractedMotionReferenceFrame already stores translations in Skyrim units!
		const auto d = SampleRootDelta(a_clip, a_t0, a_t1);
		alignas(16) float p[4];
		_mm_store_ps(p, d.translation.quad);
		return { p[0], p[1], p[2] };
	}
}
