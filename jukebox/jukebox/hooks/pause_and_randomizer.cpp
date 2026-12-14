#include <algorithm>
#include <cstdint>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include <Geode/Geode.hpp>
#include <Geode/mapping/CCFileUtils.hpp>
#include <Geode/modify/PauseLayer.hpp>  // IWYU pragma: keep
#include <Geode/modify/PlayLayer.hpp>   // IWYU pragma: keep
#include <asp/fs/Path.hpp>
#include <asp/fs/fs.hpp>
#include <asp/fs/std.hpp>  // IWYU pragma: keep
#include <fmt/format.h>

#include "jukebox/events/song_state_changed.hpp"
#include "jukebox/managers/nong_manager.hpp"
#include "jukebox/nong/nong.hpp"
#include "jukebox/ui/nong_dropdown_layer.hpp"

using namespace geode::prelude;
using namespace jukebox;

namespace jukebox {

std::optional<int>& getPendingMusicStartMs() {
    static std::optional<int> s_pendingStartMs = std::nullopt;
    return s_pendingStartMs;
}

namespace {

bool g_isRandomizing = false;
bool g_manualSongSelected = false;

std::string excludedKey(int songID) {
    return fmt::format("rand-excluded-{}", songID);
}

bool isSongEnabledForRandomizer(int songID, const std::string& uniqueID) {
    auto excluded = Mod::get()->getSavedValue<std::vector<std::string>>(excludedKey(songID), {});
    return std::find(excluded.begin(), excluded.end(), uniqueID) == excluded.end();
}

void setSongEnabledForRandomizer(int songID, const std::string& uniqueID, bool enabled) {
    const std::string key = excludedKey(songID);
    auto excluded = Mod::get()->getSavedValue<std::vector<std::string>>(key, {});
    auto it = std::find(excluded.begin(), excluded.end(), uniqueID);
    if (enabled) {
        if (it != excluded.end()) { excluded.erase(it); }
    } else {
        if (it == excluded.end()) { excluded.push_back(uniqueID); }
    }
    Mod::get()->setSavedValue(key, excluded);
}

CCMenu* findTopRightMenuRecursive(CCNode* node, const CCSize& winSize) {
    if (!node || !node->isVisible()) { return nullptr; }

    if (auto* menu = typeinfo_cast<CCMenu*>(node)) {
        if (auto* children = menu->getChildren()) {
            for (unsigned int i = 0; i < children->count(); ++i) {
                auto* item = typeinfo_cast<CCMenuItem*>(children->objectAtIndex(i));
                if (!item || !item->isVisible()) { continue; }
                const CCPoint worldPos = menu->convertToWorldSpace(item->getPosition());
                if (worldPos.x > winSize.width - 75.f && worldPos.y > winSize.height - 95.f) {
                    return menu;
                }
            }
        }
    }

    if (auto* children = node->getChildren()) {
        for (unsigned int i = 0; i < children->count(); ++i) {
            auto* child = static_cast<CCNode*>(children->objectAtIndex(i));
            if (auto* found = findTopRightMenuRecursive(child, winSize)) {
                return found;
            }
        }
    }

    return nullptr;
}

CCNode* findRightPauseMenu(PauseLayer* pauseLayer) {
    if (!pauseLayer) { return nullptr; }
    if (auto* rightMenu = pauseLayer->getChildByIDRecursive("right-button-menu")) {
        return rightMenu;
    }
    if (auto* optBtn = pauseLayer->getChildByIDRecursive("options-button")) {
        if (optBtn->getParent()) { return optBtn->getParent(); }
    }
    return findTopRightMenuRecursive(pauseLayer, CCDirector::get()->getWinSize());
}

std::vector<int> collectLevelSongIDs(GJGameLevel* level, int& outMainID) {
    std::vector<int> ids;
    outMainID = 0;
    if (!level) { return ids; }

    const bool isRobtop = (level->m_songID == 0);
    const int rawMainID = isRobtop ? level->m_audioTrack : level->m_songID;
    const int mainID = NongManager::get().adjustSongID(rawMainID, isRobtop);
    outMainID = mainID;

    auto ensureInit = [](int rawID, bool robtop) -> int {
        const int adjusted = NongManager::get().adjustSongID(rawID, robtop);
        if (!NongManager::get().hasSongID(adjusted)) {
            SongInfoObject* info =
                robtop ? nullptr : MusicDownloadManager::sharedState()->getSongInfoObject(rawID);
            (void)NongManager::get().initSongID(info, rawID, robtop);
        }
        return adjusted;
    };

    ensureInit(rawMainID, isRobtop);

    if (!level->m_songIDs.empty()) {
        std::stringstream ss(level->m_songIDs);
        std::string token;
        while (std::getline(ss, token, ',')) {
            auto parsed = geode::utils::numFromString<int>(token);
            if (parsed.isErr()) { continue; }
            const int rawID = parsed.unwrap();
            if (rawID <= 0) { continue; }

            const int adjID = ensureInit(rawID, false);
            if (NongManager::get().getNongs(adjID).has_value() &&
                std::find(ids.begin(), ids.end(), adjID) == ids.end()) {
                ids.push_back(adjID);
            }
        }
    }

    if (NongManager::get().getNongs(mainID).has_value() &&
        std::find(ids.begin(), ids.end(), mainID) == ids.end()) {
        ids.insert(ids.begin(), mainID);
    }

    return ids;
}

bool isSongDownloaded(const Song* song, int songID) {
    if (!song || !song->metadata()) { return false; }
    auto pathOpt = song->path();
    if (!pathOpt.has_value()) { return false; }

    if (asp::fs::exists(pathOpt.value())) { return true; }

    if (songID < 0) {
        std::string full = CCFileUtils::get()->fullPathForFilename(pathOpt.value().string().c_str(), false);
        if (!full.empty() && asp::fs::exists(asp::fs::Path(full))) { return true; }
    }

    return false;
}

std::vector<const Song*> getDownloadedSongs(Nongs* nongs, int songID) {
    std::vector<const Song*> result;
    if (!nongs) { return result; }

    std::vector<std::string> seenUIDs;
    auto addIfPlayable = [&](const Song* song) {
        if (!isSongDownloaded(song, songID)) { return; }
        const std::string& uid = song->metadata()->uniqueID;
        if (std::find(seenUIDs.begin(), seenUIDs.end(), uid) == seenUIDs.end()) {
            seenUIDs.push_back(uid);
            result.push_back(song);
        }
    };

    addIfPlayable(nongs->defaultSong());
    for (const auto& s : nongs->locals()) { addIfPlayable(s.get()); }
    for (const auto& s : nongs->youtube()) { addIfPlayable(s.get()); }
    for (const auto& s : nongs->hosted()) { addIfPlayable(s.get()); }

    return result;
}

void randomizeSongID(int songID) {
    auto nongsOpt = NongManager::get().getNongs(songID);
    if (!nongsOpt.has_value()) { return; }

    Nongs* nongs = nongsOpt.value();
    auto downloaded = getDownloadedSongs(nongs, songID);

    std::vector<std::string> candidates;
    for (const Song* song : downloaded) {
        const std::string& uid = song->metadata()->uniqueID;
        if (isSongEnabledForRandomizer(songID, uid)) {
            candidates.push_back(uid);
        }
    }

    if (candidates.empty()) { return; }

    const std::string currentUID =
        (nongs->active() && nongs->active()->metadata()) ? nongs->active()->metadata()->uniqueID : "";

    if (candidates.size() == 1) {
        if (candidates[0] == currentUID) { return; }
        g_isRandomizing = true;
        (void)NongManager::get().setActiveSong(songID, candidates[0]);
        g_isRandomizing = false;
        return;
    }

    const bool avoidRepeat = Mod::get()->getSettingValue<bool>("randomize-no-repeat");
    if (avoidRepeat && !currentUID.empty()) {
        std::vector<std::string> filtered;
        filtered.reserve(candidates.size());
        for (const auto& uid : candidates) {
            if (uid != currentUID) { filtered.push_back(uid); }
        }
        if (!filtered.empty()) { candidates = std::move(filtered); }
    }

    static std::mt19937 rng {std::random_device {}()};
    std::uniform_int_distribution<std::size_t> dist(0, candidates.size() - 1);
    const std::string& chosenUID = candidates[dist(rng)];

    g_isRandomizing = true;
    (void)NongManager::get().setActiveSong(songID, chosenUID);
    g_isRandomizing = false;
}

void randomizeLevelSongs(GJGameLevel* level) {
    if (!level) { return; }
    int mainID = 0;
    const auto ids = collectLevelSongIDs(level, mainID);
    for (const int id : ids) { randomizeSongID(id); }
}

class RandomizerPopup : public geode::Popup {
protected:
    int m_songID = 0;
    std::vector<std::string> m_songUIDs;
    std::vector<CCMenuItemToggler*> m_togglers;
    geode::Label* m_countLabel = nullptr;

