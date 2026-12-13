#pragma once
#include <Geode/Geode.hpp>
#include <algorithm>
#include <cmath>
#include <limits>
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
	Box r;      // live rectangle, conservatively expanded for triggered motion
	Box inner;  // real / conservative hazard hitbox
	bool hazard;
	int key;    // stable start-position key
	int grp;    // position bucket, lessons are stored per bucket
	GameObject* source;
	float dynamicPad;
};

struct PortalInfo {
	GameObject* source;
	int objectID;
	Box r;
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
 * Skill 0..50: planning distance, timing consistency, learning rate and memory.
 * Higher skill evaluates more future frames and aims for the middle of safe windows.
 */
class Bot {
public:
	static Bot& get() {
		static Bot b;
		return b;
	}

	bool enabled = false;
	int skill = 25;
	int maxCPS = 20; // max clicks per second (3..60)
	int attempts = 0;
	float bestPercent = 0.f;
	bool beaten = false;

	static const char* tierName(int s) {
		if (s <= 5) return "Noob";
		if (s <= 14) return "Casual";
		if (s <= 24) return "Decent";
		if (s <= 34) return "Good";
		if (s <= 44) return "Expert";
		if (s < 50) return "Master";
		return "Legendary";
	}

	// ---------- level lifecycle ----------

	void load(PlayLayer* pl) {
		obs.clear();
		bias.clear();
		pad.clear();
		unsafeOrbs.clear();
		pendingOrbKey = 0;
		pendingOrbObjectID = 0;
		pendingOrbAge = 99.f;
		streak.clear();
		lastDir.clear();
		jitter.clear();
		skipped.clear();
		attempts = 0;
		bestPercent = 0.f;
		beaten = false;
		levelID = pl->m_level->m_levelID.value();
		// Migrate the old 0..20 setting to the new 0..50 scale once.
		int savedSkill = Mod::get()->getSavedValue<int>("skill50", -1);
		if (savedSkill >= 0) {
			skill = std::clamp(savedSkill, 0, 50);
		} else {
			int oldSkill = std::clamp(Mod::get()->getSavedValue<int>("skill", 10), 0, 20);
			skill = std::clamp((int)std::round(oldSkill * 2.5f), 0, 50);
			Mod::get()->setSavedValue<int>("skill50", skill);
		}
		maxCPS = std::clamp(Mod::get()->getSavedValue<int>("maxcps", 20), 3, 60);

		portals.clear();
		moveTriggers.clear();
		rotateTriggers.clear();
		enterMoveTriggers.clear();
		enterRotateTriggers.clear();
		detectedMoveTriggers = 0;
		detectedRotateTriggers = 0;
		hiddenCollisionObjects = 0;
		std::vector<GameObject*> allObjects;
		for (auto o : CCArrayExt<GameObject*>(pl->m_objects)) {
			if (!o) continue;
			allObjects.push_back(o);

			// Blue/yellow gravity portals and normal/mini size portals.
			if (o->m_objectID == 10 || o->m_objectID == 11 ||
				o->m_objectID == 99 || o->m_objectID == 101) {
				auto rc = o->getObjectRect();
				portals.push_back({o, o->m_objectID,
					{rc.getMinX(), rc.getMaxX(), rc.getMinY(), rc.getMaxY()}});
			}

			// Move (901) and Rotate (1346) triggers expose their target groups
			// and movement/rotation settings through EffectGameObject.
			if (o->m_isTrigger && (o->m_objectID == 901 || o->m_objectID == 1346)) {
				auto* effect = static_cast<EffectGameObject*>(o);
				if (o->m_objectID == 901) {
					moveTriggers.push_back(effect);
					detectedMoveTriggers++;
				} else {
					rotateTriggers.push_back(effect);
					detectedRotateTriggers++;
				}
			}

			// 2.2 Area Move/Rotate (3006/3007) and Enter Move/Rotate
			// (3017/3018) are EnterEffectObject subclasses, not classic
			// EffectGameObject triggers. Read their own movement fields.
			if (o->m_objectID == 3006 || o->m_objectID == 3017) {
				enterMoveTriggers.push_back(static_cast<EnterEffectObject*>(o));
				detectedMoveTriggers++;
			} else if (o->m_objectID == 3007 || o->m_objectID == 3018) {
				enterRotateTriggers.push_back(static_cast<EnterEffectObject*>(o));
				detectedRotateTriggers++;
			}
		}

		for (auto o : allObjects) {
			auto type = o->m_objectType;
			if (type != GameObjectType::Hazard && type != GameObjectType::Solid) continue;
			// Hidden/invisible geometry still collides. Do not filter by visual
			// visibility or toggle state; only NoTouch geometry is non-colliding.
			if (o->m_isNoTouch) continue;
			if (o->m_isHide || o->m_isInvisible || o->m_isInvisibleBlock)
				hiddenCollisionObjects++;

			auto rc = o->getObjectRect();
			Box base{rc.getMinX(), rc.getMaxX(), rc.getMinY(), rc.getMaxY()};
			Obstacle ob{};
			ob.r = base;
			ob.hazard = (type == GameObjectType::Hazard);
			ob.source = o;
			ob.dynamicPad = 0.f;

			// Reserve room for every configured move affecting this group.
			for (auto* trigger : moveTriggers) {
				if (!trigger || trigger->m_targetGroupID <= 0 ||
					!o->belongsToGroup(trigger->m_targetGroupID)) continue;
				float dx = trigger->m_moveOffset.x;
				float dy = trigger->m_moveOffset.y;
				float move = std::sqrt(dx * dx + dy * dy);
				if (trigger->m_lockToPlayerX || trigger->m_lockToPlayerY ||
					trigger->m_lockToCameraX || trigger->m_lockToCameraY ||
					trigger->m_useMoveTarget || trigger->m_isDynamicMode)
					move = std::max(move, 180.f);
				ob.dynamicPad += move;
			}

			// A rotating group's full possible sweep is covered by a conservative
			// displacement bound around its centre group (or its own centre).
			for (auto* trigger : rotateTriggers) {
				if (!trigger || trigger->m_targetGroupID <= 0 ||
					!o->belongsToGroup(trigger->m_targetGroupID)) continue;
				float halfW = (base.r - base.l) * 0.5f;
				float halfH = (base.t - base.b) * 0.5f;
				float halfDiagonal = std::sqrt(halfW * halfW + halfH * halfH);
				float radius = halfDiagonal;
				bool foundCenter = false;
				if (trigger->m_centerGroupID > 0) {
					for (auto* centerObject : allObjects) {
						if (!centerObject->belongsToGroup(trigger->m_centerGroupID)) continue;
						auto center = centerObject->getPosition();
						auto objectCenter = o->getPosition();
						float dx = objectCenter.x - center.x;
						float dy = objectCenter.y - center.y;
						radius = std::sqrt(dx * dx + dy * dy) + halfDiagonal;
						foundCenter = true;
						break;
					}
				}
				ob.dynamicPad = std::max(ob.dynamicPad,
					foundCenter ? 2.f * radius : 2.f * halfDiagonal);
			}

			// Area/Enter triggers also change a target group's live collision
			// geometry. Move fields describe maximum offsets; if target-following
			// or relative motion makes the extent ambiguous, reserve a wider zone.
			for (auto* trigger : enterMoveTriggers) {
				if (!trigger || trigger->m_targetGroupID <= 0 ||
					!o->belongsToGroup(trigger->m_targetGroupID)) continue;
				float dx = (float)trigger->m_moveX;
				float dy = (float)trigger->m_moveY;
				float move = std::max(std::abs((float)trigger->m_moveDistance),
					std::sqrt(dx * dx + dy * dy));
				if (trigger->m_relative || trigger->m_startAngle)
					move = std::max(move, 180.f);
				ob.dynamicPad += move;
			}

			for (auto* trigger : enterRotateTriggers) {
				if (!trigger || trigger->m_targetGroupID <= 0 ||
					!o->belongsToGroup(trigger->m_targetGroupID)) continue;
				float halfW = (base.r - base.l) * 0.5f;
				float halfH = (base.t - base.b) * 0.5f;
				float halfDiagonal = std::sqrt(halfW * halfW + halfH * halfH);
				float radius = halfDiagonal;
				bool foundCenter = false;
				if (trigger->m_centerGroupID > 0) {
					for (auto* centerObject : allObjects) {
						if (!centerObject->belongsToGroup(trigger->m_centerGroupID)) continue;
						auto center = centerObject->getPosition();
						auto objectCenter = o->getPosition();
						float dx = objectCenter.x - center.x;
						float dy = objectCenter.y - center.y;
						radius = std::sqrt(dx * dx + dy * dy) + halfDiagonal;
						foundCenter = true;
						break;
					}
				}
				ob.dynamicPad = std::max(ob.dynamicPad,
					foundCenter ? 2.f * radius : 2.f * halfDiagonal);
			}

			float cxh = (base.l + base.r) * 0.5f, cyh = (base.b + base.t) * 0.5f;
			float hw = (base.r - base.l) * 0.5f * HAZ_SCALE;
			float hh = (base.t - base.b) * 0.5f * HAZ_SCALE;
			ob.inner = {cxh - hw, cxh + hw, cyh - hh, cyh + hh};
			ob.key = keyOf(base.l, base.b);
			ob.grp = ob.key;
			obs.push_back(ob);
		}
		std::sort(obs.begin(), obs.end(), [](auto& a, auto& b) { return a.r.l < b.r.l; });
		std::sort(portals.begin(), portals.end(), [](auto& a, auto& b) { return a.r.l < b.r.l; });
		loadBrain();
		loadRobotModel();
	}

