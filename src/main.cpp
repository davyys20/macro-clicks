#include <Geode/Geode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/CCDirector.hpp>
#include <Geode/utils/file.hpp>
#include <fmod.hpp>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <random>
#include <string>
#include <vector>

#ifdef GEODE_IS_WINDOWS
#include <Windows.h>
#endif

using namespace geode::prelude;

namespace {

struct MacroAction {
    uint64_t tick = 0;
    bool down = false;
    int button = 1;
};

struct CheckpointSnapshot {
    uint64_t tick = 0;
    size_t actionCount = 0;
    float startPercent = 0.0f;
    float maxPercent = 0.0f;
    float playerX = 0.0f;
};

struct MacroClipMeta {
    std::string id;
    int levelID = 0;
    std::string levelName = "Nivel";
    float startPercent = 0.0f;
    float maxPercent = 0.0f;
    size_t clickCount = 0;
};

struct MacroConfig {
    bool holdMode = true;
    bool clickSounds = true;       // Sonido durante macro / replay
    bool liveClickSounds = true;   // Sonido al jugar normal sin grabar
    float clickVolume = 1.65f;
    float pitchBase = 0.96f;
    float pitchVar = 0.04f;
    bool panelOpen = false;
    bool filterCurrentLevel = true;
};

struct MacroState {
    MacroConfig cfg;
    bool recActive = false;
    bool recPaused = false;
    bool replaying = false;
    bool prevReplaying = false;
    bool prevShiftDown = false;
    bool prevPanelKeyDown = false;
    bool isInjecting = false;

    bool recBtn1Held = false;
    bool recBtn2Held = false;
    bool repBtn1Held = false;
    bool repBtn2Held = false;

    uint64_t currentTick = 0;
    uint64_t lastRecordedTick1 = UINT64_MAX;
    uint64_t lastRecordedTick2 = UINT64_MAX;
    size_t replayIndex = 0;
    float lastResetX = 0.0f;

    int loadedLevelID = 0;
    std::string loadedLevelName = "Sin nivel";
    std::string activeClipId;
    std::string sessionClipId;

    float startPercent = 0.0f;
    float maxPercent = 0.0f;

    std::string statusMsg = "Listo (R-Ctrl para panel)";
    int clipPage = 0;

    std::vector<MacroAction> actions;
    std::vector<CheckpointSnapshot> checkpoints;
    std::vector<MacroClipMeta> clips;

