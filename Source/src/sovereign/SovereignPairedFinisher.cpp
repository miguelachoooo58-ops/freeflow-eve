#include "sovereign/SovereignPairedFinisher.h"
#include "sovereign/CreatureMotion.h"
#include "Config.h"
#include "sovereign/PlayerFacing.h"
#include "sovereign/SovereignCamera.h"
#include "sovereign/SovereignEnemyDirector.h"
#include "sovereign/SovereignFSM.h"
#include "sovereign/SovereignPoseDriver.h"

#include <cctype>
#include <random>
#include <ranges>

namespace TPC::Sovereign
{
	namespace
	{
		constexpr float kPi = 3.14159265358979323846f;
		constexpr float kDeg = kPi / 180.0f;
		float Wrap(float a) { return std::remainder(a, 2.0f * kPi); }

		std::mt19937& Rng()
		{
			static std::mt19937 rng{ std::random_device{}() };
			return rng;
		}
		bool Chance(float a_p) { return std::uniform_real_distribution<float>(0.0f, 1.0f)(Rng()) < a_p; }

		// ---- catalogue -------------------------------------------------------------------------------------------------

		enum Weapon : std::uint32_t
		{
			kBlade1H = 1 << 0,  // sword, dagger
			kBlunt1H = 1 << 1,  // axe, mace
			kDualBlade = 1 << 2,
			kDualAny = 1 << 3,
			kSword2H = 1 << 4,
			kHeavy2H = 1 << 5,
			kFists = 1 << 6,
			kAny1H = kBlade1H | kBlunt1H
		};
		enum Need : std::uint8_t
		{
			kNone = 0,
			kShield = 1,
			kNoShield = 2
		};
		struct Move
		{
			RE::FormID    id;
			const char*   plugin;
			std::uint32_t weapons;
			bool          back;
			bool          bleed;
			bool          decap;
			Need          need;
			// Where the animation starts: the victim's place in the attacker's space and its yaw relative to him (deg), read from the HKX
			float         right, fwd, yaw;
			float         hit;  // clip time of the first contact (s); what comes before is wind-up
		};
		constexpr const char* S = "Skyrim.esm";
		constexpr const char* U = "Update.esm";
		// Weapon / side / bleed-out tags follow Kaputt's vanilla catalogue. The long and "adventurous" ones that were banned
		// in the Kaputt configuration (KillMove B, C, F to H, J to M and the long decapitations) are left out here too.
		constexpr Move kMoves[] = {
			{ 0x00F469B, S, kBlade1H, false, false, false, kNone, -8.2f, 77.4f, 180.0f, 0.20f },     // ShortB
			{ 0x00F469D, S, kBlade1H, false, false, false, kNone, 18.1f, 64.8f, 174.6f, 0.13f },     // ShortD
			{ 0x005474A, S, kBlade1H, false, false, false, kNone, -2.3f, 104.3f, 180.0f, 0.50f },     // D
			{ 0x0055705, S, kBlade1H, false, false, false, kNone, -13.1f, 121.0f, 174.6f, 0.97f },     // E
			{ 0x0055709, S, kBlade1H, false, false, false, kNone, 5.3f, 115.3f, 180.0f, 0.50f },     // I
			{ 0x0000834, U, kBlade1H, false, false, false, kNone, 0.0f, 71.5f, 180.0f, 1.90f },     // GrappleStab
			{ 0x0000835, U, kBlade1H, false, false, false, kNone, 0.0f, 77.6f, 180.0f, 1.43f },     // RepeatStabDowns
			{ 0x0000836, U, kBlade1H, false, false, false, kNone, 2.0f, 77.6f, 180.0f, 2.00f },     // StabDownChest
			{ 0x0000837, U, kBlade1H, false, false, false, kNone, 2.0f, 77.6f, 180.0f, 0.97f },     // StabUpFace
			{ 0x0000838, U, kBlade1H, false, false, false, kShield, 0.0f, 67.1f, 180.0f, 0.37f },   // ShieldBashAttack
			{ 0x00DEEE0, S, kBlade1H, false, false, true, kNone, 0.0f, 54.6f, 180.0f, 0.75f },      // DecapSlash
			{ 0x00F465A, S, kBlade1H, true, false, false, kNone, 2.0f, 56.1f, 0.0f, 1.13f },      // BackStab
			{ 0x00F469E, S, kBlade1H, false, true, false, kNone, 3.9f, 76.0f, 180.0f, 1.27f },      // KillingBlow (victim on its knees!)
			{ 0x00F465D, S, kAny1H, false, true, true, kNone, 3.9f, 92.3f, 180.0f, 0.83f },         // bleed-out decapitation
			{ 0x0050DA6, S, kAny1H, false, false, false, kNoShield, 0.0f, 65.0f, 180.0f, 1.53f },   // A
			{ 0x00F469A, S, kBlunt1H, false, false, false, kNone, 2.0f, 50.7f, 180.0f, 0.57f },     // ShortA
			{ 0x00F469C, S, kBlunt1H, false, false, false, kNone, 9.2f, 90.9f, -172.8f, 0.50f },     // ShortC
			{ 0x0000832, U, kBlunt1H, false, false, false, kShield, 0.0f, 67.1f, 180.0f, 0.37f },   // ShieldBashSlash
			{ 0x00F469F, S, kDualBlade, false, false, false, kNone, 2.0f, 84.1f, 180.0f, 0.40f },   // DualWield
			{ 0x000082E, U, kDualAny, false, false, false, kNone, 0.0f, 77.7f, 180.0f, 0.97f },     // DualSlash
			{ 0x000082F, U, kDualAny, false, false, false, kNone, 0.0f, 77.7f, 180.0f, 0.90f },     // XSlash
			{ 0x0104AAE, S, kDualBlade, false, true, true, kNone, 3.9f, 92.3f, 180.0f, 0.83f },
			{ 0x00F4687, S, kSword2H, false, false, false, kNone, 0.0f, 55.8f, 180.0f, 0.57f },     // Stab
			{ 0x0000828, U, kSword2H, false, false, false, kNone, 0.0f, 92.2f, 180.0f, 0.57f },     // 3Slash
			{ 0x0000829, U, kSword2H, false, false, false, kNone, 0.0f, 92.2f, 180.0f, 0.20f },     // Slash
			{ 0x000082A, U, kSword2H, false, false, false, kNone, 0.0f, 110.7f, 180.0f, 0.50f },     // UnderSwingLeg
			{ 0x000081E, U, kSword2H, true, false, false, kNone, 0.0f, 80.3f, 0.0f, 0.85f },      // StabFromBehind
			{ 0x00F467F, S, kSword2H, false, true, true, kNone, 3.9f, 108.2f, 180.0f, 1.13f },
			{ 0x010D972, S, kHeavy2H, false, false, false, kNone, 0.0f, 91.4f, 180.0f, 1.10f },     // 2HWB
			{ 0x0000824, U, kHeavy2H, false, false, false, kNone, 0.0f, 90.7f, 180.0f, 0.83f },     // ChopKick
			{ 0x0000825, U, kHeavy2H, false, false, false, kNone, 0.0f, 67.2f, 180.0f, 1.10f },     // HeadButt
			{ 0x00E519C, S, kHeavy2H, false, false, true, kNone, 0.0f, 91.4f, 180.0f, 0.43f },      // Decap
			{ 0x000081D, U, kHeavy2H, true, false, false, kNone, 0.0f, 90.7f, 0.0f, 0.57f },      // HackFromBehind
			{ 0x00E1727, S, kHeavy2H, false, true, true, kNone, 3.9f, 111.6f, 180.0f, 1.17f },
			{ 0x00F9958, S, kFists, false, false, false, kNone, 2.0f, 55.8f, 180.0f, 1.23f },       // ComboA
			{ 0x00F4698, S, kFists, false, false, false, kNone, 2.0f, 55.8f, 180.0f, 1.00f },       // Slam
			{ 0x0000820, U, kFists, false, false, false, kNone, 2.0f, 77.6f, 180.0f, 0.83f },       // BodySlam
			{ 0x0000821, U, kFists, false, false, false, kNone, 0.0f, 84.7f, 180.0f, 1.37f },       // KneeThrow
			{ 0x000081B, U, kFists, true, false, false, kNone, 0.0f, 99.5f, 0.0f, 0.40f },        // Suplex
		};