	void onReset(PlayLayer* pl) {
		attempts++;
		setHeld(pl, false);
		setPlatformerDirection(pl, 2, false, leftHeld);
		setPlatformerDirection(pl, 3, false, rightHeld);
		holdLeft = 0.f;
		pendingOrbKey = 0;
		pendingOrbObjectID = 0;
		pendingOrbAge = 99.f;
		sinceClick = 9.f;
		haveLastX = false;
		retarget = 0.f;
		windowOpen = false;
		elapsed = 0.f;
		tracking = false;
		haveModeSample = false;
		jitter.clear();
		skipped.clear();
		float keep = lerp(0.9f, 1.f, t());
		for (auto& [k, v] : bias) v *= keep;
		saveBrain();
	}

	void onComplete(PlayLayer* pl) {
		setHeld(pl, false);
		setPlatformerDirection(pl, 2, false, leftHeld);
		setPlatformerDirection(pl, 3, false, rightHeld);
		if (!enabled) return;
		beaten = true;
		pendingOrbKey = 0;
		pendingOrbObjectID = 0;
		pendingOrbAge = 99.f;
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
		if (pendingOrbKey != 0 && pendingOrbAge <= 2.0f) {
			// A death shortly after an orb click is evidence that its activation
			// or resulting route is unsafe. Remember it for later attempts.
			unsafeOrbs[pendingOrbKey] = true;
			pendingOrbKey = 0;
			pendingOrbObjectID = 0;
			pendingOrbAge = 99.f;
			saveBrain();
		}
		if (!killer) { saveBrain(); return; }

		auto rc = killer->getObjectRect();
		int key = keyOf(rc.getMinX(), rc.getMinY());
		int grp = key;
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
		// Persist every lesson so a crash or game exit cannot erase recent learning.
		saveBrain();
	}

	void save() { saveBrain(); }

	void resetBrain() {
		bias.clear();
		pad.clear();
		unsafeOrbs.clear();
		pendingOrbKey = 0;
		pendingOrbObjectID = 0;
		pendingOrbAge = 99.f;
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

		// Move/Rotate triggers update GameObject positions during postUpdate.
		// Refresh the actual collision geometry before making any prediction.
		refreshWorldObjects();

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
		sincePress += dt;

		trackJump(p, dt);

		if (holdLeft > 0.f) {
			holdLeft -= dt;
			if (holdLeft <= 0.f) setHeld(pl, false);
		}

		if (pendingOrbKey != 0) {
			pendingOrbAge += dt;
			if (pendingOrbAge > 2.0f) {
				pendingOrbKey = 0;
				pendingOrbObjectID = 0;
			}
		}

		// Ship/UFO/Wave, Ball/Swing, Spider, Platformer, and Cube/Robot
		// each need their own input and movement model.
		if (p->m_isSideways) {
			// The predictor is vertical-axis based; do not guess when gameplay
			// rotation turns the gravity axis sideways.
			setHeld(pl, false);
			setPlatformerDirection(pl, 2, false, leftHeld);
			setPlatformerDirection(pl, 3, false, rightHeld);
			return;
		}
		if (!p->m_isDashing && activateTouchingOrb(pl, p)) return;

		if (pl->m_isPlatformer || p->m_isPlatformer) {
			platformerControl(pl, p, px, py, dt);
		} else {
			setPlatformerDirection(pl, 2, false, leftHeld);
			setPlatformerDirection(pl, 3, false, rightHeld);
			if (p->m_isShip || p->m_isBird || p->m_isDart) {
				calibrateFly(p, dt);
				flyControl(pl, p, px, py, dt);
			} else if (p->m_isBall || p->m_isSwing) {
				calibrateGravityMode(p, dt);
				gravityModeControl(pl, p, px, py, dt);
			} else if (p->m_isSpider) {
				spiderControl(pl, p, px, py, dt);
			} else {
				jumpControl(pl, p, dt); // Cube and Robot
			}
		}
	}

private:
	// tunables
	static constexpr float HAZ_SCALE = 0.6f;       // real spike hitbox vs. its picture
	static constexpr float HAZ_PLAYER_HALF = 10.f; // player hitbox vs. hazards
	int planningHorizon() const { return 70 + (int)std::round(t() * 20.f); } // 70..90 frames
	float collisionMargin() const { return lerp(2.25f, 0.75f, t()); }