    void updateCountLabel() {
        if (!m_countLabel) { return; }
        int selected = 0;
        for (const auto& uid : m_songUIDs) {
            if (isSongEnabledForRandomizer(m_songID, uid)) { selected++; }
        }
        m_countLabel->setString(fmt::format("Selected: {} / {}", selected, m_songUIDs.size()).c_str());
    }

    void onToggleSong(CCObject* sender) {
        auto* toggler = static_cast<CCMenuItemToggler*>(sender);
        if (!toggler) { return; }
        const int idx = toggler->getTag();
        if (idx < 0 || static_cast<std::size_t>(idx) >= m_songUIDs.size()) { return; }

        const std::string& uid = m_songUIDs[static_cast<std::size_t>(idx)];
        const bool newState = !isSongEnabledForRandomizer(m_songID, uid);
        setSongEnabledForRandomizer(m_songID, uid, newState);
        this->updateCountLabel();
    }

    void setAllSongs(bool enabled) {
        for (std::size_t i = 0; i < m_songUIDs.size(); ++i) {
            setSongEnabledForRandomizer(m_songID, m_songUIDs[i], enabled);
            if (i < m_togglers.size() && m_togglers[i]) {
                m_togglers[i]->toggle(enabled);
            }
        }
        this->updateCountLabel();
    }

