#include "app.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>

#if defined(__ANDROID__)
#include <unistd.h>
#endif
#include <unordered_map>

#include "retro3do.h"
#include "app/builtin_bios.h"
#include "app/save_slots.h"
#include "app/settings.h"
#include "platform/http_fetch.h"
#include "platform/android_storage.h"
#include "platform/platform.h"
#include "platform/storage.h"
#include "ui/touch_pad.h"

#include "ui/ui.h"
#include "cheevos/cheevos_client.h"
#include "cheevos/cheevos_hash.h"
#include "cheevos/cheevos_http.h"

namespace retro3do {
namespace {

#if RETRO3DO_CUSTOM_GPU_DRIVERS
extern "C" bool retro3do_configure_vulkan_driver(
    const char* private_directory, const char* native_library_directory,
    const char* driver_directory, const char* driver_library);
#endif

constexpr int kDefaultWindowWidth  = 1280;
constexpr int kDefaultWindowHeight = 720;

// The shared NVRAM, as a console has one. It is live only with no game
// running (the BIOS's own storage manager sees it); each game gets its own
// image instead, see use_game_nvram. One shared 32 KB fills up quickly - a
// single title's saves can take most of it - and a full NVRAM stops every
// other game saving. The cost is the rare title that reads another's saves.
constexpr const char* kNvramFile = "nvram.bin";

std::string library_key(int index, const std::string& field) {
    return "library." + std::to_string(index) + "." + field;
}

std::string lowercased(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return text;
}

bool has_disc_extension(const std::string& name) {
    const std::string lower = lowercased(name);
    static constexpr const char* kExtensions[] = {
        ".chd", ".iso", ".bin", ".cue", ".img"
    };
    for (const char* extension : kExtensions) {
        const size_t length = std::char_traits<char>::length(extension);
        if (lower.size() > length &&
            lower.compare(lower.size() - length, length, extension) == 0) {
            return true;
        }
    }
    return false;
}

}  // namespace

App::App() = default;

App::~App() {
    if (lifecycle_watch_registered_) {
        SDL_RemoveEventWatch(&App::lifecycle_event_watch, this);
        lifecycle_watch_registered_ = false;
    }
    // Stop emulating before anything it touches goes away.
    if (settings_ && touch_ && emu_ != nullptr) {
        save_settings();
    }
    // Last chance to write out a save the user made just before quitting.
    if (emu_ != nullptr) {
        retro3do_stop(emu_);
        save_nvram();
        // The session reads the machine's memory; it goes before the machine.
        retro3do_set_frame_hook(emu_, nullptr, nullptr);
    }
    if (cheevos_) cheevos_->close();
    retro3do_destroy(emu_);
    emu_ = nullptr;
    ui_.reset();
    stop_audio();
    for (SDL_Gamepad*& pad : gamepads_) {
        if (pad != nullptr) {
            SDL_CloseGamepad(pad);
            pad = nullptr;
        }
    }
    for (SDL_Gamepad* remote : remotes_) SDL_CloseGamepad(remote);
    remotes_.clear();
    if (frame_texture_) SDL_DestroyTexture(frame_texture_);
    if (renderer_) SDL_DestroyRenderer(renderer_);
    if (window_) SDL_DestroyWindow(window_);
    SDL_Quit();
}

namespace {
int renderer_backend_index(const std::string& name) {
    if (name == "vulkan") return 1;
    if (name == "opengl") return 2;
    return 0;
}
}  // namespace

bool App::init() {
    // SDL_INIT_AUDIO is required or SDL_OpenAudioDeviceStream fails with
    // "Audio subsystem is not initialized" - which is reported as "audio
    // unavailable" and looks like a device problem rather than a missing flag.
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD | SDL_INIT_AUDIO)) {
        last_error_ = std::string("SDL could not start: ") + SDL_GetError();
        return false;
    }
    lifecycle_watch_registered_ =
        SDL_AddEventWatch(&App::lifecycle_event_watch, this);

    if (Storage::exists("portable.txt")) {
        SDL_Log("porable.txt found");
        std::string portablepath = Storage::get_app_dir();
        if(!SDL_CreateDirectory(portablepath.c_str())) {
            SDL_Log("%s isn't writeble. Fallback to %s", portablepath.c_str(), Storage::writable_directory(isportable).c_str());
        }
        else {
            isportable = true;
        }
    }

    // Renderer selection is a start-up decision, so read just the flat
    // settings file before a window exists. load_settings() runs later once
    // the UI and machine are available and fills in everything else.
    settings_ = std::make_unique<Settings>();
    settings_->load(Storage::join(Storage::writable_directory(isportable), "settings.cfg"));

    const std::string requested_renderer =
        settings_->get(settings_key::kRendererBackend, "auto");
    // AUTO means Vulkan wherever it is usable on Android, OpenGL ES otherwise.
    // Android's GLES drivers vary far more than its Vulkan ones, and Vulkan
    // costs less CPU per frame and paces frames more evenly. Before Android
    // 10 Vulkan support was optional and often buggy, so those stay on GLES.
    // SDL tries each listed driver in turn, so a device whose Vulkan cannot
    // make a renderer quietly gets GLES instead. Desktop keeps SDL's choice.
    std::string render_hint;
    if (requested_renderer == "vulkan") {
        render_hint = "vulkan";
    } else if (requested_renderer == "opengl") {
#if RETRO3DO_MOBILE
        render_hint = "opengles2";
#else
        render_hint = "opengl";
#endif
    }
#if defined(__ANDROID__)
    else if (SDL_GetAndroidSDKVersion() >= 29) {
        render_hint = "vulkan,opengles2";
    }
#endif

#if RETRO3DO_CUSTOM_GPU_DRIVERS
    const std::string driver_directory =
        settings_->get(settings_key::kGpuDriverDirectory);
    const std::string driver_library =
        settings_->get(settings_key::kGpuDriverLibrary);
    const bool custom_driver =
        !driver_directory.empty() && !driver_library.empty() &&
        Storage::exists(Storage::join(driver_directory, driver_library));
    if (custom_driver) {
        const std::string native_libraries =
            AndroidStorage::native_library_directory();
        const std::string private_storage = Storage::writable_directory(isportable);
        if (retro3do_configure_vulkan_driver(
                private_storage.c_str(), native_libraries.c_str(),
                driver_directory.c_str(), driver_library.c_str())) {
            SDL_SetHint(SDL_HINT_VULKAN_LIBRARY,
                        Storage::join(native_libraries,
                                      "libretro3do_vulkan_loader.so").c_str());
            render_hint = "vulkan";
        } else {
            renderer_startup_message_ =
                "Custom driver unavailable; using the system renderer";
        }
    } else if (!driver_directory.empty() || !driver_library.empty()) {
        renderer_startup_message_ =
            "Imported driver files are missing; using the system renderer";
    }
#endif

    if (!render_hint.empty()) SDL_SetHint(SDL_HINT_RENDER_DRIVER, render_hint.c_str());

    // On a phone or tablet there is no window to size — SDL gives us the
    // display. Asking for a resizable window is harmless there and correct on
    // desktop.
    // Fullscreen on a handheld, a window on a desktop. Without this the system
    // status bar sits on top of the app: not merely untidy, it covers the top
    // row of controls and steals touches meant for them.
    SDL_WindowFlags flags = SDL_WINDOW_HIGH_PIXEL_DENSITY;
#if RETRO3DO_MOBILE
    flags |= SDL_WINDOW_FULLSCREEN;
#elif !defined(__linux__)
    flags |= SDL_WINDOW_RESIZABLE;
#endif

    if (!SDL_CreateWindowAndRenderer("a3DO", kDefaultWindowWidth,
                                     kDefaultWindowHeight, flags, &window_,
                                     &renderer_)) {
        const std::string requested_error = SDL_GetError();
        if (!render_hint.empty()) {
            // A bad third-party driver must never strand the user outside the
            // app. Fall back to SDL's platform choice and report it on System.
            SDL_ResetHint(SDL_HINT_RENDER_DRIVER);
            SDL_ResetHint(SDL_HINT_VULKAN_LIBRARY);
            if (SDL_CreateWindowAndRenderer("a3DO", kDefaultWindowWidth,
                                            kDefaultWindowHeight, flags,
                                            &window_, &renderer_)) {
                renderer_startup_message_ =
                    "Requested renderer failed; using automatic (" +
                    requested_error + ")";
            }
        }
        if (renderer_ == nullptr) {
            last_error_ = std::string("Could not create a window: ") + SDL_GetError();
            return false;
        }
    }
    actual_renderer_ = SDL_GetRendererName(renderer_) != nullptr
                           ? SDL_GetRendererName(renderer_)
                           : "unknown";
    SDL_Log("Renderer: %s", actual_renderer_.c_str());

#if defined(__linux__)
    // The launcher is deliberately a fixed landscape surface on Linux. A
    // tiling compositor otherwise squeezes the window until the A-Z strip is
    // unreadable or clipped, even though the app requested a useful initial
    // size. Equal minimum and maximum bounds make 1280x720 authoritative.
    //
    // RETRO3DO_WINDOW_SIZE=WxH overrides that, so the launcher and the game
    // can be examined at a handheld's real pixel dimensions on a desktop.
    int forced_w = 0;
    int forced_h = 0;
    if (const char* forced = SDL_getenv("RETRO3DO_WINDOW_SIZE")) {
        if (SDL_sscanf(forced, "%dx%d", &forced_w, &forced_h) != 2) {
            forced_w = 0;
            forced_h = 0;
        }
    }
    if (forced_w > 0 && forced_h > 0) {
        SDL_SetWindowSize(window_, forced_w, forced_h);
    } else {
        SDL_SetWindowMinimumSize(window_, kDefaultWindowWidth, kDefaultWindowHeight);
        SDL_SetWindowMaximumSize(window_, kDefaultWindowWidth, kDefaultWindowHeight);
    }