	std::vector<Obstacle> obs;
	std::vector<const Obstacle*> planNear;
	std::vector<PortalInfo> portals;
	std::vector<EffectGameObject*> moveTriggers, rotateTriggers;
	std::vector<EnterEffectObject*> enterMoveTriggers, enterRotateTriggers;
	int detectedMoveTriggers = 0, detectedRotateTriggers = 0, hiddenCollisionObjects = 0;
	std::unordered_map<int, float> bias;   // grp -> shift in frames (+ = click earlier)
	std::unordered_map<int, float> pad;    // key -> extra clearance (flying)
	std::unordered_map<int, bool> unsafeOrbs; // orb key -> caused a recent death
	int pendingOrbKey = 0, pendingOrbObjectID = 0;
	float pendingOrbAge = 99.f;
	std::unordered_map<int, float> jitter; // per attempt
	std::unordered_map<int, bool> skipped; // per attempt
	std::unordered_map<int, int> streak, lastDir;
	bool held = false, haveLastX = false, haveSpeed = false;
	bool leftHeld = false, rightHeld = false;
	bool windowOpen = false, tracking = false, trackingRobot = false;
	float gravityModeG[2] = {};
	bool gravityModeGSeen[2] = {};
	float lastModeVy = 0.f;
	int lastGravityMode = -1;
	bool lastModeUpsideDown = false, haveModeSample = false;
	float trackingHold = 0.f, plannedRobotHold = 0.15f;
	static constexpr int ROBOT_HOLD_COUNT = 5;
	float robotJumpV[ROBOT_HOLD_COUNT] = {};
	bool robotJumpSeen[ROBOT_HOLD_COUNT] = {};
	float holdLeft = 0.f, sinceClick = 9.f, sincePress = 9.f, lastX = 0.f, retarget = 0.f, targetY = 0.f;
	float speed = 311.f, elapsed = 0.f;
	float jumpV = 11.18f, grav = 0.958f; // self-calibrating cube physics (per 60Hz frame)
	float jStartY = 0.f, jPeak = 0.f, jFrames = 0.f;
	float stateJumpV[4] = {}, stateGrav[4] = {};
	bool stateJumpSeen[4] = {};
	int trackingState = 0;
	int levelID = 0;
	std::mt19937 rng{std::random_device{}()};

	static float lerp(float a, float b, float t) { return a + (b - a) * std::clamp(t, 0.f, 1.f); }
	float t() const { return std::clamp(skill / 50.f, 0.f, 1.f); }
	static int keyOf(float x, float y) { return (int)x * 31 + (int)y; }

	int jumpState(const PlayerObject* p) const {
		int state = p->m_vehicleSize < 0.8f ? 1 : 0;
		if (p->m_isUpsideDown) state |= 2;
		return state;
	}

	float jumpVelocityFor(const PlayerObject* p) const {
		int state = jumpState(p);
		if (stateJumpSeen[state]) return stateJumpV[state];
		return jumpV * ((state & 1) ? 0.86f : 1.f);
	}

	float gravityFor(const PlayerObject* p) const {
		int state = jumpState(p);
		return stateJumpSeen[state] ? stateGrav[state] : grav;
	}

	static Box rectBox(const cocos2d::CCRect& rc) {
		return {rc.getMinX(), rc.getMaxX(), rc.getMinY(), rc.getMaxY()};
	}

	static Box expandBox(const Box& b, float amount) {
		return {b.l - amount, b.r + amount, b.b - amount, b.t + amount};
	}

	void refreshWorldObjects() {
		bool resort = false;
		for (auto& ob : obs) {
			if (!ob.source) continue;
			Box old = ob.r;
			Box live = rectBox(ob.source->getObjectRect());
			float pad = ob.dynamicPad;
			ob.r = expandBox(live, pad);
			if (ob.hazard && pad > 0.f) {
				// Don't shrink a transformed hazard to its original picture hitbox.
				ob.inner = ob.r;
			} else {
				float cx = (live.l + live.r) * 0.5f;
				float cy = (live.b + live.t) * 0.5f;
				float hw = (live.r - live.l) * 0.5f * HAZ_SCALE;
				float hh = (live.t - live.b) * 0.5f * HAZ_SCALE;
				ob.inner = {cx - hw - pad, cx + hw + pad, cy - hh - pad, cy + hh + pad};
			}
			if (std::abs(old.l - ob.r.l) > 0.1f || std::abs(old.r - ob.r.r) > 0.1f ||
				std::abs(old.b - ob.r.b) > 0.1f || std::abs(old.t - ob.r.t) > 0.1f)
				resort = true;
		}
		for (auto& portal : portals) {
			if (!portal.source) continue;
			portal.r = rectBox(portal.source->getObjectRect());
		}
		if (resort)
			std::sort(obs.begin(), obs.end(), [](auto& a, auto& b) { return a.r.l < b.r.l; });
		std::sort(portals.begin(), portals.end(), [](auto& a, auto& b) { return a.r.l < b.r.l; });
	}

	bool hasStatePortalBeforeObstacle(float playerX, float obstacleX, float halfSize) const {
		for (const auto& portal : portals) {
			if (portal.objectID != 10 && portal.objectID != 11 &&
				portal.objectID != 99 && portal.objectID != 101) continue;
			// Let the live player state update on portal entry, then re-plan using
			// the actual mini/normal size and gravity flags on the next frame.
			if (portal.r.r >= playerX - halfSize && portal.r.l < obstacleX)
				return true;
		}
		return false;
	}

	float robotHoldAt(int i) const {
		static constexpr float holds[ROBOT_HOLD_COUNT] = {0.04f, 0.08f, 0.14f, 0.22f, 0.34f};
		return holds[std::clamp(i, 0, ROBOT_HOLD_COUNT - 1)];
	}

	int robotHoldIndex(float hold) const {
		int best = 0;
		for (int i = 1; i < ROBOT_HOLD_COUNT; i++)
			if (std::abs(robotHoldAt(i) - hold) < std::abs(robotHoldAt(best) - hold)) best = i;
		return best;
	}

	float robotVelocityForHold(float hold) const {
		int i = robotHoldIndex(hold);
		float normalized = std::clamp((hold - 0.04f) / 0.30f, 0.f, 1.f);
		// A conservative starting curve; measured jumps replace these estimates.
		float estimate = jumpV * (0.84f + 0.32f * std::pow(normalized, 0.8f));
		return robotJumpSeen[i] ? robotJumpV[i] : estimate;
	}

	void loadRobotModel() {
		auto data = Mod::get()->getSavedValue<std::string>("robot_model_v1", "");
		std::stringstream ss(data);
		std::string item;
		while (std::getline(ss, item, ';')) {
			int i = -1; float v = 0.f;
			if (sscanf(item.c_str(), "%d:%f", &i, &v) == 2 && i >= 0 && i < ROBOT_HOLD_COUNT && v > 1.f && v < 30.f) {
				robotJumpV[i] = v;
				robotJumpSeen[i] = true;
			}
		}
	}