    void onSelectAll(CCObject*) { this->setAllSongs(true); }
    void onSelectNone(CCObject*) { this->setAllSongs(false); }

    bool init(int songID) {
        if (!Popup::init(360.f, 250.f, "GJ_square01.png")) { return false; }
        m_songID = songID;

        const CCSize size = m_mainLayer->getContentSize();

        auto* title = geode::Label::create("Randomizer Songs", "goldFont.fnt");
        title->setScale(0.75f);
        title->setPosition({size.width / 2.f, size.height - 22.f});
        m_mainLayer->addChild(title);

        const float listWidth = 310.f;
        const float listHeight = 155.f;
        const CCPoint listCenter = {size.width / 2.f, size.height / 2.f + 4.f};

        auto* listBg = CCScale9Sprite::create("square02b_001.png");
        listBg->setColor({0, 0, 0});
        listBg->setOpacity(95);
        listBg->setContentSize({listWidth + 8.f, listHeight + 8.f});
        listBg->setPosition(listCenter);
        m_mainLayer->addChild(listBg);

        auto nongsOpt = NongManager::get().getNongs(songID);
        std::vector<const Song*> songs;
        if (nongsOpt.has_value()) {
            songs = getDownloadedSongs(nongsOpt.value(), songID);
        }

        if (songs.empty()) {
            auto* emptyLbl = geode::Label::create("No downloaded songs found.", "bigFont.fnt");
            emptyLbl->setScale(0.45f);
            emptyLbl->setPosition(listCenter);
            m_mainLayer->addChild(emptyLbl);
        } else {
            auto* scroll = ScrollLayer::create({listWidth, listHeight});
            scroll->ignoreAnchorPointForPosition(false);
            scroll->setAnchorPoint({0.5f, 0.5f});
            scroll->setPosition(listCenter);

            const float rowHeight = 36.f;
            const float contentHeight = std::max(listHeight, static_cast<float>(songs.size()) * rowHeight + 4.f);
            scroll->m_contentLayer->setContentSize({listWidth, contentHeight});

            auto* togglesMenu = CCMenu::create();
            togglesMenu->ignoreAnchorPointForPosition(false);
            togglesMenu->setAnchorPoint({0.f, 0.f});
            togglesMenu->setPosition({0.f, 0.f});
            togglesMenu->setContentSize({listWidth, contentHeight});
            scroll->m_contentLayer->addChild(togglesMenu, 2);

            for (std::size_t i = 0; i < songs.size(); ++i) {
                const Song* song = songs[i];
                const std::string uid = song->metadata()->uniqueID;
                const bool enabled = isSongEnabledForRandomizer(songID, uid);
                m_songUIDs.push_back(uid);

                const float rowY = contentHeight - 2.f - (static_cast<float>(i) + 0.5f) * rowHeight;

                auto* rowBg = CCScale9Sprite::create("square02b_001.png");
                rowBg->setColor({0, 0, 0});
                rowBg->setOpacity(75);
                rowBg->setContentSize({listWidth - 6.f, rowHeight - 4.f});
                rowBg->setPosition({listWidth / 2.f, rowY});
                scroll->m_contentLayer->addChild(rowBg, 0);

                std::string songName = song->metadata()->name;
                if (songName.empty()) { songName = "Unknown Song"; }
                std::string artistName = song->metadata()->artist;
                if (artistName.empty()) { artistName = "Unknown Artist"; }

                auto* nameLbl = geode::Label::create(songName, "bigFont.fnt");
                nameLbl->setAnchorPoint({0.f, 0.5f});
                nameLbl->setLimitLabelWidth(listWidth - 64.f, 0.45f, 0.1f);
                nameLbl->setPosition({10.f, rowY + 6.f});
                scroll->m_contentLayer->addChild(nameLbl, 1);

                auto* artistLbl = geode::Label::create(artistName, "goldFont.fnt");
                artistLbl->setAnchorPoint({0.f, 0.5f});
                artistLbl->setLimitLabelWidth(listWidth - 64.f, 0.38f, 0.1f);
                artistLbl->setPosition({10.f, rowY - 7.f});
                scroll->m_contentLayer->addChild(artistLbl, 1);

                auto* offSpr = CCSprite::createWithSpriteFrameName("GJ_checkOff_001.png");
                auto* onSpr = CCSprite::createWithSpriteFrameName("GJ_checkOn_001.png");
                offSpr->setScale(0.75f);
                onSpr->setScale(0.75f);

                auto* toggler = CCMenuItemToggler::create(
                    offSpr, onSpr, this, menu_selector(RandomizerPopup::onToggleSong)
                );
                toggler->setTag(static_cast<int>(i));
                toggler->toggle(enabled);
                toggler->setPosition({listWidth - 22.f, rowY});
                togglesMenu->addChild(toggler);
                m_togglers.push_back(toggler);
            }

            scroll->moveToTop();
            m_mainLayer->addChild(scroll, 1);
        }

        auto* bottomMenu = CCMenu::create();
        bottomMenu->ignoreAnchorPointForPosition(false);
        bottomMenu->setAnchorPoint({0.5f, 0.5f});
        bottomMenu->setContentSize({listWidth, 30.f});
        bottomMenu->setPosition({size.width / 2.f, 22.f});

        auto* allSpr = ButtonSprite::create("All", "goldFont.fnt", "GJ_button_01.png", 0.65f);
        auto* allBtn = CCMenuItemSpriteExtra::create(allSpr, this, menu_selector(RandomizerPopup::onSelectAll));
        allBtn->setPosition({36.f, 15.f});
        bottomMenu->addChild(allBtn);

        auto* noneSpr = ButtonSprite::create("None", "goldFont.fnt", "GJ_button_06.png", 0.65f);
        auto* noneBtn = CCMenuItemSpriteExtra::create(noneSpr, this, menu_selector(RandomizerPopup::onSelectNone));
        noneBtn->setPosition({listWidth - 38.f, 15.f});
        bottomMenu->addChild(noneBtn);

        m_mainLayer->addChild(bottomMenu, 2);

        m_countLabel = geode::Label::create("", "chatFont.fnt");
        m_countLabel->setScale(0.85f);
        m_countLabel->setPosition({size.width / 2.f, 22.f});
        m_mainLayer->addChild(m_countLabel, 2);
        this->updateCountLabel();

        handleTouchPriority(this);
        return true;
    }

public:
    static RandomizerPopup* create(int songID) {
        auto* ret = new RandomizerPopup();
        if (ret->init(songID)) {
            ret->autorelease();
            return ret;
        }
        CC_SAFE_DELETE(ret);
        return nullptr;
    }
};

}  // namespace

void openRandomizerPopup(int songID, int zOrder) {
    if (auto* popup = RandomizerPopup::create(songID)) {
        popup->setZOrder(zOrder);
        popup->show();
    }
}

}  // namespace jukebox

