// GMD Assistant v2.0.2 - click assistant for Geode 5.x, GD 2.2081
//
// Input path in GD 2.2081: real taps arrive in GJBaseGameLayer::handleButton(down, button, isPlayer1).
// We hook it to (a) measure the player's CPS and (b) swallow real taps while the assistant drives.
// The assistant itself runs once per physics step from GJBaseGameLayer::processCommands.
//
// Features
//  - Wave / Ship tabs: spam at the chosen CPS once the player taps fast enough (Req Cps),
//    stops `Release` ms after the player stops tapping.
//  - Assist tab: per game mode  Off / Assist / Auto.
//      Wave / Ship: Assist = sound hint, Auto = the mod steers the wave / ship.
//      Other modes: Assist = input buffer (an early tap waits and is played at the right moment),
//                   Auto = the mod taps by itself at the right moment.
//  - The whole level is indexed once when it starts (solid blocks, hazards, slopes) and used for look-ahead.

#include <Geode/Geode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/CCScheduler.hpp>
#ifndef GEODE_IS_MOBILE
#include <Geode/modify/CCKeyboardDispatcher.hpp>
#endif
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/TextInput.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <string>
#include <vector>

using namespace geode::prelude;

// ============================ Game modes ============================

namespace {

enum AMode { A_CUBE, A_SHIP, A_BALL, A_UFO, A_WAVE, A_ROBOT, A_SPIDER, A_SWING, A_COUNT };

char const* const AMODE_NAMES[A_COUNT] = {"Cube", "Ship", "Ball", "UFO", "Wave", "Robot", "Spider", "Swing"};

// Auto (the mod plays by itself) exists for every game mode.
bool canAuto(int) {
	return true;
}

int currentAMode(PlayerObject* p) {
	if (p->m_isShip) return A_SHIP;
	if (p->m_isBird) return A_UFO;
	if (p->m_isBall) return A_BALL;
	if (p->m_isDart) return A_WAVE;
	if (p->m_isRobot) return A_ROBOT;
	if (p->m_isSpider) return A_SPIDER;
	if (p->m_isSwing) return A_SWING;
	return A_CUBE;
}

char const* assistName(int level) {
	return level == 0 ? "Off" : (level == 1 ? "Assist" : "Auto");
}

// ============================ Config ============================

struct Config {
	bool waveOn = true;
	float waveCps = 20.f;
	float waveReq = 10.f;
	float waveRelease = 150.f;  // ms without a tap after which the spam stops
	bool waveFollow = true;     // follow the corridor (read blocks / spikes)

	bool shipOn = true;
	float shipCps = 20.f;
	float shipReq = 10.f;
	float shipRelease = 150.f;  // ms without a tap after which the spam stops
	float shipGain = 1.f;       // tuning of the straight-fly controller

	int assist[A_COUNT] = {0, 0, 0, 0, 0, 0, 0, 0}; // 0 = Off, 1 = Assist, 2 = Auto

	float bufferMs = 250.f;     // input buffer: longest time an early tap is held (non Wave / Ship modes)
	float tps = 240.f;          // game speed relative to 240 TPS
	int input = 0;              // 0 = P1, 1 = P2, 2 = both
	std::string hotkey = "F8";  // desktop only
};
Config CFG;
bool g_cfgLoaded = false;

void loadCfg() {
	auto m = Mod::get();
	CFG.waveOn = m->getSavedValue<bool>("wave-on", true);
	CFG.waveCps = m->getSavedValue<float>("wave-cps", 20.f);
	CFG.waveReq = m->getSavedValue<float>("wave-req", 10.f);
	CFG.waveRelease = m->getSavedValue<float>("wave-release", 150.f);
	CFG.waveFollow = m->getSavedValue<bool>("wave-follow", true);
	CFG.shipOn = m->getSavedValue<bool>("ship-on", true);
	CFG.shipCps = m->getSavedValue<float>("ship-cps", 20.f);
	CFG.shipReq = m->getSavedValue<float>("ship-req", 10.f);
	CFG.shipRelease = m->getSavedValue<float>("ship-release", 150.f);
	CFG.shipGain = m->getSavedValue<float>("ship-gain", 1.f);
	CFG.bufferMs = m->getSavedValue<float>("buffer-ms", 250.f);
	CFG.tps = m->getSavedValue<float>("tps", 240.f);
	CFG.input = m->getSavedValue<int>("input", 0);
	CFG.hotkey = m->getSavedValue<std::string>("hotkey", "F8");
	for (int i = 0; i < A_COUNT; i++) {
		int v = m->getSavedValue<int>(fmt::format("assist-{}", i), 0);
		if (v < 0 || v > 2 || (v == 2 && !canAuto(i))) v = canAuto(i) ? 0 : (v > 0 ? 1 : 0);
		CFG.assist[i] = v;
	}
}

void ensureCfg() {
	if (g_cfgLoaded) return;
	g_cfgLoaded = true;
	loadCfg();
}

void saveCfg() {
	auto m = Mod::get();
	m->setSavedValue<bool>("wave-on", CFG.waveOn);
	m->setSavedValue<float>("wave-cps", CFG.waveCps);
	m->setSavedValue<float>("wave-req", CFG.waveReq);
	m->setSavedValue<float>("wave-release", CFG.waveRelease);
	m->setSavedValue<bool>("wave-follow", CFG.waveFollow);
	m->setSavedValue<bool>("ship-on", CFG.shipOn);
	m->setSavedValue<float>("ship-cps", CFG.shipCps);
	m->setSavedValue<float>("ship-req", CFG.shipReq);
	m->setSavedValue<float>("ship-release", CFG.shipRelease);
	m->setSavedValue<float>("ship-gain", CFG.shipGain);
	m->setSavedValue<float>("buffer-ms", CFG.bufferMs);
	m->setSavedValue<float>("tps", CFG.tps);
	m->setSavedValue<int>("input", CFG.input);
	m->setSavedValue<std::string>("hotkey", CFG.hotkey);
	for (int i = 0; i < A_COUNT; i++) {
		m->setSavedValue<int>(fmt::format("assist-{}", i), CFG.assist[i]);
	}
}

float parseNum(std::string const& s, float def, float lo, float hi) {
	if (s.empty()) return def;
	char* end = nullptr;
	float v = std::strtof(s.c_str(), &end);
	if (end == s.c_str() || !std::isfinite(v)) return def;
	return std::clamp(v, lo, hi);
}

// ============================ Runtime state ============================

struct State {
	double now = 0.0;                 // game time (sum of physics steps)
	std::deque<double> presses;       // timestamps of the player's real taps
	bool held = false;                // the player is physically holding
	double holdStart = 0.0;
	double lastPress = -100.0;