    std::vector<std::string> downPaths;
    std::vector<std::string> upPaths;
    std::map<std::string, FMOD::Sound*> soundCache;
    FMOD::ChannelGroup* sfxGroup = nullptr;
    std::mt19937 rng{std::random_device{}()};
};

MacroState g_macro;

std::filesystem::path toStdPath(auto const& p) {
    return std::filesystem::path(p.string());
}

std::filesystem::path getSaveRoot() {
    return toStdPath(Mod::get()->getSaveDir());
}

std::filesystem::path getClicksDir() {
    return getSaveRoot() / "clicks";
}

std::filesystem::path getClipsDir() {
    return getSaveRoot() / "clips";
}

std::filesystem::path getIndexPath() {
    return getSaveRoot() / "macros_index.json";
}

std::string toLowerStr(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

std::string makeClipId() {
    auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    std::uniform_int_distribution<int> dist(1000, 9999);
    return fmt::format("{}_{}", static_cast<long long>(now % 1000000000LL), dist(g_macro.rng));
}

void saveConfig() {
    auto* mod = Mod::get();
    mod->setSavedValue("hold-mode", g_macro.cfg.holdMode);
    mod->setSavedValue("click-sounds", g_macro.cfg.clickSounds);
    mod->setSavedValue("live-click-sounds", g_macro.cfg.liveClickSounds);
    mod->setSavedValue("click-volume", static_cast<double>(g_macro.cfg.clickVolume));
    mod->setSavedValue("pitch-base", static_cast<double>(g_macro.cfg.pitchBase));
    mod->setSavedValue("pitch-var", static_cast<double>(g_macro.cfg.pitchVar));
    mod->setSavedValue("filter-level", g_macro.cfg.filterCurrentLevel);
}

void loadConfig() {
    auto* mod = Mod::get();
    g_macro.cfg.holdMode = mod->getSavedValue<bool>("hold-mode", true);
    g_macro.cfg.clickSounds = mod->getSavedValue<bool>("click-sounds", true);
    g_macro.cfg.liveClickSounds = mod->getSavedValue<bool>("live-click-sounds", true);
    g_macro.cfg.clickVolume = std::clamp(static_cast<float>(mod->getSavedValue<double>("click-volume", 1.65)), 0.0f, 3.0f);
    g_macro.cfg.pitchBase = std::clamp(static_cast<float>(mod->getSavedValue<double>("pitch-base", 0.96)), 0.70f, 1.40f);
    g_macro.cfg.pitchVar = std::clamp(static_cast<float>(mod->getSavedValue<double>("pitch-var", 0.04)), 0.00f, 0.20f);
    g_macro.cfg.filterCurrentLevel = mod->getSavedValue<bool>("filter-level", true);
}

float getGameSfxVolume() {
    if (auto* engine = FMODAudioEngine::sharedEngine()) {
        float v = engine->getEffectsVolume();
        if (v > 0.001f) return std::clamp(v, 0.15f, 1.0f);
    }
    return 1.0f;
}

void extractBundledClicksIfEmpty(std::filesystem::path const& dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    bool hasAny = false;
    for (auto const& e : std::filesystem::directory_iterator(dir, ec)) {
        if (!e.is_regular_file()) continue;
        auto ext = toLowerStr(e.path().extension().string());
        if (ext == ".wav" || ext == ".ogg" || ext == ".mp3") {
            hasAny = true;
            break;
        }
    }
    if (hasAny) return;

    auto resDir = toStdPath(Mod::get()->getResourcesDir()) / "clicks";
    if (!std::filesystem::exists(resDir, ec)) return;
    for (auto const& e : std::filesystem::directory_iterator(resDir, ec)) {
        if (!e.is_regular_file()) continue;
        auto ext = toLowerStr(e.path().extension().string());
        if (ext == ".wav" || ext == ".ogg" || ext == ".mp3") {
            std::filesystem::copy_file(e.path(), dir / e.path().filename(), std::filesystem::copy_options::overwrite_existing, ec);
        }
    }
}

void clearSoundCache() {
    for (auto& [_, snd] : g_macro.soundCache) {
        if (snd) snd->release();
    }
    g_macro.soundCache.clear();
}

void scanCustomClickSounds() {
    clearSoundCache();
    g_macro.downPaths.clear();
    g_macro.upPaths.clear();

    auto dir = getClicksDir();
    extractBundledClicksIfEmpty(dir);

    auto* engine = FMODAudioEngine::sharedEngine();
    FMOD::System* sys = engine ? engine->m_system : nullptr;
    if (sys && !g_macro.sfxGroup) {
        sys->getMasterChannelGroup(&g_macro.sfxGroup);
    }

    std::error_code ec;
    for (auto const& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file()) continue;
        auto ext = toLowerStr(entry.path().extension().string());
        if (ext != ".ogg" && ext != ".wav" && ext != ".mp3") continue;

        auto fullPath = entry.path().string();
        FMOD::Sound* snd = nullptr;
        if (sys) {
            FMOD_RESULT res = sys->createSound(fullPath.c_str(), FMOD_CREATESAMPLE | FMOD_2D, nullptr, &snd);
            if (res != FMOD_OK || !snd) {
                res = sys->createSound(fullPath.c_str(), FMOD_DEFAULT, nullptr, &snd);
            }
            if (res == FMOD_OK && snd) {
                snd->setMode(FMOD_2D | FMOD_LOOP_OFF);
                g_macro.soundCache[fullPath] = snd;
            }
        }

        auto name = toLowerStr(entry.path().filename().string());
        if (name.find("up") != std::string::npos || name.find("release") != std::string::npos) {
            g_macro.upPaths.push_back(fullPath);
        } else {
            g_macro.downPaths.push_back(fullPath);
        }
    }

    if (g_macro.downPaths.empty() && !g_macro.upPaths.empty()) g_macro.downPaths = g_macro.upPaths;
    if (g_macro.upPaths.empty() && !g_macro.downPaths.empty()) g_macro.upPaths = g_macro.downPaths;
}

void playClickSound(bool down, bool fromMacroReplay = false) {
    if (fromMacroReplay) {
        if (!g_macro.cfg.clickSounds) return;
    } else {
        if (!g_macro.cfg.liveClickSounds && !(g_macro.recActive && !g_macro.recPaused && g_macro.cfg.clickSounds)) return;
    }

    auto& pool = down ? g_macro.downPaths : g_macro.upPaths;
    if (pool.empty()) return;

    std::uniform_int_distribution<size_t> dist(0, pool.size() - 1);
    float minP = std::max(0.50f, g_macro.cfg.pitchBase - g_macro.cfg.pitchVar);
    float maxP = std::min(1.80f, g_macro.cfg.pitchBase + g_macro.cfg.pitchVar);
    std::uniform_real_distribution<float> pitchDist(minP, maxP);

    std::string chosen = pool[dist(g_macro.rng)];
    float pitch = pitchDist(g_macro.rng);
    float effVol = std::clamp(getGameSfxVolume() * g_macro.cfg.clickVolume, 0.10f, 3.0f);
    if (!down) effVol *= 0.45f;

    auto* engine = FMODAudioEngine::sharedEngine();
    FMOD::System* sys = engine ? engine->m_system : nullptr;
    auto it = g_macro.soundCache.find(chosen);

    if (sys && it != g_macro.soundCache.end() && it->second) {
        FMOD::Channel* ch = nullptr;
        if (sys->playSound(it->second, g_macro.sfxGroup, true, &ch) == FMOD_OK && ch) {
            ch->setMode(FMOD_2D | FMOD_LOOP_OFF);
            ch->setVolume(effVol);
            ch->setPitch(pitch);
            ch->setPaused(false);
            return;
        }
    }

    if (engine) {
        engine->playEffect(chosen.c_str(), pitch, 0.0f, effVol);
    }
}

void releaseInjectedButtons(GJBaseGameLayer* layer) {
    if (!layer) return;
    g_macro.isInjecting = true;
    if (g_macro.repBtn1Held) {
        layer->handleButton(false, 1, true);
        g_macro.repBtn1Held = false;
    }
    if (g_macro.repBtn2Held) {
        layer->handleButton(false, 2, true);
        g_macro.repBtn2Held = false;
    }
    g_macro.isInjecting = false;
}

void saveClipsIndex() {
    std::error_code ec;
    std::filesystem::create_directories(getSaveRoot(), ec);
    auto idxPath = getIndexPath();
    auto tmpPath = idxPath.string() + ".tmp";

    matjson::Value arr = matjson::Value::array();
    for (auto const& c : g_macro.clips) {
        matjson::Value obj;
        obj["id"] = c.id;
        obj["levelID"] = c.levelID;
        obj["levelName"] = c.levelName;
        obj["startPercent"] = static_cast<double>(c.startPercent);
        obj["maxPercent"] = static_cast<double>(c.maxPercent);
        obj["clickCount"] = static_cast<int>(c.clickCount);
        arr.push(obj);
    }
    {
        std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) return;
        out << arr.dump();
        out.flush();
    }
    std::filesystem::rename(tmpPath, idxPath, ec);
}

