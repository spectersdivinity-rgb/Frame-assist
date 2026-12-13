#include <Geode/Geode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <sstream>

using namespace geode::prelude;

enum class Mode { Off, Record, Bot, Correct };
static const char* NAMES[] = { "Off", "Record", "Bot", "Correct" };

struct Input {
    int tick, button;
    bool down, p1;
    bool done = false;    // already sent to the game
    bool claimed = false; // matched with one of your clicks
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

// Call after a reset or mode change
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
        if (s_mode == Mode::Bot) return; // ignore your clicks while botting
        s_live.push_back({ 0, button, down, p1 }); // applied on the next tick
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
            if (best->done) return;      // already pressed for you
            if (best->tick > now) return; // early: held until its tick
            best->done = true;            // late, with cover-late off
            return send(in);
        }
        // A release must not overtake a press that is still being held back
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

class $modify(AssistPause, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        auto label = fmt::format("Assist: {}", NAMES[static_cast<int>(s_mode)]);
        auto button = CCMenuItemSpriteExtra::create(
            ButtonSprite::create(label.c_str()), this, menu_selector(AssistPause::onAssist));
        auto menu = CCMenu::create();
        menu->addChild(button);
        auto size = CCDirector::get()->getWinSize();
        menu->setPosition({ size.width / 2, 28.f });
        this->addChild(menu, 100);
    }

    void onAssist(CCObject* sender) {
        auto play = PlayLayer::get();
        if (!play) return;
        s_mode = static_cast<Mode>((static_cast<int>(s_mode) + 1) % 4);
        if (s_mode == Mode::Bot || s_mode == Mode::Correct) {
            loadMacro(play->m_level);
            s_assisted = true;
        }
        syncTo(play->m_gameState.m_currentProgress);
        auto item = static_cast<CCMenuItemSpriteExtra*>(sender);
        auto label = fmt::format("Assist: {}", NAMES[static_cast<int>(s_mode)]);
        static_cast<ButtonSprite*>(item->getNormalImage())->setString(label.c_str());
    }
};
