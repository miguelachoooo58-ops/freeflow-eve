#pragma once

#include <algorithm>
#include <charconv>
#include <cmath>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// What the game itself knows about every creature's attacks: which clip an attack event plays, when the blow lands and how far the body has
// travelled by then. It stands in the two text files that every behaviour tool writes (animationdatasinglefile.txt and
// animationsetdatasinglefile.txt), so creatures added or changed by mods are in there too. No game code: tools/test_approach.cpp runs it offline.
namespace TPC::Sovereign
{
	struct Swing
	{
		float hit{ 0.70f };     // seconds from the start to the (first) blow
		float travel{ 0.0f };   // units the body has gone forward by then
		float length{ 1.60f };  // seconds until it can do something else
		bool  known{ false };
	};

	class CreatureAttacks
	{
	public:
		// Returns the number of attacks understood. Whatever cannot be read is left out: Find then says so.
		std::size_t Load(std::string_view a_clips, std::string_view a_sets)
		{
			_swings.clear();
			std::unordered_map<std::string, Project> projects;
			ReadClips(a_clips, projects);
			ReadSets(a_sets, projects);
			std::size_t n = 0;
			for (const auto& [_, events] : _swings) n += events.size();
			return n;
		}

		// a_model: the behaviour file of the race, "Actors\Troll\TrollProject.hkx"
		Swing Find(std::string_view a_model, std::string_view a_event) const
		{
			const auto p = _swings.find(Key(a_model));
			if (p == _swings.end()) return {};
			const auto e = p->second.find(Low(a_event));
			return e == p->second.end() ? Swing{} : e->second;
		}
		std::size_t Projects() const { return _swings.size(); }

	private:
		struct Clip
		{
			std::string motion;
			float       speed{ 1.0f }, hit{ -1.0f }, stop{ -1.0f };
		};
		struct Motion
		{
			float                                length{ 0.0f };
			std::vector<std::pair<float, float>> forward;  // time, y
		};
		struct Project
		{
			std::unordered_map<std::string, Clip>   clips;
			std::unordered_map<std::string, Motion> motions;
		};

		static std::string Low(std::string_view a_s)
		{
			std::string s(a_s);
			for (char& c : s) c = c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c;
			return s;
		}
		// File name without folder and ending
		static std::string Key(std::string_view a_path)
		{
			if (const auto s = a_path.find_last_of("\\/"); s != std::string_view::npos) a_path.remove_prefix(s + 1);
			if (const auto d = a_path.rfind('.'); d != std::string_view::npos) a_path = a_path.substr(0, d);
			return Low(a_path);
		}
		static float Number(std::string_view a_s)
		{
			float v = 0.0f;
			std::from_chars(a_s.data(), a_s.data() + a_s.size(), v);
			return std::isfinite(v) ? v : 0.0f;
		}

		class Lines
		{
		public:
			explicit Lines(std::string_view a_text)
			{
				if (a_text.starts_with("\xEF\xBB\xBF")) a_text.remove_prefix(3);
				while (!a_text.empty()) {
					const auto end = a_text.find('\n');
					auto       line = a_text.substr(0, end);
					while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.remove_suffix(1);
					while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
					_l.push_back(line);
					a_text.remove_prefix(end == std::string_view::npos ? a_text.size() : end + 1);
				}
			}
			std::string_view Next() { return at < _l.size() ? _l[at++] : (++at, std::string_view{}); }
			// A count that cannot be right ends the reading instead of running through the file
			std::size_t Count()
			{
				const auto s = Next();
				int        n = -1;
				const auto r = std::from_chars(s.data(), s.data() + s.size(), n);
				if (r.ec != std::errc{} || r.ptr != s.data() + s.size() || n < 0 || static_cast<std::size_t>(n) > _l.size()) {
					at = _l.size();
					return 0;
				}
				return static_cast<std::size_t>(n);
			}
			bool        Over() const { return at >= _l.size(); }
			std::size_t at{ 0 };

		private:
			std::vector<std::string_view> _l;
		};