void loadClipsIndex() {
    g_macro.clips.clear();
    auto path = getIndexPath();
    if (!std::filesystem::exists(path)) return;

    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return;
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    auto parsed = matjson::parse(content);
    if (!parsed || !parsed.unwrap().isArray()) return;

    for (auto const& item : parsed.unwrap()) {
        MacroClipMeta meta;
        meta.id = item["id"].asString().unwrapOr("");
        meta.levelID = item["levelID"].asInt().unwrapOr(0);
        meta.levelName = item["levelName"].asString().unwrapOr("Nivel");
        meta.startPercent = static_cast<float>(item["startPercent"].asDouble().unwrapOr(0.0));
        meta.maxPercent = static_cast<float>(item["maxPercent"].asDouble().unwrapOr(0.0));
        auto rawClicks = item["clickCount"].asInt().unwrapOr(0);
        meta.clickCount = static_cast<size_t>(rawClicks > 0 ? rawClicks : 0);
        if (!meta.id.empty()) g_macro.clips.push_back(meta);
    }
}

std::filesystem::path getClipFilePath(std::string const& id) {
    std::error_code ec;
    std::filesystem::create_directories(getClipsDir(), ec);
    return getClipsDir() / fmt::format("clip_{}.json", id);
}

void saveClipActions(std::string const& id, std::vector<MacroAction> const& acts) {
    auto clipPath = getClipFilePath(id);
    auto tmpPath = clipPath.string() + ".tmp";
    std::error_code ec;

    matjson::Value arr = matjson::Value::array();
    for (auto const& a : acts) {
        matjson::Value obj;
        obj["t"] = static_cast<int64_t>(a.tick);
        obj["d"] = a.down;
        obj["b"] = a.button;
        arr.push(obj);
    }
    {
        std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) return;
        out << arr.dump();
        out.flush();
    }
    std::filesystem::rename(tmpPath, clipPath, ec);
}

bool loadClipById(std::string const& id) {
    auto path = getClipFilePath(id);
    if (!std::filesystem::exists(path)) return false;

    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return false;
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    auto parsed = matjson::parse(content);
    if (!parsed || !parsed.unwrap().isArray()) return false;

    g_macro.actions.clear();
    for (auto const& item : parsed.unwrap()) {
        MacroAction act;
        auto rawT = item["t"].asInt().unwrapOr(0);
        act.tick = rawT > 0 ? static_cast<uint64_t>(rawT) : 0ULL;
        act.down = item["d"].asBool().unwrapOr(false);
        act.button = item["b"].asInt().unwrapOr(1);
        g_macro.actions.push_back(act);
    }
    std::stable_sort(g_macro.actions.begin(), g_macro.actions.end(), [](auto const& a, auto const& b) {
        return a.tick < b.tick;
    });
    g_macro.activeClipId = id;
    g_macro.replayIndex = 0;
    return true;
}

void deleteClipById(std::string const& id) {
    std::error_code ec;
    std::filesystem::remove(getClipFilePath(id), ec);
    g_macro.clips.erase(
        std::remove_if(g_macro.clips.begin(), g_macro.clips.end(), [&](auto const& c) { return c.id == id; }),
        g_macro.clips.end()
    );
    if (g_macro.activeClipId == id) {
        g_macro.activeClipId.clear();
        g_macro.actions.clear();
        g_macro.replayIndex = 0;
    }
    if (g_macro.sessionClipId == id) {
        g_macro.sessionClipId.clear();
    }
    saveClipsIndex();
}

std::vector<MacroClipMeta> getFilteredClips() {
    std::vector<MacroClipMeta> out;
    for (auto const& c : g_macro.clips) {
        if (g_macro.cfg.filterCurrentLevel && c.levelID != g_macro.loadedLevelID) continue;
        out.push_back(c);
    }
    return out;
}

float getCurrentLevelPercent() {
    auto* pl = PlayLayer::get();
    if (!pl || !pl->m_player1 || pl->m_levelLength <= 0.f) return 0.0f;
    return std::clamp((pl->m_player1->getPositionX() / pl->m_levelLength) * 100.0f, 0.0f, 100.0f);
}

size_t countDownClicks(std::vector<MacroAction> const& acts) {
    size_t n = 0;
    for (auto const& a : acts) if (a.down) n++;
    return n;
}

