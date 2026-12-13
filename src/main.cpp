#include <Geode/Geode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/EditorPauseLayer.hpp>
#include <sstream>

using namespace geode::prelude;

enum class Mode { Off, Record, Bot, Correct };
static const char* NAMES[] = { "Off", "Record", "Bot", "Correct" };

struct Input {
    int tick, button;
    bool down, p1;
    bool done = false;
    bool claimed = false;
};

static Mode s_mode = Mode::Off;
static std::vector<Input> s_macro, s_live, s_delayed;
static bool s_injecting = false;
static bool s_assisted = false; // blocks progress saving

static auto macroPath(GJGameLevel* level) {
    auto name = fmt::format("{}-{}.macro", level->m_levelID.value(), std::string(level->m_levelName));
    for (auto& c : name) if (std::string_view("\\/:*?\"<>|").find(c) != std::string_view::npos) c = '_';
    return Mod::get()->getSaveDir() / name;
}

static void saveMacro(GJGameLevel* level) {
    std::ostringstream out;
    for (auto& e : s_macro) out << e.tick << ' ' << e.button << ' ' << e.down << ' ' << e.p1 << '\n';
    if (!geode::utils::file::writeString(macroPath(level), out.str()))
        log::warn("Could not save macro");
}

static void loadMacro(GJGameLevel* level) {
    s_macro.clear();
    auto result = geode::utils::file::readString(macroPath(level));
    if (!result) return;
    std::istringstream in(result.unwrap());
    Input e{};
    while (in >> e.tick >> e.button >> e.down >> e.p1) s_macro.push_back(e);
}

static void syncTo(int now) {
    s_live.clear();
    s_delayed.clear();
    if (s_mode == Mode::Record)
        std::erase_if(s_macro, [now](Input const& e) { return e.tick >= now; });
    for (auto& e : s_macro) e.done = e.claimed = e.tick < now;
}

class $modify(AssistGame, GJBaseGameLayer) {
    void send(Input const& e) {
        s_injecting = true;
        this->handleButton(e.down, e.button, e.p1);
        s_injecting = false;
    }

    void handleButton(bool down, int button, bool p1) {
        bool inLevel = static_cast<GJBaseGameLayer*>(PlayLayer::get()) == this;
        if (s_injecting || !inLevel || s_mode == Mode::Off)
            return GJBaseGameLayer::handleButton(down, button, p1);
        if (s_mode == Mode::Bot) return;
        s_live.push_back({ 0, button, down, p1 });
    }

    void correct(Input in, int now) {
        int window = static_cast<int>(Mod::get()->getSettingValue<int64_t>("window"));
        Input* best = nullptr;
        for (auto& e : s_macro) {
            if (e.claimed || e.button != in.button || e.down != in.down || e.p1 != in.p1) continue;
            int gap = std::abs(e.tick - now);
            if (gap <= window && (!best || gap < std::abs(best->tick - now))) best = &e;
        }
        if (best) {
            best->claimed = true;
            if (best->done) return;
            if (best->tick > now) return;
            best->done = true;
            return send(in);
        }
        if (!in.down) {
            for (auto& e : s_macro) {
                if (e.claimed && !e.done && e.down && e.button == in.button && e.p1 == in.p1) {
                    in.tick = e.tick + 1;
                    s_delayed.push_back(in);
                    return;
                }
            }
        }
        send(in);
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        if (static_cast<GJBaseGameLayer*>(PlayLayer::get()) == this && !isHalfTick && s_mode != Mode::Off) {
            int now = m_gameState.m_currentProgress;
            auto live = std::exchange(s_live, {});
            if (s_mode == Mode::Record) {
                for (auto& in : live) {
                    in.tick = now;
                    s_macro.push_back(in);
                    send(in);
                }
            } else {
                s_assisted = true;
                if (s_mode == Mode::Correct)
                    for (auto& in : live) correct(in, now);
                bool coverLate = Mod::get()->getSettingValue<bool>("cover-late");
                for (auto& e : s_macro) {
                    if (e.done || e.tick > now) continue;
                    if (s_mode == Mode::Bot || e.claimed || coverLate) {
                        e.done = true;
                        send(e);
                    }
                }
                std::erase_if(s_delayed, [&](Input const& e) {
                    if (e.tick > now) return false;
                    send(e);
                    return true;
                });
            }
        }
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
    }
};