	void saveRobotModel() {
		std::ostringstream s;
		for (int i = 0; i < ROBOT_HOLD_COUNT; i++)
			if (robotJumpSeen[i]) s << i << ":" << robotJumpV[i] << ";";
		Mod::get()->setSavedValue<std::string>("robot_model_v1", s.str());
	}

	bool canPress() const { return sincePress >= 1.f / (float)maxCPS; }

	// The basic jump orbs below have a predictable upward impulse. Gravity,
	// drop, dash, teleport and custom/group orbs are left alone until their
	// individual movement effects can be simulated safely.
	static bool isPredictableJumpOrb(int id) {
		return id == 36 || id == 141 || id == 1022; // yellow, pink, red
	}

	static int orbKey(const RingObject* orb) {
		// m_uniqueID is assigned to each placed level object and remains stable
		// between attempts; combine it with the object ID for extra separation.
		return (orb->m_uniqueID * 31) ^ orb->m_objectID;
	}

	bool orbTrajectorySafe(PlayLayer* pl, PlayerObject* p, RingObject* orb) {
		// The current simulator models normal-gravity cube/robot arcs. Do not
		// guess for inverted gravity, platformer mode, or custom trigger orbs.
		if (p->m_isUpsideDown || p->m_isShip || p->m_isBird || p->m_isDart ||
			p->m_isBall || p->m_isSpider || p->m_isSwing || pl->m_isPlatformer)
			return false;

		CCRect pr = p->getObjectRect();
		float cx = pr.getMidX(), cy = pr.getMidY();
		float hs = std::clamp(pr.size.width * 0.5f - 2.f, 8.f, 20.f);
		float vx = speed / 60.f;
		float look = lerp(220.f, 900.f, t());

		planNear.clear();
		auto it = std::lower_bound(obs.begin(), obs.end(), cx - 80.f,
			[](const Obstacle& o, float x) { return o.r.l < x; });
		for (; it != obs.end() && it->r.l <= cx + hs + look; ++it) {
			if (it->r.r > cx - 30.f) planNear.push_back(&*it);
		}

		float impulse = p->m_isRobot ? robotVelocityForHold(robotHoldAt(0)) : jumpV;
		if (orb->m_objectID == 141) impulse *= 0.80f; // pink: shorter hop
		else if (orb->m_objectID == 1022) impulse *= 1.25f; // red: stronger hop

		// A standard orb replaces the current vertical motion with a jump-like
		// impulse. Simulate the full arc and its landing against nearby objects.
		const float floorCenter = 90.f + hs;
		return simJump(cx, cy, hs, vx, 0, floorCenter, impulse,
			true, pl->m_maxGameplayY);
	}

	bool activateTouchingOrb(PlayLayer* pl, PlayerObject* p) {
		if (!p->m_touchingRings || p->m_controlsDisabled) return false;

		RingObject* target = nullptr;
		int targetKey = 0;
		for (auto* object : CCArrayExt<GameObject*>(p->m_touchingRings)) {
			if (!object || !isPredictableJumpOrb(object->m_objectID)) continue;
			auto* orb = static_cast<RingObject*>(object);

			// Skip decorative/no-touch rings, spawn-only rings, disabled rings,
			// custom group activators, and rings already activated by P1.
			if (orb->m_isNoTouch || orb->m_isDisabled || orb->m_isSpawnOnly ||
				orb->m_claimTouch || orb->m_activateGroup || orb->m_targetGroupID > 0)
				continue;
			if (orb->hasBeenActivatedByPlayer(p)) continue;

			int key = orbKey(orb);
			if (unsafeOrbs.count(key) && unsafeOrbs[key]) continue;

			// Do not press an orb when the predicted arc intersects a hazard,
			// clips a solid, or fails to reach a safe landing.
			if (!orbTrajectorySafe(pl, p, orb)) continue;

			target = orb;
			targetKey = key;
			break;
		}

		if (!target || !canPress()) return false;

		// Ensure the orb receives a fresh press edge.
		if (held) setHeld(pl, false);
		if (!click(pl, 0.05f)) return false;

		pendingOrbKey = targetKey;
		pendingOrbObjectID = target->m_objectID;
		pendingOrbAge = 0.f;
		return true;
	}

	// releasing is always allowed; pressing obeys the clicks-per-second limit
	bool setHeld(PlayLayer* pl, bool down) {
		if (down == held) return true;
		if (down && !canPress()) return false;
		pl->handleButton(down, 1, true);
		if (down) sincePress = 0.f;
		else holdLeft = 0.f;
		held = down;
		return true;
	}

	bool click(PlayLayer* pl, float holdTime) {
		if (!setHeld(pl, true)) return false;
		holdLeft = holdTime;
		sinceClick = 0.f;
		return true;
	}

	bool setPlatformerDirection(PlayLayer* pl, int button, bool down, bool& state) {
		if (state == down) return true;
		if (down && !canPress()) return false;
		pl->handleButton(down, button, true); // 2 = Left, 3 = Right
		if (down) sincePress = 0.f;
		state = down;
		return true;
	}

	void calibrateGravityMode(PlayerObject* p, float dt) {
		int mode = p->m_isSwing ? 1 : 0;
		float vy = (float)p->m_yVelocity;
		if (haveModeSample && lastGravityMode == mode &&
			lastModeUpsideDown == p->m_isUpsideDown && sinceClick > 0.12f &&
			!p->m_isOnGround && dt > 0.f) {
			float accel = (vy - lastModeVy) / (dt * 60.f);
			float gravityMagnitude = accel * (p->m_isUpsideDown ? 1.f : -1.f);
			if (gravityMagnitude > 0.15f && gravityMagnitude < 2.5f) {
				gravityModeG[mode] = gravityModeGSeen[mode]
					? lerp(gravityModeG[mode], gravityMagnitude, 0.08f)
					: gravityMagnitude;
				gravityModeGSeen[mode] = true;
			}
		}
		lastModeVy = vy;
		lastGravityMode = mode;
		lastModeUpsideDown = p->m_isUpsideDown;
		haveModeSample = true;
	}

	float simGravityMode(PlayerObject* p, float x0, float y0, float vy0,
		float HS, float vxf, int flipAt, float gravity, float minY, float maxY) const {
		float x = x0, y = y0, vy = vy0, snap = 0.f;
		bool inverted = p->m_isUpsideDown;
		const int horizon = flyHorizon();
		float cost = 0.f;
		for (int f = 0; f < horizon; f++) {
			if (flipAt == f) inverted = !inverted;
			float prevBottom = y - HS;
			x += vxf;
			vy += inverted ? gravity : -gravity;
			vy = std::clamp(vy, -16.f, 16.f);
			y += vy;
			if (y - HS < minY || y + HS > maxY)
				return 100000.f - (float)f * 100.f + cost;

			int collision = check(x, y, prevBottom, vy, true, HS, nullptr, snap, inverted);
			if (collision == 1)
				return 100000.f - (float)f * 100.f + cost;
			if (collision == 2) {
				y = snap;
				vy = 0.f;
			}

			for (const auto* o : planNear) {
				if (!o->hazard) continue;
				float dx = std::max({o->inner.l - (x + HS), (x - HS) - o->inner.r, 0.f});
				float dy = std::max({o->inner.b - (y + HS), (y - HS) - o->inner.t, 0.f});
				float gap = std::sqrt(dx * dx + dy * dy);
				if (gap < 22.f) cost += (22.f - gap) * (22.f - gap) * 0.006f;
			}
		}
		return cost;
	}

