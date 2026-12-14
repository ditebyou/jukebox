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

void randomizeSongID(int songID) {
    auto nongsOpt = NongManager::get().getNongs(songID);
    if (!nongsOpt.has_value()) { return; }

    Nongs* nongs = nongsOpt.value();
    std::vector<std::string> candidates;

    auto addIfPlayable = [&](const Song* song) {
        if (!isSongDownloaded(song, songID)) { return; }
        const std::string& uid = song->metadata()->uniqueID;
        if (std::find(candidates.begin(), candidates.end(), uid) == candidates.end()) {
            candidates.push_back(uid);
        }
    };

    addIfPlayable(nongs->defaultSong());
    for (const auto& s : nongs->locals()) { addIfPlayable(s.get()); }
    for (const auto& s : nongs->youtube()) { addIfPlayable(s.get()); }
    for (const auto& s : nongs->hosted()) { addIfPlayable(s.get()); }

    if (candidates.size() <= 1) { return; }

    const bool avoidRepeat = Mod::get()->getSettingValue<bool>("randomize-no-repeat");
    if (avoidRepeat && nongs->active() && nongs->active()->metadata()) {
        const std::string currentUID = nongs->active()->metadata()->uniqueID;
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

}  // namespace
}  // namespace jukebox

class $modify(JBPauseLayer, PauseLayer) {
    struct Fields {
        bool songChanged = false;
        int initialStartOffset = 0;
    };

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

        CCSprite* spr = CCSprite::createWithSpriteFrameName("JB_PinDisc.png"_spr);
        if (!spr) { spr = CCSprite::createWithSpriteFrameName("GJ_musicOnBtn_001.png"); }
        if (spr) {
            const float maxDim = std::max(spr->getContentSize().width, spr->getContentSize().height);
            if (maxDim > 0.f) { spr->setScale(34.f / maxDim); }
        }

        auto* btn = CCMenuItemSpriteExtra::create(spr, this, menu_selector(JBPauseLayer::onOpenJukebox));
        btn->setID("jukebox-pause-button"_spr);

        if (auto* leftMenu = this->getChildByID("left-button-menu")) {
            leftMenu->addChild(btn);
            leftMenu->updateLayout();
        } else {
            const auto winSize = CCDirector::get()->getWinSize();
            auto* menu = CCMenu::create();
            menu->setID("jukebox-pause-menu"_spr);
            menu->setPosition({36.f, winSize.height / 2.f});
            menu->addChild(btn);
            this->addChild(menu, 10);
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