#endif

    // Synchronise presentation to the panel. Emulation is paced independently
    // on EmulatorThread, so blocking this UI thread at vblank cannot change the
    // machine's speed. Leaving vsync disabled made Android submit the same
    // texture hundreds of times per second and produced visible horizontal
    // tearing whenever a game panned laterally.
    if (!SDL_SetRenderVSync(renderer_, 1)) {
        SDL_Log("Could not enable presentation vsync: %s", SDL_GetError());
    }

    emu_ = retro3do_create();
    if (emu_ == nullptr) {
        last_error_ = "Could not create the emulated machine";
        return false;
    }
    touch_ = std::make_unique<TouchPad>([this](retro3do_pad_button button, bool down) {
        retro3do_pad_press(emu_, 0, button, down);
    });

    ui_ = std::make_unique<Ui>();
    if (!ui_->init(window_, renderer_)) {
        last_error_ = "Could not start the user interface";
        return false;
    }
    ui_->set_renderer_status(actual_renderer_, renderer_startup_message_);
    ui_->set_cover_view(settings_->get_bool(settings_key::kLibraryCoverView, true));
    refresh_covers();

    start_audio();

    // Any pad already plugged in when the app starts does not generate a
    // connection event, so they are opened explicitly.
    int count = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&count);
    if (ids != nullptr) {
        for (int i = 0; i < count; ++i) {
            open_gamepad(ids[i]);
        }
        SDL_free(ids);
    }

    // Emulation runs on its own thread from here on. It is started paused, so
    // nothing runs until there is something to run.
    {
        // Lay the pad out for the screen we actually have before settings are
        // applied, so a first run gets correct geometry rather than the
        // constructor's placeholder.
        int window_w = 0;
        int window_h = 0;
        SDL_GetWindowSize(window_, &window_w, &window_h);
        touch_->reset_layout(window_w, window_h);
    }
    // The shared NVRAM first: opening the remembered game in load_settings
    // replaces it with that game's own.
    load_nvram();
    load_settings();

    if (launch_demo_) {
        retro3do_eject_disc(emu_);
        if (!retro3do_load_demo(emu_)) {
            last_error_ = retro3do_last_error(emu_);
            return false;
        }
        retro3do_reset(emu_);
        start_on_launch_ = true;
    }

    if (AndroidStorage::available()) {
        ui_->set_retro_media_status("", 0, 0, false, true,
                                    "Checking account...");
        AndroidStorage::begin_retro_media_status();
    }

    start_cheevos();

    retro3do_set_paused(emu_, !start_on_launch_);
    emulating_ = start_on_launch_;
    if (start_on_launch_) {
        ui_->hide_launcher();
    }
    retro3do_start(emu_);

    running_ = true;
    return true;
}

bool App::lifecycle_event_watch(void* userdata, SDL_Event* event) {
    auto* app = static_cast<App*>(userdata);
    switch (event->type) {
        case SDL_EVENT_WILL_ENTER_BACKGROUND:
            // SDL's Android pump blocks inside the lifecycle transition and
            // does not return to tick() until the app is foregrounded again.
            // Release the Vulkan swapchain here, on SDL's own thread, before
            // Java destroys the native Surface and before SDL emits RESTORED.
            app->backgrounded_.store(true, std::memory_order_release);
            app->suspend_renderer();
            break;
        case SDL_EVENT_DID_ENTER_BACKGROUND:
            app->backgrounded_.store(true, std::memory_order_release);
            break;
        case SDL_EVENT_WILL_ENTER_FOREGROUND:
            // The Android surface has not been recreated yet. Keep rendering
            // suspended until DID_ENTER_FOREGROUND and a short driver settle
            // period have both passed.
            break;
        case SDL_EVENT_DID_ENTER_FOREGROUND:
            app->render_resume_after_ms_.store(SDL_GetTicks() + 500u,
                                               std::memory_order_release);
            app->backgrounded_.store(false, std::memory_order_release);
            break;
        default:
            break;
    }
    return true;
}

void App::refresh_screen_shape() {
    if (!screen_shape_stale_ || !AndroidStorage::available()) return;
    screen_shape_stale_ = false;
    const std::vector<int> shape = AndroidStorage::screen_shape();
    if (shape.size() < 4) return;
    const float density = std::max(1.0f, SDL_GetWindowPixelDensity(window_));
    const auto pt = [&](size_t i) { return static_cast<float>(shape[i]) / density; };
    std::vector<ImVec4> holes;
    for (size_t i = 4; i + 3 < shape.size(); i += 4)
        holes.emplace_back(pt(i), pt(i + 1), pt(i + 2), pt(i + 3));
    ui_->set_screen_shape(ImVec4(pt(0), pt(1), pt(2), pt(3)), holes);
}

// Edge to edge, the touch controls reach into the side edges where Android
// listens for its back and bar-reveal swipes. Those swipes start where the
// controls are, so the controls' boxes (with a little slack) are handed to
// the system as the app's own.
void App::update_gesture_exclusion() {
    if (!AndroidStorage::available()) return;
    std::vector<int> rects;
    const float density = std::max(1.0f, SDL_GetWindowPixelDensity(window_));
    const float slack = 12.0f;
    for (const auto& [lo, hi] : touch_->all_control_bounds()) {
        const int x0 = static_cast<int>((lo.x - slack) * density);
        const int y0 = static_cast<int>((lo.y - slack) * density);
        const int x1 = static_cast<int>((hi.x + slack) * density);
        const int y1 = static_cast<int>((hi.y + slack) * density);
        rects.insert(rects.end(), {x0, y0, x1 - x0, y1 - y0});
    }
    if (rects == gesture_exclusion_) return;
    gesture_exclusion_ = rects;
    AndroidStorage::set_gesture_exclusion(rects);
}

void App::suspend_renderer() {
    if (renderer_suspended_ || renderer_ == nullptr) return;

    // Android owns the native window surface and destroys it while the app is
    // in the background. Vulkan swapchain objects must go away before that
    // surface is reused; retaining SDL's renderer makes the first Present on
    // return walk stale driver state on some Adreno/Turnip combinations.
    if (ui_) ui_->suspend_renderer();
    if (frame_texture_ != nullptr) {
        SDL_DestroyTexture(frame_texture_);
        frame_texture_ = nullptr;
    }
    texture_width_ = 0;
    texture_height_ = 0;
    SDL_DestroyRenderer(renderer_);
    renderer_ = nullptr;
    renderer_suspended_ = true;
}

bool App::resume_renderer() {
    if (!renderer_suspended_) return renderer_ != nullptr;

    const char* preferred = actual_renderer_.empty()
                                ? nullptr
                                : actual_renderer_.c_str();
    renderer_ = SDL_CreateRenderer(window_, preferred);
    if (renderer_ == nullptr) {
        const std::string preferred_error = SDL_GetError();
        // A custom Vulkan driver may not survive a system surface transition.
        // Automatic selection keeps the session usable instead of crashing.
        SDL_ResetHint(SDL_HINT_RENDER_DRIVER);
        SDL_ResetHint(SDL_HINT_VULKAN_LIBRARY);
        renderer_ = SDL_CreateRenderer(window_, nullptr);
        if (renderer_ == nullptr) {
            last_error_ = "Could not restore the Android renderer: " +
                          preferred_error + "; fallback: " + SDL_GetError();
            return false;
        }
        renderer_startup_message_ =
            "Vulkan could not resume; using the system renderer";
    }

    actual_renderer_ = SDL_GetRendererName(renderer_) != nullptr
                           ? SDL_GetRendererName(renderer_)
                           : "unknown";
    if (!SDL_SetRenderVSync(renderer_, 1)) {
        SDL_Log("Could not restore presentation vsync: %s", SDL_GetError());
    }
    if (ui_ && !ui_->resume_renderer(renderer_)) {
        last_error_ = "Could not restore the user interface renderer";
        SDL_DestroyRenderer(renderer_);
        renderer_ = nullptr;
        return false;
    }
    if (ui_) {
        ui_->set_renderer_status(actual_renderer_, renderer_startup_message_);
    }
    renderer_suspended_ = false;
    return true;
}

void App::ensure_frame_texture(int width, int height) {
    if (frame_texture_ && texture_width_ == width && texture_height_ == height) {
        return;
    }
    if (frame_texture_) {
        SDL_DestroyTexture(frame_texture_);
        frame_texture_ = nullptr;
    }

    frame_texture_ = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_XRGB8888,
                                       SDL_TEXTUREACCESS_STREAMING, width, height);
    if (frame_texture_ != nullptr) {
        // The VDLP has already produced the hardware's interpolated 640x480
        // signal. Linear sampling preserves that graded output when the final
        // display size is not an integer multiple of it.
        SDL_SetTextureScaleMode(frame_texture_, SDL_SCALEMODE_LINEAR);
        texture_width_  = width;
        texture_height_ = height;
    }
}

void App::handle_events() {
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        ui_->process_event(event);

        // Touch controls get first refusal, but only when the UI is not using
        // the pointer: otherwise a tap on a menu would also press a button
        // hiding underneath it.
        if (renderer_ != nullptr) {
            int window_w = 0;
            int window_h = 0;
            SDL_GetWindowSize(window_, &window_w, &window_h);
            if (touch_->handle_event(event, window_w, window_h, !ui_->wants_mouse())) {
                continue;
            }
        }

        switch (event.type) {
            case SDL_EVENT_QUIT:
                running_ = false;
                break;
            case SDL_EVENT_WINDOW_SAFE_AREA_CHANGED:
            case SDL_EVENT_WINDOW_RESIZED:
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
                screen_shape_stale_ = true;
                break;
            case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                if (event.window.windowID == SDL_GetWindowID(window_)) {
                    running_ = false;
                }
                break;
            case SDL_EVENT_KEY_DOWN:
            case SDL_EVENT_KEY_UP:
                // A panel with focus gets the keys; otherwise they are the pad.
                if (!ui_->wants_keyboard()) {
                    apply_keyboard(event.key.scancode,
                                   event.type == SDL_EVENT_KEY_DOWN);
                }
                break;

            case SDL_EVENT_GAMEPAD_ADDED:
                open_gamepad(event.gdevice.which);
                break;
            case SDL_EVENT_GAMEPAD_REMOVED:
                close_gamepad(event.gdevice.which);
                break;

            case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            case SDL_EVENT_GAMEPAD_BUTTON_UP: {
                const int slot = pad_slot_for(event.gbutton.which);
                if (slot < 0) break;
                const bool down = event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
                const int button = event.gbutton.button;
                // A TV remote's Back arrives as East. On a remote it means
                // "menu", as on every other TV app, not the 3DO's B.
                if (button == SDL_GAMEPAD_BUTTON_EAST && is_remote(event.gbutton.which)) {
                    if (down) ui_->request_menu();
                    break;
                }
                if (button == SDL_GAMEPAD_BUTTON_START || button == SDL_GAMEPAD_BUTTON_BACK) {
                    const u8 bit = button == SDL_GAMEPAD_BUTTON_START ? 1 : 2;
                    u8& held = menu_combo_held_[slot];
                    held = down ? (held | bit) : (held & ~bit);
                    if (held == 3 && !menu_combo_fired_[slot]) {
                        // Take back whichever of P and X went to the game first.
                        apply_gamepad_button(slot, SDL_GAMEPAD_BUTTON_START, false);
                        apply_gamepad_button(slot, SDL_GAMEPAD_BUTTON_BACK, false);
                        menu_combo_fired_[slot] = true;
                        ui_->request_menu();
                    }
                    if (menu_combo_fired_[slot]) {
                        if (held == 0) menu_combo_fired_[slot] = false;
                        break;
                    }
                }
                apply_gamepad_button(slot, button, down);
                break;
            }

            case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
                const int slot = pad_slot_for(event.gaxis.which);
                if (slot >= 0) {
                    apply_gamepad_axis(slot, event.gaxis.axis, event.gaxis.value);
                }
                break;
            }

            default:
                break;
        }
    }
}