	void gravityModeControl(PlayLayer* pl, PlayerObject* p, float px, float py, float dt) {
		if (p->m_isDashing || p->m_controlsDisabled || !canPress()) return;
		CCRect pr = p->getObjectRect();
		float HS = std::clamp(pr.size.width * 0.5f - 3.f, 7.f, 18.f);
		float vxf = std::max(80.f, speed) / 60.f;
		float look = std::min(lerp(180.f, 800.f, t()), vxf * flyHorizon() + 50.f);
		planNear.clear();
		auto it = std::lower_bound(obs.begin(), obs.end(), px - HS - 80.f,
			[](const Obstacle& o, float x) { return o.r.l < x; });
		for (; it != obs.end() && it->r.l <= px + HS + look; ++it)
			if (it->r.r > px - HS - 40.f) planNear.push_back(&*it);

		int mode = p->m_isSwing ? 1 : 0;
		float gravity = gravityModeGSeen[mode] ? gravityModeG[mode] : gravityFor(p);
		if (p->m_isSwing) gravity *= 1.05f;
		float minY = pl->getMinPortalY() + HS;
		float maxY = pl->getMaxPortalY() - HS;
		if (minY >= maxY) { minY = 90.f + HS; maxY = pl->m_maxGameplayY - HS; }

		float bestCost = simGravityMode(p, px, py, (float)p->m_yVelocity,
			HS, vxf, -1, gravity, minY, maxY);
		int bestFlip = -1;
		for (int f = 0; f <= 24; f += 2) {
			float score = simGravityMode(p, px, py, (float)p->m_yVelocity,
				HS, vxf, f, gravity, minY, maxY) + 1.0f + 0.025f * (float)f;
			if (score < bestCost) {
				bestCost = score;
				bestFlip = f;
			}
		}
		if (bestFlip == 0 && sinceClick > 0.055f)
			click(pl, 0.045f);
	}

	// learn the real jump from watching our own jumps
	void trackJump(PlayerObject* p, float dt) {
		if (!tracking) return;
		if (p->m_isBall || p->m_isSpider || p->m_isSwing || p->m_isShip ||
			p->m_isBird || p->m_isDart || p->m_isPlatformer || jumpState(p) != trackingState) {
			tracking = false;
			trackingRobot = false;
			return;
		}
		float y = p->getPositionY();
		jFrames += dt * 60.f;
		float gravityDirection = p->m_isUpsideDown ? -1.f : 1.f;
		jPeak = std::max(jPeak, (y - jStartY) * gravityDirection);
		if (p->m_isOnGround && jFrames > 3.f) {
			bool validRobot = trackingRobot && jPeak > 20.f && jFrames > 7.f && jFrames < 80.f;
			bool validCube = !trackingRobot && std::abs(y - jStartY) < 2.f && jPeak > 20.f && jFrames > 10.f && jFrames < 60.f;
			if (validRobot) {
				// Convert the observed peak into an equivalent launch speed and
				// remember it for the exact Robot button-hold duration used.
				int i = robotHoldIndex(trackingHold);
				float measuredV = std::sqrt(std::max(0.f, 2.f * gravityFor(p) * jPeak));
				if (measuredV > 1.f && measuredV < 30.f) {
					robotJumpV[i] = robotJumpSeen[i] ? lerp(robotJumpV[i], measuredV, 0.35f) : measuredV;
					robotJumpSeen[i] = true;
					saveRobotModel();
				}
			} else if (validCube) {
				float g = 8.f * jPeak / (jFrames * jFrames);
				float v = 4.f * jPeak / jFrames;
				int state = trackingState;
				float calibratedG = std::clamp(g, 0.5f, 1.5f);
				float calibratedV = std::clamp(v, 6.f, 20.f);
				if (stateJumpSeen[state]) {
					stateGrav[state] = lerp(stateGrav[state], calibratedG, 0.3f);
					stateJumpV[state] = lerp(stateJumpV[state], calibratedV, 0.3f);
				} else {
					stateGrav[state] = calibratedG;
					stateJumpV[state] = calibratedV;
					stateJumpSeen[state] = true;
				}
				if (state == 0) {
					grav = stateGrav[state];
					jumpV = stateJumpV[state];
				}
			}
			tracking = false;
			trackingRobot = false;
		}
	}

	// 0 = nothing, 1 = dead, 2 = landed on a block
	int check(float x, float y, float prevBottom, float vy, bool air, float HS,
		const Obstacle** killer, float& snapY, bool inverted = false) const {
		const float margin = collisionMargin();
		Box hz{x - HAZ_PLAYER_HALF - margin, x + HAZ_PLAYER_HALF + margin,
			y - HAZ_PLAYER_HALF - margin, y + HAZ_PLAYER_HALF + margin};
		float lower = y - HS - margin + ((!air && !inverted) ? 4.f : 0.f);
		float upper = y + HS + margin - ((!air && inverted) ? 4.f : 0.f);
		Box pb{x - HS - margin, x + HS + margin, lower, upper};
		float prevTop = prevBottom + 2.f * HS;
		bool land = false;
		for (auto o : planNear) {
			if (o->hazard) {
				Box safeInner{o->inner.l - margin, o->inner.r + margin,
					o->inner.b - margin, o->inner.t + margin};
				if (boxHit(hz, safeInner)) {
					if (killer) *killer = o;
					return 1;
				}
			} else if (boxHit(pb, o->r)) {
				if (!inverted && air && vy <= 0.f && prevBottom >= o->r.t - 6.f) {
					snapY = o->r.t + HS;
					land = true;
				} else if (inverted && air && vy >= 0.f && prevTop <= o->r.b + 6.f) {
					snapY = o->r.b - HS;
					land = true;
				} else {
					if (killer) *killer = o;
					return 1;
				}
			}
		}
		return land ? 2 : 0;
	}

	int walkFrames(float cx, float cy, float HS, float vxf, int& blockerGrp, bool inverted = false) const {
		float x = cx, snap = 0.f;
		const Obstacle* k = nullptr;
		const int horizon = planningHorizon();
		for (int i = 0; i < horizon; i++) {
			x += vxf;
			if (check(x, cy, cy - HS, 0.f, false, HS, &k, snap, inverted) == 1) {
				blockerGrp = k ? k->grp : 0;
				return i;
			}
		}
		return planningHorizon();
	}

