#include <Geode/Geode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/CCDirector.hpp>
#include <Geode/utils/file.hpp>
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <vector>

#ifdef GEODE_IS_WINDOWS
#include <Windows.h>
#endif

using namespace geode::prelude;

namespace {

struct MacroAction {
    int tick = 0;
    bool down = false;
    int button = 1;
};

struct CheckpointSnapshot {
    int tick = 0;
    size_t actionCount = 0;
};

struct MacroConfig {
    bool holdMode = true;        // true = HOLD Shift, false = AUTO (1 toque Shift)
    bool clickSounds = true;     // Sonido sincronizado
    float clickVolume = 0.65f;   // 0.0f a 1.5f
    float pitchBase = 1.00f;     // 0.70f a 1.40f
    float pitchVar = 0.05f;      // 0.00f a 0.20f
    bool panelOpen = false;
};

struct MacroState {
    MacroConfig cfg;
    bool recActive = false;
    bool recPaused = false;
    bool replaying = false;
    bool prevShiftDown = false;
    bool prevIDown = false;
    bool isInjecting = false;

    int currentTick = 0;
    size_t replayIndex = 0;
    int loadedLevelID = 0;

    float startPercent = 0.0f;
    float maxPercent = 0.0f;
    float savedStartPercent = 0.0f;
    float savedMaxPercent = 0.0f;