	bool assisting = false;
	bool injecting = false;           // true while WE call handleButton
	bool injDown = false;             // current injected state
	int mode = 0;                     // 1 = wave, 2 = ship
	bool autoRun = false;             // the current run is Auto (not the tap-triggered spam)
	bool autoWanted = false;          // Assist tab says Auto for the current game mode
	double pauseUntil = -1.0;         // the player grabbed the controls during Auto

	double phase = 0.0;               // time since assist start
	long periodIdx = -1;
	float duty = 0.5f;                // part of each click period the button is held
	float targetY = 0.f;
	float prevY = 0.f;
	float integ = 0.f;

	// input buffer (Cube, Robot, UFO, Ball, Spider, Swing)
	bool bufOn = false;               // buffer active for the current game mode
	int bufTaps = 0;                  // real taps waiting to be played at the right moment
	double bufSince = 0.0;            // when the oldest waiting tap arrived
	double bufOffAt = -1.0;           // when the played tap is released again
	bool bufSwallowUp = false;        // the matching release of a buffered tap is swallowed
	GameObject* bufLatch = nullptr;   // obstacle the last tap was played for
	GameObject* orbLatch = nullptr;    // jump orb the last Auto tap was played for
	double bufCooldown = -1.0;        // no new played tap before this time

	// sound hints
	double lastBeep = -100.0;
	int hintDir = 0;
	GameObject* latchObj = nullptr;

	std::string status = "Idle";
	double statusT = 0.0;

