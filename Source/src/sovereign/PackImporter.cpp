#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <bcrypt.h>

#include "sovereign/ClipForge.h"
#include "sovereign/HkxFile.h"
#include "sovereign/PackImporter.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <deque>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <regex>
#include <set>
#include <stdexcept>
#include <thread>
#include <tuple>

namespace TPC::Import
{
	namespace fs = std::filesystem;
	using namespace Sovereign;

	namespace
	{
		constexpr const char* kVersion = "17";  // raise it whenever the same packs should give another result
		constexpr const char* kAnim = "meshes\\actors\\character\\animations";

		using Texts = std::vector<std::string>;

		// ---- text ------------------------------------------------------------------------------------------------------------------------
		std::string Lower(std::string s)
		{
			for (char& c : s) c = c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c;
			return s;
		}
		std::string Utf8(const fs::path& p)
		{
			const auto s = p.u8string();
			return { reinterpret_cast<const char*>(s.data()), s.size() };
		}
		fs::path Path(const std::string& s) { return fs::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size())); }
		bool     Has(const std::string& s, const char* a) { return s.find(a) != std::string::npos; }
		bool     HasAny(const std::string& s, std::initializer_list<const char*> a)
		{
			return std::ranges::any_of(a, [&](const char* x) { return Has(s, x); });
		}
		bool Digits(const std::string& s) { return !s.empty() && std::ranges::all_of(s, [](char c) { return c >= '0' && c <= '9'; }); }
		bool WordChar(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
		bool Space(char c) { return c == ' ' || (c >= '\t' && c <= '\r'); }
		std::string Strip(const std::string& s, const char* a_what = " \t\r\n")
		{
			const auto a = s.find_first_not_of(a_what), b = s.find_last_not_of(a_what);
			return a == std::string::npos ? std::string{} : s.substr(a, b - a + 1);
		}
		Texts Split(const std::string& s, const char* a_at, bool a_keepEmpty = true)
		{
			Texts out(1);
			for (char c : s) {
				if (std::strchr(a_at, c)) out.emplace_back();
				else out.back().push_back(c);
			}
			if (!a_keepEmpty) std::erase_if(out, [](const auto& x) { return x.empty(); });
			return out;
		}
		std::string Join(const Texts& a, const char* a_with)
		{
			std::string s;
			for (std::size_t i = 0; i < a.size(); ++i) s += (i ? a_with : "") + a[i];
			return s;
		}
		std::string Replace(std::string s, const std::string& a, const std::string& b)
		{
			for (std::size_t i = 0; (i = s.find(a, i)) != std::string::npos; i += b.size()) s.replace(i, a.size(), b);
			return s;
		}
		std::string Leaf(const std::string& rel) { return rel.substr(rel.rfind('\\') + 1); }  // npos + 1 = 0
		template <class... A>
		std::string Fmt(const char* a_format, A... a)
		{
			char buf[200];
			std::snprintf(buf, sizeof(buf), a_format, a...);
			return buf;
		}
		std::string Esc(const std::string& s)  // read by Plain() in Movesets.cpp
		{
			std::string o;
			for (char c : s) {
				if (std::strchr("%|;>,~/", c) && c) o += Fmt("%%%02X", static_cast<unsigned>(static_cast<unsigned char>(c)));
				else o += c;
			}
			return o;
		}
		std::string Md5(const std::string& s)  // the first eight digits; the same keys as the Python importer gives
		{
			BCRYPT_ALG_HANDLE alg = nullptr;
			UCHAR             d[16]{};
			if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_MD5_ALGORITHM, nullptr, 0) != 0) throw std::runtime_error("no MD5 in this Windows");
			BCRYPT_HASH_HANDLE h = nullptr;
			const bool         ok = BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0 && BCryptHashData(h, reinterpret_cast<PUCHAR>(const_cast<char*>(s.data())), static_cast<ULONG>(s.size()), 0) == 0 && BCryptFinishHash(h, d, sizeof(d), 0) == 0;
			if (h) BCryptDestroyHash(h);
			BCryptCloseAlgorithmProvider(alg, 0);
			if (!ok) throw std::runtime_error("MD5 failed");
			return Fmt("%02x%02x%02x%02x", d[0], d[1], d[2], d[3]);
		}
		struct Fnv
		{
			std::uint64_t h{ 14695981039346656037ull };
			void          Add(const void* p, std::size_t n)
			{
				for (std::size_t i = 0; i < n; ++i) h = (h ^ static_cast<const std::uint8_t*>(p)[i]) * 1099511628211ull;
			}
			void Add(const std::string& s) { Add(s.data(), s.size() + 1); }
		};

		// ---- JSON ------------------------------------------------------------------------------------------------------------------------
		struct Json
		{
			enum class Kind { kNull, kBool, kNumber, kText, kList, kObject } kind{ Kind::kNull };
			bool                                      flag{ false };
			double                                    number{ 0 };
			std::string                               text;
			std::vector<Json>                         list;
			std::vector<std::pair<std::string, Json>> object;
			std::size_t                               from{ 0 }, to{ 0 };  // where it stands in the source

			const Json* Get(const char* a_key) const
			{
				const Json* r = nullptr;
				for (const auto& [k, v] : object) {
					if (k == a_key) r = &v;
				}
				return r;
			}
			bool True() const
			{
				switch (kind) {
				case Kind::kBool:   return flag;
				case Kind::kNumber: return number != 0;
				case Kind::kText:   return !text.empty();
				case Kind::kList:   return !list.empty();
				case Kind::kObject: return !object.empty();
				default:            return false;
				}
			}
			std::string Text() const { return kind == Kind::kText ? text : kind == Kind::kNumber ? Fmt("%.0f", number) : std::string{}; }
		};
		bool        On(const Json& a, const char* a_key) { const auto* j = a.Get(a_key); return j && j->True(); }
		std::string TextOf(const Json& a, const char* a_key) { const auto* j = a.Get(a_key); return j ? j->Text() : std::string{}; }

		class Parser
		{
		public:
			explicit Parser(const std::string& s) : _s(s) {}
			Json All()
			{
				Json j = Value(0);
				Blank();
				if (_i != _s.size()) throw std::runtime_error("json");
				return j;
			}

		private:
			void Blank()
			{
				while (_i < _s.size() && Space(_s[_i])) ++_i;
			}
			char Next()
			{
				if (_i >= _s.size()) throw std::runtime_error("json");
				return _s[_i];
			}
			void Want(char c)
			{
				Blank();
				if (Next() != c) throw std::runtime_error("json");
				++_i;
			}
			bool Literal(const char* a_word)
			{
				const auto n = std::strlen(a_word);
				if (_s.compare(_i, n, a_word) != 0) return false;
				_i += n;
				return true;
			}
			unsigned Hex4()
			{
				if (_i + 4 > _s.size()) throw std::runtime_error("json");
				unsigned   v = 0;
				const auto r = std::from_chars(_s.data() + _i, _s.data() + _i + 4, v, 16);
				if (r.ptr != _s.data() + _i + 4) throw std::runtime_error("json");
				_i += 4;
				return v;
			}
			std::string String()
			{
				Want('"');
				std::string o;
				for (;;) {
					const char c = Next();
					++_i;
					if (c == '"') return o;
					if (static_cast<unsigned char>(c) < 0x20) throw std::runtime_error("json");
					if (c != '\\') {
						o += c;
						continue;
					}
					const char e = Next();
					++_i;
					switch (e) {
					case 'n': o += '\n'; break;
					case 't': o += '\t'; break;
					case 'r': o += '\r'; break;
					case 'b': o += '\b'; break;
					case 'f': o += '\f'; break;
					case '"':
					case '\\':
					case '/': o += e; break;
					case 'u': {
						unsigned u = Hex4();
						if (u >= 0xD800 && u < 0xDC00 && _s.compare(_i, 2, "\\u") == 0) {
							_i += 2;
							u = 0x10000 + ((u - 0xD800) << 10) + (Hex4() - 0xDC00);
						}
						if (u < 0x80) o += static_cast<char>(u);
						else if (u < 0x800) (o += static_cast<char>(0xC0 | u >> 6)) += static_cast<char>(0x80 | (u & 63));
						else if (u < 0x10000) ((o += static_cast<char>(0xE0 | u >> 12)) += static_cast<char>(0x80 | (u >> 6 & 63))) += static_cast<char>(0x80 | (u & 63));
						else (((o += static_cast<char>(0xF0 | (u >> 18 & 7))) += static_cast<char>(0x80 | (u >> 12 & 63))) += static_cast<char>(0x80 | (u >> 6 & 63))) += static_cast<char>(0x80 | (u & 63));
						break;
					}
					default: throw std::runtime_error("json");
					}
				}
			}
			Json Value(int a_depth)
			{
				if (a_depth > 100) throw std::runtime_error("json");
				Blank();
				Json       j;
				const char c = Next();
				j.from = _i;
				if (c == '{' || c == '[') {
					const bool obj = c == '{';
					j.kind = obj ? Json::Kind::kObject : Json::Kind::kList;
					++_i;
					Blank();
					if (Next() == (obj ? '}' : ']')) ++_i;
					else {
						for (;;) {
							if (obj) {
								Blank();
								auto k = String();
								Want(':');
								j.object.emplace_back(std::move(k), Value(a_depth + 1));
							} else {
								j.list.push_back(Value(a_depth + 1));
							}
							Blank();
							const char n = Next();
							++_i;
							if (n == (obj ? '}' : ']')) break;
							if (n != ',') throw std::runtime_error("json");
						}
					}
				} else if (c == '"') {
					j.kind = Json::Kind::kText;
					j.text = String();
				} else if (Literal("true")) {
					j.kind = Json::Kind::kBool;
					j.flag = true;
				} else if (Literal("false")) {
					j.kind = Json::Kind::kBool;
				} else if (!Literal("null")) {
					j.kind = Json::Kind::kNumber;
					const auto r = std::from_chars(_s.data() + _i, _s.data() + _s.size(), j.number);
					if (r.ec != std::errc{}) throw std::runtime_error("json");
					_i = static_cast<std::size_t>(r.ptr - _s.data());
				}
				j.to = _i;
				return j;
			}

			const std::string& _s;
			std::size_t        _i{ 0 };
		};

		// ---- weapons in words -------------------------------------------------------------------------------------------------------------
		int TypeClass(int v)  // weapon type of OAR and DAR -> our weapon class, 0: none of ours
		{
			switch (v) {
			case 0: return 7;
			case 1: return 1;
			case 2: return 3;
			case 3:
			case 4: return 2;
			case 5: return 5;
			case 6:
			case 10: return 6;
			default: return 0;
			}
		}
		int WordClass(const std::string& s)
		{
			static const std::vector<std::pair<std::regex, int>> kWords = [] {
				std::vector<std::pair<std::regex, int>> v;
				for (const auto& [r, w] : std::initializer_list<std::pair<const char*, int>>{ { "dual|\\bdw\\b", 4 }, { "unarmed|fist|brawl|claw|h2h", 7 }, { "greatsword|2hm|two.?hand.?sword", 5 },
						 { "halberd|quarterstaff|spear|pike|battleaxe|warhammer|2hw|hammer", 6 }, { "dagger", 3 }, { "\\baxe\\b|mace", 2 }, { "sword|katana|saber|rapier|scimitar|1hm", 1 } }) {
					v.emplace_back(std::regex(r, std::regex::icase | std::regex::optimize), w);
				}
				return v;
			}();
			for (const auto& [r, w] : kWords) {
				if (std::regex_search(s, r)) return w;
			}
			return 0;
		}

		// ---- the author's conditions --------------------------------------------------------------------------------------------------------
		// Tokens in reverse Polish order for Movesets.cpp. What it cannot check is '?', and such a rule never applies by itself.
		std::string FormOf(const Json* d)
		{
			if (!d || d->kind != Json::Kind::kObject) return {};
			if (const auto* f = d->Get("form")) return FormOf(f);
			const auto *p = d->Get("pluginName"), *i = d->Get("formID");
			if (!p || !i) return {};
			const auto id = i->Text();
			char*      end = nullptr;
			const auto v = std::strtoull(id.c_str(), &end, 16);
			return end == id.c_str() ? std::string{} : Esc(p->Text()) + Fmt("/%X", static_cast<unsigned>(v & 0xFFFFFF));
		}
		std::string OperandOf(const Json* v)
		{
			if (!v) return {};
			if (v->Get("form")) {
				const auto f = FormOf(v);
				return f.empty() ? f : "G" + f;
			}
			if (const auto* g = v->Get("graphVariable")) {
				const auto t = TextOf(*v, "graphVariableType");
				return "V" + Esc(g->Text()) + "/" + (t.empty() ? "F" : t.substr(0, 1));
			}
			const auto type = TextOf(*v, "actorValueType");
			if (const auto* a = v->Get("actorValue"); a && a->kind == Json::Kind::kNumber) {
				const char k = Has(type, "Perc") ? 'p' : Has(type, "Max") ? 'x' : Has(type, "Base") ? 'b' : 'A';
				return Fmt("%c%d", k, static_cast<int>(a->number));
			}
			const auto* n = v->Get("value");
			return n && n->kind == Json::Kind::kNumber ? Fmt("#%g", n->number) : std::string{};
		}
		std::string KeywordOf(const Json* k)
		{
			if (!k) return {};
			const auto id = TextOf(*k, "editorID"), f = FormOf(k);
			return !id.empty() ? "E" + Esc(id) : !f.empty() ? "F" + f : "";
		}
		std::string AnyForm(const Json& c)  // of a condition that names one form, whatever the field is called
		{
			for (const auto& [k, v] : c.object) {
				if (auto f = FormOf(&v); !f.empty()) return f;
			}
			return {};
		}
		std::optional<double> NumberOf(const Json* v)
		{
			const auto* n = v ? v->Get("value") : nullptr;
			return n && n->kind == Json::Kind::kNumber ? std::optional(n->number) : std::nullopt;
		}

		// Conditions without arguments that are flags of an actor. The second column: they do not change from one blow to the next.
		const std::map<std::string, std::pair<const char*, bool>>& Flags()
		{
			static const std::map<std::string, std::pair<const char*, bool>> k{ { "IsChild", { "child", true } }, { "IsPlayerTeammate", { "teammate", true } }, { "IsGuard", { "guard", true } }, { "IsUnique", { "unique", true } },
				{ "IsSummoned", { "summoned", true } }, { "IsGhost", { "ghost", true } }, { "IsInInterior", { "interior", true } }, { "IsOverEncumbered", { "burdened", true } }, { "IsTrespassing", { "trespassing", false } },
				{ "IsRunning", { "running", false } }, { "IsSprinting", { "sprinting", false } }, { "IsInAir", { "air", false } }, { "HasTarget", { "target", false } }, { "IsStaggered", { "staggered", false } } };
			return k;
		}
		// Conditions that name one form
		const std::map<std::string, const char*>& FormConditions()
		{
			static const std::map<std::string, const char*> k{ { "IsActorBase", "B" }, { "HasMagicEffect", "M" }, { "IsRace", "R" }, { "HasPerk", "P" }, { "HasSpell", "S" }, { "IsEquipped", "Q" }, { "IsWorn", "O" }, { "IsInFaction", "f" }, { "IsClass", "c" },
				{ "IsCombatStyle", "s" }, { "IsVoiceType", "v" }, { "IsInLocation", "L" }, { "IsWorldSpace", "u" }, { "IsForm", "i" }, { "IsEquippedPower", "y" }, { "IsEquippedShout", "y" } };
			return k;
		}
		const std::map<std::string, const char*>& KeywordConditions()
		{
			static const std::map<std::string, const char*> k{ { "IsEquippedHasKeyword", "K" }, { "IsWornHasKeyword", "W" }, { "HasKeyword", "k" }, { "HasMagicEffectWithKeyword", "e" }, { "LocationHasKeyword", "l" } };
			return k;
		}
		// Conditions that compare something with a number: the name of what is measured, for Movesets::Ask
		const std::map<std::string, const char*>& Measures()
		{
			static const std::map<std::string, const char*> k{ { "Level", "NLevel" }, { "Scale", "NScale" }, { "Height", "NHeight" }, { "Weight", "NWeight" }, { "CurrentTargetDistance", "NTargetDistance" }, { "CurrentTargetRelationship", "NRelationship" },
				{ "CurrentMovementSpeed", "NSpeed" }, { "CurrentGameTime", "NTime" }, { "EquippedObjectWeight", "NHeld" }, { "FactionRank", "NRank" }, { "InventoryCount", "NCount" }, { "FallDistance", "#0" }, { "SubmergeLevel", "#0" } };
			return k;
		}

		using Presets = std::map<std::string, const Json*>;

		// a_exact: for a single swing, where the moment is known. The movesets are made without it. a_other: about somebody else, the target for example
		Texts OarRule(const Json& c, const Presets& a_presets, int a_depth = 0, bool a_exact = false, bool a_other = false)
		{
			if (On(c, "disabled") || a_depth > 30) return {};
			auto  n = TextOf(c, "condition");
			auto  h = std::string(On(c, "Left hand") ? "L" : "R");
			Texts out{ "?" };
			for (const auto& [name, hand] : { std::pair("IsEquippedRight", "R"), std::pair("IsEquippedLeft", "L") }) {  // DAR's names
				if (!n.starts_with(name)) continue;
				if (!c.Get("Left hand")) h = hand;
				n = "IsEquipped" + n.substr(std::strlen(name));
			}
			static const std::map<std::string, const char*> kOps{ { "==", "eq" }, { "!=", "ne" }, { ">", "gt" }, { ">=", "ge" }, { "<", "lt" }, { "<=", "le" } };
			const auto compare = [&](const std::string& a, const std::string& b) {
				const auto how = TextOf(c, "Comparison");
				const auto o = kOps.find(how.empty() ? "==" : how);
				if (!a.empty() && !b.empty() && o != kOps.end()) out = { std::string("X~") + o->second + "~" + a + "~" + b };
			};
			const Json* group = nullptr;
			const bool  scope = a_exact && (n == "TARGET" || n == "PLAYER" || n == "MOUNT");
			if (n == "AND" || n == "OR" || n == "XOR" || scope) group = c.Get("Conditions");
			else if (n == "PRESET") {
				if (const auto it = a_presets.find(Lower(TextOf(c, "Preset"))); it != a_presets.end()) group = it->second;
			}
			if (group) {
				out.clear();
				int k = 0;
				if (scope) out.push_back(std::string("[") + n[0]);
				for (const auto& x : group->list) {
					const auto p = OarRule(x, a_presets, a_depth + 1, a_exact, a_other || scope);
					k += !p.empty();
					out.insert(out.end(), p.begin(), p.end());
				}
				out.push_back((n == "OR" ? "|" : n == "XOR" ? "^" : "&") + std::to_string(k));
				if (scope) out.push_back("]");
			} else if (n == "IsEquippedType") {
				const auto* t = c.Get("Type");
				if (const auto* v = t ? t->Get("value") : nullptr; v && v->kind == Json::Kind::kNumber) out = { Fmt("T%s~%d", h.c_str(), static_cast<int>(v->number)) };
			} else if (const auto kw = KeywordConditions().find(n); kw != KeywordConditions().end()) {
				if (const auto a = KeywordOf(c.Get("Keyword")); !a.empty() && (a_exact || n != "HasMagicEffectWithKeyword")) out = { kw->second + (n == "IsEquippedHasKeyword" ? h : std::string{}) + "~" + a };
			} else if (n == "IsWornInSlotHasKeyword") {
				const auto a = KeywordOf(c.Get("Keyword"));
				if (const auto s = NumberOf(c.Get("Slot")); s && !a.empty()) out = { Fmt("w~%d~", static_cast<int>(*s)) + a };
			} else if (n == "CompareValues") {
				const auto *a = c.Get("Value A"), *b = c.Get("Value B");
				const auto  x = OperandOf(a), y = OperandOf(b);
				const bool  share = (!x.empty() && std::strchr("pxb", x[0])) || (!y.empty() && std::strchr("pxb", y[0]));
				if (a_exact || !share) compare(x, y);
				else if (x[0] == 'p' && TextOf(c, "Comparison")[0] == '<') out = { "?v" };  // running out of something
			} else if (n == "IsWeaponDrawn") {
				out = { a_other ? "H~drawn" : "1" };
			} else if (n == "IsBlocking") {
				out = { a_other ? "H~blocking" : "0b" };
			} else if (n == "IsSneaking" || n == "IsSwimming" || n == "IsOnMount") {
				out = { !a_exact ? "0" : n == "IsSneaking" ? "H~sneaking" : n == "IsSwimming" ? "H~swimming" : "H~mounted" };
			} else if (const auto flag = Flags().find(n); flag != Flags().end()) {
				if (a_exact || flag->second.second) out = { std::string("H~") + flag->second.first };
			} else if (const auto what = Measures().find(n); what != Measures().end()) {
				auto a = std::string(what->second);
				if (n == "FactionRank" || n == "InventoryCount") {
					const auto f = AnyForm(c);
					a = f.empty() ? f : a + "/" + f;
				} else if (n == "EquippedObjectWeight") a += "/" + h;
				if (a_exact || n == "Level" || n == "Scale" || n == "Height" || n == "Weight") compare(a, OperandOf(c.Get("Numeric value")));
			} else if (n == "AttackState" || n == "LifeState" || n == "SitSleepState") {
				const auto v = NumberOf(c.Get(n == "AttackState" ? "Attack state" : n == "LifeState" ? "Life state" : "Sit/Sleep state"));
				if (a_exact && v) compare("N" + n, Fmt("#%g", *v));
			} else if (n == "IsCombatState") {
				if (const auto v = NumberOf(c.Get("Combat state")); a_exact && v && *v < 2) {
					out = { a_other ? "H~combat" : "?c" };
					if (*v == 0) out.push_back("!");
				}
			} else if (n == "Random") {
				out = { "?r" };
				const auto* old = c.Get("Random value");  // {min, max} until OAR 2.3
				const auto  num = [&](const char* a_key) {
					if (const auto v = NumberOf(c.Get(a_key))) return v;
					const auto* o = old ? old->Get(a_key[1] == 'i' ? "min" : a_key[1] == 'a' ? "max" : "") : nullptr;
					return o && o->kind == Json::Kind::kNumber ? std::optional(o->number) : std::nullopt;
				};
				if (const auto lo = num("Minimum random value"), hi = num("Maximum random value"), at = num("Numeric value"); a_exact && lo && hi && at && *hi > *lo) {
					const auto   how = TextOf(c, "Comparison");
					const double p = std::clamp((*at - *lo) / (*hi - *lo), 0.0, 1.0);
					if (how[0] == '<') out = { Fmt("D~%g", p) };
					else if (how[0] == '>') out = { Fmt("D~%g", 1.0 - p) };
				}
			} else if (n == "IsMovementDirection" && a_exact) {
				const auto d = NumberOf(c.Get("Direction")), v = d ? d : NumberOf(c.Get("Numeric value"));
				if (v) out = { a_other ? Fmt("X~eq~NMoving~#%g", *v) : Fmt("m~%d", static_cast<int>(*v)) };
			} else if (n == "IsInCombat") {
				out = { a_other ? "H~combat" : "?c" };
			} else if (n == "IsAttacking") {
				out = { a_other ? "H~attacking" : "?a" };
			} else if (n == "CastingSpell") {
				const auto from = NumberOf(c.Get("Casting source"));
				out = { !a_exact ? "?s" : from ? Fmt("H~casting~%d", static_cast<int>(*from)) : "H~casting" };
			} else if (n == "IsFemale") {
				out = { "F" };
			} else if (const auto it = FormConditions().find(n); it != FormConditions().end()) {
				if (const auto f = AnyForm(c); !f.empty()) out = { it->second + (n == "IsEquipped" ? h : std::string{}) + "~" + f };
			}
			if (On(c, "negated")) out.push_back("!");
			return out;
		}

		// DAR: lines joined by OR belong together, AND closes a group
		Texts DarRule(const std::string& s, bool a_exact = false)
		{
			std::vector<Texts> groups, cur;
			const auto         close = [&] {
				Texts g;
				for (const auto& c : cur) g.insert(g.end(), c.begin(), c.end());
				g.push_back("|" + std::to_string(cur.size()));
				groups.push_back(std::move(g));
				cur.clear();
			};
			const auto word = [&](std::size_t i) {
				while (i < s.size() && WordChar(s[i])) ++i;
				return i;
			};
			const auto blank = [&](std::size_t i) {
				while (i < s.size() && Space(s[i])) ++i;
				return i;
			};
			for (std::size_t i = 0; i < s.size();) {
				if (!WordChar(s[i])) {
					++i;
					continue;
				}
				std::size_t a = i, b = word(a);
				bool        no = false;
				if (s.compare(a, b - a, "NOT") == 0 && blank(b) > b && word(blank(b)) > blank(b) && s.compare(blank(word(blank(b))), 1, "(") == 0) {
					no = true;
					a = blank(b);
					b = word(a);
				}
				const auto open = blank(b), shut = open < s.size() && s[open] == '(' ? s.find(')', open) : std::string::npos;
				if (shut == std::string::npos) {
					i = b;
					continue;
				}
				const auto  n = s.substr(a, b - a), arg = s.substr(open + 1, shut - open - 1), only = Strip(arg);
				std::string form, t = "?";
				if (const auto q1 = blank(open + 1); q1 < shut && s[q1] == '"') {  // "Plugin.esp" | 0x123
					const auto q2 = s.find('"', q1 + 1);
					auto       p = q2 < shut ? blank(q2 + 1) : shut;
					if (p < shut && s[p] == '|' && q2 > q1 + 1) {
						p = blank(p + 1);
						if (p + 2 < shut && s[p] == '0' && (s[p + 1] == 'x' || s[p + 1] == 'X') && std::isxdigit(static_cast<unsigned char>(s[p + 2]))) {
							form = Esc(s.substr(q1 + 1, q2 - q1 - 1)) + Fmt("/%X", static_cast<unsigned>(std::strtoull(s.c_str() + p + 2, nullptr, 16) & 0xFFFFFF));
						}
					}
				}
				const auto comma = arg.rfind(',');
				const auto last = Strip(comma == std::string::npos ? arg : arg.substr(comma + 1));  // the number at the end
				const bool number = !last.empty() && last.find_first_not_of("0123456789.-") == std::string::npos;
				const auto how = [&](const char* a_name) -> const char* { return n == std::string(a_name) + "EqualTo" ? "eq" : n == std::string(a_name) + "LessThan" ? "lt" : nullptr; };
				if ((n == "IsEquippedRightType" || n == "IsEquippedLeftType") && Digits(only)) t = Fmt("T%s~%d", Has(n, "Left") ? "L" : "R", std::atoi(only.c_str()));
				else if (!form.empty()) {
					static const std::map<std::string, const char*> kForms{ { "IsWornHasKeyword", "W~F" }, { "HasKeyword", "k~F" }, { "HasMagicEffectWithKeyword", "e~F" }, { "IsEquippedRight", "QR~" }, { "IsEquippedLeft", "QL~" }, { "IsEquippedRightHasKeyword", "KR~F" }, { "IsEquippedLeftHasKeyword", "KL~F" } };
					if (const auto it = kForms.find(n); it != kForms.end()) t = it->second + form;
					else if (const auto f = FormConditions().find(n); f != FormConditions().end() && n != "IsEquipped") t = std::string(f->second) + "~" + form;
					else if (const auto* o = how("Value"); o && number) t = std::string("X~") + o + "~G" + form + "~#" + last;
					else if (const auto* r = how("FactionRank"); r && number && a_exact) t = std::string("X~") + r + "~NRank/" + form + "~#" + last;
				} else if (const auto* l = how("IsLevel"); l && number) t = std::string("X~") + l + "~NLevel~#" + last;
				else if (a_exact && n.starts_with("IsActorValue") && number && comma != std::string::npos && Digits(Strip(arg.substr(0, comma)))) {
					for (const auto& [name, k] : { std::pair("IsActorValuePercentage", 'p'), std::pair("IsActorValueBase", 'b'), std::pair("IsActorValueMax", 'x'), std::pair("IsActorValue", 'A') }) {
						if (const auto* o = how(name)) t = std::string("X~") + o + "~" + k + Strip(arg.substr(0, comma)) + "~#" + last;
					}
				} else if (n == "IsMovementDirection" && a_exact && Digits(only)) t = "m~" + only;
				else if (n == "IsSprinting" || n == "IsInAir" || n == "IsSneaking") t = !a_exact ? "0" : n == "IsSprinting" ? "H~sprinting" : n == "IsInAir" ? "H~air" : "H~sneaking";
				else if (const auto flag = Flags().find(n); flag != Flags().end() && (a_exact || flag->second.second)) t = std::string("H~") + flag->second.first;
				else if (n == "IsFemale") t = "F";
				else if (n == "IsWeaponDrawn") t = "1";
				else if (n == "IsBlocking") t = "0b";
				else if (n == "IsInCombat") t = "?c";
				else if (n == "IsAttacking") t = "?a";
				else if (n == "Random" && !only.empty() && only.find_first_not_of("0123456789.") == std::string::npos) {
					const double v = std::atof(only.c_str());
					t = v >= 1 ? "1" : Fmt("D~%g", v);
				}
				cur.push_back(no ? Texts{ t, "!" } : Texts{ t });
				const auto join = blank(shut + 1);
				i = shut + 1;
				if (s.compare(join, 2, "OR") == 0) i = join + 2;
				else {
					if (s.compare(join, 3, "AND") == 0) i = join + 3;
					close();
				}
			}
			if (!cur.empty()) close();
			Texts out;
			for (const auto& g : groups) out.insert(out.end(), g.begin(), g.end());
			out.push_back("&" + std::to_string(groups.size()));
			return out;
		}

		struct Conditions
		{
			std::vector<std::pair<int, int>> right;  // weapon classes asked for, how often; in the order they were found
			std::set<int>                    raw;    // the weapon types themselves
			bool                             left{ false }, shield{ false }, plain{ true };
			Texts                            rule{ "&0" }, live, files;
			Texts                            exact{ "&0" };  // the same for a single swing
			bool                             off{ false };   // turned off in Open Animation Replacer
			std::int64_t                     prio{ 0 };
			std::string                      side, role;

			void Ask(int w, int n)
			{
				for (auto& [k, v] : right) {
					if (k == w) {
						v += n;
						return;
					}
				}
				right.emplace_back(w, n);
			}
			int Most() const
			{
				int w = 0, n = 0;
				for (const auto& [k, v] : right) {
					if (v > n) {
						w = k;
						n = v;
					}
				}
				return w;
			}
		};

		std::string ReadText(const fs::path& a_file)
		{
			const auto  b = ReadBytes(a_file);
			std::string s(b.begin(), b.end());
			return s.starts_with("\xEF\xBB\xBF") ? s.substr(3) : s;
		}
		std::unique_ptr<Json> ReadJson(const fs::path& a_file, std::string* a_source = nullptr)
		{
			try {
				auto text = ReadText(a_file);
				if (text.empty()) return nullptr;
				auto j = std::make_unique<Json>(Parser(text).All());
				if (a_source) *a_source = std::move(text);
				return j->kind == Json::Kind::kObject ? std::move(j) : nullptr;
			} catch (const std::exception&) {
				return nullptr;
			}
		}

		constexpr const char* kConditionFiles[3] = { "user.json", "config.json", "_conditions.txt" };

		Conditions ReadConditions(const fs::path& d, const std::string& leaf)
		{
			Conditions      r;
			std::string     text = leaf;
			std::error_code ec;
			if (const auto number = Leaf(leaf); Digits(number)) r.prio = std::strtoll(number.c_str(), nullptr, 10);
			for (const char* n : kConditionFiles) {
				if (fs::exists(d / n, ec)) r.files.push_back(n);
			}
			for (const auto& n : r.files) {
				if (n.ends_with("txt")) {
					const auto raw = ReadText(d / n);
					r.rule = DarRule(raw);
					r.exact = DarRule(raw, true);
					text += raw;
					break;
				}
				std::string source;
				const auto  tree = ReadJson(d / n, &source);
				if (!tree) continue;
				if (const auto* p = tree->Get("priority"); p && p->kind == Json::Kind::kNumber) r.prio = static_cast<std::int64_t>(p->number);
				r.off = On(*tree, "disabled");
				const auto* list = tree->Get("conditions");
				if (!list || list->list.empty()) continue;
				Presets                            presets;
				std::vector<std::unique_ptr<Json>> keep;
				for (const auto& up : { d, d.parent_path() }) {
					for (const char* f : { "user.json", "config.json" }) {
						auto j = ReadJson(up / f);
						if (!j) continue;
						if (const auto* ps = j->Get("conditionPresets")) {
							for (const auto& p : ps->list) {
								if (const auto* c = p.Get("conditions")) presets[Lower(TextOf(p, "name"))] = c;
							}
						}
						keep.push_back(std::move(j));
					}
				}
				r.rule.clear();
				r.exact.clear();
				int k = 0;
				for (const auto& c : list->list) {
					const auto p = OarRule(c, presets);
					k += !p.empty();
					r.rule.insert(r.rule.end(), p.begin(), p.end());
					const auto e = OarRule(c, presets, 0, true);
					r.exact.insert(r.exact.end(), e.begin(), e.end());
				}
				r.rule.push_back("&" + std::to_string(k));
				r.exact.push_back(r.rule.back());
				text += source.substr(list->from, list->to - list->from);
				break;
			}
			// Open Animation Replacer passes over a numbered folder without this file. Some authors rename it to put a folder aside. Only its attacks are left out:
			// a dodge mod may come without the file and is meant to be used.
			if (Lower(Utf8(d.parent_path().filename())) == "_customconditions" && std::ranges::find(r.files, "_conditions.txt") == r.files.end()) {
				r.off = true;
			}
			for (auto& t : r.exact) {  // somebody with a weapon in hand is just starting an attack
				if (t == "?a" || t == "?c") t = "1";
				else if (t == "?s") t = "H~casting";
				else if (t == "0b") t = "H~blocking";
			}
			const auto& T = r.rule;
			for (std::size_t i = 0; i < T.size(); ++i) {
				const auto& t = T[i];
				const bool  no = i + 1 < T.size() && T[i + 1] == "!";
				if (t[0] == 'T' && !no) {
					const int v = std::atoi(t.c_str() + 3);
					if (t[1] == 'L') {
						r.left |= v >= 1 && v <= 4;
						r.shield |= v == 11;
					} else if (const int w = TypeClass(v)) {
						r.Ask(w, 3);  // more than a name: a katana that has to be a greatsword is a greatsword
						r.raw.insert(v);
					}
				} else if (t[0] == 'K' && !no && Has(t, "~E")) {
					const auto k = Lower(t.substr(t.find("~E") + 2));
					const int  w = Has(k, "qtrstaff") ? 6 : Has(k, "waraxe") ? 2 : WordClass(Replace(Replace(k, "weaptype", " "), "weap", " "));
					r.plain = false;
					if (w && w != 4) {
						if (t[1] == 'L') r.left = true;
						else r.Ask(w, 2);
					}
				} else if (t[0] == 'K' || t[0] == 'Q') {
					r.plain = r.plain && no;
				}
				if (t[0] == 'X' && !no && Has(t, "DirecionalCycleMoveset")) {
					for (const auto& x : Split(t, "~")) {
						if (!x.starts_with("#")) continue;
						if (x == "#3") r.side = "R";
						else if (x == "#5") r.side = "B";
						else if (x == "#7") r.side = "L";
						break;
					}
				}
				if (std::strchr("MPSOXD?", t[0])) r.live.push_back(t);
			}
			const auto low = Lower(text), end = Lower(leaf);
			const auto starts = [&](const char* w) {  // the word, not the end of a longer one
				for (std::size_t i = 0; (i = low.find(w, i)) != std::string::npos; ++i) {
					if (i == 0 || !WordChar(low[i - 1])) return true;
				}
				return false;
			};
			if ((HasAny(low, { "guardcounter", "parry", "riposte", "isparrying" }) || starts("counter")) && !Has(end, "blockslide")) r.role = "counter";
			else if (HasAny(low, { "dodge", "dodging", "odaa_pending" })) r.role = "dodge";
			if (r.side.empty()) r.side = Has(end, "left") ? "L" : Has(end, "right") ? "R" : Has(end, "back") ? "B" : "";
			return r;
		}

		// ---- what is there -----------------------------------------------------------------------------------------------------------------
		struct Pack;
		struct AttackFile
		{
			std::string   kind, n;  // attack 3, powerattack l, sprintattack ...
			fs::path      path;
			std::string   name;
			std::uint64_t hash{ 0 };
			int           order() const { return Digits(n) ? std::atoi(n.c_str()) : 99; }
		};
		struct Folder
		{
			std::string             mod, rel, group, leaf;
			fs::path                dir;
			Texts                   files, words;  // files: lower case
			std::vector<AttackFile> A;
			Texts                   bash;  // BS=file: out of a raised guard
			std::string             bashFile;
			const Conditions*       cond{ nullptr };
			bool                    unknown{ false };  // nobody can tell which mod it is
		};
		enum class Kind { kDodge, kBlock, kReact };
		struct BodyFile
		{
			std::string       mod, rel, name, dir, file;
			fs::path          path;
			Kind              kind{ Kind::kDodge };
			std::uint64_t     hash{ 0 };
			const Conditions* cond{ nullptr };
		};
		struct Raw  // one folder on disk
		{
			std::string mod, rel;
			fs::path    dir;
			struct File { std::string name; std::uint64_t size; std::int64_t time; };
			std::vector<File> files;
		};

		// bfco_attack3.hkx, mco_powerattackl.hkx, bfco_sprintattackpower.hkx ... -> (kind, number)
		bool IsAttack(const std::string& a_lower, std::string& a_kind, std::string& a_n)
		{
			if (!a_lower.ends_with(".hkx")) return false;
			const auto s = a_lower.starts_with("bfco_") ? a_lower.substr(5, a_lower.size() - 9) : a_lower.starts_with("mco_") ? a_lower.substr(4, a_lower.size() - 8) : std::string{};
			for (const char* k : { "attack", "powerattack", "sprintattackpower", "sprintpowerattack", "sprintattack", "jumpattackpower", "jumppowerattack", "jumpattack" }) {
				if (!s.starts_with(k)) continue;
				const auto n = s.substr(std::strlen(k));
				if (n.empty() || Digits(n) || n == "a" || n == "b" || n == "l" || n == "r") {
					a_kind = k;
					a_n = n;
					return true;
				}
			}
			return false;
		}
		// What is not a part of the string itself. Blows out of a raised guard, with the shield, the hilt or the foot: BS shield, B1 one hand, B2 greatsword, B3 axe or hammer, B4 two weapons, B5 fists,
		// B0 whatever is in hand. Skyrim's own names count as well, that is what many packs replace.
		std::string BashOf(const std::string& a_lower)
		{
			static const std::map<std::string, const char*> k{ { "shd_blockbash", "BS" }, { "bfco_shdbash", "BS" }, { "1hm_blockbash", "B1" }, { "2hm_blockbash", "B2" }, { "2hw_blockbash", "B3" }, { "dw_blockbash", "B4" }, { "dw1hm1hmblockbash", "B4" },
				{ "h2h_blockbash", "B5" }, { "bfco_blockbash", "B0" }, { "mco_blockbash", "B0" } };
			if (!a_lower.ends_with(".hkx")) return {};
			const auto name = a_lower.substr(0, a_lower.size() - 4);
			// The two other parts of a charged attack: H2 the loop while the button is held, O2 what follows when it is let go
			for (const auto& [part, to] : { std::pair("mco_powerattackloop", 'H'), std::pair("bfco_powerattackloop", 'H'), std::pair("mco_powerattackoutro", 'O'), std::pair("bfco_powerattackoutro", 'O') }) {
				if (!name.starts_with(part)) continue;
				const auto n = name.substr(std::strlen(part));
				return n.empty() ? std::string{ to, '1' } : Digits(n) ? to + n : std::string{};
			}
			// BFCO's own charged attacks: C1 to C3 is what follows, by how long the button was held
			if (constexpr std::string_view c = "bfco_powerattack_charge"; name.starts_with(c)) return Digits(name.substr(c.size())) ? "C" + name.substr(c.size()) : std::string{};
			// W1 to W3 the special attacks, the first there is counts. D1, E1 light and heavy out of a dodge. J1, K1 light and heavy out of a jump.
			static const std::map<std::string, const char*> own{ { "powerattackcomb", "W1" }, { "weaponart", "W1" }, { "specialattackpower", "W2" }, { "specialattack", "W3" }, { "dodge_attack1", "D1" }, { "dodge_attack", "D1" },
				{ "dodge_powerattack1", "E1" }, { "dodge_powerattack", "E1" }, { "jumpattack", "J1" }, { "jumpattackpower", "K1" }, { "jumppowerattack", "K1" } };
			if (const auto s = name.starts_with("bfco_") ? name.substr(5) : name.starts_with("mco_") ? name.substr(4) : std::string{}; !s.empty()) {
				if (const auto o = own.find(s); o != own.end()) return o->second;
			}
			const auto it = k.find(name);
			return it == k.end() ? std::string{} : it->second;
		}
		bool SkipAttacks(const std::string& a_rel) { return HasAny(a_rel, { "unused", "debug", "\\del\\", "horse", "swim", "1st" }) || a_rel.ends_with("\\del"); }
		bool SkipBody(const std::string& s) { return HasAny(s, { "unused", "debug", "backup", "horse", "swim", "1st", "paired", "bedroll", "sweetroll", "\\del\\" }) || s.ends_with("\\del"); }

		std::optional<Kind> KindOf(const std::string& n)
		{
			const auto any = [&](std::initializer_list<const char*> a) { return std::ranges::any_of(a, [&](const char* x) { return n.starts_with(x); }); };
			if (n.starts_with("mco_dodge") && Has(n, "attack")) return std::nullopt;  // an attack out of a dodge, not a dodge
			if (any({ "mco_dodge", "bf_stepdodge", "bf_rolldodge", "stepdodge", "sidestep_", "longroll", "roll", "dodge", "sneakrun_forwardroll" })) return Kind::kDodge;
			if (any({ "maxsu_weaponblockhit", "maxsu_shieldblockhit", "shd_blockhit", "1hm_blockhit", "2hm_blockhit", "2hw_blockhit", "dw_blockhit" })) return Kind::kBlock;
			if (any({ "maxsu_weaponguardbreak", "maxsu_shieldguardbreak", "shd_blocktimed", "1hm_blocktimed", "2hm_blocktimed", "2hw_blocktimed", "dw_blocktimed", "1hm_recoiltimed", "2hm_recoiltimed", "2hw_recoiltimed", "dw_recoiltimed" })) return Kind::kBlock;
			if (any({ "msl_staggerbackward", "msl_staggerforward" })) return Kind::kReact;
			for (const char* p : { "1hm", "2hm", "2hw", "h2h", "dw", "mt" }) {
				if (!n.starts_with(p)) continue;
				auto r = n.substr(std::strlen(p));
				if (r.starts_with("_")) r.erase(0, 1);
				if (r.starts_with("staggerback") || r.starts_with("staggerforward")) return Kind::kReact;
			}
			return std::nullopt;
		}

		std::string DirectionOf(const std::string& a_text)  // 'mco_dodge-lf-1', 'stepdodgebackleft' -> f b l r lf rf lb rb, n: on the spot
		{
			static const std::regex kNumbered("dodge-([a-z]{1,2})-[0-9]", std::regex::optimize);
			const auto              t = Lower(a_text);
			std::smatch             m;
			if (std::regex_search(t, m, kNumbered)) return m[1];
			if (Has(t, "inplace")) return "n";
			return std::string(Has(t, "left") ? "l" : Has(t, "right") ? "r" : "") + (Has(t, "forward") ? "f" : Has(t, "back") ? "b" : "");
		}

		// The folder that holds the conditions
		std::string Home(std::string rel)
		{
			for (;;) {
				const auto at = rel.rfind('\\');
				if (at == std::string::npos) return rel;
				const auto l = Lower(rel.substr(at + 1));
				if (l != "modernstaggerlock" && l != "maxsublockoverhaul" && l != "tkdodge" && !(l.starts_with("_variants_") && l.size() > 10)) return rel;
				rel.resize(at);
			}
		}

		void Walk(const fs::path& a_dir, const std::string& a_mod, const std::string& a_rel, std::vector<Raw>& out, int a_depth, const std::atomic<bool>& a_stop)
		{
			if (a_stop) throw std::runtime_error("stopped");
			Raw                                              r{ a_mod, a_rel, a_dir, {} };
			std::vector<std::pair<std::string, std::string>> dirs;
			std::error_code                                  ec;
			for (fs::directory_iterator it(a_dir, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
				std::error_code e2;
				const auto      name = Utf8(it->path().filename());
				if (it->is_directory(e2)) {
					dirs.emplace_back(Lower(name), name);
					continue;
				}
				const auto low = Lower(name);
				if (!low.ends_with(".hkx") && low != "user.json" && low != "config.json" && low != "_conditions.txt") continue;
				const auto size = it->file_size(e2);
				const auto time = it->last_write_time(e2).time_since_epoch().count();
				r.files.push_back({ name, static_cast<std::uint64_t>(size), static_cast<std::int64_t>(time) });
			}
			std::ranges::stable_sort(r.files, {}, [](const Raw::File& f) { return Lower(f.name); });
			if (!r.files.empty()) out.push_back(std::move(r));
			std::ranges::sort(dirs);
			if (a_depth > 24) return;
			for (const auto& [low, name] : dirs) Walk(a_dir / Path(name), a_mod, a_rel.empty() ? name : a_rel + "\\" + name, out, a_depth + 1, a_stop);
		}

		// 'MCO I BFCO I SCAR WoLong Sword' -> 'WoLong Sword', 'BFCO - Attack Behavior Framework 3.100.11' -> 'Attack Behavior Framework'
		std::string Tidy(const std::string& a_mod)
		{
			static const std::regex kJunk("[-+&]|i|and|new|moveset|v?[0-9]+(\\.[0-9]+)*|((bfco|mco|scar)[+]?)+", std::regex::icase | std::regex::optimize);
			const auto              junk = [](const std::string& w) { return w.size() < 40 && std::regex_match(w, kJunk); };
			auto                    t = Split(Replace(a_mod, "_", " "), " \t", false);
			while (t.size() > 1 && junk(t.back())) t.pop_back();
			while (t.size() > 1 && junk(t.front())) t.erase(t.begin());
			return Join(t, " ");
		}

		// ---- movesets ----------------------------------------------------------------------------------------------------------------------
		struct Set
		{
			const Folder*              base{ nullptr };
			std::vector<const Folder*> kin;
			int                        w{ 1 };
			bool                       main{ true };
			std::string                name;
		};
		using Pool = std::map<std::pair<std::string, int>, std::vector<const Folder*>>;  // packs that hold nothing but counters or dodge attacks

		bool Special(const std::string& a_leaf) { return HasAny(Lower(a_leaf), { "left", "right", "back", "forward", "parry", "counter", "follow", "dodge", "slide", "kick", "bash" }); }
		int  Same(const Folder& a, const Folder& b)
		{
			int i = 0;
			while (i < static_cast<int>(std::min(a.words.size(), b.words.size())) && a.words[i] == b.words[i]) ++i;
			return i;
		}

		// A folder with at least two light cuts is a moveset; folders with only special versions belong to it
		void Gather(const std::deque<Folder>& a_all, std::vector<Set>& sets, Pool& pool)
		{
			static const std::regex                                         kNormal("[- ]*(normal|base)$", std::regex::icase), kHouse("^fh[- ]+", std::regex::icase), kGaps("[-_ ]+"), kPlain("normal|base", std::regex::icase);
			std::vector<std::pair<std::string, std::vector<const Folder*>>> packs;
			for (const auto& f : a_all) {
				if (packs.empty() || packs.back().first != f.mod) packs.emplace_back(f.mod, std::vector<const Folder*>{});
				packs.back().second.push_back(&f);
			}
			for (const auto& [mod, F] : packs) {
				std::vector<const Folder*> all, base;
				for (const auto* f : F) {
					std::set<std::string> lights;
					for (const auto& a : f->A) {
						if (a.kind == "attack") lights.insert(a.n);
					}
					if (lights.size() >= 2 && !Special(f->leaf) && f->cond->role.empty() && f->cond->side.empty()) all.push_back(f);
				}
				for (const auto* f : all) {
					// 'FH-Orochi-Layer' beside 'FH-Orochi-Normal': the fuller one is the moveset, the other a variation of it
					const bool lesser = !f->group.empty() && !f->words.empty() && std::ranges::any_of(all, [&](const Folder* g) {
						return g != f && g->group == f->group && !g->words.empty() && Same(*f, *g) >= std::max(2, static_cast<int>(f->words.size()) - 1) && f->words.back() != g->words.back() && g->A.size() > f->A.size();
					});
					// One OAR folder per hero, with 'Base', 'Layer', 'Left' in it: 'Base' is the moveset, all others for the same weapon are variations of it
					const bool aside = !f->group.empty() && !std::regex_match(f->leaf, kPlain) && std::ranges::any_of(all, [&](const Folder* g) {
						return g->group == f->group && std::regex_match(g->leaf, kPlain) && g->cond->raw == f->cond->raw && g->cond->left == f->cond->left && g->cond->shield == f->cond->shield;
					});
					if (!lesser && !aside) base.push_back(f);
				}
				if (base.empty()) {
					for (const auto* f : F) {
						int w = Has(Lower(f->leaf), "dual") ? 4 : f->cond->Most();
						if (!w) w = WordClass(Replace(f->leaf, "_", " "));
						if (!f->cond->role.empty() && w) pool[{ f->cond->role, w }].push_back(f);
					}
					continue;
				}
				const auto isBase = [&](const Folder* g) { return std::ranges::find(base, g) != base.end(); };
				for (const auto* f : base) {
					const auto& c = *f->cond;
					int         w = c.Most();
					if (c.left && w >= 1 && w <= 3 && !HasAny(Lower(f->rel), { "shield", "shd" })) w = 4;
					if (!w) w = WordClass(Replace(f->group + " " + f->leaf, "_", " "));
					if (!w) {  // the stance that comes with it, then the name of the pack
						Conditions st;
						for (const auto& x : f->files) {
							for (const auto& [p, k] : std::initializer_list<std::pair<const char*, int>>{ { "1hm_", 1 }, { "2hm_", 5 }, { "2hw_", 6 }, { "h2h_", 7 }, { "dw_", 99 } }) {
								if (x.starts_with(p)) st.Ask(k, 1);
							}
						}
						w = st.Most() == 99 ? 0 : st.Most();
					}
					if (const int named = f->unknown ? 0 : WordClass(mod); named && c.right.empty()) w = named;
					const bool several = std::ranges::count_if(base, [&](const Folder* b) { return b->group == f->group; }) > 1;
					std::vector<const Folder*> kin;
					if (f->group.empty()) {  // DAR: numbered folders, the ones after a moveset belong to it
						const auto   num = [](const Folder* g) { return Digits(g->leaf) ? std::strtoll(g->leaf.c_str(), nullptr, 10) : -1ll; };
						std::int64_t stop = 1'000'000'000'000;
						for (const auto* b : base) {
							if (num(b) > num(f)) stop = std::min<std::int64_t>(stop, num(b));
						}
						for (const auto* g : F) {
							if (!isBase(g) && num(f) < num(g) && num(g) < stop) kin.push_back(g);
						}
					} else if (several) {  // many weapons in one OAR folder: what shares the most words with this one
						for (const auto* g : F) {
							if (isBase(g) || g->group != f->group) continue;
							int best = 0;
							for (const auto* b : base) best = std::max(best, Same(*g, *b));
							const int s = Same(*g, *f), n = static_cast<int>(f->words.size());
							if (s >= 2 && s == best && (s == n - 1 || n <= 2)) kin.push_back(g);
						}
					} else {
						for (const auto* g : F) {
							if (g != f && g->group == f->group) kin.push_back(g);
						}
					}
					auto label = f->group.empty() ? std::string{} : several ? std::regex_replace(f->leaf, kNormal, "") : f->group;
					label = Strip(std::regex_replace(std::regex_replace(label, kHouse, ""), kGaps, " "));
					auto name = f->unknown && f->group.empty() ? (f->leaf.empty() ? std::string("Loose files") : "Folder " + f->leaf) : Tidy(mod);
					if (const auto own = Strip(std::regex_replace(name, kGaps, " ")); label.size() > own.size() + 1 && Lower(label).starts_with(Lower(own) + " ")) label = Strip(label.substr(own.size()));
					if (!label.empty() && !Has(Lower(name), Lower(label).c_str())) name += ": " + label;
					if (!w) w = 1;
					std::set<int> types;
					for (int v : c.raw) types.insert(TypeClass(v));
					bool keyed = false;
					for (std::size_t i = 0; i < c.rule.size(); ++i) keyed |= c.rule[i].starts_with("KR") && !(i + 1 < c.rule.size() && c.rule[i + 1] == "!");
					sets.push_back({ f, kin, w, true, name });
					if (types.contains(w) && !keyed) {
						for (int k : types) {
							if (k != w) sets.push_back({ f, kin, k, false, name });
						}
					}
				}
			}
		}

		struct Candidate
		{
			std::string       fam;
			int               order{ 0 };
			const AttackFile* file{ nullptr };
		};
		constexpr int kSideTries = 4;
		// Everything that could go into this moveset, by slot family
		std::vector<Candidate> Candidates(const Set& s, const Pool& pool)
		{
			std::vector<Candidate>                         out;
			std::set<std::pair<std::string, std::uint64_t>> seen;
			const auto add = [&](const std::string& fam, int order, const AttackFile& a) {
				if (a.hash && seen.emplace(fam, a.hash).second) out.push_back({ fam, order, &a });
			};
			std::vector<const Folder*> F{ s.base };
			F.insert(F.end(), s.kin.begin(), s.kin.end());
			for (const auto* f : F) {
				const bool                     own = f == s.base;
				const auto &                   role = f->cond->role, &side = f->cond->side;
				std::set<std::string>          first;
				std::vector<const AttackFile*> A;
				for (const auto& a : f->A) A.push_back(&a);
				std::ranges::stable_sort(A, [](const auto* a, const auto* b) { return std::pair(a->kind, a->order()) < std::pair(b->kind, b->order()); });
				for (const auto* a : A) {
					const int  i = Digits(a->n) ? std::atoi(a->n.c_str()) : 0;
					const bool main = first.insert(a->kind).second, light = a->kind == "attack";
					if (a->kind.starts_with("sprint")) add(Has(a->kind, "power") ? "leap" : "sprint", own ? 0 : 1, *a);
					else if (a->kind.starts_with("jump")) add(Has(a->kind, "power") ? "jumph" : "jump", own ? 0 : 1, *a);
					else if (!role.empty()) {
						if (main) add(role, role == "counter" ? 10 + light : a->kind == "powerattack", *a);
					} else if (!side.empty()) {
						// The first cut of the folder is the one. If it is a kick or falls short, one of the next will do
						if (main || (Digits(a->n) && i <= kSideTries)) add((light ? "l" : "h") + side, main ? 0 : 10 + i, *a);
						// Some packs only step back on a light press and keep the blow for the heavy one. Better that blow than none
						if (side == "B" && !light && Digits(a->n) && i <= kSideTries) add("lB", 20 + i, *a);
					} else if ((a->n == "l" || a->n == "r") && !light) add(a->n == "l" ? "hL" : "hR", 1, *a);
					else if (i) add(!own ? "x" : light ? "l" : "h", i, *a);
				}
			}
			const auto sorted = [&](const char* a_role, auto&& a_first) {
				std::vector<const Folder*> P;
				if (const auto it = pool.find({ a_role, s.w }); it != pool.end()) P = it->second;
				std::ranges::stable_sort(P, [&](const Folder* a, const Folder* b) { return std::pair(a_first(*a), Lower(a->rel)) < std::pair(a_first(*b), Lower(b->rel)); });
				return P;
			};
			const auto one = [](const Folder& f) -> const AttackFile& {
				for (const auto& a : f.A) {
					if (a.kind == "attack" && a.n == "1") return a;
				}
				return f.A.front();
			};
			// Guard counters made for the purpose come before a moveset's own: they look like an answer, not like the next cut
			for (const auto* f : sorted("counter", [](const Folder& f) { return !f.cond->plain; })) {
				const auto& c = *f->cond;
				const bool  keen = Has(Lower(f->leaf), "katana");
				if (c.shield) add("countersh", keen ? 1 : c.raw.contains(4) ? 3 : 2, one(*f));
				else if (s.w == 2 && c.raw.contains(4)) add("countermace", 0, one(*f));
				else if (s.w == 1 && keen) add("counter2", 0, one(*f));
				else add("counter", c.plain ? 0 : 1, one(*f));
			}
			for (const auto* f : sorted("dodge", [](const Folder& f) { return !Has(Lower(f.leaf), "sword"); })) add("dodge", 5, one(*f));
			return out;
		}

		constexpr double kRunWay = 45.0;  // units forward until the blow, so that an attack can follow a run
		struct Measured
		{
			std::string   error;
			double        hit{ 0 };
			double        way{ 0 };  // how far the body goes forward until the blow lands
			bool          charge{ false };
			std::uint64_t pose{ 0 };
			Texts         fixed;
			bool          asMade{ false };  // it has an error, but could be played as its author made it
		};
		using MeasureKey = std::tuple<std::uint64_t, int, Group>;

		struct Slot
		{
			const Candidate* c{ nullptr };
			const Measured*  m{ nullptr };
		};

		// The author's order is kept, because it is what makes a string flow. A repaired attack counts like any other. One that cannot be brought to
		// land is left out only at the end of a string: with a gap before the attacks that come after it, the body would jump.
		std::map<std::string, Slot> Choose(const Set& s, const std::map<MeasureKey, Measured>& M, const std::vector<Candidate>& C)
		{
			std::map<std::string, Slot>              S;
			std::set<std::uint64_t>                  used;
			std::map<std::string, std::vector<Slot>> fam;
			for (const auto& c : C) {
				const auto& m = M.at({ c.file->hash, s.w, GroupOf(c.fam) });
				const auto goesOn = [&] {
					return std::ranges::any_of(C, [&](const Candidate& x) { return x.fam == c.fam && x.order > c.order && M.at({ x.file->hash, s.w, GroupOf(x.fam) }).error.empty(); });
				};
				if (m.error.empty() || (m.asMade && (c.fam == "l" || c.fam == "h") && goesOn())) fam[c.fam].push_back({ &c, &m });
			}
			for (auto& [k, v] : fam) std::ranges::stable_sort(v, {}, [](const Slot& x) { return x.c->order; });
			const auto put = [&](const std::string& slot, const Slot& x) {
				S[slot] = x;
				used.insert(x.c->file->hash);
			};
			const auto free = [&](const Slot& x) { return !used.contains(x.c->file->hash); };
			for (const char* f : { "counter", "counter2", "countersh", "countermace" }) {
				if (const auto it = fam.find(f); it != fam.end()) put(f, it->second.front());
			}
			for (const auto& [f, n] : { std::pair("l", 5), std::pair("h", 3) }) {
				int k = 0;
				for (const auto& x : fam[f]) {
					if (k < n && free(x)) put(f + std::to_string(++k), x);
				}
			}
			for (const char* f : { "lL", "lR", "lB", "hL", "hR", "hB", "sprint", "leap", "jump", "jumph", "dodge" }) {
				const auto it = fam.find(f);
				if (it == fam.end()) continue;
				if (f[1] >= 'A' && f[1] <= 'Z' && it->second.front().c->order > 10) {  // not the folder's first cut: only one that nothing else shows already
					const auto other = std::ranges::find_if(it->second, [&](const Slot& x) { return free(x) && !x.m->charge; });
					if (other != it->second.end()) S[f] = *other;  // the heavy one may show it as well
					continue;
				}
				const bool charge = it->second.front().m->charge;
				if (!charge || !std::string_view(f).starts_with("jump")) put(charge ? "charge" : f, it->second.front());
			}
			std::vector<Slot> rest;
			// "x" keeps the order in which the folders came
			for (const auto& c : C) {
				const auto& m = M.at({ c.file->hash, s.w, GroupOf(c.fam) });
				if (c.fam == "x" && m.error.empty()) rest.push_back({ &c, &m });
			}
			for (const auto& c : C) {
				const auto& m = M.at({ c.file->hash, s.w, GroupOf(c.fam) });
				if (c.fam == "h" && m.error.empty()) rest.push_back({ &c, &m });
			}
			std::erase_if(rest, [&](const Slot& x) { return !free(x); });
			const auto heavies = [&] { return std::ranges::count_if(S, [](const auto& x) { return x.first.size() == 2 && x.first[0] == 'h' && Digits(x.first.substr(1)); }); };
			while (!rest.empty() && heavies() < 3) {  // specials whose trigger we do not have yet become heavies
				put("h" + std::to_string(1 + heavies()), Slot(rest.front()));
				std::erase_if(rest, [&](const Slot& x) { return !free(x); });
			}
			if (!S.contains("counter") && !rest.empty()) {  // a counter has to look different from the string: a leftover that hits at about the right time
				put("counter", Slot(*std::ranges::min_element(rest, {}, [](const Slot& x) { return std::abs(x.m->hit - .5); })));
				std::erase_if(rest, [&](const Slot& x) { return !free(x); });
			}
			// Many packs have no attack out of a run or a jump. Of the moves nothing else has a use for, the ones that go furthest forward take
			// those places, so that a sprint attack is neither a standing cut nor the same move as the jump attack.
			std::ranges::stable_sort(rest, std::greater{}, [](const Slot& x) { return x.m->way; });
			for (const char* f : { "sprint", "leap", "jump" }) {
				if (S.contains(f) || (f[0] == 's' && S.contains("charge")) || rest.empty()) continue;
				if (f[0] != 'j' && rest.front().m->way < kRunWay) continue;  // in the air, the jump itself carries the body
				put(f, Slot(rest.front()));
				std::erase_if(rest, [&](const Slot& x) { return !free(x); });
			}
			if (!S.contains("jump") && !fam.contains("sprint")) {  // nothing left over: the quickest heavy, rather than the sprint attack once more
				const Slot* quick = nullptr;
				for (const auto& [f, x] : S) {
					if (f.size() == 2 && f[0] == 'h' && Digits(f.substr(1)) && (!quick || x.m->hit < quick->m->hit)) quick = &x;
				}
				if (quick) put("jump", Slot(*quick));
			}
			return S;
		}

		// Some conditions ask about the moment, and the moment is known: a blocked hit happens while blocking. "1r" is one of several at random:
		// all of them are in the set, and what comes after them in rank belongs to the same draw.
		// Block packs mark the blow itself with an effect of their own ("this one is a power attack"), and a guard that gives way with low stamina.
		// The plugin asks for those clips exactly then. a_moment 1: such effects are the moment, 2: low stamina is as well
		Texts AtItsMoment(Texts a_rule, int w, int a_moment = 0)
		{
			for (std::size_t i = 0; i < a_rule.size(); ++i) {
				auto&      t = a_rule[i];
				const bool no = i + 1 < a_rule.size() && a_rule[i + 1] == "!";
				if (!no && ((a_moment > 0 && t[0] == 'M') || (a_moment > 1 && t == "?v"))) t = "1";
				if (t == "?c") t = "1";
				else if (t == "?s") t = "0";
				else if (t == "?a") t = w <= 7 ? "1" : "0";
				else if (t == "0b") t = w == 10 ? "1" : "0";
				else if (t == "?r") t = w <= 7 ? "?" : "1r";
				else if (w > 7 && t[0] == 'X' && Has(t, "DirecionalCycleMoveset")) t = "1";  // the direction is the slot's name
			}
			return a_rule;
		}

		// a_exact: the pack's own choice of a move is followed, so its word that this one hits is enough
		Attack Fit(const Skeleton& sk, const std::vector<std::uint8_t>& b, int w, Group g, bool a_plain, bool a_exact = false)
		{
			const Style plain{ .plain = a_plain };
			auto        a = FitAttack(sk, b, w, g, false, Travel::kAsStated, plain);
			// A charge: the shield does the hitting. A blade that has to be turned towards its target is a sign of it: the sword is only along for
			// the ride, and its body would be twisted for nothing.
			if (g == Group::kRun && w >= 1 && w <= 3 && (Has(a.error, "no blow") || a.turned > 0)) {
				if (auto s = FitAttack(sk, b, w, g, true, Travel::kAsStated, plain); s.error.empty() && s.turned == 0) return s;
			}
			// A kick, a punch with the shield or the hilt: the author has marked a blow, and it is not the weapon that lands it
			if (!a.error.empty() && w != 7) {
				if (auto s = FitAttack(sk, b, w, g, false, Travel::kAsStated, { .limb = true, .plain = a_plain }); s.error.empty()) {
					s.clip.weaponClass = static_cast<Sovereign::WeaponClassId>(w);
					return s;
				}
			}
			if (!a.error.empty() && a_exact) {
				if (auto s = FitAttack(sk, b, w, g, false, Travel::kAsStated, { .limb = true, .plain = a_plain, .trust = true }); s.error.empty()) {
					s.clip.weaponClass = static_cast<Sovereign::WeaponClassId>(w);
					return s;
				}
				if (g == Group::kLight || g == Group::kHeavy) {
					if (auto s = FitAttack(sk, b, w, g, false, Travel::kAsStated, { .step = true }); s.error.empty()) {
						s.clip.weaponClass = static_cast<Sovereign::WeaponClassId>(w);
						return s;
					}
				}
				// Whatever it is, a string without it would look broken: played as its author made it, with the blow where the weapon moves, or none
				for (const bool step : { false, true }) {
					if (auto s = FitAttack(sk, b, w, g, false, Travel::kAsStated, { .plain = a_plain, .step = step, .asMade = true }); s.error.empty()) {
						s.clip.weaponClass = static_cast<Sovereign::WeaponClassId>(w);
						return s;
					}
				}
			}
			return a;
		}

		// folder>priority>tokens>files:hash, and for dodges and reactions >slots. The hash tells whether the game still sees the conditions this rule was read from.
		std::string RuleText(const fs::path& a_dir, const std::string& a_rel, const Conditions& c, const std::string& a_file, int w, const Texts& a_slots = {}, int a_moment = 0, bool a_exact = false)
		{
			const auto    names = c.files.empty() ? Texts{ a_file } : c.files;
			std::uint32_t h = 2166136261u;
			for (const auto& n : names) {
				for (const auto b : ReadBytes(a_dir / Path(n))) h = (h ^ b) * 16777619u;
			}
			return Esc(std::string(kAnim) + "\\" + a_rel) + ">" + std::to_string(c.prio) + ">" + Join(a_exact ? c.exact : AtItsMoment(c.rule, w, a_moment), ",") + ">" + Join(names, "+") + Fmt(":%08x", h) + (a_slots.empty() ? "" : ">" + Join(a_slots, " "));
		}

		// ---- dodges, blocked hits, hit reactions -------------------------------------------------------------------------------------------
		constexpr std::pair<const char*, double> kDirs[8] = { { "f", 0 }, { "rf", 45 }, { "r", 90 }, { "rb", 135 }, { "b", 180 }, { "lb", -135 }, { "l", -90 }, { "lf", -45 } };
		double Wrap(double a) { return a - 360.0 * std::floor((a + 180.0) / 360.0); }
		double WayOf(const std::string& d)
		{
			for (const auto& [n, a] : kDirs) {
				if (d == n) return a;
			}
			return 0;
		}

		using Looks = std::map<std::uint64_t, Look>;
		using Files = std::map<std::string, const BodyFile*>;  // slot or direction -> file

		// The folder that covers most directions sets the style, others only fill gaps. After it come the other complete styles of the same mod,
		// for one kind of weapon for example. first: the file whose conditions stand for the style
		std::vector<std::pair<const BodyFile*, Files>> Dodges(const std::vector<const BodyFile*>& F, const Looks& M, bool a_roll)
		{
			static const std::regex kInner("\\\\(tkdodge|_variants_[^\\\\]+)$", std::regex::icase), kWay("[-_ \\\\]*(forward|backward|back|left|right|[fb][lr]?|[lr])([-_ ]*(left|right))?$", std::regex::icase);
			struct Box { std::string name; std::vector<std::pair<std::string, const BodyFile*>> d; int worth{ 0 }; };
			std::vector<Box> G;
			for (const auto* f : F) {
				const auto& m = M.at(f->hash);
				if (!m.error.empty() || m.dur > 3 || (m.upmin < .05) != a_roll) continue;
				std::string d;
				if (m.travel < 40) {
					if (std::ranges::any_of(kDirs, [&](const auto& x) { return f->dir == x.first; })) d = f->dir;
				} else {
					double best = 1e9;
					for (const auto& [n, a] : kDirs) {
						if (std::abs(Wrap(a - m.ang)) < best) {
							best = std::abs(Wrap(a - m.ang));
							d = n;
						}
					}
				}
				if (d.empty()) continue;
				const auto box = std::regex_replace(std::regex_replace(f->rel, kInner, ""), kWay, "");
				auto       it = std::ranges::find(G, box, &Box::name);
				if (it == G.end()) it = G.insert(G.end(), Box{ box, {} });
				if (std::ranges::none_of(it->d, [&](const auto& x) { return x.first == d; })) {
					it->d.emplace_back(d, f);
					it->worth += d.size() > 1 ? 1 : 3;
				}
			}
			std::ranges::stable_sort(G, [](const Box& a, const Box& b) {
				return std::tuple(-a.worth, a.d[0].second->cond->rule.size(), Lower(a.name)) < std::tuple(-b.worth, b.d[0].second->cond->rule.size(), Lower(b.name));
			});
			std::vector<std::pair<const BodyFile*, Files>> out;
			Files                                          S;
			for (const auto& g : G) {
				for (const auto& [d, f] : g.d) S.emplace(d, f);
			}
			if (!S.contains("l") || !S.contains("r")) return out;
			out.emplace_back(G[0].d[0].second, std::move(S));
			std::set<std::string> asked{ Join(AtItsMoment(G[0].d[0].second->cond->rule, a_roll ? 9 : 8), ",") };
			for (std::size_t i = 1; i < G.size() && out.size() < 9; ++i) {
				const auto* f = G[i].d[0].second;
				const auto& c = *f->cond;
				Files       own;
				for (const auto& [d, x] : G[i].d) own.emplace(d, x);
				// Dodges out of an attack ask for a moment that never comes here: the attack is over when the dodge begins
				bool never = c.files.empty();
				for (std::size_t k = 0; k < c.rule.size(); ++k) never |= c.rule[k] == "?a" && (k + 1 == c.rule.size() || c.rule[k + 1] != "!");
				if (never || !own.contains("l") || !own.contains("r") || !own.contains("f") || !own.contains("b") || !asked.insert(Join(AtItsMoment(c.rule, a_roll ? 9 : 8), ",")).second) continue;
				out.emplace_back(f, std::move(own));
			}
			return out;
		}

		// Can this rule ever apply? What cannot be checked never says yes, nor no.
		bool CanApply(const Texts& a_rule)
		{
			std::vector<std::pair<bool, bool>> st;  // may be yes, may be no
			for (const auto& t : a_rule) {
				if (t == "!") {
					if (st.empty()) return false;
					std::swap(st.back().first, st.back().second);
				} else if (t[0] == '&' || t[0] == '|') {
					const auto n = static_cast<std::size_t>(std::atoi(t.c_str() + 1));
					if (st.size() < n) return false;
					std::pair<bool, bool> v{ t[0] == '&', t[0] == '|' };
					for (std::size_t i = 0; i < n; ++i, st.pop_back()) {
						v.first = t[0] == '&' ? v.first && st.back().first : v.first || st.back().first;
						v.second = t[0] == '&' ? v.second || st.back().second : v.second && st.back().second;
					}
					st.push_back(v);
				} else st.emplace_back(t[0] != '?' && t != "0", t[0] != '?' && t[0] != '1');
			}
			return st.size() == 1 && st[0].first;
		}

		struct Worn  // a clip in its slot, whose conditions stand for it, and what of them is the moment (AtItsMoment)
		{
			const BodyFile* file{ nullptr };
			const BodyFile* by{ nullptr };
			int             moment{ 0 };
		};

		// What a pack has for blocked blows, for every kind of weapon it knows:
		//   bh_<family>_n, _p   a light blow, a heavy one
		//   parry_, deflect_    a parry made as one, and the best stand-in: a power attack met head-on. Packs with several clips for that have one that is
		//                       always there and others at random; that one is the clean deflection
		//   thrown_, open_groggy_   the guard is broken, or gives way
		// The families overlap: greatswords are held like swords in many packs. The conditions sort out who gets what.
		std::map<std::string, Worn> Blocks(const std::vector<const BodyFile*>& F, const Looks& M)
		{
			static const std::regex kPower("(^|[^a-z])(pa|power ?attacks?|heavy)([^a-z]|$)", std::regex::icase | std::regex::optimize), kNormal("(^|[^a-z])(na|normal ?attacks?|light)([^a-z]|$)", std::regex::icase | std::regex::optimize);
			struct Clip { const BodyFile* f; const Look* m; bool random; };
			using Key = std::tuple<bool, bool, std::string, std::string>;
			const auto key = [](const Clip& c, const std::string& t) { return Key{ t == "n" && c.m->travel * .8 >= 46, t != "thrown" && c.m->go > .12, Lower(c.f->rel), c.f->name }; };
			const auto random = [](const Conditions& c) { return std::ranges::any_of(c.rule, [](const auto& t) { return t == "?r" || t[0] == 'D'; }); };
			const auto marked = [](const Conditions& c) {
				for (std::size_t i = 0; i < c.rule.size(); ++i) {
					if (c.rule[i][0] == 'M' && (i + 1 == c.rule.size() || c.rule[i + 1] != "!")) return true;
				}
				return false;
			};
			// Effects tell the moment only if the pack has blocked hits without them as well. Otherwise they are a power somebody has or lacks.
			const int moment = std::ranges::any_of(F, [&](const auto* f) { return Has(f->name, "blockhit") && !marked(*f->cond); }) ? 1 : 0;
			// Who it is for: the conditions about the fighter, without the ones about the blow
			const auto who = [&](const Conditions& c) {
				Texts t;
				for (std::size_t i = 0; i < c.rule.size(); ++i) {
					if (std::strchr("TKQBRPSOWFX", c.rule[i][0]) || (c.rule[i][0] == 'M' && !moment)) t.push_back(c.rule[i] + (i + 1 < c.rule.size() && c.rule[i + 1] == "!" ? "!" : ""));
				}
				std::ranges::sort(t);
				return Join(t, ",");
			};
			std::map<std::string, std::map<std::string, std::map<std::string, std::vector<Clip>>>> C;  // family, who, tier
			for (const auto* f : F) {
				const auto& m = M.at(f->hash);
				const auto& c = *f->cond;
				const auto  low = Lower(f->rel), &n = f->name;
				const Clip  clip{ f, &m, random(c) };
				if (!m.error.empty()) continue;
				// Guards that break and deflections are named for what they are. Being thrown back by a timed block is the attacker's, unless it stays on the spot.
				const bool broken = Has(n, "guardbreak"), recoil = Has(n, "recoiltimed"), still = m.travel < 40 && m.headmin > 75;
				if (broken || recoil || Has(n, "blocktimed")) {
					const bool thrown = broken || (recoil && !still);
					if (m.dur < (thrown ? .8 : .3) || m.dur > 6 || m.upmin < (thrown ? .05 : .3)) continue;
					const std::string fam = n.starts_with("shd") || Has(n, "shield") ? "shield" : thrown ? "weapon" : n.starts_with("2h") ? "two" : n.starts_with("dw") ? "dual" : "sword";
					C[fam][who(c)][thrown ? "thrown" : recoil ? "deflect" : "parry"].push_back(clip);
					continue;
				}
				if (m.dur > 2.5 || (std::abs(Wrap(m.ang - 180)) > 40 && m.travel > 20)) continue;
				const bool one = std::ranges::any_of(c.right, [](const auto& x) { return x.first != 5 && x.first != 6; }), two = std::ranges::any_of(c.right, [](const auto& x) { return x.first == 5 || x.first == 6; });
				Texts      fams;
				if (n.starts_with("shd") || Has(n, "shield")) fams = { "shield" };
				else if (Has(low, "dual") || (c.left && !n.starts_with("1hm") && !n.starts_with("2h")) || n.starts_with("dw")) fams = { "dual" };
				else if (n.starts_with("2h")) fams = { "two" };
				else if (n.starts_with("1h")) fams = { "sword" };
				else {
					if (one || !two) fams.push_back("sword");
					if (two || !one) fams.push_back("two");
				}
				const auto   leaf = Leaf(Home(f->rel));
				const double push = m.travel * .8;
				const auto   tier = push >= 130 && m.headmin <= 75 ? "open" : std::regex_search(leaf, kPower) ? "p" : std::regex_search(leaf, kNormal) ? "n" : moment && marked(c) ? "p" : push < 46 ? "n" : "p";
				for (const auto& fam : fams) C[fam][who(c)][tier].push_back(clip);
			}
			const auto usable = [&](const Clip& c, int a_moment) { return CanApply(AtItsMoment(c.f->cond->rule, 10, a_moment)); };
			const auto level = [&](const std::string& t) { return t == "open" ? moment * 2 : t == "n" ? 0 : moment; };
			bool       some = false;
			for (const auto& [fam, W] : C) {
				for (const auto& [w, T] : W) {
					for (const auto& [t, L] : T) some |= std::ranges::any_of(L, [&](const Clip& c) { return usable(c, level(t)); });
				}
			}
			std::map<std::string, Worn> S;
			std::map<std::string, int>  count;
			const auto                  put = [&](const std::string& a_slot, const Clip& c, const BodyFile* a_by, int a_moment) {
				const int n = ++count[a_slot];
				S[a_slot.starts_with("open_") ? a_slot + (n > 1 ? "." + std::to_string(n) : "") : a_slot + std::to_string(n)] = { c.f, a_by, a_moment };
			};
			std::vector<std::pair<std::string, Clip>> parries;
			for (auto& [fam, W] : C) {
				for (auto& [w, T] : W) {
					for (auto& [t, L] : T) {
						if (some) std::erase_if(L, [&](const Clip& c) { return !usable(c, level(t)); });
						std::ranges::stable_sort(L, {}, [&](const Clip& c) { return key(c, t); });
						if (t == "p" && std::ranges::any_of(L, [](const Clip& c) { return c.random; })) {
							if (const auto it = std::ranges::find_if(L, [](const Clip& c) { return !c.random && c.m->upmin > .3; }); it != L.end()) {
								parries.emplace_back(fam, *it);
								L.erase(it);
							}
						}
						if (L.empty()) continue;
						std::set<std::uint64_t> seen;
						const auto              top = key(L[0], t);
						const int               most = t == "n" || t == "p" ? 6 : t == "open" ? 1 : 4;
						int                     i = 0;
						for (const auto& c : L) {
							const auto k = key(c, t);
							if (i >= most || std::get<0>(k) != std::get<0>(top) || std::get<1>(k) != std::get<1>(top) || !seen.insert(c.f->hash).second) continue;
							++i;
							// Guard breaks have a name each instead of competing for one, so all with the same conditions are one draw
							const auto* by = t == "thrown" && Join(c.f->cond->rule, ",") == Join(L[0].f->cond->rule, ",") ? L[0].f : c.f;
							put(t == "open" ? "open_groggy_" + fam : t == "n" || t == "p" ? "bh_" + fam + "_" + t : t + "_" + fam + "_", c, by, level(t));
						}
					}
				}
			}
			// One hand on the hilt: a deflection with the other hand at the sword as well looks like a greatsword's. The same pack usually has the same
			// move for something longer, with the hands apart.
			for (const auto& [fam, c] : parries) {
				const Clip* best = &c;
				if (fam == "sword" && c.m->hands < 22) {
					for (const auto& [other, x] : parries) {
						if (other != "dual" && other != "shield" && x.m->hands > std::max(best->m->hands, 25.0)) best = &x;
					}
				}
				put("deflect_" + fam + "_", *best, c.f, moment);
			}
			return S;
		}

		std::string StaggerSize(const std::string& s) { return Has(s, "largest") ? "h" : Has(s, "large") ? "m" : Has(s, "medium") ? "l" : Has(s, "small") ? "s" : ""; }

		Files Reacts(const std::vector<const BodyFile*>& F, const Looks& M)
		{
			static const std::regex                         kGraded("(small|medium|large|largest)[ _-]*(stagger|hit)?", std::regex::icase);
			std::map<std::uint64_t, std::set<std::string>>  names;
			std::map<std::string, std::vector<const BodyFile*>> C;
			Files                                           S;
			for (const auto* f : F) names[f->hash].insert(StaggerSize(f->name));
			for (const auto* f : F) {
				const auto& m = M.at(f->hash);
				const auto& c = *f->cond;
				const auto  home = Leaf(Home(f->rel));
				// Stumbling away from a parry: whatever effect tells the pack that it happens, here it is asked for exactly then
				if (m.error.empty() && Has(Lower(home), "parr") && m.upmin >= .3 && m.dur > .6 && m.dur < 3.4 && m.travel <= 400 && std::abs(Wrap(m.ang - 180)) < 50 && CanApply(AtItsMoment(c.rule, 11, 1))) {
					S.emplace("open_parried", f);
					continue;
				}
				// Reactions tied to one ability or perk are that ability's, not everybody's. Poise mods use effects of their own for the strength.
				if (!m.error.empty() || (!(home.size() < 40 && std::regex_match(home, kGraded)) && std::ranges::any_of(c.live, [](const auto& t) { return std::strchr("MPSO", t[0]) != nullptr; })) ||
					std::ranges::any_of(c.rule, [](const auto& t) { return t[0] == 'K' || t[0] == 'W'; })) continue;
				if (m.upmin < .3 || m.dur <= .6 || m.dur >= 3.4 || m.travel < 12 || m.travel > 200 || m.go > .2) continue;
				const auto way = std::abs(Wrap(m.ang - 180)) < 50 ? "b" : std::abs(m.ang) < 50 ? "f" : "";
				if (!*way) continue;
				auto z = names[f->hash].size() == 1 ? StaggerSize(f->name) : StaggerSize(Lower(home));
				if (z.empty() && names[f->hash].size() != 1) z = m.dur < .85 ? "s" : m.dur < 1.15 ? "l" : m.dur < 1.45 ? "m" : "h";
				if (z == "l" || z == "m" || z == "h") {
					auto& L = C[std::string("r") + way + "_" + z];
					if (std::ranges::none_of(L, [&](const auto* x) { return x->hash == f->hash; })) L.push_back(f);
				}
			}
			bool       back = false;
			const auto parried = S;
			for (auto& [k, L] : C) {
				back |= k.starts_with("rb_");
				std::ranges::stable_sort(L, {}, [](const auto* f) { return Lower(f->rel); });
				for (std::size_t i = 0; i < std::min<std::size_t>(L.size(), 9); ++i) S[k + std::to_string(i + 1)] = L[i];
			}
			return back ? S : parried;
		}

		// ---- the whole thing --------------------------------------------------------------------------------------------------------------
		template <class F>
		void Parallel(std::size_t n, const Options& o, Progress& p, int a_stage, F&& f)
		{
			p.done = 0;
			p.total = static_cast<int>(n);
			p.stage = a_stage;
			std::atomic<std::size_t> next{ 0 };
			std::mutex               lock;
			std::string              error;
			const auto               work = [&] {
				::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
				for (std::size_t i; !p.stop && (i = next++) < n; ++p.done) {
					try {
						f(i);
					} catch (const std::exception& e) {
						std::scoped_lock l(lock);
						error = e.what();
						p.stop = true;
					}
				}
			};
			std::vector<std::thread> T;
			for (int i = 0; i < std::min<int>(std::max(1, o.threads), static_cast<int>(n)); ++i) T.emplace_back(work);
			for (auto& t : T) t.join();
			if (p.stop) throw std::runtime_error(error.empty() ? "stopped" : error);
		}

		struct Output
		{
			int                      w{ 1 };
			std::string              key, name, mod;
			Texts                    rules, notes;
			std::map<std::string, std::function<ClipData(Texts&)>> slots;
			std::map<std::string, fs::path>                        from;
			std::map<std::string, Texts>                           fixed;
		};

		void Import(const Options& o, Progress& p, Result& res)
		{
			p.stage = 0;
			// 1. Look
			std::vector<Raw> raw;
			const auto       anim = Path(kAnim);
			std::error_code  ec;
			if (!o.mods.empty()) {
				std::vector<std::pair<std::string, fs::path>> mods;
				for (const auto& d : fs::directory_iterator(o.mods)) {
					if (d.is_directory(ec)) mods.emplace_back(Utf8(d.path().filename()), d.path());
				}
				std::ranges::sort(mods, {}, [](const auto& m) { return Lower(m.first); });
				for (const auto& [n, d] : mods) {
					if (!n.starts_with("FreeflowCombat") && !n.starts_with("TPC") && fs::exists(d / anim, ec)) Walk(d / anim, n, "", raw, 0, p.stop);
				}
			} else {
				Walk(o.data / anim, "", "", raw, 0, p.stop);
			}

			std::deque<Folder>   folders, bashes;  // the second: nothing but blows out of a guard
			std::deque<BodyFile> body;
			Fnv                  print;
			print.Add(kVersion);
			if (o.plain) print.Add("plain");
			for (const auto& b : o.bones) {  // the clips are lists of these bones
				print.Add(b.name);
				print.Add(&b.parentIndex, sizeof(b.parentIndex));
				print.Add(&b.refPose, sizeof(b.refPose));
			}
			for (const auto& r : raw) {
				const auto lowRel = "\\" + Lower(r.rel);
				if (Has(lowRel, "\\freeflowcombat")) continue;  // our own
				const bool attacks = !SkipAttacks(lowRel), bodies = !SkipBody(lowRel);
				Folder     f;
				const auto before = body.size();
				Texts      low;
				for (const auto& x : r.files) low.push_back(Lower(x.name));
				std::string variant;
				if (const auto l = Lower(Leaf(r.rel)); l.starts_with("_variants_") && r.rel.find('\\') != std::string::npos) variant = l.substr(10);
				for (std::size_t i = 0; i < low.size(); ++i) {
					std::string kind, n;
					if (const auto b = attacks ? BashOf(low[i]) : std::string{}; !b.empty()) {
						// Both frameworks' version of the same thing in one folder: BFCO's, as below
						const auto same = std::ranges::find_if(f.bash, [&](const auto& x) { return x.starts_with(b + "="); });
						if (same == f.bash.end()) f.bash.push_back(b + "=" + Esc(r.files[i].name));
						else if (low[i].starts_with("bfco")) *same = b + "=" + Esc(r.files[i].name);
						f.bashFile = r.files[i].name;
					}
					if (attacks && IsAttack(low[i], kind, n)) {
						// BFCO and MCO versions of a cut are the same animation with other annotations: one is enough
						const auto it = std::ranges::find_if(f.A, [&](const auto& a) { return a.kind == kind && a.n == n; });
						if (it == f.A.end()) f.A.push_back({ kind, n, r.dir / Path(r.files[i].name), r.files[i].name });
						else if (low[i].starts_with("bfco")) *it = { kind, n, r.dir / Path(r.files[i].name), r.files[i].name };
					}
					if (!bodies || !low[i].ends_with(".hkx")) continue;
					const auto name = variant.empty() ? low[i].substr(0, low[i].size() - 4) : variant;
					const auto k = KindOf(name);
					if (!k || SkipBody(name)) continue;
					auto dir = DirectionOf(name);
					if (dir.empty()) dir = DirectionOf(Leaf(r.rel));
					body.push_back({ r.mod, r.rel, name, dir, r.files[i].name, r.dir / Path(r.files[i].name), *k });
				}
				const bool used = !f.A.empty() || !f.bash.empty() || body.size() != before;
				if (!used) {
					// Conditions may stand one or two folders above the animations: those count as well
					if (std::ranges::all_of(low, [](const auto& x) { return x.ends_with(".hkx"); })) continue;
				} else if (!f.A.empty() || !f.bash.empty()) {
					f.mod = r.mod;
					f.rel = r.rel;
					f.dir = r.dir;
					f.leaf = Leaf(r.rel);
					f.files = low;
					f.words = Split(Lower(f.leaf), "-_ ", false);
					if (const auto part = Split(r.rel, "\\"); part.size() > 1 && Lower(part[0]) == "openanimationreplacer") f.group = part[1];
					(f.A.empty() ? bashes : folders).push_back(std::move(f));
				}
				print.Add(Lower(r.mod + "|" + r.rel));
				for (const auto& x : r.files) {
					if (!used && Lower(x.name).ends_with(".hkx")) continue;
					print.Add(x.name);
					print.Add(&x.size, sizeof(x.size));
					print.Add(&x.time, sizeof(x.time));
				}
			}
			for (const auto& f : folders) res.files += static_cast<int>(f.A.size());
			res.files += static_cast<int>(body.size());
			const auto list = o.out / "movesets.txt";
			const auto stamp = Fmt("#%016llx", static_cast<unsigned long long>(print.h));
			if (!o.force) {
				std::ifstream is(list);
				std::string   line;
				if (std::getline(is, line) && Strip(line) == stamp) {
					bool all = true;
					while (std::getline(is, line)) {
						if (line.size() < 9) continue;
						++res.sets;
						all &= fs::exists(o.out / (line.substr(0, 9) + ".tpcb"), ec);
					}
					if (all) return;
					res.sets = 0;
				}
			}
			res.changed = true;

			// 2. Read: whose files are they, what are they, when do they apply?
			std::vector<AttackFile*> attacks;
			for (auto& f : folders) {
				for (auto& a : f.A) attacks.push_back(&a);
			}
			std::vector<std::string> owner(attacks.size());
			const auto               hash = [](const fs::path& a_file) {
				const auto b = ReadBytes(a_file);
				if (b.empty()) return std::uint64_t{ 0 };
				Fnv h;
				h.Add(b.data(), b.size());
				return h.h ? h.h : 1;
			};
			Parallel(attacks.size() + body.size(), o, p, 1, [&](std::size_t i) {
				const bool a = i < attacks.size();
				auto&      path = a ? attacks[i]->path : body[i - attacks.size()].path;
				(a ? attacks[i]->hash : body[i - attacks.size()].hash) = hash(path);
				if (o.owner) (a ? owner[i] : body[i - attacks.size()].mod) = o.owner(path);
			});
			std::erase_if(body, [](const BodyFile& f) { return f.hash == 0; });
			if (o.owner) {
				const auto guess = [](const std::string& rel) {
					const auto part = Split(rel, "\\");
					return part.size() > 1 && Lower(part[0]) == "openanimationreplacer" ? part[1] : part[0].empty() ? std::string("Loose files") : part[0];
				};
				std::size_t at = 0;
				for (auto& f : folders) {
					std::vector<std::pair<std::string, int>> votes;
					for (std::size_t i = 0; i < f.A.size(); ++i, ++at) {
						auto it = std::ranges::find(votes, owner[at], [](const auto& v) { return v.first; });
						if (it == votes.end()) it = votes.insert(votes.end(), { owner[at], 0 });
						++it->second;
					}
					f.mod = std::ranges::max_element(votes, {}, [](const auto& v) { return v.second; })->first;
					if ((f.unknown = f.mod.empty())) f.mod = guess(f.rel);
				}
				for (auto& f : body) {
					if (f.mod.empty()) f.mod = guess(f.rel);
				}
				const auto ours = [](const auto& f) { return f.mod.starts_with("FreeflowCombat") || f.mod.starts_with("TPC"); };
				std::erase_if(folders, ours);
				std::erase_if(body, ours);
				std::ranges::stable_sort(folders, {}, [](const Folder& f) { return Lower(f.mod); });
				std::ranges::stable_sort(body, {}, [](const BodyFile& f) { return Lower(f.mod); });
			}
			const auto base = [&](const std::string& mod) { return o.mods.empty() ? o.data / anim : o.mods / Path(mod) / anim; };
			std::map<std::tuple<std::string, std::string, bool>, Conditions> conds;  // the last: read for an attack folder
			for (const auto& f : folders) conds[{ o.mods.empty() ? "" : f.mod, f.rel, true }];
			for (const auto& f : body) conds[{ o.mods.empty() ? "" : f.mod, Home(f.rel), false }];
			std::vector<std::pair<const std::tuple<std::string, std::string, bool>*, Conditions*>> todo;
			for (auto& [k, c] : conds) todo.emplace_back(&k, &c);
			Parallel(todo.size(), o, p, 1, [&](std::size_t i) {
				const auto& [mod, rel, attack] = *todo[i].first;
				*todo[i].second = ReadConditions(rel.empty() ? base(mod) : base(mod) / Path(rel), attack ? Leaf(rel) : rel);
			});
			for (auto& f : folders) f.cond = &conds.at({ o.mods.empty() ? "" : f.mod, f.rel, true });
			for (auto& f : body) f.cond = &conds.at({ o.mods.empty() ? "" : f.mod, Home(f.rel), false });

			// 3. Measure
			const auto       sk = MakeSkeleton(o.bones);
			std::vector<Set> sets;
			Pool             pool;
			Gather(folders, sets, pool);
			std::vector<std::vector<Candidate>> C;
			std::map<MeasureKey, Measured>      M;
			std::map<MeasureKey, const AttackFile*> source;
			for (const auto& s : sets) {
				C.push_back(Candidates(s, pool));
				for (const auto& c : C.back()) {
					const MeasureKey k{ c.file->hash, s.w, GroupOf(c.fam) };
					M[k];
					source.emplace(k, c.file);
				}
			}
			Looks                                           looks;
			std::map<std::uint64_t, const BodyFile*>        bodyFile;
			for (const auto& f : body) {
				looks[f.hash];
				bodyFile.emplace(f.hash, &f);
			}
			std::vector<std::pair<const MeasureKey*, Measured*>> mt;
			std::vector<std::pair<std::uint64_t, Look*>>         lt;
			for (auto& [k, m] : M) mt.emplace_back(&k, &m);
			for (auto& [h, l] : looks) lt.emplace_back(h, &l);
			const auto fit = [&](const std::vector<std::uint8_t>& b, int w, Group g, bool a_exact) { return Fit(sk, b, w, g, o.plain, a_exact); };
			Parallel(mt.size() + lt.size(), o, p, 2, [&](std::size_t i) {
				if (i >= mt.size()) {
					const auto& [h, l] = lt[i - mt.size()];
					*l = LookAtBody(sk, ReadBytes(bodyFile.at(h)->path));
					return;
				}
				const auto& [k, m] = mt[i];
				const auto b = ReadBytes(source.at(*k)->path);
				const auto g = std::get<2>(*k);
				auto       a = fit(b, std::get<1>(*k), g, false);
				const auto why = a.error;
				if (!why.empty() && (g == Group::kLight || g == Group::kHeavy)) {
					if (auto x = fit(b, std::get<1>(*k), g, true); x.error.empty() && !x.step) {
						a = std::move(x);
						a.fixed = { "as its author made it: " + why };
					}
				}
				const auto& rm = a.clip.rootMotion;
				const double way = rm.empty() ? 0.0 : rm[std::min(rm.size() - 1, static_cast<std::size_t>(a.blow.hit * 60.0))].pos[1] - rm[0].pos[1];
				*m = { why, a.blow.hit, way, a.charge, a.error.empty() ? PoseHash(sk, a.clip) : 0, a.fixed, !why.empty() && a.error.empty() };
			});
			for (const auto& [k, m] : M) {
				++res.attacks;
				res.repaired += m.error.empty() && !m.fixed.empty();
				res.refused += !m.error.empty();
			}

			// 4. Choose
			std::vector<Output>                                       out;
			std::map<std::pair<int, std::vector<std::uint64_t>>, std::size_t> seen;
			for (std::size_t i = 0; i < sets.size(); ++i) {
				const auto&                s = sets[i];
				const auto                 S = Choose(s, M, C[i]);
				std::vector<std::uint64_t> sig;
				int                        L = 0, H = 0;
				for (const auto& [k, x] : S) {
					if (k.size() != 2 || !Digits(k.substr(1)) || (k[0] != 'l' && k[0] != 'h')) continue;
					++(k[0] == 'l' ? L : H);
					sig.push_back(x.m->pose);
				}
				const auto& f = *s.base;
				const auto  rule = RuleText(f.dir, f.rel, *f.cond, f.A.front().name, s.w);
				if (const auto it = seen.find({ s.w, sig }); it != seen.end()) {  // copies for enemies, or for another weapon: same moves, one more rule for who gets them
					out[it->second].rules.push_back(rule);
					continue;
				}
				if (L < 2 || !H) continue;
				seen[{ s.w, sig }] = out.size();
				Output e{ .w = s.w, .key = "m" + Md5(Lower(f.mod + "|" + f.rel + (s.main ? "" : "|" + std::to_string(s.w)))), .name = s.name, .mod = f.mod, .rules = { rule } };
				for (int n = 2; std::ranges::any_of(out, [&](const Output& x) { return x.name == e.name && x.w == e.w; }); ++n) e.name = s.name + " (" + std::to_string(n) + ")";
				for (const auto& [k, x] : S) {
					e.from[k] = x.c->file->path;
					e.fixed[k] = x.m->fixed;
					e.slots[k] = [&sk, &fit, k, w = s.w, g = GroupOf(x.c->fam), exact = x.m->asMade, path = x.c->file->path](Texts&) {
						auto a = fit(ReadBytes(path), w, g, exact);
						if (!a.error.empty()) throw std::runtime_error("a file changed while it was being imported");
						a.clip.category = CategoryOf(k);
						Unwind(sk, a.clip);
						return std::move(a.clip);
					};
				}
				out.push_back(std::move(e));
			}
			std::map<std::pair<int, std::vector<std::pair<std::string, std::uint64_t>>>, std::size_t> seenBody;
			for (auto a = body.begin(); a != body.end();) {
				const auto b = std::find_if(a, body.end(), [&](const BodyFile& f) { return f.mod != a->mod; });
				const auto of = [&](Kind k) {
					std::vector<const BodyFile*> v;
					for (auto i = a; i != b; ++i) {
						if (i->kind == k) v.push_back(&*i);
					}
					return v;
				};
				for (int w = 8; w <= 11; ++w) {
					Files                                          S;
					std::vector<std::pair<Worn, Texts>>            parts;  // what stands under the same conditions
					if (w <= 9) {
						int n = 0;
						for (auto& [first, D] : Dodges(of(Kind::kDodge), looks, w == 9)) {
							// A missing diagonal: the sideways step, carried forward or back. Rolls turn the body instead, in SovereignFSM::StartPlayerDodge.
							if (w == 8) {
								for (const auto& [d, side] : { std::pair("lf", "l"), std::pair("lb", "l"), std::pair("rf", "r"), std::pair("rb", "r") }) D.emplace(d, D.at(side));
							}
							parts.emplace_back(Worn{ first, first, 0 }, Texts{});
							for (const auto& [d, f] : D) {
								parts.back().second.push_back((w == 8 ? "dodge_step_" : "dodge_roll_") + d + (n ? "." + std::to_string(n + 1) : ""));
								S[parts.back().second.back()] = f;
							}
							++n;
						}
					} else {
						std::map<std::string, Worn> B;
						if (w == 10) B = Blocks(of(Kind::kBlock), looks);
						else {
							for (const auto& [k, f] : Reacts(of(Kind::kReact), looks)) B[k] = { f, f, k == "open_parried" };
						}
						for (const auto& [k, x] : B) {
							S[k] = x.file;
							auto it = std::ranges::find_if(parts, [&](const auto& y) { return y.first.by->cond == x.by->cond && y.first.moment == x.moment; });
							if (it == parts.end()) it = parts.insert(parts.end(), { x, Texts{} });
							it->second.push_back(k);
						}
					}
					if (S.empty()) continue;
					std::vector<std::pair<std::string, std::uint64_t>> sig;
					for (const auto& [k, f] : S) sig.emplace_back(k, f->hash);
					Texts rules;
					for (const auto& [x, slots] : parts) {
						const auto* f = x.by;
						const auto rel = f->cond->files.empty() ? f->rel : Home(f->rel);
						rules.push_back(RuleText(rel.empty() ? base(f->mod) : base(f->mod) / Path(rel), rel, *f->cond, f->file, w, slots, x.moment));
					}
					if (const auto it = seenBody.find({ w, sig }); it != seenBody.end()) {  // the same files under another mod's name: the fuller name says more
						auto& e = out[it->second];
						if (const auto n = Tidy(a->mod); n.size() > e.name.size()) e.name = n;
						for (const auto& x : rules) {
							if (std::ranges::find(e.rules, x) == e.rules.end()) e.rules.push_back(x);
						}
						continue;
					}
					seenBody[{ w, sig }] = out.size();
					Output e{ .w = w, .key = "m" + Md5(Lower(a->mod + "|body|" + std::to_string(w))), .name = Tidy(a->mod), .mod = a->mod, .rules = rules };
					for (const auto& [k, x] : S) {
						const auto way = w <= 9 ? std::optional(WayOf(k.substr(11, k.find('.') - 11))) : std::nullopt;
						e.from[k] = x->path;
						e.slots[k] = [&sk, k, way, path = x->path, look = looks.at(x->hash)](Texts& notes) { return MakeBody(sk, ReadBytes(path), k, look, way, notes); };
					}
					out.push_back(std::move(e));
				}
				a = b;
			}
			std::ranges::stable_sort(out, {}, [](const Output& e) { return std::pair(e.w, Lower(e.name)); });

			// 5. Write. The list comes last: until then the old one, or none, is what counts.
			fs::create_directories(o.out);
			Parallel(out.size(), o, p, 3, [&](std::size_t i) {
				auto&                 e = out[i];
				std::vector<ClipData> clips;
				for (const auto& [k, make] : e.slots) {
					auto c = make(e.fixed[k]);
					c.id = e.key + "_" + k;
					clips.push_back(std::move(c));
				}
				if (!WriteClips(o.out / (e.key + ".new"), sk, clips)) throw std::runtime_error("cannot write to " + Utf8(o.out));
			});
			const auto write = [&](const fs::path& a_file, const std::string& a_text) {
				std::ofstream os(a_file, std::ios::binary | std::ios::trunc);
				os.write(a_text.data(), static_cast<std::streamsize>(a_text.size()));
				os.flush();
				if (!os) throw std::runtime_error("cannot write to " + Utf8(o.out));
			};
			std::string text = stamp + "\n", report = "Every move in the imported sets, the file it was made from, and what was changed.\n";
			std::set<std::string> keys;
			// The game may be reading the old file at this moment
			const auto replace = [](const fs::path& a_from, const fs::path& a_to) {
				std::error_code e;
				for (int i = 0; i < 40; ++i) {
					fs::rename(a_from, a_to, e);
					if (!e) return;
					std::this_thread::sleep_for(std::chrono::milliseconds(50));
				}
				throw std::runtime_error("cannot replace " + Utf8(a_to));
			};
			fs::remove(list, ec);
			for (const auto& e : out) {
				replace(o.out / (e.key + ".new"), o.out / (e.key + ".tpcb"));
				keys.insert(e.key);
				Texts slots;
				report += "\n" + e.name + "  [" + e.mod + "]  " + e.key + "\n";
				for (const auto& [k, f] : e.from) {
					slots.push_back(k);
					report += "  " + k + " <- " + Utf8(f) + (e.fixed.at(k).empty() ? "" : "  (" + Join(e.fixed.at(k), "; ") + ")") + "\n";
				}
				text += e.key + "|" + std::to_string(e.w) + "|" + Esc(e.name) + "|" + Join(slots, " ") + "|" + Join(e.rules, ";") + "\n";
			}
			for (const auto& d : fs::directory_iterator(o.out)) {  // sets of packs that are gone. Only files this importer has written.
				const auto n = Utf8(d.path().filename());
				if (n.size() == 14 && n[0] == 'm' && n.ends_with(".tpcb") && !keys.contains(n.substr(0, 9))) fs::remove(d.path(), ec);
			}
			report += "\nRefused\n";
			for (const auto& [k, m] : M) {
				if (!m.error.empty()) report += "  " + Utf8(source.at(k)->path) + ": " + m.error + "\n";
			}
			write(o.out / "report.txt", report);
			// Every attack folder as it is, for playing exactly what the rules pick: name|L3=file,P1=file|rule
			std::string every = stamp + "\n";
			for (const auto& f : folders) {
				Texts moves;
				for (const auto& a : f.A) {
					// L3 light, P2 heavy, S1 out of a sprint, T1 heavy out of a sprint
					const char* k = a.kind == "attack" ? "L" : a.kind == "powerattack" ? "P" : !a.kind.starts_with("sprint") ? nullptr : Has(a.kind, "power") ? "T" : "S";
					if (k && *k == 'P' && a.n.size() == 1 && Has("abrl", a.n.c_str())) moves.push_back("P" + std::string(1, static_cast<char>(a.n[0] - 32)) + "=" + Esc(a.name));  // BFCO: heavy with a direction
					else if (k && (Digits(a.n) || (a.n.empty() && a.kind != "attack" && a.kind != "powerattack"))) moves.push_back(k + (a.n.empty() ? "1" : a.n) + "=" + Esc(a.name));
				}
				moves.insert(moves.end(), f.bash.begin(), f.bash.end());
				if (!moves.empty() && !f.cond->off) every += Esc(f.mod) + "|" + Join(moves, ",") + "|" + RuleText(f.dir, f.rel, *f.cond, f.A.front().name, 1, {}, 0, true) + "\n";
			}
			for (const auto& f : bashes) {
				const auto c = ReadConditions(f.dir, Leaf(f.rel));
				if (Lower(f.rel).starts_with("freeflowcombat") || c.off) continue;
				const auto part = Split(f.rel, "\\");
				every += Esc(!f.mod.empty() ? f.mod : part.size() > 1 ? part[1] : std::string("Loose files")) + "|" + Join(f.bash, ",") + "|" + RuleText(f.dir, f.rel, c, f.bashFile, 1, {}, 0, true) + "\n";
			}
			write(o.out / "attacks.new", every);
			replace(o.out / "attacks.new", o.out / "attacks.txt");
			write(o.out / "movesets.new", text);
			replace(o.out / "movesets.new", list);
			res.sets = static_cast<int>(out.size());
		}
	}

	std::pair<int, int> NextIn(const std::vector<std::uint8_t>& a_file)
	{
		std::pair<int, int> r{ 0, 0 };
		const auto          same = [&](std::size_t i, const char* w) {  // w in lower case
			for (; *w; ++w, ++i) {
				if (i >= a_file.size()) return std::size_t{ 0 };
				const auto c = a_file[i];
				if ((c >= 'A' && c <= 'Z' ? c + 32 : c) != static_cast<std::uint8_t>(*w)) return std::size_t{ 0 };
			}
			return i;
		};
		for (std::size_t i = 0; i + 12 < a_file.size(); ++i) {
			if ((a_file[i] | 32) != 'n') continue;
			for (const auto& [word, heavy] : { std::pair("nextattack|", false), std::pair("nextpowerattack|", true), std::pair("nextisattack", false), std::pair("nextispowerattack", true) }) {
				auto at = same(i, word);
				if (!at) continue;
				int n = 0;
				for (; at < a_file.size() && a_file[at] >= '0' && a_file[at] <= '9' && n < 100; ++at) n = n * 10 + (a_file[at] - '0');
				if (auto& to = heavy ? r.second : r.first; n > 0 && !to) to = n;
			}
		}
		return r;
	}

	FolderMoves MakeFolder(const std::vector<SkeletonBoneInfo>& a_bones, const fs::path& a_dir, const std::vector<std::pair<std::string, std::string>>& a_files, int a_weapon, bool a_plain, const std::function<bool(const std::string&)>& a_spell)
	{
		FolderMoves r;
		try {
			const auto                                                                    sk = MakeSkeleton(a_bones);
			std::map<std::pair<std::uint64_t, Group>, std::pair<std::size_t, std::string>> done;
			for (const auto& [name, file] : a_files) {
				FolderMove m{ .name = name };
				try {
					const std::string slot = name[0] == 'L' ? "l1" : Has("PHOCWE", std::string(1, name[0]).c_str()) ? "h1" : name[0] == 'S' ? "sprint" : name[0] == 'D' ? "dodge" : name[0] == 'J' ? "jump" : name[0] == 'K' ? "jumph" : "leap";
					const auto        b = ReadBytes(a_dir / Path(file));
					if (b.empty()) throw std::runtime_error("cannot be read");
					std::tie(m.light, m.heavy) = NextIn(b);
					Fnv h;
					h.Add(b.data(), b.size());
					const auto [it, fresh] = done.try_emplace({ h.h, GroupOf(slot) }, FolderMove::kNone, std::string{});
					if (fresh && name[0] == 'B') {
						auto c = MakeBash(sk, b, name, a_weapon, name == "BS", true);
						Unwind(sk, c);
						it->second.first = r.clips.size();
						r.clips.push_back(std::move(c));
						r.hashes.push_back(h.h);
					} else if (fresh) {
						// A heavy attack that is only the start of a charged one, and the parts that belong to it
						const auto says = [&](std::string_view a_mark) { return std::ranges::search(b, a_mark, [](std::uint8_t x, char y) { return (x | 32) == y; }).begin() != b.end(); };
						const bool draw = (name[0] == 'P' && says("chargedattack")) || ((name[0] == 'P' || name[0] == 'W') && says("chargestagestart"));
						const int  part = draw || name[0] == 'H' ? 1 : name[0] == 'O' ? 2 : 0;
						Attack     a;
						if (part) {
							a = FitAttack(sk, b, a_weapon, Group::kHeavy, false, Travel::kAsStated, { .step = true, .part = part });
							a.clip.weaponClass = static_cast<Sovereign::WeaponClassId>(a_weapon);
						}
						// Neither the game nor Precision is told of a blow, but a spell flies: that is the attack
						if (!part && a_spell && !says(" hitframe") && !says(" collision")) a = FitAttack(sk, b, a_weapon, GroupOf(slot), false, Travel::kAsStated, { .spell = &a_spell });
						if (!a.spell && (!part || (part == 2 && !a.error.empty()))) a = Fit(sk, b, a_weapon, GroupOf(slot), a_plain, true);
						if (a.error.empty()) {
							a.clip.category = CategoryOf(slot);
							Unwind(sk, a.clip);
							a.clip.id = name + (a.spell ? "_spell" : a.charge ? "_charge" : a.limb ? "_kick" : a.evades ? "_evade" : !a.step ? "" : draw ? "_draw" : part == 1 ? "_hold" : part == 2 ? "_cast" : "_step");
							it->second.first = r.clips.size();
							r.clips.push_back(std::move(a.clip));
							r.hashes.push_back(h.h);
						} else it->second.second = a.error;
					}
					m.clip = it->second.first;
					m.error = it->second.second;
				} catch (const std::exception& e) {
					m.error = e.what();
				}
				r.moves.push_back(std::move(m));
			}
		} catch (const std::exception&) {
		}
		return r;
	}

	Result Run(const Options& a_options, Progress& a_progress)
	{
		Result     r;
		const auto t0 = std::chrono::steady_clock::now();
		try {
			if (a_options.bones.empty()) throw std::runtime_error("no skeleton");
			Import(a_options, a_progress, r);
			r.ok = true;
		} catch (const std::exception& e) {
			r.error = e.what();
		}
		r.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
		return r;
	}
}