	// would a jump started after tWait frames of walking be survived?
	bool simJump(float cx, float cy, float HS, float vxf, int tWait, float groundCy,
		float launchV = -1.f, bool useGroundPlane = true, float maxY = 1000000.f,
		bool inverted = false, float gravity = -1.f, float minY = -1000000.f) const {
		float x = cx, y = cy, snap = 0.f;
		float g = gravity > 0.f ? gravity : grav;
		for (int i = 0; i < tWait; i++) {
			x += vxf;
			if (check(x, y, y - HS, 0.f, false, HS, nullptr, snap, inverted) == 1) return false;
		}
		float vy = launchV > 0.f ? launchV : jumpV;
		vy = inverted ? -std::abs(vy) : std::abs(vy);
		bool landed = false;
		for (int i = 0; i < 80; i++) {
			float prevB = y - HS;
			x += vxf;
			if (inverted) {
				y += vy + 0.5f * g;
				vy += g;
				if (y < minY) return false;
			} else {
				y += vy - 0.5f * g;
				vy -= g;
				if (y > maxY) return false;
			}
			int r = check(x, y, prevB, vy, true, HS, nullptr, snap, inverted);
			if (r == 1) return false;
			if (r == 2) { y = snap; landed = true; break; }
			if (useGroundPlane && ((!inverted && y <= groundCy && vy < 0.f) ||
				(inverted && y >= groundCy && vy > 0.f))) {
				y = groundCy; landed = true; break;
			}
		}
		if (!landed) return false;
		for (int k = 0; k < 8; k++) {
			x += vxf;
			if (check(x, y, y - HS, 0.f, false, HS, nullptr, snap, inverted) == 1) return false;
		}
		return true;
	}

	// cube / robot / ball / spider
	void jumpControl(PlayLayer* pl, PlayerObject* p, float dt) {
		if (!p->m_isOnGround) { windowOpen = false; return; }
		if (sinceClick < lerp(0.25f, 0.f, t())) return;
		if (!canPress()) return; // clicks-per-second limit

		CCRect pr = p->getObjectRect();
		float cx = pr.getMidX(), cy = pr.getMidY();
		float HS = std::clamp(pr.size.width * 0.5f - 2.f, 8.f, 20.f);
		float vxf = speed / 60.f;
		float look = lerp(150.f, 850.f, t());

		planNear.clear();
		auto it = std::lower_bound(obs.begin(), obs.end(), cx - 200.f,
			[](const Obstacle& o, float x) { return o.r.l < x; });
		for (; it != obs.end() && it->r.l <= cx + HS + look; ++it) {
			if (it->r.r > cx - 40.f) planNear.push_back(&*it);
		}

		int grp = 0;
		int W = walkFrames(cx, cy, HS, vxf, grp, p->m_isUpsideDown);
		if (W >= planningHorizon()) { windowOpen = false; return; }
		float nextObstacleX = std::numeric_limits<float>::max();
		for (auto* obstacle : planNear)
			if (obstacle->r.r > cx) nextObstacleX = std::min(nextObstacleX, obstacle->r.l);
		if (nextObstacleX < std::numeric_limits<float>::max() &&
			hasStatePortalBeforeObstacle(cx, nextObstacleX, HS)) {
			windowOpen = false;
			return;
		}
		float modelJumpV = jumpVelocityFor(p);
		float modelGravity = gravityFor(p);
		bool invertedGravity = p->m_isUpsideDown;

		auto doJump = [&](float robotHold) {
			float holdTime = p->m_isRobot ? robotHold : 0.06f;
			// A jump needs a fresh press edge, even after a mode transition.
			if (held) setHeld(pl, false);
			if (!click(pl, holdTime)) return;
			windowOpen = false;
			elapsed = 0.f;
			tracking = true;
			trackingRobot = p->m_isRobot;
			trackingHold = holdTime;
			trackingState = jumpState(p);
			jStartY = p->getPositionY();
			jPeak = 0.f;
			jFrames = 0.f;
		};

		// human mistakes: sometimes forgets this obstacle completely
		if (!skipped.count(grp)) {
			float missProb = std::max(0.f, 0.3f * (1.f - t() / 0.7f));
			skipped[grp] = std::bernoulli_distribution(missProb)(rng);
		}
		if (skipped[grp]) return;

		int last = -1;
		float selectedHold = 0.20f;
		if (p->m_isRobot) {
			// Robot jumps have variable height. Evaluate several press durations
			// and choose a duration whose predicted path is safe for this route.
			int candidateLast[ROBOT_HOLD_COUNT] = {};
			bool candidateSafe[ROBOT_HOLD_COUNT] = {};
			float candidateScore[ROBOT_HOLD_COUNT] = {};
			for (int h = 0; h < ROBOT_HOLD_COUNT; h++) {
				float hold = robotHoldAt(h);
				float launchV = robotVelocityForHold(hold);
				if (p->m_vehicleSize < 0.8f) launchV *= 0.86f;
				std::vector<char> ok(W, 0);
				int candidate = -1;
				for (int tt = 0; tt < W; tt++) {
					ok[tt] = simJump(cx, cy, HS, vxf, tt, cy, launchV, true,
						pl->m_maxGameplayY, invertedGravity, modelGravity, pl->getMinPortalY()) ? 1 : 0;
					if (ok[tt]) candidate = tt;
				}
				if (candidate < 0) continue;
				int first = candidate;
				while (first > 0 && ok[first - 1]) first--;
				// Wait until this duration's safe window reaches the present.
				if (first != 0) continue;
				candidateSafe[h] = true;
				candidateLast[h] = candidate;
				// Prefer a wider timing window, with a small preference for the
				// shortest jump that clears the route.
				candidateScore[h] = (float)(candidate + 1) - hold * 5.f;
			}

			int chosen = -1;
			int previous = robotHoldIndex(plannedRobotHold);
			if (windowOpen && candidateSafe[previous]) chosen = previous;
			if (chosen < 0) {
				for (int h = 0; h < ROBOT_HOLD_COUNT; h++)
					if (candidateSafe[h] && (chosen < 0 || candidateScore[h] > candidateScore[chosen]))
						chosen = h;
			}
			if (chosen < 0) {
				windowOpen = false;
				return;
			}
			plannedRobotHold = robotHoldAt(chosen);
			selectedHold = plannedRobotHold;
			last = candidateLast[chosen];
		} else {
			std::vector<char> ok(W, 0);
			for (int tt = 0; tt < W; tt++) {
				ok[tt] = simJump(cx, cy, HS, vxf, tt, cy, modelJumpV, true,
					pl->m_maxGameplayY, invertedGravity, modelGravity, pl->getMinPortalY()) ? 1 : 0;
				if (ok[tt]) last = tt;
			}
			if (last < 0) {
				if (W <= 6) doJump(0.20f);
				return;
			}
			int first = last;
			while (first > 0 && ok[first - 1]) first--;
			if (first > 0) { windowOpen = false; return; }
		}

		if (!windowOpen) { windowOpen = true; elapsed = 0.f; }
		else elapsed += dt * 60.f;

		if (!jitter.count(grp)) {
			float sigma = lerp(6.f, 0.f, t());
			jitter[grp] = sigma > 0.f ? std::normal_distribution<float>(0.f, sigma)(rng) : 0.f;
		}
		float shift = bias[grp] + jitter[grp];

		// Low skill tends to wait later in the safe window; high skill aims
		// closer to its center, leaving room for small physics/timing errors.
		float safePoint = lerp((float)last * 0.85f, (float)last * 0.5f, t());
		// Positive learned bias means "jump earlier". Clamp the adjusted target
		// to the safe window so old lessons cannot push the bot past its limits.
		float targetFrame = std::clamp(safePoint - shift, 0.f, (float)last);
		if (last == 0 || elapsed >= targetFrame) doJump(selectedHold);
	}