	void reset() {
		presses.clear();
		held = false;
		assisting = false;
		injDown = false;
		mode = 0;
		autoRun = false;
		autoWanted = false;
		pauseUntil = -1.0;
		bufOn = false;
		bufTaps = 0;
		bufSwallowUp = false;
		bufOffAt = -1.0;
		bufLatch = nullptr;
		bufCooldown = -1.0;
		orbLatch = nullptr;
		phase = 0.0;
		periodIdx = -1;
		integ = 0.f;
		hintDir = 0;
		latchObj = nullptr;
		status = "Idle";
	}
};
State ST;

void setStatus(std::string const& s) {
	if (ST.status != s) ST.status = s;
}

bool isPlay(GJBaseGameLayer* l) {
	return l && l == static_cast<GJBaseGameLayer*>(PlayLayer::get());
}

// ============================ Level analysis ============================
// The whole level is indexed once when it starts: every solid block, hazard and slope,
// sorted by x, so that look-ahead queries around the player are cheap.

struct Solid {
	GameObject* obj;
	float x;
};
std::vector<Solid> g_cache;
GJBaseGameLayer* g_cacheOwner = nullptr;
unsigned g_cacheCount = 0;
unsigned g_lvlHazards = 0;
unsigned g_lvlSolids = 0;
float g_lvlLength = 0.f;

std::vector<Solid> g_orbs; // jump orbs and rings, sorted by x

// Objects the player activates with a tap (not pads, portals or decoration)
bool isOrb(GameObjectType t) {
	switch (t) {
		case GameObjectType::YellowJumpRing:
		case GameObjectType::PinkJumpRing:
		case GameObjectType::RedJumpRing:
		case GameObjectType::GravityRing:
		case GameObjectType::GreenRing:
		case GameObjectType::DropRing:
		case GameObjectType::CustomRing:
		case GameObjectType::DashRing:
		case GameObjectType::GravityDashRing:
		case GameObjectType::SpiderOrb:
		case GameObjectType::TeleportOrb:
			return true;
		default:
			return false;
	}
}

void clearCache() {
	g_cache.clear();
	g_orbs.clear();
	g_cacheOwner = nullptr;
	g_cacheCount = 0;
	g_lvlHazards = 0;
	g_lvlSolids = 0;
	g_lvlLength = 0.f;
}

void ensureCache(GJBaseGameLayer* l) {
	unsigned n = l->m_objects ? l->m_objects->count() : 0;
	if (g_cacheOwner == l && g_cacheCount == n) return;
	clearCache();
	g_cacheOwner = l;
	g_cacheCount = n;
	if (!l->m_objects) return;
	for (auto o : CCArrayExt<GameObject*>(l->m_objects)) {
		if (!o) continue;
		auto t = o->m_objectType;
		float x = o->getPositionX();
		if (t == GameObjectType::Solid || t == GameObjectType::Hazard || t == GameObjectType::Slope
			|| t == GameObjectType::CollisionObject || t == GameObjectType::Breakable || t == GameObjectType::AnimatedHazard) {
			g_cache.push_back({o, x});
			if (t == GameObjectType::Hazard || t == GameObjectType::AnimatedHazard) g_lvlHazards++;
			else g_lvlSolids++;
			g_lvlLength = std::max(g_lvlLength, x);
		} else if (isOrb(t)) {
			g_orbs.push_back({o, x});
		}
	}
	std::sort(g_cache.begin(), g_cache.end(), [](Solid const& a, Solid const& b) { return a.x < b.x; });
	std::sort(g_orbs.begin(), g_orbs.end(), [](Solid const& a, Solid const& b) { return a.x < b.x; });
}

// Free gap (lo..hi) around the wave at column x. false if it is not bounded on both sides.
bool gapAt(float x, float py, float& lo, float& hi) {
	lo = -1e9f;
	hi = 1e9f;
	auto it = std::lower_bound(g_cache.begin(), g_cache.end(), x - 120.f,
		[](Solid const& s, float v) { return s.x < v; });
	for (; it != g_cache.end() && it->x <= x + 120.f; ++it) {
		auto const& r = it->obj->getObjectRect();
		if (r.getMaxX() < x - 10.f || r.getMinX() > x + 10.f) continue;
		if (r.getMidY() >= py) hi = std::min(hi, r.getMinY());
		else lo = std::max(lo, r.getMaxY());
	}
	return lo > -1e8f && hi < 1e8f && hi > lo;
}

// Y to aim for: the middle of the free gap, blended between "here" and a short look-ahead.
bool corridorTarget(GJBaseGameLayer* l, float px, float py, float v, float& out) {
	ensureCache(l);
	float lo0, hi0, lo1, hi1;
	bool a = gapAt(px, py, lo0, hi0);
	bool b = gapAt(px + 0.18f * v, py, lo1, hi1);
	if (a && b) out = 0.4f * (lo0 + hi0) * 0.5f + 0.6f * (lo1 + hi1) * 0.5f;
	else if (a) out = (lo0 + hi0) * 0.5f;
	else if (b) out = (lo1 + hi1) * 0.5f;
	else return false;
	return true;
}

// Auto: the corridor that stays free along the next stretch of the path (intersection of the gaps
// at several points ahead), so the wave / ship does not steer into a wall it only sees one step later.
bool corridorAhead(GJBaseGameLayer* l, float px, float py, float v, float& out) {
	ensureCache(l);
	float lo = -1e9f, hi = 1e9f;
	bool any = false;
	for (int k = 0; k <= 4; k++) {
		float lo1, hi1;
		if (gapAt(px + 0.12f * v * k, py, lo1, hi1)) {
			lo = std::max(lo, lo1);
			hi = std::min(hi, hi1);
			any = true;
		}
	}
	if (any && hi > lo) {
		out = 0.5f * (lo + hi);
		return true;
	}
	return corridorTarget(l, px, py, v, out);
}

// Nearest obstacle in the player's lane ahead of him (used by the cube / ball style hints).
// below / above: how far under / over the player's centre an object may be to count as "in the lane".
GameObject* laneObstacle(float px, float py, float ahead, float below, float above, float& dist) {
	GameObject* best = nullptr;
	float bestD = 1e9f;
	auto it = std::lower_bound(g_cache.begin(), g_cache.end(), px - 60.f,
		[](Solid const& s, float v) { return s.x < v; });
	for (; it != g_cache.end() && it->x <= px + ahead + 120.f; ++it) {
		auto const& r = it->obj->getObjectRect();
		if (r.getMaxX() < px + 10.f) continue;
		if (r.getMaxY() < py - below || r.getMinY() > py + above) continue;
		float d = r.getMinX() - (px + 15.f);
		if (d < -10.f || d > ahead) continue;
		if (d < bestD) {
			bestD = d;
			best = it->obj;
		}
	}
	dist = bestD;
	return best;
}

// ============================ Input injection ============================

void sendButton(GJBaseGameLayer* l, bool down, bool player1) {
	ST.injecting = true;
	l->handleButton(down, 1, player1);
	ST.injecting = false;
}

void inject(GJBaseGameLayer* l, bool down) {
	if (ST.injDown == down) return;
	ST.injDown = down;
	bool dual = l->m_gameState.m_isDualMode;
	if (CFG.input != 1 || !dual) sendButton(l, down, true);
	if (CFG.input != 0 && dual) sendButton(l, down, false);
}

void stopAssist(GJBaseGameLayer* l, char const* why) {
	if (ST.assisting) {
		ST.assisting = false;
		ST.autoRun = false;
		inject(l, false);
		if (ST.held) sendButton(l, true, true); // hand control back to the real finger
		ST.presses.clear();
	}
	setStatus(why);
}

char const* speedName(float spd) {
	// m_playerSpeed: 0.7 = 0.5x, 0.9 = 1x, 1.1 = 2x, 1.3 = 3x, 1.6 = 4x
	if (spd < 0.8f) return "0.5x";
	if (spd < 1.0f) return "1x";
	if (spd < 1.2f) return "2x";
	if (spd < 1.45f) return "3x";
	return "4x";
}

// ============================ Input buffer (Assist / Auto for Cube, Robot, UFO, Ball, Spider, Swing) ============================
// An early tap is held and played when the obstacle reaches the right distance.
// A late tap cannot be helped: it is played at once.

// Is this the moment for one tap? ahead = false: nothing in the lane, so the tap can go at once.
// dist: distance to the nearest obstacle, fireAt: distance at which one tap does its job.
bool readyToTap(PlayerObject* p, int am, bool& ahead, GameObject*& obj, float& dist, float& fireAt) {
	float px = p->getPositionX();
	float py = p->getPositionY();
	float v = 346.2f * p->m_playerSpeed;
	dist = 0.f;
	if (am == A_CUBE || am == A_ROBOT) {
		obj = laneObstacle(px, py, v * 0.9f, 12.f, 24.f, dist);
		ahead = obj != nullptr;
		if (!ahead) return true;
		auto const& r = obj->getObjectRect();
		float jumpLen = v * 0.386f;                                 // how far one jump carries
		float w = std::min(r.getMaxX() - r.getMinX(), 60.f);        // obstacle width
		fireAt = std::max(jumpLen * 0.5f - w * 0.5f, 8.f);          // jump peak is over the obstacle
		// no ground check: a tap in the air does nothing for the cube, and it jumps as soon as it lands in range
		return dist <= fireAt;
	}
	// UFO: a little earlier; Ball / Spider / Swing: one flip
	fireAt = v * (am == A_UFO ? 0.2f : 0.15f);
	obj = laneObstacle(px, py, v * 0.6f, 14.f, 14.f, dist);
	ahead = obj != nullptr;
	if (!ahead) return true;
	return dist <= fireAt;
}

// Jump orb / ring: the tap has to land while the player overlaps it. Returns each orb once.
bool orbTap(PlayerObject* p, GameObject*& orb) {
	float px = p->getPositionX();
	float py = p->getPositionY();
	float v = 346.2f * p->m_playerSpeed;
	auto it = std::lower_bound(g_orbs.begin(), g_orbs.end(), px - 80.f,
		[](Solid const& s, float x) { return s.x < x; });
	for (; it != g_orbs.end() && it->x <= px + 80.f; ++it) {
		if (it->obj == ST.orbLatch) continue;
		auto const& r = it->obj->getObjectRect();
		if (std::fabs(r.getMidY() - py) > 60.f) continue;
		float w = r.getMaxX() - r.getMinX();
		float d = r.getMinX() - (px + 15.f);
		if (d < -w || d > v * 0.03f + 6.f) continue;
		orb = it->obj;
		return true;
	}
	return false;
}

// An "early" tap: an obstacle is ahead but not yet at the right distance. Only these are held;
// every other tap goes to the game at once.
bool isEarlyTap(PlayerObject* p, int am) {
	bool ahead = false;
	GameObject* obj = nullptr;
	float dist = 0.f, fireAt = 0.f;
	bool ready = readyToTap(p, am, ahead, obj, dist, fireAt);
	return ahead && !ready && dist > fireAt;
}

bool earlyTapNow(GJBaseGameLayer* l) {
	auto p = l->m_player1;
	return p && !p->m_isDead && isEarlyTap(p, currentAMode(p));
}

// Auto plays jump orbs and rings, and only when a block or spike is in the way at this height.
// Blocks and spikes are left to the player's own taps.
bool orbNeeded(PlayerObject* p) {
	float d = 0.f;
	float v = 346.2f * p->m_playerSpeed;
	return laneObstacle(p->getPositionX(), p->getPositionY(), v * 0.9f, 12.f, 24.f, d) != nullptr;
}

void bufferTick(GJBaseGameLayer* l, PlayerObject* p, int am, bool autoOn) {
	if (ST.bufOffAt >= 0.0 && ST.now >= ST.bufOffAt) {
		ST.bufOffAt = -1.0;
		inject(l, false); // the played tap is released again
	}
	// orbs have a very short window: no cooldown here, so a nearby tap never makes the mod miss one
	if (autoOn && !ST.injDown) {
		GameObject* orb = nullptr;
		if (orbTap(p, orb) && orbNeeded(p)) {
			ST.orbLatch = orb;
			inject(l, true);
			ST.bufOffAt = ST.now + 0.03;
			setStatus(fmt::format("Auto {}: orb", AMODE_NAMES[am]));
			return;
		}
	}
	if (ST.injDown) return;

	if (ST.bufTaps <= 0) {
		if (autoOn) setStatus(fmt::format("Auto {}: orbs only", AMODE_NAMES[am]));
		return;
	}

	// Assist: play one held early tap when the obstacle is at the right distance
	bool cooled = ST.now >= ST.bufCooldown;
	bool ahead = false;
	GameObject* obj = nullptr;
	float dist = 0.f, fireAt = 0.f;
	bool ready = readyToTap(p, am, ahead, obj, dist, fireAt);
	// Ball / UFO / Spider / Swing: one flip per obstacle, otherwise the mod would flip again and again
	bool fresh = (am == A_CUBE || am == A_ROBOT) || obj != ST.bufLatch;
	bool timedOut = ST.now - ST.bufSince >= CFG.bufferMs / 1000.0;
	bool fire = false;
	if (!ahead) fire = cooled;
	else if (ready && fresh) fire = cooled;
	else if (timedOut) {
		if (fresh) fire = cooled;
		else ST.bufTaps = 0; // too late for this obstacle: the held tap is dropped
	}
	if (!fire) {
		setStatus(fmt::format("Buffer {}: holding {} tap", AMODE_NAMES[am], ST.bufTaps));
		return;
	}
	ST.bufTaps--;
	if (ST.bufTaps > 0) ST.bufSince = ST.now;
	if (ahead && am != A_CUBE && am != A_ROBOT) ST.bufLatch = obj;
	ST.bufCooldown = ST.now + 0.08;
	inject(l, true);
	ST.bufOffAt = ST.now + 0.03;
	setStatus(fmt::format("Buffer {}: tap", AMODE_NAMES[am]));
}

// ============================ Sound hints (Assist) ============================

void beep(bool high) {
	if (ST.now - ST.lastBeep < 0.12) return;
	ST.lastBeep = ST.now;
	FMODAudioEngine::sharedEngine()->playEffect("counter003.ogg", high ? 1.25f : 0.8f, 1.f, 1.f);
}

// Tells the player WHEN to act. high pitch = press / hold more, low pitch = release / go down.
void hintTick(GJBaseGameLayer* l, PlayerObject* p, int am) {
	if (ST.assisting) return; // the spam / Auto is already driving
	float px = p->getPositionX();
	float py = p->getPositionY();
	float v = 346.2f * p->m_playerSpeed;

	switch (am) {
		case A_SHIP:
		case A_UFO:
		case A_WAVE: {
			// follow the free corridor: beep when the vertical direction that is needed changes
			float target;
			if (!corridorTarget(l, px, py, v, target)) {
				ST.hintDir = 0;
				setStatus(fmt::format("Assist {}: no corridor", AMODE_NAMES[am]));
				break;
			}
			float err = target - py;
			if (p->m_isUpsideDown) err = -err;
			int dir = err > 24.f ? 1 : (err < -24.f ? -1 : 0);
			if (dir != 0 && dir != ST.hintDir && ST.now - ST.lastBeep > 0.25) beep(dir > 0);
			ST.hintDir = dir;
			setStatus(fmt::format("Assist {}: {}", AMODE_NAMES[am], dir > 0 ? "hold" : (dir < 0 ? "release" : "ok")));
			break;
		}
		case A_CUBE:
		case A_ROBOT: {
			// jump a bit before a spike / wall in the lane
			setStatus(fmt::format("Assist {}", AMODE_NAMES[am]));
			if (!p->m_isOnGround) break;
			float d;
			auto o = laneObstacle(px, py, v * 0.6f, 12.f, 24.f, d);
			if (!o || o == ST.latchObj) break;
			auto const& r = o->getObjectRect();
			float jumpLen = v * 0.386f;                                   // how far one jump carries
			float w = std::min(r.getMaxX() - r.getMinX(), 60.f);          // obstacle width
			float dTake = std::max(jumpLen * 0.5f - w * 0.5f, 8.f);       // peak of the jump over the obstacle
			if (d <= dTake) {
				beep(true);
				ST.latchObj = o;
			}
			break;
		}
		default: {
			// Ball / Spider / Swing: one tap flips gravity, so beep before an obstacle on the current side
			setStatus(fmt::format("Assist {}", AMODE_NAMES[am]));
			float d;
			auto o = laneObstacle(px, py, v * 0.25f, 14.f, 14.f, d);
			if (!o || o == ST.latchObj) break;
			if (d <= v * 0.15f) {
				beep(true);
				ST.latchObj = o;
			}
			break;
		}
	}
}

// ============================ Wave planner (Auto) ============================
// Plans how long the button is held in each click period, so the wave stays in free space over the
// next stretch of the level. Works in mirrored y when the wave is upside down.

struct WaveIv {
	float a, b;
};

float planWaveDuty(GJBaseGameLayer* l, PlayerObject* pl, float T, int H) {
	ensureCache(l);
	float x = pl->getPositionX();
	float y = pl->getPositionY();
	float v = 346.2f * pl->m_playerSpeed;     // wave moves 45 degrees: same speed up and along
	bool flip = pl->m_isUpsideDown;
	if (flip) y = -y;
	float span = v * H * T;
	float R = span + 10.f;
	const float half = 5.f;                    // wave hitbox half size
	const float A_HARD = half + 4.f;
	const float A_SOFT = A_HARD + 12.f;

	// solids and hazards for each click period, from the level index
	std::vector<std::vector<WaveIv>> hard(H), soft(H);
	auto it = std::lower_bound(g_cache.begin(), g_cache.end(), x - 120.f,
		[](Solid const& s, float xv) { return s.x < xv; });
	for (; it != g_cache.end() && it->x <= x + span + 160.f; ++it) {
		auto const& r = it->obj->getObjectRect();
		float x0 = r.getMinX(), x1 = r.getMaxX();
		float y0 = r.getMinY(), y1 = r.getMaxY();
		if (flip) {
			float t = -y1;
			y1 = -y0;
			y0 = t;
		}
		for (int p = 0; p < H; p++) {
			float xs = x + v * p * T;
			float xe = xs + v * T;
			if (x1 + A_SOFT < xs || x0 - A_SOFT > xe) continue;
			if (!(x1 + A_HARD < xs || x0 - A_HARD > xe)) hard[p].push_back({y0 - A_HARD, y1 + A_HARD});
			soft[p].push_back({y0 - A_SOFT, y1 + A_SOFT});
		}
	}

	// backward dynamic programming over a grid of wave heights
	static const float CTRL[7] = {-1.f, -0.67f, -0.33f, 0.f, 0.33f, 0.67f, 1.f};
	const float RES = 2.f;
	int n = static_cast<int>(2.f * R / RES) + 1;
	float ybase = y - R;
	int j0 = static_cast<int>(std::lround((y - ybase) / RES));
	std::vector<float> V(n, 0.f), NV(n, 0.f);
	int firstU = 3;
	for (int p = H - 1; p >= 0; p--) {
		for (int j = 0; j < n; j++) {
			float yj = ybase + j * RES;
			float best = 1e18f;
			int bestU = 3;
			for (int k = 0; k < 7; k++) {
				float d = std::clamp(0.5f + 0.5f * CTRL[k], 0.f, 1.f);
				float yend = yj + (2.f * d - 1.f) * v * T;
				float lo = std::min(yj, yend);
				float hi = std::max(yj + d * v * T, yend);
				float c = 0.f;
				for (auto const& w : hard[p]) if (hi >= w.a && lo <= w.b) { c += 1e4f; break; }
				for (auto const& w : soft[p]) if (hi >= w.a && lo <= w.b) { c += 30.f; break; }
				c += 0.04f * std::fabs(yend - y) + 1.5f * std::fabs(CTRL[k]);
				int jn = std::clamp(static_cast<int>(std::lround((yend - ybase) / RES)), 0, n - 1);
				c += V[jn];
				if (c < best) {
					best = c;
					bestU = k;
				}
			}
			NV[j] = best;
			if (p == 0 && j == j0) firstU = bestU;
		}
		std::swap(V, NV);
	}
	return std::clamp(0.5f + 0.5f * CTRL[firstU], 0.f, 1.f);
}

// ============================ The assistant (spam / Auto) ============================

void driveTick(GJBaseGameLayer* l, PlayerObject* p, float dt, bool autoOn) {
	bool wave = p->m_isDart && (autoOn || CFG.waveOn);
	bool ship = p->m_isShip && (autoOn || CFG.shipOn);
	if (!wave && !ship) {
		stopAssist(l, "Idle");
		return;
	}

	int mode = wave ? 1 : 2;
	if (ST.assisting && (ST.mode != mode || ST.autoRun != autoOn)) stopAssist(l, "Idle");

	float req = std::clamp(wave ? CFG.waveReq : CFG.shipReq, 1.f, 100.f);
	float outCps = std::clamp(wave ? CFG.waveCps : CFG.shipCps, 1.f, 100.f);
	double releaseSec = std::clamp(wave ? CFG.waveRelease : CFG.shipRelease, 20.f, 1000.f) / 1000.0;

	// CPS of the real player over a short window
	float win = std::clamp(3.f / req, 0.5f, 1.f);
	int n = 0;
	for (auto t : ST.presses) if (ST.now - t <= win) n++;
	float realCps = static_cast<float>(n) / win;

	if (!ST.assisting) {
		if (autoOn) {
			if (ST.now < ST.pauseUntil) {
				setStatus("Player control");
				return;
			}
		} else if (realCps < req) {
			if (ST.now - ST.statusT > 0.15) {
				ST.statusT = ST.now;
				setStatus(fmt::format("Waiting {:.0f}/{:.0f} CPS", realCps, req));
			}
			return;
		}
		ST.assisting = true;
		ST.autoRun = autoOn;
		ST.mode = mode;
		ST.phase = 0.0;
		ST.periodIdx = -1;
		ST.targetY = p->getPositionY();
		ST.prevY = ST.targetY;
		ST.integ = 0.f;
		// Keep assisted attempts out of normal progress (same flag the editor playtest uses).
		l->m_isTestMode = true;
	} else if (autoOn) {
		// Auto: the player can grab the controls by tapping, Auto comes back after a short pause
		if (ST.now < ST.pauseUntil) {
			stopAssist(l, "Player control");
			return;
		}
	} else {
		// Spam: stops `Release` ms after the last tap, or when the player holds / slows down a lot
		bool idle = ST.now - ST.lastPress > releaseSec;
		bool longHold = ST.held && (ST.now - ST.holdStart > 0.4);
		if (idle || longHold || realCps < req * 0.5f) {
			stopAssist(l, idle ? "Released" : "Player took over");
			return;
		}
	}

	double T = 1.0 / outCps;
	ST.phase += dt;
	long idx = static_cast<long>(std::floor(ST.phase / T));
	bool newPeriod = idx != ST.periodIdx;
	ST.periodIdx = idx;

	if (newPeriod) {
		float y = p->getPositionY();
		float v = 346.2f * p->m_playerSpeed; // horizontal speed in units/s (wave: same vertically)

		if (mode == 1 && autoOn) {
				// Auto: the hold time of this click period is planned from the level (see planWaveDuty)
				int H = static_cast<int>(std::clamp(std::round(0.5 / T), 4.0, 12.0));
				ST.duty = planWaveDuty(l, p, static_cast<float>(T), H);
				setStatus(fmt::format("Auto Wave {} {:.0f} CPS planned", speedName(p->m_playerSpeed), outCps));
			} else if (mode == 1) {
			// WAVE: fixed click rate; the hold/release ratio of every period is chosen so the
			// net vertical movement of that period points at the middle of the free gap.
			float target = ST.targetY;
			bool follow = false;
			if (autoOn) follow = corridorAhead(l, p->getPositionX(), y, v, target);
else if (CFG.waveFollow) follow = corridorTarget(l, p->getPositionX(), y, v, target);
			float maxMove = v * static_cast<float>(T);
			float u = std::clamp(0.6f * (target - y) / maxMove, -1.f, 1.f);
			if (p->m_isUpsideDown) u = -u; // flipped gravity: holding moves the wave down
			ST.duty = std::clamp(0.5f + 0.5f * u, 0.1f, 0.9f);
			setStatus(fmt::format("{}Wave {} {:.0f} CPS {}", autoOn ? "Auto " : "", speedName(p->m_playerSpeed),
				outCps, follow ? "corridor" : "hold-Y"));
		} else {
			// SHIP straight fly: PD + slow integral on the starting height
			// (Auto also aims for the middle of a free corridor when the level has one).
			float target = ST.targetY;
			if (autoOn) {
				float ct;
				if (corridorAhead(l, p->getPositionX(), y, v, ct)) target = ct;
			}
			float vest = (y - ST.prevY) / static_cast<float>(T);
			ST.prevY = y;
			float err = target - y;
			if (p->m_isUpsideDown) { err = -err; vest = -vest; }
			bool mini = p->m_vehicleSize < 1.f;
			float g = CFG.shipGain * (mini ? 1.25f : 1.f);
			ST.integ = std::clamp(ST.integ + err * static_cast<float>(T) * 0.004f, -0.3f, 0.3f);
			ST.duty = std::clamp(0.4f + g * (0.01f * err - 0.0015f * vest) + ST.integ, 0.05f, 0.95f);
			setStatus(fmt::format("{}Ship {} {} straight-fly {:.0f} CPS", autoOn ? "Auto " : "",
				mini ? "mini" : "normal", speedName(p->m_playerSpeed), outCps));
		}
	}

	double frac = ST.phase / T - static_cast<double>(idx);
	inject(l, frac < ST.duty);
}

void assistTick(GJBaseGameLayer* l, float dt) {
	ensureCfg();
	ST.now += dt;
	while (!ST.presses.empty() && ST.now - ST.presses.front() > 1.0) ST.presses.pop_front();

	auto p = l->m_player1;
	if (!p || p->m_isDead || dt <= 0.f) {
		ST.autoWanted = false;
		stopAssist(l, "Idle");
		return;
	}
	ensureCache(l); // analyse the whole level (done once per level)

	int am = currentAMode(p);
	int lvl = CFG.assist[am];
	bool autoOn = lvl == 2 && canAuto(am);
	ST.autoWanted = autoOn;
	bool spamMode = am == A_SHIP || am == A_WAVE;

	driveTick(l, p, dt, autoOn);
	if (lvl == 1) hintTick(l, p, am);

	ST.bufOn = lvl > 0 && !spamMode;
	if (!ST.bufOn) {
		ST.bufTaps = 0;
		ST.bufSwallowUp = false;
		if (ST.injDown && !ST.assisting) inject(l, false);
	} else {
		bufferTick(l, p, am, autoOn);
	}
}

} // namespace