    std::string statusMsg = "Listo";
    std::vector<MacroAction> actions;
    std::vector<CheckpointSnapshot> checkpoints;
    std::vector<std::string> downSounds;
    std::vector<std::string> upSounds;
    std::mt19937 rng{std::random_device{}()};
};

MacroState g_macro;

std::filesystem::path toStdPath(auto const& p) {
    return std::filesystem::path(p.string());
}

std::filesystem::path getMacroPath(int levelID) {
    auto base = toStdPath(Mod::get()->getSaveDir());
    int safeID = std::max(0, levelID);
    return base / fmt::format("macro_{}.json", safeID);
}

std::filesystem::path getClicksDir() {
    auto base = toStdPath(Mod::get()->getSaveDir());
    return base / "clicks";
}

std::string toLowerStr(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

void saveConfig() {
    auto* mod = Mod::get();
    mod->setSavedValue("hold-mode", g_macro.cfg.holdMode);
    mod->setSavedValue("click-sounds", g_macro.cfg.clickSounds);
    mod->setSavedValue("click-volume", static_cast<double>(g_macro.cfg.clickVolume));
    mod->setSavedValue("pitch-base", static_cast<double>(g_macro.cfg.pitchBase));
    mod->setSavedValue("pitch-var", static_cast<double>(g_macro.cfg.pitchVar));
}

void loadConfig() {
    auto* mod = Mod::get();
    g_macro.cfg.holdMode = mod->getSavedValue<bool>("hold-mode", true);
    g_macro.cfg.clickSounds = mod->getSavedValue<bool>("click-sounds", true);
    g_macro.cfg.clickVolume = std::clamp(static_cast<float>(mod->getSavedValue<double>("click-volume", 0.65)), 0.0f, 1.5f);
    g_macro.cfg.pitchBase = std::clamp(static_cast<float>(mod->getSavedValue<double>("pitch-base", 1.00)), 0.70f, 1.40f);
    g_macro.cfg.pitchVar = std::clamp(static_cast<float>(mod->getSavedValue<double>("pitch-var", 0.05)), 0.00f, 0.20f);
}

void scanCustomClickSounds() {
    g_macro.downSounds.clear();
    g_macro.upSounds.clear();
    auto dir = getClicksDir();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    for (auto const& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file()) continue;
        auto ext = toLowerStr(entry.path().extension().string());
        if (ext != ".ogg" && ext != ".wav" && ext != ".mp3") continue;

        auto name = toLowerStr(entry.path().filename().string());
        auto fullPath = entry.path().string();

        if (name.find("up") != std::string::npos || name.find("soltar") != std::string::npos || name.find("release") != std::string::npos) {
            g_macro.upSounds.push_back(fullPath);
        } else {
            g_macro.downSounds.push_back(fullPath);
        }
    }

    if (g_macro.downSounds.empty() && !g_macro.upSounds.empty()) {
        g_macro.downSounds = g_macro.upSounds;
    }
    if (g_macro.upSounds.empty() && !g_macro.downSounds.empty()) {
        g_macro.upSounds = g_macro.downSounds;
    }
}

void playRandomClick(bool down) {
    if (!g_macro.cfg.clickSounds) return;
    auto& pool = down ? g_macro.downSounds : g_macro.upSounds;
    if (pool.empty()) return;

    std::uniform_int_distribution<size_t> dist(0, pool.size() - 1);
    float minP = std::max(0.50f, g_macro.cfg.pitchBase - g_macro.cfg.pitchVar);
    float maxP = std::min(1.80f, g_macro.cfg.pitchBase + g_macro.cfg.pitchVar);
    std::uniform_real_distribution<float> pitchDist(minP, maxP);

    std::string chosen = pool[dist(g_macro.rng)];
    float pitch = pitchDist(g_macro.rng);

    if (auto* engine = FMODAudioEngine::sharedEngine()) {
        engine->playEffect(chosen.c_str(), pitch, 0.0f, g_macro.cfg.clickVolume);
    }
}

void saveMacroToDisk(int levelID) {
    matjson::Value root;
    root["startPercent"] = static_cast<double>(g_macro.savedStartPercent);
    root["maxPercent"] = static_cast<double>(g_macro.savedMaxPercent);

    matjson::Value arr = matjson::Value::array();
    for (auto const& a : g_macro.actions) {
        matjson::Value obj;
        obj["t"] = a.tick;
        obj["d"] = a.down;
        obj["b"] = a.button;
        arr.push(obj);
    }
    root["actions"] = arr;

    std::ofstream out(getMacroPath(levelID), std::ios::binary | std::ios::trunc);
    if (out.is_open()) {
        out << root.dump();
        g_macro.statusMsg = fmt::format("Guardado macro_{}.json", std::max(0, levelID));
    }
}

void loadMacroFromDisk(int levelID) {
    g_macro.actions.clear();
    g_macro.checkpoints.clear();
    g_macro.savedStartPercent = 0.0f;
    g_macro.savedMaxPercent = 0.0f;
    g_macro.loadedLevelID = std::max(0, levelID);

    auto path = getMacroPath(g_macro.loadedLevelID);
    if (!std::filesystem::exists(path)) return;

    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return;
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    auto parsed = matjson::parse(content);
    if (!parsed) return;
    auto const& val = parsed.unwrap();

    if (val.isObject()) {
        g_macro.savedStartPercent = static_cast<float>(val["startPercent"].asDouble().unwrapOr(0.0));
        g_macro.savedMaxPercent = static_cast<float>(val["maxPercent"].asDouble().unwrapOr(0.0));
        if (val.contains("actions") && val["actions"].isArray()) {
            for (auto const& item : val["actions"]) {
                MacroAction act;
                act.tick = item["t"].asInt().unwrapOr(0);
                act.down = item["d"].asBool().unwrapOr(false);
                act.button = item["b"].asInt().unwrapOr(1);
                g_macro.actions.push_back(act);
            }
        }
    }
    g_macro.statusMsg = fmt::format("Cargada ({} eventos)", g_macro.actions.size());
}

float getCurrentLevelPercent() {
    auto* pl = PlayLayer::get();
    if (!pl || !pl->m_player1 || pl->m_levelLength <= 0.f) return 0.0f;
    float pct = (pl->m_player1->getPositionX() / pl->m_levelLength) * 100.0f;
    return std::clamp(pct, 0.0f, 100.0f);
}

void finalizeRecordingRange() {
    if (g_macro.maxPercent > g_macro.savedMaxPercent) {
        g_macro.savedStartPercent = g_macro.startPercent;
        g_macro.savedMaxPercent = g_macro.maxPercent;
    }
    saveMacroToDisk(g_macro.loadedLevelID);
}

class MacroPanel : public CCLayer {
protected:
    CCNode* m_card = nullptr;

public:
    static MacroPanel* create() {
        auto* ret = new MacroPanel();
        if (ret && ret->init()) {
            ret->autorelease();
            return ret;
        }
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

    CCMenuItemSpriteExtra* makePill(
        std::string const& txt,
        CCSize sz,
        ccColor3B fill,
        ccColor3B stroke,
        SEL_MenuHandler cb
    ) {
        auto* node = CCNode::create();
        node->setContentSize(sz);

        auto* bg = CCLayerColor::create({fill.r, fill.g, fill.b, 240}, sz.width, sz.height);
        node->addChild(bg);

        auto* border = CCDrawNode::create();
        CCPoint pts[4] = {{0, 0}, {sz.width, 0}, {sz.width, sz.height}, {0, sz.height}};
        border->drawPolygon(pts, 4, {0, 0, 0, 0}, 1.1f, ccc4FFromccc3B(stroke));
        node->addChild(border, 2);

        auto* lbl = CCLabelBMFont::create(txt.c_str(), "bigFont.fnt");
        lbl->setScale(0.23f);
        lbl->setPosition({sz.width / 2.f, sz.height / 2.f});
        lbl->setColor({244, 242, 255});
        node->addChild(lbl, 3);

        auto* btn = CCMenuItemSpriteExtra::create(node, this, cb);
        btn->m_scaleMultiplier = 1.03f;
        return btn;
    }

    void rebuild() {
        this->removeAllChildren();
        auto win = CCDirector::get()->getWinSize();
        float w = 304.f;
        float h = 264.f;

        m_card = CCNode::create();
        m_card->setContentSize({w, h});
        m_card->setAnchorPoint({0.5f, 0.5f});
        m_card->setPosition({win.width / 2.f, win.height / 2.f});
        this->addChild(m_card, 1);

        ccColor3B accent = {168, 120, 255};
        ccColor3B stroke = {90, 74, 130};

        auto* bg = CCLayerColor::create({14, 14, 20, 244}, w, h);
        m_card->addChild(bg);

        auto* frame = CCDrawNode::create();
        CCPoint box[4] = {{0, 0}, {w, 0}, {w, h}, {0, h}};
        frame->drawPolygon(box, 4, {0, 0, 0, 0}, 1.2f, ccc4FFromccc3B(stroke));
        m_card->addChild(frame, 2);

        auto* title = CCLabelBMFont::create("AETHER MACRO  [I]", "bigFont.fnt");
        title->setScale(0.26f);
        title->setAnchorPoint({0.f, 0.5f});
        title->setPosition({14.f, h - 18.f});
        title->setColor(accent);
        m_card->addChild(title, 3);

        auto* menu = CCMenu::create();
        menu->setPosition({0.f, 0.f});
        m_card->addChild(menu, 4);

        auto* closeBtn = makePill("X", {26.f, 18.f}, {52, 20, 28}, {235, 87, 108}, menu_selector(MacroPanel::onClose));
        closeBtn->setPosition({w - 24.f, h - 18.f});
        menu->addChild(closeBtn);

        // Fila 1: PLAY / PAUSE + GUARDAR
        std::string recLabel = !g_macro.recActive
            ? "PLAY REC"
            : (g_macro.recPaused ? "RESUME (PLAY)" : "PAUSE REC");
        ccColor3B recFill = g_macro.recActive && !g_macro.recPaused ? ccColor3B{64, 24, 34} : ccColor3B{28, 24, 42};
        ccColor3B recStroke = g_macro.recActive && !g_macro.recPaused ? ccColor3B{235, 87, 108} : accent;

        auto* playPauseBtn = makePill(recLabel, {178.f, 22.f}, recFill, recStroke, menu_selector(MacroPanel::onPlayPauseRec));
        playPauseBtn->setPosition({104.f, h - 48.f});
        menu->addChild(playPauseBtn);

        auto* saveBtn = makePill("GUARDAR", {86.f, 22.f}, {22, 34, 30}, {72, 214, 138}, menu_selector(MacroPanel::onSaveMacro));
        saveBtn->setPosition({w - 57.f, h - 48.f});
        menu->addChild(saveBtn);

        // Fila 2: SHIFT HOLD/AUTO + CLICKS
        auto* shiftBtn = makePill(
            g_macro.cfg.holdMode ? "SHIFT: HOLD" : "SHIFT: AUTO",
            {134.f, 21.f},
            {22, 22, 34},
            g_macro.cfg.holdMode ? stroke : accent,
            menu_selector(MacroPanel::onToggleShiftMode)
        );
        shiftBtn->setPosition({82.f, h - 76.f});
        menu->addChild(shiftBtn);

        auto* soundBtn = makePill(
            g_macro.cfg.clickSounds ? "CLICKS: ON" : "CLICKS: OFF",
            {134.f, 21.f},
            {22, 22, 34},
            g_macro.cfg.clickSounds ? ccColor3B{72, 214, 138} : stroke,
            menu_selector(MacroPanel::onToggleSound)
        );
        soundBtn->setPosition({w - 82.f, h - 76.f});
        menu->addChild(soundBtn);

        // Fila 3: Volumen
        float y1 = h - 108.f;
        auto* volLbl = CCLabelBMFont::create(fmt::format("VOL  {:.0f}%", g_macro.cfg.clickVolume * 100.f).c_str(), "bigFont.fnt");
        volLbl->setScale(0.23f);
        volLbl->setAnchorPoint({0.f, 0.5f});
        volLbl->setPosition({14.f, y1});
        m_card->addChild(volLbl, 3);

        auto* vDown = makePill("-", {36.f, 18.f}, {22, 22, 34}, stroke, menu_selector(MacroPanel::onVolDown));
        vDown->setPosition({w - 68.f, y1});
        menu->addChild(vDown);
        auto* vUp = makePill("+", {36.f, 18.f}, {22, 22, 34}, stroke, menu_selector(MacroPanel::onVolUp));
        vUp->setPosition({w - 28.f, y1});
        menu->addChild(vUp);

        // Fila 4: Pitch base
        float y2 = h - 132.f;
        auto* pLbl = CCLabelBMFont::create(fmt::format("PITCH  {:.2f}x", g_macro.cfg.pitchBase).c_str(), "bigFont.fnt");
        pLbl->setScale(0.23f);
        pLbl->setAnchorPoint({0.f, 0.5f});
        pLbl->setPosition({14.f, y2});
        m_card->addChild(pLbl, 3);

        auto* pDown = makePill("-", {36.f, 18.f}, {22, 22, 34}, stroke, menu_selector(MacroPanel::onPitchDown));
        pDown->setPosition({w - 68.f, y2});
        menu->addChild(pDown);
        auto* pUp = makePill("+", {36.f, 18.f}, {22, 22, 34}, stroke, menu_selector(MacroPanel::onPitchUp));
        pUp->setPosition({w - 28.f, y2});
        menu->addChild(pUp);

        // Fila 5: Variacion
        float y3 = h - 156.f;
        auto* varLbl = CCLabelBMFont::create(fmt::format("VAR  +/-{:.2f}", g_macro.cfg.pitchVar).c_str(), "bigFont.fnt");
        varLbl->setScale(0.23f);
        varLbl->setAnchorPoint({0.f, 0.5f});
        varLbl->setPosition({14.f, y3});
        m_card->addChild(varLbl, 3);

        auto* vrDown = makePill("-", {36.f, 18.f}, {22, 22, 34}, stroke, menu_selector(MacroPanel::onVarDown));
        vrDown->setPosition({w - 68.f, y3});
        menu->addChild(vrDown);
        auto* vrUp = makePill("+", {36.f, 18.f}, {22, 22, 34}, stroke, menu_selector(MacroPanel::onVarUp));
        vrUp->setPosition({w - 28.f, y3});
        menu->addChild(vrUp);

        // Fila 6: Test + Carpeta
        auto* testBtn = makePill("TEST AUDIO", {134.f, 20.f}, {22, 22, 34}, accent, menu_selector(MacroPanel::onTestAudio));
        testBtn->setPosition({82.f, h - 186.f});
        menu->addChild(testBtn);

        auto* openBtn = makePill("CARPETA", {134.f, 20.f}, {22, 22, 34}, {96, 196, 240}, menu_selector(MacroPanel::onOpenFolder));
        openBtn->setPosition({w - 82.f, h - 186.f});
        menu->addChild(openBtn);

        // Fila 7: Recargar audios + Borrar macro
        auto* reloadBtn = makePill("RECARGAR", {134.f, 19.f}, {22, 22, 34}, stroke, menu_selector(MacroPanel::onReloadSounds));
        reloadBtn->setPosition({82.f, h - 211.f});
        menu->addChild(reloadBtn);

        auto* clearBtn = makePill("BORRAR", {134.f, 19.f}, {44, 18, 24}, {235, 87, 108}, menu_selector(MacroPanel::onClearMacro));
        clearBtn->setPosition({w - 82.f, h - 211.f});
        menu->addChild(clearBtn);

        float showStart = g_macro.recActive ? g_macro.startPercent : g_macro.savedStartPercent;
        float showMax = g_macro.recActive ? std::max(g_macro.maxPercent, getCurrentLevelPercent()) : g_macro.savedMaxPercent;

        std::string rangeTxt = fmt::format(
            "RANGO: {:.0f}% -> {:.0f}% | CLICKS: {} | AUDIOS: {}",
            showStart,
            showMax,
            g_macro.actions.size() / 2,
            g_macro.downSounds.size()
        );
        auto* rangeLbl = CCLabelBMFont::create(rangeTxt.c_str(), "chatFont.fnt");
        rangeLbl->setScale(0.36f);
        rangeLbl->setPosition({w / 2.f, 28.f});
        rangeLbl->setColor({210, 208, 232});
        m_card->addChild(rangeLbl, 3);

        auto* stLbl = CCLabelBMFont::create(g_macro.statusMsg.c_str(), "chatFont.fnt");
        stLbl->setScale(0.34f);
        stLbl->setPosition({w / 2.f, 13.f});
        stLbl->setColor({150, 220, 175});
        m_card->addChild(stLbl, 3);
    }

    void onClose(CCObject*) {
        g_macro.cfg.panelOpen = false;
        this->setVisible(false);
    }

    void onPlayPauseRec(CCObject*) {
        float pct = getCurrentLevelPercent();
        if (!g_macro.recActive) {
            g_macro.recActive = true;
            g_macro.recPaused = false;
            g_macro.replaying = false;
            g_macro.actions.clear();
            g_macro.checkpoints.clear();
            g_macro.currentTick = 0;
            g_macro.startPercent = pct;
            g_macro.maxPercent = pct;
            g_macro.statusMsg = "Grabando...";
        } else {
            g_macro.recPaused = !g_macro.recPaused;
            if (g_macro.recPaused) {
                finalizeRecordingRange();
                g_macro.statusMsg = "Grabacion en pausa";
            } else {
                g_macro.statusMsg = "Grabando...";
            }
        }
        rebuild();
    }

    void onSaveMacro(CCObject*) {
        finalizeRecordingRange();
        g_macro.recActive = false;
        g_macro.recPaused = false;
        rebuild();
    }

    void onToggleShiftMode(CCObject*) {
        g_macro.cfg.holdMode = !g_macro.cfg.holdMode;
        g_macro.replaying = false;
        saveConfig();
        rebuild();
    }

    void onToggleSound(CCObject*) {
        g_macro.cfg.clickSounds = !g_macro.cfg.clickSounds;
        scanCustomClickSounds();
        saveConfig();
        rebuild();
    }

    void onVolDown(CCObject*) { g_macro.cfg.clickVolume = std::clamp(g_macro.cfg.clickVolume - 0.10f, 0.0f, 1.5f); saveConfig(); rebuild(); }
    void onVolUp(CCObject*) { g_macro.cfg.clickVolume = std::clamp(g_macro.cfg.clickVolume + 0.10f, 0.0f, 1.5f); saveConfig(); rebuild(); }
    void onPitchDown(CCObject*) { g_macro.cfg.pitchBase = std::clamp(g_macro.cfg.pitchBase - 0.05f, 0.70f, 1.40f); saveConfig(); rebuild(); }
    void onPitchUp(CCObject*) { g_macro.cfg.pitchBase = std::clamp(g_macro.cfg.pitchBase + 0.05f, 0.70f, 1.40f); saveConfig(); rebuild(); }
    void onVarDown(CCObject*) { g_macro.cfg.pitchVar = std::clamp(g_macro.cfg.pitchVar - 0.01f, 0.00f, 0.20f); saveConfig(); rebuild(); }
    void onVarUp(CCObject*) { g_macro.cfg.pitchVar = std::clamp(g_macro.cfg.pitchVar + 0.01f, 0.00f, 0.20f); saveConfig(); rebuild(); }

    void onTestAudio(CCObject*) {
        scanCustomClickSounds();
        playRandomClick(true);
        g_macro.statusMsg = fmt::format("Test: {} audios", g_macro.downSounds.size());
        rebuild();
    }

    void onReloadSounds(CCObject*) {
        scanCustomClickSounds();
        g_macro.statusMsg = fmt::format("Recargados: {} audios", g_macro.downSounds.size());
        rebuild();
    }

    void onClearMacro(CCObject*) {
        g_macro.actions.clear();
        g_macro.checkpoints.clear();
        g_macro.savedStartPercent = 0.0f;
        g_macro.savedMaxPercent = 0.0f;
        g_macro.replayIndex = 0;
        saveMacroToDisk(g_macro.loadedLevelID);
        g_macro.statusMsg = "Macro borrada";
        rebuild();
    }

    void onOpenFolder(CCObject*) {
        auto dir = getClicksDir();
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        auto strPath = dir.string();
        geode::utils::file::openFolder(strPath);
    }
};

MacroPanel* ensurePanelOnRunningScene() {
    auto* scene = CCDirector::get()->getRunningScene();
    if (!scene) return nullptr;
    if (auto* existing = typeinfo_cast<MacroPanel*>(scene->getChildByID("macro-panel"_spr))) {
        return existing;
    }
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
        bool iDown = (GetAsyncKeyState('I') & 0x8000) != 0;
        if (iDown && !g_macro.prevIDown) {
            g_macro.cfg.panelOpen = !g_macro.cfg.panelOpen;
            if (auto* panel = ensurePanelOnRunningScene()) {
                panel->setVisible(g_macro.cfg.panelOpen);
                if (g_macro.cfg.panelOpen) {
                    scanCustomClickSounds();
                    panel->rebuild();
                }
            }
        }
        g_macro.prevIDown = iDown;

        bool shiftDown = (GetAsyncKeyState(VK_LSHIFT) & 0x8000) != 0;
        bool canReplay = !g_macro.recActive || g_macro.recPaused;
        if (g_macro.cfg.holdMode) {
            g_macro.replaying = canReplay && shiftDown;
        } else if (shiftDown && !g_macro.prevShiftDown && canReplay) {
            g_macro.replaying = !g_macro.replaying;
        }
        g_macro.prevShiftDown = shiftDown;
#endif
    }
};

MacroHotkeyWatcher* g_watcher = nullptr;

} // namespace

