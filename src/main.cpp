#include <Geode/Geode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GameManager.hpp>
#include <Geode/modify/CCDisplayLinkDirector.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>

#ifdef GEODE_IS_MACOS
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <pthread/qos.h>
#endif

using namespace geode::prelude;

// ---------------------------------------------------------------------------
// macOS timer precision. By default macOS may batch ("coalesce") timers and
// put the app into App Nap to save power, which makes the game's frame timer
// fire unevenly. Telling the system the app is latency-critical turns that
// off, the same way audio and game apps do. Written with the plain Objective-C
// runtime calls so the mod needs no Objective-C source file.
// ---------------------------------------------------------------------------
#ifdef GEODE_IS_MACOS
namespace {
    id g_latencyActivity = nullptr;

    void setLatencyCritical(bool on) {
        Class processInfoClass = (Class)objc_getClass("NSProcessInfo");
        if (!processInfoClass) return;
        id processInfo = reinterpret_cast<id (*)(Class, SEL)>(objc_msgSend)(
            processInfoClass, sel_registerName("processInfo")
        );
        if (!processInfo) return;

        if (on && !g_latencyActivity) {
            // NSActivityUserInitiatedAllowingIdleSystemSleep | NSActivityLatencyCritical
            constexpr unsigned long long options = 0x00EFFFFFULL | 0xFF00000000ULL;
            id reason = reinterpret_cast<id (*)(Class, SEL, char const*)>(objc_msgSend)(
                (Class)objc_getClass("NSString"), sel_registerName("stringWithUTF8String:"),
                "FPS bypass frame pacing"
            );
            id activity = reinterpret_cast<id (*)(id, SEL, unsigned long long, id)>(objc_msgSend)(
                processInfo, sel_registerName("beginActivityWithOptions:reason:"), options, reason
            );
            if (activity) {
                g_latencyActivity = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(
                    activity, sel_registerName("retain")
                );
            }
            // Run the game's main thread at the highest normal priority.
            pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        }
        else if (!on && g_latencyActivity) {
            reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(
                processInfo, sel_registerName("endActivity:"), g_latencyActivity
            );
            reinterpret_cast<void (*)(id, SEL)>(objc_msgSend)(
                g_latencyActivity, sel_registerName("release")
            );
            g_latencyActivity = nullptr;
        }
    }
}
#endif

// ---------------------------------------------------------------------------
// Settings, cached so the per-frame hooks never look them up.
// ---------------------------------------------------------------------------
namespace {
    bool g_fpsOn = true;
    int g_fps = 240;
    bool g_autoFps = true;
    bool g_tpsOn = true;
    int g_tps = 480;
    bool g_autoTps = true;

    // TPS bypass state.
    bool g_inStep = false;         // true while we run one of our own physics ticks
    bool g_lastStep = true;        // true on the last tick of the current frame
    bool g_hookChecked = false;    // have we confirmed getModifiedDelta is reachable?
    bool g_hookSeen = false;
    bool g_tpsUnsupported = false; // set if the game build inlines getModifiedDelta
    float g_skippedVisibilityDt = 0.f;

    // Never simulate more than this much real time in one frame. After a big
    // lag spike the game slows down for a moment instead of freezing while it
    // tries to catch up thousands of ticks.
    constexpr double MAX_CATCH_UP_SECONDS = 1.0 / 20.0;

    // Frame pacing. The game's own frame timer on macOS is uneven (a 750 FPS
    // target gave 700-1000+), so we ask it to tick faster than the target and
    // let our own clock decide which ticks actually draw a frame.
    using Clock = std::chrono::steady_clock;
    bool g_pacing = false;
    Clock::time_point g_nextFrame{};
    constexpr int MAX_PACED_FPS = 1000;

    // Auto FPS: the frame rate we actually pace to. Starts at the target and
    // is lowered to what the Mac can hold steadily, then retried upward now
    // and then in case things got lighter.
    int g_effFps = 240;
    Clock::time_point g_windowStart{};
    Clock::time_point g_lastFrameTime{};
    Clock::time_point g_lastChange{};
    int g_windowFrames = 0;
    int g_missedWindows = 0;
    bool g_windowHadGap = false;

    int pacedTarget() {
        return std::clamp(g_fps, 1, MAX_PACED_FPS);
    }

    // Auto TPS: a whole multiple of the frame rate, so every frame gets the
    // same number of physics ticks. With 480 TPS at 500 FPS, for example, one
    // frame in 25 would get no tick at all, which shows up as a stutter.
    int effectiveTps() {
        if (!g_autoTps || !g_pacing) return g_tps;
        int const fps = std::max(g_autoFps ? g_effFps : pacedTarget(), 1);
        int const perFrame = std::max(1, static_cast<int>(std::lround(
            static_cast<double>(g_tps) / static_cast<double>(fps)
        )));
        int tps = fps * perFrame;
        while (tps > 10000 && perFrame > 1) tps -= fps;
        return std::max(tps, 1);
    }

