#include "input/touch_input.h"
#include "common/display_layout.h"
#include "common/log.h"
#include "input/three_finger_swipe.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace carplay {

namespace {
constexpr const char* kTag = "touch";
constexpr int kMaxSlots = 16;
constexpr int kDispW = 1200; // X11 root window width (portrait screen)
constexpr int kDispH = 1920; // X11 root window height

// The Atmel maXTouch evdev axes are both 0..4095. QtCar transforms them with
// "rotate:90,range:4096,invertX" into the 1200x1920 portrait coordinate system:
//   screen_x = (1 - raw_y / 4095) * 1200
//   screen_y = (raw_x / 4095) * 1920
// Verified against the i2v virtual touch device (raw 71,742 -> virtual 984,34).
// We read the raw device passively and apply the equivalent mapping here.
// `CARPLAY_TOUCH_TRANSFORM` allows field calibration without rebuilding:
//   swap_x (default), swap_xy, swap_y, swap, direct, direct_x, direct_y, direct_xy
enum class TouchTransform { SwapXY, SwapX, SwapY, Swap, Direct, DirectX, DirectY, DirectXY };

TouchTransform parse_transform(const char* s) {
    if (!s || !*s) return TouchTransform::SwapX;
    const std::string v(s);
    if (v == "swap_x") return TouchTransform::SwapX;
    if (v == "swap_y") return TouchTransform::SwapY;
    if (v == "swap") return TouchTransform::Swap;
    if (v == "direct") return TouchTransform::Direct;
    if (v == "direct_x") return TouchTransform::DirectX;
    if (v == "direct_y") return TouchTransform::DirectY;
    if (v == "direct_xy") return TouchTransform::DirectXY;
    return TouchTransform::SwapX;
}

const char* transform_name(TouchTransform t) {
    switch (t) {
        case TouchTransform::SwapX: return "swap_x";
        case TouchTransform::SwapY: return "swap_y";
        case TouchTransform::Swap: return "swap";
        case TouchTransform::Direct: return "direct";
        case TouchTransform::DirectX: return "direct_x";
        case TouchTransform::DirectY: return "direct_y";
        case TouchTransform::DirectXY: return "direct_xy";
        case TouchTransform::SwapXY: return "swap_xy";
        default: return "swap_x";
    }
}

struct Slot {
    int tracking_id = -1;
    int raw_x = 0;
    int raw_y = 0;
    int sx = 0;
    int sy = 0;
    bool active = false;
    bool captured = false; // true if touch-down landed inside active CarPlay card
    bool dirty = false;
    bool is_new = false;
    bool is_up = false;
};

double norm_axis(int raw, int amin, int amax) {
    if (amax <= amin) return 0.0;
    return std::clamp(static_cast<double>(raw - amin) / (amax - amin), 0.0, 1.0);
}

int map_screen(double n, int screen_max) {
    return std::clamp(static_cast<int>(n * screen_max + 0.5), 0, screen_max);
}

void map_touch(int rx, int ry, const struct input_absinfo& ax, const struct input_absinfo& ay,
               TouchTransform t, int& sx, int& sy) {
    const double nx = norm_axis(rx, ax.minimum, ax.maximum);
    const double ny = norm_axis(ry, ay.minimum, ay.maximum);
    double ux = nx, uy = ny;
    switch (t) {
        case TouchTransform::SwapXY:  ux = 1.0 - ny; uy = 1.0 - nx; break;
        case TouchTransform::SwapX:   ux = 1.0 - ny; uy = nx;        break;
        case TouchTransform::SwapY:   ux = ny;       uy = 1.0 - nx; break;
        case TouchTransform::Swap:    ux = ny;       uy = nx;        break;
        case TouchTransform::DirectX: ux = 1.0 - nx; uy = ny;        break;
        case TouchTransform::DirectY: ux = nx;       uy = 1.0 - ny; break;
        case TouchTransform::DirectXY:ux = 1.0 - nx; uy = 1.0 - ny; break;
        case TouchTransform::Direct:  break;
    }
    sx = map_screen(ux, kDispW - 1);
    sy = map_screen(uy, kDispH - 1);
}
} // namespace

