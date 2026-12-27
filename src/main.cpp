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
    bool holdMode = true;        // true = HOLD Shift, false = TOGGLE Shift
    bool clickSounds = true;     // Sonido personalizado sincronizado
    float clickVolume = 0.65f;   // 0.0f a 1.5f
    float pitchBase = 1.00f;     // 0.70f a 1.40f
    float pitchVar = 0.05f;      // 0.00f a 0.20f
    bool panelOpen = false;
};

struct MacroState {
    MacroConfig cfg;
    bool recording = false;
    bool replaying = false;
    bool shiftHeld = false;
    bool prevShiftDown = false;
    bool prevIDown = false;
    bool isInjecting = false;
    int currentTick = 0;
    size_t replayIndex = 0;
    int loadedLevelID = -1;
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
    return base / fmt::format("macro_{}.json", levelID);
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

    // Si solo agregaste audios normales (sin separar up/down), reutilizalos para que no se quede mudo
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
    if (levelID <= 0) return;
    matjson::Value arr = matjson::Value::array();
    for (auto const& a : g_macro.actions) {
        matjson::Value obj;
        obj["t"] = a.tick;
        obj["d"] = a.down;
        obj["b"] = a.button;
        arr.push(obj);
    }
    std::ofstream out(getMacroPath(levelID), std::ios::binary | std::ios::trunc);
    if (out.is_open()) {
        out << arr.dump();
    }
}