	void spiderControl(PlayLayer* pl, PlayerObject* p, float px, float py, float dt) {
		if (!p->m_isOnGround || p->m_isDashing || p->m_controlsDisabled ||
			!canPress() || sinceClick < 0.06f) {
			windowOpen = false;
			return;
		}
		CCRect pr = p->getObjectRect();
		float HS = std::clamp(pr.size.width * 0.5f - 3.f, 7.f, 18.f);
		float cx = pr.getMidX(), cy = pr.getMidY();
		float vxf = std::max(80.f, speed) / 60.f;
		float look = std::min(lerp(180.f, 700.f, t()), vxf * 36.f + 50.f);
		planNear.clear();
		auto it = std::lower_bound(obs.begin(), obs.end(), cx - HS - 60.f,
			[](const Obstacle& o, float x) { return o.r.l < x; });
		for (; it != obs.end() && it->r.l <= cx + HS + look; ++it)
			if (it->r.r > cx - HS - 30.f) planNear.push_back(&*it);

		int blocker = 0;
		int currentWindow = walkFrames(cx, cy, HS, vxf, blocker, p->m_isUpsideDown);
		if (currentWindow > 18) return;

		bool inverted = p->m_isUpsideDown;
		bool targetInverted = !inverted;
		float targetY = inverted ? -std::numeric_limits<float>::max()
			: std::numeric_limits<float>::max();
		const Obstacle* target = nullptr;
		for (const auto* o : planNear) {
			if (o->hazard || o->dynamicPad > 0.f) continue;
			if (o->r.l >= cx + HS || o->r.r <= cx - HS) continue;
			if (!inverted && o->r.b > cy + HS + 4.f) {
				float candidate = o->r.b - HS;
				if (candidate < targetY) { targetY = candidate; target = o; }
			} else if (inverted && o->r.t < cy - HS - 4.f) {
				float candidate = o->r.t + HS;
				if (candidate > targetY) { targetY = candidate; target = o; }
			}
		}
		if (!target) return;
		if (targetY - HS < pl->getMinPortalY() ||
			targetY + HS > pl->m_maxGameplayY) return;

		Box sweep{cx - HS, cx + HS, std::min(cy, targetY) - HS,
			std::max(cy, targetY) + HS};
		Box landing{cx - HS - collisionMargin(), cx + HS + collisionMargin(),
			targetY - HS - collisionMargin(), targetY + HS + collisionMargin()};
		for (const auto* o : planNear) {
			if (o->hazard && (boxHit(sweep, o->inner) || boxHit(landing, o->inner)))
				return;
			if (!o->hazard && o != target && boxHit(landing, o->r))
				return;
		}

		float x = cx, snap = 0.f;
		for (int f = 0; f < 30; f++) {
			x += vxf;
			if (check(x, targetY, targetY - HS, 0.f, false, HS,
				nullptr, snap, targetInverted) == 1) return;
		}
		click(pl, 0.045f);
	}

	void platformerControl(PlayLayer* pl, PlayerObject* p, float px, float py, float dt) {
		if (p->m_controlsDisabled || p->m_isDashing) return;
		setPlatformerDirection(pl, 2, false, leftHeld);
		setPlatformerDirection(pl, 3, true, rightHeld);
		if (std::abs(p->m_platformerXVelocity) > 0.1)
			speed = std::clamp((float)std::abs(p->m_platformerXVelocity) * 60.f, 80.f, 900.f);
		else if (!haveSpeed) speed = 220.f;
		jumpControl(pl, p, dt);
	}

	// ================= ship / ufo / wave =================
	// The bot predicts its own flight: for ~25 possible target heights it
	// simulates the next 0.75 s (with its click limit) and flies to the
	// height where it survives and stays farthest from walls and spikes.
	// Ship/UFO acceleration is measured live, so it adapts to the game.

	enum FlyMode { F_SHIP = 0, F_UFO = 1, F_WAVE = 2 };
	int flyHorizon() const { return 45 + (int)std::round(t() * 15.f); } // 45..60 frames

	std::vector<float> planPad;
	float aUp = 0.6f, aDown = -0.45f, vmax = 6.f, ufoImp = 8.f, lastVy = 0.f;
	bool haveVy = false, prevHeld = false, justClicked = false;

	void calibrateFly(PlayerObject* p, float dt) {
		if (p->m_isDart) { haveVy = false; return; }
		float vy = (float)p->m_yVelocity;
		float gravityDirection = p->m_isUpsideDown ? -1.f : 1.f;
		if (justClicked) {
			if (p->m_isBird && vy * gravityDirection > 1.f)
				ufoImp = lerp(ufoImp, vy * gravityDirection, 0.3f);
			justClicked = false;
			lastVy = vy; haveVy = true; prevHeld = held;
			return;
		}
		vmax = std::clamp(std::max(vmax, std::abs(vy)), 4.f, 16.f);
		if (haveVy && prevHeld == held && !p->m_isOnGround) {
			float a = (vy - lastVy) / (dt * 60.f) * gravityDirection;
			if (std::abs(vy) < vmax * 0.92f && std::abs(a) < 2.f && std::abs(a) > 0.05f) {
				if (p->m_isShip && held) aUp = lerp(aUp, std::clamp(a, 0.1f, 2.f), 0.05f);
				else if (!held) aDown = lerp(aDown, std::clamp(a, -2.f, -0.1f), 0.05f);
			}
		}
		lastVy = vy; haveVy = true; prevHeld = held;
	}

	// should the button be down right now to head for height c?
	bool flyWant(int mode, float y, float vy, float c, float dead, bool heldSim,
		int sinceP, int minGap) const {
		bool want;
		if (mode == F_WAVE) {
			want = y < c;
		} else if (mode == F_SHIP) {
			float stop = vy > 0.f ? (vy * vy) / (2.f * -aDown) : -(vy * vy) / (2.f * aUp);
			want = (y + stop) < c - dead * 0.3f;
		} else {
			want = (vy <= 1.f && y + vy * 3.f < c - dead * 0.3f);
		}
		if (want && !heldSim && sinceP < minGap) want = false; // clicks-per-second limit
		return want;
	}

	static Box grow(const Box& b, float e) { return {b.l - e, b.r + e, b.b - e, b.t + e}; }

