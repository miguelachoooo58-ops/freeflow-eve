#pragma once

#include "sovereign/ClipBank.h"
#include "sovereign/PackImporter.h"

#include <atomic>
#include <deque>
#include <filesystem>
#include <memory>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace TPC::Sovereign
{
	// Movesets made from the attack packs the player has installed (PackImporter). At every start the packs are looked at in the background, and
	// only if something has changed they are made again. The clips of a moveset are read the first time somebody needs them. Until then, and
	// wherever nothing fits, the base moves are used (GameBase). The packs' own conditions decide who gets what, unless a moveset is picked by hand.
	class Movesets
	{
	public:
		// What a weapon type is set to (Settings::movesets): the base moves, by the packs' own conditions, or one moveset (the number in its key)
		static constexpr std::uint32_t kBuiltIn = 0, kByRules = 1;
		// What else a pack can supply. These follow the weapon classes in Settings::movesets and in the list, and apply to everybody.
		enum Body : std::uint8_t { kStep = 8, kRoll, kBlockHit, kHitReaction, kKinds };

		struct Entry
		{
			std::uint32_t id{ 0 };
			std::string   key, name;  // key: "m" + eight hex digits, also the file name and the start of the clip ids
			WeaponClassId weapon{ WeaponClassId::kAny };
			bool          installed{ false };  // the pack it was made from is part of this game
			std::filesystem::path dir;         // where its clips are
		};

		static Movesets& Get();

		// Folders with a movesets.txt, the most important first. Needs the forms, so after kDataLoaded. Main thread.
		void LoadIndex(std::vector<std::filesystem::path> a_dirs);
		// Looks at the installed packs in the background and makes the movesets anew if anything has changed. Any thread.
		void Import(const std::filesystem::path& a_out, bool a_force);
		struct ImportState
		{
			bool                  running{ false }, ran{ false };
			int                   stage{ 0 }, done{ 0 }, total{ 0 };
			Import::Result        last;
			std::filesystem::path out;
		};
		ImportState GetImport() const;

		// The moveset this actor fights with right now. Main thread.
		std::string For(RE::Actor* a_actor, WeaponClassId a_class, const char* a_builtIn);
		// The pack's clip with this id for this actor, else the base one. FromPack: only the pack's. Main thread.
		const ClipData* FindBody(Body a_kind, const std::string& a_id, RE::Actor* a_actor);
		const ClipData* FromPack(Body a_kind, const std::string& a_id, RE::Actor* a_actor);
		// Settings::followPackRules: the attack Open Animation Replacer would pick for BFCO or MCO right now, by the packs' own rules and priorities, played our
		// way. The packs' frameworks tell their rules about the moment through variables; those do not run here, so we answer for them.
		struct Moment
		{
			int  way{ 0 };  // where the stick points, seen from the way to the target: 0 nowhere, 1 to him, 2 right, 3 away, 4 left
			bool dodge{ false }, counter{ false }, heavy{ false };
			bool sprint{ false }, air{ false }, bash{ false };
			RE::Actor* target{ nullptr };  // whom it is aimed at
			int        key{ -1 };          // where the stick points, seen on the screen: what the keys W, A, S and D mean. Counted like way, -1: not told
			int        waySide{ 0 }, keySide{ 0 };  // the neighbour of either if the stick is close to the diagonal between them
			bool       corner{ false };  // the question is about the diagonal: both count
		};
		struct PackAttack
		{
			const ClipData* clip{ nullptr };  // nothing: no rule applies, still being read, or an animation that is no blow
			int             light{ 0 }, heavy{ 0 };  // what the string goes on with, 0: it does not say
			int             n{ 0 };                  // which one of the string it is
		};
		// Moves from packs that hit nobody: a step (_step, _evade) or a part of a charged attack (_draw its start, _hold its loop, _cast its ending)
		static bool Hitless(const ClipData& a_clip);
		// The attack is a spell: no blow of the weapon, and it goes from where one stands
		static bool Spell(const ClipData& a_clip) { return a_clip.id.ends_with("_spell"); }
		// Does the pack have a charged attack as the heavy a_n that could come up now, had a light attack prepared it? Main thread.
		bool Charges(RE::Actor* a_actor, WeaponClassId a_class, int a_n, const Moment& a_moment);
		// What a light attack does in its first moment to prepare the heavy one: marks for other plugins, without spells at others
		static std::vector<std::string> Opening(const ClipData& a_clip);
		// a_kind: L light, P heavy, H and O the loop and the ending of a charged heavy, S sprint, T heavy sprint, B out of a raised guard (also without followPackRules). a_n: which one of the string. a_special: only what is made for this very moment. Main thread.
		PackAttack Attack(RE::Actor* a_actor, WeaponClassId a_class, char a_kind, int a_n, const Moment& a_moment, bool a_special = false, bool a_quiet = false);
		std::vector<const ClipData*> PackClips(Body a_kind, const std::string& a_prefix, RE::Actor* a_actor);
		void                         Prepare();  // starts reading what is chosen
		void        Forget();  // actors and their gear changed: a game was loaded

		const ClipData*           Find(const std::string& a_id) const;  // any thread; only ids of installed movesets
		std::shared_ptr<const std::vector<Entry>> Entries() const;  // any thread; stays as it is while somebody holds it

		static bool IsKey(std::string_view a_id) { return a_id.size() > 9 && a_id[0] == 'm' && a_id[9] == '_'; }

	private:
		// One token of a condition in reverse Polish order. A condition this plugin cannot check makes the answer "unknown", never "yes".
		struct Token
		{
			enum class Op : std::uint8_t { kConst, kUnknown, kNot, kAnd, kOr, kType, kKeyword, kEquipped, kActorBase, kRace, kEffect, kPerk, kSpell, kWorn, kWornKeyword, kFemale, kCompare, kChance, kWay,
				kFaction, kActorKeyword, kSlotKeyword, kEffectKeyword, kLocationKeyword, kClass, kStyle, kVoice, kLocation, kWorld, kForm, kPower, kFlag, kXor, kOpen, kClose, kKey } op{ Op::kUnknown };
			bool         left{ false };
			int          n{ 0 };
			RE::TESForm* form{ nullptr };
			// Keywords by name can appear after the game's data is loaded: other plugins make them (Keyword Item Distributor)
			struct Named;
			const Named* name{ nullptr };
			struct Operand
			{
				char             kind{ '#' };  // # number, G global, V graph variable, N something measured (var), actor value: A now, b base, x most, p share of the most
				RE::TESForm*     form{ nullptr };  // N
				char             moment{ 0 };  // V: one that a framework sets for its rules. w, W the direction in two ways of counting, 1 to 4 the key for it, d dodge, c counter, h heavy
				float            number{ 0.0f };
				RE::TESGlobal*   global{ nullptr };
				RE::BSFixedString var;
				char             type{ 'F' };
			} a, b;
		};
		struct Rule
		{
			std::size_t        entry{ 0 };
			std::int64_t       priority{ 0 };
			std::vector<Token> tokens;
			std::vector<std::string> slots;  // dodges and reactions: what stands under these conditions. "dodge_step_f.2": another style of the same mod
			bool               draw{ false };  // one of several at random; the next in rank belong to the draw as well
			bool               named{ false };  // asks for a keyword or form in the right hand: pike, katana, rapier
			bool               left{ false };   // says something about the left hand
		};
		struct Folder  // of attacks, as Open Animation Replacer sees it
		{
			std::string           name, rel;
			std::filesystem::path dir;
			std::int64_t          priority{ 0 };
			std::vector<Token>    tokens;
			bool                  special{ false };  // for the attack after a dodge or a parry
			bool                  corner{ false };   // asks for more than one direction, so it may be made for a diagonal
			std::vector<std::pair<std::string, std::string>> files;  // L3, file
		};
		struct Index
		{
			std::vector<Entry> entries;
			std::vector<Rule>  rules;  // highest priority first
		};
		struct Clips
		{
			std::atomic<int>                                 state{ 0 };  // 0 reading, 1 ready, 2 failed
			std::vector<ClipData>                            clips;
			std::unordered_map<std::string, const ClipData*> byId;
			std::unordered_map<std::string, PackAttack>      moves;  // of a folder
		};
		struct Choice
		{
			std::int64_t  until{ 0 };  // ms
			WeaponClassId weapon{ WeaponClassId::kAny };
			int           entry{ -1 };
		};

		static Token              Parse(const std::string& a_token);
		static RE::BGSKeyword*    KeywordOf(const Token& a_token);
		enum class Answer { kNo, kYes, kUnknown };
		// a_moment: for a single swing. a_maybe: could it ever apply to this actor with this weapon? Then everything that changes from moment to moment is unknown.
		static Answer             Ask(const std::vector<Token>& a_tokens, RE::Actor* a_actor, const Moment* a_moment = nullptr, bool a_maybe = false);
		static bool               Applies(const std::vector<Token>& a_tokens, RE::Actor* a_actor, const Moment* a_moment = nullptr) { return Ask(a_tokens, a_actor, a_moment) == Answer::kYes; }
		static bool               Suits(const Folder& a_folder, RE::Actor* a_actor, const Moment& a_moment);
		std::shared_ptr<Clips>    Open(const Folder& a_folder, WeaponClassId a_class, bool a_bashOnly, bool a_now = true);  // starts making its attacks if nobody has yet
		void                      Foresee(RE::Actor* a_player);
		using Folders = std::vector<Folder>;  // highest priority first
		std::shared_ptr<const Folders> PackFolders();  // the first call starts reading them in the background; empty until then
		static bool               Fits(const Rule& a_rule, WeaponClassId a_made, WeaponClassId a_held);
		int                       ByRules(const Index& a_index, RE::Actor* a_actor, WeaponClassId a_class);
		std::shared_ptr<const Index> Now() const;
		std::vector<const ClipData*> Pick(Body a_kind, RE::Actor* a_actor, const std::string& a_slot, bool a_whole);
		bool                      Ready(const Entry& a_entry);  // starts reading if nobody has yet

		std::vector<std::filesystem::path>                      _dirs;
		std::shared_ptr<const Index>                            _index{ std::make_shared<Index>() };
		std::unordered_map<RE::FormID, Choice>                  _choices;
		mutable std::shared_mutex                               _lock;
		std::unordered_map<std::string, std::shared_ptr<Clips>> _clips;
		struct Work
		{
			std::shared_ptr<Clips> to;
			std::string            key, name;
			std::filesystem::path  dir;
			std::vector<std::pair<std::string, std::string>> files;
			int                    weapon{ 0 };
			bool                   plain{ false };
		};
		std::shared_ptr<const Folders>                          _folders;
		bool                                                    _foldersAsked{ false };
		int                                                     _round{ 0 };  // counts the calls of LoadIndex
		std::deque<Work>                                        _work;     // one after the other, by one thread
		bool                                                    _working{ false };
		std::unordered_map<std::uint64_t, const ClipData*>      _made;     // by the content of the file: packs hold the same animation many times
		std::vector<std::shared_ptr<Clips>>                     _retired;  // from before the last import; somebody may still be in the middle of such a move

		std::atomic<bool>     _importing{ false };
		Import::Progress      _progress;
		Import::Result        _last;
		bool                  _ran{ false };
		std::filesystem::path _out;
	};
}
