#include "sovereign/GameBase.h"
#include "sovereign/ClipForge.h"
#include "sovereign/HkxFile.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>

namespace TPC::Import
{
	using namespace Sovereign;

	namespace
	{
		constexpr const char* kRules = "3";  // raise it when the result changes for the same files
		constexpr const char* kSkeleton = "actors\\character\\character assets\\skeleton.hkx";
		constexpr const char* kAnim = "actors\\character\\animations\\";
		constexpr const char* kDodges = "freeflowcombat\\simpledodge\\";

		using Names = std::vector<std::string>;

		// A move and the files it can be made from, the best first. The first one that lands a proper blow is taken.
		struct Attack1
		{
			const char* slot;
			Names       from;
		};

		std::vector<Attack1> AttacksOf(int a_class)
		{
			if (a_class == 7) {
				return { { "l1", { "h2h_attackright" } }, { "l2", { "h2h_attackleft" } }, { "l3", { "h2h_runforwardattackright", "h2h_attackright" } }, { "l4", { "h2h_runforwardattackleft", "h2h_attackleft" } },
					{ "lL", { "h2h_runleftattackleft", "h2h_runleftattackright" } }, { "lR", { "h2h_runrightattackright", "h2h_runrightattackleft" } }, { "lB", { "h2h_runbackattackright", "h2h_runbackattackleft" } },
					{ "h1", { "h2h_attackpowerforwardrighthand" } }, { "h2", { "h2h_attackpowerforwardlefthand" } }, { "h3", { "h2h_attackrightpowerforward" } },
					{ "sprint", { "h2h_runforwardattackright", "h2h_runforwardattackleft" } }, { "leap", { "h2h_attackpowerforwardrighthand" } }, { "counter", { "h2h_attackrightpowerforward", "h2h_attackpowerforwardlefthand" } },
					{ "dodge", { "h2h_runforwardattackleft", "h2h_attackleft" } } };
			}
			if (a_class == 4) {
				return { { "l1", { "dw1hm1hm_attackright", "1hm_attackright" } }, { "l2", { "1hm_attackleft" } }, { "l3", { "dwwalkforward_attackright", "1hm_walkfwdattackright" } }, { "l4", { "1hm_walkfwdattackleft" } },
					{ "lL", { "dwwalkleft_attackright", "1hm_walkleftattackleft" } }, { "lR", { "dwwalkright_attackright", "1hm_walkrtattackright" } }, { "lB", { "dwwalkback_attackright", "1hm_walkbwdattackright" } },
					{ "h1", { "dw_attackpowerforward", "dw1hm1hm_powerattack", "dw_attackpowerstab", "1hm_attackpowerfwd", "1hm_attackpower" } }, { "h2", { "dw1hm1hm_powerattack", "dw_attackpowerforward" } }, { "h3", { "dw_attackpowerstab", "dw_attackpowerback" } }, { "hL", { "dw_attackpowerleft" } }, { "hR", { "dw_attackpowerright" } }, { "hB", { "dw_attackpowerback" } },
					{ "counter", { "dw1hm1hm_specialattackpower", "dw_attackpowerback" } }, { "sprint", { "1hm_attackforwardsprint" } }, { "leap", { "1hm_attackpowerforwardsprint" } }, { "dodge", { "1hm_walkfwdattackleft" } } };
			}
			std::vector<Attack1> out;
			const Names          kin = a_class == 5 ? Names{ "2hm_", "2hw_" } : a_class == 6 ? Names{ "2hw_", "2hm_" } : Names{ "1hm_" };
			const auto           add = [&](const char* a_slot, const Names& a_moves) {  // its own kind of weapon first, then the other two-hander
				Attack1 a{ a_slot, {} };
				for (const auto& p : kin) {
					for (const auto& m : a_moves) a.from.push_back(p + m);
				}
				out.push_back(std::move(a));
			};
			const std::string ahead = a_class >= 5 ? "attackpowerforward" : "attackpowerfwd";
			add("l1", { "attackright", "walkbwdattackright", "walkfwdattackright" });
			add("l2", { "attackleft", "walkbwdattackleft", "walkfwdattackleft" });
			add("l3", { "walkfwdattackright", "runfwdattackright" });
			add("l4", { "walkfwdattackleft", "runfwdattackleft" });
			add("lL", { "walkleftattackleft", "walkleftattackright" });
			add("lR", { "walkrtattackright", "walkrightattackleft" });
			add("lB", { "walkbwdattackright", "walkbwdattackleft" });
			add("h1", { "attackpower", ahead });
			add("h2", { ahead });
			add("h3", { "attackpowerright", "attackpowerleft", "attackpowerbwd" });
			add("hL", { "attackpowerleft" });
			add("hR", { "attackpowerright" });
			add("hB", { "attackpowerbwd" });
			add("sprint", { "attackforwardsprint" });
			add("leap", { "attackpowerforwardsprint" });
			add("counter", { "attackpowerbwd", "attackpowerleft" });
			add("dodge", { "walkfwdattackleft", "attackleft" });
			return out;
		}

