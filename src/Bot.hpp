#pragma once
#include <Geode/Geode.hpp>
#include <algorithm>
#include <cmath>
#include <random>
#include <sstream>
#include <unordered_map>
#include <vector>

using namespace geode::prelude;

struct Box { float l, r, b, t; };
static inline bool boxHit(const Box& a, const Box& o) {
	return a.l < o.r && a.r > o.l && a.b < o.t && a.t > o.b;
}

struct Obstacle {
	Box r;      // full rectangle
	Box inner;  // smaller real hitbox (hazards)
	bool hazard;
	int key;    // exact id
	int grp;    // position bucket, lessons are stored per bucket
};

/*
 * NOT a macro. Nothing is recorded or replayed.
 *
 * Every frame the bot SIMULATES the cube physics: "if I jump in 0, 1, 2 ...
 * frames, do I survive?" It finds the window of safe jump times and clicks
 * in the middle of it. It also measures its own real jump (height / airtime)
 * and corrects its physics numbers, so it adapts to speed/size/version.
 *
 * Learning: when it dies on an obstacle it shifts its timing for that spot
 * earlier or later (steps get bigger if it keeps failing the same way).
 *
 * Skill 0..20: vision distance, timing noise, forgetting jumps, click speed,
 * learning rate and memory.
 */
class Bot {
public:
	static Bot& get() {
		static Bot b;
		return b;
	}

	bool enabled = false;
	int skill = 10;
	int attempts = 0;
	float bestPercent = 0.f;
	bool beaten = false;

	static const char* tierName(int s) {
		if (s <= 2) return "Noob";
		if (s <= 6) return "Casual";
		if (s <= 10) return "Decent";
		if (s <= 14) return "Good";
		if (s <= 19) return "Expert";
		return "Perfect";
	}

	// ---------- level lifecycle ----------

	void load(PlayLayer* pl) {
		obs.clear();
		bias.clear();
		pad.clear();
		attempts = 0;
		bestPercent = 0.f;
		beaten = false;
		levelID = pl->m_level->m_levelID.value();
		skill = Mod::get()->getSavedValue<int>("skill", 10);

		for (auto o : CCArrayExt<GameObject*>(pl->m_objects)) {
			auto type = o->m_objectType;
			if (type != GameObjectType::Hazard && type != GameObjectType::Solid) continue;
			auto rc = o->getObjectRect();
			Obstacle ob;
			ob.r = {rc.getMinX(), rc.getMaxX(), rc.getMinY(), rc.getMaxY()};
			ob.hazard = (type == GameObjectType::Hazard);
			float cxh = (ob.r.l + ob.r.r) * 0.5f, cyh = (ob.r.b + ob.r.t) * 0.5f;
			float hw = (ob.r.r - ob.r.l) * 0.5f * HAZ_SCALE;
			float hh = (ob.r.t - ob.r.b) * 0.5f * HAZ_SCALE;
			ob.inner = {cxh - hw, cxh + hw, cyh - hh, cyh + hh};
			ob.key = keyOf(ob.r.l, ob.r.b);
			ob.grp = (int)(ob.r.l / 45.f);
			obs.push_back(ob);
		}
		std::sort(obs.begin(), obs.end(), [](auto& a, auto& b) { return a.r.l < b.r.l; });
		loadBrain();
	}

	void onReset(PlayLayer* pl) {
		attempts++;
		setHeld(pl, false);
		holdLeft = 0.f;
		sinceClick = 9.f;
		haveLastX = false;
		retarget = 0.f;
		windowOpen = false;
		elapsed = 0.f;
		tracking = false;
		jitter.clear();
		skipped.clear();
		float keep = lerp(0.9f, 1.f, t());
		for (auto& [k, v] : bias) v *= keep;
	}

	void onComplete(PlayLayer* pl) {
		setHeld(pl, false);
		if (!enabled) return;
		beaten = true;
		saveBrain();
		Notification::create(
			fmt::format("Bot beat the level in {} attempts!", attempts),
			NotificationIcon::Success
		)->show();
	}

	// ---------- learning ----------

