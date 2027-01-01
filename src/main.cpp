#include <Geode/Geode.hpp>
#include <Geode/loader/SettingV3.hpp>
#include <Geode/ui/GeodeUI.hpp>
#include <Geode/ui/Popup.hpp>
#include <algorithm>
#include <cstring>
#include <unordered_map>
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
static int g_offset = 0; // klatka macra, od ktorej zaczyna startpos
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

struct Fix { float x, y, rot; };
static std::unordered_map<int, Fix> g_fixes; // pozycje gracza z xdBota

//PARSER
struct Reader {
    std::vector<uint8_t> const& d;
    size_t i = 0;
    bool ok = true;
    uint8_t byte() {
        if (i >= d.size()) { ok = false; return 0; }
        return d[i++];
    }
    uint64_t num() {
        uint64_t r = 0;
        for (int s = 0; s < 64; s += 7) {
            uint8_t c = byte();
            r |= static_cast<uint64_t>(c & 127) << s;
            if (c < 128) break;
        }
        return r;
    }
    void skip(uint64_t n) {
        if (n > d.size() - i) { ok = false; i = d.size(); }
        else i += n;
    }
    float f32() {
        uint32_t u = 0;
        for (int k = 0; k < 4; k++) u = (u << 8) | byte();
        float f;
        std::memcpy(&f, &u, 4);
        return f;
    }
};

static bool parseGdr2(std::vector<uint8_t> const& data) {
    Reader r{ data };
    if (data.size() < 3 || std::memcmp(data.data(), "GDR", 3) != 0) return false;
    r.i = 3;
    r.num();                  // wersja
    auto tagLen = r.num(); r.skip(tagLen);
    r.skip(r.num());          // autor
    r.skip(r.num());          // opis
    r.f32();                  // czas
    r.num();                  // wersja gry
    r.skip(8);                // framerate (xdBot: 240)
    r.num(); r.num(); r.num();// seed, monety, ldm
    bool platformer = r.num();
    auto botLen = r.num();
    bool xdbot = botLen == 5 && r.i + 5 <= data.size() && std::memcmp(data.data() + r.i, "xdBot", 5) == 0;
    r.skip(botLen);           // nazwa bota
    r.num(); r.num();         // wersja bota, id poziomu
    r.skip(r.num());          // nazwa poziomu

    auto extSize = r.num();
    size_t extEnd = r.i + extSize;
    if (extSize && xdbot) {
        auto count = r.num();
        for (uint64_t k = 0; k < count && r.ok && r.i < extEnd; k++) {
            int frame = static_cast<int>(r.num());
            float x = r.f32(), y = r.f32(), rot = r.f32();
            r.skip(14);
            g_fixes[frame] = { x, y, rot };
        }
    }
    if (extEnd > data.size()) return false;
    r.i = extEnd;

    auto deaths = r.num();
    for (uint64_t k = 0; k < deaths && r.ok; k++) r.num();
    auto total = r.num();
    auto p1Count = r.num();
    uint64_t frame = 0;
    for (uint64_t k = 0; k < total && r.ok; k++) {
        if (k == p1Count) frame = 0;
        auto v = r.num();
        bool down = v & 1;
        int button = 1;
        if (platformer) {
            button = (v >> 1) & 3;
            if (!button) button = 1;
            v >>= 3;
        } else {
            v >>= 1;
        }
        frame += v;
        if (tagLen) r.skip(r.num()); // dodatki przy kliknieciu
        g_inputs.push_back({ static_cast<int>(frame), button, down, k < p1Count });
    }
    std::stable_sort(g_inputs.begin(), g_inputs.end(), [](Input const& a, Input const& b) {
        return a.tick < b.tick;
    });
    return r.ok;
}
//KONIEC