class $modify(AssistPlay, PlayLayer) {
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        s_mode = Mode::Off;
        s_assisted = false;
        s_live.clear();
        s_delayed.clear();
        loadMacro(level);
        return PlayLayer::init(level, dontCreateObjects);
    }

    void resetLevel() {
        PlayLayer::resetLevel();
        if (s_mode == Mode::Off || s_mode == Mode::Record) s_assisted = false;
        syncTo(m_gameState.m_currentProgress);
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        bool old = m_isTestMode;
        if (s_assisted) m_isTestMode = true;
        PlayLayer::destroyPlayer(player, object);
        m_isTestMode = old;
    }

    void levelComplete() {
        if (s_mode == Mode::Record) saveMacro(m_level);
        bool old = m_isTestMode;
        if (s_assisted) m_isTestMode = true;
        PlayLayer::levelComplete();
        m_isTestMode = old;
    }
};

static CCMenuItemSpriteExtra* addButton(CCMenu* menu, char const* text, float x, float y,
    CCObject* target, SEL_MenuHandler callback, int tag = 0) {
    auto sprite = ButtonSprite::create(text);
    sprite->setScale(0.6f);
    auto item = CCMenuItemSpriteExtra::create(sprite, target, callback);
    item->setTag(tag);
    menu->addChildAtPosition(item, Anchor::Center, { x, y });
    return item;
}

class BotPopup : public geode::Popup {
    CCLabelBMFont* m_status = nullptr;

    bool init() {
        if (!Popup::init(340.f, 240.f)) return false;
        this->setTitle("Frame Assist");
        m_status = CCLabelBMFont::create("", "bigFont.fnt");
        m_status->setScale(0.4f);
        m_mainLayer->addChildAtPosition(m_status, Anchor::Center, { 0.f, 65.f });
        for (int i = 0; i < 4; i++)
            addButton(m_buttonMenu, NAMES[i], -112.f + i * 75.f, 30.f, this, menu_selector(BotPopup::onMode), i);
        addButton(m_buttonMenu, "Cover Late On/Off", 0.f, -8.f, this, menu_selector(BotPopup::onLate));
        addButton(m_buttonMenu, "Window -", -70.f, -42.f, this, menu_selector(BotPopup::onWindow), -1);
        addButton(m_buttonMenu, "Window +", 70.f, -42.f, this, menu_selector(BotPopup::onWindow), 1);
        addButton(m_buttonMenu, "Delete Macro", 0.f, -76.f, this, menu_selector(BotPopup::onClear));
        refresh();
        return true;
    }

    void refresh() {
        auto text = fmt::format("Mode: {}  Inputs: {}\nWindow: {}  Cover late: {}",
            NAMES[static_cast<int>(s_mode)], s_macro.size(),
            Mod::get()->getSettingValue<int64_t>("window"),
            Mod::get()->getSettingValue<bool>("cover-late") ? "On" : "Off");
        m_status->setString(text.c_str());
    }

    void onMode(CCObject* sender) {
        auto play = PlayLayer::get();
        if (!play) return;
        s_mode = static_cast<Mode>(sender->getTag());
        if (s_mode == Mode::Bot || s_mode == Mode::Correct) {
            loadMacro(play->m_level);
            s_assisted = true;
        }
        syncTo(play->m_gameState.m_currentProgress);
        refresh();
    }

    void onLate(CCObject*) {
        Mod::get()->setSettingValue<bool>("cover-late", !Mod::get()->getSettingValue<bool>("cover-late"));
        refresh();
    }

    void onWindow(CCObject* sender) {
        auto value = Mod::get()->getSettingValue<int64_t>("window") + sender->getTag();
        Mod::get()->setSettingValue<int64_t>("window", std::clamp<int64_t>(value, 1, 24));
        refresh();
    }

    void onClear(CCObject*) {
        createQuickPopup("Delete Macro", "Delete the macro for this level?", "No", "Yes",
            [](auto, bool yes) {
                auto play = PlayLayer::get();
                if (!yes || !play) return;
                s_macro.clear();
                saveMacro(play->m_level);
            });
        this->onClose(nullptr);
    }

public:
    static BotPopup* create() {
        auto popup = new BotPopup();
        if (popup->init()) {
            popup->autorelease();
            return popup;
        }
        delete popup;
        return nullptr;
    }
};

static std::string shiftObject(std::string const& data, float dx, float dy) {
    std::istringstream in(data);
    std::string key, value, out;
    while (std::getline(in, key, ',') && std::getline(in, value, ',')) {
        if (key == "2") value = fmt::format("{}", std::stof(value) + dx);
        if (key == "3") value = fmt::format("{}", std::stof(value) + dy);
        if (!out.empty()) out += ',';
        out += key + ',' + value;
    }
    return out;
}