void recordButtonEvent(bool down, int button, bool isPlayer1) {
    if (!isPlayer1 || (button != 1 && button != 2)) return;

    if (!g_macro.isInjecting) {
        playClickSound(down, false);
    }

    if (!g_macro.recActive || g_macro.recPaused || g_macro.isInjecting) return;

    bool& held = (button == 1) ? g_macro.recBtn1Held : g_macro.recBtn2Held;
    uint64_t& lastT = (button == 1) ? g_macro.lastRecordedTick1 : g_macro.lastRecordedTick2;
    if (held == down && lastT == g_macro.currentTick) return;

    held = down;
    lastT = g_macro.currentTick;
    g_macro.actions.push_back({g_macro.currentTick, down, button});
}

void commitRecordingClip(bool finalSave = false) {
    if (g_macro.actions.empty()) return;
    if (g_macro.sessionClipId.empty()) {
        g_macro.sessionClipId = g_macro.activeClipId.empty() ? makeClipId() : g_macro.activeClipId;
    }
    g_macro.activeClipId = g_macro.sessionClipId;

    std::vector<MacroAction> clean = g_macro.actions;
    std::stable_sort(clean.begin(), clean.end(), [](auto const& a, auto const& b) {
        return a.tick < b.tick;
    });

    uint64_t endTick = clean.back().tick + 1;
    if (g_macro.recBtn1Held) clean.push_back({endTick, false, 1});
    if (g_macro.recBtn2Held) clean.push_back({endTick, false, 2});

    saveClipActions(g_macro.activeClipId, clean);

    MacroClipMeta meta;
    meta.id = g_macro.activeClipId;
    meta.levelID = g_macro.loadedLevelID;
    meta.levelName = g_macro.loadedLevelName;
    meta.startPercent = g_macro.startPercent;
    meta.maxPercent = std::max(g_macro.maxPercent, getCurrentLevelPercent());
    meta.clickCount = countDownClicks(clean);

    bool updated = false;
    for (auto& c : g_macro.clips) {
        if (c.id == meta.id) { c = meta; updated = true; break; }
    }
    if (!updated) g_macro.clips.insert(g_macro.clips.begin(), meta);
    saveClipsIndex();

    if (finalSave) {
        g_macro.statusMsg = fmt::format("Guardado: {:.0f}%->{:.0f}% ({} clk)", meta.startPercent, meta.maxPercent, meta.clickCount);
    } else {
        g_macro.statusMsg = fmt::format("Clip activo: {} clk", meta.clickCount);
    }
}

class MacroPanel : public CCLayer {
protected:
    CCNode* m_card = nullptr;
    std::vector<std::string> m_visibleClipIds;

public:
    static MacroPanel* create() {
        auto* ret = new MacroPanel();
        if (ret && ret->init()) { ret->autorelease(); return ret; }
        CC_SAFE_DELETE(ret);
        return nullptr;
    }

    bool init() override {
        if (!CCLayer::init()) return false;
        this->setTouchEnabled(true);
        this->rebuild();
        return true;
    }

    void registerWithTouchDispatcher() override {
        CCDirector::get()->getTouchDispatcher()->addTargetedDelegate(this, -520, true);
    }

    bool ccTouchBegan(CCTouch* touch, CCEvent*) override {
        if (!g_macro.cfg.panelOpen || !m_card) return false;
        auto local = m_card->convertToNodeSpace(touch->getLocation());
        auto sz = m_card->getContentSize();
        return local.x >= 0.f && local.y >= 0.f && local.x <= sz.width && local.y <= sz.height;
    }

    CCMenuItemSpriteExtra* makePill(std::string const& txt, CCSize sz, ccColor3B fill, ccColor3B stroke, SEL_MenuHandler cb, int tag = -1) {
        auto* node = CCNode::create();
        node->setContentSize(sz);
        auto* bg = CCLayerColor::create({fill.r, fill.g, fill.b, 240}, sz.width, sz.height);
        node->addChild(bg);
        auto* border = CCDrawNode::create();
        CCPoint pts[4] = {{0, 0}, {sz.width, 0}, {sz.width, sz.height}, {0, sz.height}};
        border->drawPolygon(pts, 4, {0, 0, 0, 0}, 1.1f, ccc4FFromccc3B(stroke));
        node->addChild(border, 2);
        auto* lbl = CCLabelBMFont::create(txt.c_str(), "bigFont.fnt");
        lbl->setScale(0.21f);
        lbl->setPosition({sz.width / 2.f, sz.height / 2.f});
        lbl->setColor({244, 242, 255});
        node->addChild(lbl, 3);
        auto* btn = CCMenuItemSpriteExtra::create(node, this, cb);
        btn->m_scaleMultiplier = 1.03f;
        if (tag >= 0) btn->setTag(tag);
        return btn;
    }

