#include <Geode/Geode.hpp>
#include <Geode/modify/EditLevelLayer.hpp>
#include <Geode/modify/EndLevelLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/LevelInfoLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include "net.hpp"
#include "protocol.hpp"

using namespace geode::prelude;

// Full-screen loading screen, shown while the script searches for a path.
// It sits above everything and swallows touches, except for its own Cancel button.
class AIOverlay : public CCLayerColor {
public:
    enum class Mode { Waiting, Search, Done, Failed };

    static AIOverlay* create() {
        auto ret = new AIOverlay();
        if (ret && ret->setup()) {
            ret->autorelease();
            return ret;
        }
        CC_SAFE_DELETE(ret);
        return nullptr;
    }

    void show(Mode mode, float percent) {
        if (m_shown && mode == m_mode && std::abs(percent - m_percent) < 0.05f) return;
        m_shown = true;
        m_mode = mode;
        m_percent = percent;

        float fraction = std::clamp(percent, 0.f, 100.f) / 100.f;
        m_fill->setContentSize({m_barWidth * fraction, BAR_HEIGHT});
        m_fill->setColor(mode == Mode::Failed ? ccColor3B{235, 90, 90} : ccColor3B{90, 220, 120});

        char text[32];
        std::snprintf(text, sizeof(text), "%.0f%%", std::clamp(percent, 0.f, 100.f));
        switch (mode) {
            case Mode::Waiting:
                m_title->setString("Waiting for the bot...");
                m_detail->setString("Start gd_bot.py on this PC");
                break;
            case Mode::Search:
                m_title->setString("Calculating route...");
                m_detail->setString(text);
                break;
            case Mode::Done:
                m_title->setString("Done!");
                m_detail->setString("Starting the level");
                break;
            case Mode::Failed:
                m_title->setString("No route found");
                m_detail->setString("Restart gd_bot.py with --ticks 2");
                break;
        }
        m_cancel->setVisible(mode != Mode::Done);
    }

    bool ccTouchBegan(CCTouch* touch, CCEvent*) override {
        if (m_cancel->isVisible()) {
            auto point = this->convertToNodeSpace(touch->getLocation());
            if (m_cancel->boundingBox().containsPoint(point)) {
                if (auto play = PlayLayer::get()) play->onQuit();
            }
        }
        return true;  // nothing behind the screen should react
    }

    void registerWithTouchDispatcher() override {
        CCDirector::sharedDirector()->getTouchDispatcher()->addTargetedDelegate(this, -9999, true);
    }

private:
    static constexpr float BAR_HEIGHT = 18.f;

    CCLayerColor* m_fill = nullptr;
    CCLabelBMFont* m_title = nullptr;
    CCLabelBMFont* m_detail = nullptr;
    ButtonSprite* m_cancel = nullptr;
    float m_barWidth = 0.f;
    float m_percent = 0.f;
    Mode m_mode = Mode::Waiting;
    bool m_shown = false;

    bool setup() {
        auto size = CCDirector::sharedDirector()->getWinSize();
        if (!CCLayerColor::initWithColor({14, 16, 26, 255}, size.width, size.height)) return false;
        this->setID("gdai-overlay"_spr);
        this->setTouchEnabled(true);

        m_title = CCLabelBMFont::create("", "bigFont.fnt");
        m_title->setScale(0.9f);
        m_title->setPosition({size.width / 2, size.height / 2 + 45.f});
        this->addChild(m_title, 2);

        m_barWidth = std::min(300.f, size.width - 80.f);
        float left = (size.width - m_barWidth) / 2;
        float bottom = size.height / 2 - BAR_HEIGHT / 2;
        auto track = CCLayerColor::create({52, 56, 72, 255}, m_barWidth, BAR_HEIGHT);
        track->setPosition({left, bottom});
        this->addChild(track, 1);
        m_fill = CCLayerColor::create({90, 220, 120, 255}, 1.f, BAR_HEIGHT);
        m_fill->setPosition({left, bottom});
        this->addChild(m_fill, 2);

        m_detail = CCLabelBMFont::create("", "goldFont.fnt");
        m_detail->setScale(0.7f);
        m_detail->setPosition({size.width / 2, size.height / 2 - 35.f});
        this->addChild(m_detail, 2);

        m_cancel = ButtonSprite::create("Cancel");
        m_cancel->setScale(0.7f);
        m_cancel->setPosition({size.width / 2, size.height / 2 - 95.f});
        this->addChild(m_cancel, 2);

        show(Mode::Waiting, 0.f);
        return true;
    }
};