// ============================ Game hooks ============================

class $modify(AssistGJBGL, GJBaseGameLayer) {
	void processCommands(float dt, bool isHalfTick, bool isLastTick) {
		if (isPlay(this)) assistTick(this, dt);
		GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
	}

	void handleButton(bool down, int button, bool isPlayer1) {
		if (ST.injecting || button != 1 || !isPlay(this)) {
			GJBaseGameLayer::handleButton(down, button, isPlayer1);
			return;
		}
		// a real tap / release from the player
		if (down) {
			ST.presses.push_back(ST.now);
			ST.lastPress = ST.now;
			ST.held = true;
			ST.holdStart = ST.now;
			// Auto: the player may always tap, the mod keeps driving (no pause)
		} else {
			ST.held = false;
		}
		if (ST.bufOn && !ST.autoWanted && (!down || earlyTapNow(this))) {
				// input buffer: the tap waits in the queue and is played at the right moment
				if (down) {
					if (ST.bufTaps == 0) ST.bufSince = ST.now;
					if (ST.bufTaps < 3) ST.bufTaps++;
					ST.bufSwallowUp = true;
					return;
				}
				if (ST.bufSwallowUp) {
					ST.bufSwallowUp = false;
					return;
				}
			}
			if (ST.assisting && !ST.autoWanted) return; // swallowed: the spam is driving (not in Auto)
		GJBaseGameLayer::handleButton(down, button, isPlayer1);
	}
};