	// lower is better; >= 1e4 means "crashes"
	float simFly(int mode, float x0, float y0, float vy0, bool held0, float c,
		float HS, float vxf, float dead, float minY, float maxY, bool inverted) const {
		float x = x0, y = y0, vy = vy0, cost = 0.f;
		float gravityDirection = inverted ? -1.f : 1.f;
		bool h = held0;
		int sinceP = (int)(sincePress * 60.f);
		int minGap = std::max(1, (int)std::ceil(60.f / (float)maxCPS));
		float margin = collisionMargin();
		float HH = ((mode == F_WAVE) ? 4.f : HAZ_PLAYER_HALF - 1.f) + margin;
		float hs = ((mode == F_WAVE) ? 7.f : HS) + margin;

		const int horizon = flyHorizon();
		for (int f = 0; f < horizon; f++) {
			bool want = flyWant(mode, y * gravityDirection, vy * gravityDirection,
				c * gravityDirection, dead, mode == F_UFO ? false : h, sinceP, minGap);
			if (mode == F_WAVE) {
				if (want && !h) sinceP = 0; else sinceP++;
				h = want;
				y += (want ? vxf : -vxf) * gravityDirection;
			} else if (mode == F_SHIP) {
				if (want && !h) sinceP = 0; else sinceP++;
				h = want;
				vy += (want ? aUp : aDown) * gravityDirection;
				vy = std::clamp(vy, -vmax, vmax);
				y += vy;
			} else {
				if (want) { vy = ufoImp * gravityDirection; sinceP = 0; }
				else { vy += aDown * gravityDirection; sinceP++; }
				vy = std::clamp(vy, -vmax, vmax);
				y += vy;
			}
			x += vxf;

			// Geometry Dash treats leaving the active portal/play-area bounds as
			// out-of-bounds. Reject a trajectory before choosing that input path.
			if (y < minY || y > maxY)
				return 1e5f - f * 100.f + cost;

			for (size_t i = 0; i < planNear.size(); i++) {
				auto o = planNear[i];
				float pd = planPad[i];
				if (o->hazard) {
					Box hz{x - HH, x + HH, y - HH, y + HH};
					if (boxHit(hz, grow(o->inner, pd + margin))) return 1e5f - f * 100.f + cost;
					continue;
				}
				Box rr = grow(o->r, pd * 0.5f + margin * 0.5f);
				Box pb{x - hs, x + hs, y - hs, y + hs};
				if (boxHit(pb, rr)) {
					float penX = std::min(x + hs - rr.l, rr.r - (x - hs));
					float pyTop = rr.t - (y - hs);
					float pyBot = (y + hs) - rr.b;
					float penY = std::min(pyTop, pyBot);
					if (penY <= penX + 0.001f) { // touched top/bottom: slide, don't die
						if (pyTop < pyBot) { y = rr.t + hs; if (vy < 0.f) vy = 0.f; }
						else { y = rr.b - hs; if (vy > 0.f) vy = 0.f; }
					} else {
						return 1e5f - f * 100.f + cost; // hit a wall
					}
				}
				// prefer staying away from things
				if (x > rr.l - hs - 10.f && x < rr.r + hs + 10.f) {
					float gap = std::max(rr.b - (y + hs), (y - hs) - rr.t);
					if (gap < 20.f) {
						float g = std::max(gap, 0.f);
						cost += (20.f - g) * (20.f - g) * 0.005f;
					}
				}
			}
		}
		return cost;
	}

	void flyControl(PlayLayer* pl, PlayerObject* p, float px, float py, float dt) {
		int mode = p->m_isDart ? F_WAVE : (p->m_isBird ? F_UFO : F_SHIP);
		CCRect pr = p->getObjectRect();
		float HS = std::clamp(pr.size.width * 0.5f - 4.f, 6.f, 14.f);
		float vxf = speed / 60.f;
		float vy = (float)p->m_yVelocity;
		float dead = lerp(18.f, 3.f, t());
		float minY = pl->getMinPortalY() + HS;
		float maxY = pl->getMaxPortalY() - HS;
		if (minY >= maxY) { minY = 90.f + HS; maxY = pl->m_maxGameplayY - HS; }

		retarget -= dt;
		if (retarget <= 0.f) {
			retarget = lerp(0.25f, 0.02f, t());

			float look = std::min(lerp(150.f, 850.f, t()), vxf * flyHorizon() + 60.f);
			planNear.clear();
			planPad.clear();
			auto it = std::lower_bound(obs.begin(), obs.end(), px - 200.f,
				[](const Obstacle& o, float x) { return o.r.l < x; });
			for (; it != obs.end() && it->r.l <= px + HS + look; ++it) {
				if (it->r.r > px - 40.f) {
					planNear.push_back(&*it);
					planPad.push_back(pad.count(it->key) ? pad[it->key] : 0.f);
				}
			}

			float bestC = py, bestCost = 1e9f;
			bool invertedGravity = p->m_isUpsideDown;
			auto tryC = [&](float c, float bonus) {
				float cost = simFly(mode, px, py, vy, held, c, HS, vxf, dead, minY, maxY, invertedGravity)
					+ std::abs(c - py) * 0.01f - bonus;
				if (cost < bestCost) { bestCost = cost; bestC = c; }
			};
			for (int k = -12; k <= 12; k++) tryC(py + k * 15.f, 0.f);
			tryC(targetY, 0.5f); // small preference for the old target (less jitter)

			float sigma = lerp(25.f, 0.f, t());
			targetY = bestC;
			if (sigma > 0.f) targetY += std::normal_distribution<float>(0.f, sigma)(rng);
		}

		int sinceP = (int)(sincePress * 60.f);
		int minGap = std::max(1, (int)std::ceil(60.f / (float)maxCPS));
		float gravityDirection = p->m_isUpsideDown ? -1.f : 1.f;
		bool want = flyWant(mode, py * gravityDirection, vy * gravityDirection,
			targetY * gravityDirection, dead, mode == F_UFO ? false : held, sinceP, minGap);
		if (mode == F_UFO) {
			if (want && sinceClick > 0.04f) {
				justClicked = true;
				click(pl, 0.05f);
			}
		} else {
			setHeld(pl, want);
		}
	}

	// ---------- saving what it learned ----------

	void saveBrain() {
		std::ostringstream s;
		for (auto& [k, v] : bias) s << "b:" << k << ":" << v << ";";
		for (auto& [k, v] : pad) s << "p:" << k << ":" << v << ";";
		for (auto& [k, v] : streak) s << "s:" << k << ":" << v << ";";
		for (auto& [k, v] : lastDir) s << "d:" << k << ":" << v << ";";
		for (auto& [k, v] : unsafeOrbs) if (v) s << "u:" << k << ":1;";
		Mod::get()->setSavedValue<std::string>(fmt::format("brain2_{}", levelID), s.str());
		Mod::get()->setSavedValue<int>("skill50", skill);
		Mod::get()->setSavedValue<int>("maxcps", maxCPS);
		saveRobotModel();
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
				if (type == 'b') bias[key] = val;
				else if (type == 'p') pad[key] = val;
				else if (type == 's') streak[key] = (int)val;
				else if (type == 'd') lastDir[key] = (int)val;
				else if (type == 'u' && val > 0.5f) unsafeOrbs[key] = true;
			}
		}
	}
};