void loadMacroFromDisk(int levelID) {
    g_macro.actions.clear();
    g_macro.checkpoints.clear();
    g_macro.loadedLevelID = levelID;
    if (levelID <= 0) return;

    auto path = getMacroPath(levelID);
    if (!std::filesystem::exists(path)) return;

    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return;
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    auto parsed = matjson::parse(content);
    if (!parsed || !parsed.unwrap().isArray()) return;

    for (auto const& item : parsed.unwrap()) {
        MacroAction act;
        act.tick = item["t"].asInt().unwrapOr(0);
        act.down = item["d"].asBool().unwrapOr(false);
        act.button = item["b"].asInt().unwrapOr(1);
        g_macro.actions.push_back(act);
    }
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
        this->scheduleUpdate(); // Permite leer la tecla I y Left Shift incluso en PAUSA
        this->rebuild();
        return true;
    }

    void update(float) override {
#ifdef GEODE_IS_WINDOWS
        bool iDown = (GetAsyncKeyState('I') & 0x8000) != 0;
        if (iDown && !g_macro.prevIDown) {
            g_macro.cfg.panelOpen = !g_macro.cfg.panelOpen;
            this->setVisible(g_macro.cfg.panelOpen);
            if (g_macro.cfg.panelOpen) {
                scanCustomClickSounds();
                this->rebuild();
            }
        }
        g_macro.prevIDown = iDown;

        bool shiftDown = (GetAsyncKeyState(VK_LSHIFT) & 0x8000) != 0;
        g_macro.shiftHeld = shiftDown;
        if (g_macro.cfg.holdMode) {
            if (!g_macro.recording) g_macro.replaying = shiftDown;
        } else if (shiftDown && !g_macro.prevShiftDown && !g_macro.recording) {
            g_macro.replaying = !g_macro.replaying;
        }
        g_macro.prevShiftDown = shiftDown;
#endif
    }

    CCMenuItemSpriteExtra* makeBtn(
        std::string const& txt,
        CCSize sz,
        ccColor3B bgCol,
        ccColor3B borderCol,
        SEL_MenuHandler cb
    ) {
        auto* node = CCNode::create();
        node->setContentSize(sz);
        auto* bg = CCLayerColor::create({bgCol.r, bgCol.g, bgCol.b, 235}, sz.width, sz.height);
        node->addChild(bg);
        auto* border = CCDrawNode::create();
        CCPoint pts[4] = {{0, 0}, {sz.width, 0}, {sz.width, sz.height}, {0, sz.height}};
        border->drawPolygon(pts, 4, {0, 0, 0, 0}, 1.2f, ccc4FFromccc3B(borderCol));
        node->addChild(border, 2);
        auto* lbl = CCLabelBMFont::create(txt.c_str(), "bigFont.fnt");
        lbl->setScale(0.25f);
        lbl->setPosition({sz.width / 2.f, sz.height / 2.f});
        node->addChild(lbl, 3);
        auto* btn = CCMenuItemSpriteExtra::create(node, this, cb);
        btn->m_scaleMultiplier = 1.04f;
        return btn;
    }

    void rebuild() {
        this->removeAllChildren();
        auto win = CCDirector::get()->getWinSize();
        float w = 300.f;
        float h = 264.f;

        m_card = CCNode::create();
        m_card->setContentSize({w, h});
        m_card->setAnchorPoint({0.5f, 0.5f});
        m_card->setPosition({win.width / 2.f, win.height / 2.f});
        this->addChild(m_card, 1);

        ccColor3B accent = {157, 78, 221};
        auto* bg = CCLayerColor::create({12, 10, 20, 244}, w, h);
        m_card->addChild(bg);

        auto* frame = CCDrawNode::create();
        CCPoint box[4] = {{0, 0}, {w, 0}, {w, h}, {0, h}};
        frame->drawPolygon(box, 4, {0, 0, 0, 0}, 1.5f, ccc4FFromccc3B(accent));
        m_card->addChild(frame, 2);

        auto* title = CCLabelBMFont::create("MACRO STUDIO [I]", "bigFont.fnt");
        title->setScale(0.30f);
        title->setPosition({w / 2.f, h - 18.f});
        title->setColor(accent);
        m_card->addChild(title, 3);

        auto* menu = CCMenu::create();
        menu->setPosition({0.f, 0.f});
        m_card->addChild(menu, 4);

        auto* recBtn = makeBtn(
            g_macro.recording ? "GRABANDO (PRACTICA): ON" : "GRABAR (PRACTICA)",
            {264.f, 20.f},
            g_macro.recording ? ccColor3B{72, 20, 30} : ccColor3B{26, 20, 42},
            g_macro.recording ? ccColor3B{235, 64, 82} : accent,
            menu_selector(MacroPanel::onToggleRec)
        );
        recBtn->setPosition({w / 2.f, h - 44.f});
        menu->addChild(recBtn);

        auto* modeBtn = makeBtn(
            g_macro.cfg.holdMode ? "SHIFT: HOLD" : "SHIFT: TOGGLE",
            {128.f, 20.f},
            {26, 20, 42},
            accent,
            menu_selector(MacroPanel::onToggleMode)
        );
        modeBtn->setPosition({82.f, h - 70.f});
        menu->addChild(modeBtn);

        auto* sndBtn = makeBtn(
            g_macro.cfg.clickSounds ? "SONIDO: ON" : "SONIDO: OFF",
            {128.f, 20.f},
            {26, 20, 42},
            g_macro.cfg.clickSounds ? ccColor3B{46, 213, 115} : ccColor3B{100, 100, 120},
            menu_selector(MacroPanel::onToggleSounds)
        );
        sndBtn->setPosition({w - 82.f, h - 70.f});
        menu->addChild(sndBtn);

        float yVol = h - 102.f;
        auto* volLbl = CCLabelBMFont::create(
            fmt::format("VOLUMEN: {:.0f}%", g_macro.cfg.clickVolume * 100.f).c_str(),
            "bigFont.fnt"
        );
        volLbl->setScale(0.25f);
        volLbl->setAnchorPoint({0.f, 0.5f});
        volLbl->setPosition({18.f, yVol});
        m_card->addChild(volLbl, 3);

        auto* volDown = makeBtn("-10%", {42.f, 18.f}, {24, 20, 36}, accent, menu_selector(MacroPanel::onVolDown));
        volDown->setPosition({w - 88.f, yVol});
        menu->addChild(volDown);

        auto* volUp = makeBtn("+10%", {42.f, 18.f}, {24, 20, 36}, accent, menu_selector(MacroPanel::onVolUp));
        volUp->setPosition({w - 40.f, yVol});
        menu->addChild(volUp);

        float yPitch = h - 128.f;
        auto* pitchLbl = CCLabelBMFont::create(
            fmt::format("PITCH BASE: {:.2f}x", g_macro.cfg.pitchBase).c_str(),
            "bigFont.fnt"
        );
        pitchLbl->setScale(0.25f);
        pitchLbl->setAnchorPoint({0.f, 0.5f});
        pitchLbl->setPosition({18.f, yPitch});
        m_card->addChild(pitchLbl, 3);

        auto* pDown = makeBtn("-0.05", {42.f, 18.f}, {24, 20, 36}, accent, menu_selector(MacroPanel::onPitchDown));
        pDown->setPosition({w - 88.f, yPitch});
        menu->addChild(pDown);

        auto* pUp = makeBtn("+0.05", {42.f, 18.f}, {24, 20, 36}, accent, menu_selector(MacroPanel::onPitchUp));
        pUp->setPosition({w - 40.f, yPitch});
        menu->addChild(pUp);

        float yVar = h - 154.f;
        auto* varLbl = CCLabelBMFont::create(
            fmt::format("VARIACION: +/-{:.2f}", g_macro.cfg.pitchVar).c_str(),
            "bigFont.fnt"
        );
        varLbl->setScale(0.25f);
        varLbl->setAnchorPoint({0.f, 0.5f});
        varLbl->setPosition({18.f, yVar});
        m_card->addChild(varLbl, 3);

        auto* vDown = makeBtn("-0.01", {42.f, 18.f}, {24, 20, 36}, accent, menu_selector(MacroPanel::onVarDown));
        vDown->setPosition({w - 88.f, yVar});
        menu->addChild(vDown);

        auto* vUp = makeBtn("+0.01", {42.f, 18.f}, {24, 20, 36}, accent, menu_selector(MacroPanel::onVarUp));
        vUp->setPosition({w - 40.f, yVar});
        menu->addChild(vUp);

        auto* testBtn = makeBtn("PROBAR CLICK", {128.f, 20.f}, {32, 22, 54}, accent, menu_selector(MacroPanel::onTestClick));
        testBtn->setPosition({82.f, h - 186.f});
        menu->addChild(testBtn);

        auto* openBtn = makeBtn("CARPETA CLICKS", {128.f, 20.f}, {26, 36, 48}, {76, 201, 240}, menu_selector(MacroPanel::onOpenFolder));
        openBtn->setPosition({w - 82.f, h - 186.f});
        menu->addChild(openBtn);

        std::string info = fmt::format(
            "Eventos: {} | Checkpoints: {} | Audios: {}",
            g_macro.actions.size(),
            g_macro.checkpoints.size(),
            g_macro.downSounds.size()
        );
        auto* infoLbl = CCLabelBMFont::create(info.c_str(), "chatFont.fnt");
        infoLbl->setScale(0.40f);
        infoLbl->setPosition({w / 2.f, h - 218.f});
        m_card->addChild(infoLbl, 3);

        auto* pathLbl = CCLabelBMFont::create("Acepta .ogg, .wav y .mp3 en clicks/", "chatFont.fnt");
        pathLbl->setScale(0.36f);
        pathLbl->setPosition({w / 2.f, h - 238.f});
        pathLbl->setColor({195, 190, 215});
        m_card->addChild(pathLbl, 3);
    }

    void onToggleRec(CCObject*) {
        g_macro.recording = !g_macro.recording;
        if (g_macro.recording) {
            g_macro.replaying = false;
            g_macro.actions.clear();
            g_macro.checkpoints.clear();
            g_macro.currentTick = 0;
        } else if (g_macro.loadedLevelID > 0) {
            saveMacroToDisk(g_macro.loadedLevelID);
        }
        rebuild();
    }

    void onToggleMode(CCObject*) {
        g_macro.cfg.holdMode = !g_macro.cfg.holdMode;
        saveConfig();
        rebuild();
    }

    void onToggleSounds(CCObject*) {
        g_macro.cfg.clickSounds = !g_macro.cfg.clickSounds;
        scanCustomClickSounds();
        saveConfig();
        rebuild();
    }

    void onVolDown(CCObject*) {
        g_macro.cfg.clickVolume = std::clamp(g_macro.cfg.clickVolume - 0.10f, 0.0f, 1.5f);
        saveConfig();
        rebuild();
    }

    void onVolUp(CCObject*) {
        g_macro.cfg.clickVolume = std::clamp(g_macro.cfg.clickVolume + 0.10f, 0.0f, 1.5f);
        saveConfig();
        rebuild();
    }

    void onPitchDown(CCObject*) {
        g_macro.cfg.pitchBase = std::clamp(g_macro.cfg.pitchBase - 0.05f, 0.70f, 1.40f);
        saveConfig();
        rebuild();
    }

    void onPitchUp(CCObject*) {
        g_macro.cfg.pitchBase = std::clamp(g_macro.cfg.pitchBase + 0.05f, 0.70f, 1.40f);
        saveConfig();
        rebuild();
    }

    void onVarDown(CCObject*) {
        g_macro.cfg.pitchVar = std::clamp(g_macro.cfg.pitchVar - 0.01f, 0.00f, 0.20f);
        saveConfig();
        rebuild();
    }

    void onVarUp(CCObject*) {
        g_macro.cfg.pitchVar = std::clamp(g_macro.cfg.pitchVar + 0.01f, 0.00f, 0.20f);
        saveConfig();
        rebuild();
    }

    void onTestClick(CCObject*) {
        scanCustomClickSounds();
        playRandomClick(true);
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

} // namespace