void App::present() {
    // Only re-upload when a new frame has actually arrived. If the display is
    // running faster than the emulator - which it is, at 60 Hz against a paused
    // or slow machine - the same texture is simply drawn again. The core says
    // which case this is; asking it twice for the same frame is what the
    // acquire/current pair exists to avoid.
    retro3do_frame frame;
    const bool is_new = retro3do_acquire_frame(emu_, &frame) != 0;
    if (!is_new && retro3do_current_frame(emu_, &frame) == 0) {
        return;  // the machine has not drawn anything yet
    }

    const int width = frame.width;
    const int height = frame.height;
    if (width <= 0 || height <= 0) {
        return;
    }

    // A new texture is empty, so it needs this frame even if the frame is not
    // new - the render scale changing while paused, for instance.
    const bool resized = frame_texture_ == nullptr || texture_width_ != width ||
                         texture_height_ != height;
    ensure_frame_texture(width, height);
    if (frame_texture_ == nullptr) {
        return;
    }

    if (is_new || resized) {
        SDL_UpdateTexture(frame_texture_, nullptr, frame.pixels,
                          width * static_cast<int>(sizeof(u32)));
    }

    // Fit to the selected presentation shape. 4:3 preserves the machine's
    // original geometry; 16:9 deliberately fills a modern handheld screen.
    int window_w = 0;
    int window_h = 0;
    SDL_GetRenderOutputSize(renderer_, &window_w, &window_h);

    const bool bezel = ui_ != nullptr && ui_->bezel();
    const bool crt = ui_ != nullptr && ui_->crt_effect();
    const float target_aspect =
        ui_ != nullptr && ui_->widescreen() ? 16.0f / 9.0f : 4.0f / 3.0f;
    (void)height;
    const float bezel_margin =
        bezel ? static_cast<float>(std::min(window_w, window_h)) * 0.035f : 0.0f;
    float draw_w = static_cast<float>(window_w) - bezel_margin * 2.0f;
    float draw_h = draw_w / target_aspect;
    const float available_h = static_cast<float>(window_h) - bezel_margin * 2.0f;
    if (draw_h > available_h) {
        draw_h = available_h;
        draw_w = draw_h * target_aspect;
    }

    SDL_FRect destination;
    destination.x = (static_cast<float>(window_w) - draw_w) * 0.5f;
    destination.y = (static_cast<float>(window_h) - draw_h) * 0.5f;
    if (window_h > window_w) {
        // Portrait: the picture sits at the top, below any cutout, and the
        // touch controls take the space underneath (see Ui::touch_area).
        float top = 0.0f;
        SDL_Rect safe{};
        if (SDL_GetWindowSafeArea(window_, &safe)) {
            const float density = std::max(1.0f, SDL_GetWindowPixelDensity(window_));
            top = static_cast<float>(safe.y) * density;
        }
        destination.y = top + bezel_margin;
    }
    destination.w = draw_w;
    destination.h = draw_h;

    if (bezel) {
        const float rim = std::max(5.0f, bezel_margin * 0.72f);
        SDL_FRect surround{destination.x - rim, destination.y - rim,
                           destination.w + rim * 2.0f,
                           destination.h + rim * 2.0f};
        SDL_SetRenderDrawColor(renderer_, 25, 29, 36, 255);
        SDL_RenderFillRect(renderer_, &surround);
        SDL_SetRenderDrawColor(renderer_, 71, 78, 88, 255);
        SDL_RenderRect(renderer_, &surround);
        SDL_FRect inner{destination.x - 2.0f, destination.y - 2.0f,
                        destination.w + 4.0f, destination.h + 4.0f};
        SDL_SetRenderDrawColor(renderer_, 3, 4, 6, 255);
        SDL_RenderRect(renderer_, &inner);
    }

    SDL_RenderTexture(renderer_, frame_texture_, nullptr, &destination);

    if (crt) {
        // Renderer-independent CRT treatment. Keeping it in SDL primitives
        // gives identical controls on Vulkan, GLES, Metal and desktop GL and
        // avoids making a custom shader a requirement for correct emulation.
        SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
        SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 38);
        const float bottom = destination.y + destination.h;
        const float right = destination.x + destination.w;
        for (float y = destination.y + 1.0f; y < bottom; y += 3.0f) {
            SDL_RenderLine(renderer_, destination.x, y, right, y);
        }
        // A restrained dark edge suggests the falloff of a tube without
        // cropping game pixels or bending HUD text.
        for (int edge = 0; edge < 4; ++edge) {
            const float inset = static_cast<float>(edge);
            SDL_FRect shade{destination.x + inset, destination.y + inset,
                            destination.w - inset * 2.0f,
                            destination.h - inset * 2.0f};
            SDL_SetRenderDrawColor(renderer_, 0, 0, 0,
                                   static_cast<Uint8>(70 - edge * 12));
            SDL_RenderRect(renderer_, &shade);
        }
        SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_NONE);
    }
}


// ---------------------------------------------------------------------------
// Opening files
// ---------------------------------------------------------------------------
//
// A path and a document URI take different routes but mean the same thing to
// everyone upstream, so the choice is made once, here.
bool App::open_bios(const std::string& path, const std::string& name) {
    if (path.empty()) return false;
    // Logged because the single most likely failure is a display name reaching
    // here instead of a document URI, and that is invisible without seeing the
    // actual string.
    SDL_Log("open BIOS: %s", path.c_str());
    // Only a document URI needs the descriptor route. A custom BIOS imported on
    // Android, and the built-in ROM, are plain files in private storage.
    if (AndroidStorage::available() && path.rfind("content://", 0) == 0) {
        return retro3do_load_bios_fd(emu_, AndroidStorage::open_document(path),
                                     (name.empty() ? path : name).c_str()) != 0;
    }
    return retro3do_load_bios(emu_, path.c_str()) != 0;
}

// The core loads a ROM from a path or a descriptor, so the embedded image is
// written to private storage first. It is rewritten only when its bytes
// differ, which is how an app update carrying a new opera-boot takes effect.
bool App::load_builtin_bios() {
    const std::string path =
        Storage::join(Storage::writable_directory(isportable), "opera-boot.bin");
    bool current = false;
    size_t size = 0;
    if (void* existing = SDL_LoadFile(path.c_str(), &size)) {
        current = size == kOperaBootRom_size &&
                  std::memcmp(existing, kOperaBootRom, size) == 0;
        SDL_free(existing);
    }
    if (!current && !SDL_SaveFile(path.c_str(), kOperaBootRom, kOperaBootRom_size)) {
        SDL_Log("Could not write the built-in BIOS: %s", SDL_GetError());
        return false;
    }
    if (!open_bios(path, kBuiltinBiosName)) {
        SDL_Log("%s", retro3do_last_error(emu_));
        return false;
    }
    return true;
}

// Puts the remembered BIOS choice into the machine: the user's own BIOS when
// one is chosen and still loads, otherwise the built-in opera-boot. A custom
// BIOS that has gone missing falls back to built-in rather than leaving the
// machine with nothing to run, and the user is told why.
void App::apply_bios_selection() {
    std::string source = settings_->get(settings_key::kBiosSource);
    const std::string path = settings_->get(settings_key::kBiosPath);
    const std::string name = settings_->get(settings_key::kBiosName);
    if (source.empty()) source = path.empty() ? "builtin" : "custom";

    std::string message;
    if (source == "custom") {
        if (open_bios(path, name)) {
            settings_->set(settings_key::kBiosSource, "custom");
            ui_->set_bios_status(true, name.empty() ? Storage::base_name(path) : name, "");
            return;
        }
        SDL_Log("Custom BIOS is no longer usable; using the built-in BIOS");
        message = "Your BIOS could not be loaded, so the built-in BIOS is in use.";
        settings_->remove(settings_key::kBiosPath);
        settings_->remove(settings_key::kBiosName);
    }
    settings_->set(settings_key::kBiosSource, "builtin");
    if (!load_builtin_bios()) {
        message = "The built-in BIOS could not be loaded.";
    }
    ui_->set_bios_status(false, kBuiltinBiosName, message);
}

// Swapping the ROM under a running CPU is not safe, so any session in
// progress is stopped at a frame boundary first and the machine is reset onto
// the new ROM. The player returns to the library.
void App::begin_bios_change() {
    if (cheevos_) cheevos_->remove_disc();
    retro3do_set_paused(emu_, true);
    emulating_ = false;
    ui_->end_session();
}

void App::finish_bios_change() {
    retro3do_reset(emu_);
    save_settings();
}

bool App::open_disc(const std::string& path, const std::string& name) {
    if (path.empty()) return false;
    SDL_Log("open disc: %s", path.c_str());
    // A plain path on Android is a game "Add games" copied into a3DO's own
    // folder: opened by path, so a cue sheet can find its tracks beside it.
    const bool opened =
        AndroidStorage::available() && path.rfind("content://", 0) == 0
            ? retro3do_load_disc_fd(emu_, AndroidStorage::open_document(path),
                                    (name.empty() ? path : name).c_str()) != 0
            : retro3do_load_disc(emu_, path.c_str()) != 0;
    if (opened) {
        // Slots belong to the disc: a two-disc game keeps a set per disc,
        // which is also all a state can be loaded into.
        std::string title = name;
        if (title.empty()) title = std::filesystem::path(path).filename().string();
        disc_title_ = title;
        save_state_dir_ = save_state_dir(Storage::writable_directory(isportable), title);
        ui_->set_save_state_dir(save_state_dir_);
    }
    return opened;
}

// ---------------------------------------------------------------------------
// RetroAchievements
// ---------------------------------------------------------------------------
namespace {

// Where a save state's achievement progress is kept: beside the state, so a
// slot overwritten or deleted takes its progress with it.
std::string progress_path(const std::string& state_path) {
    return state_path.substr(0, state_path.size() - 4) + ".rap";
}

CheevosToast toast_from(const cheevos::Notice& n) {
    CheevosToast t;
    t.kind = n.type == cheevos::Notice::Type::Earned ? CheevosToast::Kind::Unlock
             : n.type == cheevos::Notice::Type::Trouble ? CheevosToast::Kind::Problem
                                                        : CheevosToast::Kind::Info;
    t.text = n.title;
    t.detail = n.body;
    t.points = n.points;
    t.badge_url = n.image;
    return t;
}

}  // namespace

void App::start_cheevos() {
    cheevos::prepare_http();
    http_fetch_prepare();   // badges are fetched with the ordinary downloader
    ui_->set_cheevos_badge_directory(
        Storage::join(Storage::writable_directory(isportable), "cheevos_badges"));
    cheevos_ = std::make_unique<cheevos::Session>();
    if (!cheevos_->open(emu_)) {
        SDL_Log("RetroAchievements unavailable: %s", cheevos_->why_unavailable().c_str());
        return;
    }
    retro3do_set_frame_hook(
        emu_, [](void* session) { static_cast<cheevos::Session*>(session)->on_frame(); },
        cheevos_.get());
    cheevos::SavedLogin kept;
    if (cheevos::read_saved_login(Storage::writable_directory(isportable), kept)) {
        cheevos_token_saved_ = true;
        cheevos_->resume_sign_in(kept.user, kept.token);
    }
    // A game started from the command line is already in the drive.
    if (start_on_launch_ && retro3do_disc_loaded(emu_)) identify_disc_for_cheevos(false);
}

