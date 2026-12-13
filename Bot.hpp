#pragma once
#include <Geode/Geode.hpp>
#include <algorithm>
#include <cmath>
#include <random>
#include <sstream>
#include <unordered_map>
#include <vector>

using namespace geode::prelude;

// A static thing in the level the bot has to deal with (spike or solid block).
struct Obstacle {
	CCRect r;
	bool hazard;
	int key; // stable id from position, used to remember lessons per obstacle
};

/*
 * NOT a macro. Nothing is recorded or replayed. Every frame the bot looks
 * at the level ahead of the player and decides whether to click right now.
 *
 * What it learns: for each obstacle that killed it, a small timing
 * correction ("click a bit earlier / later"). Those corrections are
 * adjusted after every death, until the bot gets through.
 *
 * Skill 0..20 changes how well it sees, reacts, aims and learns.
 */
class Bot {
public:
	static Bot& get() {
		static Bot b;
		return b;
	}

	// settings / stats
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
			auto r = o->getObjectRect();
			obs.push_back({r, type == GameObjectType::Hazard, keyOf(r)});
		}
		std::sort(obs.begin(), obs.end(), [](auto& a, auto& b) { return a.r.origin.x < b.r.origin.x; });
		loadBrain();
	}

	void onReset(PlayLayer* pl) {
		attempts++;
		setHeld(pl, false);
		holdLeft = 0.f;
		sinceClick = 9.f;
		haveLastX = false;
		retarget = 0.f;
		jitter.clear();
		skipped.clear();
		// worse players forget part of what they learned between attempts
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

		int key = keyOf(killer->getObjectRect());
		float lr = lerp(0.25f, 1.f, t());

		if (p->m_isShip || p->m_isBird || p->m_isDart) {
			// flying: keep more distance from the thing that killed us
			pad[key] = std::min(40.f, pad[key] + 6.f * lr);
		} else {
			float vy = p->m_isUpsideDown ? -p->m_yVelocity : p->m_yVelocity;
			float step = 0.02f * lr;
			if (p->m_isOnGround || vy > 0.f) {
				bias[key] += step; // clicked too late -> click earlier next time
			} else {
				bias[key] -= step; // came down onto it -> click later next time
			}
			bias[key] = std::clamp(bias[key], -0.15f, 0.25f);
		}
		if (attempts % 10 == 0) saveBrain();
	}

	void save() { saveBrain(); }

	void resetBrain() {
		bias.clear();
		pad.clear();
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
		float speed = 311.f;
		if (haveLastX) speed = std::max(100.f, (px - lastX) / dt);
		lastX = px;
		haveLastX = true;
		sinceClick += dt;

		if (holdLeft > 0.f) {
			holdLeft -= dt;
			if (holdLeft <= 0.f) setHeld(pl, false);
		}

		if (p->m_isShip || p->m_isBird || p->m_isDart) {
			flyControl(pl, p, px, py, speed, dt);
		} else {
			jumpControl(pl, p, px, speed);
		}
	}

private:
	std::vector<Obstacle> obs;
	std::unordered_map<int, float> bias;   // key -> click-time correction (seconds)
	std::unordered_map<int, float> pad;    // key -> extra clearance for flying modes (units)
	std::unordered_map<int, float> jitter; // per-attempt timing noise
	std::unordered_map<int, bool> skipped; // per-attempt "forgot to jump"
	bool held = false;
	float holdLeft = 0.f, sinceClick = 9.f, lastX = 0.f, retarget = 0.f, targetY = 0.f;
	bool haveLastX = false;
	int levelID = 0;
	std::mt19937 rng{std::random_device{}()};

	static float lerp(float a, float b, float t) { return a + (b - a) * std::clamp(t, 0.f, 1.f); }
	float t() const { return skill / 20.f; }
	static int keyOf(const CCRect& r) { return (int)r.origin.x * 31 + (int)r.origin.y; }

	void setHeld(PlayLayer* pl, bool down) {
		if (down == held) return;
		if (down) pl->pushButton(1, true);
		else {
			pl->releaseButton(1, true);
			holdLeft = 0.f;
		}
		held = down;
	}

	void click(PlayLayer* pl, float holdTime) {
		setHeld(pl, true);
		holdLeft = holdTime;
		sinceClick = 0.f;
	}

	// cube / robot / ball / spider: decide WHEN to click
	void jumpControl(PlayLayer* pl, PlayerObject* p, float px, float speed) {
		if (!p->m_isOnGround) return;
		if (sinceClick < lerp(0.25f, 0.f, t())) return; // humans can't click infinitely fast

		CCRect pr = p->getObjectRect();
		float front = pr.getMaxX();
		float feet = pr.getMinY();
		float top = pr.getMaxY();
		float look = lerp(150.f, 650.f, t()); // how far it can "see"

		auto it = std::lower_bound(obs.begin(), obs.end(), px - 60.f,
			[](const Obstacle& o, float x) { return o.r.origin.x < x; });

		for (; it != obs.end() && it->r.getMinX() <= front + look; ++it) {
			float dx = it->r.getMinX() - front;
			if (dx < -2.f) continue;

			bool relevant;
			if (it->hazard) relevant = it->r.getMaxY() > feet - 2.f && it->r.getMinY() < top;
			else relevant = it->r.getMinY() < top - 4.f && it->r.getMaxY() > feet + 6.f; // wall in front
			if (!relevant) continue;

			// first relevant obstacle only
			if (!skipped.count(it->key)) {
				float missProb = std::max(0.f, 0.3f * (1.f - t() / 0.7f));
				skipped[it->key] = std::bernoulli_distribution(missProb)(rng);
			}
			if (skipped[it->key]) return;

			if (!jitter.count(it->key)) {
				float sigma = lerp(0.05f, 0.f, t());
				jitter[it->key] = sigma > 0.f ? std::normal_distribution<float>(0.f, sigma)(rng) : 0.f;
			}

			const float baseLead = 0.10f; // seconds before the obstacle to click
			float lead = baseLead + bias[it->key] + jitter[it->key];
			if (dx <= speed * lead) click(pl, p->m_isRobot ? 0.2f : 0.06f);
			return;
		}
	}

	// ship / ufo / wave: decide WHERE to be
	void flyControl(PlayLayer* pl, PlayerObject* p, float px, float py, float speed, float dt) {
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
		std::vector<const Obstacle*> near;
		auto it = std::lower_bound(obs.begin(), obs.end(), px - 40.f,
			[](const Obstacle& o, float x) { return o.r.origin.x < x; });
		for (; it != obs.end() && it->r.getMinX() <= px + win; ++it) near.push_back(&*it);

		const float hh = 18.f;
		float best = py, bestCost = 1e9f;
		for (float c = py - 200.f; c <= py + 200.f; c += 10.f) {
			bool free = true;
			for (auto o : near) {
				float extra = pad.count(o->key) ? pad[o->key] : 0.f;
				if (o->r.getMaxX() > px - 15.f &&
					o->r.getMinY() < c + hh + extra && o->r.getMaxY() > c - hh - extra) {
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
		Mod::get()->setSavedValue<std::string>(fmt::format("brain_{}", levelID), s.str());
		Mod::get()->setSavedValue<int>("skill", skill);
	}

	void loadBrain() {
		auto str = Mod::get()->getSavedValue<std::string>(fmt::format("brain_{}", levelID), "");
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