		enum class Make { kPose, kBash, kShieldBash, kBody };
		struct Body1
		{
			const char* id;
			const char* file;
			Make        how{ Make::kBody };
			double      until{ 0 };     // poses
			int         weapon{ 0 };    // bashes
			const char* rules{ nullptr };  // the slot whose rules apply, if it is not the name itself
		};
		// Weapons are held in different ways, so two-handers have reactions of their own
		const std::vector<Body1>& Bodies()
		{
			static const std::vector<Body1> all{
				{ "guard_1h", "1hm_blockidle", Make::kPose, 30 }, { "guard_2h", "2hm_blockidle", Make::kPose, 30 }, { "guard_2hw", "2hw_blockidle", Make::kPose, 30 }, { "guard_shield", "shd_blockidle", Make::kPose, 30 },
				{ "duck", "sneak1hm_idle", Make::kPose, 4 },
				{ "bash_1h", "1hm_blockbash", Make::kBash, 0, 1 }, { "bash_2h", "2hm_blockbash", Make::kBash, 0, 5 }, { "bash_shield", "shd_blockbash", Make::kShieldBash, 0, 1 },
				{ "bh_sword_n1", "1hm_blockhita" }, { "bh_sword_n2", "1hm_blockhitb" }, { "bh_sword_p1", "1hm_blockhit" }, { "bh_dual_n1", "1hm_blockhita" }, { "bh_dual_n2", "1hm_blockhitb" }, { "bh_dual_p1", "1hm_blockhit" },
				{ "bh_two_n1", "2hm_blockhita" }, { "bh_two_n2", "2hm_blockhitb" }, { "bh_two_p1", "2hm_blockhit" }, { "bh_shield_n1", "shd_blockhit_vara" }, { "bh_shield_n2", "shd_blockhit_varb" }, { "bh_shield_p1", "shd_blockhit" },
				{ "parry_sword_1", "1hm_recoiltimed" }, { "parry_sword_2", "2hw_recoiltimed" }, { "parry_dual_1", "dw_recoiltimed" }, { "parry_dual_2", "1hm_recoiltimed" }, { "parry_two_1", "2hm_recoiltimed" }, { "parry_two_2", "2hw_recoiltimed" },
				{ "parry_shield_1", "shd_blocktimed" },
				{ "rb_l1", "1hm_staggerbackmedium" }, { "rb_l2", "h2h_staggerbackmedium" }, { "rb_m1", "1hm_staggerbacklarge" }, { "rb_m2", "h2h_staggerbacklarge" }, { "rb_h1", "1hm_staggerbacklargest" }, { "rb_h2", "h2h_staggerbacklargest" },
				{ "rf_l1", "1hm_staggerforwardmedium" }, { "rf_m1", "1hm_staggerforwardlarge" }, { "rf_h1", "1hm_staggerforwardlargest" },
				{ "two_rb_l1", "2hm_staggerbackmedium", Make::kBody, 0, 0, "rb_l1" }, { "two_rb_l2", "2hw_staggerbackmedium", Make::kBody, 0, 0, "rb_l1" }, { "two_rb_m1", "2hm_staggerbacklarge", Make::kBody, 0, 0, "rb_m1" },
				{ "two_rb_m2", "2hw_staggerbacklarge", Make::kBody, 0, 0, "rb_m1" }, { "two_rb_h1", "2hm_staggerbacklargest", Make::kBody, 0, 0, "rb_h1" }, { "two_rb_h2", "2hw_staggerbacklargest", Make::kBody, 0, 0, "rb_h1" },
				{ "open_parried", "1hm_staggerbacklarge" },
				{ "thrown_sword_1", "1hm_staggerbacklargest" }, { "thrown_sword_2", "h2h_staggerbacklargest" }, { "thrown_dual_1", "1hm_staggerbacklargest" }, { "thrown_dual_2", "h2h_staggerbacklargest" }, { "thrown_shield_1", "1hm_staggerbacklargest" },
				{ "thrown_two_1", "2hm_staggerbacklargest" }, { "thrown_two_2", "2hw_staggerbacklargest" },
			};
			return all;
		}

		struct Way
		{
			const char* slot;
			double      deg;
			const char* file;
		};
		constexpr Way kWays[8] = { { "f", 0, "forward" }, { "rf", 45, "forwardright" }, { "r", 90, "right" }, { "rb", 135, "backright" }, { "b", 180, "back" }, { "lb", -135, "backleft" }, { "l", -90, "left" }, { "lf", -45, "forwardleft" } };