class $modify(AssistPlayLayer, PlayLayer) {
	void resetLevel() {
		ST.reset();
		PlayLayer::resetLevel();
			ensureCache(this); // analyse the whole level once, before the first tap
	}

	void onQuit() {
		ST.reset();
		clearCache();
		PlayLayer::onQuit();
	}
};

// "TPS": speed multiplier of the whole game relative to 240 TPS (not a real physics-rate bypass)
class $modify(AssistScheduler, CCScheduler) {
	void update(float dt) {
		ensureCfg();
		if (std::fabs(CFG.tps - 240.f) > 0.5f) {
			auto pl = PlayLayer::get();
			if (pl && !pl->m_isPaused) dt *= std::clamp(CFG.tps, 1.f, 2000.f) / 240.f;
		}
		CCScheduler::update(dt);
	}
};

// ============================ Menu ============================

class AssistantPopup : public Popup {
protected:
	CCNode* m_content = nullptr;
	CCLabelBMFont* m_status = nullptr;
	CCLabelBMFont* m_levelLabel = nullptr;
	ButtonSprite* m_tabSpr[4] = {nullptr, nullptr, nullptr, nullptr};

	static char const* inputName() {
		return CFG.input == 0 ? "Input: P1" : (CFG.input == 1 ? "Input: P2" : "Input: Both");
	}

