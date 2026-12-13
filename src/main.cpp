#include <Geode/Geode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/UILayer.hpp>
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
static bool s_injecting = false, s_faking = false;
static bool s_assisted = false; // blocks progress saving
static bool s_noclip = false, s_taps = true;
static float s_speed = 1.f;
static CCTouch* s_fingers[2] = { nullptr, nullptr };

static void setSpeed(float speed) {
    CCDirector::get()->getScheduler()->setTimeScale(speed);
}

static void fakeTouch(CCTouch* finger, unsigned int type) {
    auto set = CCSet::create();
    set->addObject(finger);
    auto event = new CCEvent();
    s_faking = true;
    CCTouchDispatcher::get()->touches(set, event, type);
    s_faking = false;
    event->release();
}

static void liftFinger(int i) {
    if (!s_fingers[i]) return;
    fakeTouch(s_fingers[i], CCTOUCHENDED);
    s_fingers[i]->release();
    s_fingers[i] = nullptr;
}

static void showTap(bool down, bool p1) {
    int i = p1 ? 0 : 1;
    liftFinger(i);
    if (!down || !s_taps) return;
    auto size = CCDirector::get()->getWinSize();
    auto spot = CCDirector::get()->convertToUI({ size.width * (p1 ? 0.8f : 0.2f), size.height * 0.3f });
    s_fingers[i] = new CCTouch();
    s_fingers[i]->setTouchInfo(10 + i, spot.x, spot.y);
    fakeTouch(s_fingers[i], CCTOUCHBEGAN);
}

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
    liftFinger(0);
    liftFinger(1);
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
        if (s_mode == Mode::Bot && e.button == 1) showTap(e.down, e.p1);
    }

    void handleButton(bool down, int button, bool p1) {
        if (s_faking) return; // a pretend tap must not click twice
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
            if (best->done || best->tick > now) return;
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

class $modify(QuietTouch, UILayer) {
    bool ccTouchBegan(CCTouch* touch, CCEvent* event) {
        if (s_faking) return false;
        return UILayer::ccTouchBegan(touch, event);
    }

    void ccTouchEnded(CCTouch* touch, CCEvent* event) {
        if (s_faking) return;
        UILayer::ccTouchEnded(touch, event);
    }
};

class $modify(AssistPlay, PlayLayer) {
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        s_mode = Mode::Off;
        s_noclip = false;
        s_assisted = false;
        s_speed = 1.f;
        setSpeed(1.f);
        s_live.clear();
        s_delayed.clear();
        loadMacro(level);
        return PlayLayer::init(level, dontCreateObjects);
    }

    void resetLevel() {
        PlayLayer::resetLevel();
        s_assisted = s_mode == Mode::Bot || s_mode == Mode::Correct || s_noclip || s_speed != 1.f;
        syncTo(m_gameState.m_currentProgress);
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        if (s_noclip && object != m_anticheatSpike) return;
        bool old = m_isTestMode;
        if (s_assisted) m_isTestMode = true;
        PlayLayer::destroyPlayer(player, object);
        m_isTestMode = old;
    }

    void levelComplete() {
        if (s_mode == Mode::Record) saveMacro(m_level);
        liftFinger(0);
        liftFinger(1);
        bool old = m_isTestMode;
        if (s_assisted) m_isTestMode = true;
        PlayLayer::levelComplete();
        m_isTestMode = old;
    }

    void onQuit() {
        liftFinger(0);
        liftFinger(1);
        setSpeed(1.f);
        PlayLayer::onQuit();
    }
};

class BotPopup : public geode::Popup {
    CCLabelBMFont* m_status = nullptr;
    std::vector<CCNode*> m_pages[3];
    ButtonSprite* m_tabs[3] = {};
    ButtonSprite* m_modes[4] = {};

    CCLabelBMFont* text(char const* value, float x, float y, float scale) {
        auto node = CCLabelBMFont::create(value, "bigFont.fnt");
        node->setScale(scale);
        m_mainLayer->addChildAtPosition(node, Anchor::Center, { x, y });
        return node;
    }

    ButtonSprite* button(char const* value, char const* skin, float x, float y,
        SEL_MenuHandler callback, int page = -1, int tag = 0) {
        auto sprite = ButtonSprite::create(value, "bigFont.fnt", skin, 0.8f);
        sprite->setScale(0.6f);
        auto item = CCMenuItemSpriteExtra::create(sprite, this, callback);
        item->setTag(tag);
        m_buttonMenu->addChildAtPosition(item, Anchor::Center, { x, y });
        if (page >= 0) m_pages[page].push_back(item);
        return sprite;
    }

    void toggle(char const* value, float y, bool on, SEL_MenuHandler callback, int page) {
        auto box = CCMenuItemToggler::createWithStandardSprites(this, callback, 0.7f);
        box->toggle(on);
        m_buttonMenu->addChildAtPosition(box, Anchor::Center, { -30.f, y });
        m_pages[page].push_back(box);
        m_pages[page].push_back(text(value, 65.f, y, 0.45f));
    }