	void onDeath(PlayLayer* pl, GameObject* killer) {
		if (!enabled) return;
		auto p = pl->m_player1;
		bestPercent = std::max(bestPercent, pl->getCurrentPercent());
		if (!killer) return;

		auto rc = killer->getObjectRect();
		int key = keyOf(rc.getMinX(), rc.getMinY());
		int grp = (int)(rc.getMinX() / 45.f);
		float lr = lerp(0.25f, 1.f, t());

		if (p->m_isShip || p->m_isBird || p->m_isDart) {
			pad[key] = std::min(40.f, pad[key] + 6.f * lr);
		} else {
			float vy = p->m_isUpsideDown ? -p->m_yVelocity : p->m_yVelocity;
			int dir = (p->m_isOnGround || vy > 0.f) ? +1 : -1; // +1 = was too late
			int& s = streak[grp];
			if (lastDir[grp] == dir) s = std::min(s + 1, 4);
			else s = 0;
			lastDir[grp] = dir;
			float step = 1.0f * lr * (1.f + s);
			bias[grp] = std::clamp(bias[grp] + dir * step, -14.f, 14.f);
		}
		if (attempts % 10 == 0) saveBrain();
	}

	void save() { saveBrain(); }

	void resetBrain() {
		bias.clear();
		pad.clear();
		streak.clear();
		lastDir.clear();
		attempts = 0;
		bestPercent = 0.f;
		beaten = false;
		saveBrain();
	}

	// ---------- per-frame control ----------

	void tick(PlayLayer* pl, float dt) {
		if (!enabled || beaten || dt <= 0.f) return;
		auto p = pl->m_player1;
		if (!p || p->m_isDead) return;

		float px = p->getPositionX();
		float py = p->getPositionY();
		if (haveLastX) {
			float m = (px - lastX) / dt;
			if (m > 100.f && m < 1500.f) {
				speed = haveSpeed ? lerp(speed, m, 0.25f) : m;
				haveSpeed = true;
			}
		}
		lastX = px;
		haveLastX = true;
		sinceClick += dt;

		trackJump(p, dt);

		if (holdLeft > 0.f) {
			holdLeft -= dt;
			if (holdLeft <= 0.f) setHeld(pl, false);
		}

		if (p->m_isShip || p->m_isBird || p->m_isDart) {
			flyControl(pl, p, px, py, dt);
		} else {
			jumpControl(pl, p, dt);
		}
	}

private:
	// tunables
	static constexpr float HAZ_SCALE = 0.6f;       // real spike hitbox vs. its picture
	static constexpr float HAZ_PLAYER_HALF = 10.f; // player hitbox vs. hazards
	static constexpr int HORIZON = 70;             // frames (60/s) it plans ahead

	std::vector<Obstacle> obs;
	std::vector<const Obstacle*> planNear;
	std::unordered_map<int, float> bias;   // grp -> shift in frames (+ = click earlier)
	std::unordered_map<int, float> pad;    // key -> extra clearance (flying)
	std::unordered_map<int, float> jitter; // per attempt
	std::unordered_map<int, bool> skipped; // per attempt
	std::unordered_map<int, int> streak, lastDir;
	bool held = false, haveLastX = false, haveSpeed = false;
	bool windowOpen = false, tracking = false;
	float holdLeft = 0.f, sinceClick = 9.f, lastX = 0.f, retarget = 0.f, targetY = 0.f;
	float speed = 311.f, elapsed = 0.f;
	float jumpV = 11.18f, grav = 0.958f; // self-calibrating cube physics (per 60Hz frame)
	float jStartY = 0.f, jPeak = 0.f, jFrames = 0.f;
	int levelID = 0;
	std::mt19937 rng{std::random_device{}()};

	static float lerp(float a, float b, float t) { return a + (b - a) * std::clamp(t, 0.f, 1.f); }
	float t() const { return skill / 20.f; }
	static int keyOf(float x, float y) { return (int)x * 31 + (int)y; }

	void setHeld(PlayLayer* pl, bool down) {
		if (down == held) return;
		pl->handleButton(down, 1, true);
		if (!down) holdLeft = 0.f;
		held = down;
	}

	void click(PlayLayer* pl, float holdTime) {
		setHeld(pl, true);
		holdLeft = holdTime;
		sinceClick = 0.f;
	}