namespace {
    constexpr int REPLY_TIMEOUT_MS = 3000;
    constexpr std::size_t MAX_OBJECTS = 600;

    struct Bridge {
        gdai::Server server;
        gdai::Packet packet;
        std::vector<GameObject*> objects;  // gameplay objects of the current level
        std::vector<gdai::ObjectState> visible;
        std::uint32_t attempt = 0;
        std::uint32_t nextTick = 0;
        float appliedSpeed = 1.f;
        bool cacheValid = false;
        bool held = false;       // is the AI holding jump
        bool injecting = false;  // true while we call handleButton ourselves
        bool driving = false;    // AI controls the current attempt
        bool ended = false;      // death / completion already reported
        bool pathRequested = false;  // level was started with the AI button
        gdai::Phase phase = gdai::Phase::Normal;  // what the script said last
        float progress = 0.f;        // search progress in percent
        bool replied = false;        // the script answered since it connected
        bool idle = false;           // the script left this attempt to the player
        bool searchDone = false;     // the search found a path, restart is coming
        bool overlayUp = false;      // loading screen may be on screen
    } g;

    void applySpeed(float speed) {
        if (speed == g.appliedSpeed) return;
        CCDirector::sharedDirector()->getScheduler()->setTimeScale(speed);
        g.appliedSpeed = speed;
    }

    void setJump(GJBaseGameLayer* layer, bool down) {
        if (down == g.held) return;
        g.held = down;
        g.injecting = true;
        layer->handleButton(down, static_cast<int>(PlayerButton::Jump), true);
        g.injecting = false;
    }

    void disconnect(GJBaseGameLayer* layer) {
        g.driving = false;
        g.phase = gdai::Phase::Normal;
        g.replied = false;
        g.idle = false;
        g.searchDone = false;
        g.server.drop();
        if (layer) setJump(layer, false);
        applySpeed(1.f);
        log::info("AI disconnected");
    }

    bool isRelevant(PlayLayer* play, GameObject* object) {
        if (!object || object == play->m_anticheatSpike) return false;
        switch (object->m_objectType) {
            case GameObjectType::Decoration:
            case GameObjectType::SecretCoin:
            case GameObjectType::UserCoin:
            case GameObjectType::Collectible:
            case GameObjectType::EnterEffectObject:
            case GameObjectType::CollisionObject:
                return false;
            case GameObjectType::Modifier: {
                // triggers are modifiers too; only keep the speed portals
                int id = object->m_objectID;
                return id == 200 || id == 201 || id == 202 || id == 203 || id == 1334;
            }
            default:
                return true;
        }
    }

    void rebuildCache(PlayLayer* play) {
        g.objects.clear();
        for (auto object : CCArrayExt<GameObject*>(play->m_objects)) {
            if (isRelevant(play, object)) g.objects.push_back(object);
        }
        g.cacheValid = true;
    }

    void collectVisible(float px, float py) {
        g.visible.clear();
        for (auto object : g.objects) {
            // cheap distance check before asking for the hitbox
            float dx = object->getPositionX() - px;
            if (dx < -600.f || dx > 1000.f) continue;
            if (object->m_isGroupDisabled || object->m_isNoTouch) continue;

            auto const& rect = object->getObjectRect();
            float left = rect.origin.x - px;
            float bottom = rect.origin.y - py;
            float width = rect.size.width;
            float height = rect.size.height;
            if (left > 750.f || left + width < -150.f) continue;
            if (bottom > 400.f || bottom + height < -400.f) continue;

            g.visible.push_back({
                left, bottom, width, height,
                static_cast<std::uint16_t>(object->m_objectType),
                static_cast<std::uint16_t>(object->m_objectID)
            });
        }
        if (g.visible.size() > MAX_OBJECTS) {
            // keep the closest ones
            std::sort(g.visible.begin(), g.visible.end(), [](auto const& a, auto const& b) {
                return std::abs(a.left) < std::abs(b.left);
            });
            g.visible.resize(MAX_OBJECTS);
        }
    }