		// Creatures. The game picks them by race; here the skeleton decides, so creatures of other mods that are built on one of these take part.
		// All of them begin face to face. Left out: dragons (a long choreography the game stages itself) and a
		// few that take nine seconds and more. Rats, crabs, horkers, mammoths, atronachs and the like have none in the game: they simply die.
		struct CreatureMove
		{
			const char*   body;  // part of the path of the skeleton
			RE::FormID    id;
			const char*   plugin;
			std::uint32_t weapons;
			float         right, fwd, yaw;
			float         hit, length;
		};
		constexpr const char* DG = "Dawnguard.esm";
		constexpr const char* DB = "Dragonborn.esm";
		constexpr CreatureMove kCreatureMoves[] = {
			{ "\\bear\\", 0x00F465B, S, kAny1H, 0.0f, 157.0f, 180.0f, 0.53f, 2.00f },
			{ "\\bear\\", 0x00F465C, S, kAny1H, 0.0f, 157.0f, 180.0f, 0.87f, 3.00f },
			{ "\\bear\\", 0x00F467D, S, kSword2H, 0.0f, 157.0f, 180.0f, 0.53f, 2.83f },
			{ "\\bear\\", 0x00F467E, S, kSword2H, 0.0f, 157.0f, 180.0f, 0.90f, 3.00f },
			{ "\\bear\\", 0x00F4691, S, kHeavy2H, 0.0f, 157.0f, 180.0f, 0.90f, 3.00f },
			{ "\\sabrecat\\", 0x00F4670, S, kBlade1H, 1.3f, 158.1f, 180.0f, 1.57f, 3.60f },
			{ "\\sabrecat\\", 0x00F466E, S, kBlade1H, 1.3f, 116.3f, 180.0f, 0.50f, 2.50f },
			{ "\\sabrecat\\", 0x00F466F, S, kAny1H, 1.3f, 147.2f, 180.0f, 0.90f, 3.00f },
			{ "\\sabrecat\\", 0x00F467A, S, kSword2H, 1.3f, 147.2f, 180.0f, 0.57f, 2.83f },
			{ "\\sabrecat\\", 0x00F467B, S, kSword2H, 1.3f, 147.2f, 180.0f, 0.90f, 3.00f },
			{ "\\sabrecat\\", 0x00F468D, S, kHeavy2H, 1.3f, 147.2f, 180.0f, 0.90f, 3.00f },
			{ "\\character assets wolf\\", 0x00F4677, S, kAny1H, 0.0f, 115.1f, 180.0f, 0.23f, 2.67f },
			{ "\\character assets wolf\\", 0x00F4678, S, kAny1H, 0.0f, 131.4f, 180.0f, 1.37f, 2.67f },
			{ "\\character assets wolf\\", 0x00F468B, S, kSword2H, 0.0f, 131.4f, 180.0f, 0.57f, 2.67f },
			{ "\\character assets wolf\\", 0x00F468C, S, kSword2H, 0.0f, 116.6f, 180.0f, 0.70f, 2.50f },
			{ "\\character assets wolf\\", 0x00F4697, S, kHeavy2H, 0.0f, 116.6f, 180.0f, 0.70f, 2.50f },
			{ "\\troll\\", 0x00F4675, S, kBlade1H, 18.1f, 78.4f, -174.6f, 0.20f, 2.10f },
			{ "\\troll\\", 0x00F4676, S, kAny1H, 0.0f, 114.5f, 180.0f, 1.17f, 2.00f },
			{ "\\troll\\", 0x00F4689, S, kSword2H, 0.0f, 114.5f, 180.0f, 0.57f, 2.83f },
			{ "\\troll\\", 0x00F468A, S, kSword2H, 0.0f, 90.2f, 180.0f, 1.50f, 2.50f },
			{ "\\troll\\", 0x00F4696, S, kHeavy2H, 0.0f, 90.2f, 180.0f, 1.50f, 2.50f },
			{ "\\giant\\", 0x00F4669, S, kBlade1H, 0.0f, 121.0f, 180.0f, 2.43f, 3.83f },
			{ "\\giant\\", 0x00F466A, S, kAny1H, 0.0f, 121.0f, 180.0f, 1.13f, 2.67f },
			{ "\\giant\\", 0x00F4684, S, kSword2H, 0.0f, 121.0f, 180.0f, 1.63f, 3.00f },
			{ "\\giant\\", 0x00F4694, S, kHeavy2H, 0.0f, 121.0f, 180.0f, 1.63f, 3.00f },
			{ "\\frostbitespider\\", 0x00BD6DE, S, kAny1H, 0.0f, 89.6f, 180.0f, 0.23f, 1.17f },
			{ "\\frostbitespider\\", 0x00BD6DD, S, kBlade1H, 0.0f, 98.2f, 180.0f, 0.57f, 2.67f },
			{ "\\frostbitespider\\", 0x00F467C, S, kSword2H, 0.0f, 89.6f, 180.0f, 1.13f, 3.67f },
			{ "\\frostbitespider\\", 0x00F468E, S, kHeavy2H, 0.0f, 89.6f, 180.0f, 1.13f, 3.67f },
			{ "\\spriggan\\", 0x00F4671, S, kBlunt1H, 0.0f, 91.8f, 180.0f, 1.20f, 3.33f },
			{ "\\spriggan\\", 0x00F4672, S, kAny1H, 0.0f, 66.1f, 180.0f, 0.35f, 2.10f },
			{ "\\spriggan\\", 0x00F4686, S, kSword2H, 0.0f, 91.8f, 180.0f, 1.07f, 3.67f },
			{ "\\spriggan\\", 0x00F468F, S, kHeavy2H, 0.0f, 91.8f, 180.0f, 1.10f, 3.67f },
			{ "\\hagraven\\", 0x00F466C, S, kAny1H, 0.0f, 78.2f, 180.0f, 1.17f, 2.17f },
			{ "\\hagraven\\", 0x00F466D, S, kBlade1H, 0.0f, 60.6f, 180.0f, 0.43f, 2.33f },
			{ "\\hagraven\\", 0x00F4685, S, kSword2H, 0.0f, 66.8f, 180.0f, 1.13f, 3.67f },
			{ "\\hagraven\\", 0x00C19B9, S, kHeavy2H, 0.0f, 66.6f, 180.0f, 1.13f, 3.67f },
			{ "\\dwarvensteamcenturion\\", 0x00F4673, S, kAny1H, 0.0f, 123.2f, 180.0f, 0.83f, 4.17f },
			{ "\\dwarvensteamcenturion\\", 0x00F4674, S, kBlade1H, 0.0f, 93.5f, 180.0f, 0.53f, 3.33f },
			{ "\\dwarvensteamcenturion\\", 0x00F4688, S, kSword2H, 0.0f, 142.0f, 180.0f, 1.53f, 5.00f },
			{ "\\dwarvensteamcenturion\\", 0x00D0797, S, kHeavy2H, 0.0f, 142.0f, 180.0f, 1.53f, 5.00f },
			{ "\\falmer\\", 0x00F4666, S, kBlade1H, 0.0f, 93.8f, 180.0f, 1.00f, 2.33f },
			{ "\\falmer\\", 0x00F4667, S, kAny1H, 0.0f, 93.8f, 180.0f, 1.20f, 2.17f },
			{ "\\falmer\\", 0x00F4668, S, kAny1H, 0.0f, 126.4f, 180.0f, 0.87f, 3.00f },
			{ "\\falmer\\", 0x00F4682, S, kSword2H, 0.0f, 69.2f, 180.0f, 0.57f, 2.50f },
			{ "\\falmer\\", 0x00F4683, S, kSword2H, 0.0f, 88.9f, 180.0f, 1.50f, 2.50f },
			{ "\\falmer\\", 0x00B8592, S, kHeavy2H, 0.0f, 88.9f, 180.0f, 1.50f, 2.50f },
			{ "\\draugr\\", 0x00F4662, S, kAny1H, 5.3f, 115.3f, 178.6f, 0.77f, 4.00f },
			{ "\\draugr\\", 0x00F4663, S, kAny1H, 2.9f, 47.6f, 177.4f, 0.05f, 1.33f },
			{ "\\draugr\\", 0x00F4664, S, kAny1H, 5.3f, 115.3f, 178.6f, 0.37f, 1.30f },
			{ "\\draugr\\", 0x00BDA9F, S, kAny1H, 5.3f, 103.9f, -179.4f, 0.37f, 2.33f },
			{ "\\draugr\\", 0x00F62A6, S, kSword2H, 0.0f, 66.7f, 178.6f, 1.47f, 2.50f },
			{ "\\draugr\\", 0x00F62A7, S, kHeavy2H, 0.0f, 66.7f, 178.6f, 1.47f, 2.50f },
			{ "\\chaurusflyer\\", 0x0012D41, DG, kAny1H, 0.0f, 127.1f, 180.0f, 1.90f, 4.83f },
			{ "\\chaurusflyer\\", 0x0012D42, DG, kAny1H, 0.0f, 127.1f, 180.0f, 3.60f, 6.00f },
			{ "\\chaurusflyer\\", 0x0012D43, DG, kSword2H, 0.0f, 110.8f, 180.0f, 2.43f, 6.67f },
			{ "\\chaurusflyer\\", 0x0012D44, DG, kHeavy2H, 0.0f, 127.1f, 180.0f, 1.00f, 4.67f },
			{ "\\vampirebrute\\", 0x0013B71, DG, kAny1H, -30.2f, 147.0f, -173.1f, 0.67f, 7.00f },
			{ "\\vampirebrute\\", 0x0013B73, DG, kHeavy2H, -8.5f, 165.4f, 166.8f, 0.67f, 7.33f },
			{ "\\dlc02\\riekling\\", 0x00274F2, DB, kBlade1H, 0.0f, 78.0f, 180.0f, 0.67f, 2.93f },
			{ "\\dlc02\\riekling\\", 0x00274F3, DB, kAny1H, 0.0f, 105.3f, 180.0f, 0.70f, 1.87f },
			{ "\\dlc02\\riekling\\", 0x00274F4, DB, kSword2H, 0.0f, 148.8f, 180.0f, 0.77f, 2.07f },
			{ "\\dlc02\\riekling\\", 0x00274F5, DB, kHeavy2H, 0.0f, 105.3f, 180.0f, 0.80f, 2.53f },
			{ "\\scrib\\", 0x0030C90, DB, kBlade1H, 0.0f, 118.2f, 180.0f, 0.30f, 2.60f },
			{ "\\scrib\\", 0x0030C91, DB, kAny1H, 0.0f, 77.7f, 180.0f, 0.57f, 2.07f },
			{ "\\scrib\\", 0x0030C92, DB, kSword2H, 0.0f, 109.3f, 180.0f, 1.10f, 3.67f },
			{ "\\scrib\\", 0x0030C93, DB, kHeavy2H, 0.0f, 109.3f, 180.0f, 1.10f, 3.67f },
			{ "skeletonboar.nif", 0x0030C96, DB, kBlade1H, 0.0f, 134.8f, 180.0f, 0.40f, 2.17f },
			{ "skeletonboar.nif", 0x0030C97, DB, kAny1H, 0.0f, 174.1f, 180.0f, 0.37f, 1.30f },
			{ "skeletonboar.nif", 0x0030C98, DB, kSword2H, 0.0f, 117.7f, 180.0f, 0.97f, 1.93f },
			{ "skeletonboar.nif", 0x0030C99, DB, kHeavy2H, 0.0f, 181.4f, 180.0f, 1.10f, 3.67f },
			{ "\\benthiclurker\\", 0x0030CAA, DB, kAny1H, 0.0f, 121.0f, 180.0f, 1.13f, 2.67f },
			{ "\\benthiclurker\\", 0x0030CAB, DB, kSword2H, 0.0f, 121.0f, 180.0f, 0.63f, 2.83f },
			{ "\\benthiclurker\\", 0x0030CAC, DB, kHeavy2H, 0.0f, 121.0f, 180.0f, 0.67f, 7.33f },
			{ "\\dwarvenballistacenturion\\", 0x0030CAE, DB, kAny1H, 0.0f, 97.4f, 180.0f, 0.50f, 3.33f },
			{ "\\dwarvenballistacenturion\\", 0x0030CAF, DB, kSword2H, 0.0f, 97.4f, 180.0f, 0.53f, 2.50f },
			{ "\\dwarvenballistacenturion\\", 0x0030CB0, DB, kHeavy2H, 0.0f, 97.4f, 180.0f, 1.50f, 2.50f },
		};