void App::identify_disc_for_cheevos(bool swap) {
    if (!cheevos_ || !retro3do_disc_loaded(emu_)) return;
    std::string hash, why;
    const bool known = cheevos::hash_3do_disc(
        [this](uint32_t lba, uint32_t count, uint8_t* out) {
            return retro3do_read_disc_sectors(emu_, lba, count, out) != 0;
        },
        hash, why);
    if (!known) {
        SDL_Log("RetroAchievements cannot identify this disc: %s", why.c_str());
        cheevos_->remove_disc();
        return;
    }
    SDL_Log("RetroAchievements disc hash %s", hash.c_str());
    cheevos_->insert_disc(hash, swap);
}

void App::update_cheevos() {
    if (!cheevos_) return;
    cheevos_->pump(emulating_);

    const std::vector<cheevos::Notice> notices = cheevos_->take_notices();
    for (const cheevos::Notice& n : notices) ui_->push_cheevos_toast(toast_from(n));

    using cheevos::Status;
    const Status status = cheevos_->status();
    const bool signed_in = status != Status::Unavailable && status != Status::SignedOut &&
                           status != Status::SigningIn;
    // Keep the token from a fresh password sign-in, never the password.
    if (signed_in && !cheevos_token_saved_) {
        const cheevos::SavedLogin login{cheevos_->account_name(), cheevos_->token()};
        if (!login.empty())
            cheevos_token_saved_ = cheevos::write_saved_login(Storage::writable_directory(isportable), login);
    }

    // The set is walked to count it, so that happens now and then, and
    // straight away when something has just happened.
    if (!notices.empty()) cheevos_refresh_ = 0;
    if (--cheevos_refresh_ > 0) return;
    cheevos_refresh_ = 30;

    CheevosView view;
    view.available = status != Status::Unavailable;
    view.unavailable = cheevos_->why_unavailable();
    view.account = signed_in                       ? CheevosView::Account::SignedIn
                   : status == Status::SigningIn ? CheevosView::Account::SigningIn
                                                 : CheevosView::Account::SignedOut;
    if (signed_in) {
        view.user = cheevos_->display_name();
        view.score = cheevos_->points();
    }
    view.game_loaded = status == Status::Active;
    std::vector<cheevos::Session::Entry> entries;
    if (view.game_loaded) {
        view.game_title = cheevos_->game_name();
        view.game_badge = cheevos_->game_icon();
        entries = cheevos_->entries();
        for (const cheevos::Session::Entry& e : entries) {
            ++view.total;
            view.points += e.points;
            if (e.earned) {
                ++view.unlocked;
                view.points_earned += e.points;
            }
        }
    }
    ui_->set_cheevos_view(view);

    if (ui_->cheevos_list_wanted()) {
        std::vector<CheevosEntry> list;
        list.reserve(entries.size());
        for (const cheevos::Session::Entry& e : entries) {
            CheevosEntry row;
            row.title = e.name;
            row.description = e.description;
            row.progress = e.progress;
            row.badge_url = e.earned ? e.badge : e.badge_locked;
            row.points = e.points;
            row.percent = e.percent;
            row.unlocked = e.earned;
            row.unsupported = e.unsupported;
            list.push_back(std::move(row));
        }
        ui_->set_cheevos_list(std::move(list));
    }
}

// ---------------------------------------------------------------------------
// Save states
// ---------------------------------------------------------------------------
void App::save_state_slot(int slot) {
    if (save_state_dir_.empty() || slot < 1 || slot > kSaveSlots) return;
    std::error_code error;
    std::filesystem::create_directories(save_state_dir_, error);
    const std::string path = slot_state_path(save_state_dir_, slot);
    if (!retro3do_save_state(emu_, path.c_str())) {
        SDL_Log("Save state %d failed: %s", slot, retro3do_last_error(emu_));
        ui_->save_state_finished(slot, false,
                                 std::string("Could not save: ") + retro3do_last_error(emu_));
        return;
    }
    // Achievement progress rides beside the state (casual mode allows
    // states, so the set's half-met conditions must travel with them).
    {
        const std::vector<uint8_t> progress =
            cheevos_ ? cheevos_->save_progress() : std::vector<uint8_t>();
        const std::string rap = progress_path(path);
        std::error_code ignored;
        if (!progress.empty()) {
            if (std::FILE* f = std::fopen(rap.c_str(), "wb")) {
                std::fwrite(progress.data(), 1, progress.size(), f);
                std::fclose(f);
            }
        } else {
            std::filesystem::remove(rap, ignored);
        }
    }
    // What is on screen now is the frame the state was taken after.
    retro3do_frame frame{};
    const std::string thumb_path = slot_thumb_path(save_state_dir_, slot);
    if (retro3do_current_frame(emu_, &frame) &&
        write_thumbnail(thumb_path, make_thumbnail(frame.pixels, frame.width,
                                                   frame.height, 320))) {
        SDL_Log("Saved state %d", slot);
    } else {
        std::filesystem::remove(thumb_path, error);   // never another save's picture
    }
    ui_->save_state_finished(slot, true, "Saved to slot " + std::to_string(slot) + ".");
}

void App::load_state_slot(int slot) {
    if (save_state_dir_.empty() || slot < 1 || slot > kSaveSlots) return;
    const std::string path = slot_state_path(save_state_dir_, slot);
    if (!retro3do_load_state(emu_, path.c_str())) {
        SDL_Log("Load state %d failed: %s", slot, retro3do_last_error(emu_));
        ui_->load_state_finished(slot, false, retro3do_last_error(emu_));
        return;
    }
    SDL_Log("Loaded state %d", slot);
    if (cheevos_) {
        // Progress from the state, or a clean start: never the progress of
        // wherever the game was before, which could unlock something falsely.
        std::vector<uint8_t> progress;
        if (std::FILE* f = std::fopen(progress_path(path).c_str(), "rb")) {
            uint8_t chunk[4096];
            size_t n = 0;
            while ((n = std::fread(chunk, 1, sizeof chunk, f)) > 0)
                progress.insert(progress.end(), chunk, chunk + n);
            std::fclose(f);
        }
        if (!cheevos_->restore_progress(progress)) cheevos_->on_machine_reset();
    }
    ui_->load_state_finished(slot, true, "Loaded slot " + std::to_string(slot) + ".");
}

// ---------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------
void App::set_launch_files(std::string bios, std::string disc) {
    launch_bios_ = std::move(bios);
    launch_disc_ = std::move(disc);
}

// The NVRAM is restored before emulation starts, so a title that reads it on
// its first frame sees the user's saves rather than an empty card.
//
// A missing file is a first run, not an error: the machine has already put a
// formatted image there. A file of the wrong length is refused rather than
// padded - a half-restored NVRAM would look to a title like a corrupt one, and
// it would offer to reformat it, which would lose everything.
void App::load_nvram() {
    if (emu_ == nullptr) return;
    nvram_path_ = Storage::join(Storage::writable_directory(isportable), kNvramFile);
    size_t size = 0;
    void* data = SDL_LoadFile(nvram_path_.c_str(), &size);
    if (data == nullptr) {
        return;
    }
    retro3do_restore_nvram(emu_, static_cast<const u8*>(data),
                           static_cast<u32>(size));
    SDL_free(data);
}

// Called every turn of the display loop. It costs a lock and a bool nearly
// every time: the machine only writes the NVRAM when the user saves, so the
// file is only touched then too.
void App::save_nvram() {
    if (emu_ == nullptr || nvram_path_.empty()) return;
    nvram_scratch_.resize(retro3do_nvram_size(emu_));
    u32 written = 0;
    if (retro3do_take_nvram(emu_, nvram_scratch_.data(),
                            static_cast<u32>(nvram_scratch_.size()),
                            &written) == 0) {
        return;
    }
    std::error_code error;
    std::filesystem::create_directories(std::filesystem::path(nvram_path_).parent_path(),
                                        error);
    SDL_SaveFile(nvram_path_.c_str(), nvram_scratch_.data(), written);
}

// Done as a game starts, before it runs, so its first look at the NVRAM finds
// its own saves. Changing discs within a game keeps the image: every disc of
// a game maps to the same file.
//
// A game's first start copies the shared image, so saves made before games
// had their own NVRAM are still there. The copy is written at once, so it is
// made only once even if the game never saves. A file of the wrong size is
// set aside rather than overwritten - it may still be someone's saves.
void App::use_game_nvram(const std::string& disc_title) {
    if (emu_ == nullptr || disc_title.empty()) return;
    const std::string data_dir = Storage::writable_directory(isportable);
    const std::string path = game_nvram_path(data_dir, disc_title);
    if (path == nvram_path_) return;

    save_nvram();   // the outgoing image's last save, to its own file

    const u32 expected = retro3do_nvram_size(emu_);
    size_t size = 0;
    void* data = SDL_LoadFile(path.c_str(), &size);
    if (data != nullptr && size == expected) {
        retro3do_restore_nvram(emu_, static_cast<const u8*>(data), expected);
        SDL_free(data);
        nvram_path_ = path;
        return;
    }
    if (data != nullptr) {
        SDL_free(data);
        std::error_code error;
        std::filesystem::rename(path, path + ".bad", error);
        SDL_Log("NVRAM %s is the wrong size; kept as .bad", path.c_str());
    }

    const std::string shared = Storage::join(data_dir, kNvramFile);
    void* shared_data = SDL_LoadFile(shared.c_str(), &size);
    std::error_code error;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), error);
    if (shared_data != nullptr && size == expected &&
        retro3do_restore_nvram(emu_, static_cast<const u8*>(shared_data), expected)) {
        SDL_SaveFile(path.c_str(), shared_data, size);
    } else {
        retro3do_format_nvram(emu_);
    }
    if (shared_data != nullptr) SDL_free(shared_data);
    nvram_path_ = path;
}