	void addLabel(char const* text, float y) {
		auto l = CCLabelBMFont::create(text, "bigFont.fnt");
		l->setScale(0.45f);
		l->setAnchorPoint({0.f, 0.5f});
		l->setPosition({20.f, y});
		m_content->addChild(l);
	}

	void addNumber(float y, char const* label, float* target, float lo, float hi) {
		addLabel(label, y);
		auto in = TextInput::create(80.f, "0", "chatFont.fnt");
		in->setFilter("0123456789.");
		in->setString(fmt::format("{}", *target), false);
		in->setCallback([target, lo, hi](std::string const& s) {
			*target = parseNum(s, *target, lo, hi);
			saveCfg();
		});
		in->setPosition({m_size.width - 20.f - 40.f, y});
		m_content->addChild(in);
	}

	void addToggle(CCMenu* menu, float y, char const* label, bool* target) {
		addLabel(label, y);
		auto t = CCMenuItemExt::createTogglerWithStandardSprites(0.6f, [target](CCMenuItemToggler* tg) {
			*target = !tg->isToggled();
			saveCfg();
		});
		t->toggle(*target);
		t->setPosition({m_size.width - 45.f, y});
		menu->addChild(t);
	}

	// one game mode of the Assist tab: its name, and under it the Off / Assist / Auto button
	void addAssistCell(CCMenu* menu, int m, float cx, float y) {
		auto lbl = CCLabelBMFont::create(AMODE_NAMES[m], "bigFont.fnt");
		lbl->setScale(0.4f);
		lbl->setPosition({cx, y + 14.f});
		m_content->addChild(lbl);

		auto spr = ButtonSprite::create(assistName(CFG.assist[m]), 80, true, "bigFont.fnt", "GJ_button_04.png", 24.f, 0.5f);
		auto btn = CCMenuItemExt::createSpriteExtra(spr, [spr, m](CCObject*) {
			int levels = canAuto(m) ? 3 : 2;
			CFG.assist[m] = (CFG.assist[m] + 1) % levels;
			spr->setString(assistName(CFG.assist[m]));
			saveCfg();
		});
		btn->setPosition({cx, y - 8.f});
		menu->addChild(btn);
	}