    void rebuild() {
        this->removeAllChildren();
        m_visibleClipIds.clear();

        auto win = CCDirector::get()->getWinSize();
        float w = 360.f, h = 282.f;

        m_card = CCNode::create();
        m_card->setContentSize({w, h});
        m_card->setAnchorPoint({0.5f, 0.5f});
        m_card->setPosition({win.width / 2.f, win.height / 2.f});
        this->addChild(m_card, 1);

        ccColor3B accent = {168, 120, 255};
        ccColor3B stroke = {90, 74, 130};

        auto* bg = CCLayerColor::create({14, 14, 20, 246}, w, h);
        m_card->addChild(bg);

        auto* frame = CCDrawNode::create();
        CCPoint box[4] = {{0, 0}, {w, 0}, {w, h}, {0, h}};
        frame->drawPolygon(box, 4, {0, 0, 0, 0}, 1.2f, ccc4FFromccc3B(stroke));
        m_card->addChild(frame, 2);

        auto* title = CCLabelBMFont::create("AETHER MACRO  [R-CTRL]", "bigFont.fnt");
        title->setScale(0.24f);
        title->setAnchorPoint({0.f, 0.5f});
        title->setPosition({12.f, h - 16.f});
        title->setColor(accent);
        m_card->addChild(title, 3);

        auto* menu = CCMenu::create();
        menu->setPosition({0.f, 0.f});
        m_card->addChild(menu, 4);

        auto* closeBtn = makePill("X", {26.f, 17.f}, {52, 20, 28}, {235, 87, 108}, menu_selector(MacroPanel::onClose));
        closeBtn->setPosition({w - 22.f, h - 16.f});
        menu->addChild(closeBtn);

        std::string recLabel = !g_macro.recActive ? "PLAY REC" : (g_macro.recPaused ? "RESUME" : "PAUSE");
        auto* recBtn = makePill(recLabel, {104.f, 20.f},
            g_macro.recActive && !g_macro.recPaused ? ccColor3B{64, 24, 34} : ccColor3B{28, 24, 42},
            g_macro.recActive && !g_macro.recPaused ? ccColor3B{235, 87, 108} : accent,
            menu_selector(MacroPanel::onPlayPauseRec));
        recBtn->setPosition({64.f, h - 42.f});
        menu->addChild(recBtn);

        auto* saveBtn = makePill("GUARDAR", {96.f, 20.f}, {22, 34, 30}, {72, 214, 138}, menu_selector(MacroPanel::onSaveClip));
        saveBtn->setPosition({170.f, h - 42.f});
        menu->addChild(saveBtn);

        auto* shiftBtn = makePill(g_macro.cfg.holdMode ? "SHIFT: HOLD" : "SHIFT: AUTO",
            {112.f, 20.f}, {22, 22, 34}, g_macro.cfg.holdMode ? stroke : accent, menu_selector(MacroPanel::onToggleShiftMode));
        shiftBtn->setPosition({w - 68.f, h - 42.f});
        menu->addChild(shiftBtn);

        auto* liveBtn = makePill(g_macro.cfg.liveClickSounds ? "LIVE SFX: ON" : "LIVE SFX: OFF",
            {92.f, 18.f}, {22, 22, 34}, g_macro.cfg.liveClickSounds ? ccColor3B{72, 214, 138} : stroke, menu_selector(MacroPanel::onToggleLiveSound));
        liveBtn->setPosition({58.f, h - 66.f});
        menu->addChild(liveBtn);

        auto* sfxBtn = makePill(g_macro.cfg.clickSounds ? "REC SFX: ON" : "REC SFX: OFF",
            {84.f, 18.f}, {22, 22, 34}, g_macro.cfg.clickSounds ? ccColor3B{120, 190, 255} : stroke, menu_selector(MacroPanel::onToggleSound));
        sfxBtn->setPosition({150.f, h - 66.f});
        menu->addChild(sfxBtn);

        auto* vDown = makePill("V-", {30.f, 18.f}, {22, 22, 34}, stroke, menu_selector(MacroPanel::onVolDown));
        vDown->setPosition({212.f, h - 66.f});
        menu->addChild(vDown);
        auto* vUp = makePill("V+", {30.f, 18.f}, {22, 22, 34}, stroke, menu_selector(MacroPanel::onVolUp));
        vUp->setPosition({245.f, h - 66.f});
        menu->addChild(vUp);

        auto* testBtn = makePill("TEST", {44.f, 18.f}, {32, 22, 54}, accent, menu_selector(MacroPanel::onTestAudio));
        testBtn->setPosition({285.f, h - 66.f});
        menu->addChild(testBtn);

        auto* dirBtn = makePill("DIR", {42.f, 18.f}, {22, 32, 44}, {96, 196, 240}, menu_selector(MacroPanel::onOpenFolder));
        dirBtn->setPosition({w - 30.f, h - 66.f});
        menu->addChild(dirBtn);

        float effVol = getGameSfxVolume() * g_macro.cfg.clickVolume;
        auto* audioLbl = CCLabelBMFont::create(
            fmt::format("SFX x{:.1f} ({:.0f}%) | Grabados ahora: {} | Audios: {}",
                g_macro.cfg.clickVolume, effVol * 100.f, countDownClicks(g_macro.actions), g_macro.soundCache.size()).c_str(),
            "chatFont.fnt");
        audioLbl->setScale(0.36f);
        audioLbl->setAnchorPoint({0.f, 0.5f});
        audioLbl->setPosition({12.f, h - 87.f});
        audioLbl->setColor({195, 225, 255});
        m_card->addChild(audioLbl, 3);

        auto filtered = getFilteredClips();
        int perPage = 4;
        int maxPage = std::max(0, (static_cast<int>(filtered.size()) - 1) / perPage);
        g_macro.clipPage = std::clamp(g_macro.clipPage, 0, maxPage);

        auto* filterBtn = makePill(g_macro.cfg.filterCurrentLevel ? "FILTRO: NIVEL" : "FILTRO: TODOS",
            {116.f, 18.f}, {24, 22, 38}, accent, menu_selector(MacroPanel::onToggleFilter));
        filterBtn->setPosition({70.f, h - 108.f});
        menu->addChild(filterBtn);

        auto* countLbl = CCLabelBMFont::create(
            fmt::format("Clips: {} ({})", filtered.size(), g_macro.loadedLevelName).c_str(),
            "chatFont.fnt");
        countLbl->setScale(0.34f);
        countLbl->setAnchorPoint({0.f, 0.5f});
        countLbl->setPosition({134.f, h - 108.f});
        countLbl->setColor({235, 215, 130});
        m_card->addChild(countLbl, 3);

        auto* prevBtn = makePill("<", {24.f, 17.f}, {24, 22, 38}, stroke, menu_selector(MacroPanel::onPrevPage));
        prevBtn->setPosition({w - 44.f, h - 108.f});
        menu->addChild(prevBtn);
        auto* nextBtn = makePill(">", {24.f, 17.f}, {24, 22, 38}, stroke, menu_selector(MacroPanel::onNextPage));
        nextBtn->setPosition({w - 18.f, h - 108.f});
        menu->addChild(nextBtn);

        int startIdx = g_macro.clipPage * perPage;
        for (int i = 0; i < perPage; ++i) {
            int idx = startIdx + i;
            float rowY = h - 134.f - i * 26.f;

            auto* rowBg = CCLayerColor::create({20, 20, 30, 220}, w - 24.f, 22.f);
            rowBg->setPosition({12.f, rowY - 11.f});
            m_card->addChild(rowBg, 2);

            if (idx >= static_cast<int>(filtered.size())) {
                auto* emptyLbl = CCLabelBMFont::create("— Sin grabacion —", "chatFont.fnt");
                emptyLbl->setScale(0.36f);
                emptyLbl->setAnchorPoint({0.f, 0.5f});
                emptyLbl->setPosition({18.f, rowY});
                emptyLbl->setColor({110, 110, 135});
                m_card->addChild(emptyLbl, 3);
                continue;
            }

            auto const& c = filtered[idx];
            m_visibleClipIds.push_back(c.id);
            bool isSelected = (c.id == g_macro.activeClipId);

            std::string line = fmt::format("{}{} | {:.0f}%->{:.0f}% | {} clk",
                isSelected ? "* " : "", c.levelName.substr(0, 14), c.startPercent, c.maxPercent, c.clickCount);
            auto* rowLbl = CCLabelBMFont::create(line.c_str(), "chatFont.fnt");
            rowLbl->setScale(0.35f);
            rowLbl->setAnchorPoint({0.f, 0.5f});
            rowLbl->setPosition({18.f, rowY});
            rowLbl->setColor(isSelected ? ccColor3B{110, 235, 165} : ccColor3B{230, 228, 245});
            m_card->addChild(rowLbl, 3);

            auto* useBtn = makePill("USAR", {46.f, 16.f}, isSelected ? ccColor3B{26, 56, 40} : ccColor3B{30, 26, 48}, accent, menu_selector(MacroPanel::onUseClip), i);
            useBtn->setPosition({w - 86.f, rowY});
            menu->addChild(useBtn);

            auto* delBtn = makePill("X", {26.f, 16.f}, {52, 20, 28}, {235, 87, 108}, menu_selector(MacroPanel::onDeleteClip), i);
            delBtn->setPosition({w - 42.f, rowY});
            menu->addChild(delBtn);
        }

        auto* stLbl = CCLabelBMFont::create(g_macro.statusMsg.c_str(), "chatFont.fnt");
        stLbl->setScale(0.36f);
        stLbl->setPosition({w / 2.f, 14.f});
        stLbl->setColor({150, 220, 175});
        m_card->addChild(stLbl, 3);
    }