class DecoPopup : public geode::Popup {
    LevelEditorLayer* m_editor = nullptr;

    bool init(LevelEditorLayer* editor) {
        if (!Popup::init(320.f, 230.f)) return false;
        m_editor = editor;
        this->setTitle("Auto Deco");
        char const* names[] = { "Rods", "Spikes", "Chains", "Pulse" };
        for (int i = 0; i < 4; i++)
            addButton(m_buttonMenu, names[i], i % 2 ? 65.f : -65.f, i < 2 ? 45.f : 10.f,
                this, menu_selector(DecoPopup::onTemplate), i);
        addButton(m_buttonMenu, "Save My Style", 0.f, -30.f, this, menu_selector(DecoPopup::onSave));
        addButton(m_buttonMenu, "Apply To Selected", 0.f, -70.f, this, menu_selector(DecoPopup::onApply));
        return true;
    }

    void say(char const* text) {
        FLAlertLayer::create("Auto Deco", text, "OK")->show();
    }

    void onTemplate(CCObject* sender) {
        char const* styles[] = {
            "1,15,2,0,3,45;", "1,18,2,0,3,30;", "1,41,2,0,3,-30;", "1,50,2,0,3,30;"
        };
        Mod::get()->setSavedValue("deco-style", std::string(styles[sender->getTag()]));
        say("Template picked. Now tap Apply.");
    }

    void onSave(CCObject*) {
        auto selected = m_editor->m_editorUI->getSelectedObjects();
        GameObject* base = nullptr;
        for (auto obj : CCArrayExt<GameObject*>(selected))
            if (obj->m_objectType == GameObjectType::Solid) { base = obj; break; }
        if (!base) return say("Select one block and its deco.");
        std::string style;
        for (auto obj : CCArrayExt<GameObject*>(selected)) {
            if (obj->m_objectType != GameObjectType::Decoration) continue;
            std::string data = obj->getSaveString(m_editor);
            style += shiftObject(data, -base->getPositionX(), -base->getPositionY()) + ';';
        }
        if (style.empty()) return say("No deco found in your selection.");
        Mod::get()->setSavedValue("deco-style", style);
        say("Style saved!");
    }

    void onApply(CCObject*) {
        auto style = Mod::get()->getSavedValue<std::string>("deco-style");
        if (style.empty()) return say("Pick a template first.");
        std::string result;
        auto selected = m_editor->m_editorUI->getSelectedObjects();
        for (auto obj : CCArrayExt<GameObject*>(selected)) {
            if (obj->m_objectType != GameObjectType::Solid) continue;
            std::istringstream pieces(style);
            std::string piece;
            while (std::getline(pieces, piece, ';'))
                result += shiftObject(piece, obj->getPositionX(), obj->getPositionY()) + ';';
        }
        if (result.empty()) return say("Select some blocks first.");
        m_editor->createObjectsFromString(result, false, false);
        say("Done!");
    }

public:
    static DecoPopup* create(LevelEditorLayer* editor) {
        auto popup = new DecoPopup();
        if (popup->init(editor)) {
            popup->autorelease();
            return popup;
        }
        delete popup;
        return nullptr;
    }
};

class $modify(AssistPause, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        auto menu = CCMenu::create();
        menu->setContentSize({ 0.f, 0.f });
        menu->setPosition({ CCDirector::get()->getWinSize().width / 2, 28.f });
        auto button = CCMenuItemSpriteExtra::create(
            ButtonSprite::create("Assist Menu"), this, menu_selector(AssistPause::onOpen));
        menu->addChild(button);
        this->addChild(menu, 100);
    }

    void onOpen(CCObject*) {
        BotPopup::create()->show();
    }
};

class $modify(DecoPause, EditorPauseLayer) {
    bool init(LevelEditorLayer* editor) {
        if (!EditorPauseLayer::init(editor)) return false;
        auto menu = CCMenu::create();
        menu->setContentSize({ 0.f, 0.f });
        menu->setPosition({ CCDirector::get()->getWinSize().width / 2, 28.f });
        auto button = CCMenuItemSpriteExtra::create(
            ButtonSprite::create("Auto Deco"), this, menu_selector(DecoPause::onOpen));
        menu->addChild(button);
        this->addChild(menu, 100);
        return true;
    }

    void onOpen(CCObject*) {
        DecoPopup::create(m_editorLayer)->show();
    }
};