    void resetAutoFps() {
        auto const now = Clock::now();
        g_effFps = pacedTarget();
        g_windowStart = now;
        g_lastFrameTime = now;
        g_lastChange = now;
        g_windowFrames = 0;
        g_missedWindows = 0;
        g_windowHadGap = false;
    }

    // Called once per drawn frame. Every second, compare frames drawn with
    // frames wanted.
    void trackAutoFps(Clock::time_point now) {
        using namespace std::chrono;
        if (now - g_lastFrameTime > milliseconds(100)) g_windowHadGap = true;
        g_lastFrameTime = now;
        ++g_windowFrames;

        auto const elapsed = duration<double>(now - g_windowStart).count();
        if (elapsed < 1.0) return;

        double const achieved = g_windowFrames / elapsed;
        bool const usable = !g_windowHadGap; // skip loading screens, window hidden, etc.
        g_windowStart = now;
        g_windowFrames = 0;
        g_windowHadGap = false;
        if (!usable || !g_autoFps) return;

        int const target = pacedTarget();
        if (achieved < 0.93 * g_effFps) {
            // Two short seconds in a row: settle a bit below what we reached.
            if (++g_missedWindows >= 2) {
                int const lowered = std::max(60, static_cast<int>(achieved * 0.95) / 10 * 10);
                if (lowered < g_effFps) {
                    g_effFps = lowered;
                    log::info("Auto FPS: lowered to {} (reached {:.0f})", g_effFps, achieved);
                }
                g_missedWindows = 0;
                g_lastChange = now;
            }
        }
        else {
            g_missedWindows = 0;
            // Holding steady below the target: try 10% higher every 10 seconds.
            if (g_effFps < target && now - g_lastChange > seconds(10)) {
                g_effFps = std::min(target, g_effFps + std::max(10, g_effFps / 10));
                g_lastChange = now;
            }
        }
    }

    void applyFPS() {
        auto gm = GameManager::get();
        if (!gm) return;

        if (g_fpsOn) {
#ifdef GEODE_IS_MACOS
            // macOS paces frames to the display (60Hz here) unless V-Sync is off
            // and the game uses its timer-based loop.
            PlatformToolbox::toggleVerticalSync(false);
            PlatformToolbox::toggleForceTimer(true);
            setLatencyCritical(true);
#endif
            int fps = g_fps;
#ifdef GEODE_IS_IOS
            // iOS draws through the screen's display link, which can't go past
            // the screen's refresh rate (60Hz, or 120Hz on ProMotion screens).
            fps = std::min(fps, 120);
#endif
#ifdef GEODE_IS_IOS
            g_pacing = false;
            CCDirector::get()->setAnimationInterval(1.0 / static_cast<double>(fps));
#else
            g_pacing = true;
            g_nextFrame = Clock::now();
            resetAutoFps();
            // Tick at least 1000 times a second and at least twice per target
            // frame, so a frame is never late by more than about 1 ms.
            // Asking for much more than 2000 ticks makes the macOS timer
            // misbehave (a 5010 target gave an unsteady ~500), so cap it.
            double const tickRate = std::clamp(2.0 * fps, 1000.0, 2000.0);
            CCDirector::get()->setAnimationInterval(1.0 / tickRate);
#endif
        }
        else {
            g_pacing = false;
#ifdef GEODE_IS_MACOS
            PlatformToolbox::toggleVerticalSync(gm->m_vsyncEnabled);
            setLatencyCritical(false);
#endif
            // Let the game put back its own frame rate setting.
            gm->updateCustomFPS();
        }
    }

    template <class T>
    void bindSetting(char const* key, T& target, void (*onChange)() = nullptr) {
        using Stored = std::conditional_t<std::is_same_v<T, bool>, bool, int64_t>;
        target = static_cast<T>(Mod::get()->getSettingValue<Stored>(key));
        listenForSettingChanges<Stored>(key, [&target, onChange](Stored value) {
            target = static_cast<T>(value);
            if (onChange) onChange();
        });
    }
}

$on_mod(Loaded) {
    bindSetting("fps-enabled", g_fpsOn, applyFPS);
    bindSetting("fps", g_fps, applyFPS);
    bindSetting("auto-fps", g_autoFps, applyFPS);
    bindSetting("tps-enabled", g_tpsOn);
    bindSetting("tps", g_tps);
    bindSetting("auto-tps", g_autoTps);
}

// Apply the frame rate once the game is fully up.
$on_game(Loaded) {
    applyFPS();
}

// ---------------------------------------------------------------------------
// FPS bypass: the game resets the frame rate from its own settings in
// updateCustomFPS (startup, graphics options). Put ours back right after.
// ---------------------------------------------------------------------------
class $modify(FTBGameManager, GameManager) {
    void updateCustomFPS() {
        GameManager::updateCustomFPS();
        if (g_fpsOn) applyFPS();
    }
};