TouchInput::TouchInput(std::string evdev_path, const EglRenderer& renderer, TouchCb on_touch, SwipeCb on_swipe)
    : evdev_path_(std::move(evdev_path)), renderer_(renderer), on_touch_(std::move(on_touch)),
      on_swipe_(std::move(on_swipe)) {}

TouchInput::~TouchInput() {
    stop();
}

bool TouchInput::start() {
    if (worker_.joinable()) return true;
    stop_.store(false);
    worker_ = std::thread(&TouchInput::run_loop, this);
    return true;
}

void TouchInput::stop() {
    stop_.store(true);
    if (worker_.joinable()) worker_.join();
}

void TouchInput::run_loop() {
    int fd = ::open(evdev_path_.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        LOGW(kTag, "cannot open %s (%s); touch input disabled",
             evdev_path_.c_str(), std::strerror(errno));
        return;
    }

    struct input_absinfo abs_x {}, abs_y {};
    ::ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &abs_x);
    ::ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &abs_y);
    const TouchTransform transform = parse_transform(::getenv("CARPLAY_TOUCH_TRANSFORM"));
    LOGI(kTag, "passive touch opened %s (X=%d..%d Y=%d..%d, NO EVIOCGRAB, screen=%dx%d, map=%s)",
         evdev_path_.c_str(), abs_x.minimum, abs_x.maximum, abs_y.minimum, abs_y.maximum,
         kDispW, kDispH, transform_name(transform));

    Slot slots[kMaxSlots];
    int cur_slot = 0;
    bool was_visible = false;
    ThreeFingerSwipe swipe;
    std::vector<HidTouchContact> last_sent;

    while (!stop_.load()) {
        WindowLiveState ws = renderer_.live_state();
        if (was_visible && !ws.visible) {
            // Release any active CarPlay contacts when window auto-hides
            bool had_cap = false;
            for (int s = 0; s < kMaxSlots; ++s) {
                if (slots[s].captured) {
                    slots[s].captured = false;
                    had_cap = true;
                }
            }
            if (had_cap && on_touch_) {
                on_touch_({});
            }
        }
        was_visible = ws.visible;

        struct pollfd p { fd, POLLIN, 0 };
        int prc = ::poll(&p, 1, 50);
        if (prc <= 0) continue;

        struct input_event evs[64];
        for (;;) {
            ssize_t n = ::read(fd, evs, sizeof(evs));
            if (n <= 0) break;
            int cnt = static_cast<int>(n / static_cast<ssize_t>(sizeof(struct input_event)));
            for (int i = 0; i < cnt; ++i) {
                const auto& e = evs[i];
                if (e.type == EV_ABS) {
                    if (e.code == ABS_MT_SLOT) {
                        if (e.value >= 0 && e.value < kMaxSlots) cur_slot = e.value;
                    } else if (e.code == ABS_MT_TRACKING_ID) {
                        if (e.value >= 0) {
                            slots[cur_slot].tracking_id = e.value;
                            slots[cur_slot].active = true;
                            slots[cur_slot].captured = false;
                            slots[cur_slot].is_new = true;
                            slots[cur_slot].dirty = true;
                        } else {
                            if (slots[cur_slot].active) slots[cur_slot].is_up = true;
                            slots[cur_slot].tracking_id = -1;
                            slots[cur_slot].active = false;
                            slots[cur_slot].dirty = true;
                        }
                    } else if (e.code == ABS_MT_POSITION_X) {
                        slots[cur_slot].raw_x = e.value;
                        map_touch(slots[cur_slot].raw_x, slots[cur_slot].raw_y, abs_x, abs_y,
                                  transform, slots[cur_slot].sx, slots[cur_slot].sy);
                        slots[cur_slot].dirty = true;
                    } else if (e.code == ABS_MT_POSITION_Y) {
                        slots[cur_slot].raw_y = e.value;
                        map_touch(slots[cur_slot].raw_x, slots[cur_slot].raw_y, abs_x, abs_y,
                                  transform, slots[cur_slot].sx, slots[cur_slot].sy);
                        slots[cur_slot].dirty = true;
                    }
                } else if (e.type == EV_SYN && e.code == SYN_REPORT) {
                    ws = renderer_.live_state();
                    bool emit = false;
                    bool released_slots[kMaxSlots] = {false};
                    for (int s = 0; s < kMaxSlots; ++s) {
                        if (!slots[s].dirty) continue;
                        if (slots[s].is_new && slots[s].active) {
                            bool in = ws.visible && ws.rect.w > 0 && ws.rect.h > 0 &&
                                      slots[s].sx >= ws.rect.x && slots[s].sx < ws.rect.x + ws.rect.w &&
                                      slots[s].sy >= ws.rect.y && slots[s].sy < ws.rect.y + ws.rect.h;
                            // Do NOT capture touches landing inside any partial occlusion popup (App Launcher, HVAC, etc.)
                            if (in) {
                                for (const auto& occ : ws.occlusions) {
                                    if (slots[s].sx >= occ.x && slots[s].sx < occ.x + occ.w &&
                                        slots[s].sy >= occ.y && slots[s].sy < occ.y + occ.h) {
                                        in = false;
                                        break;
                                    }
                                }
                            }
                            slots[s].captured = in;
                            if (in) emit = true;
                        } else if (slots[s].is_up) {
                            if (slots[s].captured) {
                                emit = true;
                                released_slots[s] = true;
                            }
                            slots[s].captured = false;
                        } else if (slots[s].active && slots[s].captured) {
                            emit = true;
                        }
                        slots[s].dirty = false;
                        slots[s].is_new = false;
                        slots[s].is_up = false;
                    }

                    if (swipes_.load() || swipe.active()) {
                        ThreeFingerSwipe::Fingers f{};
                        static_assert(kMaxSlots == ThreeFingerSwipe::kSlots, "");
                        for (int s = 0; s < kMaxSlots; ++s) {
                            f[s] = {slots[s].active && slots[s].captured, slots[s].sx, slots[s].sy};
                        }
                        const bool was_active = swipe.active();
                        const ThreeFingerSwipe::Result res = swipe.update(f);
                        if (swipe.active() && !was_active && on_touch_) {
                            // The phone already has the first two. Lifted where they are, they could count
                            // as a tap, so they leave their button first.
                            const int h = view_area_size(ws.active_view_area).h;
                            for (HidTouchContact& c : last_sent) c.y = static_cast<uint16_t>(c.y < h / 2 ? h - 1 : 0);
                            if (!last_sent.empty()) on_touch_(last_sent);
                            for (HidTouchContact& c : last_sent) c.down = false;
                            if (!last_sent.empty()) on_touch_(last_sent);
                            last_sent.clear();
                        }
                        if (res != ThreeFingerSwipe::Result::None && on_swipe_) {
                            on_swipe_(res == ThreeFingerSwipe::Result::Left);
                        }
                        if (swipe.active() || was_active) emit = false;
                    }

                    if (emit && on_touch_ && ws.rect.w > 0 && ws.rect.h > 0) {
                        const PixelSize va = view_area_size(ws.active_view_area);
                        std::vector<HidTouchContact> contacts;
                        for (int s = 0; s < kMaxSlots && contacts.size() < 2; ++s) {
                            bool is_down = slots[s].active && slots[s].captured;
                            if (!is_down && !released_slots[s]) continue;
                            double nx = static_cast<double>(slots[s].sx - ws.rect.x) / ws.rect.w;
                            double ny = static_cast<double>(slots[s].sy - ws.rect.y) / ws.rect.h;
                            nx = std::clamp(nx, 0.0, 1.0);
                            ny = std::clamp(ny, 0.0, 1.0);
                            HidTouchContact c;
                            c.slot = static_cast<uint8_t>(contacts.size());
                            c.x = static_cast<uint16_t>(nx * va.w);
                            c.y = static_cast<uint16_t>(ny * va.h);
                            c.down = is_down;
                            contacts.push_back(c);
                        }
                        on_touch_(contacts);
                        last_sent.clear();
                        for (const HidTouchContact& c : contacts) if (c.down) last_sent.push_back(c);
                    }
                }
            }
        }
    }

    ::close(fd);
}

} // namespace carplay