	// learn the real jump from watching our own jumps
	void trackJump(PlayerObject* p, float dt) {
		if (!tracking) return;
		float y = p->getPositionY();
		jFrames += dt * 60.f;
		jPeak = std::max(jPeak, y - jStartY);
		if (p->m_isOnGround && jFrames > 3.f) {
			if (std::abs(y - jStartY) < 2.f && jPeak > 20.f && jFrames > 10.f && jFrames < 60.f) {
				float g = 8.f * jPeak / (jFrames * jFrames);
				float v = 4.f * jPeak / jFrames;
				grav = lerp(grav, std::clamp(g, 0.5f, 1.5f), 0.3f);
				jumpV = lerp(jumpV, std::clamp(v, 6.f, 20.f), 0.3f);
			}
			tracking = false;
		}
	}

	// 0 = nothing, 1 = dead, 2 = landed on a block
	int check(float x, float y, float prevBottom, float vy, bool air, float HS,
		const Obstacle** killer, float& snapY) const {
		Box hz{x - HAZ_PLAYER_HALF, x + HAZ_PLAYER_HALF, y - HAZ_PLAYER_HALF, y + HAZ_PLAYER_HALF};
		Box pb{x - HS, x + HS, y - HS + (air ? 0.f : 4.f), y + HS};
		bool land = false;
		for (auto o : planNear) {
			if (o->hazard) {
				if (boxHit(hz, o->inner)) {
					if (killer) *killer = o;
					return 1;
				}
			} else if (boxHit(pb, o->r)) {
				if (air && vy <= 0.f && prevBottom >= o->r.t - 6.f) {
					snapY = o->r.t + HS;
					land = true;
				} else {
					if (killer) *killer = o;
					return 1;
				}
			}
		}
		return land ? 2 : 0;
	}

	int walkFrames(float cx, float cy, float HS, float vxf, int& blockerGrp) const {
		float x = cx, snap = 0.f;
		const Obstacle* k = nullptr;
		for (int i = 0; i < HORIZON; i++) {
			x += vxf;
			if (check(x, cy, cy - HS, 0.f, false, HS, &k, snap) == 1) {
				blockerGrp = k ? k->grp : 0;
				return i;
			}
		}
		return HORIZON;
	}

	// would a jump started after tWait frames of walking be survived?
	bool simJump(float cx, float cy, float HS, float vxf, int tWait, float groundCy) const {
		float x = cx, y = cy, snap = 0.f;
		for (int i = 0; i < tWait; i++) {
			x += vxf;
			if (check(x, y, y - HS, 0.f, false, HS, nullptr, snap) == 1) return false;
		}
		float vy = jumpV;
		bool landed = false;
		for (int i = 0; i < 80; i++) {
			float prevB = y - HS;
			x += vxf;
			y += vy - 0.5f * grav;
			vy -= grav;
			int r = check(x, y, prevB, vy, true, HS, nullptr, snap);
			if (r == 1) return false;
			if (r == 2) { y = snap; landed = true; break; }
			if (y <= groundCy && vy < 0.f) { y = groundCy; landed = true; break; }
		}
		if (!landed) return false;
		for (int k = 0; k < 8; k++) {
			x += vxf;
			if (check(x, y, y - HS, 0.f, false, HS, nullptr, snap) == 1) return false;
		}
		return true;
	}