// Only let a frame through when our clock says it's due. Ticks that arrive
// more than 2 ms early are skipped (another tick comes within about 1 ms);
// ticks that arrive closer to the deadline wait out the rest precisely, so a
// slightly late timer tick can't make a frame late.
class $modify(FTBDirector, CCDisplayLinkDirector) {
    void mainLoop() {
        if (!g_pacing) {
            CCDisplayLinkDirector::mainLoop();
            return;
        }

        // The game's timer can't tick faster than about 1000 times a second,
        // so above that we simply draw on every tick.
        int const fps = std::clamp(g_autoFps ? g_effFps : g_fps, 1, MAX_PACED_FPS);
        auto const frame = std::chrono::duration_cast<Clock::duration>(
            std::chrono::duration<double>(1.0 / static_cast<double>(fps))
        );
        auto now = Clock::now();
        if (now < g_nextFrame) {
            if (g_nextFrame - now > std::chrono::microseconds(2000)) return;
            while (Clock::now() < g_nextFrame) std::this_thread::yield();
            now = Clock::now();
        }

        g_nextFrame += frame;
        // If we've fallen more than a frame behind (the Mac can't keep up with
        // the target), start counting from now instead of rushing to catch up.
        if (now - g_nextFrame > frame) g_nextFrame = now;

        trackAutoFps(now);
        CCDisplayLinkDirector::mainLoop();
    }
};

// ---------------------------------------------------------------------------
// TPS bypass
//
// Normally GJBaseGameLayer::update takes the frame time, rounds it to whole
// 1/240 s ticks in getModifiedDelta, and runs that many ticks.
//
// Instead we keep our own clock, work out how many 1/TPS ticks fit into the
// time that has passed, and call the game's update once per tick with exactly
// 1/TPS. getModifiedDelta is told to pass that value through untouched. With a
// delta below 1/120 s the game runs exactly one physics step, so each call is
// one tick at our rate.
// ---------------------------------------------------------------------------
class $modify(FTBGameLayer, GJBaseGameLayer) {
    struct Fields {
        double m_clock = 0.0;
    };

    double getModifiedDelta(float dt) {
        if (g_inStep) {
            g_hookSeen = true;
            return static_cast<double>(dt);
        }
        return GJBaseGameLayer::getModifiedDelta(dt);
    }

    void update(float dt) {
        auto fields = m_fields.self();

        // Fall back to the normal game when off, unsupported, or while the
        // game is holding still after unpausing.
        if (!g_tpsOn || g_tpsUnsupported || m_resumeTimer > 0) {
            fields->m_clock = 0.0;
            GJBaseGameLayer::update(dt);
            return;
        }

        double const tickTime = 1.0 / static_cast<double>(std::max(effectiveTps(), 1));

        fields->m_clock = std::min(fields->m_clock + dt, MAX_CATCH_UP_SECONDS);
        // With Auto TPS each frame should hold a whole number of ticks, so
        // round instead of rounding down: tiny timing jitter then doesn't flip
        // a frame between n-1 and n+1 ticks. The leftover (which can be a
        // little negative) carries into the next frame, so no time is lost.
        double const exactTicks = fields->m_clock / tickTime;
        int const ticks = static_cast<int>(
            (g_autoTps && g_pacing) ? std::lround(exactTicks) : std::floor(exactTicks)
        );
        if (ticks <= 0) {
            // Frame rate is higher than the tick rate: nothing to simulate yet.
            return;
        }
        fields->m_clock -= ticks * tickTime;

        // Time warp slows physics by shrinking each tick, like the game does.
        float const tickDt =
            static_cast<float>(tickTime) * std::min(m_gameState.m_timeWarp, 1.f);

        // Start each frame with no leftover from the game's own rounding.
        m_extraDelta = 0.0;

        for (int i = 0; i < ticks; ++i) {
            g_lastStep = (i == ticks - 1);
            g_inStep = true;
            g_hookSeen = false;
            GJBaseGameLayer::update(tickDt);
            g_inStep = false;

            if (!g_hookChecked) {
                g_hookChecked = true;
                if (!g_hookSeen) {
                    // This game build doesn't call getModifiedDelta from update,
                    // so the bypass can't work. Go back to the normal game.
                    g_tpsUnsupported = true;
                    log::warn("getModifiedDelta was not called from update; TPS bypass disabled");
                    Loader::get()->queueInMainThread([] {
                        Notification::create(
                            "TPS Bypass doesn't work on this game version. Using normal 240 TPS.",
                            NotificationIcon::Warning
                        )->show();
                    });
                    break;
                }
            }
        }

        g_lastStep = true;
        m_extraDelta = 0.0;
    }
};

// ---------------------------------------------------------------------------
// Object visibility is the most expensive part of an update and only matters
// for the frame that gets drawn, so only run it on the last tick of a frame.
// The skipped time is added on, so anything timed by it stays in step.
// ---------------------------------------------------------------------------
class $modify(FTBPlayLayer, PlayLayer) {
    void updateVisibility(float dt) {
        if (g_inStep && !g_lastStep) {
            g_skippedVisibilityDt += dt;
            return;
        }
        float const total = dt + g_skippedVisibilityDt;
        g_skippedVisibilityDt = 0.f;
        PlayLayer::updateVisibility(total);
    }
};
