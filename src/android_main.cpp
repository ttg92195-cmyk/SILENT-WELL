// The Android twin of main.cpp. NativeActivity opens the window, EGL keeps the context,
// a finger walks, another looks, and a tap is what the mouse click was.
// The order of everything is the order main.cpp follows, so the two stay honest.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <exception>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <android/input.h>
#include <android/log.h>
#include <android/native_activity.h>
#include <android/window.h>
#include <android_native_app_glue.h>
#include <EGL/egl.h>

#include "audio.h"
#include "game.h"

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "water", __VA_ARGS__)

namespace {

// What a touch of the finger asks for, collected until the frame uses it.
struct Wishes {
    bool use = false, torch = false, book = false, back = false, click = false, cursorMoved = false;
    int number = 0;
    glm::vec2 cursor{0};  // layout pixels
    glm::vec2 look{0};    // radians' worth of drag, scaled at gather time
    glm::vec2 stick{0};   // the walking finger, from its first place
    float stickMag = 0;
};

enum Button { BtnNone = 0, BtnTorch, BtnBook, BtnPause, BtnDigit };

struct Hud {
    glm::vec4 rect{0};
    Button what = BtnNone;
    int digit = 0;
};

// One finger at a time, and where it began.
struct Finger {
    bool down = false;
    float x = 0, y = 0, beganX = 0, beganY = 0;
    std::chrono::steady_clock::time_point began;
    bool forLook = false, forStick = false, onHud = false;
    float traveled = 0;  // layout pixels, in all
};

struct Touches {
    Finger finger[10];
    int lookFinger = -1, stickFinger = -1;
    bool menuMode = false;  // what wantsCursor said last frame
    std::vector<Hud> hud;   // drawn last frame, pressed this one
    Wishes pending;