class $modify(JBPauseLayer, PauseLayer) {
    struct Fields {
        bool songChanged = false;
        bool buttonAdded = false;
        int initialStartOffset = 0;
    };

    static void onModify(auto& self) {
        (void)self.setHookPriority("PauseLayer::customSetup", -100);
    }

    void addJukeboxButton() {
        if (m_fields->buttonAdded) { return; }
        m_fields->buttonAdded = true;

        CCSprite* spr = CCSprite::createWithSpriteFrameName("JB_PinDisc.png"_spr);
        if (!spr) { spr = CCSprite::createWithSpriteFrameName("GJ_musicOnBtn_001.png"); }
        if (spr) {
            const float maxDim = std::max(spr->getContentSize().width, spr->getContentSize().height);
            if (maxDim > 0.f) { spr->setScale(26.f / maxDim); }
        }

        auto* btn = CCMenuItemSpriteExtra::create(spr, this, menu_selector(JBPauseLayer::onOpenJukebox));
        btn->setID("jukebox-pause-button"_spr);

        if (auto* targetMenu = findRightPauseMenu(this)) {
            targetMenu->addChild(btn);
            if (targetMenu->getLayout()) {
                targetMenu->updateLayout();
            } else {
                float x = 0.f;
                float minY = 0.f;
                bool hasOther = false;
                if (auto* children = targetMenu->getChildren()) {
                    for (unsigned int i = 0; i < children->count(); ++i) {
                        auto* child = static_cast<CCNode*>(children->objectAtIndex(i));
                        if (!child || child == btn) { continue; }
                        if (!hasOther || child->getPositionY() < minY) {
                            minY = child->getPositionY();
                            x = child->getPositionX();
                            hasOther = true;
                        }
                    }
                }
                if (hasOther) {
                    btn->setPosition({x, minY - 34.f});
                }
            }
        } else {
            const auto winSize = CCDirector::get()->getWinSize();
            auto* menu = CCMenu::create();
            menu->setID("jukebox-pause-menu"_spr);
            menu->setPosition({winSize.width - 36.f, winSize.height - 105.f});
            menu->addChild(btn);

            CCNode* parentNode = this;
            if (auto* centerMenu = this->getChildByIDRecursive("center-button-menu")) {
                if (centerMenu->getParent()) { parentNode = centerMenu->getParent(); }
            }
            parentNode->addChild(menu, 10);
        }
    }