		bool Blunt(RE::TESForm* a_form)
		{
			auto* w = a_form ? a_form->As<RE::TESObjectWEAP>() : nullptr;
			return w && (w->GetWeaponType() == RE::WEAPON_TYPE::kOneHandAxe || w->GetWeaponType() == RE::WEAPON_TYPE::kOneHandMace);
		}

		// The skeleton in lower case; empty for bodies the animations were not made for
		std::string CreatureBody(RE::Actor* a_actor)
		{
			const auto* race = a_actor->GetRace();
			const char* path = race ? race->skeletonModels[0].GetModel() : nullptr;
			if (!path || race->data.height[0] * a_actor->GetScale() > 1.6f) return {};  // the giant spiders: the hand would end inside them
			std::string s(path);
			std::ranges::transform(s, s.begin(), [](unsigned char c) { return c == '/' ? '\\' : static_cast<char>(std::tolower(c)); });
			if (s.ends_with("draugr\\character assets\\skeletons.nif")) return {};  // bare skeletons move by other rules
			return s;
		}

		std::uint32_t WeaponMask(RE::Actor* a_actor)
		{
			switch (SovereignFSM::ClassifyWeapon(a_actor)) {
			case WeaponClassId::kUnarmed:      return kFists;
			case WeaponClassId::kGreatsword2H: return kSword2H;
			case WeaponClassId::kHeavy2H:      return kHeavy2H;
			case WeaponClassId::kAxeMace1H:    return kBlunt1H;
			case WeaponClassId::kDualWield:
				return Blunt(a_actor->GetEquippedObject(false)) || Blunt(a_actor->GetEquippedObject(true)) ? kDualAny : (kDualAny | kDualBlade);
			default: return kBlade1H;
			}
		}