    void showPage(int page) {
        for (int i = 0; i < 3; i++) {
            m_tabs[i]->updateBGImage(i == page ? "GJ_button_02.png" : "GJ_button_05.png");
            for (auto node : m_pages[i]) node->setVisible(i == page);
        }
        refresh();
    }

    bool init() {
        if (!Popup::init(400.f, 260.f)) return false;
        this->setTitle("Frame Assist");
        m_bgSprite->setColor({ 40, 40, 60 });

        auto side = CCLayerColor::create({ 0, 0, 0, 90 }, 100.f, 200.f);
        side->ignoreAnchorPointForPosition(false);
        m_mainLayer->addChildAtPosition(side, Anchor::Center, { -140.f, -15.f });

        char const* tabs[] = { "Bot", "Player", "Level" };
        for (int i = 0; i < 3; i++)
            m_tabs[i] = button(tabs[i], "GJ_button_05.png", -140.f, 45.f - i * 55.f,
                menu_selector(BotPopup::onTab), -1, i);

        for (int i = 0; i < 4; i++)
            m_modes[i] = button(NAMES[i], "GJ_button_04.png", -55.f + i * 66.f, 55.f,
                menu_selector(BotPopup::onMode), 0, i);
        toggle("Bot Taps", 17.f, s_taps, menu_selector(BotPopup::onTaps), 0);
        toggle("Cover Late", -16.f, Mod::get()->getSettingValue<bool>("cover-late"),
            menu_selector(BotPopup::onLate), 0);
        button("Window -", "GJ_button_01.png", -10.f, -50.f, menu_selector(BotPopup::onWindow), 0, -1);
        button("Window +", "GJ_button_01.png", 100.f, -50.f, menu_selector(BotPopup::onWindow), 0, 1);
        button("Delete Macro", "GJ_button_06.png", 45.f, -82.f, menu_selector(BotPopup::onClear), 0);

        toggle("Noclip", 40.f, s_noclip, menu_selector(BotPopup::onNoclip), 1);
        m_pages[1].push_back(text("Speedhack", 45.f, -5.f, 0.5f));
        button("Slower", "GJ_button_01.png", -10.f, -45.f, menu_selector(BotPopup::onSpeed), 1, -1);
        button("Faster", "GJ_button_01.png", 100.f, -45.f, menu_selector(BotPopup::onSpeed), 1, 1);

        button("Practice On/Off", "GJ_button_01.png", 45.f, 25.f, menu_selector(BotPopup::onPractice), 2);
        button("Restart Level", "GJ_button_01.png", 45.f, -25.f, menu_selector(BotPopup::onRestart), 2);

        m_status = text("", 45.f, -112.f, 0.3f);
        showPage(0);
        return true;
    }

    void refresh() {
        for (int i = 0; i < 4; i++)
            m_modes[i]->updateBGImage(i == static_cast<int>(s_mode) ? "GJ_button_02.png" : "GJ_button_04.png");
        auto value = fmt::format("Inputs: {}  Window: {}  Speed: {:.2f}x", s_macro.size(),
            Mod::get()->getSettingValue<int64_t>("window"), s_speed);
        m_status->setString(value.c_str());
    }

    void onTab(CCObject* sender) { showPage(sender->getTag()); }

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

    void onTaps(CCObject*) {
        s_taps = !s_taps;
        liftFinger(0);
        liftFinger(1);
    }

    void onLate(CCObject*) {
        Mod::get()->setSettingValue<bool>("cover-late", !Mod::get()->getSettingValue<bool>("cover-late"));
    }

    void onWindow(CCObject* sender) {
        auto value = Mod::get()->getSettingValue<int64_t>("window") + sender->getTag();
        Mod::get()->setSettingValue<int64_t>("window", std::clamp<int64_t>(value, 1, 24));
        refresh();
    }

    void onNoclip(CCObject*) {
        s_noclip = !s_noclip;
        if (s_noclip) s_assisted = true;
    }

    void onSpeed(CCObject* sender) {
        s_speed = std::clamp(s_speed + 0.25f * sender->getTag(), 0.25f, 3.f);
        setSpeed(s_speed);
        if (s_speed != 1.f) s_assisted = true;
        refresh();
    }

    void onPractice(CCObject*) {
        if (auto play = PlayLayer::get()) play->togglePracticeMode(!play->m_isPracticeMode);
    }

    void onRestart(CCObject*) {
        if (auto play = PlayLayer::get()) play->resetLevel();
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

class $modify(AssistPause, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        auto menu = CCMenu::create();
        menu->setContentSize({ 0.f, 0.f });
        menu->setPosition({ CCDirector::get()->getWinSize().width / 2, 28.f });
        menu->addChild(CCMenuItemSpriteExtra::create(
            ButtonSprite::create("Assist Menu"), this, menu_selector(AssistPause::onOpen)));
        this->addChild(menu, 100);
    }

    void onOpen(CCObject*) { BotPopup::create()->show(); }
};