    std::uint8_t modeOf(PlayerObject* p) {
        if (p->m_isShip) return 1;
        if (p->m_isBall) return 2;
        if (p->m_isBird) return 3;
        if (p->m_isDart) return 4;
        if (p->m_isRobot) return 5;
        if (p->m_isSpider) return 6;
        if (p->m_isSwing) return 7;
        return 0;  // cube
    }

    // One AI decision: send the state, wait for the answer, press or release.
    // The game waits for the reply, so timing is identical no matter how fast the PC is.
    void aiStep(PlayLayer* play) {
        auto player = play->m_player1;
        if (!g.server.connected() || !player || g.idle) return;
        if (g.ended || play->m_hasCompletedLevel || player->m_isDead) return;

        std::uint32_t tick = play->m_gameState.m_currentProgress;
        if (tick < g.nextTick) return;

        if (!g.cacheValid) rebuildCache(play);
        auto pos = player->getPosition();
        collectVisible(pos.x, pos.y);

        bool dual = play->m_gameState.m_isDualMode && play->m_player2;

        gdai::PlayerState s{};
        s.attempt = g.attempt;
        s.tick = tick;
        s.x = pos.x;
        s.y = pos.y;
        s.yVel = static_cast<float>(player->m_yVelocity);
        s.percent = play->getCurrentPercent();
        s.levelLength = play->m_levelLength;
        s.speed = player->m_playerSpeed;
        s.size = player->m_vehicleSize;
        s.mode = modeOf(player);
        s.flags = static_cast<std::uint8_t>(
            (player->m_isUpsideDown ? 1 : 0) |
            (player->m_isOnGround ? 2 : 0) |
            (player->m_isGoingLeft ? 4 : 0) |
            (dual ? 8 : 0) |
            (play->m_isPlatformer ? 16 : 0) |
            (g.held ? 32 : 0)
        );
        s.p2y = dual ? play->m_player2->getPositionY() - pos.y : 0.f;
        g.packet.state(s, g.visible);

        std::uint8_t raw[gdai::REPLY_SIZE];
        gdai::Reply reply{};
        if (!g.server.send(g.packet.bytes.data(), g.packet.bytes.size()) ||
            !g.server.receive(raw, sizeof(raw), REPLY_TIMEOUT_MS) ||
            !gdai::parseReply(raw, reply)) {
            disconnect(play);
            return;
        }

        g.replied = true;
        g.phase = reply.phase;
        g.progress = reply.progress;
        g.nextTick = tick + std::clamp<int>(reply.ticks, 1, 60);

        if (reply.phase == gdai::Phase::Idle || reply.phase == gdai::Phase::Failed) {
            // hands off until the next attempt (the player plays, or the loading screen explains)
            g.idle = true;
            g.driving = false;
            setJump(play, false);
            applySpeed(1.f);
            return;
        }
        applySpeed(std::clamp(reply.speed, 0.1f, 10.f));
        g.driving = true;
        setJump(play, reply.jump);
    }

    void report(gdai::Msg type, std::uint32_t attempt, float x, float percent) {
        if (!g.server.connected()) return;
        g.packet.end(type, attempt, x, percent);
        if (!g.server.send(g.packet.bytes.data(), g.packet.bytes.size())) {
            disconnect(PlayLayer::get());
        }
    }

    void sendLevel(PlayLayer* play) {
        auto level = play->m_level;
        if (!g.server.connected() || !level) return;
        std::string name = level->m_levelName;
        std::string data = level->m_levelString;
        g.packet.level(
            g.pathRequested,
            static_cast<std::int32_t>(level->m_levelID.value()),
            static_cast<std::uint32_t>(std::hash<std::string>{}(data)),
            name
        );
        if (!g.server.send(g.packet.bytes.data(), g.packet.bytes.size())) disconnect(play);
    }