	// tabs: 0 = Wave, 1 = Ship, 2 = Assist, 3 = Menu
	void showTab(int i) {
		m_content->removeAllChildren();
		m_levelLabel = nullptr;
		for (int k = 0; k < 4; k++) {
			if (m_tabSpr[k]) m_tabSpr[k]->updateBGImage(k == i ? "GJ_button_01.png" : "GJ_button_04.png");
		}

		auto menu = CCMenu::create();
		menu->setPosition({0.f, 0.f});
		m_content->addChild(menu);

		float y0 = m_size.height - 95.f;
		if (i == 0) {
			addToggle(menu, y0, "Enabled", &CFG.waveOn);
			addNumber(y0 - 38.f, "Cps", &CFG.waveCps, 1.f, 100.f);
			addNumber(y0 - 76.f, "Req Cps", &CFG.waveReq, 1.f, 100.f);
			addNumber(y0 - 114.f, "Release ms", &CFG.waveRelease, 20.f, 1000.f);
			addToggle(menu, y0 - 152.f, "Follow corridor", &CFG.waveFollow);
		} else if (i == 1) {
			addToggle(menu, y0, "Enabled", &CFG.shipOn);
			addNumber(y0 - 38.f, "Cps", &CFG.shipCps, 1.f, 100.f);
			addNumber(y0 - 76.f, "Req Cps", &CFG.shipReq, 1.f, 100.f);
			addNumber(y0 - 114.f, "Release ms", &CFG.shipRelease, 20.f, 1000.f);
			addNumber(y0 - 152.f, "Gain", &CFG.shipGain, 0.1f, 5.f);
		} else if (i == 2) {
			// two columns, four rows: every game mode with its Off / Assist / Auto button
			float cx[2] = {m_size.width * 0.27f, m_size.width * 0.73f};
			float rowY = m_size.height - 108.f;
			for (int m = 0; m < A_COUNT; m++) {
				addAssistCell(menu, m, cx[m % 2], rowY - 38.f * (m / 2));
			}
			m_levelLabel = CCLabelBMFont::create("", "chatFont.fnt");
			m_levelLabel->setScale(0.55f);
			m_levelLabel->setPosition({m_size.width / 2.f, 27.f});
			m_content->addChild(m_levelLabel);
			refresh(0.f);
		} else {
			addNumber(y0, "TPS", &CFG.tps, 1.f, 2000.f);

			addNumber(y0 - 114.f, "Buffer ms", &CFG.bufferMs, 0.f, 1000.f);
				addLabel("Input", y0 - 38.f);
			auto spr = ButtonSprite::create(inputName(), 110, true, "bigFont.fnt", "GJ_button_04.png", 30.f, 0.5f);
			auto btn = CCMenuItemExt::createSpriteExtra(spr, [spr](CCObject*) {
				CFG.input = (CFG.input + 1) % 3;
				spr->setString(inputName());
				saveCfg();
			});
			btn->setPosition({m_size.width - 20.f - 55.f, y0 - 38.f});
			menu->addChild(btn);

#ifndef GEODE_IS_MOBILE
			addLabel("Open Menu", y0 - 76.f);
			auto in = TextInput::create(120.f, "F8", "chatFont.fnt");
			in->setFilter("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789+ ");
			in->setString(CFG.hotkey, false);
			in->setCallback([](std::string const& s) {
				if (!s.empty()) {
					CFG.hotkey = s;
					saveCfg();
				}
			});
			in->setPosition({m_size.width - 20.f - 60.f, y0 - 76.f});
			m_content->addChild(in);

			auto hint = CCLabelBMFont::create("F8, Shift, Ctrl+Shift+F5, Alt+M ...", "chatFont.fnt");
			hint->setScale(0.55f);
			hint->setPosition({m_size.width / 2.f, y0 - 140.f});
			m_content->addChild(hint);
#else
			auto hint = CCLabelBMFont::create("Open this menu with the GMD button in the pause menu", "chatFont.fnt");
			hint->setScale(0.55f);
			hint->setPosition({m_size.width / 2.f, y0 - 76.f});
			m_content->addChild(hint);
#endif
		}
	}

