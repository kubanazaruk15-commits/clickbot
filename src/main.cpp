#include <Geode/Geode.hpp>
#include <Geode/loader/SettingV3.hpp>
#include <Geode/ui/GeodeUI.hpp>
#include <Geode/ui/Popup.hpp>
#include <algorithm>
#include <gdr/gdr.hpp>
#include <iterator>
#include <nlohmann/json.hpp>
#include <Geode/ui/TextInput.hpp>
#include <Geode/utils/file.hpp>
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
static bool g_resetting = false;
static bool g_imported = false; // macro z innego bota
static std::string g_name = "macro1";

static std::filesystem::path macroDir() {
    auto dir = (Mod::get()->getSaveDir() / "macros").toStdPath().unwrapOrDefault();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

static std::filesystem::path macroPath() {
    return macroDir() / (g_name + ".txt");
}

static std::vector<std::string> listMacros() {
    std::vector<std::string> names;
    std::error_code ec;
    for (auto& e : std::filesystem::directory_iterator(macroDir(), ec)) {
        auto ext = e.path().extension();
        if (ext != ".txt" && ext != ".gdr2" && ext != ".gdr") continue;
        auto u = e.path().stem().u8string();
        names.emplace_back(u.begin(), u.end());
    }
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    return names;
}

static void save() {
    std::ofstream out(macroPath());
    for (auto& i : g_inputs)
        out << i.tick << ' ' << i.button << ' ' << i.down << ' ' << i.p1 << '\n';
}

struct GdrMacro : gdr::Replay<GdrMacro, gdr::Input<>> {
    GdrMacro() : Replay("ClickBot", 1) {}
};

static void loadGdr2(std::filesystem::path const& path) {
    std::ifstream in(path, std::ios::binary);
    std::vector<uint8_t> data{ std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
    auto result = GdrMacro::importData(data);
    if (result.isErr()) return;
    auto replay = std::move(result).unwrap();
    // nasze makra licza w 240 tickach na sekunde
    double scale = replay.framerate > 0 ? 240.0 / replay.framerate : 1.0;
    for (auto& i : replay.inputs) {
        int button = i.button == 0 ? 1 : i.button;
        g_inputs.push_back({ static_cast<int>(i.frame * scale + 0.5), button, i.down, !i.player2 });
    }
    std::stable_sort(g_inputs.begin(), g_inputs.end(), [](Input const& a, Input const& b) {
        return a.tick < b.tick;
    });
}

// stary format GDR: MessagePack albo JSON
static void loadGdr(std::filesystem::path const& path) {
    std::ifstream in(path, std::ios::binary);
    std::string data{ std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
    if (data.empty()) return;
    try {
        auto json = data[0] == '{'
            ? nlohmann::json::parse(data)
            : nlohmann::json::from_msgpack(data);
        double rate = json.value("framerate", 240.0);
        double scale = rate > 0 ? 240.0 / rate : 1.0;
        for (auto& i : json.at("inputs")) {
            int button = i.value("btn", 1);
            g_inputs.push_back({
                static_cast<int>(i.at("frame").get<double>() * scale + 0.5),
                button == 0 ? 1 : button,
                i.value("down", false),
                !i.value("2p", false)
            });
        }
    } catch (std::exception const& e) {
        log::warn("zly plik gdr: {}", e.what());
        g_inputs.clear();
    }
}

static void load() {
    g_inputs.clear();
    g_imported = false;
    auto gdr = macroDir() / (g_name + ".gdr");
    if (!std::filesystem::exists(macroPath())) {
        g_imported = true;
        auto gdr2 = macroDir() / (g_name + ".gdr2");
        if (std::filesystem::exists(gdr2)) return loadGdr2(gdr2);
        if (std::filesystem::exists(gdr)) return loadGdr(gdr);
        g_imported = false;
    }
    std::ifstream in(macroPath());
    Input i;
    while (in >> i.tick >> i.button >> i.down >> i.p1) g_inputs.push_back(i);
}

static void playClick(bool down) {
    if (!Mod::get()->getSettingValue<bool>("click-sounds")) return;
    auto file = Mod::get()->getConfigDir() / (down ? "click.wav" : "release.wav");
    if (file.exists())
        FMODAudioEngine::sharedEngine()->playEffect(file.string());
}

class $modify(BotLayer, GJBaseGameLayer) {
    void handleButton(bool down, int button, bool p1) {
        auto pl = PlayLayer::get();
        bool inLevel = pl && static_cast<GJBaseGameLayer*>(pl) == this;
        // podczas odtwarzania ignorujemy gracza
        if (inLevel && g_mode == Mode::Play && !g_injecting && !g_resetting) return;

        GJBaseGameLayer::handleButton(down, button, p1);
        if (!inLevel || g_resetting) return;

        if (g_mode == Mode::Record)
            g_inputs.push_back({ static_cast<int>(m_gameState.m_currentProgress), button, down, p1 });
        if (button == 1) playClick(down);
    }

    // obce boty licza klatki od czasu poziomu (240 na sekunde)
    int playTick() {
        if (g_imported) return static_cast<int>(m_gameState.m_levelTime * 240.0 + 0.5);
        return static_cast<int>(m_gameState.m_currentProgress);
    }

    void processCommands(float dt, bool halfTick, bool lastTick) {
        auto pl = PlayLayer::get();
        if (g_mode == Mode::Play && pl && static_cast<GJBaseGameLayer*>(pl) == this) {
            while (g_next < g_inputs.size() && g_inputs[g_next].tick <= this->playTick()) {
                auto i = g_inputs[g_next++];
                g_injecting = true;
                this->handleButton(i.down, i.button, i.p1);
                g_injecting = false;
                // klawisz "na pokaz" dla licznika CPS, sama gra go ignoruje
                auto key = i.button == 2 ? KEY_A : i.button == 3 ? KEY_D : KEY_Space;
                CCDirector::get()->getKeyboardDispatcher()->dispatchKeyboardMSG(key, i.down, false, 0.0);
            }
        }
        GJBaseGameLayer::processCommands(dt, halfTick, lastTick);
    }
};

class $modify(PlayLayer) {
    void resetLevel() {
        // puszczenie przyciskow przy restarcie musi przejsc
        g_resetting = true;
        PlayLayer::resetLevel();
        g_resetting = false;
        int now = g_mode == Mode::Play && g_imported
            ? static_cast<int>(m_gameState.m_levelTime * 240.0 + 0.5)
            : static_cast<int>(m_gameState.m_currentProgress);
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

static void say(std::string const& text) {
    Notification::create(text)->show();
}

static void startMode(Mode mode) {
    auto pl = PlayLayer::get();
    if (!pl) return say("Najpierw wejdz na poziom");
    if (g_mode == Mode::Record) save();
    g_mode = Mode::Off;
    if (mode == Mode::Play) {
        load();
        if (g_inputs.empty()) return say("Macro " + g_name + " jest puste");
    } else {
        g_inputs.clear();
    }
    if (auto pause = CCDirector::get()->getRunningScene()->getChildByType<PauseLayer>(0))
        pause->onResume(nullptr);
    g_mode = mode;
    g_next = 0;
    pl->resetLevelFromStart();
    say((mode == Mode::Play ? "Odtwarzanie: " : "Nagrywanie: ") + g_name);
}

static void stopBot() {
    if (g_mode == Mode::Record) {
        save();
        say("Zapisano " + g_name);
    } else {
        say("Stop");
    }
    g_mode = Mode::Off;
}

static void toggleClicks() {
    bool on = !Mod::get()->getSettingValue<bool>("click-sounds");
    Mod::get()->setSettingValue("click-sounds", on);
    say(on ? "Dzwieki: WL" : "Dzwieki: WYL");
}

class BotMenu : public Popup {
protected:
    TextInput* m_input = nullptr;

    CCLabelBMFont* m_sounds = nullptr;

    // wiersz-przycisk w kolumnie
    CCLabelBMFont* addRow(char const* text, float x, float y, SEL_MenuHandler cb) {
        auto label = CCLabelBMFont::create(text, "bigFont.fnt");
        label->setScale(0.4f);
        auto btn = CCMenuItemSpriteExtra::create(label, this, cb);
        m_buttonMenu->addChildAtPosition(btn, Anchor::BottomLeft, { x, y });
        return label;
    }

    void addColumn(char const* title, float x) {
        auto body = CCLayerColor::create(ccc4(18, 18, 22, 235), 130.f, 180.f);
        body->setPosition({ x - 65.f, 15.f });
        m_mainLayer->addChild(body, -1);
        auto bar = CCLayerColor::create(ccc4(110, 60, 220, 255), 130.f, 24.f);
        bar->setPosition({ x - 65.f, 171.f });
        m_mainLayer->addChild(bar, -1);
        auto label = CCLabelBMFont::create(title, "bigFont.fnt");
        label->setScale(0.45f);
        label->setPosition({ x, 183.f });
        m_mainLayer->addChild(label);
    }

    void updateSounds() {
        bool on = Mod::get()->getSettingValue<bool>("click-sounds");
        m_sounds->setString(on ? "Dzwieki: WL" : "Dzwieki: WYL");
        m_sounds->setColor(on ? ccc3(120, 255, 140) : ccc3(255, 120, 120));
    }

    bool init() {
        if (!Popup::init(420.f, 220.f)) return false;
        m_bgSprite->setVisible(false);
        addColumn("Macro", 75.f);
        addColumn("Bot", 210.f);
        addColumn("Opcje", 345.f);

        m_input = TextInput::create(115.f, "nazwa");
        m_input->setString(g_name);
        m_mainLayer->addChildAtPosition(m_input, Anchor::BottomLeft, { 75.f, 145.f });
        addRow("< Poprzednie", 75.f, 110.f, menu_selector(BotMenu::onPrev));
        addRow("Nastepne >", 75.f, 80.f, menu_selector(BotMenu::onNext));
        addRow("Folder makr", 75.f, 50.f, menu_selector(BotMenu::onFolder));

        addRow("Nagraj", 210.f, 145.f, menu_selector(BotMenu::onRecord));
        addRow("Odtworz", 210.f, 110.f, menu_selector(BotMenu::onPlay));
        addRow("Stop", 210.f, 80.f, menu_selector(BotMenu::onStop));
        addRow("Usun", 210.f, 50.f, menu_selector(BotMenu::onDelete));

        m_sounds = addRow("Dzwieki", 345.f, 145.f, menu_selector(BotMenu::onSounds));
        addRow("Klawisze", 345.f, 110.f, menu_selector(BotMenu::onKeys));
        updateSounds();
        return true;
    }

    // bierze nazwe z pola, zostawia tylko bezpieczne znaki
    void readName() {
        std::string raw{ m_input->getString() };
        std::string clean;
        for (unsigned char c : raw)
            if (std::isalnum(c) || c == '_' || c == '-') clean += c;
        if (!clean.empty() && clean != g_name) {
            if (g_mode == Mode::Record) save();
            g_mode = Mode::Off;
            g_name = clean;
        }
    }

    void step(int dir) {
        readName();
        auto names = listMacros();
        if (names.empty()) return say("Brak zapisanych makr");
        int n = names.size();
        auto it = std::find(names.begin(), names.end(), g_name);
        int i = it == names.end() ? 0 : (it - names.begin() + dir + n) % n;
        if (g_mode == Mode::Record) save();
        g_mode = Mode::Off;
        g_name = names[i];
        m_input->setString(g_name);
    }

    void run(Mode mode) {
        readName();
        this->onClose(nullptr);
        startMode(mode);
    }

    void onPrev(CCObject*) { step(-1); }
    void onNext(CCObject*) { step(1); }
    void onRecord(CCObject*) { run(Mode::Record); }
    void onPlay(CCObject*) { run(Mode::Play); }
    void onStop(CCObject*) { stopBot(); }
    void onSounds(CCObject*) { toggleClicks(); updateSounds(); }
    void onKeys(CCObject*) { openSettingsPopup(Mod::get()); }
    void onFolder(CCObject*) {
        macroDir();
        utils::file::openFolder(Mod::get()->getSaveDir() / "macros");
    }
    void onDelete(CCObject*) {
        readName();
        createQuickPopup("Usun", "Usunac macro " + g_name + "?", "Nie", "Tak", [](auto, bool yes) {
            if (!yes) return;
            std::error_code ec;
            g_mode = Mode::Off;
            std::filesystem::remove(macroPath(), ec);
            std::filesystem::remove(macroDir() / (g_name + ".gdr2"), ec);
            std::filesystem::remove(macroDir() / (g_name + ".gdr"), ec);
            say("Usunieto " + g_name);
        });
    }

public:
    static void toggle() {
        auto scene = CCDirector::get()->getRunningScene();
        if (auto old = static_cast<BotMenu*>(scene->getChildByID("clickbot-menu"))) {
            old->onClose(nullptr);
            return;
        }
        // w trakcie gry najpierw pauza, zeby byl kursor
        auto pl = PlayLayer::get();
        if (pl && !pl->m_isPaused) pl->pauseGame(false);
        auto menu = new BotMenu();
        if (menu->init()) {
            menu->autorelease();
            menu->setID("clickbot-menu");
            menu->show();
        } else {
            delete menu;
        }
    }
};

static void bindKey(char const* setting, void (*action)()) {
    listenForKeybindSettingPresses(setting, [action](Keybind const&, bool down, bool repeat, double) {
        if (down && !repeat) action();
    });
}

$on_mod(Loaded) {
    bindKey("key-menu", [] { BotMenu::toggle(); });
    bindKey("key-record", [] { if (PlayLayer::get()) startMode(Mode::Record); });
    bindKey("key-play", [] { if (PlayLayer::get()) startMode(Mode::Play); });
    bindKey("key-stop", [] { if (PlayLayer::get()) stopBot(); });
    bindKey("key-clicks", [] { toggleClicks(); });
}