void App::load_settings() {
    settings_->load(Storage::join(Storage::writable_directory(isportable), "settings.cfg"));

    load_library();

    const std::string games_folder =
        settings_->get(settings_key::kGamesFolderPath);
    ui_->configure_setup(
        !AndroidStorage::available() ||
            settings_->get_bool(settings_key::kSetupComplete, false),
        settings_->get(settings_key::kGamesFolderName), games_folder);

    retro3do_set_region(emu_, settings_->get_int(settings_key::kRegion, 0) == 1
                                  ? RETRO3DO_REGION_PAL
                                  : RETRO3DO_REGION_NTSC);
    const int cpu_scale = settings_->get_int(settings_key::kCpuScale, 100);
    retro3do_set_cpu_scale_percent(emu_, cpu_scale == 125 || cpu_scale == 150
                                        ? static_cast<u32>(cpu_scale)
                                        : 100u);
    retro3do_set_render_scale(
        emu_, static_cast<u32>(std::clamp(
                  settings_->get_int(settings_key::kRenderScale, 1), 1,
                  RETRO3DO_MAX_RENDER_SCALE)));
    touch_->load_layout(*settings_);
    ui_->set_performance_visible(
        settings_->get_bool(settings_key::kPerformanceHud, false));
    ui_->set_cheevos_toasts(settings_->get_bool(settings_key::kCheevosToasts, true));
    ui_->configure_video(
        renderer_backend_index(settings_->get(settings_key::kRendererBackend, "auto")),
        settings_->get_bool(settings_key::kAspectWidescreen, false),
        settings_->get_bool(settings_key::kBezel, false),
        settings_->get_bool(settings_key::kCrtEffect, false),
        settings_->get(settings_key::kGpuDriverName));
    ui_->set_renderer_status(actual_renderer_, renderer_startup_message_);
    ui_->configure_retro_media(
        settings_->get(settings_key::kRetroMediaCardType, "box2d"));
    ui_->set_retro_media_email_hint(
        AndroidStorage::retro_media_saved_email());
    load_retro_media_artwork();

    // Remembered files are re-opened, but a failure is not reported as an
    // error: a SAF grant can be revoked and an iOS container is reassigned on
    // every install, so yesterday's path being gone is ordinary rather than
    // exceptional. It simply is not loaded, and the launcher shows why.
    // A BIOS named on the command line is used for this run only. Otherwise
    // the remembered choice applies, which is the built-in BIOS by default.
    bool explicit_bios = false;
    if (!launch_bios_.empty()) {
        explicit_bios = open_bios(launch_bios_, Storage::base_name(launch_bios_));
        if (explicit_bios) {
            ui_->set_bios_status(true, Storage::base_name(launch_bios_),
                                 "Command-line BIOS for this run");
        }
    }
    if (!explicit_bios) apply_bios_selection();
    // Explicit command-line launches remain scriptable. A normal app launch
    // opens the game library.
    start_on_launch_ = !launch_bios_.empty() || !launch_disc_.empty();

    const std::string disc = launch_disc_.empty()
                                 ? settings_->get(settings_key::kDiscPath)
                                 : launch_disc_;
    ui_->set_remembered_disc(settings_->get(settings_key::kDiscName), disc);
    if (!disc.empty()) {
        const std::string disc_name = launch_disc_.empty()
                                          ? settings_->get(settings_key::kDiscName)
                                          : Storage::base_name(launch_disc_);
        if (!open_disc(disc, disc_name)) {
            settings_->remove(settings_key::kDiscPath);
            settings_->remove(settings_key::kDiscName);
        } else {
            use_game_nvram(disc_title_);
            // Android's configured games folder owns its library. Desktop has
            // no SAF setup, so direct opens remain its way to populate cards.
            if (!AndroidStorage::available()) remember_game(disc_name, disc);
        }
    }
    if (AndroidStorage::available() && library_.games().empty() &&
        !games_folder.empty()) {
        scan_games_folder(settings_->get(settings_key::kGamesFolderName),
                          games_folder);
    }
}

void App::load_library() {
    persisted_library_count_ =
        std::clamp(settings_->get_int(settings_key::kLibraryCount, 0), 0, 512);
    std::vector<LibraryGame> games;
    games.reserve(static_cast<size_t>(persisted_library_count_));
    for (int i = 0; i < persisted_library_count_; ++i) {
        const std::string target = settings_->get(library_key(i, "target"));
        if (!target.empty()) {
            LibraryGame game;
            game.name = settings_->get(library_key(i, "name"));
            game.target = target;
            const int disc_count = std::clamp(
                settings_->get_int(library_key(i, "disc_count"), 0), 0, 32);
            for (int disc = 0; disc < disc_count; ++disc) {
                const std::string prefix = "disc_" + std::to_string(disc) + "_";
                const std::string disc_target =
                    settings_->get(library_key(i, prefix + "target"));
                if (disc_target.empty()) continue;
                game.discs.push_back({
                    settings_->get(library_key(i, prefix + "name")),
                    disc_target,
                    settings_->get_int(library_key(i, prefix + "number"), disc + 1)});
            }
            games.push_back(std::move(game));
        }
    }
    library_.replace(games);
    ui_->set_game_library(library_.games());
}

void App::save_library() {
    const int count = static_cast<int>(library_.games().size());
    const int old_count = persisted_library_count_;
    for (int i = 0; i < std::max(old_count, count); ++i) {
        if (i < count) {
            settings_->set(library_key(i, "name"), library_.games()[i].name);
            settings_->set(library_key(i, "target"), library_.games()[i].target);
            const auto& discs = library_.games()[i].discs;
            const int old_discs = std::clamp(
                settings_->get_int(library_key(i, "disc_count"), 0), 0, 32);
            settings_->set_int(library_key(i, "disc_count"),
                               static_cast<int>(discs.size()));
            for (int disc = 0;
                 disc < std::max(old_discs, static_cast<int>(discs.size())); ++disc) {
                const std::string prefix = "disc_" + std::to_string(disc) + "_";
                if (disc < static_cast<int>(discs.size())) {
                    settings_->set(library_key(i, prefix + "name"),
                                   discs[disc].name);
                    settings_->set(library_key(i, prefix + "target"),
                                   discs[disc].target);
                    settings_->set_int(library_key(i, prefix + "number"),
                                       discs[disc].number);
                } else {
                    settings_->remove(library_key(i, prefix + "name"));
                    settings_->remove(library_key(i, prefix + "target"));
                    settings_->remove(library_key(i, prefix + "number"));
                }
            }
        } else {
            settings_->remove(library_key(i, "name"));
            settings_->remove(library_key(i, "target"));
            settings_->remove(library_key(i, "disc_count"));
        }
    }
    settings_->set_int(settings_key::kLibraryCount, count);
    persisted_library_count_ = count;
}

void App::load_retro_media_artwork() {
    if (!ui_) return;
    ui_->set_retro_media_artwork(
        AndroidStorage::retro_media_artwork(ui_->retro_media_type()));
}

void App::remember_game(const std::string& name, const std::string& target) {
    const std::string friendly = name.empty() ? Storage::base_name(target) : name;
    library_.add(friendly, target);
    ui_->set_game_library(library_.games());
}

void App::use_custom_bios(const std::string& path, const std::string& name) {
    begin_bios_change();
    const std::string shown = name.empty() ? Storage::base_name(path) : name;
    if (open_bios(path, shown)) {
        settings_->set(settings_key::kBiosSource, "custom");
        settings_->set(settings_key::kBiosPath, path);
        settings_->set(settings_key::kBiosName, shown);
        ui_->set_bios_status(true, shown, "");
        SDL_Log("Custom BIOS loaded: %s", shown.c_str());
    } else {
        const std::string why = retro3do_last_error(emu_);
        SDL_Log("%s", why.c_str());
        // Put the previous choice back so the machine is never left empty.
        apply_bios_selection();
        ui_->set_bios_status(settings_->get(settings_key::kBiosSource) == "custom",
                             settings_->get(settings_key::kBiosSource) == "custom"
                                 ? settings_->get(settings_key::kBiosName)
                                 : kBuiltinBiosName,
                             "That file could not be used as a BIOS: " + why);
    }
    finish_bios_change();
}

void App::scan_games_folder(const std::string& name, const std::string& target) {
    if (target.empty()) return;
    settings_->set(settings_key::kGamesFolderPath, target);
    settings_->set(settings_key::kGamesFolderName, name);

    // The selected folder is authoritative. Rebuilding means deleted or moved
    // images disappear instead of leaving dead cards behind.
    library_.replace({});
    std::vector<std::pair<std::string, int>> pending{{target, 0}};
    size_t added = 0;
    for (size_t cursor = 0; cursor < pending.size() && cursor < 1024 && added < 2048;
         ++cursor) {
        const auto [folder, depth] = pending[cursor];
        const std::vector<DocumentEntry> entries = AndroidStorage::list(folder);
        const bool folder_has_cue = std::any_of(
            entries.begin(), entries.end(), [](const DocumentEntry& entry) {
                const std::string lower = lowercased(entry.name);
                return !entry.is_directory && lower.size() > 4 &&
                       lower.compare(lower.size() - 4, 4, ".cue") == 0;
            });
        for (const DocumentEntry& entry : entries) {
            if (entry.is_directory) {
                if (depth < 8) pending.emplace_back(entry.uri, depth + 1);
                continue;
            }
            if (!has_disc_extension(entry.name)) continue;
            const std::string lower = lowercased(entry.name);
            if (folder_has_cue && lower.size() > 4 &&
                lower.compare(lower.size() - 4, 4, ".bin") == 0) {
                continue;  // the CUE is the game; its BIN files are tracks
            }
            if (library_.add(entry.name, entry.uri)) ++added;
            if (added >= 2048) break;
        }
    }
    ui_->set_game_library(library_.games());
    import_covers(target);
    refresh_covers();
    save_settings();
    SDL_Log("Setup library scan added %zu game%s", added, added == 1 ? "" : "s");
}

namespace {

bool is_cover_image(const std::string& name) {
    const std::string lower = lowercased(name);
    const auto ends = [&](const char* tail) {
        const size_t n = std::strlen(tail);
        return lower.size() > n && lower.compare(lower.size() - n, n, tail) == 0;
    };
    return ends(".jpg") || ends(".jpeg") || ends(".png");
}

bool is_cover_folder(const std::string& name) {
    const std::string lower = lowercased(name);
    return lower == "covers" || lower == "boxart" || lower == "box art" ||
           lower == "artwork";
}

std::string covers_directory(bool isportable) {
    return Storage::join(Storage::writable_directory(isportable), "covers");
}

}  // namespace

void App::import_covers(const std::string& games_folder) {
    namespace fs = std::filesystem;
    std::error_code error;
    SDL_Log("isportabel = %d", isportable);
    const fs::path destination(covers_directory(isportable));
    fs::create_directories(destination, error);

    size_t copied = 0;
#if defined(__ANDROID__)
    if (AndroidStorage::available()) {
        for (const DocumentEntry& folder : AndroidStorage::list(games_folder)) {
            if (!folder.is_directory || !is_cover_folder(folder.name)) continue;
            for (const DocumentEntry& entry : AndroidStorage::list(folder.uri)) {
                if (entry.is_directory || !is_cover_image(entry.name)) continue;
                if (entry.name.find('/') != std::string::npos) continue;
                const fs::path out = destination / entry.name;
                if (fs::exists(out, error)) continue;
                const int fd = AndroidStorage::open_document(entry.uri);
                if (fd < 0) continue;
                std::vector<u8> bytes;
                u8 buffer[65536];
                for (;;) {
                    const ssize_t n = ::read(fd, buffer, sizeof(buffer));
                    if (n <= 0) break;
                    bytes.insert(bytes.end(), buffer, buffer + n);
                }
                ::close(fd);
                if (!bytes.empty() &&
                    SDL_SaveFile(out.string().c_str(), bytes.data(), bytes.size())) {
                    ++copied;
                }
            }
        }
    } else
#endif
    if (fs::is_directory(games_folder, error)) {
        for (const auto& folder : fs::directory_iterator(games_folder, error)) {
            if (!folder.is_directory(error) ||
                !is_cover_folder(folder.path().filename().string())) {
                continue;
            }
            for (const auto& entry : fs::directory_iterator(folder.path(), error)) {
                const std::string name = entry.path().filename().string();
                if (!entry.is_regular_file(error) || !is_cover_image(name)) continue;
                const fs::path out = destination / name;
                if (fs::exists(out, error)) continue;
                if (fs::copy_file(entry.path(), out, error)) ++copied;
            }
        }
    }
    if (copied > 0) SDL_Log("Imported %zu cover image%s", copied, copied == 1 ? "" : "s");
}