    void customSetup() {
        PauseLayer::customSetup();

        auto* playLayer = PlayLayer::get();
        if (!playLayer || !playLayer->m_level) { return; }

        int mainID = 0;
        collectLevelSongIDs(playLayer->m_level, mainID);
        if (auto nongsOpt = NongManager::get().getNongs(mainID); nongsOpt.has_value()) {
            if (const Song* active = nongsOpt.value()->active(); active && active->metadata()) {
                m_fields->initialStartOffset = active->metadata()->startOffset;
            }
        }

        if (findRightPauseMenu(this)) {
            this->addJukeboxButton();
        } else {
            geode::queueInMainThread([self = Ref(this)] {
                if (self && self->getParent()) {
                    self->addJukeboxButton();
                }
            });
        }

        this->addEventListener(
            "pause-song-state"_spr, event::SongStateChanged(), [this](const event::SongStateChangedData&) {
                if (!g_isRandomizing) {
                    m_fields->songChanged = true;
                    g_manualSongSelected = true;
                }
                return ListenerResult::Propagate;
            }
        );
    }

    void onOpenJukebox(CCObject*) {
        auto* playLayer = PlayLayer::get();
        if (!playLayer || !playLayer->m_level) { return; }

        int mainID = 0;
        auto ids = collectLevelSongIDs(playLayer->m_level, mainID);
        if (ids.empty()) { return; }

        std::optional<int> levelID = std::nullopt;
        if (const int rawLevelID = playLayer->m_level->m_levelID.value(); rawLevelID > 0) {
            levelID = rawLevelID;
        }

        auto* layer = NongDropdownLayer::create(std::move(ids), nullptr, mainID, levelID);
        if (!layer) { return; }

        layer->setZOrder(106);
        layer->show();
    }