	bool initPopup() {
		if (!Popup::init(360.f, 280.f)) return false;
		this->setTitle("GMD Assistant");

		m_content = CCNode::create();
		m_content->setContentSize(m_size);
		m_content->setPosition({0.f, 0.f});
		m_mainLayer->addChild(m_content);

		char const* names[4] = {"Wave", "Ship", "Assist", "Menu"};
		for (int i = 0; i < 4; i++) {
			m_tabSpr[i] = ButtonSprite::create(names[i], 70, true, "bigFont.fnt", "GJ_button_04.png", 30.f, 0.6f);
			auto b = CCMenuItemExt::createSpriteExtra(m_tabSpr[i], [this, i](CCObject*) { showTab(i); });
			b->setPosition({m_size.width / 2.f + (i - 1.5f) * 78.f, m_size.height - 55.f});
			m_buttonMenu->addChild(b);
		}

		m_status = CCLabelBMFont::create("Idle", "chatFont.fnt");
		m_status->setScale(0.6f);
		m_status->setPosition({m_size.width / 2.f, 14.f});
		m_mainLayer->addChild(m_status);
		this->schedule(schedule_selector(AssistantPopup::refresh), 0.2f);

		showTab(0);
		return true;
	}

	void refresh(float) {
		if (m_status) m_status->setString(ST.status.c_str());
		if (m_levelLabel) {
			if (g_cacheOwner) {
				m_levelLabel->setString(fmt::format("Level analysed: {} hazards, {} blocks, length {:.0f}",
					g_lvlHazards, g_lvlSolids, g_lvlLength).c_str());
			} else {
				m_levelLabel->setString("Level: open a level to analyse it");
			}
		}
	}

public:
	static AssistantPopup* instance;

	static AssistantPopup* create() {
		auto r = new AssistantPopup();
		if (r->initPopup()) {
			r->autorelease();
			return r;
		}
		delete r;
		return nullptr;
	}

	~AssistantPopup() {
		if (instance == this) instance = nullptr;
	}
};
AssistantPopup* AssistantPopup::instance = nullptr;

static void openAssistantPopup() {
	ensureCfg();
	if (AssistantPopup::instance) return;
	if (auto p = AssistantPopup::create()) {
		AssistantPopup::instance = p;
		p->show();
	}
}

// ============================ Opening the menu ============================

#ifndef GEODE_IS_MOBILE
namespace {

struct Hotkey {
	bool ctrl = false, shift = false, alt = false, win = false;
	int key = 0; // 0 = modifiers only
	bool valid = false;
};

bool g_win = false; // GD does not report the Windows key, so we track it ourselves

Hotkey parseHotkey(std::string const& s) {
	Hotkey h;
	std::string cur;
	std::vector<std::string> tokens;
	for (char ch : s) {
		if (ch == '+') { tokens.push_back(cur); cur.clear(); }
		else if (ch != ' ') cur += static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
	}
	tokens.push_back(cur);

	for (auto const& t : tokens) {
		if (t.empty()) continue;
		if (t == "ctrl" || t == "control") h.ctrl = true;
		else if (t == "shift") h.shift = true;
		else if (t == "alt") h.alt = true;
		else if (t == "win" || t == "cmd" || t == "super") h.win = true;
		else if (t.size() >= 2 && t[0] == 'f' && std::isdigit(static_cast<unsigned char>(t[1]))) {
			int n = std::atoi(t.c_str() + 1);
			if (n >= 1 && n <= 12) h.key = static_cast<int>(KEY_F1) + (n - 1);
		}
		else if (t.size() == 1 && t[0] >= 'a' && t[0] <= 'z') h.key = static_cast<int>(KEY_A) + (t[0] - 'a');
		else if (t.size() == 1 && t[0] >= '0' && t[0] <= '9') h.key = static_cast<int>(KEY_Zero) + (t[0] - '0');
		else if (t == "space") h.key = static_cast<int>(KEY_Space);
		else if (t == "tab") h.key = static_cast<int>(KEY_Tab);
		else if (t == "insert") h.key = static_cast<int>(KEY_Insert);
		else if (t == "home") h.key = static_cast<int>(KEY_Home);
		else if (t == "end") h.key = static_cast<int>(KEY_End);
	}
	h.valid = h.key != 0 || h.ctrl || h.shift || h.alt || h.win;
	return h;
}

// Evaluated on key-down, before GD updates its own modifier flags, so the pressed key counts too.
bool hotkeyMatches(enumKeyCodes pressed) {
	auto h = parseHotkey(CFG.hotkey);
	if (!h.valid) return false;
	auto d = CCKeyboardDispatcher::get();
	bool isCtrl = pressed == KEY_Control;
	bool isShift = pressed == KEY_Shift;
	bool isAlt = pressed == KEY_Alt;
	bool isWin = pressed == KEY_LeftWindowsKey || pressed == KEY_RightWindowsKey;
	bool ctrl = d->getControlKeyPressed() || isCtrl;
	bool shift = d->getShiftKeyPressed() || isShift;
	bool alt = d->getAltKeyPressed() || isAlt;
	bool win = g_win || isWin;
	bool modsEqual = ctrl == h.ctrl && shift == h.shift && alt == h.alt && win == h.win;
	if (h.key != 0) return static_cast<int>(pressed) == h.key && modsEqual;
	return (isCtrl || isShift || isAlt || isWin) && modsEqual; // modifier-only hotkey
}

} // namespace

class $modify(AssistKeys, CCKeyboardDispatcher) {
	bool dispatchKeyboardMSG(enumKeyCodes key, bool down, bool repeat, double timestamp) {
		if (key == KEY_LeftWindowsKey || key == KEY_RightWindowsKey) g_win = down;
		ensureCfg();
		// while the menu is open the keyboard belongs to its text fields
		if (down && !repeat && !AssistantPopup::instance && hotkeyMatches(key)) {
			openAssistantPopup();
			return true;
		}
		return CCKeyboardDispatcher::dispatchKeyboardMSG(key, down, repeat, timestamp);
	}
};
#endif

// A "GMD" button in the pause menu: the only way to open the menu on a phone, also works on desktop.
class $modify(AssistPause, PauseLayer) {
	void customSetup() {
		PauseLayer::customSetup();
		auto win = CCDirector::get()->getWinSize();
		auto menu = CCMenu::create();
		menu->setPosition({0.f, 0.f});
		auto spr = ButtonSprite::create("GMD", 50, true, "bigFont.fnt", "GJ_button_04.png", 30.f, 0.6f);
		auto btn = CCMenuItemExt::createSpriteExtra(spr, [](CCObject*) { openAssistantPopup(); });
		btn->setPosition({win.width - 45.f, 35.f});
		menu->addChild(btn);
		this->addChild(menu);
		geode::cocos::handleTouchPriority(menu);
	}
};