class $modify(MacroGameHook, GJBaseGameLayer) {
    void handleButton(bool down, int button, bool isPlayer1) {
        if (g_macro.recActive && !g_macro.recPaused && !g_macro.isInjecting && isPlayer1 && button == 1) {
            g_macro.actions.push_back({g_macro.currentTick, down, button});
        }
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        if (g_macro.recActive && !g_macro.recPaused) {
            float pct = getCurrentLevelPercent();
            if (pct > g_macro.maxPercent) g_macro.maxPercent = pct;
        }

        if (g_macro.replaying && (!g_macro.recActive || g_macro.recPaused) && !g_macro.actions.empty()) {
            while (g_macro.replayIndex < g_macro.actions.size() &&
                   g_macro.actions[g_macro.replayIndex].tick <= g_macro.currentTick) {
                auto const& act = g_macro.actions[g_macro.replayIndex++];
                g_macro.isInjecting = true;
                this->handleButton(act.down, act.button, true);
                g_macro.isInjecting = false;
                playRandomClick(act.down);
            }
        }

        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
        g_macro.currentTick++;
    }
};

class $modify(MacroPlayHook, PlayLayer) {
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        if (!PlayLayer::init(level, dontCreateObjects)) return false;
        scanCustomClickSounds();
        loadMacroFromDisk(level ? level->m_levelID : 0);
        g_macro.currentTick = 0;
        g_macro.replayIndex = 0;
        g_macro.replaying = false;
        return true;
    }

    void storeCheckpoint(CheckpointObject* cp) {
        PlayLayer::storeCheckpoint(cp);
        if (g_macro.recActive && !g_macro.recPaused && m_isPracticeMode) {
            g_macro.checkpoints.push_back({g_macro.currentTick, g_macro.actions.size()});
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
        if (g_macro.recActive && !g_macro.recPaused && m_isPracticeMode && !g_macro.checkpoints.empty()) {
            auto const& lastCp = g_macro.checkpoints.back();
            g_macro.currentTick = lastCp.tick;
            if (lastCp.actionCount <= g_macro.actions.size()) {
                g_macro.actions.resize(lastCp.actionCount);
            }
        } else {
            if (g_macro.recActive && !g_macro.recPaused) {
                finalizeRecordingRange();
            }
            g_macro.currentTick = 0;
            g_macro.replayIndex = 0;
            if (g_macro.recActive) {
                g_macro.actions.clear();
                g_macro.checkpoints.clear();
                float pct = getCurrentLevelPercent();
                g_macro.startPercent = pct;
                g_macro.maxPercent = pct;
            }
        }
        PlayLayer::resetLevel();
    }
};

class $modify(MacroDirectorHook, CCDirector) {
    void willSwitchToScene(CCScene* scene) {
        CCDirector::willSwitchToScene(scene);
        if (!scene) return;
        Loader::get()->queueInMainThread([scene = Ref(scene)]() {
            if (CCDirector::get()->getRunningScene() != scene) return;
            ensurePanelOnRunningScene();
        });
    }
};

$on_mod(Loaded) {
    loadConfig();
    scanCustomClickSounds();
    g_watcher = new MacroHotkeyWatcher();
    CCDirector::get()->getScheduler()->scheduleSelector(
        schedule_selector(MacroHotkeyWatcher::onTick),
        g_watcher,
        0.0f,
        false
    );
}
