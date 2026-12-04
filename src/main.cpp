// GMD Assistant v2 - Wave / Ship click assistant for Geode 5.x, GD 2.2081
//
// Input path in GD 2.2081: real taps arrive in GJBaseGameLayer::handleButton(down, button, isPlayer1).
// We hook it to (a) measure the player's CPS and (b) swallow real taps while the assistant drives.
// The assistant itself runs once per physics step from GJBaseGameLayer::processCommands.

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

// ============================ Config ============================

namespace {

struct Config {
	bool waveOn = true;
	float waveCps = 20.f;
	float waveReq = 10.f;
	bool waveFollow = false;    // follow tight corridors (off = straight spam at the starting height)

	bool shipOn = true;
	float shipCps = 20.f;
	float shipReq = 10.f;
	float shipGain = 1.f;       // tuning of the straight-fly controller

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
	CFG.waveFollow = m->getSavedValue<bool>("wave-follow2", false);
	CFG.shipOn = m->getSavedValue<bool>("ship-on", true);
	CFG.shipCps = m->getSavedValue<float>("ship-cps", 20.f);
	CFG.shipReq = m->getSavedValue<float>("ship-req", 10.f);
	CFG.shipGain = m->getSavedValue<float>("ship-gain", 1.f);
	CFG.tps = m->getSavedValue<float>("tps", 240.f);
	CFG.input = m->getSavedValue<int>("input", 0);
	CFG.hotkey = m->getSavedValue<std::string>("hotkey", "F8");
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
	m->setSavedValue<bool>("wave-follow2", CFG.waveFollow);
	m->setSavedValue<bool>("ship-on", CFG.shipOn);
	m->setSavedValue<float>("ship-cps", CFG.shipCps);
	m->setSavedValue<float>("ship-req", CFG.shipReq);
	m->setSavedValue<float>("ship-gain", CFG.shipGain);
	m->setSavedValue<float>("tps", CFG.tps);
	m->setSavedValue<int>("input", CFG.input);
	m->setSavedValue<std::string>("hotkey", CFG.hotkey);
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

	double phase = 0.0;               // time since assist start
	long periodIdx = -1;
	float duty = 0.5f;                // part of each click period the button is held
	float targetY = 0.f;
	float prevY = 0.f;
	float integ = 0.f;

	std::string status = "Idle";
	double statusT = 0.0;

