#include <Geode/Geode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <asp/fs/std.hpp>
#include <filesystem>
#include <fstream>

using namespace geode::prelude;

struct Input { int tick; int button; bool down; bool p1; };
enum class Mode { Off, Record, Play };

static std::vector<Input> g_inputs;
static Mode g_mode = Mode::Off;
static size_t g_next = 0;
static bool g_injecting = false;

static asp::fs::Path macroPath() {
    auto id = PlayLayer::get()->m_level->m_levelID.value();
    return Mod::get()->getSaveDir() / fmt::format("{}.txt", id);
}

static void save() {
   std::ofstream out(macroPath().toStdPath().unwrapOrDefault());
    for (auto& i : g_inputs)
        out << i.tick << ' ' << i.button << ' ' << i.down << ' ' << i.p1 << '\n';
}

static void load() {
    g_inputs.clear();
    std::ifstream in(macroPath().toStdPath().unwrapOrDefault());
    Input i;
    while (in >> i.tick >> i.button >> i.down >> i.p1) g_inputs.push_back(i);
}

static void playClick(bool down) {
    if (!Mod::get()->getSettingValue<bool>("click-sounds")) return;
    auto file = Mod::get()->getConfigDir() / (down ? "click.wav" : "release.wav");
    if (file.exists())
        FMODAudioEngine::sharedEngine()->playEffect(file.string());
}

class $modify(GJBaseGameLayer) {
    void handleButton(bool down, int button, bool p1) {
        auto pl = PlayLayer::get();
        bool inLevel = pl && static_cast<GJBaseGameLayer*>(pl) == this;
        // podczas odtwarzania ignorujemy gracza
        if (inLevel && g_mode == Mode::Play && !g_injecting) return;

        GJBaseGameLayer::handleButton(down, button, p1);
        if (!inLevel) return;

        if (g_mode == Mode::Record)
            g_inputs.push_back({ static_cast<int>(m_gameState.m_currentProgress), button, down, p1 });
        if (button == 1) playClick(down);
    }

    void processCommands(float dt, bool halfTick, bool lastTick) {
        auto pl = PlayLayer::get();
        if (g_mode == Mode::Play && pl && static_cast<GJBaseGameLayer*>(pl) == this) {
            while (g_next < g_inputs.size() && g_inputs[g_next].tick <= m_gameState.m_currentProgress) {
                auto i = g_inputs[g_next++];
                g_injecting = true;
                this->handleButton(i.down, i.button, i.p1);
                g_injecting = false;
            }
        }
        GJBaseGameLayer::processCommands(dt, halfTick, lastTick);
    }
};

class $modify(PlayLayer) {
    void resetLevel() {
        PlayLayer::resetLevel();
        int now = m_gameState.m_currentProgress;
        // tryb praktyki: kasujemy wszystko po checkpoincie
        if (g_mode == Mode::Record)
            std::erase_if(g_inputs, [now](Input const& i) { return i.tick >= now; });
        g_next = 0;
        while (g_next < g_inputs.size() && g_inputs[g_next].tick < now) g_next++;
    }

    void levelComplete() {
        if (g_mode == Mode::Record) save();
        g_mode = Mode::Off;
        PlayLayer::levelComplete();
    }

    void onQuit() {
        g_mode = Mode::Off;
        g_inputs.clear();
        PlayLayer::onQuit();
    }
};

class $modify(BotPause, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        auto menu = CCMenu::create();
        auto size = CCDirector::get()->getWinSize();
        menu->setPosition({ 45.f, size.height / 2 });
        float y = 30.f;
        auto add = [&](char const* text, SEL_MenuHandler cb) {
            auto spr = ButtonSprite::create(text);
            spr->setScale(0.6f);
            auto btn = CCMenuItemSpriteExtra::create(spr, this, cb);
            btn->setPosition({ 0.f, y });
            y -= 30.f;
            menu->addChild(btn);
        };
        add("Nagraj", menu_selector(BotPause::onRecord));
        add("Odtworz", menu_selector(BotPause::onPlay));
        add("Stop", menu_selector(BotPause::onStop));
        this->addChild(menu, 100);
    }

    void restart(Mode mode) {
        g_mode = mode;
        g_next = 0;
        auto pl = PlayLayer::get();
        this->onResume(nullptr);
        pl->resetLevelFromStart();
    }

    void onRecord(CCObject*) {
        g_inputs.clear();
        restart(Mode::Record);
    }

    void onPlay(CCObject*) {
        load();
        if (g_inputs.empty()) {
            Notification::create("Brak macro dla tego poziomu")->show();
            return;
        }
        restart(Mode::Play);
    }

    void onStop(CCObject*) {
        if (g_mode == Mode::Record) {
            save();
            Notification::create("Macro zapisane")->show();
        }
        g_mode = Mode::Off;
    }
};