// The pack built by tools/covers/make_cover_pack.py. A different one can be
// set as library.cover_pack_url in the settings file.
constexpr const char* kDefaultCoverPackUrl =
    "https://raw.githubusercontent.com/izzy2lost/a3DO-covers/main/covers/";

void App::start_cover_download() {
    if (!cover_download_) cover_download_ = std::make_unique<CoverDownloader>();
    http_fetch_prepare();
    const std::string url = settings_->get(settings_key::kCoverPackUrl, kDefaultCoverPackUrl);
    cover_download_->start(url, covers_directory(isportable), http_fetch);
}

void App::refresh_covers() {
    namespace fs = std::filesystem;
    std::error_code error;
    const std::string directory = covers_directory(isportable);
    std::vector<std::string> files;
    for (const auto& entry : fs::directory_iterator(directory, error)) {
        const std::string name = entry.path().filename().string();
        if (entry.is_regular_file(error) && is_cover_image(name)) files.push_back(name);
    }
    ui_->set_cover_files(directory, files);
    SDL_Log("Covers: %zu image%s in %s", files.size(), files.size() == 1 ? "" : "s",
            directory.c_str());
}

void App::save_settings() {
    settings_->set_int(settings_key::kRegion,
                       retro3do_get_region(emu_) == RETRO3DO_REGION_PAL ? 1 : 0);
    settings_->set_int(settings_key::kCpuScale,
                       static_cast<int>(retro3do_get_cpu_scale_percent(emu_)));
    settings_->set_int(settings_key::kRenderScale,
                       static_cast<int>(retro3do_get_render_scale(emu_)));
    touch_->save_layout(*settings_);
    settings_->set_bool(settings_key::kPerformanceHud,
                        ui_->performance_visible());
    settings_->set_bool(settings_key::kCheevosToasts, ui_->cheevos_toasts());
    settings_->set(settings_key::kRendererBackend,
                   ui_->renderer_backend() == 1   ? "vulkan"
                   : ui_->renderer_backend() == 2 ? "opengl"
                                                  : "auto");
    settings_->set_bool(settings_key::kLibraryCoverView, ui_->cover_view());
    settings_->set_bool(settings_key::kAspectWidescreen, ui_->widescreen());
    settings_->set_bool(settings_key::kBezel, ui_->bezel());
    settings_->set_bool(settings_key::kCrtEffect, ui_->crt_effect());
    settings_->set(settings_key::kRetroMediaCardType,
                   ui_->retro_media_type());
    save_library();
    settings_->save();
}

// ---------------------------------------------------------------------------
// Audio
// ---------------------------------------------------------------------------
bool App::start_audio() {
    SDL_AudioSpec spec;
    spec.format = SDL_AUDIO_S16;
    spec.channels = 2;
    spec.freq = RETRO3DO_SAMPLE_RATE;

    // A stream rather than a callback: SDL does the resampling if the device
    // will not take 44.1 kHz, which on a phone it frequently will not.
    audio_stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK,
                                              &spec, nullptr, nullptr);
    if (audio_stream_ == nullptr) {
        // Audio not being available is not fatal. A device with no output, or
        // one whose audio server is busy, should still run the emulator.
        SDL_Log("Audio unavailable, continuing silently: %s", SDL_GetError());
        return false;
    }
    // Prime the stream before starting it. Feeding invented silence to reach
    // the target made startup and mode changes appear as audio underruns.
    audio_started_ = false;
    return true;
}

void App::stop_audio() {
    if (audio_stream_ != nullptr) {
        SDL_DestroyAudioStream(audio_stream_);
        audio_stream_ = nullptr;
    }
    audio_started_ = false;
}

void App::feed_audio() {
    if (audio_stream_ == nullptr) {
        return;
    }

    // Keep roughly two frames queued. Less and any hitch is audible; more and
    // input starts to feel detached from the sound.
    // One stereo pair: two channels of signed 16-bit, which is the layout the
    // core hands over and the format the stream was opened with, so nothing in
    // between has to convert anything.
    constexpr int kFrameBytes = 2 * static_cast<int>(sizeof(int16_t));
    constexpr int kTargetQueuedBytes = (RETRO3DO_SAMPLE_RATE / 30) * kFrameBytes;

    int queued = SDL_GetAudioStreamQueued(audio_stream_);
    if (queued >= kTargetQueuedBytes) {
        return;
    }

    int16_t chunk[1024 * 2];
    int wanted = (kTargetQueuedBytes - queued) / kFrameBytes;
    const int available = static_cast<int>(retro3do_audio_available(emu_));
    if (!audio_started_ && available < wanted) {
        return;
    }
    if (wanted > available) {
        wanted = available;
    }
    while (wanted > 0) {
        const u32 count = static_cast<u32>(wanted > 1024 ? 1024 : wanted);
        retro3do_audio_pull(emu_, chunk, count);
        SDL_PutAudioStreamData(audio_stream_, chunk,
                               static_cast<int>(count) * kFrameBytes);
        wanted -= static_cast<int>(count);
    }
    if (!audio_started_) {
        SDL_ResumeAudioStreamDevice(audio_stream_);
        audio_started_ = true;
    }
}

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------
namespace {

// The application used to hold a reference to the machine's pad state and write
// to it directly. The core owns the pads now and they are reached by handle, so
// this is the two-line adapter that keeps the mapping below reading as a table
// of controller buttons against 3DO buttons instead of forty repetitions of the
// same handle argument.
struct PadWriter {
    retro3do_t* emu;

    void press(u32 pad, retro3do_pad_button button, bool down) const {
        retro3do_pad_press(emu, pad, button, down ? 1 : 0);
    }
    void set_connected(u32 pad, bool connected) const {
        retro3do_pad_connect(emu, pad, connected ? 1 : 0);
    }
};

}  // namespace

void App::apply_keyboard(int scancode, bool down) {
    const PadWriter pads{emu_};
    switch (scancode) {
        case SDL_SCANCODE_UP:     pads.press(0, RETRO3DO_PAD_UP, down); break;
        case SDL_SCANCODE_DOWN:   pads.press(0, RETRO3DO_PAD_DOWN, down); break;
        case SDL_SCANCODE_LEFT:   pads.press(0, RETRO3DO_PAD_LEFT, down); break;
        case SDL_SCANCODE_RIGHT:  pads.press(0, RETRO3DO_PAD_RIGHT, down); break;
        case SDL_SCANCODE_Z:      pads.press(0, RETRO3DO_PAD_A, down); break;
        case SDL_SCANCODE_X:      pads.press(0, RETRO3DO_PAD_B, down); break;
        case SDL_SCANCODE_C:      pads.press(0, RETRO3DO_PAD_C, down); break;
        case SDL_SCANCODE_RETURN: pads.press(0, RETRO3DO_PAD_PLAY, down); break;
        case SDL_SCANCODE_SPACE:  pads.press(0, RETRO3DO_PAD_STOP, down); break;
        case SDL_SCANCODE_Q:      pads.press(0, RETRO3DO_PAD_LEFT_SHIFT, down); break;
        case SDL_SCANCODE_W:      pads.press(0, RETRO3DO_PAD_RIGHT_SHIFT, down); break;
        default: break;
    }
}

int App::pad_slot_for(u32 joystick_id) const {
    for (int slot = 0; slot < static_cast<int>(RETRO3DO_MAX_PADS); ++slot) {
        if (gamepads_[slot] != nullptr &&
            SDL_GetGamepadID(gamepads_[slot]) == joystick_id) {
            return slot;
        }
    }
    for (SDL_Gamepad* remote : remotes_) {
        if (SDL_GetGamepadID(remote) == joystick_id) return 0;
    }
    return -1;
}

bool App::is_remote(u32 joystick_id) const {
    for (SDL_Gamepad* remote : remotes_) {
        if (SDL_GetGamepadID(remote) == joystick_id) return true;
    }
    return false;
}

namespace {

// A remote rather than a controller. Android TV reports its IR receiver, a
// Bluetooth remote and even a search key as gamepads, and their button lists
// cannot be trusted (an IR receiver claims all 36). What they lack is axes:
// every real controller has at least two, sticks or a d-pad reported as a
// hat's X and Y, while these have none or one.
bool is_remote_like(SDL_Gamepad* pad) {
    return SDL_GetNumJoystickAxes(SDL_GetGamepadJoystick(pad)) < 2;
}

}  // namespace

// A 3DO chains its pads: the machine sees one serial stream with every
// connected pad in it, which is why it needs no multitap and why four-player
// games exist for it at all. So a second controller is a second pad, not a
// second view of the first.
//
// A controller keeps its slot until it is unplugged. Compacting the list when
// player two leaves would hand player three's pad to player two mid-game.
void App::open_gamepad(u32 which) {
    if (pad_slot_for(which) >= 0) {
        return;
    }
    if (SDL_Gamepad* probe = SDL_OpenGamepad(which)) {
        if (is_remote_like(probe)) {
            remotes_.push_back(probe);
            SDL_Log("Remote %s drives pad 1", SDL_GetGamepadName(probe));
            return;
        }
        SDL_CloseGamepad(probe);
    }
    for (int slot = 0; slot < static_cast<int>(RETRO3DO_MAX_PADS); ++slot) {
        if (gamepads_[slot] != nullptr) {
            continue;
        }
        SDL_Gamepad* pad = SDL_OpenGamepad(which);
        if (pad == nullptr) {
            return;
        }
        gamepads_[slot] = pad;
        axis_direction_[slot][0] = 0;
        axis_direction_[slot][1] = 0;
        retro3do_pad_connect(emu_, static_cast<u32>(slot), 1);
        touch_->set_physical_gamepad_present(true);
        SDL_Log("Controller %s is 3DO pad %d", SDL_GetGamepadName(pad), slot + 1);
        return;
    }
}