	void reset() {
		presses.clear();
		held = false;
		assisting = false;
		injDown = false;
		mode = 0;
		phase = 0.0;
		periodIdx = -1;
		integ = 0.f;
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

// ============================ Level reading (wave corridor) ============================

struct Solid {
	GameObject* obj;
	float x;
};
std::vector<Solid> g_cache;           // solid / hazard / slope objects sorted by x
GJBaseGameLayer* g_cacheOwner = nullptr;
unsigned g_cacheCount = 0;

void clearCache() {
	g_cache.clear();
	g_cacheOwner = nullptr;
	g_cacheCount = 0;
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
		if (t == GameObjectType::Solid || t == GameObjectType::Hazard || t == GameObjectType::Slope) {
			g_cache.push_back({o, o->getPositionX()});
		}
	}
	std::sort(g_cache.begin(), g_cache.end(), [](Solid const& a, Solid const& b) { return a.x < b.x; });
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
	// only tight passages count as a corridor; an open area must not pull the wave around
	if (a && hi0 - lo0 > 150.f) a = false;
	if (b && hi1 - lo1 > 150.f) b = false;
	if (a && b) out = 0.4f * (lo0 + hi0) * 0.5f + 0.6f * (lo1 + hi1) * 0.5f;
	else if (a) out = (lo0 + hi0) * 0.5f;
	else if (b) out = (lo1 + hi1) * 0.5f;
	else return false;
	return true;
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

// ============================ The assistant ============================

void assistTick(GJBaseGameLayer* l, float dt) {
	ensureCfg();
	ST.now += dt;
	while (!ST.presses.empty() && ST.now - ST.presses.front() > 1.0) ST.presses.pop_front();

	auto p = l->m_player1;
	bool alive = p && !p->m_isDead && dt > 0.f;
	bool wave = alive && p->m_isDart && CFG.waveOn;
	bool ship = alive && p->m_isShip && CFG.shipOn;
	if (!wave && !ship) {
		stopAssist(l, "Idle");
		return;
	}

	int mode = wave ? 1 : 2;
	if (ST.assisting && ST.mode != mode) stopAssist(l, "Idle");

	float req = std::clamp(wave ? CFG.waveReq : CFG.shipReq, 1.f, 100.f);
	float outCps = std::clamp(wave ? CFG.waveCps : CFG.shipCps, 1.f, 100.f);

	// CPS of the real player over a short window
	float win = std::clamp(3.f / req, 0.5f, 1.f);
	int n = 0;
	for (auto t : ST.presses) if (ST.now - t <= win) n++;
	float realCps = static_cast<float>(n) / win;

	if (!ST.assisting) {
		if (realCps < req) {
			if (ST.now - ST.statusT > 0.15) {
				ST.statusT = ST.now;
				setStatus(fmt::format("Waiting {:.0f}/{:.0f} CPS", realCps, req));
			}
			return;
		}
		ST.assisting = true;
		ST.mode = mode;
		ST.phase = 0.0;
		ST.periodIdx = -1;
		ST.targetY = p->getPositionY();
		ST.prevY = ST.targetY;
		ST.integ = 0.f;
		// Keep assisted attempts out of normal progress (same flag the editor playtest uses).
		l->m_isTestMode = true;
	} else {
		// The player can always take over: stop tapping or hold the button.
		double idleLimit = std::max(0.35, 2.5 / req);
		bool idle = ST.now - ST.lastPress > idleLimit;
		bool longHold = ST.held && (ST.now - ST.holdStart > 0.4);
		if (idle || longHold || realCps < req * 0.5f) {
			stopAssist(l, idle ? "Idle" : "Player took over");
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

		if (mode == 1) {
			// WAVE: fixed click rate; the hold/release ratio of every period is chosen so the
			// net vertical movement of that period points at the middle of the free gap.
			float target = ST.targetY;
			bool follow = false;
			if (CFG.waveFollow) follow = corridorTarget(l, p->getPositionX(), y, v, target);
			float maxMove = v * static_cast<float>(T);
			float u = std::clamp(0.6f * (target - y) / maxMove, -1.f, 1.f);
			if (p->m_isUpsideDown) u = -u; // flipped gravity: holding moves the wave down
			ST.duty = std::clamp(0.5f + 0.5f * u, 0.1f, 0.9f);
			setStatus(fmt::format("Wave {} {:.0f} CPS {}", speedName(p->m_playerSpeed), outCps,
				follow ? "corridor" : "straight"));
		} else {
			// SHIP straight fly: PD + slow integral on the height where the assist started.
			float vest = (y - ST.prevY) / static_cast<float>(T);
			ST.prevY = y;
			float err = ST.targetY - y;
			if (p->m_isUpsideDown) { err = -err; vest = -vest; }
			bool mini = p->m_vehicleSize < 1.f;
			float g = CFG.shipGain * (mini ? 1.25f : 1.f);
			ST.integ = std::clamp(ST.integ + err * static_cast<float>(T) * 0.004f, -0.3f, 0.3f);
			ST.duty = std::clamp(0.4f + g * (0.01f * err - 0.0015f * vest) + ST.integ, 0.05f, 0.95f);
			setStatus(fmt::format("Ship {} {} straight-fly {:.0f} CPS", mini ? "mini" : "normal",
				speedName(p->m_playerSpeed), outCps));
		}
	}

	double frac = ST.phase / T - static_cast<double>(idx);
	inject(l, frac < ST.duty);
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
		} else {
			ST.held = false;
		}
		if (ST.assisting) return; // swallowed: the assistant is driving
		GJBaseGameLayer::handleButton(down, button, isPlayer1);
	}
};

class $modify(AssistPlayLayer, PlayLayer) {
	void resetLevel() {
		ST.reset();
		PlayLayer::resetLevel();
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
	ButtonSprite* m_tabSpr[3] = {nullptr, nullptr, nullptr};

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

	void showTab(int i) {
		m_content->removeAllChildren();
		for (int k = 0; k < 3; k++) {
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
			addToggle(menu, y0 - 114.f, "Follow tight gaps", &CFG.waveFollow);
		} else if (i == 1) {
			addToggle(menu, y0, "Enabled", &CFG.shipOn);
			addNumber(y0 - 38.f, "Cps", &CFG.shipCps, 1.f, 100.f);
			addNumber(y0 - 76.f, "Req Cps", &CFG.shipReq, 1.f, 100.f);
			addNumber(y0 - 114.f, "Gain", &CFG.shipGain, 0.1f, 5.f);
		} else {
			addNumber(y0, "TPS", &CFG.tps, 1.f, 2000.f);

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
			hint->setPosition({m_size.width / 2.f, y0 - 104.f});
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
		if (!Popup::init(340.f, 260.f)) return false;
		this->setTitle("GMD Assistant");

		m_content = CCNode::create();
		m_content->setContentSize(m_size);
		m_content->setPosition({0.f, 0.f});
		m_mainLayer->addChild(m_content);

		char const* names[3] = {"Wave", "Ship", "Menu"};
		for (int i = 0; i < 3; i++) {
			m_tabSpr[i] = ButtonSprite::create(names[i], 70, true, "bigFont.fnt", "GJ_button_04.png", 30.f, 0.6f);
			auto b = CCMenuItemExt::createSpriteExtra(m_tabSpr[i], [this, i](CCObject*) { showTab(i); });
			b->setPosition({m_size.width / 2.f + (i - 1) * 85.f, m_size.height - 55.f});
			m_buttonMenu->addChild(b);
		}

		m_status = CCLabelBMFont::create("Idle", "chatFont.fnt");
		m_status->setScale(0.6f);
		m_status->setPosition({m_size.width / 2.f, 16.f});
		m_mainLayer->addChild(m_status);
		this->schedule(schedule_selector(AssistantPopup::refresh), 0.2f);

		showTab(0);
		return true;
	}

	void refresh(float) {
		if (m_status) m_status->setString(ST.status.c_str());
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