		// Behind the victim's shoulders counts as behind, everything else as in front: the warp turns the bodies the rest of the way
		bool FromBehind(RE::Actor* a_attacker, RE::Actor* a_victim)
		{
			const auto d = a_attacker->GetPosition() - a_victim->GetPosition();
			return std::abs(Wrap(std::atan2(d.x, d.y) - a_victim->data.angle.z)) >= 115.0f * kDeg;
		}

		RE::FormID g_lastIdle{ 0 };

		// Every move that fits weapon, side and body state, best first: little ground to cover from a_dist, quick to its first contact,
		// not the one just seen, decapitations rare.
		std::vector<SovereignPairedFinisher::Choice> Matching(RE::Actor* a_attacker, RE::Actor* a_victim, float a_dist)
		{
			std::vector<std::pair<float, SovereignPairedFinisher::Choice>> found;
			auto* dh = RE::TESDataHandler::GetSingleton();
			if (!dh) return {};
			const bool  back = FromBehind(a_attacker, a_victim), shield = SovereignFSM::HasShield(a_attacker), bleed = a_victim->AsActorState()->IsBleedingOut();
			const float decapBias = Chance(0.30f) ? -1.5f : 4.0f;
			auto        mask = WeaponMask(a_attacker);
			if (!SovereignFSM::IsHumanoidActor(a_victim)) {
				const auto body = back || bleed ? std::string{} : CreatureBody(a_victim);
				if (body.empty()) return {};
				if (mask & kDualAny) mask = Blunt(a_attacker->GetEquippedObject(false)) ? kBlunt1H : kBlade1H;
				for (const auto& m : kCreatureMoves) {
					if (!(m.weapons & mask) || body.find(m.body) == std::string::npos) continue;
					auto* idle = dh->LookupForm<RE::TESIdleForm>(m.id, m.plugin);
					if (!idle || SovereignPairedFinisher::IsKillmoveBlacklisted(idle->GetFormID())) continue;
					const float score = std::abs(a_dist - std::hypot(m.right, m.fwd)) / 35.0f + std::uniform_real_distribution<float>(0.0f, 2.0f)(Rng()) + (m.hit > 1.2f ? 2.0f : m.hit > 0.8f ? 0.7f : 0.0f) +
					                    (m.length > 4.5f ? 1.5f : 0.0f) + (idle->GetFormID() == g_lastIdle ? 1.5f : 0.0f);
					found.push_back({ score, { idle, m.right, m.fwd, m.yaw * kDeg, m.hit } });
				}
			}
			else for (const auto& m : kMoves) {
				if (!(m.weapons & mask) || m.back != back || m.bleed != bleed) continue;
				if ((m.need == kShield && !shield) || (m.need == kNoShield && shield)) continue;
				auto* idle = dh->LookupForm<RE::TESIdleForm>(m.id, m.plugin);
				if (!idle || SovereignPairedFinisher::IsKillmoveBlacklisted(idle->GetFormID())) continue;
				const float score = std::abs(a_dist - std::hypot(m.right, m.fwd)) / 35.0f + std::uniform_real_distribution<float>(0.0f, 2.0f)(Rng()) + (m.decap ? decapBias : 0.0f) +
				                    (m.hit > 1.2f ? 2.0f : m.hit > 0.8f ? 0.7f : 0.0f) + (idle->GetFormID() == g_lastIdle ? 1.5f : 0.0f);
				found.push_back({ score, { idle, m.right, m.fwd, m.yaw * kDeg, m.hit } });
			}
			std::ranges::sort(found, {}, &std::pair<float, SovereignPairedFinisher::Choice>::first);
			std::vector<SovereignPairedFinisher::Choice> out;
			for (const auto& [score, c] : found) out.push_back(c);
			return out;
		}

		bool VictimReady(RE::Actor* a_victim)
		{
			auto* st = a_victim->AsActorState();
			return a_victim->Is3DLoaded() && !a_victim->IsInRagdollState() && !a_victim->IsInKillMove() && !a_victim->IsOnMount() &&
			       st->GetKnockState() == RE::KNOCK_STATE_ENUM::kNormal && st->GetSitSleepState() == RE::SIT_SLEEP_STATE::kNormal && !st->IsSwimming();
		}

		// ---- blacklist (main thread) -------------------------------------------------------------------------------------

		std::mutex                     g_blacklistLock;  // the menu edits it from the render thread
		std::unordered_set<RE::FormID> g_blacklist;
		bool                           g_blacklistLoaded{ false };
		std::string                    g_lastName;

