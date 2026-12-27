#include "sovereign/ClipForge.h"
#include "sovereign/HkxFile.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <numbers>
#include <sstream>
#include <stdexcept>

namespace TPC::Import
{
	using namespace Sovereign;

	namespace
	{
		constexpr double kRad = std::numbers::pi / 180.0, kDeg = 180.0 / std::numbers::pi;

		using V3 = std::array<double, 3>;
		using Q4 = std::array<double, 4>;
		using Row = std::vector<double>;

		V3     operator+(const V3& a, const V3& b) { return { a[0] + b[0], a[1] + b[1], a[2] + b[2] }; }
		V3     operator-(const V3& a, const V3& b) { return { a[0] - b[0], a[1] - b[1], a[2] - b[2] }; }
		V3     operator*(const V3& a, double k) { return { a[0] * k, a[1] * k, a[2] * k }; }
		double Dot(const V3& a, const V3& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
		double Len(const V3& a) { return std::sqrt(Dot(a, a)); }
		V3     Cross(const V3& a, const V3& b) { return { a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0] }; }

		Q4 Mul(const Q4& a, const Q4& b)
		{
			return { a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1], a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
				a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3], a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2] };
		}
		V3 Rotate(const Q4& q, const V3& v)
		{
			const V3 u{ q[0], q[1], q[2] }, t = Cross(u, v) * 2.0;
			return v + t * q[3] + Cross(u, t);
		}
		Q4   Rot(const BoneTransform& b) { return { b.rot[0], b.rot[1], b.rot[2], b.rot[3] }; }
		V3   Pos(const BoneTransform& b) { return { b.pos[0], b.pos[1], b.pos[2] }; }
		void SetRot(BoneTransform& b, const Q4& q)
		{
			for (int i = 0; i < 4; ++i) b.rot[i] = static_cast<float>(q[i]);
		}

		// Rotation vector (radians) from q0 to q1, in the frame of q0
		V3 Turn(const Q4& q0, const Q4& q1)
		{
			Q4 d = Mul({ -q0[0], -q0[1], -q0[2], q0[3] }, q1);
			if (d[3] < 0) d = { -d[0], -d[1], -d[2], -d[3] };
			const V3     v{ d[0], d[1], d[2] };
			const double n = Len(v);
			return v * (1.0 / std::max(n, 1e-9) * 2.0 * std::atan2(n, d[3]));
		}
		Q4 FromTurn(const V3& v)
		{
			const double a = Len(v), k = std::sin(a / 2) / std::max(a, 1e-9);
			return { v[0] * k, v[1] * k, v[2] * k, std::cos(a / 2) };
		}

		int    Round(double x) { return static_cast<int>(std::nearbyint(x)); }  // half to even
		double Percentile(Row x, double p)
		{
			if (x.empty()) return 0;
			std::ranges::sort(x);
			const double at = p / 100.0 * static_cast<double>(x.size() - 1);
			const auto   i = static_cast<std::size_t>(at);
			return i + 1 < x.size() ? x[i] + (x[i + 1] - x[i]) * (at - static_cast<double>(i)) : x.back();
		}
		double Interp(double x, const Row& xs, const Row& ys)
		{
			if (xs.empty()) return 0;
			if (x <= xs.front() && !(x == xs.front() && xs.size() > 1 && xs[1] == x)) return ys.front();
			if (x >= xs.back()) return ys.back();
			const auto i = static_cast<std::size_t>(std::upper_bound(xs.begin(), xs.end(), x) - xs.begin()) - 1;
			return ys[i] + (ys[i + 1] - ys[i]) / (xs[i + 1] - xs[i]) * (x - xs[i]);
		}
		double Gradient(const Row& x, std::size_t i)
		{
			if (x.size() < 2) return 0;
			return i == 0 ? x[1] - x[0] : i + 1 == x.size() ? x[i] - x[i - 1] : (x[i + 1] - x[i - 1]) / 2;
		}
		// Running mean over seven frames, the ends repeated
		Row Smooth(const Row& x)
		{
			Row        r(x.size());
			const auto n = static_cast<int>(x.size());
			for (int i = 0; i < n; ++i) {
				double s = 0;
				for (int k = -3; k <= 3; ++k) s += x[static_cast<std::size_t>(std::clamp(i + k, 0, n - 1))];
				r[static_cast<std::size_t>(i)] = s / 7;
			}
			return r;
		}
		double      Wrap(double a) { return a - 360.0 * std::floor((a + 180.0) / 360.0); }
		std::string Lower(std::string s)
		{
			for (char& c : s) c = c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c;
			return s;
		}
		template <class... A>
		std::string Fmt(const char* a_format, A... a)
		{
			char buf[160];
			std::snprintf(buf, sizeof(buf), a_format, a...);
			return buf;
		}

		// ---- a clip while it is being worked on ---------------------------------------------------------------------------------------
		struct Clip
		{
			int                                         nf{ 0 }, nb{ 0 }, weapon{ 0 };
			bool                                        charge{ false };
			double                                      dur{ 0 };
			std::vector<BoneTransform>                  fr, rm;
			std::vector<std::pair<double, std::string>> ann;

			BoneTransform&       At(int f, int b) { return fr[static_cast<std::size_t>(f) * nb + b]; }
			const BoneTransform& At(int f, int b) const { return fr[static_cast<std::size_t>(f) * nb + b]; }
		};

		struct Mixer
		{
			std::vector<std::pair<int, double>> at;  // for every new frame: old frame and how far towards the next
			Mixer(const Row& src, const Row& dst)
			{
				const int last = static_cast<int>(src.size()) - 2;
				for (double t : dst) {
					const int i = std::clamp(static_cast<int>(std::upper_bound(src.begin(), src.end(), t) - src.begin()) - 1, 0, std::max(last, 0));
					if (last < 0) at.emplace_back(0, 0.0);
					else at.emplace_back(i, std::clamp((t - src[i]) / std::max(src[i + 1] - src[i], 1e-9), 0.0, 1.0));
				}
			}
		};
		Q4 Nlerp(const Q4& a, Q4 b, double t)
		{
			if (a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3] < 0) b = { -b[0], -b[1], -b[2], -b[3] };
			Q4     q;
			double n = 0;
			for (int i = 0; i < 4; ++i) n += (q[i] = a[i] + (b[i] - a[i]) * t) * q[i];
			n = std::sqrt(n);
			for (double& x : q) x /= n > 1e-12 ? n : 1.0;
			return q;
		}

		void WayFromFeet(const Skeleton& sk, Clip& c);

		Clip Load(const Skeleton& sk, const std::vector<std::uint8_t>& a_file, Travel a_travel = Travel::kAsStated)
		{
			const auto a = ReadHkx(a_file);
			Clip       c;
			c.nb = static_cast<int>(sk.names.size());
			c.nf = std::max(2, Round(a.duration * 60) + 1);
			c.dur = (c.nf - 1) / 60.0;
			Row src(static_cast<std::size_t>(a.frames)), dst(static_cast<std::size_t>(c.nf));
			for (int i = 0; i < a.frames; ++i) src[i] = i * (a.duration / std::max(1, a.frames - 1));
			for (int i = 0; i < c.nf; ++i) dst[i] = std::min(i / 60.0, a.duration);
			const Mixer mix(src, dst);
			c.fr.resize(static_cast<std::size_t>(c.nf) * c.nb);
			for (int f = 0; f < c.nf; ++f) std::copy(sk.ref.begin(), sk.ref.end(), c.fr.begin() + static_cast<std::ptrdiff_t>(f) * c.nb);
			// The bank lists the bones in the order of the skeleton animations are made for, so track and bone have the same number
			const int       n = std::min(a.tracks, c.nb);
			std::vector<Q4> q(static_cast<std::size_t>(a.frames));
			for (int b = 0; b < n; ++b) {
				const auto old = [&](int f) { return static_cast<std::size_t>(f) * a.tracks + b; };
				for (int f = 0; f < a.frames; ++f) {
					q[f] = a.q[old(f)];
					if (f && q[f][0] * q[f - 1][0] + q[f][1] * q[f - 1][1] + q[f][2] * q[f - 1][2] + q[f][3] * q[f - 1][3] < 0) q[f] = { -q[f][0], -q[f][1], -q[f][2], -q[f][3] };
				}
				for (int f = 0; f < c.nf; ++f) {
					const auto [i, k] = mix.at[f];
					const int j = std::min(i + 1, a.frames - 1);
					auto&     o = c.At(f, b);
					const V3  t = a.t[old(i)] + (a.t[old(j)] - a.t[old(i)]) * k, s = a.s[old(i)] + (a.s[old(j)] - a.s[old(i)]) * k;
					for (int x = 0; x < 3; ++x) {
						o.pos[x] = static_cast<float>(t[x]);
						o.scale[x] = static_cast<float>(s[x]);
					}
					SetRot(o, Nlerp(q[i], q[j], k));
				}
			}
			for (const auto& x : c.fr) {
				for (int i = 0; i < 10; ++i) {
					if (!std::isfinite(reinterpret_cast<const float*>(&x)[i])) throw std::runtime_error("broken numbers");
				}
			}
			// Animation Motion Revolution: "animmotion x y z" and "animrotation deg" annotations are the way the body travels
			std::vector<std::array<double, 3>> mv{ { 0, 0, 0 } };
			std::vector<std::array<double, 2>> rt{ { 0, 0 } };
			for (const auto& [t, text] : a.annotations) {
				const auto               low = Lower(text);
				std::istringstream       is(text);
				std::vector<std::string> p;
				for (std::string w; is >> w;) p.push_back(w);
				const auto number = [](const std::string& s, double& v) {
					char* end = nullptr;
					v = std::strtod(s.c_str(), &end);
					return end != s.c_str() && !*end && std::isfinite(v);
				};
				double x = 0, y = 0;
				if (low.starts_with("animmotion ") && p.size() >= 3) {
					if (number(p[1], x) && number(p[2], y)) mv.push_back({ t, x, y });
				} else if (low.starts_with("animrotation ") && p.size() >= 2) {
					if (number(p[1], x)) rt.push_back({ t, x * kRad });
				}
			}
			std::ranges::sort(mv);
			std::ranges::sort(rt);
			const auto column = [](const auto& m, int k) {
				Row r;
				for (const auto& x : m) r.push_back(x[k]);
				return r;
			};
			const Row mt = column(mv, 0), mx = column(mv, 1), my = column(mv, 2), rtt = column(rt, 0), rr = column(rt, 1);
			c.rm.assign(static_cast<std::size_t>(c.nf), {});
			for (int f = 0; f < c.nf; ++f) {
				auto& r = c.rm[f];
				if (mv.size() > 1) {
					r.pos[0] = static_cast<float>(Interp(dst[f], mt, mx));
					r.pos[1] = static_cast<float>(Interp(dst[f], mt, my));
				}
				const double yaw = rt.size() > 1 ? Interp(dst[f], rtt, rr) : 0;
				r.rot[2] = static_cast<float>(-std::sin(yaw / 2));
				r.rot[3] = static_cast<float>(std::cos(yaw / 2));
			}
			c.ann = a.annotations;
			if (a_travel == Travel::kFromFeet && mv.size() < 2) WayFromFeet(sk, c);
			return c;
		}

		struct Track
		{
			std::vector<V3> p;
			std::vector<Q4> r;
		};
		// Where a bone really is, frame by frame
		Track World(const Skeleton& sk, const Clip& c, int a_bone)
		{
			std::vector<int> chain;
			for (int b = a_bone; b >= 0; b = sk.parent[b]) chain.insert(chain.begin(), b);
			Track t{ std::vector<V3>(static_cast<std::size_t>(c.nf)), std::vector<Q4>(static_cast<std::size_t>(c.nf)) };
			for (int f = 0; f < c.nf; ++f) {
				V3 p{ 0, 0, 0 };
				Q4 r{ 0, 0, 0, 1 };
				for (int b : chain) {
					p = p + Rotate(r, Pos(c.At(f, b)));
					r = Mul(r, Rot(c.At(f, b)));
				}
				t.p[f] = p;
				t.r[f] = r;
			}
			return t;
		}
		Track World(const Skeleton& sk, const Clip& c, const char* a_bone)
		{
			const int b = sk.Find(a_bone);
			if (b < 0) throw std::runtime_error("the skeleton lacks a bone");
			return World(sk, c, b);
		}

		void Cut(Clip& c, double t0, double t1)
		{
			const int a = std::max(0, Round(t0 * 60)), b = std::min(c.nf, Round(t1 * 60) + 1);
			if (b - a < 2) throw std::runtime_error("nothing left after cutting");
			c.fr = std::vector<BoneTransform>(c.fr.begin() + static_cast<std::ptrdiff_t>(a) * c.nb, c.fr.begin() + static_cast<std::ptrdiff_t>(b) * c.nb);
			c.rm = std::vector<BoneTransform>(c.rm.begin() + a, c.rm.begin() + b);
			const auto first = c.rm[0];
			for (auto& r : c.rm) {
				for (int i = 0; i < 3; ++i) r.pos[i] -= first.pos[i];
			}
			c.nf = b - a;
			c.dur = (c.nf - 1) / 60.0;
			for (auto& x : c.ann) x.first -= a / 60.0;
			std::erase_if(c.ann, [&](const auto& x) { return x.first > c.dur + 1e-6; });
			// What lies before the beginning may be a switch for the rest of the move
			for (auto& x : c.ann) x.first = std::max(x.first, 0.0);
		}

		// ---- feet ------------------------------------------------------------------------------------------------------------------------
		constexpr const char* kFeet[2] = { "npc l foot [lft ]", "npc r foot [rft ]" };
		constexpr const char* kToes[2] = { "npc l toe0 [ltoe]", "npc r toe0 [rtoe]" };

		struct Foot
		{
			Row               x, y, z;  // without the way the body travels
			double            low{ 0 };
			std::vector<bool> on;  // low and not rising or falling
		};
		std::array<Foot, 2> Feet(const Skeleton& sk, const Clip& c)
		{
			std::array<Foot, 2> out;
			for (int i = 0; i < 2; ++i) {
				const auto t = World(sk, c, sk.Find(kToes[i]) >= 0 ? kToes[i] : kFeet[i]);
				auto&      f = out[i];
				for (const auto& p : t.p) {
					f.x.push_back(p[0]);
					f.y.push_back(p[1]);
					f.z.push_back(p[2]);
				}
				f.low = Percentile(f.z, 8);
				for (std::size_t k = 0; k < f.z.size(); ++k) f.on.push_back(f.z[k] < f.low + 3.2 && std::abs(Gradient(f.z, k)) * 60 < 42);
			}
			return out;
		}

		// Of the four points of the feet, those that are low and neither rising nor falling stand on the ground. What they do relative to the body,
		// the body does the other way round relative to the ground.
		void WayFromFeet(const Skeleton& sk, Clip& c)
		{
			struct Point { Track t; double low; };
			std::vector<Point> P;
			for (const char* n : { kToes[0], kToes[1], kFeet[0], kFeet[1] }) {
				if (sk.Find(n) < 0) continue;
				Point p{ World(sk, c, n), 0 };
				Row   z;
				for (const auto& x : p.t.p) z.push_back(x[2]);
				p.low = Percentile(z, 8);
				P.push_back(std::move(p));
			}
			Row vx(static_cast<std::size_t>(c.nf)), vy = vx;
			for (int f = 0; f < c.nf; ++f) {
				const int a = std::max(0, f - 1), b = std::min(c.nf - 1, f + 1);
				double    w = 0, x = 0, y = 0;
				for (const auto& p : P) {
					const V3     v = (p.t.p[b] - p.t.p[a]) * (60.0 / std::max(1, b - a));
					const double k = std::exp(-std::max(p.t.p[f][2] - p.low, 0.0) / 1.2 - std::abs(v[2]) / 25);
					w += k;
					x -= k * v[0];
					y -= k * v[1];
				}
				vx[f] = w > .05 ? x / w : f ? vx[f - 1] * .97 : 0;  // both feet in the air: it goes on as it was
				vy[f] = w > .05 ? y / w : f ? vy[f - 1] * .97 : 0;
			}
			vx = Smooth(vx);
			vy = Smooth(vy);
			double x = 0, y = 0;
			for (int f = 0; f < c.nf; ++f) {
				if (f && std::hypot(vx[f], vy[f]) >= 12) {
					x += vx[f] / 60;
					y += vy[f] / 60;
				}
				c.rm[f].pos[0] = static_cast<float>(x);
				c.rm[f].pos[1] = static_cast<float>(y);
			}
		}

		// How much of the authored way keeps planted feet still; NaN if there is none
		double BestScale(const Skeleton& sk, const Clip& c)
		{
			Row rx, ry;
			for (const auto& r : c.rm) {
				rx.push_back(r.pos[0]);
				ry.push_back(r.pos[1]);
			}
			double num = 0, den = 0;
			for (const auto& f : Feet(sk, c)) {
				for (std::size_t k = 0; k < f.on.size(); ++k) {
					if (!f.on[k]) continue;
					const double gx = Gradient(rx, k), gy = Gradient(ry, k);
					num -= Gradient(f.x, k) * gx + Gradient(f.y, k) * gy;
					den += gx * gx + gy * gy;
				}
			}
			return den > 1e-6 ? num / den : std::numeric_limits<double>::quiet_NaN();
		}

		using Notes = std::vector<std::pair<double, std::string>>;

		// What the author has written into the file, for other plugins and for the pack's own rules. Without the way of the body, which is in the clip,
		// and the footsteps, which are looked for anew.
		void AddTheirs(Notes& a_to, const Clip& c)
		{
			for (const auto& [t, s] : c.ann) {
				const auto low = Lower(s);
				if (!s.empty() && s.size() < 400 && !low.starts_with("animmotion") && !low.starts_with("animrotation") && !low.starts_with("foot")) a_to.emplace_back(t, s);
			}
			std::ranges::stable_sort(a_to, {}, [](const auto& x) { return x.first; });
		}
		// When the author lets something happen, by the names the attack frameworks use. None: a_none
		double Marked(const Clip& c, double a_after, std::initializer_list<const char*> a_words, double a_none)
		{
			for (const auto& [t, s] : c.ann) {
				const auto low = Lower(s);
				if (t > a_after && (low.starts_with("mco_") || low.starts_with("bfco_")) && std::ranges::any_of(a_words, [&](const char* w) { return low.find(w) != std::string::npos; })) return t;
			}
			return a_none;
		}

		Notes FootPlants(const Skeleton& sk, const Clip& c)
		{
			Notes      ev;
			const auto feet = Feet(sk, c);
			for (int i = 0; i < 2; ++i) {
				bool up = false;
				for (int f = 0; f < c.nf; ++f) {
					if (feet[i].z[f] - feet[i].low > 5.0) up = true;
					else if (up && feet[i].on[f]) {
						ev.emplace_back(std::nearbyint(f / 60.0 * 1e4) / 1e4, i ? "FootRight" : "FootLeft");
						up = false;
					}
				}
			}
			std::ranges::sort(ev);
			return ev;
		}

		// TPC_Plant / TPC_Free: between them a foot stands still, so the runtime does not move the body. TPC_Air: both feet leave the ground before the blow.
		Notes GateNotes(const Skeleton& sk, const Clip& c, double a_impact)
		{
			std::vector<bool> on(static_cast<std::size_t>(c.nf), false);
			for (const char* n : kFeet) {
				const auto t = World(sk, c, n);
				Row        x, y, z;
				for (int f = 0; f < c.nf; ++f) {
					x.push_back(t.p[f][0] + c.rm[f].pos[0]);
					y.push_back(t.p[f][1] + c.rm[f].pos[1]);
					z.push_back(t.p[f][2]);
				}
				const double low = Percentile(z, 10) + 5;
				for (int f = 0; f < c.nf; ++f) {
					if (std::hypot(Gradient(x, f), Gradient(y, f)) * 60 < 45 && z[f] < low) on[f] = true;
				}
			}
			Notes      out;
			const auto l = World(sk, c, kToes[0]), r = World(sk, c, kToes[1]);
			Row        z;
			for (int f = 0; f < c.nf; ++f) z.push_back(std::min(l.p[f][2], r.p[f][2]));
			const double low = Percentile(z, 5);
			int          first = -1, n = 0;
			for (int f = 0; f < std::min(c.nf, static_cast<int>(a_impact * 60) + 1); ++f) {
				if (z[f] - low > 9) {
					if (first < 0) first = f;
					++n;
				}
			}
			if (n > 2) out.emplace_back(first / 60.0, "TPC_Air");
			int st = -1;
			for (int k = 0; k <= c.nf; ++k) {
				const bool now = k < c.nf && on[k];
				if (now && st < 0) st = k;
				if (!now && st >= 0) {
					if (k - st > 2) {
						out.emplace_back(st / 60.0, "TPC_Plant");
						out.emplace_back(k / 60.0, "TPC_Free");
					}
					st = -1;
				}
			}
			return out;
		}

		// ---- the blade -------------------------------------------------------------------------------------------------------------------
		constexpr double kBlade[8] = { 72, 72, 58, 38, 72, 98, 86, 9 };  // hilt to tip, by weapon class
		constexpr double kTargetRadius = 17, kTargetLow = 34, kTargetHigh = 112;
		constexpr double kReach[8] = { 90, 90, 85, 72, 85, 100, 95, 56 };       // comfortable reach; below it the attacker has to stand closer
		constexpr double kReachMin[8] = { 60, 60, 60, 52, 60, 60, 60, 50 };     // below this two bodies would have to stand inside each other
		constexpr double kFastest[8] = { 800, 800, 900, 600, 800, 1000, 900, 500 };  // units per second a weapon has to reach around the contact
		constexpr double kFastestShield = 300;  // in a charge the whole body comes along behind the shield: it need not be swung
		constexpr double kSlowest[4] = { .80, 1.20, 1.20, 1.20 }, kAim[4] = { .66, 1.02, .90, .95 };  // impact, seconds: at most / after shortening
		constexpr double kQuickest = .14;
		constexpr int    kTurnMax = 80;
		constexpr const char* kMovers[12] = { "npc spine1 [spn1]", "npc spine2 [spn2]", "npc r upperarm [ruar]", "npc r forearm [rlar]", "npc r hand [rhnd]", "npc l upperarm [luar]",
			"npc l forearm [llar]", "npc pelvis [pelv]", "npc l thigh [lthg]", "npc r thigh [rthg]", "npc l calf [lclf]", "npc r calf [rclf]" };

		struct Segment
		{
			std::vector<V3> p, q;
		};
		double Fastest(const Clip& c) { return c.charge ? kFastestShield : kFastest[c.weapon]; }

		std::vector<Segment> Effectors(const Skeleton& sk, const Clip& c)
		{
			std::vector<Segment> out;
			const auto           add = [&](const char* n, double from, double to) {
				const auto t = World(sk, c, n);
				Segment    s;
				for (int f = 0; f < c.nf; ++f) {
					const V3 way = Rotate(t.r[f], { 0, 1, 0 });
					s.p.push_back(t.p[f] + way * from);
					s.q.push_back(t.p[f] + way * to);
				}
				out.push_back(std::move(s));
			};
			const double len = kBlade[c.weapon];
			if (c.charge) add("shield", -16, 16);
			else if (c.weapon == 7) {
				add("npc r hand [rhnd]", 0, len);
				add("npc l hand [lhnd]", 0, len);
				add("npc r foot [rft ]", 0, 8);
				add("npc l foot [lft ]", 0, 8);
			} else {
				add("weapon", 0, len);
				if (c.weapon == 4) add("shield", 0, len);
			}
			return out;
		}
		Row Speed(const std::vector<Segment>& segs, int nf)
		{
			Row v(static_cast<std::size_t>(nf), 0.0);
			for (const auto& s : segs) {
				for (int f = 1; f + 1 < nf; ++f) v[f] = std::max(v[f], Len(s.q[f + 1] - s.q[f - 1]) * 30.0);
			}
			return v;
		}
		double Around(const Row& v, double t, int n = 5)
		{
			const int h = Round(t * 60);
			double    m = 0;
			for (int i = std::max(0, h - n); i < std::min(static_cast<int>(v.size()), h + n + 1); ++i) m = std::max(m, v[i]);
			return m;
		}
		// Distance of the blade from a standing target, per frame; below zero it touches
		double Gap(const V3& p1, const V3& q1, double x, double y)
		{
			const V3     p2{ x, y, kTargetLow }, d1 = q1 - p1, d2{ 0, 0, kTargetHigh - kTargetLow }, r = p1 - p2;
			const double a = Dot(d1, d1), e = Dot(d2, d2), f = Dot(r, d2), c = Dot(d1, r), b = Dot(d1, d2), den = a * e - b * b;
			double       s = den > 1e-6 ? std::clamp((b * f - c * e) / den, 0.0, 1.0) : 0.0;
			double       t = (b * s + f) / e;
			if (t < 0) s = std::clamp(-c / std::max(a, 1e-6), 0.0, 1.0);
			else if (t > 1) s = std::clamp((b - c) / std::max(a, 1e-6), 0.0, 1.0);
			t = std::clamp(t, 0.0, 1.0);
			return Len((p1 + d1 * s) - (p2 + d2 * t)) - kTargetRadius;
		}
		double Clearance(const std::vector<Segment>& segs, double yaw, double d, int f)
		{
			const double x = d * std::sin(yaw * kRad), y = d * std::cos(yaw * kRad);
			double       m = 1e9;
			for (const auto& s : segs) m = std::min(m, Gap(s.p[f], s.q[f], x, y));
			return m;
		}

		// The best plant distance and bearing: straight ahead if possible, early clean contact at blade speed
		std::optional<Blow> Strike(const Skeleton& sk, const Clip& c)
		{
			const auto segs = Effectors(sk, c);
			auto       v = Speed(segs, c.nf);
			for (int f = 0; f < std::min(6, c.nf); ++f) v[f] = 0;
			const double top = *std::ranges::max_element(v);
			std::optional<Blow> best;
			double              score = 0;
			for (int yaw = -30; yaw <= 30; yaw += 5) {
				double reach = 0;
				for (int d = 46; d < 178; d += 4) {
					for (int f = 0; f < c.nf; ++f) {
						if (v[f] > .38 * top && Clearance(segs, yaw, d, f) <= 0) {
							reach = d;
							break;
						}
					}
				}
				if (reach == 0) continue;
				const double s = std::min(reach, 136.0) - std::abs(yaw);
				if (!best || s > score) {
					score = s;
					best = Blow{ .yaw = static_cast<double>(yaw), .reach = reach };
				}
			}
			if (!best) return std::nullopt;
			const int w = c.weapon;
			best->plant = std::clamp(best->reach - (w == 5 || w == 6 ? 22 : w != 7 ? 18 : 8), w != 7 ? 58.0 : 46.0, 118.0);
			int d = 46;
			for (int k = 46; k < 178; k += 4) {
				if (std::abs(k - best->plant) < std::abs(d - best->plant)) d = k;
			}
			int hit = -1;
			for (int f = 0; f < c.nf && hit < 0; ++f) {
				if (v[f] > .38 * top && Clearance(segs, best->yaw, d, f) <= 0) hit = f;
			}
			if (hit < 0) return std::nullopt;
			int a = hit, b = hit;
			while (a > 2 && v[a - 1] > .30 * top) --a;
			while (b < c.nf - 2 && v[b + 1] > .30 * top) ++b;
			best->hit = hit / 60.0;
			best->start = a / 60.0;
			best->a0 = std::max(a / 60.0, best->hit - .09);
			best->a1 = std::min(std::max(b / 60.0, best->hit + .05), best->hit + .16);
			return best;
		}

		// The pass of the blade that is the blow: near the author's hit mark, straight ahead, far reaching
		std::optional<Blow> FindBlow(const Skeleton& sk, const Clip& c, Group a_group, const Row& marks)
		{
			const auto segs = Effectors(sk, c);
			const auto v = Speed(segs, c.nf);
			if (c.nf < 12) return std::nullopt;
			const double top = *std::max_element(v.begin() + 6, v.end());
			if (top < 60) return std::nullopt;
			std::vector<bool> fast(static_cast<std::size_t>(c.nf));
			for (int f = 2; f < c.nf; ++f) fast[f] = v[f] > .22 * top && Around(v, f / 60.0) >= Fastest(c);
			struct Event { int yaw, d; double t; };
			std::vector<Event> E;
			for (int yaw = -kTurnMax; yaw <= kTurnMax; yaw += 10) {
				for (int d = 46; d < 178; d += 6) {
					int last = -99;
					for (int f = 0; f < c.nf; ++f) {
						if (!fast[f] || Clearance(segs, yaw, d, f) > 0) continue;
						if (f - last > 3) E.push_back({ yaw, d, f / 60.0 });
						last = f;
					}
				}
			}
			const Event* best = nullptr;
			double       score = 0, reach = 0;
			const auto   same = [](const Event& a, const Event& b) { return a.yaw == b.yaw && std::abs(a.t - b.t) <= .10; };
			for (const auto& e : E) {
				double r = 0;
				for (const auto& x : E) {
					if (same(x, e)) r = std::max(r, static_cast<double>(x.d));
				}
				double s = std::min(r, 125.0) * .6 - std::abs(e.yaw) * .45 - 25 * std::max(0.0, e.t - kSlowest[static_cast<int>(a_group)]) - (e.t < kQuickest ? 40 : 0) + 25 * std::min(1.0, Around(v, e.t) / top);
				if (!marks.empty()) {
					double off = .5;
					for (double m : marks) off = std::min(off, std::abs(e.t - m));
					s -= 110 * off;
				}
				if (!best || s > score) {
					best = &e;
					score = s;
					reach = r;
				}
			}
			if (!best) return std::nullopt;
			const int    w = c.weapon;
			const double margin = w == 5 || w == 6 ? 22 : w != 7 ? 18 : 8, lo = w == 7 ? 46 : 58;
			Blow         m{ .yaw = static_cast<double>(best->yaw), .reach = reach };
			m.plant = reach >= lo + 6 ? std::clamp(reach - margin, lo, 118.0) : std::max(44.0, reach - 8);
			const Event* row = nullptr;
			for (const auto& x : E) {
				if (same(x, *best) && (!row || std::abs(x.d - m.plant) < std::abs(row->d - m.plant))) row = &x;
			}
			const int hit = Round(row->t * 60);
			double    gap = 1e9;
			for (int f = std::max(0, hit - 4); f < std::min(c.nf, hit + 7); ++f) gap = std::min(gap, Clearance(segs, m.yaw, m.plant, f));
			if (gap > -1) m.plant = row->d;  // a blade does not pass through every distance
			double t2 = 0;
			for (int f = std::max(0, hit - 9); f < std::min(c.nf, hit + 10); ++f) t2 = std::max(t2, v[f]);
			int a = hit, b = hit;
			while (a > 2 && v[a - 1] > .30 * t2 && hit - a < 21) --a;
			while (b < c.nf - 2 && v[b + 1] > .30 * t2) ++b;
			m.hit = hit / 60.0;
			a = std::max(0, std::min(a, hit - 5));
			m.start = a / 60.0;
			m.a0 = std::max(a / 60.0, m.hit - .09);
			m.a1 = std::min(std::max(b / 60.0, m.hit + .05), m.hit + .16);
			return m;
		}

		// ---- the repairs -----------------------------------------------------------------------------------------------------------------
		// The bearing of the blow goes into the body during the wind-up. Afterwards it lands straight ahead.
		void TurnBody(const Skeleton& sk, Clip& c, Blow& m)
		{
			const double b = std::max(m.start, m.hit - .05);
			for (int f = 0; f < c.nf; ++f) {
				const double x = std::clamp(f / 60.0 / std::max(b, .05), 0.0, 1.0), a = m.yaw * kRad * x * x * (3 - 2 * x), co = std::cos(a), si = std::sin(a);
				for (int i = 0; i < c.nb; ++i) {
					if (sk.parent[i] < 0 || sk.parent[sk.parent[i]] >= 0) continue;  // everything that hangs on the root
					auto&       o = c.At(f, i);
					const float px = o.pos[0], py = o.pos[1];
					o.pos[0] = static_cast<float>(co * px - si * py);
					o.pos[1] = static_cast<float>(si * px + co * py);
					SetRot(o, Mul({ 0, 0, std::sin(a / 2), std::cos(a / 2) }, Rot(o)));
				}
			}
			m.yaw = 0;
		}

		// src: for every new frame the old time it shows, rising
		void Remap(Clip& c, Blow& m, Row src)
		{
			if (src.size() < 2) throw std::runtime_error("nothing left after shortening");
			Row old, now;
			for (int f = 0; f < c.nf; ++f) old.push_back(f / 60.0);
			for (std::size_t i = 0; i < src.size(); ++i) {
				src[i] = std::clamp(src[i], 0.0, old.back());
				now.push_back(static_cast<double>(i) / 60.0);
			}
			const Mixer mix(old, src);
			const auto  blend = [](const BoneTransform& a, const BoneTransform& b, double k) {
				BoneTransform o;
				for (int i = 0; i < 3; ++i) {
					o.pos[i] = static_cast<float>(a.pos[i] + (static_cast<double>(b.pos[i]) - a.pos[i]) * k);
					o.scale[i] = static_cast<float>(a.scale[i] + (static_cast<double>(b.scale[i]) - a.scale[i]) * k);
				}
				SetRot(o, Nlerp(Rot(a), Rot(b), k));
				return o;
			};
			std::vector<BoneTransform> fr(src.size() * c.nb), rm(src.size());
			for (std::size_t f = 0; f < src.size(); ++f) {
				const auto [i, k] = mix.at[f];
				for (int b = 0; b < c.nb; ++b) fr[f * c.nb + b] = blend(c.At(i, b), c.At(i + 1, b), k);
				rm[f] = blend(c.rm[i], c.rm[i + 1], k);
			}
			const auto first = rm[0];
			for (auto& r : rm) {
				for (int i = 0; i < 3; ++i) r.pos[i] -= first.pos[i];
			}
			c.fr = std::move(fr);
			c.rm = std::move(rm);
			c.nf = static_cast<int>(src.size());
			c.dur = (c.nf - 1) / 60.0;
			Notes ann;
			for (const auto& [t, s] : c.ann) {
				ann.emplace_back(t >= src[0] ? Interp(t, src, now) : 0.0, s);
			}
			c.ann = std::move(ann);
			for (double* t : { &m.start, &m.a0, &m.a1, &m.hit }) *t = Interp(*t, src, now);
		}

		// The wind-up gets shorter where the body hardly moves; quick parts keep their speed. -> how much of the start had to go
		double Shorten(const Skeleton& sk, Clip& c, Blow& m, double a_goal)
		{
			const int    n = std::max(6, static_cast<int>(m.start * 60));
			const double room = std::max(.18, a_goal - (m.hit - n / 60.0));
			Row          mv;
			for (int f = 0; f < n; ++f) {
				double s = 0;
				int    k = 0;
				for (const char* b : kMovers) {
					const int i = sk.Find(b);
					if (i < 0) continue;
					s += Len(Turn(Rot(c.At(f, i)), Rot(c.At(f + 1, i)))) * kDeg;
					++k;
				}
				mv.push_back(s / std::max(k, 1) * 60);
			}
			mv = Smooth(mv);
			const double cap = std::max(1.5 * Percentile(mv, 85), 60.0);
			const auto   rate = [&](double k, int i) { return std::clamp(k / std::max(mv[i], 1e-3), 1.0, 5.0); };
			const auto   lasts = [&](double k) {
				double s = 0;
				for (int i = 0; i < n; ++i) s += 1 / rate(k, i);
				return s / 60;
			};
			int    first = 0;
			double k = cap;
			if (lasts(cap) > room) {  // even with every hold gone it is too long: begin later, at the calmest pose nearby
				Row    left(static_cast<std::size_t>(n));
				double s = 0;
				for (int i = n - 1; i >= 0; --i) left[i] = (s += 1 / rate(cap, i)) / 60;
				int calm = -1, close = 0;
				for (int i = 0; i < n; ++i) {
					if (left[i] <= room && left[i] >= room * .7 && (calm < 0 || mv[i] < mv[calm])) calm = i;
					if (std::abs(left[i] - room) < std::abs(left[close] - room)) close = i;
				}
				first = calm >= 0 ? calm : close;
			} else {
				double lo = 0, hi = cap;
				for (int i = 0; i < 30; ++i) {
					k = (lo + hi) / 2;
					(lasts(k) > room ? lo : hi) = k;
				}
			}
			Row r;
			for (int i = 0; i < n; ++i) r.push_back(rate(k, i));
			r = Smooth(r);
			Row    tNew{ 0.0 }, tOld{ first / 60.0 };
			double s = 0;
			for (int i = first; i < n; ++i) {
				tNew.push_back((s += 1 / r[i]) / 60);
				tOld.push_back((i + 1) / 60.0);
			}
			const double end = tNew.back() + (c.dur - n / 60.0);
			Row          src;
			for (int i = 0; i / 60.0 < end + 1e-6; ++i) {
				const double g = i / 60.0;
				src.push_back(g <= tNew.back() ? Interp(g, tNew, tOld) : n / 60.0 + g - tNew.back());
			}
			Remap(c, m, std::move(src));
			return first / 60.0;
		}

		// Frames before the first: joints run back along the way the swing is about to go, slowing down
		void PullBack(const Skeleton& sk, Clip& c, Blow& m)
		{
			constexpr double tau = .06, most = 35;
			constexpr int    n = 8;
			constexpr const char* kLegs[] = { "thigh", "calf", "foot", "toe", "root", "com ", "pelvis", "camera", "skirt" };
			std::vector<BoneTransform> pre(static_cast<std::size_t>(n) * c.nb);
			for (int b = 0; b < c.nb; ++b) {
				const auto low = Lower(sk.names[b]);
				const auto f0 = c.At(0, b), f1 = c.At(std::min(3, c.nf - 1), b);
				V3         w = Turn(Rot(f0), Rot(f1)) * (1 / .05);
				if (std::ranges::any_of(kLegs, [&](const char* k) { return low.find(k) != std::string::npos; })) w = { 0, 0, 0 };
				w = w * std::min(1.0, most / std::max(Len(w) * kDeg * tau, 1e-6));
				for (int i = 0; i < n; ++i) {
					auto& o = pre[static_cast<std::size_t>(i) * c.nb + b] = f0;
					SetRot(o, Mul(Rot(f0), FromTurn(w * (-tau * (1 - std::exp(-(n - i) / 60.0 / tau))))));
				}
			}
			c.fr.insert(c.fr.begin(), pre.begin(), pre.end());
			c.rm.insert(c.rm.begin(), n, BoneTransform(c.rm[0]));
			c.nf += n;
			c.dur += n / 60.0;
			for (auto& a : c.ann) a.first += n / 60.0;
			for (double* t : { &m.start, &m.a0, &m.a1, &m.hit }) *t += n / 60.0;
		}

		ClipData Finish(Clip&& c, const Notes& a_notes)
		{
			ClipData d;
			d.numFrames = static_cast<std::uint32_t>(c.nf);
			d.duration = static_cast<float>(c.dur);
			d.weaponClass = static_cast<WeaponClassId>(c.weapon);
			d.totalForwardDisp = c.rm.back().pos[1];
			d.totalLateralDisp = c.rm.back().pos[0];
			for (const auto& [t, s] : a_notes) d.annotations.push_back({ static_cast<float>(t), s });
			d.rootMotion = std::move(c.rm);
			d.frames = std::move(c.fr);
			return d;
		}

		Attack Fit(const Skeleton& sk, const std::vector<std::uint8_t>& a_file, int w, Group g, bool a_charge, Travel a_travel, Style a_style)
		{
			Attack     out;
			const auto refuse = [&](const char* why) {
				out.error = why;
				return out;
			};
			auto c = Load(sk, a_file, a_travel);
			if (a_style.step) {
				const int part = a_style.part;
				double    next = part == 1 ? c.dur : Marked(c, .05, { "winopen", "winstart" }, 0);
				if ((part == 2 || a_style.asMade) && (next <= 0 || (a_style.asMade && next > c.dur - .05))) next = Marked(c, .05, { "recovery" }, .7 * c.dur);
				const bool hits = std::ranges::any_of(c.ann, [](const auto& a) { return Lower(a.second).starts_with("hitframe"); });
				if (part != 1 && ((hits && !a_style.asMade) || next <= 0 || next > c.dur - .05)) return refuse("no blow with this weapon: a pose");
				const double shut = Marked(c, next, { "winclose", "winend" }, 0), over = Marked(c, next, { "recovery" }, 0);
				if (!part) Cut(c, 0, std::min(c.dur, std::max({ next + .6, shut + .3, over + .3 })));
				auto notes = FootPlants(sk, c);
				if (a_travel == Travel::kAsStated) AddTheirs(notes, c);
				out.step = true;
				out.evades = !part && std::ranges::any_of(c.ann, [](const auto& a) { return Lower(a.second).find("dodge") != std::string::npos; });
				const double dur = c.dur;
				auto&        d = out.clip = Finish(std::move(c), notes);
				d.impactTime = d.activeStart = d.activeEnd = static_cast<float>(next);
				d.strikeStart = static_cast<float>(part == 1 ? dur : std::max(.02, next - .10));  // whoever charges can still dodge
				d.cancelStart = static_cast<float>(next);
				d.recoveryEnd = static_cast<float>(part == 1 ? dur : std::clamp(over > 0 ? over : shut > 0 ? shut : next + .5, std::min(dur, next + .05), dur));
				d.idealStrikeDist = 90;
				d.maxReach = d.refBlade = d.strikeYawDeg = 0;
				return out;
			}
			if (a_style.spell) {
				double at = -1, last = 0;
				for (const auto& [t, s] : c.ann) {
					const auto low = Lower(s);
					if (low.starts_with("hitframe") || low.starts_with("collision")) return refuse("strikes as well");
					if (!(*a_style.spell)(s)) continue;
					if (at < 0) at = t;
					last = std::max(last, t);
				}
				if (at < 0 || at > c.dur - .10) return refuse("no spell");
				c.weapon = w;
				at = std::max(at, .06);
				const double next = Marked(c, at, { "winopen", "winstart" }, 0), shut = Marked(c, at, { "winclose", "winend" }, 0), over = Marked(c, at, { "recovery" }, 0);
				Cut(c, 0, std::min(c.dur, std::max({ last + .6, next + .6, shut + .3, over + .3 })));
				auto notes = FootPlants(sk, c);
				if (a_travel == Travel::kAsStated) AddTheirs(notes, c);
				out.spell = true;
				const double dur = c.dur;
				auto&        d = out.clip = Finish(std::move(c), notes);
				d.impactTime = d.activeStart = d.activeEnd = static_cast<float>(at);
				d.strikeStart = static_cast<float>(std::max(.02, at - .10));
				d.cancelStart = static_cast<float>(std::max(at + .05, std::min(next > 0 ? next : last + .25, dur - .02)));
				d.recoveryEnd = static_cast<float>(std::clamp(over > 0 ? over : shut > 0 ? shut : last + .6, std::min<double>(dur, d.cancelStart + .05), dur));
				d.idealStrikeDist = 90;
				d.maxReach = d.refBlade = d.strikeYawDeg = 0;
				return out;
			}
			c.weapon = w;
			c.charge = out.charge = a_charge;
			out.limb = a_style.limb;
			if (a_style.limb) c.weapon = w = 7;
			auto&        fixed = out.fixed;
			const double slowest = a_style.plain ? 6.0 : kSlowest[static_cast<int>(g)], quickest = a_style.plain ? .04 : kQuickest;
			Row          marks;
			for (const auto& [t, s] : c.ann) {
				if (Lower(s).starts_with("hitframe")) marks.push_back(std::nearbyint(t * 100) / 100);
			}
			const auto away = [&](double t, double none) {
				double d = none;
				for (double x : marks) d = std::min(d, std::abs(t - x));
				return d;
			};
			if (a_style.limb && marks.empty()) return refuse("no blow with this weapon: a pose");
			auto         m = Strike(sk, c);
			if (a_style.trust) {
				const auto at = std::ranges::find_if(marks, [](double t) { return t >= .04; });
				if (at == marks.end() || *at > c.dur - .05) return refuse("no blow with this weapon: a pose");
				m = Blow{ .yaw = 0, .reach = 112, .plant = 78, .hit = *at, .start = std::max(.02, *at - .14), .a0 = std::max(.02, *at - .06), .a1 = std::min(c.dur, *at + .08) };
				if (m->hit > slowest) Shorten(sk, c, *m, kAim[static_cast<int>(g)]);
				else if (m->hit < quickest) PullBack(sk, c, *m);
				if (m->hit < quickest || m->hit > slowest + .05) return refuse("wind-up cannot be brought into range");
			}
			if (a_style.asMade) {
				const bool moves = m && Around(Speed(Effectors(sk, c), c.nf), m->hit) >= Fastest(c);
				if (const auto e = moves ? std::nullopt : FindBlow(sk, c, g, marks)) m = e;
				else if (!moves) return refuse("no blow with this weapon: a pose");
				m->hit = std::clamp(m->hit, .06, std::max(.06, c.dur - .06));
				m->yaw = std::clamp(m->yaw, -45.0, 45.0);
				m->plant = std::clamp(std::min(m->plant, .8 * m->reach), 45.0, 118.0);
			}
			const double off = m ? away(m->hit, marks.empty() ? 0.0 : 1e9) : 9;
			const bool   swings = m && Around(Speed(Effectors(sk, c), c.nf), m->hit) >= Fastest(c);
			const bool   fine = swings && m->hit >= quickest && m->hit <= slowest && std::abs(m->yaw) <= 20 && m->reach >= kReach[w];
			if (!a_style.trust && !a_style.asMade && (!fine || off > .20)) {
				const auto e = FindBlow(sk, c, g, marks);
				if (!e && !swings) return refuse("no blow with this weapon: a kick, a shield blow or a pose");
				if (e && (!fine || (away(e->hit, marks.empty() ? 9.0 : 1e9) < .08 && e->reach >= kReach[w] && std::abs(e->yaw) <= 20))) {
					if (m && std::abs(e->hit - m->hit) > .08) fixed.push_back(Fmt("blow at %.2f s, not %.2f", e->hit, m->hit));
					m = e;
				}
				if (m->reach < kReachMin[w]) return refuse("reaches too short even at arm's length");
				if (std::abs(m->yaw) > 20) {
					fixed.push_back(Fmt("turned %.0f deg", std::abs(m->yaw)));
					out.turned = std::abs(m->yaw);
					TurnBody(sk, c, *m);
				}
				if (m->hit > slowest) {
					const double was = m->hit, later = Shorten(sk, c, *m, kAim[static_cast<int>(g)]);
					fixed.push_back(Fmt("wind-up %.2f -> %.2f s", was, m->hit) + (later > .03 ? Fmt(", starts %.2f s in", later) : ""));
				} else if (m->hit < quickest) {
					fixed.push_back("pull back added");
					PullBack(sk, c, *m);
				}
				if (m->reach < kReach[w]) fixed.push_back(Fmt("stands closer (%.0f)", m->plant));
				const auto segs = Effectors(sk, c);
				const int  h = Round(m->hit * 60);
				double     gap = 1e9;
				for (int f = std::max(0, h - 5); f < std::min(c.nf, h + 8); ++f) gap = std::min(gap, Clearance(segs, m->yaw, m->plant, f));
				if (gap > 0) return refuse("does not land after the repair");
				if (Around(Speed(segs, c.nf), m->hit) < .9 * Fastest(c)) return refuse("the weapon hardly moves at the contact");
				if (m->hit < quickest || m->hit > slowest + .05) return refuse("wind-up cannot be brought into range");
			}
			if (a_style.limb && !a_style.trust && away(m->hit, 9.0) > .15) return refuse("no blow with this weapon: a pose");
			// Where the author lets the next attack in, and where the move is over
			const double shut = Marked(c, m->hit, { "winclose", "winend" }, 0), over = Marked(c, m->hit + .1, { "recovery" }, 0), open = Marked(c, m->hit, { "winopen", "winstart" }, 0);
			// Later cuts of the same animation must survive the trimming
			double lastCut = 0;
			for (const auto& [t, s] : c.ann) {
				if (Lower(s).starts_with("hitframe")) lastCut = std::max(lastCut, static_cast<double>(t));
			}
			const bool severalCuts = lastCut > m->hit + .2;
			const double keep = severalCuts ? lastCut + .45 : 0.0;
			Cut(c, 0, std::min(c.dur, std::max(keep, a_style.plain ? std::max({ m->hit + .95, shut + .3, over + .3 }) : m->hit + .95)));
			if (!a_style.plain) {
				for (auto& r : c.rm) {
					r.pos[0] *= .4f;
					r.pos[1] *= .75f;
				}
			}
			auto notes = FootPlants(sk, c);
			if (g != Group::kCounter) {
				const auto gates = GateNotes(sk, c, m->hit);
				notes.insert(notes.end(), gates.begin(), gates.end());
				std::ranges::sort(notes);
			}
			if (a_travel == Travel::kAsStated) AddTheirs(notes, c);
			const double dur = c.dur;
			auto&        d = out.clip = Finish(std::move(c), notes);
			d.strikeStart = static_cast<float>(m->start);
			d.activeStart = static_cast<float>(m->a0);
			d.activeEnd = static_cast<float>(m->a1);
			d.cancelStart = static_cast<float>(m->hit + .12);
			d.recoveryEnd = static_cast<float>(std::min(dur, m->hit + (g == Group::kHeavy || g == Group::kRun ? .46 : .32)));
			if (a_style.plain) {
				d.cancelStart = static_cast<float>(std::max(m->hit + .05, open > 0 ? std::min(open, dur - .05) : m->hit + .20));
				d.recoveryEnd = static_cast<float>(std::clamp(over > 0 ? over : shut > 0 ? shut : m->hit + .75, std::min<double>(dur, d.cancelStart + .05), dur));
			}
			if (severalCuts) d.recoveryEnd = static_cast<float>(std::max<double>(d.recoveryEnd, std::min(dur, lastCut + .30)));
			d.idealStrikeDist = static_cast<float>(m->plant);
			d.impactTime = static_cast<float>(m->hit);
			d.maxReach = static_cast<float>(m->reach);
			d.refBlade = a_style.limb ? 0.0f : static_cast<float>(kBlade[w]);  // 0: it is not the weapon that lands the blow
			d.strikeYawDeg = static_cast<float>(m->yaw);
			out.blow = *m;
			return out;
		}

		template <class T>
		void Put(std::string& o, const T& v)
		{
			o.append(reinterpret_cast<const char*>(&v), sizeof(T));
		}
		void PutText(std::string& o, const std::string& s)
		{
			Put(o, static_cast<std::uint16_t>(s.size()));
			o += s;
		}
	}

	Skeleton MakeSkeleton(const std::vector<SkeletonBoneInfo>& a_bones)
	{
		Skeleton s;
		for (const auto& b : a_bones) {
			s.index[Lower(b.name)] = static_cast<int>(s.names.size());
			// A parent always comes before its children; anything else counts as a root
			s.parent.push_back(b.parentIndex >= 0 && b.parentIndex < static_cast<int>(s.names.size()) ? b.parentIndex : -1);
			s.names.push_back(b.name);
			s.ref.push_back(b.refPose);
		}
		return s;
	}

	Attack FitAttack(const Skeleton& a_sk, const std::vector<std::uint8_t>& a_file, int a_weapon, Group a_group, bool a_charge, Travel a_travel, Style a_style)
	{
		try {
			return Fit(a_sk, a_file, std::clamp(a_weapon, 1, 7), a_group, a_charge, a_travel, a_style);
		} catch (const std::exception& e) {
			Attack a;
			a.error = std::string("cannot be read (") + e.what() + ")";
			return a;
		}
	}

	Look LookAtBody(const Skeleton& a_sk, const std::vector<std::uint8_t>& a_file, Travel a_travel)
	{
		Look o;
		try {
			const auto c = Load(a_sk, a_file, a_travel);
			if (c.nf < 10) {
				o.error = "only a pose";
				return o;
			}
			const auto pel = World(a_sk, c, "npc pelvis [pelv]"), head = World(a_sk, c, "npc head [head]");
			o.dur = c.dur;
			o.upmin = o.headmin = 1e9;
			Row travel;
			int i = 0;
			for (int f = 0; f < c.nf; ++f) {
				const V3 up = head.p[f] - pel.p[f];
				o.upmin = std::min(o.upmin, up[2] / std::max(Len(up), 1.0));
				o.headmin = std::min(o.headmin, head.p[f][2]);
				travel.push_back(std::hypot(c.rm[f].pos[0] - c.rm[0].pos[0], c.rm[f].pos[1] - c.rm[0].pos[1]));
				if (travel[f] > travel[i]) i = f;
			}
			o.travel = travel[i];
			o.ang = std::atan2(c.rm[i].pos[0], c.rm[i].pos[1]) * kDeg;
			for (int f = c.nf - 1; f >= 0; --f) {
				if (travel[f] > .06 * std::max(o.travel, 1.0)) o.go = f / 60.0;
				if (travel[f] >= .95 * o.travel) o.done = f / 60.0;
			}
			const auto left = World(a_sk, c, "npc l hand [lhnd]"), right = World(a_sk, c, "npc r hand [rhnd]");
			const int  n = std::min(c.nf, 36);
			for (int f = 0; f < n; ++f) o.hands += Len(left.p[f] - right.p[f]) / n;
		} catch (const std::exception& e) {
			o.error = std::string("cannot be read (") + e.what() + ")";
		}
		return o;
	}

	ClipData MakeBody(const Skeleton& a_sk, const std::vector<std::uint8_t>& a_file, const std::string& a_slot, const Look& m, std::optional<double> a_way, std::vector<std::string>& a_notes, Travel a_travel)
	{
		auto   c = Load(a_sk, a_file, a_travel);
		double scale = 1, t0 = 0, t1 = 0;
		int    cat = 0;
		if (a_slot.starts_with("dodge")) {
			const bool   roll = a_slot.find("_roll_") != std::string::npos;
			const double way = a_way.value_or(0.0);
			double       go = m.go, done = m.done;
			if (m.travel < 40) {  // TK Dodge and its kin leave the travelling to their own behaviour files
				const double sec = std::min(roll ? .55 : .45, c.dur - .1);
				double       end = (c.nf - 1) / 60.0;
				bool         there = false;
				for (int f = 0; f < c.nf; ++f) {
					const double x = std::clamp((f / 60.0 - .05) / sec, 0.0, 1.0), y = 220.0 * (1 - std::pow(1 - x, 2.2));
					c.rm[f].pos[0] = static_cast<float>(y * std::sin(way * kRad));
					c.rm[f].pos[1] = static_cast<float>(y * std::cos(way * kRad));
					if (x >= .95 && !there) {
						there = true;
						end = f / 60.0;
					}
				}
				a_notes.push_back("travel added");
				go = .05;
				done = .05 + end;
			} else {
				scale = (roll ? std::clamp(m.travel * .72, 220.0, 320.0) : std::clamp(m.travel, 170.0, 400.0)) / m.travel;
				if (!roll && scale > 1.05) a_notes.push_back(Fmt("travels %.1fx as far", scale));
				const double off = Wrap(way - m.ang);
				if (std::abs(off) > 30) a_notes.push_back(Fmt("way turned %.0f deg", off));
				if (std::abs(off) > 3) {  // the way is turned, not the body
					const double co = std::cos(off * kRad), si = std::sin(off * kRad);
					for (auto& r : c.rm) {
						const double x = r.pos[0], y = r.pos[1];
						r.pos[0] = static_cast<float>(x * co + y * si);
						r.pos[1] = static_cast<float>(y * co - x * si);
					}
				}
			}
			t0 = go > .10 ? std::max(0.0, go - .05) : 0.0;
			const double quick = std::min((done - t0) / (roll ? .72 : .62), 1.35);
			if (quick > 1.03) {  // the way has to be behind you while the dodge still protects
				Row  src;
				Blow none;
				for (int i = 0; i / 60.0 < c.dur / quick; ++i) src.push_back(i / 60.0 * quick);
				Remap(c, none, std::move(src));
				t0 /= quick;
				done /= quick;
				a_notes.push_back(Fmt("played %.2fx as fast", quick));
			}
			t1 = t0 + (roll ? std::clamp(done - t0 + .15, .72, 1.05) : std::clamp(done - t0 + .15, .55, .85));
			cat = roll ? 4 : 3;
			if (t0 > 0) a_notes.push_back(Fmt("starts %.2f s in", t0));
		} else {
			const double s = BestScale(a_sk, c);
			if (a_slot.starts_with("bh")) {
				cat = 5;
				scale = a_slot.find("_n") != std::string::npos ? std::min(.8, 45 / std::max(m.travel, 1.0)) : .8;  // a light blow does not cost ground
				t1 = .62;
			} else if (a_slot.starts_with("open") || a_slot.starts_with("thrown")) {
				cat = 10;
				scale = .8;
				t1 = a_slot[0] == 't' ? 2.3 : 1.7;
			} else if (a_slot.starts_with("parry") || a_slot.starts_with("deflect")) {
				cat = 6;
				scale = m.travel > 12 ? 12 / m.travel : 1;  // whoever parries stands his ground, and the answer has to reach
				t1 = 1.1;
			} else {
				cat = 9;
				scale = std::isfinite(s) ? std::clamp(s, .55, 1.0) : 1.0;
				t1 = a_slot.size() > 3 && a_slot[3] == 'l' ? .85 : a_slot.size() > 3 && a_slot[3] == 'm' ? 1.25 : 1.7;
				if (m.travel * scale > 95) {
					scale = 95 / m.travel;
					a_notes.push_back("steps back less far");
				}
			}
			if (m.go > .1 && cat != 10) {
				t0 = m.go - .05;
				a_notes.push_back(Fmt("starts %.2f s in", t0));
			}
			t1 += t0;
		}
		Cut(c, t0, std::min(c.dur, t1));
		for (auto& r : c.rm) {
			r.pos[0] = static_cast<float>(r.pos[0] * scale);
			r.pos[1] = static_cast<float>(r.pos[1] * scale);
		}
		if (cat == 5 || cat == 10) c.weapon = a_slot.find("sword") != std::string::npos ? 1 : a_slot.find("_two") != std::string::npos ? 5 : a_slot.find("_dual") != std::string::npos ? 4 : 0;
		const double dur = c.dur;
		// The joints are put right before the footsteps are looked for
		ClipData d;
		d.numFrames = static_cast<std::uint32_t>(c.nf);
		d.frames = std::move(c.fr);
		Unwind(a_sk, d);
		c.fr = std::move(d.frames);
		auto notes = FootPlants(a_sk, c);
		if (a_travel == Travel::kAsStated) AddTheirs(notes, c);
		d = Finish(std::move(c), notes);
		d.id = a_slot;
		d.category = static_cast<ClipCategory>(cat);
		d.strikeStart = 0;
		d.activeStart = .2f;
		d.activeEnd = .3f;
		d.cancelStart = .35f;
		d.recoveryEnd = static_cast<float>(dur);
		d.idealStrikeDist = 90;
		d.impactTime = .25f;
		d.maxReach = d.refBlade = d.strikeYawDeg = 0;
		return d;
	}

	ClipData MakePose(const Skeleton& a_sk, const std::vector<std::uint8_t>& a_file, const std::string& a_id, double a_until)
	{
		auto c = Load(a_sk, a_file);
		Cut(c, 0, std::min(c.dur, a_until));
		for (auto& r : c.rm) r = {};
		auto d = Finish(std::move(c), {});
		d.id = a_id;
		d.strikeStart = d.activeStart = d.impactTime = 0;
		d.activeEnd = d.recoveryEnd = d.duration;
		d.cancelStart = d.duration * .8f;
		d.idealStrikeDist = 90;
		return d;
	}

	ClipData MakeBash(const Skeleton& a_sk, const std::vector<std::uint8_t>& a_file, const std::string& a_id, int a_weapon, bool a_shield, bool a_pack)
	{
		auto c = Load(a_sk, a_file);
		c.weapon = a_weapon;
		c.charge = a_shield;
		Notes notes;
		if (a_pack) {
			// With the shield, a foot, a hand or the hilt: whatever lands. Otherwise the author's word for it.
			auto x = a_shield ? Strike(a_sk, c) : std::nullopt;
			if (!x) {
				c.charge = false;
				c.weapon = 7;
				x = Strike(a_sk, c);
			}
			double at = x ? x->hit : -1;
			for (const auto& [t, s] : c.ann) {
				if (Lower(s).starts_with("hitframe") && (at < 0 || std::abs(t - at) < .25)) {
					at = t;
					break;
				}
			}
			if (at < 0 || at > 1.6) throw std::runtime_error("nothing hits");
			if (at > .32) Cut(c, at - .32, c.dur);
			c.charge = a_shield;
			c.weapon = a_weapon;
			AddTheirs(notes, c);
			if (at > .30) at = .32;
			for (auto& r : c.rm) r = {};
			const double dur = c.dur;
			auto         d = Finish(std::move(c), notes);
			d.id = a_id;
			d.category = ClipCategory::kBash;
			d.strikeStart = static_cast<float>(std::max(.02, at - .10));
			d.activeStart = static_cast<float>(std::max(.04, at - .06));
			d.activeEnd = static_cast<float>(at + .14);
			d.cancelStart = static_cast<float>(std::min(dur, at + .18));
			d.recoveryEnd = static_cast<float>(std::min(dur, at + .46));
			d.idealStrikeDist = 74;
			d.impactTime = static_cast<float>(at);
			d.maxReach = 104;
			return d;
		}
		// The guard is up already and the blow is a push: over in a moment, and it reaches as far as an arm
		const auto   m = Strike(a_sk, c);
		const double hit = std::clamp(m ? m->hit : .10, .10, .30), dur = c.dur;
		for (auto& r : c.rm) r = {};
		auto d = Finish(std::move(c), {});
		d.id = a_id;
		d.category = ClipCategory::kBash;
		d.strikeStart = static_cast<float>(std::max(.02, hit - .08));
		d.activeStart = static_cast<float>(std::max(.04, hit - .06));
		d.activeEnd = static_cast<float>(hit + .14);
		d.cancelStart = static_cast<float>(hit + .16);
		d.recoveryEnd = static_cast<float>(std::min(dur, hit + .40));
		d.idealStrikeDist = 72;
		d.impactTime = static_cast<float>(hit);
		d.maxReach = 96;
		return d;
	}

	Group GroupOf(const std::string& a_slot)
	{
		return a_slot[0] == 'l' && a_slot != "leap" ? Group::kLight : a_slot[0] == 'h' || a_slot[0] == 'x' ? Group::kHeavy : a_slot.starts_with("counter") ? Group::kCounter : Group::kRun;
	}

	ClipCategory CategoryOf(const std::string& slot)
	{
		return slot.starts_with("counter") ? ClipCategory::kGuardCounter : slot == "sprint" || slot == "leap" || slot == "charge" || slot == "dodge" || slot.starts_with("jump") ? ClipCategory::kDodgeAttack :
		       slot[0] == 'l' ? ClipCategory::kLightAttack : ClipCategory::kHeavyAttack;
	}

	int Unwind(const Skeleton& a_sk, ClipData& a_clip)
	{
		int       n = 0;
		const int nb = static_cast<int>(a_sk.names.size()), nf = static_cast<int>(a_clip.numFrames);
		for (int b = 0; b < nb; ++b) {
			const auto low = Lower(a_sk.names[b]);
			if (std::ranges::none_of(std::initializer_list<const char*>{ "clavicle", "spine", "pelvis", "neck", "head [", "twist" }, [&](const char* k) { return low.find(k) != std::string::npos; })) continue;
			const auto at = [&](int f) -> BoneTransform& { return a_clip.frames[static_cast<std::size_t>(f) * nb + b]; };
			Row        w;
			for (int f = 0; f + 1 < nf; ++f) w.push_back(Len(Turn(Rot(at(f)), Rot(at(f + 1)))) * kDeg);
			for (int a = 0; a < static_cast<int>(w.size()); ++a) {
				if (w[a] <= 45) continue;
				int    e = a;
				double sum = 0;
				for (; e < static_cast<int>(w.size()) && w[e] > 45; ++e) sum += w[e];
				const Q4 q0 = Rot(at(a));
				const V3 v = Turn(q0, Rot(at(e)));
				if (sum > 150 && Len(v) * kDeg < .5 * sum) {
					for (int k = 0; k <= e - a; ++k) SetRot(at(a + k), Mul(q0, FromTurn(v * (static_cast<double>(k) / (e - a)))));
					++n;
				}
				a = e;
			}
		}
		return n;
	}

	std::uint64_t PoseHash(const Skeleton& a_sk, const ClipData& a_clip)
	{
		std::uint64_t h = 14695981039346656037ull;
		const auto    nb = a_sk.names.size();
		const auto    add = [&](std::int64_t v) { h = (h ^ static_cast<std::uint64_t>(v)) * 1099511628211ull; };
		add(a_clip.numFrames);
		for (std::size_t f = 0; f < a_clip.numFrames; f += 8) {
			for (std::size_t b = 0; b < nb; ++b) {
				for (float x : a_clip.frames[f * nb + b].rot) add(static_cast<std::int64_t>(std::nearbyint(x * 100.0)));
			}
		}
		return h;
	}

	bool WriteClips(const std::filesystem::path& a_file, const Skeleton& a_sk, const std::vector<ClipData>& a_clips)
	{
		std::string o("TPCB");
		const auto  nb = a_sk.names.size();
		Put(o, std::uint32_t{ 1 });
		Put(o, static_cast<std::uint32_t>(nb));
		Put(o, static_cast<std::uint32_t>(a_clips.size()));
		Put(o, std::uint32_t{ 60 });
		Put(o, std::uint32_t{ 3 });  // packed, see ClipBank.cpp
		Put(o, std::uint64_t{ 0 });
		for (std::size_t b = 0; b < nb; ++b) {
			Put(o, static_cast<std::int16_t>(a_sk.parent[b]));
			PutText(o, a_sk.names[b]);
			Put(o, a_sk.ref[b]);
		}
		for (const auto& c : a_clips) {
			PutText(o, c.id);
			Put(o, static_cast<std::uint16_t>(c.category));
			Put(o, static_cast<std::uint16_t>(c.weaponClass));
			Put(o, c.numFrames);
			Put(o, c.duration);
			for (float x : { c.strikeStart, c.activeStart, c.activeEnd, c.cancelStart, c.recoveryEnd, c.idealStrikeDist, c.impactTime, c.maxReach, c.totalForwardDisp, c.totalLateralDisp, c.refBlade, c.strikeYawDeg }) Put(o, x);
			Put(o, static_cast<std::uint32_t>(c.annotations.size()));
			for (const auto& a : c.annotations) {
				Put(o, a.time);
				PutText(o, a.text);
			}
			for (const auto& r : c.rootMotion) Put(o, r);
			// Per bone: does its position (1), rotation (2), scale (4) change at all? Then the first frame, then only what moves.
			std::vector<std::uint8_t> moves(nb, 0);
			for (std::size_t i = nb; i < c.frames.size(); ++i) {
				const auto &a = c.frames[i], &r = c.frames[i % nb];
				for (int k = 0; k < 3; ++k) {
					if (std::abs(a.pos[k] - r.pos[k]) > 1e-3f) moves[i % nb] |= 1;
					if (std::abs(a.scale[k] - r.scale[k]) > 1e-4f) moves[i % nb] |= 4;
				}
				for (int k = 0; k < 4; ++k) {
					if (std::abs(a.rot[k] - r.rot[k]) > 2e-5f) moves[i % nb] |= 2;
				}
			}
			o.append(reinterpret_cast<const char*>(moves.data()), nb);
			for (std::size_t b = 0; b < nb; ++b) Put(o, c.frames[b]);
			const auto each = [&](std::uint8_t bit, auto&& put) {
				for (std::size_t i = 0; i < c.frames.size(); ++i) {
					if (moves[i % nb] & bit) put(c.frames[i]);
				}
			};
			each(1, [&](const BoneTransform& t) { Put(o, t.pos); });
			each(2, [&](const BoneTransform& t) {
				for (float x : t.rot) Put(o, static_cast<std::int16_t>(std::nearbyint(std::clamp(x, -1.0f, 1.0f) * 32767.0f)));
			});
			each(4, [&](const BoneTransform& t) { Put(o, t.scale); });
		}
		std::ofstream os(a_file, std::ios::binary | std::ios::trunc);
		os.write(o.data(), static_cast<std::streamsize>(o.size()));
		os.flush();
		return static_cast<bool>(os);
	}
}