static void loadGdr2(std::filesystem::path const& path) {
    std::ifstream in(path, std::ios::binary);
    std::vector<uint8_t> data{ std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
    if (!parseGdr2(data)) {
        g_inputs.clear();
        g_fixes.clear();
    }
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
    g_fixes.clear();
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
        if (g_imported) return static_cast<int>(m_gameState.m_levelTime * 240.0 + 0.5) + 1 + g_offset;
        return static_cast<int>(m_gameState.m_currentProgress);
    }

    void processCommands(float dt, bool halfTick, bool lastTick) {
        auto pl = PlayLayer::get();
        if (g_mode == Mode::Play && pl && static_cast<GJBaseGameLayer*>(pl) == this) {
            if (g_imported && m_player1) {
                auto fix = g_fixes.find(this->playTick());
                if (fix != g_fixes.end()) {
                    m_player1->setPosition({ fix->second.x, fix->second.y });
                    m_player1->setRotation(fix->second.rot);
                }
            }
            while (g_next < g_inputs.size() && g_inputs[g_next].tick <= this->playTick()) {
                auto i = g_inputs[g_next++];
                g_injecting = true;
                this->handleButton(i.down, i.button, i.p1);
                g_injecting = false;
                // klawisz dla licznika CPS, gra go ignoruje przy odtwarzaniu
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
        g_offset = 0;
        if (g_mode == Mode::Play && g_imported && m_player1 && m_player1->getPositionX() > 5.f) {
            // startpos: szukamy pierwszej klatki, w ktorej macro jest w tym miejscu
            float x = m_player1->getPositionX();
            int best = 0;
            for (auto const& [frame, fix] : g_fixes)
                if (fix.x >= x && (!best || frame < best)) best = frame;
            if (best) g_offset = best - 1 - static_cast<int>(m_gameState.m_levelTime * 240.0 + 0.5);
        }
        int now = g_mode == Mode::Play && g_imported
            ? static_cast<int>(m_gameState.m_levelTime * 240.0 + 0.5) + g_offset
            : static_cast<int>(m_gameState.m_currentProgress);
        // tryb praktyki: kasujemy wszystko po checkpoincie
        if (g_mode == Mode::Record)
            std::erase_if(g_inputs, [now](Input const& i) { return i.tick >= now; });
        g_next = 0;
        bool held[2] = { false, false };
        while (g_next < g_inputs.size() && g_inputs[g_next].tick < now) {
            auto const& i = g_inputs[g_next++];
            if (i.button == 1) held[i.p1 ? 0 : 1] = i.down;
        }
        // jesli w tym miejscu przycisk byl trzymany, wciskamy go
        if (g_mode == Mode::Play && g_offset > 0) {
            g_injecting = true;
            if (held[0]) this->handleButton(true, 1, true);
            if (held[1]) this->handleButton(true, 1, false);
            g_injecting = false;
        }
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
    if (mode == Mode::Record) say("Nagrywanie: " + g_name);
}

static void stopBot() {
    if (g_mode == Mode::Record) save();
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
    std::vector<std::string> m_names;
    std::vector<CCLabelBMFont*> m_rows;
    std::string m_shown; // tekst wpisany do pola przez liste
    int m_page = 0;
    static constexpr int PER_PAGE = 4;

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
        showName();
        m_mainLayer->addChildAtPosition(m_input, Anchor::BottomLeft, { 75.f, 152.f });
        addRow("<", 25.f, 32.f, menu_selector(BotMenu::onPrev));
        addRow("Folder", 75.f, 32.f, menu_selector(BotMenu::onFolder));
        addRow(">", 125.f, 32.f, menu_selector(BotMenu::onNext));

        // otwieramy strone z wybranym macro
        auto names = listMacros();
        auto it = std::find(names.begin(), names.end(), g_name);
        if (it != names.end()) m_page = (it - names.begin()) / PER_PAGE;
        refreshList();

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
        if (raw != m_shown && !clean.empty() && clean != g_name) {
            if (g_mode == Mode::Record) save();
            g_mode = Mode::Off;
            g_name = clean;
        }
    }

    void showName() {
        m_input->setString(g_name);
        m_shown = std::string{ m_input->getString() };
    }

    void refreshList() {
        for (auto row : m_rows) row->getParent()->removeFromParent();
        m_rows.clear();
        m_names = listMacros();
        int pages = std::max(1, (static_cast<int>(m_names.size()) + PER_PAGE - 1) / PER_PAGE);
        m_page = (m_page + pages) % pages;
        int first = m_page * PER_PAGE;
        for (int k = 0; k < PER_PAGE && first + k < static_cast<int>(m_names.size()); k++) {
            auto row = addRow(m_names[first + k].c_str(), 75.f, 122.f - k * 22.f, menu_selector(BotMenu::onPick));
            m_rows.push_back(row);
            row->limitLabelWidth(115.f, 0.4f, 0.15f);
            row->getParent()->setTag(first + k);
        }
        markSelected();
    }

    void markSelected() {
        for (auto row : m_rows) {
            bool on = m_names[row->getParent()->getTag()] == g_name;
            row->setColor(on ? ccc3(190, 140, 255) : ccc3(255, 255, 255));
        }
    }

    void onPick(CCObject* sender) {
        int index = static_cast<CCNode*>(sender)->getTag();
        if (index < 0 || index >= static_cast<int>(m_names.size())) return;
        if (g_mode == Mode::Record) save();
        g_mode = Mode::Off;
        g_name = m_names[index];
        showName();
        markSelected();
    }

    void run(Mode mode) {
        readName();
        this->onClose(nullptr);
        startMode(mode);
    }

    void onPrev(CCObject*) { m_page--; refreshList(); }
    void onNext(CCObject*) { m_page++; refreshList(); }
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
        createQuickPopup("Usun", "Usunac macro " + g_name + "?", "Nie", "Tak", [menu = Ref<BotMenu>(this)](auto, bool yes) {
            if (!yes) return;
            std::error_code ec;
            g_mode = Mode::Off;
            std::filesystem::remove(macroPath(), ec);
            std::filesystem::remove(macroDir() / (g_name + ".gdr2"), ec);
            std::filesystem::remove(macroDir() / (g_name + ".gdr"), ec);
            menu->refreshList();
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