    void onClose(CCObject*) { g_macro.cfg.panelOpen = false; this->setVisible(false); }
    void onPlayPauseRec(CCObject*) {
        float pct = getCurrentLevelPercent();
        if (!g_macro.recActive) {
            g_macro.recActive = true; g_macro.recPaused = false; g_macro.replaying = false;
            g_macro.sessionClipId = makeClipId();
            g_macro.activeClipId = g_macro.sessionClipId;
            g_macro.actions.clear(); g_macro.checkpoints.clear();
            g_macro.recBtn1Held = false; g_macro.recBtn2Held = false;
            g_macro.lastRecordedTick1 = UINT64_MAX; g_macro.lastRecordedTick2 = UINT64_MAX;
            g_macro.currentTick = 0; g_macro.startPercent = pct; g_macro.maxPercent = pct;
            g_macro.statusMsg = fmt::format("Grabando desde {:.0f}%...", pct);
        } else {
            g_macro.recPaused = !g_macro.recPaused;
            if (g_macro.recPaused) { commitRecordingClip(true); }
            else g_macro.statusMsg = "Reanudando mismo clip...";
        }
        rebuild();
    }
    void onSaveClip(CCObject*) {
        commitRecordingClip(true);
        g_macro.recActive = false; g_macro.recPaused = false; g_macro.sessionClipId.clear();
        rebuild();
    }
    void onToggleShiftMode(CCObject*) { g_macro.cfg.holdMode = !g_macro.cfg.holdMode; g_macro.replaying = false; saveConfig(); rebuild(); }
    void onToggleLiveSound(CCObject*) { g_macro.cfg.liveClickSounds = !g_macro.cfg.liveClickSounds; scanCustomClickSounds(); saveConfig(); rebuild(); }
    void onToggleSound(CCObject*) { g_macro.cfg.clickSounds = !g_macro.cfg.clickSounds; scanCustomClickSounds(); saveConfig(); rebuild(); }
    void onVolDown(CCObject*) { g_macro.cfg.clickVolume = std::clamp(g_macro.cfg.clickVolume - 0.25f, 0.0f, 3.0f); saveConfig(); rebuild(); }
    void onVolUp(CCObject*) { g_macro.cfg.clickVolume = std::clamp(g_macro.cfg.clickVolume + 0.25f, 0.0f, 3.0f); saveConfig(); rebuild(); }
    void onTestAudio(CCObject*) {
        scanCustomClickSounds();
        playClickSound(true, false);
        g_macro.statusMsg = g_macro.soundCache.empty()
            ? "Carpeta clicks/ vacia"
            : fmt::format("Test OK ({} audios)", g_macro.soundCache.size());
        rebuild();
    }
    void onToggleFilter(CCObject*) { g_macro.cfg.filterCurrentLevel = !g_macro.cfg.filterCurrentLevel; g_macro.clipPage = 0; saveConfig(); rebuild(); }
    void onPrevPage(CCObject*) { g_macro.clipPage = std::max(0, g_macro.clipPage - 1); rebuild(); }
    void onNextPage(CCObject*) { g_macro.clipPage++; rebuild(); }
    void onUseClip(CCObject* sender) {
        int idx = sender ? sender->getTag() : -1;
        if (idx < 0 || idx >= static_cast<int>(m_visibleClipIds.size())) return;
        if (loadClipById(m_visibleClipIds[idx])) g_macro.statusMsg = fmt::format("Clip activo ({} clk)", countDownClicks(g_macro.actions));
        rebuild();
    }
    void onDeleteClip(CCObject* sender) {
        int idx = sender ? sender->getTag() : -1;
        if (idx < 0 || idx >= static_cast<int>(m_visibleClipIds.size())) return;
        deleteClipById(m_visibleClipIds[idx]);
        g_macro.statusMsg = "Grabacion borrada";
        rebuild();
    }
    void onOpenFolder(CCObject*) {
        auto dir = getClicksDir();
        extractBundledClicksIfEmpty(dir);
        auto strPath = dir.string();
        geode::utils::file::openFolder(strPath);
    }
};