		std::string Anim(const std::string& a_name) { return kAnim + a_name + ".hkx"; }
		std::string Dodge(bool a_roll, const Way& a_way) { return std::string(kDodges) + (a_roll ? "roll" : "stepdodge") + a_way.file + ".hkx"; }

		struct Job
		{
			std::string                                                         id;
			Names                                                               from;  // full names in the file map
			std::function<ClipData(const std::vector<std::uint8_t>&, Names& a_notes)> make;  // throws: this file will not do
		};
	}

	const std::vector<std::string>& BaseFiles()
	{
		static const auto all = [] {
			std::set<std::string> s{ kSkeleton };
			for (int w = 1; w <= 7; ++w) {
				for (const auto& a : AttacksOf(w)) {
					for (const auto& f : a.from) s.insert(Anim(f));
				}
			}
			for (const auto& b : Bodies()) s.insert(Anim(b.file));
			for (const auto& w : kWays) {
				s.insert(Dodge(false, w));
				s.insert(Dodge(true, w));
			}
			return std::vector<std::string>(s.begin(), s.end());
		}();
		return all;
	}

	std::string BaseStamp(const FileMap& a_files)
	{
		std::uint64_t h = 14695981039346656037ull;
		const auto    add = [&](const void* p, std::size_t n) {
			for (std::size_t i = 0; i < n; ++i) h = (h ^ static_cast<const std::uint8_t*>(p)[i]) * 1099511628211ull;
			h = (h ^ (n & 0xFF)) * 1099511628211ull;
		};
		add(kRules, 1);
		for (const auto& [name, bytes] : a_files) {
			add(name.data(), name.size());
			add(bytes.data(), bytes.size());
		}
		char buf[24];
		std::snprintf(buf, sizeof(buf), "#%016llx", static_cast<unsigned long long>(h));
		return buf;
	}