class $modify(MacroGameHook, GJBaseGameLayer) {
    void handleButton(bool down, int button, bool isPlayer1) {
        if (g_macro.recording && !g_macro.isInjecting && isPlayer1 && button == 1) {
            g_macro.actions.push_back({g_macro.currentTick, down, button});
        }
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        if (g_macro.replaying && !g_macro.recording && !g_macro.actions.empty()) {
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
        if (level) loadMacroFromDisk(level->m_levelID);
        g_macro.currentTick = 0;
        g_macro.replayIndex = 0;
        return true;
    }

    void storeCheckpoint(CheckpointObject* cp) {
        PlayLayer::storeCheckpoint(cp);
        if (g_macro.recording && m_isPracticeMode) {
            g_macro.checkpoints.push_back({g_macro.currentTick, g_macro.actions.size()});
        }
    }

    void removeCheckpoint(bool first) {
        PlayLayer::removeCheckpoint(first);
        if (g_macro.recording && !g_macro.checkpoints.empty()) {
            if (first) g_macro.checkpoints.erase(g_macro.checkpoints.begin());
            else g_macro.checkpoints.pop_back();
        }
    }

    void resetLevel() {
        if (g_macro.recording && m_isPracticeMode && !g_macro.checkpoints.empty()) {
            // Descarta todos los clics del intento fallido desde el ultimo checkpoint
            auto const& lastCp = g_macro.checkpoints.back();
            g_macro.currentTick = lastCp.tick;
            if (lastCp.actionCount <= g_macro.actions.size()) {
                g_macro.actions.resize(lastCp.actionCount);
            }
        } else {
            g_macro.currentTick = 0;
            g_macro.replayIndex = 0;
            if (g_macro.recording) {
                g_macro.actions.clear();
                g_macro.checkpoints.clear();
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
            if (!scene->getChildByID("macro-panel"_spr)) {
                auto* panel = MacroPanel::create();
                panel->setID("macro-panel"_spr);
                panel->setVisible(g_macro.cfg.panelOpen);
                scene->addChild(panel, 9000);
            }
        });
    }
};

$on_mod(Loaded) {
    loadConfig();
    scanCustomClickSounds();
}