MacroPanel* ensurePanelOnRunningScene(bool createIfMissing) {
    auto* scene = CCDirector::get()->getRunningScene();
    if (!scene) return nullptr;
    if (auto* existing = typeinfo_cast<MacroPanel*>(scene->getChildByID("macro-panel"_spr))) return existing;
    if (!createIfMissing) return nullptr;
    auto* panel = MacroPanel::create();
    panel->setID("macro-panel"_spr);
    panel->setVisible(g_macro.cfg.panelOpen);
    scene->addChild(panel, 99999);
    return panel;
}

class MacroHotkeyWatcher : public CCObject {
public:
    void onTick(float) {
#ifdef GEODE_IS_WINDOWS
        bool panelKeyDown = (GetAsyncKeyState(VK_RCONTROL) & 0x8000) != 0;
        if (panelKeyDown && !g_macro.prevPanelKeyDown) {
            g_macro.cfg.panelOpen = !g_macro.cfg.panelOpen;
            if (auto* panel = ensurePanelOnRunningScene(g_macro.cfg.panelOpen)) {
                panel->setVisible(g_macro.cfg.panelOpen);
                if (g_macro.cfg.panelOpen) {
                    scanCustomClickSounds();
                    panel->rebuild();
                }
            }
        }
        g_macro.prevPanelKeyDown = panelKeyDown;

        bool shiftDown = (GetAsyncKeyState(VK_LSHIFT) & 0x8000) != 0;
        bool canReplay = !g_macro.recActive || g_macro.recPaused;
        if (g_macro.cfg.holdMode) g_macro.replaying = canReplay && shiftDown;
        else if (shiftDown && !g_macro.prevShiftDown && canReplay) g_macro.replaying = !g_macro.replaying;
        g_macro.prevShiftDown = shiftDown;
#endif
    }
};

MacroHotkeyWatcher* g_watcher = nullptr;

} // namespace

class $modify(MacroGameHook, GJBaseGameLayer) {
    void handleButton(bool down, int button, bool isPlayer1) {
        recordButtonEvent(down, button, isPlayer1);
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        if (g_macro.recActive && !g_macro.recPaused) {
            float pct = getCurrentLevelPercent();
            if (pct > g_macro.maxPercent) g_macro.maxPercent = pct;
        }

        bool canReplay = g_macro.replaying && (!g_macro.recActive || g_macro.recPaused) && !g_macro.actions.empty();
        if (canReplay && !g_macro.prevReplaying) {
            auto it = std::lower_bound(
                g_macro.actions.begin(), g_macro.actions.end(), g_macro.currentTick,
                [](MacroAction const& a, uint64_t t) { return a.tick < t; }
            );
            g_macro.replayIndex = static_cast<size_t>(std::distance(g_macro.actions.begin(), it));
            releaseInjectedButtons(this);
        } else if (!canReplay && g_macro.prevReplaying) {
            releaseInjectedButtons(this);
        } else if (canReplay) {
            while (g_macro.replayIndex < g_macro.actions.size() &&
                   g_macro.actions[g_macro.replayIndex].tick <= g_macro.currentTick) {
                auto const& act = g_macro.actions[g_macro.replayIndex++];
                bool& held = (act.button == 1) ? g_macro.repBtn1Held : g_macro.repBtn2Held;
                if (held != act.down) {
                    held = act.down;
                    g_macro.isInjecting = true;
                    this->handleButton(act.down, act.button, true);
                    g_macro.isInjecting = false;
                    playClickSound(act.down, true);
                }
            }
        }
        g_macro.prevReplaying = canReplay;

        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
        g_macro.currentTick++;
    }
};