    void onResume(CCObject* sender) {
        const bool shouldReload = m_fields->songChanged;
        const int initialOffset = m_fields->initialStartOffset;
        m_fields->songChanged = false;

        auto* playLayer = PlayLayer::get();
        int curMs = 0;
        bool canReload = false;

        if (shouldReload && playLayer && playLayer->m_level) {
            const bool practiceSync = GameManager::get()->getGameVariable("0125");
            if (!playLayer->m_isPracticeMode || practiceSync) {
                curMs = static_cast<int>(FMODAudioEngine::get()->getMusicTimeMS(0));
                canReload = true;
            }
        }

        PauseLayer::onResume(sender);

        if (canReload && PlayLayer::get()) {
            const int baseMs = std::max(0, curMs - initialOffset);
            jukebox::getPendingMusicStartMs() = baseMs;
            playLayer->startMusic();

            if (auto& pending = jukebox::getPendingMusicStartMs(); pending.has_value()) {
                const int targetMs = pending.value();
                pending = std::nullopt;
                FMODAudioEngine::get()->setMusicTimeMS(static_cast<unsigned int>(targetMs), true, 0);
            }
        }
    }
};

class $modify(JBPlayLayer, PlayLayer) {
    struct Fields {
        int attemptsSinceSwitch = 0;
        bool hasStarted = false;
    };

    void resetLevel() {
        const bool randomizeEnabled = Mod::get()->getSettingValue<bool>("randomize-songs");
        const int n = std::clamp(
            static_cast<int>(Mod::get()->getSettingValue<int64_t>("randomize-attempts")), 1, 1000
        );

        if (g_manualSongSelected) {
            g_manualSongSelected = false;
            m_fields->hasStarted = true;
            m_fields->attemptsSinceSwitch = 1;
        } else if (!m_fields->hasStarted) {
            m_fields->hasStarted = true;
            m_fields->attemptsSinceSwitch = 1;
        } else {
            if (randomizeEnabled && m_fields->attemptsSinceSwitch >= n) {
                randomizeLevelSongs(this->m_level);
                m_fields->attemptsSinceSwitch = 1;
            } else {
                m_fields->attemptsSinceSwitch++;
            }
        }

        PlayLayer::resetLevel();
    }
};