	// cube / robot / ball / spider
	void jumpControl(PlayLayer* pl, PlayerObject* p, float dt) {
		if (!p->m_isOnGround) { windowOpen = false; return; }
		if (sinceClick < lerp(0.25f, 0.f, t())) return;

		CCRect pr = p->getObjectRect();
		float cx = pr.getMidX(), cy = pr.getMidY();
		float HS = std::clamp(pr.size.width * 0.5f - 2.f, 8.f, 20.f);
		float vxf = speed / 60.f;
		float look = lerp(150.f, 650.f, t());

		planNear.clear();
		auto it = std::lower_bound(obs.begin(), obs.end(), cx - 200.f,
			[](const Obstacle& o, float x) { return o.r.l < x; });
		for (; it != obs.end() && it->r.l <= cx + HS + look; ++it) {
			if (it->r.r > cx - 40.f) planNear.push_back(&*it);
		}

		int grp = 0;
		int W = walkFrames(cx, cy, HS, vxf, grp);
		if (W >= HORIZON) { windowOpen = false; return; }

		auto doJump = [&]() {
			click(pl, p->m_isRobot ? 0.2f : 0.06f);
			windowOpen = false;
			elapsed = 0.f;
			if (!p->m_isRobot) {
				tracking = true;
				jStartY = p->getPositionY();
				jPeak = 0.f;
				jFrames = 0.f;
			}
		};

		// human mistakes: sometimes forgets this obstacle completely
		if (!skipped.count(grp)) {
			float missProb = std::max(0.f, 0.3f * (1.f - t() / 0.7f));
			skipped[grp] = std::bernoulli_distribution(missProb)(rng);
		}
		if (skipped[grp]) return;

		// which jump times are survivable?
		std::vector<char> ok(W, 0);
		int last = -1;
		for (int tt = 0; tt < W; tt++) {
			ok[tt] = simJump(cx, cy, HS, vxf, tt, cy) ? 1 : 0;
			if (ok[tt]) last = tt;
		}

		if (last < 0) { // no safe jump exists: jump at the last moment and hope
			if (W <= 6) doJump();
			return;
		}

		int a = last; // start of the safe window that ends at the last safe moment
		while (a > 0 && ok[a - 1]) a--;
		if (a > 0) { windowOpen = false; return; } // window hasn't opened yet

		if (!windowOpen) { windowOpen = true; elapsed = 0.f; }
		else elapsed += dt * 60.f;

		if (!jitter.count(grp)) {
			float sigma = lerp(6.f, 0.f, t());
			jitter[grp] = sigma > 0.f ? std::normal_distribution<float>(0.f, sigma)(rng) : 0.f;
		}
		float shift = bias[grp] + jitter[grp];

		// click in the middle of the window (shifted by what it learned)
		if (last == 0 || elapsed + shift >= (float)last) doJump();
	}

	// ship / ufo / wave
	void flyControl(PlayLayer* pl, PlayerObject* p, float px, float py, float dt) {
		retarget -= dt;
		if (retarget <= 0.f) {
			retarget = lerp(0.25f, 0.02f, t());
			float win = speed * lerp(0.35f, 0.7f, t());
			targetY = pickTargetY(px, py, win);
			float sigma = lerp(25.f, 0.f, t());
			if (sigma > 0.f) targetY += std::normal_distribution<float>(0.f, sigma)(rng);
		}
		float dead = lerp(18.f, 3.f, t());

		if (p->m_isBird) {
			if (py < targetY - dead && sinceClick > 0.12f) click(pl, 0.05f);
		} else {
			if (py < targetY - dead) setHeld(pl, true);
			else if (py > targetY + dead) setHeld(pl, false);
		}
	}

	float pickTargetY(float px, float py, float win) {
		std::vector<const Obstacle*> nearObs;
		auto it = std::lower_bound(obs.begin(), obs.end(), px - 200.f,
			[](const Obstacle& o, float x) { return o.r.l < x; });
		for (; it != obs.end() && it->r.l <= px + win; ++it) {
			if (it->r.r > px - 15.f) nearObs.push_back(&*it);
		}

		const float hh = 18.f;
		float best = py, bestCost = 1e9f;
		for (float c = py - 200.f; c <= py + 200.f; c += 10.f) {
			bool free = true;
			for (auto o : nearObs) {
				float extra = pad.count(o->key) ? pad[o->key] : 0.f;
				if (o->r.b < c + hh + extra && o->r.t > c - hh - extra) {
					free = false;
					break;
				}
			}
			float cost = std::abs(c - py);
			if (free && cost < bestCost) {
				bestCost = cost;
				best = c;
			}
		}
		return best;
	}

	// ---------- saving what it learned ----------

	void saveBrain() {
		std::ostringstream s;
		for (auto& [k, v] : bias) s << "b:" << k << ":" << v << ";";
		for (auto& [k, v] : pad) s << "p:" << k << ":" << v << ";";
		Mod::get()->setSavedValue<std::string>(fmt::format("brain2_{}", levelID), s.str());
		Mod::get()->setSavedValue<int>("skill", skill);
	}

	void loadBrain() {
		auto str = Mod::get()->getSavedValue<std::string>(fmt::format("brain2_{}", levelID), "");
		std::stringstream ss(str);
		std::string item;
		while (std::getline(ss, item, ';')) {
			char type;
			int key;
			float val;
			if (sscanf(item.c_str(), "%c:%d:%f", &type, &key, &val) == 3) {
				(type == 'b' ? bias : pad)[key] = val;
			}
		}
	}
};