void App::close_gamepad(u32 which) {
    for (auto it = remotes_.begin(); it != remotes_.end(); ++it) {
        if (SDL_GetGamepadID(*it) == which) {
            SDL_CloseGamepad(*it);
            remotes_.erase(it);
            return;
        }
    }
    const int slot = pad_slot_for(which);
    if (slot < 0) {
        return;
    }
    SDL_CloseGamepad(gamepads_[slot]);
    gamepads_[slot] = nullptr;

    // Release anything that was held when it went, or the game keeps running
    // in whatever direction the player was pushing.
    const PadWriter pads{emu_};
    for (u32 b = 0; b < static_cast<u32>(RETRO3DO_PAD_COUNT); ++b) {
        pads.press(static_cast<u32>(slot), static_cast<retro3do_pad_button>(b), false);
    }
    // Slot zero is always attached: it is what the keyboard and the on-screen
    // controls drive, and a machine with no pad in it is not a state worth
    // reproducing.
    if (slot != 0) {
        pads.set_connected(static_cast<u32>(slot), false);
    }

    bool any = false;
    for (SDL_Gamepad* g : gamepads_) {
        any = any || (g != nullptr);
    }
    touch_->set_physical_gamepad_present(any);
}

void App::apply_gamepad_button(int slot, int button, bool down) {
    const PadWriter pads{emu_};
    const u32 pad = static_cast<u32>(slot);
    switch (button) {
        case SDL_GAMEPAD_BUTTON_DPAD_UP:    pads.press(pad, RETRO3DO_PAD_UP, down); break;
        case SDL_GAMEPAD_BUTTON_DPAD_DOWN:  pads.press(pad, RETRO3DO_PAD_DOWN, down); break;
        case SDL_GAMEPAD_BUTTON_DPAD_LEFT:  pads.press(pad, RETRO3DO_PAD_LEFT, down); break;
        case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: pads.press(pad, RETRO3DO_PAD_RIGHT, down); break;
        // The 3DO's three face buttons sit in a row, A B C from the left. On a
        // modern controller the bottom and right buttons are the two that fall
        // under the thumb, so they take A and B, and C goes to the left one -
        // which leaves the top button free rather than putting C somewhere it
        // cannot be reached in a hurry.
        case SDL_GAMEPAD_BUTTON_SOUTH:      pads.press(pad, RETRO3DO_PAD_A, down); break;
        case SDL_GAMEPAD_BUTTON_EAST:       pads.press(pad, RETRO3DO_PAD_B, down); break;
        case SDL_GAMEPAD_BUTTON_WEST:       pads.press(pad, RETRO3DO_PAD_C, down); break;
        case SDL_GAMEPAD_BUTTON_START:      pads.press(pad, RETRO3DO_PAD_PLAY, down); break;
        case SDL_GAMEPAD_BUTTON_BACK:       pads.press(pad, RETRO3DO_PAD_STOP, down); break;
        case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER:  pads.press(pad, RETRO3DO_PAD_LEFT_SHIFT, down); break;
        case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: pads.press(pad, RETRO3DO_PAD_RIGHT_SHIFT, down); break;
        default: break;
    }
}

// An analogue stick standing in for a d-pad.
//
// The 3DO pad has no stick, so every direction a game can read is a switch -
// but most controllers people own now put the stick where the thumb goes and
// leave the d-pad as the awkward one. Without this a modern controller looks
// dead in a game that only reads directions.
//
// Two thresholds rather than one. A stick resting near a single threshold
// crosses it repeatedly on the smallest movement, and a direction that flickers
// on and off is worse than one that does not work: it walks a menu cursor away
// on its own. Pushing IN takes more than letting go does.
void App::apply_gamepad_axis(int slot, int axis, s16 value) {
    const PadWriter pads{emu_};
    const u32 pad = static_cast<u32>(slot);

    // The shoulder buttons are the 3DO's only shoulder controls, so a trigger
    // pulled counts as the same press. A trigger rests at zero rather than
    // centred, so it needs its own threshold and no direction at all.
    if (axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER ||
        axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) {
        constexpr s16 kTriggerOn = 12000;
        const retro3do_pad_button button = (axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER)
                                     ? RETRO3DO_PAD_LEFT_SHIFT
                                     : RETRO3DO_PAD_RIGHT_SHIFT;
        pads.press(pad, button, value > kTriggerOn);
        return;
    }

    int index;
    retro3do_pad_button negative;
    retro3do_pad_button positive;
    if (axis == SDL_GAMEPAD_AXIS_LEFTX) {
        index = 0; negative = RETRO3DO_PAD_LEFT; positive = RETRO3DO_PAD_RIGHT;
    } else if (axis == SDL_GAMEPAD_AXIS_LEFTY) {
        index = 1; negative = RETRO3DO_PAD_UP; positive = RETRO3DO_PAD_DOWN;
    } else {
        return;   // the right stick has nothing on this machine to drive
    }

    constexpr s16 kPushIn = 16000;    // about half deflection
    constexpr s16 kLetGo  = 9000;

    s8& held = axis_direction_[slot][index];
    s8 wanted = held;
    if (held == 0) {
        if (value >  kPushIn) wanted =  1;
        if (value < -kPushIn) wanted = -1;
    } else if (held > 0) {
        if (value < kLetGo) wanted = (value < -kPushIn) ? -1 : 0;
    } else {
        if (value > -kLetGo) wanted = (value > kPushIn) ? 1 : 0;
    }
    if (wanted == held) {
        return;
    }
    held = wanted;
    pads.press(pad, negative, wanted < 0);
    pads.press(pad, positive, wanted > 0);
}