class $modify(MacroPlayHook, PlayLayer) {
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        if (!PlayLayer::init(level, dontCreateObjects)) return false;
        scanCustomClickSounds();
        loadClipsIndex();

        g_macro.loadedLevelID = level ? level->m_levelID : 0;
        g_macro.loadedLevelName = (level && !level->m_levelName.empty())
            ? std::string(level->m_levelName)
            : fmt::format("Nivel {}", g_macro.loadedLevelID);

        g_macro.activeClipId.clear();
        g_macro.sessionClipId.clear();
        g_macro.actions.clear();
        g_macro.checkpoints.clear();
        for (auto const& c : g_macro.clips) {
            if (c.levelID == g_macro.loadedLevelID) { loadClipById(c.id); break; }
        }

        g_macro.currentTick = 0;
        g_macro.lastRecordedTick1 = UINT64_MAX;
        g_macro.lastRecordedTick2 = UINT64_MAX;
        g_macro.replayIndex = 0;
        g_macro.replaying = false;
        g_macro.prevReplaying = false;
        g_macro.recBtn1Held = false;
        g_macro.recBtn2Held = false;
        g_macro.repBtn1Held = false;
        g_macro.repBtn2Held = false;
        g_macro.lastResetX = m_player1 ? m_player1->getPositionX() : 0.f;
        return true;
    }

    void pushButton(int button, bool isPlayer1) {
        recordButtonEvent(true, button, isPlayer1);
        PlayLayer::pushButton(button, isPlayer1);
    }

    void releaseButton(int button, bool isPlayer1) {
        recordButtonEvent(false, button, isPlayer1);
        PlayLayer::releaseButton(button, isPlayer1);
    }

    void storeCheckpoint(CheckpointObject* cp) {
        PlayLayer::storeCheckpoint(cp);
        if (g_macro.recActive && !g_macro.recPaused && m_isPracticeMode) {
            float curX = m_player1 ? m_player1->getPositionX() : 0.f;
            float curPct = getCurrentLevelPercent();
            g_macro.checkpoints.push_back({g_macro.currentTick, g_macro.actions.size(), curPct, g_macro.maxPercent, curX});
        }
    }

    void removeCheckpoint(bool first) {
        PlayLayer::removeCheckpoint(first);
        if (!g_macro.checkpoints.empty()) {
            if (first) g_macro.checkpoints.erase(g_macro.checkpoints.begin());
            else g_macro.checkpoints.pop_back();
        }
    }

    void resetLevel() {
        releaseInjectedButtons(this);
        g_macro.recBtn1Held = false;
        g_macro.recBtn2Held = false;

        float curX = m_player1 ? m_player1->getPositionX() : 0.f;
        float curPct = getCurrentLevelPercent();
        bool jumpedStartPos = std::fabs(curX - g_macro.lastResetX) > 250.f;
        g_macro.lastResetX = curX;

        if (g_macro.recActive && !g_macro.recPaused && m_isPracticeMode && !jumpedStartPos && !g_macro.checkpoints.empty()) {
            auto const& lastCp = g_macro.checkpoints.back();
            g_macro.currentTick = lastCp.tick;
            if (lastCp.actionCount <= g_macro.actions.size()) {
                g_macro.actions.resize(lastCp.actionCount);
            }
            g_macro.maxPercent = lastCp.maxPercent;
        } else {
            if (g_macro.recActive && !g_macro.recPaused && !g_macro.actions.empty()) {
                commitRecordingClip(false);
            }
            g_macro.currentTick = 0;
            g_macro.replayIndex = 0;
            g_macro.prevReplaying = false;
            if (g_macro.recActive) {
                if (g_macro.sessionClipId.empty()) g_macro.sessionClipId = makeClipId();
                g_macro.activeClipId = g_macro.sessionClipId;
                g_macro.checkpoints.clear();
                g_macro.startPercent = curPct;
                g_macro.maxPercent = std::max(g_macro.maxPercent, curPct);
            }
        }
        PlayLayer::resetLevel();
    }
};

class $modify(MacroDirectorHook, CCDirector) {
    void willSwitchToScene(CCScene* scene) {
        CCDirector::willSwitchToScene(scene);
    }
};

$on_mod(Loaded) {
    loadConfig();
    loadClipsIndex();
    scanCustomClickSounds();
    g_watcher = new MacroHotkeyWatcher();
    CCDirector::get()->getScheduler()->scheduleSelector(
        schedule_selector(MacroHotkeyWatcher::onTick), g_watcher, 0.0f, false);
}