    Finger* byId(AInputEvent* e, size_t i) {
        const int32_t id = AMotionEvent_getPointerId(e, i);
        return id >= 0 && id < 10 ? &finger[id] : nullptr;
    }
};

Touches touches;
EGLDisplay display_ = EGL_NO_DISPLAY;
EGLContext context_ = EGL_NO_CONTEXT;
EGLConfig config_ = nullptr;
EGLSurface surface_ = EGL_NO_SURFACE;
bool surfaced = false, made = false, focused = false;
ANativeActivity* activity_ = nullptr;

void complain(const std::string& what) {
    LOG("fatal: %s", what.c_str());
}

// The same words, kept on the phone's own ground where they outlive the glass:
// /data/user/0/com.ttg92195.silentwell/files/water-fail.log, one line a visit.
void logFile(const std::string& what) {
    if (!activity_ || !activity_->internalDataPath || !*activity_->internalDataPath) return;
    std::ofstream out(std::string(activity_->internalDataPath) + "/water-fail.log", std::ios::app);
    if (!out) return;
    const std::time_t now = std::time(nullptr);
    char stamp[64] = {};
    std::strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", std::localtime(&now));
    out << '[' << stamp << "] " << what << '\n';
}

// What went wrong, kept from whichever hand slipped first. Five places build at once,
// and two of them failing together would tear the same page without a lock.
struct Trouble {
    std::mutex lock;
    std::exception_ptr held_;
    bool held() {
        const std::lock_guard<std::mutex> guard(lock);
        return held_ != nullptr;
    }
    void take() {
        const std::lock_guard<std::mutex> guard(lock);
        if (!held_) held_ = std::current_exception();
    }
    std::exception_ptr get() {
        const std::lock_guard<std::mutex> guard(lock);
        return held_;
    }
};

// Where the settings are kept. An empty answer means: no ground was given, and the
// game goes on with what it was born knowing, for a lost notebook is not worth a
// closed game. The file lives in the app's own private ground, where no permission
// is ever asked of the player and no other app may reach it.
std::string settingsPath() {
    std::error_code trouble;
    // Most phones say where private files go; a few hand over nothing, and then the outside is asked.
    const char* home = activity_->internalDataPath && *activity_->internalDataPath
        ? activity_->internalDataPath
        : activity_->externalDataPath;
    if (!home || !*home) {
        LOG("no ground was given for the settings; they will live in memory alone");
        return "";
    }
    const std::string dir = std::string(home) + "/.config/what-the-water-was-told";
    std::filesystem::create_directories(dir, trouble);
    if (trouble) {
        LOG("no room could be made for the settings: %s", trouble.message().c_str());
        return "";
    }
    return dir + "/settings.ini";
}

// The look drag turns into radians the way the mouse does, a touch wider for a smaller screen.
glm::vec2 asLook(const glm::vec2& drag, float sensitivity) {
    return drag * 0.0026f * sensitivity;
}

Button hudAt(float lx, float ly) {
    for (const Hud& b : touches.hud)
        if (lx >= b.rect.x && ly >= b.rect.y && lx <= b.rect.x + b.rect.z && ly <= b.rect.y + b.rect.w) return b.what;
    return BtnNone;
}

int32_t onInput(android_app* app, AInputEvent* event) {
    const int32_t type = AInputEvent_getType(event);
    if (type != AINPUT_EVENT_TYPE_MOTION) {
        if (AKeyEvent_getKeyCode(event) == AKEYCODE_BACK) {
            // Every back event is taken, the down and the up and the repeats between:
            // one left unanswered is the phone's invitation to close the game behind us.
            if (AKeyEvent_getAction(event) == AKEY_EVENT_ACTION_DOWN && AKeyEvent_getRepeatCount(event) == 0)
                touches.pending.back = true;
            return 1;
        }
        return 0;
    }

    const int32_t action = AMotionEvent_getAction(event) & AMOTION_EVENT_ACTION_MASK;
    const int32_t index = (AMotionEvent_getAction(event) & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >> AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;

    const auto where = [&](AInputEvent* e, size_t i) {
        const float x = AMotionEvent_getX(e, i), y = AMotionEvent_getY(e, i);
        return glm::vec2(x, y);
    };

    switch (action) {
        case AMOTION_EVENT_ACTION_DOWN:
        case AMOTION_EVENT_ACTION_POINTER_DOWN: {
            const size_t i = action == AMOTION_EVENT_ACTION_DOWN ? 0 : static_cast<size_t>(index);
            Finger* f = touches.byId(event, i);
            if (!f) return 0;
            const glm::vec2 at = where(event, i);
            f->down = true;
            f->x = f->beganX = at.x;
            f->y = f->beganY = at.y;
            f->began = std::chrono::steady_clock::now();
            f->traveled = 0;
            // In layout pixels: the screen is 1080 tall, whatever the phone.
            int pxW = 1, pxH = 1;
            if (app->window) {
                pxW = ANativeWindow_getWidth(app->window);
                pxH = ANativeWindow_getHeight(app->window);
            }
            const float scale = 1080.0f / static_cast<float>(pxH);
            const float lx = at.x * scale, ly = at.y * scale;
            const float wide = static_cast<float>(pxW) * scale;

            const Button hit = hudAt(lx, ly);
            if (hit != BtnNone) {
                f->onHud = true;
                for (const Hud& b : touches.hud) {
                    if (b.what != hit) continue;
                    switch (b.what) {
                        case BtnTorch: touches.pending.torch = true; break;
                        case BtnBook: touches.pending.book = true; break;
                        case BtnPause: touches.pending.back = true; break;
                        case BtnDigit: touches.pending.number = b.digit; break;
                        default: break;
                    }
                }
                return 1;
            }
            if (lx < wide * 0.42f && touches.stickFinger < 0) {  // the left of the screen walks
                f->forStick = true;
                touches.stickFinger = static_cast<int>(f - touches.finger);
            } else if (touches.lookFinger < 0) {
                f->forLook = true;
                touches.lookFinger = static_cast<int>(f - touches.finger);
            }
            return 1;
        }
        case AMOTION_EVENT_ACTION_MOVE: {
            const size_t n = AMotionEvent_getPointerCount(event);
            for (size_t i = 0; i < n; ++i) {
                Finger* f = touches.byId(event, i);
                if (!f || !f->down) continue;
                const glm::vec2 at = where(event, i);
                if (f->forLook && i == static_cast<size_t>(touches.lookFinger)) {
                    int pxH = 1;
                    if (app->window) pxH = ANativeWindow_getHeight(app->window);
                    const float scale = 1080.0f / static_cast<float>(pxH);
                    const glm::vec2 drag{(at.x - f->x) * scale, (f->y - at.y) * scale};  // up the screen is up the view
                    touches.pending.look += drag;
                    f->traveled += std::abs(drag.x) + std::abs(drag.y);
                }
                if (f->forStick && i == static_cast<size_t>(touches.stickFinger)) {
                    int pxH = 1;
                    if (app->window) pxH = ANativeWindow_getHeight(app->window);
                    const float scale = 1080.0f / static_cast<float>(pxH);
                    glm::vec2 walk{(at.x - f->beganX) * scale, (f->beganY - at.y) * scale};
                    const float r = 170.0f;  // how far the finger may go, in layout pixels
                    const float len = std::sqrt(walk.x * walk.x + walk.y * walk.y);
                    if (len > r) walk *= r / len;
                    touches.pending.stick = walk / r;
                    touches.pending.stickMag = std::min(len / r, 1.0f);
                    f->traveled += std::abs(at.x - f->x) * scale + std::abs(at.y - f->y) * scale;
                }
                f->x = at.x;
                f->y = at.y;
            }
            return 1;
        }
        case AMOTION_EVENT_ACTION_UP:
        case AMOTION_EVENT_ACTION_POINTER_UP: {
            const size_t i = action == AMOTION_EVENT_ACTION_UP ? 0 : static_cast<size_t>(index);
            Finger* f = touches.byId(event, i);
            if (!f || !f->down) return 0;
            const bool wasLook = static_cast<int>(f - touches.finger) == touches.lookFinger;
            const bool wasStick = static_cast<int>(f - touches.finger) == touches.stickFinger;
            const double held = std::chrono::duration<double>(std::chrono::steady_clock::now() - f->began).count();
            const bool wasHud = f->onHud;
            const glm::vec2 at = where(event, i);
            int pxH = 1;
            if (app->window) {
                pxH = ANativeWindow_getHeight(app->window);
            }
            const float scale = 1080.0f / static_cast<float>(pxH);
            const float moved = f->traveled + (std::abs(at.x - f->x) + std::abs(at.y - f->y)) * scale;
            f->down = f->forLook = f->forStick = f->onHud = false;
            f->traveled = 0;
            if (wasLook) touches.lookFinger = -1;
            if (wasStick) {
                touches.stickFinger = -1;
                touches.pending.stick = {0, 0};
                touches.pending.stickMag = 0;
            }
            // A finger that came and went quickly, going almost nowhere, is a tap.
            if (!wasHud && wasLook && held < 0.3 && moved < 18.0f) {
                if (touches.menuMode) {
                    touches.pending.cursor = glm::vec2(at.x, at.y) * scale;
                    touches.pending.cursorMoved = true;
                    touches.pending.click = true;
                } else {
                    touches.pending.use = true;
                }
            }
            return 1;
        }
        case AMOTION_EVENT_ACTION_CANCEL: {
            for (Finger& f : touches.finger) f.down = f.forLook = f.forStick = f.onHud = false;
            touches.lookFinger = -1;
            touches.stickFinger = -1;
            touches.pending.stick = {0, 0};
            touches.pending.stickMag = 0;
            return 1;
        }
        default: return 0;
    }
}

void drawButton(Ui& ui, float cx, float y, const char* label, float size, Button what, int digit, std::vector<Hud>& hud) {
    const float w = ui.measure(Face::Type, size, label);
    const float a = 0.5f;
    ui.panel(Panel::Flat, cx - w / 2 - 20, y - size - 10, w + 40, size + 26, glm::vec4(0, 0, 0, 0.4f));
    ui.centered(Face::Type, size, cx, y, label, glm::vec4(0.62f, 0.61f, 0.57f, a));
    hud.push_back({{cx - w / 2 - 20, y - size - 10, w + 40, size + 26}, what, digit});
}

// The on-screen switches, over the picture, in the same layout pixels the menus use.
void drawHud(Ui& ui, const Game& game, int w, int h) {
    touches.hud.clear();
    if (game.screen() != Game::Screen::Playing) return;
    ui.begin(w, h, game.clock());
    const float wide = ui.width();
    if (!game.wantsCursor()) {
        drawButton(ui, wide - 110, 900, "Torch", 30, BtnTorch, 0, touches.hud);
        drawButton(ui, wide - 110, 824, "Book", 30, BtnBook, 0, touches.hud);
    }
    drawButton(ui, wide - 62, 72, "II", 28, BtnPause, 0, touches.hud);
    const char* digits[9] = {"1", "2", "3", "4", "5", "6", "7", "8", "9"};
    float row = 0;
    for (const char* d : digits) row += ui.measure(Face::Type, 26, d) + 26;
    float x = wide / 2 - (row - 26) / 2;
    for (int k = 0; k < 9; ++k) {
        drawButton(ui, x, 72, digits[k], 26, BtnDigit, k + 1, touches.hud);
        x += ui.measure(Face::Type, 26, digits[k]) + 26;
    }
}

// The window has come or gone: make the context current again, keep every GL name alive.
bool makeCurrent(ANativeWindow* window) {
    if (!made) return false;
    if (window) {
        surface_ = eglCreateWindowSurface(display_, config_, window, nullptr);
        if (surface_ == EGL_NO_SURFACE) return false;
        if (!eglMakeCurrent(display_, surface_, surface_, context_)) return false;
        eglSwapInterval(display_, 1);
        return true;
    }
    eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    return false;
}

void onCommand(android_app* app, int32_t cmd) {
    switch (cmd) {
        case APP_CMD_INIT_WINDOW:
            if (makeCurrent(app->window)) surfaced = true;
            break;
        case APP_CMD_TERM_WINDOW:
            surfaced = false;
            makeCurrent(nullptr);
            if (surface_ != EGL_NO_SURFACE) {
                eglDestroySurface(display_, surface_);
                surface_ = EGL_NO_SURFACE;
            }
            break;
        case APP_CMD_PAUSE:
        case APP_CMD_LOST_FOCUS:
            focused = false;
            if (app->userData) static_cast<Audio*>(app->userData)->pauseDevice(true);
            break;
        case APP_CMD_RESUME:
        case APP_CMD_GAINED_FOCUS:
            focused = true;
            if (app->userData) static_cast<Audio*>(app->userData)->pauseDevice(false);
            break;
        default: break;
    }
}

// The picture shown while everything pours in, with a little bar of progress under the words.
void loadingFrame(android_app* app, Ui& ui, int done, int total, const char* line) {
    if (!surfaced) return;
    const int w = ANativeWindow_getWidth(app->window), h = ANativeWindow_getHeight(app->window);
    if (w <= 0 || h <= 0) return;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, w, h);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    ui.begin(w, h, 0);
    ui.centered(Face::Type, 24, ui.width() / 2, 540, line, {0.62f, 0.61f, 0.57f, 1});
    if (total > 0) {
        const float wide = ui.width();
        ui.panel(Panel::Flat, wide / 2 - 180, 610, 360, 6, glm::vec4(1, 1, 1, 0.12f));
        ui.panel(Panel::Flat, wide / 2 - 180, 610, 360.0f * static_cast<float>(done) / static_cast<float>(total), 6, glm::vec4(0.62f, 0.61f, 0.57f, 0.55f));
    }
    eglSwapBuffers(display_, surface_);
}

// The reason the water did not come, held on the glass: readable, photographable, and kept
// in logcat and in water-fail.log, so a phone that never shows its log can still tell us.
// The pouring stops for good here; the words stay until the phone takes the game away.
void failScreen(android_app* app, Ui& ui, std::exception_ptr held) {
    std::string why;
    try {
        std::rethrow_exception(held);
    } catch (const std::exception& e) {
        why = e.what();
    } catch (...) {
        why = "something unknown stopped the water";
    }
    complain(why);
    logFile(why);

    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(90);
    while (!app->destroyRequested && std::chrono::steady_clock::now() < until) {
        int events;
        android_poll_source* source = nullptr;
        while (ALooper_pollAll(0, nullptr, &events, reinterpret_cast<void**>(&source)) >= 0) {
            if (source) source->process(app, source);
        }
        if (app->destroyRequested) break;
        if (!surfaced || surface_ == EGL_NO_SURFACE) {
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
            continue;
        }
        const int w = ANativeWindow_getWidth(app->window), h = ANativeWindow_getHeight(app->window);
        if (w <= 0 || h <= 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
            continue;
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, w, h);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        ui.begin(w, h, 0);
        const float wide = ui.width();
        ui.centered(Face::Type, 34, wide / 2, 96, "The water did not come.", {0.76f, 0.30f, 0.24f, 1});
        // The reason, wrapped to the glass. A line break in the report begins a new line;
        // anything that does not fit the screen is kept in the file and in logcat.
        std::vector<std::string> lines;
        std::istringstream parts(why);
        std::string piece;
        while (std::getline(parts, piece)) {
            const std::vector<std::string> wrapped = ui.wrap(Face::Serif, 24, piece, wide - 220);
            lines.insert(lines.end(), wrapped.begin(), wrapped.end());
        }
        if (lines.empty()) lines.push_back("the reason was not written down");
        if (lines.size() > 20) lines.resize(20);
        float y = 180;
        for (const std::string& line : lines) {
            ui.text(Face::Serif, 24, 110, y, line, {0.72f, 0.70f, 0.66f, 1});
            y += 36;
        }
        ui.centered(Face::Type, 22, wide / 2, 1030, "it stays here a while - a photograph of it tells the mender", {0.45f, 0.44f, 0.42f, 0.8f});
        eglSwapBuffers(display_, surface_);
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
    ANativeActivity_finish(app->activity);
}

int run(android_app* app) {
    activity_ = app->activity;
    LOG("the water begins to move");
    const std::string settingsFile = settingsPath();
    Settings settings;
    settings.load(settingsFile);

    ANativeActivity_setWindowFlags(app->activity, AWINDOW_FLAG_KEEP_SCREEN_ON | AWINDOW_FLAG_FULLSCREEN, 0);

    display_ = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (display_ == EGL_NO_DISPLAY || !eglInitialize(display_, nullptr, nullptr)) throw std::runtime_error("EGL did not start.");
    // An opaque surface composites faster than a clear one, and the game has nothing to see through anyway.
    const EGLint cfgAttr[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
                              EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 0, EGL_DEPTH_SIZE, 0, EGL_NONE};
    EGLint have = 0;
    if (!eglChooseConfig(display_, cfgAttr, &config_, 1, &have) || have < 1) throw std::runtime_error("No GLES 3 surface on this phone.");
    const EGLint ctxAttr[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    context_ = eglCreateContext(display_, config_, EGL_NO_CONTEXT, ctxAttr);
    if (context_ == EGL_NO_CONTEXT) throw std::runtime_error("EGL would not give a GLES 3 context.");
    made = true;  // the context stands; only a surface is still to come

    app->onAppCmd = onCommand;
    app->onInputEvent = onInput;

    // Everything the phone says arrives here: the window, the fingers, the going to sleep.
    // While the water pours in, this thread keeps answering, or the phone judges it dead and closes the game.
    const auto pump = [&] {
        int events;
        android_poll_source* source = nullptr;
        while (ALooper_pollAll(0, nullptr, &events, reinterpret_cast<void**>(&source)) >= 0) {
            if (source) source->process(app, source);
            if (app->destroyRequested) return false;
        }
        return true;
    };
    const auto waitSurface = [&] {
        while (!surfaced) {
            int events;
            android_poll_source* source = nullptr;
            while (ALooper_pollAll(-1, nullptr, &events, reinterpret_cast<void**>(&source)) >= 0) {
                if (source) source->process(app, source);
                if (surfaced || app->destroyRequested) break;
            }
            if (app->destroyRequested) return false;
        }
        return true;
    };
    if (!waitSurface()) return 0;

    Ui ui;
    ui.init();

    // Everything gathered back: the surface, the context, the display. Said once, and the same at every leaving.
    const auto letGo = [&] {
        eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (surface_ != EGL_NO_SURFACE) eglDestroySurface(display_, surface_);
        eglDestroyContext(display_, context_);
        eglTerminate(display_);
    };

    // The pouring: twenty steps from here to the first room, each one answered, each one shown.
    std::atomic<int> done{0};
    Trouble trouble;
    const auto step = [&](const char* what, auto&& work) {
        if (!trouble.held()) {
            try {
                work();
            } catch (...) {
                trouble.take();
                LOG("failed at %s", what);
            }
        }
        ++done;
    };
    const int total = 20;
    const auto pour = [&] {
        pump();
        loadingFrame(app, ui, done.load(), total, "Pouring the water in...");
    };

    // The places and the sounds are made from scratch at every start, side by side.
    World world;
    OfficePlace room;
    DinerPlace counter;
    GatehousePlace yard;
    StreetPlace street;
    SchoolPlace ruin(false), lesson(true);
    MeetingPlace hollow(false), meeting(true);
    HalePlace home;
    KitchenPlace kitchen;
    Audio audio;
    app->userData = &audio;

    std::thread sounds([&] { step("the sounds", [&] { audio.start(true); }); });
    std::thread midnight([&] { step("the diner", [&] { counter.build(); }); });
    std::thread uphill([&] { step("the street", [&] { street.build(); }); });
    std::thread top([&] { step("the school", [&] { ruin.build(); lesson.build(); home.build(); }); });
    std::thread hill([&] { step("the meetinghouse", [&] { hollow.build(); meeting.build(); kitchen.build(); }); });

    step("the wellhouse", [&] { world.build(); });
    pour();
    step("the office", [&] { room.build(); });
    pour();
    step("the gatehouse", [&] { yard.build(); });
    while (done.load() < 8) {  // our three, and the five on their threads
        if (!pump()) break;
        loadingFrame(app, ui, done.load(), total, "Pouring the water in...");
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
    sounds.join();
    midnight.join();
    uphill.join();
    top.join();
    hill.join();
    if (trouble.held()) {
        failScreen(app, ui, trouble.get());
        letGo();
        return 1;
    }
    if (app->destroyRequested) return 0;  // the phone gave up while the pour ran; no light is needed then

    Renderer renderer;
    step("the light", [&] { renderer.init(1024); });
    if (trouble.held()) {
        failScreen(app, ui, trouble.get());
        letGo();
        return 1;
    }
    const Place* const rooms[11] = {&world, &room, &counter, &yard, &street, &ruin, &lesson, &hollow, &meeting, &home, &kitchen};
    for (const Place* p : rooms) {
        if (!waitSurface()) return 0;  // the phone turned away mid-pour; wait, then go on where it left off
        step("a room", [&] { renderer.load(*p, ui); });
        pour();
    }
    if (trouble.held()) {
        failScreen(app, ui, trouble.get());
        letGo();
        return 1;
    }
    LOG("the water is in");
    Office office(room);
    Diner diner(counter);
    Gatehouse gatehouse(yard);
    WellHouse wellhouse(world);
    PostOffice postoffice(street);
    School school(ruin, lesson);
    Meetinghouse meetinghouse(hollow, meeting);
    Hale hale(home, hollow);
    Telling telling(world, street, ruin);
    Endings endings(room, counter, yard, kitchen);
    Game game({office, diner, gatehouse, wellhouse, postoffice, school, meetinghouse, hale, telling, endings}, audio, &renderer, settings);
    audio.volume(settings.volume);
    audio.voices(settings.voices);
    audio.weather(settings.weather);

    touches.pending = Wishes();  // whatever a finger wanted while the pour ran is forgotten

    // A phone starts a little humbler: Low and Medium are honored, but High means Medium here,
    // and the picture still steps down on its own when the graphics card falls behind.
    const float topScale = std::min(settings.renderScale(), 0.8f);

    std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
    int width = 0, height = 0, detail = settings.detail;
    while (!app->destroyRequested && !game.quit()) {
        if (!pump()) break;
        if (!surfaced) {  // the phone turned away; wait for it to turn back
            if (!waitSurface()) break;
            last = std::chrono::steady_clock::now();
            continue;
        }

        const auto now = std::chrono::steady_clock::now();
        float dt = std::chrono::duration<float>(now - last).count();
        last = now;
        dt = std::min(dt, 0.05f);

        const int w = ANativeWindow_getWidth(app->window), h = ANativeWindow_getHeight(app->window);
        if (w > 0 && h > 0 && (w != width || h != height || settings.detail != detail)) {
            width = w;
            height = h;
            detail = settings.detail;
            renderer.resize(w, h, topScale);
        }

        Input in;
        in.move = touches.pending.stick;
        in.run = touches.pending.stickMag > 0.96f;
        in.look = asLook(touches.pending.look, settings.look);
        in.use = touches.pending.use;
        in.torch = touches.pending.torch;
        in.book = touches.pending.book;
        in.back = touches.pending.back;
        in.click = touches.pending.click;
        in.cursorMoved = touches.pending.cursorMoved;
        in.cursor = touches.pending.cursor;
        in.number = touches.pending.number;
        touches.pending = Wishes();
        touches.menuMode = game.wantsCursor();

        if (!focused && !game.wantsCursor()) in.back = true;  // looked away: pause

        game.update(dt, in);
        if (game.settingsChanged()) {
            // An empty path means the phone gave no ground: the settings stay in memory for this run.
            if (!settingsFile.empty() && !settings.save(settingsFile))
                LOG("the settings would not be written to %s", settingsFile.c_str());
            audio.volume(settings.volume);
            audio.voices(settings.voices);
            audio.weather(settings.weather);
        }

        if (!surfaced) continue;

        game.draw(renderer, ui, width, height, 0);
        drawHud(ui, game, width, height);
        renderer.keepUp(dt);
        eglSwapBuffers(display_, surface_);
    }

    if (game.quit()) ANativeActivity_finish(app->activity);
    while (!app->destroyRequested) {
        int events;
        android_poll_source* source = nullptr;
        while (ALooper_pollAll(-1, nullptr, &events, reinterpret_cast<void**>(&source)) >= 0) {
            if (source) source->process(app, source);
            if (app->destroyRequested) break;
        }
    }
    letGo();
    return 0;
}

}  // namespace

void android_main(struct android_app* app) {
    try {
        run(app);
    } catch (const std::exception& e) {
        complain(e.what());
        logFile(e.what());
        ANativeActivity_finish(app->activity);
        // Stay a while so the message can be read in logcat.
        std::this_thread::sleep_for(std::chrono::seconds(4));
    }
}