		std::filesystem::path BlacklistPath()
		{
			HMODULE mod = nullptr;
			::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&BlacklistPath), &mod);
			wchar_t buf[MAX_PATH]{};
			::GetModuleFileNameW(mod, buf, MAX_PATH);
			return std::filesystem::path(buf).parent_path() / L"FreeflowCombat_KillmoveBlacklist.txt";
		}

		void LoadBlacklist()
		{
			if (g_blacklistLoaded) return;
			g_blacklistLoaded = true;
			std::ifstream in(BlacklistPath());
			for (std::string line; std::getline(in, line);) {
				try {
					if (!line.empty()) g_blacklist.insert(static_cast<RE::FormID>(std::stoul(line, nullptr, 16)));
				} catch (...) {
					logger::warn("SovereignPairedFinisher: ignoring bad killmove blacklist line '{}'", line);
				}
			}
		}
	}

	SovereignPairedFinisher& SovereignPairedFinisher::Get()
	{
		static SovereignPairedFinisher instance;
		return instance;
	}

	namespace
	{
		void SaveBlacklist()  // under g_blacklistLock
		{
			std::ofstream out(BlacklistPath(), std::ios::trunc);
			for (const auto id : g_blacklist) out << std::hex << std::uppercase << id << "\n";
		}
	}

	bool SovereignPairedFinisher::IsKillmoveBlacklisted(RE::FormID a_idle)
	{
		std::scoped_lock l(g_blacklistLock);
		LoadBlacklist();
		return g_blacklist.contains(a_idle);
	}

	bool SovereignPairedFinisher::BlacklistLastKillmove(std::string& a_outName)
	{
		std::scoped_lock l(g_blacklistLock);
		LoadBlacklist();
		if (g_lastIdle == 0) return false;
		a_outName = g_lastName;
		g_blacklist.insert(g_lastIdle);
		SaveBlacklist();
		logger::info("SovereignPairedFinisher: blacklisted killmove {:08X} ({})", g_lastIdle, g_lastName);
		return true;
	}

	std::vector<std::pair<RE::FormID, std::string>> SovereignPairedFinisher::Blacklist()
	{
		std::vector<std::pair<RE::FormID, std::string>> out;
		std::scoped_lock l(g_blacklistLock);
		LoadBlacklist();
		for (const auto id : g_blacklist) {
			const auto* idle = RE::TESForm::LookupByID<RE::TESIdleForm>(id);
			if (!idle) continue;  // of a mod that is not active now; it stays in the file
			const char* name = idle->GetFormEditorID();
			out.emplace_back(id, name && *name ? std::string(name) : std::format("{:08X}", id));
		}
		std::ranges::sort(out, {}, &std::pair<RE::FormID, std::string>::second);
		return out;
	}

	void SovereignPairedFinisher::RemoveFromBlacklist(RE::FormID a_idle)
	{
		std::scoped_lock l(g_blacklistLock);
		LoadBlacklist();
		if (g_blacklist.erase(a_idle)) SaveBlacklist();
	}

	std::string SovereignPairedFinisher::LastKillmoveName() { return g_lastName; }

	// The engine's own answer (GetPairedAnimation). The IsInKillMove flag is no proof: it stays set when a paired idle aborts.
	bool SovereignPairedFinisher::IsInPairedAnimation(RE::Actor* a_actor)
	{
		if (!a_actor) return false;
		static RE::TESConditionItem* cond = [] {
			auto* c = new RE::TESConditionItem();
			c->data.functionData.function = RE::FUNCTION_DATA::FunctionID::kGetPairedAnimation;
			c->data.comparisonValue.f = 0.0f;
			c->data.flags.opCode = RE::CONDITION_ITEM_DATA::OpCode::kNotEqualTo;
			c->data.object = RE::CONDITIONITEMOBJECT::kSelf;
			return c;
		}();
		RE::ConditionCheckParams params(a_actor, nullptr);
		return (*cond)(params);
	}

	namespace
	{
		std::mutex                                                             g_killmoveLock;
		std::unordered_map<RE::FormID, std::chrono::steady_clock::time_point> g_inKillmove;
	}

	bool SovereignPairedFinisher::WasInKillmove(RE::FormID a_id)
	{
		std::scoped_lock l(g_killmoveLock);
		const auto it = g_inKillmove.find(a_id);
		return it != g_inKillmove.end() && std::chrono::steady_clock::now() - it->second < std::chrono::seconds(5);
	}

	void SovereignPairedFinisher::NoteKillmove(RE::FormID a_id, bool a_in)
	{
		const auto       now = std::chrono::steady_clock::now();
		std::scoped_lock l(g_killmoveLock);
		std::erase_if(g_inKillmove, [&](const auto& kv) { return now - kv.second > std::chrono::seconds(10); });
		if (a_in) g_inKillmove[a_id] = now;
		else g_inKillmove.erase(a_id);
	}

	void SovereignPairedFinisher::Clear()
	{
		_rushing = false;
		if (const auto doomed = _doomed.load(); doomed != 0) {  // its health is as good as gone; if nobody kills it now, somebody has to
			auto* atk = RE::TESForm::LookupByID<RE::Actor>(_attackerID.load());
			auto* vic = RE::TESForm::LookupByID<RE::Actor>(doomed);
			if (atk && vic) MakeSure(atk, vic);
		}
		if (IsActive()) {
			for (const auto id : { _attackerID.load(), _doomed.load() }) {
				if (auto* a = RE::TESForm::LookupByID<RE::Actor>(id)) {
					if (!a->IsDead()) a->GetActorRuntimeData().boolFlags.reset(RE::Actor::BOOL_FLAGS::kIsInKillMove);
					SovereignFSM::Get().ExitPairedFinisher(a, _covering);  // never got going: blend out of our own clip
				}
			}
		}
		_active = false;
		_doomed = 0;
		_attackerID = 0;
		_choices.clear();
		_started = _seenPaired = _covering = false;
		_tries = 0;
		_elapsed = _unpaired = 0.0f;
		_planned = 0;
	}

	namespace
	{
		constexpr float kAnyError = 100.0f;  // added to a mark tolerance that is 0.05 to 1 in the game's files

		// Sets the playback speed of the paired clip this actor is in. Returns its clip time, or -1 while there is none.
		// The engine holds the clip until both stand on their marks. Where a body is in the way that lasts long enough to look like a
		// freeze; with a_anywhere the pair starts from where it stands, and without it the clip has its own tolerance back.
		float SetPairedClipSpeed(RE::Actor* a_actor, float a_speed, bool a_anywhere = false)
		{
			RE::BSTSmartPointer<RE::BSAnimationGraphManager> mgr;
			if (!a_actor || !a_actor->GetAnimationGraphManager(mgr) || !mgr) return -1.0f;
			static const std::uintptr_t sync = RE::VTABLE_BSSynchronizedClipGenerator[0].address(), plain = RE::VTABLE_hkbClipGenerator[0].address();
			const auto paired = [](const char* n) {
				std::string s(n ? n : "");
				std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
				return s.find("paired_") != std::string::npos;
			};
			float time = -1.0f;
			RE::BSSpinLockGuard lock(mgr->GetRuntimeData().updateLock);
			for (auto& g : mgr->graphs) {
				auto* nodes = g && g->behaviorGraph ? g->behaviorGraph->activeNodes : nullptr;
				if (!nodes) continue;
				for (auto& info : *nodes) {
					auto* node = info.nodeClone;
					if (!node) continue;
					const auto vt = *reinterpret_cast<const std::uintptr_t*>(node);
					auto* clip = vt == sync ? reinterpret_cast<RE::BSSynchronizedClipGenerator*>(node)->clipGenerator : vt == plain ? reinterpret_cast<RE::hkbClipGenerator*>(node) : nullptr;
					if (!clip || !paired(clip->animationName.c_str())) continue;
					if (vt == sync) {
						auto& most = reinterpret_cast<RE::BSSynchronizedClipGenerator*>(node)->markErrorThreshold;
						if (a_anywhere != (most >= kAnyError)) most += a_anywhere ? kAnyError : -kAnyError;
					}
					clip->playbackSpeed = a_speed;
					time = std::max(time, clip->localTime);
				}
			}
			return time;
		}
	}

	// Every rule but the dice: who may be executed, from where, and with what
	bool SovereignPairedFinisher::Allowed(RE::Actor* a_attacker, RE::Actor* a_victim)
	{
		if (!GetSettings().killmovesEnabled || _doomed != 0 || !a_attacker || !a_victim || !a_attacker->IsPlayerRef() || a_victim->IsDead()) return false;
		if (a_victim->IsEssential() || a_victim->IsProtected() || a_victim->IsChild() || a_victim->IsPlayerTeammate() ||
			!a_victim->IsHostileToActor(a_attacker) || !VictimReady(a_victim)) {
			return false;
		}
		if (a_attacker->IsInMidair() || CreatureMotion::Of(a_victim->GetFormID()) != Carry::kNone) return false;
		const auto st = SovereignFSM::Get().GetStateCopy(a_attacker->GetFormID());
		if (st.state == CombatState::kDodgeAttack && st.isHeavySwing) return false;  // momentum of a leap cannot stop into a standing grapple
		return std::abs(a_victim->GetPosition().z - a_attacker->GetPosition().z) <= 38.0f;
	}

	bool SovereignPairedFinisher::Roll(RE::Actor* a_attacker, RE::Actor* a_victim, bool a_broken)
	{
		bool last = true;
		if (auto* pl = RE::ProcessLists::GetSingleton()) {
			const auto me = a_attacker->GetPosition();
			for (auto& h : pl->highActorHandles) {
				auto p = h.get();
				if (!p || p.get() == a_victim || p.get() == a_attacker || p->IsDead() || p->IsPlayerTeammate() || !p->IsInCombat() || !p->IsHostileToActor(a_attacker)) continue;
				if (me.GetDistance(p->GetPosition()) > 1500.0f) continue;
				last = false;
				break;
			}
		}
		// Other enemies hold back while one runs, and the player cannot be hit from the reservation on (see IsInIFrames)
		const float chance = GetSettings().killmoveChance * (a_broken || SovereignFSM::Get().GetStateCopy(a_attacker->GetFormID()).isCounterSwing ? 2.0f : 1.0f);
		return last || (_cooldown <= 0.0f && Chance(chance));
	}

	// A swing has just started that would kill if it connects. Decide now, so the wind-up can already carry the player to where the
	// killmove begins. Nothing is committed: a miss, block or dodge leaves an ordinary swing. Returns the distance to strike from.
	float SovereignPairedFinisher::Plan(RE::Actor* a_attacker, RE::Actor* a_victim, bool a_broken, float a_strikeDist)
	{
		_planned = 0;
		if (!Allowed(a_attacker, a_victim)) return a_strikeDist;
		_planned = a_victim->GetFormID();
		_planAge = 0.0f;
		_planGo = Roll(a_attacker, a_victim, a_broken);
		_choices.clear();
		if (!_planGo) return a_strikeDist;
		_choices = Matching(a_attacker, a_victim, a_strikeDist * 0.85f);
		if (_choices.empty()) return a_strikeDist;
		// The hide of a big body is closer than its middle, so there the blade also lands from further away, which is where its killmoves begin
		const auto* root = SovereignFSM::IsHumanoidActor(a_victim) ? nullptr : a_victim->Get3D();
		const float most = a_strikeDist + (root ? std::clamp(root->worldBound.radius * 0.55f - 25.0f, 0.0f, 60.0f) : 0.0f);
		return std::clamp(std::hypot(_choices.front().right, _choices.front().fwd), std::min(62.0f, a_strikeDist), most);
	}

	bool SovereignPairedFinisher::Reserve(RE::Actor* a_attacker, RE::Actor* a_victim, bool a_broken)
	{
		if (!Allowed(a_attacker, a_victim)) return false;
		const bool planned = _planned == a_victim->GetFormID() && _planAge < 2.0f;
		if (planned ? !_planGo : !Roll(a_attacker, a_victim, a_broken)) return false;
		const auto  gap = a_victim->GetPosition() - a_attacker->GetPosition();
		const float dist = std::hypot(gap.x, gap.y);
		// The plan stands unless the victim turned its other side in the meantime
		if (!planned || _choices.empty() || (std::abs(_choices.front().yaw) < 1.0f) != FromBehind(a_attacker, a_victim)) _choices = Matching(a_attacker, a_victim, dist);
		if (_choices.empty()) return false;
		const auto& c = _choices.front();
		if (std::abs(dist - std::hypot(c.right, c.fwd)) > 110.0f) return false;  // cannot be covered in a blink: die on the hit instead

		logger::info("SovereignPairedFinisher: killing blow on {} {:08X} at {:.0f} units, killmove wants {:.0f} (planned={})", SovereignFSM::IsHumanoidActor(a_victim) ? "person" : "creature", a_victim->GetFormID(), dist, std::hypot(c.right, c.fwd), planned);
		_elapsed = 0.0f;
		_planned = 0;
		_attackerID = a_attacker->GetFormID();
		_doomed = a_victim->GetFormID();
		return true;
	}

	void SovereignPairedFinisher::Kill(RE::Actor* a_attacker, RE::Actor* a_victim, bool a_ragdoll)
	{
		if (!a_victim || a_victim->IsDead()) return;
		auto*       avo = a_victim->AsActorValueOwner();
		const float hp = avo->GetActorValue(RE::ActorValue::kHealth);
		if (hp > 0.0f) avo->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, RE::ActorValue::kHealth, -(hp + 100.0f));
		if (!a_victim->IsDead()) a_victim->KillImpl(a_attacker, std::max(hp, 0.0f) + 100.0f, true, a_ragdoll);
		MakeSure(a_attacker, a_victim);
		logger::info("SovereignPairedFinisher: killed {:08X} (ragdoll={}, dead={})", a_victim->GetFormID(), a_ragdoll, a_victim->IsDead());
	}

	void SovereignPairedFinisher::MakeSure(RE::Actor* a_attacker, RE::Actor* a_victim)
	{
		if (!a_attacker || !a_victim || a_victim->IsDead() || a_victim->IsEssential() || a_victim->IsPlayerRef()) return;
		std::scoped_lock l(_leftLock);
		if (std::ranges::any_of(_left, [&](const Leftover& o) { return o.victim == a_victim->GetFormID(); })) return;
		_left.push_back({ a_attacker->GetFormID(), a_victim->GetFormID() });
	}

	// A killmove that was refused, cut short or taken over by another mod could leave a victim without health on its feet, immune to every blow
	void SovereignPairedFinisher::FinishOff(float a_dt)
	{
		std::vector<Leftover> now;
		{
			std::scoped_lock l(_leftLock);
			std::erase_if(_left, [&](Leftover& o) {
				o.age += a_dt;
				if (o.age < 0.40f) return false;
				o.age = 0.0f;
				++o.tries;
				now.push_back(o);
				return o.tries >= 4;
			});
		}
		for (const auto& o : now) {
			auto* vic = RE::TESForm::LookupByID<RE::Actor>(o.victim);
			auto* atk = RE::TESForm::LookupByID<RE::Actor>(o.attacker);
			const auto forget = [&] {
				std::scoped_lock l(_leftLock);
				std::erase_if(_left, [&](const Leftover& x) { return x.victim == o.victim; });
			};
			if (!vic || !atk || vic->IsDead() || !vic->Is3DLoaded() || vic->IsEssential() || vic->AsActorValueOwner()->GetActorValue(RE::ActorValue::kHealth) > 0.0f) {
				forget();
				continue;
			}
			if (IsDoomed(o.victim) || IsInPairedAnimation(vic)) continue;  // on its way
			vic->GetActorRuntimeData().boolFlags.reset(RE::Actor::BOOL_FLAGS::kIsInKillMove);
			NoteKillmove(o.victim, false);
			vic->KillImpl(atk, 100.0f, true, false);
			logger::warn("SovereignPairedFinisher: {:08X} stood there without health, killed again (try {}, dead={})", o.victim, o.tries, vic->IsDead());
			if (o.tries >= 4 && !vic->IsDead()) {
				// Somebody keeps it alive on purpose. Then it has to be able to fight on.
				vic->AsActorValueOwner()->RestoreActorValue(RE::ActorValue::kHealth, 5.0f - vic->AsActorValueOwner()->GetActorValue(RE::ActorValue::kHealth));
			}
		}
	}

	// Moves both bodies to the start position of the chosen move and returns how far off they still are. After a planned swing only
	// a few units and degrees are left, covered by the freeze on impact. The player takes the larger share.
	SovereignPairedFinisher::Offset SovereignPairedFinisher::SteerPair(RE::Actor* a_attacker, RE::Actor* a_victim, float a_sec)
	{
		const auto& c = _choices.front();
		const auto  d = a_victim->GetPosition() - a_attacker->GetPosition();
		const float atkYaw = std::atan2(d.x, d.y) - std::atan2(c.right, c.fwd), vicYaw = atkYaw + c.yaw;
		const float ex = std::cos(atkYaw) * c.right + std::sin(atkYaw) * c.fwd - d.x;  // what the gap should be, minus what it is
		const float ey = -std::sin(atkYaw) * c.right + std::cos(atkYaw) * c.fwd - d.y;
		const float err = std::hypot(ex, ey), sec = std::max(a_sec, 0.07f);
		const float k = std::min(1.0f / sec, 600.0f / std::max(err, 1.0f));
		auto&       pose = SovereignPoseDriver::Get();
		if (SovereignFSM::IsHumanoidActor(a_victim)) {
			pose.Steer(a_attacker, -0.65f * ex * k, -0.65f * ey * k, Wrap(atkYaw), sec);
			pose.Steer(a_victim, 0.35f * ex * k, 0.35f * ey * k, Wrap(vicYaw), sec);
		} else {
			// A creature's pose is the game's and it is heavy: the player covers the distance, the creature only turns
			pose.Steer(a_attacker, -ex * k, -ey * k, Wrap(atkYaw), sec);
			const float turn = Wrap(vicYaw - a_victim->data.angle.z), most = 12.0f * _frame;
			a_victim->SetHeading(Wrap(a_victim->data.angle.z + std::clamp(turn * std::min(1.0f, 1.8f * _frame / sec), -most, most)));
		}
		return { err, std::max(std::abs(Wrap(atkYaw - a_attacker->data.angle.z)), std::abs(Wrap(vicYaw - a_victim->data.angle.z))), atkYaw };
	}

	void SovereignPairedFinisher::Begin(RE::Actor* a_attacker, RE::Actor* a_victim)
	{
		const auto dz = std::abs(a_victim->GetPosition().z - a_attacker->GetPosition().z);
		const auto off = SteerPair(a_attacker, a_victim, 0.07f);
		if (!VictimReady(a_victim) || off.dist > 60.0f || dz > 45.0f) {
			logger::info("SovereignPairedFinisher: no killmove (off by {:.0f} units, height {:.0f}, ready={})", off.dist, dz, VictimReady(a_victim));
			Clear();
			Kill(a_attacker, a_victim, false);  // an ordinary death, with its animation
			return;
		}
		logger::info("SovereignPairedFinisher: pair in place after {:.2f} s, off by {:.0f} units / {:.0f} deg", _elapsed, off.dist, off.yaw / kDeg);
		_active = true;
		_rushing = _covering = true;
		_waited = 0.0f;
		_started = _seenPaired = false;
		_tries = 0;
		_elapsed = _unpaired = 0.0f;
		SovereignFSM::Get().EnterPairedFinisher(a_attacker);
		SovereignFSM::Get().EnterPairedFinisher(a_victim);
		if (auto* player = a_attacker->As<RE::PlayerCharacter>()) {
			PlayerFacing::Get().Tick(player, 0.0f);  // hold the camera before anything turns
			PlayerFacing::Get().ApplyYaw(player, Wrap(off.attackerYaw));
		}
		const float reach = GetSettings().repelRadius;
		SovereignEnemyDirector::Get().Repel(a_victim->GetFormID(), reach > 0.0f ? reach + 40.0f : 0.0f, 1.0f);
		_started = Fire(a_attacker, a_victim);
	}

	bool SovereignPairedFinisher::Fire(RE::Actor* a_attacker, RE::Actor* a_victim)
	{
		auto* proc = a_attacker->GetActorRuntimeData().currentProcess;
		if (!proc) return false;
		// Anything still running in either behaviour graph makes the engine refuse the pair
		for (auto* a : { a_attacker, a_victim }) {
			a->SetGraphVariableBool("IsBlocking", false);
			a->SetGraphVariableBool("bAnimationDriven", false);
			for (const char* ev : { "blockStop", "attackStop", "staggerStop", "recoilStop" }) a->NotifyAnimationGraph(ev);
			a->AsActorState()->actorState1.meleeAttackState = RE::ATTACK_STATE_ENUM::kNone;
			if (auto* p = a->GetActorRuntimeData().currentProcess) p->StopCurrentIdle(a, true);
		}
		const std::size_t n = std::min<std::size_t>(_choices.size(), 4);
		for (std::size_t i = 0; i < n; ++i) {
			auto* idle = _choices[i].idle;
			if (!idle) continue;
			_hit = _choices[i].hit;
			// Weapon, side and state were already matched; what is left on these records are dice rolls and perk checks
			auto* saved = idle->conditions.head;
			idle->conditions.head = nullptr;
			const bool ok = proc->SetupSpecialIdle(a_attacker, RE::DEFAULT_OBJECT::kActionIdle, idle, true, false, a_victim);
			idle->conditions.head = saved;
			if (!ok) continue;
			a_victim->GetActorRuntimeData().boolFlags.set(RE::Actor::BOOL_FLAGS::kIsInKillMove);
			NoteKillmove(a_victim->GetFormID());
			if (a_attacker->IsPlayerRef()) SovereignCamera::Get().TriggerKillZoom(a_victim->GetFormID());
			g_lastIdle = idle->GetFormID();
			g_lastName = idle->GetFormEditorID() ? idle->GetFormEditorID() : std::format("{:08X}", g_lastIdle);
			logger::info("SovereignPairedFinisher: started REAL paired killmove {:08X} ({}) {:08X} -> {:08X}, side={}, bleedout={}, dist={:.0f}",
				g_lastIdle, g_lastName, a_attacker->GetFormID(), a_victim->GetFormID(),
				FromBehind(a_attacker, a_victim) ? "back" : "front", a_victim->AsActorState()->IsBleedingOut(), a_attacker->GetPosition().GetDistance(a_victim->GetPosition()));
			return true;
		}
		return false;
	}

	void SovereignPairedFinisher::Tick(float a_dt)
	{
		_cooldown = std::max(0.0f, _cooldown - a_dt);
		FinishOff(a_dt);
		_planAge += a_dt;
		_frame = a_dt;
		if (auto* pl = RE::ProcessLists::GetSingleton()) {  // killmoves of the game and of other mods count as well
			for (auto& h : pl->highActorHandles) {
				if (auto p = h.get(); p && p->IsInKillMove()) NoteKillmove(p->GetFormID());
			}
		}
		if (IsActive() && _started) NoteKillmove(_doomed);
		if (_doomed == 0) return;
		_elapsed += a_dt;
		auto* atk = RE::TESForm::LookupByID<RE::Actor>(_attackerID);
		auto* vic = RE::TESForm::LookupByID<RE::Actor>(_doomed);
		if (!atk || !vic || atk->IsDead()) {
			const bool played = _started;
			Clear();
			if (vic && atk) Kill(atk, vic, played);
			return;
		}

		if (!IsActive()) {
			if (vic->IsDead()) {
				Clear();
				return;
			}
			const auto      st = SovereignFSM::Get().GetState(atk->GetFormID());
			const bool      swinging = st == CombatState::kLightAttack || st == CombatState::kHeavyAttack || st == CombatState::kGuardCounter || st == CombatState::kDodgeAttack;
			if (swinging) {
				// The blow has landed and the picture freezes for a moment: that is when the bodies snap into place and the killmove takes over
				const auto off = SteerPair(atk, vic, 0.10f - _elapsed);
				const bool there = off.dist <= 14.0f && off.yaw <= 14.0f * kDeg;
				if (_elapsed < 0.07f || (!there && _elapsed < (off.dist > 45.0f ? 0.26f : 0.18f))) return;
			}
			if (swinging || st == CombatState::kLocomotion) {
				Begin(atk, vic);
			} else {
				Clear();
				Kill(atk, vic, false);  // the player's swing was taken away from him: no cutscene
			}
			return;
		}

		if (!_started) {
			if (++_tries <= 6) {
				_started = Fire(atk, vic);
				return;
			}
			logger::info("SovereignPairedFinisher: engine refused every matching killmove (dist={:.0f}), plain death", atk->GetPosition().GetDistance(vic->GetPosition()));
			vic->GetActorRuntimeData().boolFlags.reset(RE::Actor::BOOL_FLAGS::kIsInKillMove);
			Clear();
			NoteKillmove(vic->GetFormID(), false);
			Kill(atk, vic, false);
			return;
		}

		// The blow that kills has already been wound up and landed, so the animation's own wind-up runs fast until its first contact.
		// Long ones (grabs, throws) are more than a wind-up and only get a push.
		if (_rushing) {
			const float most = std::clamp(GetSettings().killmoveRushMax, 1.0f, 3.5f);
			const float speed = _hit > 1.2f ? std::min(1.7f, most) : std::clamp(_hit / 0.28f, 1.0f, most);
			const bool  late = _covering && _elapsed > 0.26f;  // usually it runs after 0.13 to 0.24 s
			const float a = SetPairedClipSpeed(atk, speed, late), v = SetPairedClipSpeed(vic, speed, late);
			const float at = std::max(a, v);
			// Loading the pair and placing it takes the engine some frames. Until then the blow follows through instead of standing still.
			if (_covering && (at > 0.005f || _elapsed > 0.6f)) {
				_covering = false;
				_waited = _elapsed;
				for (auto* x : { atk, vic }) SovereignPoseDriver::Get().ReleaseToLocomotion(x, 0.07f, false);
			}
			if (!_covering && (at >= _hit - 0.06f || _elapsed > 1.6f)) {
				_rushing = false;
				SetPairedClipSpeed(atk, 1.0f);
				SetPairedClipSpeed(vic, 1.0f);
				logger::info("SovereignPairedFinisher: wind-up at {:.1f}x, contact {:.2f} s after the blow (clip {:.2f} / {:.2f}, ran after {:.2f}{}, attacker={}, victim={})", speed, _elapsed, at, _hit, _waited, _waited > 0.26f ? " off its marks" : "", a >= 0.0f, v >= 0.0f);
			}
		}

		if (IsInPairedAnimation(atk) || IsInPairedAnimation(vic)) {
			_seenPaired = true;
			_unpaired = 0.0f;
			if (!vic->IsDead()) vic->GetActorRuntimeData().boolFlags.set(RE::Actor::BOOL_FLAGS::kIsInKillMove);
		} else {
			_unpaired += a_dt;
		}
		const bool over = _seenPaired ? _unpaired >= 0.15f : _elapsed >= 0.35f;  // accepted but never started: do not leave the victim standing
		if (!over && _elapsed < 12.0f) return;

		// Normally the animation itself killed the victim. If it was cut short, finish it here; the killmove flag stays set
		// across the kill so no death animation can stand the body up again.
		atk->GetActorRuntimeData().boolFlags.reset(RE::Actor::BOOL_FLAGS::kIsInKillMove);
		if (_elapsed >= 12.0f) {
			atk->NotifyAnimationGraph("PairedStop");
			vic->NotifyAnimationGraph("PairedStop");
		}
		if (!_seenPaired) {
			logger::info("SovereignPairedFinisher: accepted but never started, plain death");
			vic->GetActorRuntimeData().boolFlags.reset(RE::Actor::BOOL_FLAGS::kIsInKillMove);
			Clear();
			NoteKillmove(vic->GetFormID(), false);
			Kill(atk, vic, false);
		} else {
			Kill(atk, vic, true);
		}
		_cooldown = 3.0f;
		SovereignCamera::Get().EndKillZoom();
		SovereignEnemyDirector::Get().Repel(0, 0.0f, 1.0f);  // a breath before the next one steps up
		PlayerFacing::Get().NotifyKill();
		Clear();
	}
}