		static void ReadClips(std::string_view a_text, std::unordered_map<std::string, Project>& a_out)
		{
			Lines                    f(a_text);
			std::vector<std::string> names(f.Count());
			for (auto& n : names) n = Key(f.Next());
			for (const auto& name : names) {
				if (f.Over()) return;
				Project     p;
				std::size_t size = f.Count(), end = f.at + size;
				f.Next();
				for (auto files = f.Count(); files > 0 && !f.Over(); --files) f.Next();
				const bool moves = f.Count() != 0;
				while (f.at < end && !f.Over()) {
					const auto clip = f.Next();
					if (clip.empty()) continue;
					Clip c;
					c.motion = f.Next();
					c.speed = std::max(0.05f, std::abs(Number(f.Next())));
					f.Next();
					f.Next();
					for (auto events = f.Count(); events > 0 && !f.Over(); --events) {
						const auto line = f.Next();
						const auto cut = line.find_last_of(": ");  // mods write all sorts of things here
						if (cut == std::string_view::npos) continue;
						const auto  what = Low(line.substr(0, cut));
						const float t = Number(line.substr(cut + 1));
						if (what == "hitframe" && (c.hit < 0.0f || t < c.hit)) c.hit = t;
						if (what == "attackstop" && (c.stop < 0.0f || t < c.stop)) c.stop = t;
					}
					p.clips[Low(clip)] = std::move(c);
				}
				f.at = end;
				if (moves) {
					size = f.Count();
					end = f.at + size;
					while (f.at < end && !f.Over()) {
						const auto id = f.Next();
						if (id.empty()) continue;
						Motion m;
						m.length = Number(f.Next());
						for (auto keys = f.Count(); keys > 0 && !f.Over(); --keys) {
							auto  line = f.Next();
							float v[4]{};
							for (float& x : v) {
								const auto gap = line.find(' ');
								x = Number(line.substr(0, gap));
								line.remove_prefix(gap == std::string_view::npos ? line.size() : gap + 1);
							}
							m.forward.emplace_back(v[0], v[2]);
						}
						for (auto keys = f.Count(); keys > 0 && !f.Over(); --keys) f.Next();
						p.motions[std::string(id)] = std::move(m);
					}
					f.at = end;
				}
				a_out[name] = std::move(p);
			}
		}

		void ReadSets(std::string_view a_text, const std::unordered_map<std::string, Project>& a_projects)
		{
			Lines                    f(a_text);
			std::vector<std::string> names(f.Count());
			for (auto& n : names) n = Key(f.Next());
			for (const auto& name : names) {
				const auto known = a_projects.find(name);
				const auto sets = f.Count();
				for (std::size_t i = 0; i < sets; ++i) f.Next();
				for (std::size_t i = 0; i < sets && !f.Over(); ++i) {
					f.Next();                                                             // V3
					for (auto n = f.Count(); n > 0 && !f.Over(); --n) f.Next();           // events that swap the set
					for (auto n = 3 * f.Count(); n > 0 && !f.Over(); --n) f.Next();       // conditions: name, least, most
					for (auto n = f.Count(); n > 0 && !f.Over(); --n) {
						const auto event = f.Next();
						f.Next();
						for (auto clips = f.Count(); clips > 0 && !f.Over(); --clips) {
							const auto clip = f.Next();
							if (known != a_projects.end()) Add(name, event, clip, known->second);
						}
					}
					for (auto n = 3 * f.Count(); n > 0 && !f.Over(); --n) f.Next();       // checksums of the files
				}
			}
		}

		// Several clips for one event are mostly the parts of one string: the first is the one it begins with
		void Add(const std::string& a_project, std::string_view a_event, std::string_view a_clip, const Project& a_from)
		{
			const auto c = a_from.clips.find(Low(a_clip));
			if (c == a_from.clips.end() || c->second.hit < 0.0f) return;
			const auto  m = a_from.motions.find(c->second.motion);
			const float speed = c->second.speed;
			Swing       s;
			s.known = true;
			s.hit = c->second.hit / speed;
			const float end = c->second.stop > c->second.hit ? c->second.stop : m != a_from.motions.end() ? m->second.length : c->second.hit + 0.6f;
			s.length = std::max(s.hit + 0.20f, end / speed);
			if (m != a_from.motions.end()) s.travel = Forward(m->second, c->second.hit);
			_swings[a_project].try_emplace(Low(a_event), s);
		}

		static float Forward(const Motion& a_m, float a_t)
		{
			float t0 = 0.0f, y0 = 0.0f;  // the first key is where it stands and is not written down
			for (const auto& [t, y] : a_m.forward) {
				if (t >= a_t) return y0 + (y - y0) * (a_t - t0) / std::max(1.0e-6f, t - t0);
				t0 = t;
				y0 = y;
			}
			return y0;
		}

		std::unordered_map<std::string, std::unordered_map<std::string, Swing>> _swings;
	};
}