void App::tick() {
    handle_events();

    // Android destroys or detaches the native surface while another app is in
    // front. Rendering even one more frame after WILL_ENTER_BACKGROUND can
    // make SDL_RenderPresent dereference that dead surface. These lifecycle
    // events are delivered only to an event watch, so the atomic flag is also
    // checked again immediately before presentation.
    const u64 resume_after =
        render_resume_after_ms_.load(std::memory_order_acquire);
    if (backgrounded_.load(std::memory_order_acquire) ||
        (resume_after != 0 && SDL_GetTicks() < resume_after)) {
        if (!lifecycle_pause_applied_) {
            touch_->release_all();
            retro3do_set_paused(emu_, true);
            lifecycle_pause_applied_ = true;
        }
        if (backgrounded_.load(std::memory_order_acquire)) suspend_renderer();
        SDL_Delay(16);
        return;
    }
    if (renderer_suspended_ && !resume_renderer()) {
        running_ = false;
        return;
    }
    render_resume_after_ms_.store(0, std::memory_order_release);
    if (lifecycle_pause_applied_) {
        retro3do_set_paused(emu_, !emulating_);
        lifecycle_pause_applied_ = false;
    }

    feed_audio();
    save_nvram();

    const BiosImport imported_bios = AndroidStorage::consume_bios_import();
    if (imported_bios.ready) {
        if (imported_bios.success) {
            use_custom_bios(imported_bios.path, imported_bios.name);
        } else {
            ui_->set_bios_status(settings_->get(settings_key::kBiosSource) == "custom",
                                 settings_->get(settings_key::kBiosSource) == "custom"
                                     ? settings_->get(settings_key::kBiosName)
                                     : kBuiltinBiosName,
                                 imported_bios.message);
        }
    }

    const GpuDriverImport imported_driver =
        AndroidStorage::consume_gpu_driver_import();
    if (imported_driver.ready) {
        if (imported_driver.success) {
            settings_->set(settings_key::kGpuDriverName, imported_driver.name);
            settings_->set(settings_key::kGpuDriverDirectory,
                           imported_driver.directory);
            settings_->set(settings_key::kGpuDriverLibrary,
                           imported_driver.library);
            ui_->configure_video(1, ui_->widescreen(), ui_->bezel(),
                                 ui_->crt_effect(), imported_driver.name);
            ui_->set_gpu_driver_status(imported_driver.name,
                                       imported_driver.message);
        } else {
            ui_->set_gpu_driver_status(
                settings_->get(settings_key::kGpuDriverName),
                imported_driver.message);
        }
        save_settings();
    }

    if (cover_download_) {
        const CoverDownloader::Status status = cover_download_->status();
        ui_->set_cover_download_status(status.running, status.done, status.total,
                                       status.message);
        // Show covers as they arrive rather than all at the end.
        if (cover_download_->take_finished() ||
            (status.running && status.fetched - covers_shown_ >= 10)) {
            covers_shown_ = status.running ? status.fetched : 0;
            refresh_covers();
        }
    }

    const RetroMediaResult retro_media =
        AndroidStorage::consume_retro_media_result();
    if (retro_media.ready) {
        if (retro_media.success) {
            ui_->set_retro_media_status(
                retro_media.email, retro_media.credits,
                retro_media.free_remaining, retro_media.is_admin, false,
                retro_media.message);
            if (retro_media.operation == "SYNC") load_retro_media_artwork();
            if (retro_media.operation == "CATALOGUE") {
                ui_->set_retro_media_catalogue(
                    AndroidStorage::retro_media_catalogue());
            }
            if (retro_media.operation == "DOWNLOAD") {
                scan_games_folder(
                    settings_->get(settings_key::kGamesFolderName),
                    settings_->get(settings_key::kGamesFolderPath));
            }
        } else if (retro_media.operation == "STATUS" ||
                   retro_media.message.find("session expired") !=
                       std::string::npos) {
            ui_->set_retro_media_status("", 0, 0, false, false,
                                        retro_media.message);
        } else {
            ui_->set_retro_media_error(retro_media.message);
        }
    }

    // Frames per second, smoothed, for the overlay. Measured across the whole
    // turn of the loop, so it reflects what the user actually sees.
    static Uint64 last_counter = SDL_GetPerformanceCounter();
    static double smoothed_fps = 0.0;
    const Uint64 now = SDL_GetPerformanceCounter();
    const double elapsed =
        static_cast<double>(now - last_counter) / SDL_GetPerformanceFrequency();
    last_counter = now;
    if (elapsed > 0.0) {
        const double instant = 1.0 / elapsed;
        smoothed_fps = smoothed_fps == 0.0 ? instant
                                           : smoothed_fps * 0.9 + instant * 0.1;
    }

    // Two different rates, and the difference matters: the emulator's frame
    // rate says whether the machine is keeping up, while the display's says
    // whether the app feels smooth. Showing the display rate alone would hide
    // a machine running at half speed behind a perfectly smooth window.
    retro3do_stats emu;
    retro3do_get_stats(emu_, &emu);
    refresh_screen_shape();
    update_cheevos();
    const UiIntent intent =
        ui_->build(emu_, emulating_, smoothed_fps, emu.emulated_fps,
                   emu.frame_ms, emu.audio_underruns, *touch_);
    update_gesture_exclusion();

    if (intent.games_folder_chosen) {
        scan_games_folder(intent.folder_name, intent.folder_path);
    }
    if (intent.setup_finished) {
        settings_->set_bool(settings_key::kSetupComplete, true);
        save_settings();
    }
    if (intent.download_covers) start_cover_download();
    if (intent.cancel_cover_download && cover_download_) cover_download_->cancel();
    if (intent.rescan_games) {
        scan_games_folder(settings_->get(settings_key::kGamesFolderName),
                          settings_->get(settings_key::kGamesFolderPath));
    }
    if (intent.import_gpu_driver) {
        AndroidStorage::pick_gpu_driver_package();
        ui_->set_gpu_driver_status(
            settings_->get(settings_key::kGpuDriverName),
            "Choose an ADPKG/ZIP driver package");
    }
    if (intent.use_system_gpu_driver) {
        settings_->remove(settings_key::kGpuDriverName);
        settings_->remove(settings_key::kGpuDriverDirectory);
        settings_->remove(settings_key::kGpuDriverLibrary);
        ui_->configure_video(ui_->renderer_backend(), ui_->widescreen(),
                             ui_->bezel(), ui_->crt_effect(), "");
        ui_->set_gpu_driver_status("", "System driver selected - restart to apply");
        save_settings();
    }
    if (intent.cheevos_sign_in && cheevos_) {
        cheevos_token_saved_ = false;
        cheevos_->sign_in(intent.cheevos_user, intent.cheevos_password);
    }
    if (intent.cheevos_sign_out && cheevos_) {
        cheevos_->sign_out();
        cheevos::forget_saved_login(Storage::writable_directory(isportable));
        cheevos_token_saved_ = false;
    }
    if (intent.retro_media_login) {
        AndroidStorage::begin_retro_media_login(intent.retro_media_email,
                                                intent.retro_media_password);
    }
    if (intent.retro_media_logout) {
        AndroidStorage::begin_retro_media_logout();
    }
    if (intent.retro_media_artwork_changed) {
        load_retro_media_artwork();
    }
    if (intent.retro_media_sync) {
        std::vector<std::string> names;
        names.reserve(library_.games().size());
        for (const LibraryGame& game : library_.games()) {
            names.push_back(game.name);
        }
        AndroidStorage::begin_retro_media_sync(names,
                                               ui_->retro_media_type());
    }
    if (intent.retro_media_catalogue) {
        AndroidStorage::begin_retro_media_catalogue(intent.retro_media_search);
    }
    if (intent.retro_media_download) {
        AndroidStorage::begin_retro_media_download(
            intent.retro_media_slug,
            settings_->get(settings_key::kGamesFolderPath));
    }

    if (intent.pick_bios) {
        // Android: the system picker copies the file into private storage and
        // the result is collected by consume_bios_import below.
        AndroidStorage::pick_bios_file();
    }
    if (intent.use_builtin_bios) {
        begin_bios_change();
        settings_->set(settings_key::kBiosSource, "builtin");
        settings_->remove(settings_key::kBiosPath);
        settings_->remove(settings_key::kBiosName);
        apply_bios_selection();
        finish_bios_change();
    }
    if (intent.bios_chosen && !intent.bios_path.empty()) {
        // Desktop: a path from the file browser.
        use_custom_bios(intent.bios_path, intent.bios_name);
    }
    if (intent.start_demo) {
        // Stop at a frame boundary before replacing the ROM. The demo never
        // changes the remembered user BIOS and deliberately runs with no disc.
        retro3do_set_paused(emu_, true);
        retro3do_eject_disc(emu_);
        if (cheevos_) cheevos_->remove_disc();
        if (retro3do_load_demo(emu_)) {
            retro3do_reset(emu_);
            emulating_ = true;
            retro3do_set_paused(emu_, false);
            SDL_Log("Started built-in original demo ROM");
        } else {
            emulating_ = false;
            SDL_Log("%s", retro3do_last_error(emu_));
        }
    }
    bool selected_disc_ready = false;
    if (intent.disc_chosen && !intent.disc_path.empty()) {
        if (open_disc(intent.disc_path, intent.disc_name)) {
            settings_->set(settings_key::kDiscPath, intent.disc_path);
            settings_->set(settings_key::kDiscName, intent.disc_name);
            if (!AndroidStorage::available()) {
                remember_game(intent.disc_name, intent.disc_path);
            }
            save_settings();
            selected_disc_ready = true;
            // A new game brings its own NVRAM; a disc swap mid-game keeps it.
            if (intent.start_disc) use_game_nvram(disc_title_);
            // A disc swap mid-game keeps the set; a new game loads its own.
            identify_disc_for_cheevos(!intent.start_disc);
            retro3do_disc_info disc;
            if (retro3do_get_disc_info(emu_, &disc)) {
                SDL_Log("Disc inserted (%u sectors)", disc.sector_count);
            }
        } else {
            if (intent.start_disc) ui_->show_launcher();
            SDL_Log("%s", retro3do_last_error(emu_));
        }
    }
    if (intent.eject) {
        if (cheevos_) cheevos_->remove_disc();
        retro3do_eject_disc(emu_);
        save_state_dir_.clear();
        ui_->set_save_state_dir({});
    }
    if (intent.save_state_slot != 0) save_state_slot(intent.save_state_slot);
    if (intent.load_state_slot != 0) load_state_slot(intent.load_state_slot);
    if (intent.reset) {
        if (cheevos_) cheevos_->on_machine_reset();
        retro3do_request_reset(emu_);
        emulating_ = (retro3do_bios_loaded(emu_) != 0);
        retro3do_set_paused(emu_, !emulating_);
    }
    if (intent.start_disc && selected_disc_ready) {
        retro3do_request_reset(emu_);
        emulating_ = (retro3do_bios_loaded(emu_) != 0);
        retro3do_set_paused(emu_, !emulating_);
    }
    if (intent.toggle_pause) {
        emulating_ = !emulating_;
        retro3do_set_paused(emu_, !emulating_);
    }
    if (intent.region_changed) {
        // A region change resizes the framebuffer, so the emulator must not be
        // midway through a frame when it happens.
        retro3do_set_paused(emu_, true);
        retro3do_set_region(emu_, intent.set_region_pal ? RETRO3DO_REGION_PAL
                                                        : RETRO3DO_REGION_NTSC);
        // No buffer to resize here any more: the core notices the field it is
        // producing has changed shape and re-sizes its own mailbox, which is
        // the only place that ever knew both sizes at once.
        retro3do_set_paused(emu_, !emulating_);
        save_settings();
    }
    if (intent.cpu_scale_changed) {
        retro3do_set_cpu_scale_percent(emu_, intent.cpu_scale_percent);
        save_settings();
    }
    if (intent.render_scale_changed) {
        // Takes effect at the emulator's next frame; frames report their own
        // size, so the texture follows without any further help.
        retro3do_set_render_scale(emu_, intent.render_scale);
        save_settings();
    }
    if (intent.toggle_touch_controls) {
        touch_->set_visible(!touch_->enabled());
        if (!touch_->enabled()) touch_->set_editing(false);
        save_settings();
    }
    if (intent.toggle_layout_edit) {
        touch_->set_editing(!touch_->editing());
        if (!touch_->editing()) save_settings();
    }
    if (intent.reset_touch_layout) {
        int window_w = 0;
        int window_h = 0;
        SDL_GetWindowSize(window_, &window_w, &window_h);
        touch_->reset_layout(window_w, window_h);
        save_settings();
    }
    if (intent.ui_settings_changed) {
        save_settings();
    }
    if (intent.touch_layout_changed) save_settings();
    if (intent.quit) {
        running_ = false;
    }

    if (backgrounded_.load(std::memory_order_acquire)) return;

    SDL_SetRenderDrawColor(renderer_, 8, 8, 10, 255);
    SDL_RenderClear(renderer_);

    // The picture is placed in framebuffer pixels, so draw it at 1:1.
    // The touch pad is part of ImGui and uses window points like the menus.
    //
    // The UI sets the window target's render scale to the display's pixel
    // density, which is what lets ImGui lay out in points on a Retina panel.
    // SDL keeps scale per render target, and the UI's reset to 1.0 runs after
    // it has already switched to its own texture, so the window target keeps
    // the density scale for good. Anything then placed at pixel coordinates
    // comes out multiplied by 3 on a phone and 2 on a tablet: the picture ran
    // off the side of a wide screen and overscaled a 4:3 one, the bezel and
    // CRT overlay were magnified with it, and the pad was pushed off-screen.
    // The UI itself is unaffected because it composites its texture with no
    // destination rectangle, which SDL resolves against the scaled target.
    float previous_scale_x = 1.0f;
    float previous_scale_y = 1.0f;
    SDL_GetRenderScale(renderer_, &previous_scale_x, &previous_scale_y);
    SDL_SetRenderScale(renderer_, 1.0f, 1.0f);

    present();

    SDL_SetRenderScale(renderer_, previous_scale_x, previous_scale_y);

    ui_->render(renderer_);
    if (backgrounded_.load(std::memory_order_acquire)) return;
    SDL_RenderPresent(renderer_);
}

// How much of a frame is actually a picture: pixels differing from that frame's
// commonest colour.
//
// Counting non-black pixels instead stops measuring anything the moment a title
// programs a non-black background - every pixel is then "lit" and a blank screen
// scores full marks. This is the same measure gamecheck applies to the core, so
// the two report comparable numbers.
static int lit_pixel_count(const u32* pixels, int count) {
    std::unordered_map<u32, int> histogram;
    for (int i = 0; i < count; ++i) {
        ++histogram[pixels[i]];
    }
    int commonest = 0;
    for (const auto& entry : histogram) {
        commonest = entry.second > commonest ? entry.second : commonest;
    }
    return count - commonest;
}

int App::run() {
    selftest_started_ms_ = SDL_GetTicks();
    while (running_) {
        tick();
        ++display_frames_;

        if (selftest_seconds_ > 0.0) {
            const double elapsed =
                static_cast<double>(SDL_GetTicks() - selftest_started_ms_) / 1000.0;
            if (elapsed >= selftest_seconds_) {
                running_ = false;
            }
        }
    }

    if (selftest_seconds_ > 0.0) {
        retro3do_stats stats;
        retro3do_get_stats(emu_, &stats);
        selftest_.frames_emulated = stats.frames_emulated;
        selftest_.display_frames = display_frames_;
        selftest_.emulated_fps = stats.emulated_fps;

        retro3do_frame frame;
        if (retro3do_current_frame(emu_, &frame) != 0) {
            selftest_.lit_pixels = lit_pixel_count(frame.pixels,
                                                   frame.width * frame.height);
        }
        // A machine that emulated nothing, or one whose picture never stopped
        // being a single flat colour, has failed however cleanly it exited.
        selftest_.ok = selftest_.frames_emulated > 0 &&
                       selftest_.display_frames > 0 &&
                       selftest_.lit_pixels > 0;

        SDL_Log("selftest: %llu frames emulated (%.1f fps), %llu displayed, "
                "%d lit pixels -- %s",
                static_cast<unsigned long long>(selftest_.frames_emulated),
                selftest_.emulated_fps,
                static_cast<unsigned long long>(selftest_.display_frames),
                selftest_.lit_pixels, selftest_.ok ? "PASS" : "FAIL");
        return selftest_.ok ? 0 : 1;
    }
    return 0;
}

}  // namespace retro3do