	BaseResult MakeBase(const FileMap& a_files, const std::filesystem::path& a_out, int a_threads)
	{
		BaseResult r;
		const auto t0 = std::chrono::steady_clock::now();
		try {
			const auto skeleton = a_files.find(kSkeleton);
			if (skeleton == a_files.end()) throw std::runtime_error("the skeleton of the game cannot be read");
			std::vector<SkeletonBoneInfo> bones;
			HkxSkeleton                   hs;
			try {
				hs = ReadSkeleton(skeleton->second);
			} catch (const std::exception& e) {
				throw std::runtime_error(std::string("character assets\\skeleton.hkx cannot be used, reinstall your skeleton mod: ") + e.what());
			}
			for (std::size_t i = 0; i < hs.bones.size(); ++i) {
				SkeletonBoneInfo b;
				b.name = hs.bones[i];
				b.parentIndex = static_cast<std::int16_t>(hs.parents[i]);
				for (int k = 0; k < 3; ++k) {
					b.refPose.pos[k] = static_cast<float>(hs.pose[i][k]);
					b.refPose.scale[k] = static_cast<float>(hs.pose[i][8 + k]);
				}
				for (int k = 0; k < 4; ++k) b.refPose.rot[k] = static_cast<float>(hs.pose[i][4 + k]);
				bones.push_back(std::move(b));
			}
			const auto sk = MakeSkeleton(bones);
			for (const char* n : { "npc pelvis [pelv]", "npc head [head]", "npc l foot [lft ]", "npc r foot [rft ]", "npc r hand [rhnd]", "npc l hand [lhnd]", "weapon", "shield" }) {
				if (sk.Find(n) < 0) throw std::runtime_error(std::string("the skeleton lacks the bone ") + n);
			}

			std::vector<Job> jobs;
			for (int w = 1; w <= 7; ++w) {
				for (const auto& a : AttacksOf(w)) {
					Job j{ "sky" + std::to_string(w) + "_" + a.slot, {}, {} };
					for (const auto& f : a.from) j.from.push_back(Anim(f));
					j.make = [&sk, w, slot = std::string(a.slot)](const std::vector<std::uint8_t>& b, Names& notes) {
						auto x = FitAttack(sk, b, w, GroupOf(slot), false, Travel::kFromFeet);
						if (!x.error.empty()) throw std::runtime_error(x.error);
						x.clip.category = CategoryOf(slot);
						Unwind(sk, x.clip);
						notes = x.fixed;
						return std::move(x.clip);
					};
					jobs.push_back(std::move(j));
				}
			}
			for (const auto& b : Bodies()) {
				jobs.push_back({ b.id, { Anim(b.file) }, [&sk, &b](const std::vector<std::uint8_t>& f, Names& notes) {
					if (b.how == Make::kPose) return MakePose(sk, f, b.id, b.until);
					if (b.how != Make::kBody) return MakeBash(sk, f, b.id, b.weapon, b.how == Make::kShieldBash);
					const auto look = LookAtBody(sk, f, Travel::kFromFeet);
					if (!look.error.empty()) throw std::runtime_error(look.error);
					return MakeBody(sk, f, b.rules ? b.rules : b.id, look, std::nullopt, notes, Travel::kFromFeet);
				} });
			}
			for (const bool roll : { false, true }) {
				for (const auto& way : kWays) {
					const std::string id = std::string(roll ? "dodge_roll_" : "dodge_step_") + way.slot;
					jobs.push_back({ id, { Dodge(roll, way) }, [&sk, id, deg = way.deg](const std::vector<std::uint8_t>& f, Names& notes) {
						const auto look = LookAtBody(sk, f);
						if (!look.error.empty()) throw std::runtime_error(look.error);
						return MakeBody(sk, f, id, look, deg, notes);
					} });
				}
			}

			std::vector<ClipData>    clips(jobs.size());
			std::vector<std::string> told(jobs.size());
			std::atomic<std::size_t> next{ 0 };
			const auto               work = [&] {
				for (std::size_t i; (i = next++) < jobs.size();) {
					const auto& j = jobs[i];
					std::string why;
					for (const auto& name : j.from) {
						const auto file = a_files.find(name);
						const auto shown = name.substr(name.rfind('\\') + 1);
						if (file == a_files.end()) {
							why += "  [" + shown + ": not there]";
							continue;
						}
						try {
							Names notes;
							auto  c = j.make(file->second, notes);
							c.id = j.id;
							told[i] = "  " + j.id + " <- " + shown;
							for (std::size_t k = 0; k < notes.size(); ++k) told[i] += (k ? "; " : "  (") + notes[k];
							told[i] += (notes.empty() ? "" : ")") + why + "\n";
							clips[i] = std::move(c);
							break;
						} catch (const std::exception& e) {
							why += "  [" + shown + ": " + e.what() + "]";
						}
					}
					if (told[i].empty()) told[i] = "  " + j.id + " is missing" + why + "\n";
				}
			};
			std::vector<std::thread> T;
			for (int i = 1; i < std::clamp(a_threads, 1, 8); ++i) T.emplace_back(work);
			work();
			for (auto& t : T) t.join();

			r.report = "The moves everybody has when no installed pack says otherwise, and the file each was made from.\n";
			for (const auto& t : told) r.report += t;
			std::erase_if(clips, [](const ClipData& c) { return c.id.empty(); });
			// A set needs its first light and its first heavy attack. Installed animations replace the game's, and one odd file among them used to
			// switch the whole mod off. Another blow of the same weapon stands in, or that of the nearest kind of weapon.
			const auto find = [&](const std::string& a_id) -> const ClipData* {
				const auto it = std::ranges::find_if(clips, [&](const ClipData& c) { return c.id == a_id; });
				return it != clips.end() ? &*it : nullptr;
			};
			static constexpr int kKin[8][3]{ {}, { 2, 3, 4 }, { 1, 3, 4 }, { 1, 2, 4 }, { 1, 2, 3 }, { 6, 0, 0 }, { 5, 0, 0 }, { 1, 0, 0 } };
			int                  usable = 0;
			for (int w = 1; w <= 7; ++w) {
				for (const char* s : { "l1", "h1" }) {
					const auto id = "sky" + std::to_string(w) + "_" + s;
					if (find(id)) {
						++usable;
						continue;
					}
					const ClipData* stand = nullptr;
					Names           ask;
					for (const char* o : { "l2", "l3", "l4", "dodge" }) if (s[0] == 'l') ask.push_back("sky" + std::to_string(w) + "_" + o);
					for (const char* o : { "h2", "h3", "leap", "counter", "sprint", "l1" }) if (s[0] == 'h') ask.push_back("sky" + std::to_string(w) + "_" + o);
					for (const int k : kKin[w]) if (k) ask.push_back("sky" + std::to_string(k) + "_" + s);
					for (const auto& a : ask) {
						if ((stand = find(a))) break;
					}
					if (!stand) {
						r.report += "  " + id + " has nothing to stand in for it\n";
						continue;
					}
					ClipData copy = *stand;
					r.report += "  " + id + " <- " + copy.id + ", nothing better was usable\n";
					copy.id = id;
					copy.category = CategoryOf(s);
					clips.push_back(std::move(copy));
					++usable;
				}
			}
			if (usable == 0) throw std::runtime_error("not one usable attack in this game's animations");
			std::error_code ec;
			std::filesystem::create_directories(a_out.parent_path(), ec);
			if (!WriteClips(a_out, sk, clips)) throw std::runtime_error("cannot write the base set");
			r.clips = static_cast<int>(clips.size());
			r.ok = true;
		} catch (const std::exception& e) {
			r.error = e.what();
		}
		r.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
		return r;
	}
}