    // the "AI Path" button on level pages
    void addAIButton(CCNode* page, CCPoint position, SEL_MenuHandler callback) {
        auto sprite = ButtonSprite::create("AI Path");
        sprite->setScale(0.65f);
        auto button = CCMenuItemSpriteExtra::create(sprite, page, callback);
        button->setPosition(position);
        auto menu = CCMenu::create();
        menu->setPosition({0.f, 0.f});
        menu->addChild(button);
        page->addChild(menu, 10);
    }

    void requestPath() {
        g.pathRequested = true;
        g.phase = gdai::Phase::Normal;
        g.replied = false;
        g.searchDone = false;
    }

    // ---- loading screen
    AIOverlay* findOverlay(CCNode* parent) {
        return parent ? static_cast<AIOverlay*>(parent->getChildByID("gdai-overlay"_spr)) : nullptr;
    }

    void showOverlay(PlayLayer* play, AIOverlay::Mode mode, float percent) {
        auto parent = play->getParent();
        if (!parent) return;
        auto overlay = findOverlay(parent);
        if (!overlay) {
            overlay = AIOverlay::create();
            if (!overlay) return;
            parent->addChild(overlay, 9999);
        }
        overlay->show(mode, percent);
        g.overlayUp = true;
    }

    void hideOverlay(PlayLayer* play) {
        g.overlayUp = false;
        if (!play) return;
        if (auto overlay = findOverlay(play->getParent())) overlay->removeFromParentAndCleanup(true);
    }

    // decides every frame whether the loading screen should be up, and what it says
    void refreshOverlay(PlayLayer* play) {
        if (!g.pathRequested) {
            if (g.overlayUp) hideOverlay(play);
            return;
        }
        if (g.searchDone) return showOverlay(play, AIOverlay::Mode::Done, 100.f);
        if (!g.server.connected()) return showOverlay(play, AIOverlay::Mode::Waiting, 0.f);
        if (!g.replied) return showOverlay(play, AIOverlay::Mode::Search, 0.f);
        switch (g.phase) {
            case gdai::Phase::Search: return showOverlay(play, AIOverlay::Mode::Search, g.progress);
            case gdai::Phase::Failed: return showOverlay(play, AIOverlay::Mode::Failed, g.progress);
            default: if (g.overlayUp) hideOverlay(play);
        }
    }
}

class $modify(AIGameLayer, GJBaseGameLayer) {
    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
        if (isHalfTick) return;
        auto play = PlayLayer::get();
        if (play && static_cast<GJBaseGameLayer*>(play) == this) aiStep(play);
    }

    void handleButton(bool down, int button, bool isPlayer1) {
        // ignore your own jump clicks while the AI is playing, so they don't fight
        bool jump = button == static_cast<int>(PlayerButton::Jump);
        if (jump && g.driving && !g.injecting && g.server.connected()) return;
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }
};

class $modify(AIPlayLayer, PlayLayer) {
    struct Fields {
        ~Fields() {
            g.driving = false;
            g.cacheValid = false;
            g.phase = gdai::Phase::Normal;
            g.idle = false;
            g.searchDone = false;
            g.overlayUp = false;
            applySpeed(1.f);
        }
    };

    void postUpdate(float dt) {
        PlayLayer::postUpdate(dt);
        m_fields.self();  // creates Fields so its destructor runs when the level closes
        if (g.server.poll()) {
            log::info("AI connected");
            g.replied = false;
            sendLevel(this);
            if (g.pathRequested) {
                // start the attempt over, so the script sees it from the first tick
                this->resetLevel();
            } else {
                Notification::create("AI connected", NotificationIcon::Success)->show();
            }
        }
        refreshOverlay(this);
    }

    void resetLevel() {
        g.driving = false;
        g.idle = false;
        PlayLayer::resetLevel();
        if (!g.server.listening() && !g.server.listen(gdai::PORT)) {
            log::error("Could not open port {}", gdai::PORT);
        }
        g.attempt++;
        g.nextTick = 0;
        g.ended = false;
        g.cacheValid = false;
        setJump(this, false);
        sendLevel(this);
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        auto attempt = g.attempt;
        float x = m_player1 ? m_player1->getPositionX() : 0.f;
        float percent = this->getCurrentPercent();

        PlayLayer::destroyPlayer(player, object);

        if (object == m_anticheatSpike) return;
        bool resetInstantly = g.attempt != attempt;  // instant-respawn mods
        bool dead = resetInstantly || (player && player->m_isDead);
        if (!dead || (!resetInstantly && g.ended)) return;
        if (!resetInstantly) {
            g.ended = true;
            g.driving = false;
        }
        report(gdai::Msg::Death, attempt, x, percent);
    }

    void levelComplete() {
        // finishing the level while searching means the path is found. Back to normal speed so
        // "Done!" stays readable (the delay below runs on game time).
        if (!g.ended && g.pathRequested && g.phase == gdai::Phase::Search) {
            g.searchDone = true;
            applySpeed(1.f);
        }
        PlayLayer::levelComplete();

        if (g.ended) return;
        g.ended = true;
        g.driving = false;
        report(gdai::Msg::Complete, g.attempt, m_player1 ? m_player1->getPositionX() : 0.f, 100.f);
    }

    void onQuit() {
        if (g.server.connected()) disconnect(this);
        g.objects.clear();
        g.cacheValid = false;
        g.pathRequested = false;
        g.searchDone = false;
        g.phase = gdai::Phase::Normal;
        hideOverlay(this);
        PlayLayer::onQuit();
    }
};

// online and saved levels
class $modify(AILevelInfoLayer, LevelInfoLayer) {
    bool init(GJGameLevel* level, bool challenge) {
        if (!LevelInfoLayer::init(level, challenge)) return false;
        g.pathRequested = false;
        auto size = CCDirector::sharedDirector()->getWinSize();
        addAIButton(this, {size.width / 2 + 105.f, size.height / 2 + 55.f},
            menu_selector(AILevelInfoLayer::onAIPath));
        return true;
    }

    void onAIPath(CCObject* sender) {
        if (!m_level || std::string(m_level->m_levelString).empty()) {
            Notification::create("Wait for the level to download", NotificationIcon::Warning)->show();
            return;
        }
        requestPath();
        this->onPlay(sender);
    }
};

// your own created levels
class $modify(AIEditLevelLayer, EditLevelLayer) {
    bool init(GJGameLevel* level) {
        if (!EditLevelLayer::init(level)) return false;
        g.pathRequested = false;
        auto size = CCDirector::sharedDirector()->getWinSize();
        addAIButton(this, {60.f, size.height / 2}, menu_selector(AIEditLevelLayer::onAIPath));
        return true;
    }

    void onAIPath(CCObject* sender) {
        requestPath();
        this->onPlay(sender);
    }
};

// after the AI beats the level, press replay so training continues; after a path search,
// press replay once "Done!" has been seen so the bot plays the path
class $modify(AIEndLevelLayer, EndLevelLayer) {
    void showLayer(bool instant) {
        EndLevelLayer::showLayer(instant);
        if (!g.server.connected()) return;
        // a finished path is shown normally, and in hands-off mode the player is in charge
        if (!g.searchDone && (g.phase == gdai::Phase::Play || g.phase == gdai::Phase::Idle ||
                              g.phase == gdai::Phase::Failed)) return;
        this->runAction(CCSequence::create(
            CCDelayTime::create(g.searchDone ? 1.5f : 2.f),
            CCCallFunc::create(this, callfunc_selector(AIEndLevelLayer::autoReplay)),
            nullptr
        ));
    }

    void autoReplay() {
        if (g.searchDone) {
            g.searchDone = false;
            g.phase = gdai::Phase::Play;  // until the script's first answer says otherwise
            hideOverlay(PlayLayer::get());
        }
        this->onReplay(nullptr);
    }
};
