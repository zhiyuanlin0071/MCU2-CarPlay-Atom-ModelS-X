#include "video/egl_renderer.h"
#include "app/window_mode.h"
#include "common/display_layout.h"
#include "common/exec.h"
#include "common/log.h"
#include "ui/ui_compositor.h"
#include "video/gl_program.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/shape.h>

extern "C" {
#include <libavutil/frame.h>
#include <va/va.h>
#include <va/va_drmcommon.h>
}

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <strings.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace carplay {

namespace {
constexpr const char* kTag = "egl";
constexpr const char* kOverlayWinName = "TeslaTest";
constexpr const char* kCardApp = "tesla.carplay";     // folder names in webapp/
constexpr const char* kFullApp = "tesla.carplayfull";
constexpr const char* kCardTitle = "CarPlay";         // "title" in webapp.json, QtCar's name for them
constexpr const char* kFullTitle = "CarPlay Full";
// QtCar only takes startApp from an app that is open ("cannot trust request"), or from this name, which
// it treats as the front display itself. For when neither of ours is open.
constexpr const char* kDisplayRequester = "SemiDisplay";
constexpr uint64_t kCollapseCooldownMs = 700; // keep live video rendering throughout ~350-400ms slide-out
constexpr uint64_t kUiFrameStepMs = 16;       // ~60 Hz pacing for UI animations / forced redraws
constexpr uint64_t kBgRenderIntervalMs = 250; // ~4 FPS low-power keep-fresh while collapsed (optional)

struct GeomState {
    bool valid = false;
    ScreenRect area{};
    std::vector<ScreenRect> occlusions;
    bool fully_occluded = false;
    long seq = -1;
};

// Card and full screen are two apps for QtCar. Takes a moment: not for the render thread.
void start_app(const std::string& from, bool full) {
    const std::string to = full ? kFullTitle : kCardTitle;
    std::thread([from, to] {
        const std::string out = run_output(
            "timeout 3 dbus-send --system --print-reply --reply-timeout=2500 --dest=com.tesla.CenterDisplayDbus "
            "/CenterDisplayDbus com.tesla.CenterDisplayDbus.startApp string:'" + from + "' string:'" + to +
            "' string:'' 2>&1");
        if (out.find("method return") == std::string::npos) LOGW(kTag, "startApp(%s) failed: %s", to.c_str(), out.c_str());
        else LOGI(kTag, "startApp(%s -> %s) sent", from.c_str(), to.c_str());
    }).detach();
}

bool rects_overlap(const ScreenRect& a, const ScreenRect& b) {
    if (a.w <= 0 || a.h <= 0 || b.w <= 0 || b.h <= 0) return false;
    return (a.x < b.x + b.w) && (a.x + a.w > b.x) &&
           (a.y < b.y + b.h) && (a.y + a.h > b.y);
}

bool parse_i2v_geom(const std::string& path, GeomState& out) {
    FILE* fp = std::fopen(path.c_str(), "r");
    if (!fp) return false;
    char line[1024];
    bool found = false;
    out = GeomState{};
    while (std::fgets(line, sizeof(line), fp)) {
        long len = 0, crc = 0, seq = 0;
        char name[64] = {0};
        int regions = 0, n = 0;
        if (std::sscanf(line, "%ld %ld %ld %63s %d%n", &len, &crc, &seq, name, &regions, &n) == 5 &&
            std::strcmp(name, "cid") == 0 && regions >= 1) {
            const char* p = line + n;
            int x = 0, y = 0, w = 0, h = 0, pl = 0, pt = 0, pr = 0, pb = 0, n2 = 0;
            if (std::sscanf(p, "%d %d %d %d %d %d %d %d%n",
                            &x, &y, &w, &h, &pl, &pt, &pr, &pb, &n2) == 8) {
                // Portrait QtCar already sizes the window above the bottom bar
                // (card 1180x1040+10+700, full screen 1200x1860+0+0). The stock
                // landscape clamp to kBottomBarY=1100 would cut the card to 400 px.
                out.valid = true;
                out.seq = seq;
                out.area = ScreenRect{x, y, w, h};
                out.occlusions.clear();
                out.fully_occluded = false;
                p += n2;
                for (int i = 1; i < regions; ++i) {
                    int ox = 0, oy = 0, ow = 0, oh = 0, n3 = 0;
                    if (std::sscanf(p, "%d %d %d %d%n", &ox, &oy, &ow, &oh, &n3) == 4) {
                        ScreenRect occ{ox, oy, ow, oh};
                        if (rects_overlap(out.area, occ)) {
                            out.occlusions.push_back(occ);
                        }
                        p += n3;
                    } else {
                        break;
                    }
                }
                found = true;
            }
        }
    }
    std::fclose(fp);
    return found;
}

Region build_visible_region(const ScreenRect& area, const std::vector<ScreenRect>& occlusions) {
    Region vis = XCreateRegion();
    if (area.w <= 0 || area.h <= 0) return vis;
    XRectangle full{};
    full.x = 0;
    full.y = 0;
    full.width = static_cast<unsigned short>(area.w);
    full.height = static_cast<unsigned short>(area.h);
    XUnionRectWithRegion(&full, vis, vis);

    for (const auto& occ : occlusions) {
        int ix0 = std::max(area.x, occ.x);
        int iy0 = std::max(area.y, occ.y);
        int ix1 = std::min(area.x + area.w, occ.x + occ.w);
        int iy1 = std::min(area.y + area.h, occ.y + occ.h);
        if (ix1 > ix0 && iy1 > iy0) {
            Region sub = XCreateRegion();
            XRectangle ro{};
            ro.x = static_cast<short>(ix0 - area.x);
            ro.y = static_cast<short>(iy0 - area.y);
            ro.width = static_cast<unsigned short>(ix1 - ix0);
            ro.height = static_cast<unsigned short>(iy1 - iy0);
            XUnionRectWithRegion(&ro, sub, sub);
            XSubtractRegion(vis, sub, vis);
            XDestroyRegion(sub);
        }
    }
    return vis;
}

int create_unix_server(const std::string& path) {
    if (path.empty() || path.size() >= sizeof(sockaddr_un::sun_path)) return -1;
    ::unlink(path.c_str());
    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);

    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        LOGE(kTag, "bind(%s) failed: %s", path.c_str(), std::strerror(errno));
        ::close(fd);
        return -1;
    }
    ::chmod(path.c_str(), 0666);
    if (::listen(fd, 8) != 0) {
        LOGE(kTag, "listen(%s) failed: %s", path.c_str(), std::strerror(errno));
        ::close(fd);
        ::unlink(path.c_str());
        return -1;
    }
    return fd;
}

void write_reply(int fd, const char* s) {
    if (fd < 0) return;
    ssize_t r = ::write(fd, s, std::strlen(s));
    (void)r;
}

float env_float(const char* name, float def, float lo, float hi) {
    const char* s = ::getenv(name);
    if (!s || !*s) return def;
    char* end = nullptr;
    const float v = std::strtof(s, &end);
    if (end == s || !std::isfinite(v)) return def;
    return std::min(hi, std::max(lo, v));
}

bool env_is(const char* name, const char* value) {
    const char* s = ::getenv(name);
    return s && ::strcasecmp(s, value) == 0;
}

// Shared GL video pipeline helper (NV12 DMA-BUF zero-copy + SW fallback)
struct VideoGlPipeline {
    GLuint prog = 0;
    GLint u_y = -1;
    GLint u_uv = -1;
    GLint u_scale = -1;
    GLint u_rg = -1;
    GLint u_yscale = -1, u_ybias = -1, u_cscale = -1, u_ycc = -1;
    GLint u_contrast = -1, u_saturation = -1, u_gamma = -1, u_brightness = -1;
    // Colour pipeline: limited BT.709 by default, neutral grading unless tuned.
    float f_yscale = 1.f / 219.f, f_ybias = 16.f, f_cscale = 1.f / 224.f;
    float f_ycc[4] = {1.5748f, 0.187324f, 0.468124f, 1.8556f}; // R:v, G:u, G:v, B:u
    float f_contrast = 1.f, f_saturation = 1.f, f_gamma = 1.f, f_brightness = 1.f;
    GLuint tex[2] = {0, 0};
    PFNEGLCREATEIMAGEKHRPROC egl_create_img = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC egl_destroy_img = nullptr;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC gl_img_target_tex2d = nullptr;
    bool can_dmabuf = false;
    bool dmabuf_logged = false;
    int active_uv_rg = 0;
    int tex_w = 0;
    int tex_h = 0;
    uint64_t uploaded_gen = 0;

    void init() {
        const char* vid_vsrc =
            "attribute vec2 a_pos;\n"
            "uniform vec2 u_uv_scale;\n"
            "varying vec2 v_uv;\n"
            "void main() {\n"
            "  vec2 uv0 = vec2(a_pos.x * 0.5 + 0.5, 0.5 - a_pos.y * 0.5);\n"
            "  v_uv = uv0 * u_uv_scale;\n"
            "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
            "}\n";
        const char* vid_fsrc =
            "precision mediump float;\n"
            "uniform sampler2D u_tex_y;\n"
            "uniform sampler2D u_tex_uv;\n"
            "uniform int u_uv_rg;\n"
            "uniform float u_y_scale;\n"
            "uniform float u_y_bias;\n"
            "uniform float u_c_scale;\n"
            "uniform vec4 u_ycc;\n"
            "uniform float u_contrast;\n"
            "uniform float u_saturation;\n"
            "uniform float u_gamma;\n"
            "uniform float u_brightness;\n"
            "varying vec2 v_uv;\n"
            "void main() {\n"
            "  float y = (texture2D(u_tex_y, v_uv).r * 255.0 - u_y_bias) * u_y_scale;\n"
            "  vec4 uvs = texture2D(u_tex_uv, v_uv);\n"
            "  float u = (uvs.r * 255.0 - 128.0) * u_c_scale;\n"
            "  float v = ((u_uv_rg == 1 ? uvs.g : uvs.a) * 255.0 - 128.0) * u_c_scale;\n"
            "  vec3 rgb = vec3(y + u_ycc.x * v, y - u_ycc.y * u - u_ycc.z * v, y + u_ycc.w * u);\n"
            "  rgb = (rgb - vec3(0.5)) * u_contrast + vec3(0.5);\n"
            "  float luma = dot(rgb, vec3(0.2126, 0.7152, 0.0722));\n"
            "  rgb = vec3(luma) + (rgb - vec3(luma)) * u_saturation;\n"
            "  rgb = clamp(rgb, 0.0, 1.0);\n"
            "  rgb = pow(rgb, vec3(1.0 / u_gamma));\n"
            "  gl_FragColor = vec4(clamp(rgb * u_brightness, 0.0, 1.0), 1.0);\n"
            "}\n";

        // Picture tuning knobs (environment, read once at startup; neutral when unset):
        //   CARPLAY_VIDEO_BRIGHTNESS  0.5..2.0  (1.0)
        //   CARPLAY_VIDEO_CONTRAST    0.5..2.0  (1.0)
        //   CARPLAY_VIDEO_SATURATION  0.0..2.0  (1.0)
        //   CARPLAY_VIDEO_GAMMA       0.4..3.0  (1.0; >1 lifts midtones)
        //   CARPLAY_VIDEO_RANGE       limited|full    (limited: H.264 TV range 16..235)
        //   CARPLAY_VIDEO_MATRIX      bt709|bt601     (bt709)
        const bool full_range = env_is("CARPLAY_VIDEO_RANGE", "full");
        const bool m601 = env_is("CARPLAY_VIDEO_MATRIX", "bt601") ||
                          env_is("CARPLAY_VIDEO_MATRIX", "601");
        if (full_range) {
            f_yscale = 1.f / 255.f;
            f_ybias = 0.f;
            f_cscale = 1.f / 255.f;
        }
        if (m601) {
            f_ycc[0] = 1.402f;
            f_ycc[1] = 0.344136f;
            f_ycc[2] = 0.714136f;
            f_ycc[3] = 1.772f;
        }
        f_contrast = env_float("CARPLAY_VIDEO_CONTRAST", 1.f, 0.5f, 2.f);
        f_saturation = env_float("CARPLAY_VIDEO_SATURATION", 1.f, 0.f, 2.f);
        f_gamma = env_float("CARPLAY_VIDEO_GAMMA", 1.f, 0.4f, 3.f);
        f_brightness = env_float("CARPLAY_VIDEO_BRIGHTNESS", 1.f, 0.5f, 2.f);

        prog = link_gl_program(vid_vsrc, vid_fsrc);
        u_y = glGetUniformLocation(prog, "u_tex_y");
        u_uv = glGetUniformLocation(prog, "u_tex_uv");
        u_scale = glGetUniformLocation(prog, "u_uv_scale");
        u_rg = glGetUniformLocation(prog, "u_uv_rg");
        u_yscale = glGetUniformLocation(prog, "u_y_scale");
        u_ybias = glGetUniformLocation(prog, "u_y_bias");
        u_cscale = glGetUniformLocation(prog, "u_c_scale");
        u_ycc = glGetUniformLocation(prog, "u_ycc");
        u_contrast = glGetUniformLocation(prog, "u_contrast");
        u_saturation = glGetUniformLocation(prog, "u_saturation");
        u_gamma = glGetUniformLocation(prog, "u_gamma");
        u_brightness = glGetUniformLocation(prog, "u_brightness");
        LOGI(kTag, "Video colour: range=%s matrix=%s bright=%.3f contrast=%.3f sat=%.3f gamma=%.3f",
             full_range ? "full" : "limited", m601 ? "bt601" : "bt709",
             f_brightness, f_contrast, f_saturation, f_gamma);

        egl_create_img = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(
            eglGetProcAddress("eglCreateImageKHR"));
        egl_destroy_img = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(
            eglGetProcAddress("eglDestroyImageKHR"));
        gl_img_target_tex2d = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
            eglGetProcAddress("glEGLImageTargetTexture2DOES"));
        can_dmabuf = (egl_create_img && egl_destroy_img && gl_img_target_tex2d);

        glGenTextures(2, tex);
        for (int i = 0; i < 2; ++i) {
            glBindTexture(GL_TEXTURE_2D, tex[i]);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        }
    }

    void destroy() {
        glDeleteTextures(2, tex);
        tex[0] = tex[1] = 0;
        if (prog) glDeleteProgram(prog);
        prog = 0;
    }

    // Uses the top `h` lines of a window that is `win_h` high.
    void draw(EGLDisplay edpy, int win_w, int win_h, int h, int cur_view_area,
              const std::shared_ptr<DecodedVideoFrame>& frame, uint64_t fgen) {
        static const GLfloat quad[8] = {-1.f, -1.f, 1.f, -1.f, -1.f, 1.f, 1.f, 1.f};

        if (h < win_h) {
            glViewport(0, 0, win_w, win_h);
            glClearColor(0.f, 0.f, 0.f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
        }
        glViewport(0, win_h - h, win_w, h);
        if (frame && frame->width > 0 && frame->height > 0) {
            if (fgen != uploaded_gen) {
                uploaded_gen = fgen;
                tex_w = frame->width;
                tex_h = frame->height;
                bool imported = false;

                if (frame->is_vaapi && frame->va_frame && frame->va_display && can_dmabuf) {
                    VADisplay va = frame->va_display;
                    VASurfaceID va_surf = static_cast<VASurfaceID>(
                        reinterpret_cast<uintptr_t>(frame->va_frame->data[3]));
                    VADRMPRIMESurfaceDescriptor desc{};
                    if (vaExportSurfaceHandle(
                            va, va_surf, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                            VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                            &desc) == VA_STATUS_SUCCESS) {
                        if (desc.num_layers == 2 && desc.layers[0].num_planes == 1 &&
                            desc.layers[1].num_planes == 1) {
                            bool layer_ok = true;
                            for (int i = 0; i < 2; ++i) {
                                unsigned obj = desc.layers[i].object_index[0];
                                uint64_t mod = desc.objects[obj].drm_format_modifier;
                                EGLint a[] = {
                                    EGL_WIDTH, frame->width >> i,
                                    EGL_HEIGHT, frame->height >> i,
                                    EGL_LINUX_DRM_FOURCC_EXT, static_cast<EGLint>(desc.layers[i].drm_format),
                                    EGL_DMA_BUF_PLANE0_FD_EXT, desc.objects[obj].fd,
                                    EGL_DMA_BUF_PLANE0_PITCH_EXT, static_cast<EGLint>(desc.layers[i].pitch[0]),
                                    EGL_DMA_BUF_PLANE0_OFFSET_EXT, static_cast<EGLint>(desc.layers[i].offset[0]),
                                    EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, static_cast<EGLint>(mod & 0xffffffffULL),
                                    EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, static_cast<EGLint>(mod >> 32),
                                    EGL_NONE
                                };
                                EGLImageKHR img = egl_create_img(edpy, EGL_NO_CONTEXT,
                                                                 EGL_LINUX_DMA_BUF_EXT,
                                                                 nullptr, a);
                                if (img != EGL_NO_IMAGE_KHR) {
                                    glActiveTexture(GL_TEXTURE0 + i);
                                    glBindTexture(GL_TEXTURE_2D, tex[i]);
                                    gl_img_target_tex2d(GL_TEXTURE_2D, img);
                                    egl_destroy_img(edpy, img);
                                } else {
                                    layer_ok = false;
                                }
                            }
                            if (layer_ok) {
                                imported = true;
                                active_uv_rg = 1;
                                if (!dmabuf_logged) {
                                    dmabuf_logged = true;
                                    LOGI(kTag, "Zero-copy DMA-BUF EGL import active (%dx%d)", tex_w, tex_h);
                                }
                            }
                        }
                        for (unsigned i = 0; i < desc.num_objects; ++i) ::close(desc.objects[i].fd);
                    }
                }

                if (!imported && !frame->y_plane.empty()) {
                    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                    glActiveTexture(GL_TEXTURE0);
                    glBindTexture(GL_TEXTURE_2D, tex[0]);
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, tex_w, tex_h, 0,
                                 GL_LUMINANCE, GL_UNSIGNED_BYTE, frame->y_plane.data());

                    glActiveTexture(GL_TEXTURE1);
                    glBindTexture(GL_TEXTURE_2D, tex[1]);
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE_ALPHA, tex_w / 2, tex_h / 2, 0,
                                 GL_LUMINANCE_ALPHA, GL_UNSIGNED_BYTE, frame->uv_plane.data());
                    active_uv_rg = 0;
                }
            }

            const PixelSize va = view_area_size(cur_view_area);
            float sx = std::min(1.0f, static_cast<float>(va.w) / static_cast<float>(tex_w));
            float sy = std::min(1.0f, static_cast<float>(va.h) / static_cast<float>(tex_h));

            glUseProgram(prog);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, tex[0]);
            glUniform1i(u_y, 0);
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, tex[1]);
            glUniform1i(u_uv, 1);
            glUniform2f(u_scale, sx, sy);
            glUniform1i(u_rg, active_uv_rg);
            glUniform1f(u_yscale, f_yscale);
            glUniform1f(u_ybias, f_ybias);
            glUniform1f(u_cscale, f_cscale);
            glUniform4f(u_ycc, f_ycc[0], f_ycc[1], f_ycc[2], f_ycc[3]);
            glUniform1f(u_contrast, f_contrast);
            glUniform1f(u_saturation, f_saturation);
            glUniform1f(u_gamma, f_gamma);
            glUniform1f(u_brightness, f_brightness);

            glEnableVertexAttribArray(0);
            glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        } else {
            glClearColor(0.05f, 0.06f, 0.08f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
        }
    }
};

} // namespace

EglRenderer::EglRenderer(std::string geom_path, AppUi& ui, std::string shell_sock_path)
    : geom_path_(std::move(geom_path)),
      ui_(ui),
      shell_sock_path_(std::move(shell_sock_path)) {
    if (::pipe(wake_pipe_) == 0) {
        for (int i = 0; i < 2; ++i) {
            ::fcntl(wake_pipe_[i], F_SETFD, FD_CLOEXEC);
            int fl = ::fcntl(wake_pipe_[i], F_GETFL, 0);
            if (fl >= 0) ::fcntl(wake_pipe_[i], F_SETFL, fl | O_NONBLOCK);
        }
    }
}

EglRenderer::~EglRenderer() {
    stop();
    if (wake_pipe_[0] >= 0) ::close(wake_pipe_[0]);
    if (wake_pipe_[1] >= 0) ::close(wake_pipe_[1]);
}

void EglRenderer::set_callbacks(ViewAreaCb on_view_area, VisibleCb on_visible) {
    on_view_area_ = std::move(on_view_area);
    on_visible_ = std::move(on_visible);
}

void EglRenderer::set_mode_callbacks(ModeCb on_mode, std::function<void()> on_failed) {
    on_mode_ = std::move(on_mode);
    on_mode_failed_ = std::move(on_failed);
}

void EglRenderer::set_fullscreen(bool full) {
    fullscreen_.store(full);
    wake_render_thread();
}

void EglRenderer::reopen() {
    start_app(kDisplayRequester, fullscreen_.load());
}

void EglRenderer::wake_render_thread() {
    if (wake_pipe_[1] >= 0) {
        char b = 1;
        ssize_t r = ::write(wake_pipe_[1], &b, 1);
        (void)r;
    }
}

bool EglRenderer::start() {
    if (worker_.joinable()) return true;
    stop_.store(false);
    if (!shell_sock_path_.empty()) {
        worker_ = std::thread(&EglRenderer::render_loop_composite, this);
    } else {
        worker_ = std::thread(&EglRenderer::render_loop_overlay, this);
    }
    return true;
}

void EglRenderer::stop() {
    stop_.store(true);
    wake_render_thread();
    if (worker_.joinable()) worker_.join();
}

void EglRenderer::set_bg_render(bool enable) {
    bool prev = bg_render_.exchange(enable);
    if (prev != enable) {
        LOGI(kTag, "Background collapsed keep-fresh %s (~4 FPS when collapsed)",
             enable ? "ENABLED" : "DISABLED");
        wake_render_thread();
    }
}

void EglRenderer::push_frame(std::shared_ptr<DecodedVideoFrame> frame) {
    {
        std::lock_guard<std::mutex> lk(frame_mu_);
        latest_frame_ = std::move(frame);
        ++frame_gen_;
    }
    wake_render_thread();
}

void EglRenderer::clear_video() {
    {
        std::lock_guard<std::mutex> lk(frame_mu_);
        latest_frame_.reset();
        ++frame_gen_;
    }
    wake_render_thread();
}

WindowLiveState EglRenderer::live_state() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return state_;
}

// ============================================================================
// Direct Composite Mode:
// Renders 60 FPS EGL directly into WebApp.tesla.carplay (on demand from
// carplay-shell via shell_sock_path_) so QtCar's ExternalDisplayView composites
// live CarPlay frames during expand/collapse animations & stacks popups natively.
// ============================================================================
void EglRenderer::render_loop_composite() {
    ::setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);

    Display* d = nullptr;
    while (!stop_.load()) {
        d = XOpenDisplay(nullptr);
        if (d) break;
        LOGW(kTag, "XOpenDisplay failed, retrying in 1s...");
        for (int i = 0; i < 10 && !stop_.load(); ++i) ::usleep(100000);
    }
    if (!d) return;

    const int scr = DefaultScreen(d);
    const Window root = RootWindow(d, scr);

    EGLDisplay edpy = eglGetDisplay(reinterpret_cast<EGLNativeDisplayType>(d));
    EGLint emaj = 0, emin = 0;
    if (edpy == EGL_NO_DISPLAY || !eglInitialize(edpy, &emaj, &emin)) {
        LOGE(kTag, "eglInitialize failed");
        XCloseDisplay(d);
        return;
    }
    eglBindAPI(EGL_OPENGL_ES_API);

    const EGLint cfg_attrs[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 0,
        EGL_NONE
    };
    EGLConfig cfg = nullptr;
    EGLint ncfg = 0;
    if (!eglChooseConfig(edpy, cfg_attrs, &cfg, 1, &ncfg) || ncfg < 1) {
        LOGE(kTag, "eglChooseConfig (window+pbuffer) failed");
        eglTerminate(edpy);
        XCloseDisplay(d);
        return;
    }

    EGLint vid = 0;
    eglGetConfigAttrib(edpy, cfg, EGL_NATIVE_VISUAL_ID, &vid);
    XVisualInfo vtmpl{};
    vtmpl.visualid = static_cast<VisualID>(vid);
    int nvis = 0;
    XVisualInfo* vinfo = XGetVisualInfo(d, VisualIDMask, &vtmpl, &nvis);
    if (!vinfo) {
        eglTerminate(edpy);
        XCloseDisplay(d);
        return;
    }
    Visual* visual = vinfo->visual;
    const int depth = vinfo->depth;
    XFree(vinfo);

    Colormap cmap = XCreateColormap(d, root, visual, AllocNone);
    const EGLint pbuf_attrs[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    EGLSurface pbuf = eglCreatePbufferSurface(edpy, cfg, pbuf_attrs);
    const EGLint ctx_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    EGLContext ctx = eglCreateContext(edpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
    if (pbuf == EGL_NO_SURFACE || ctx == EGL_NO_CONTEXT || !eglMakeCurrent(edpy, pbuf, pbuf, ctx)) {
        LOGE(kTag, "EGL pbuffer/context bind failed");
        if (pbuf != EGL_NO_SURFACE) eglDestroySurface(edpy, pbuf);
        if (ctx != EGL_NO_CONTEXT) eglDestroyContext(edpy, ctx);
        eglTerminate(edpy);
        XFreeColormap(d, cmap);
        XCloseDisplay(d);
        return;
    }

    VideoGlPipeline video_gl;
    video_gl.init();
    UiCompositor ui(ui_);
    ui.init();

    int listen_fd = create_unix_server(shell_sock_path_);
    if (listen_fd < 0) {
        LOGE(kTag, "Failed to create shell control socket %s", shell_sock_path_.c_str());
        video_gl.destroy();
        ui.destroy();
        eglMakeCurrent(edpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroySurface(edpy, pbuf);
        eglDestroyContext(edpy, ctx);
        eglTerminate(edpy);
        XFreeColormap(d, cmap);
        XCloseDisplay(d);
        return;
    }

    LOGI(kTag, "EGL %d.%d ready (%s) [Direct Composite: %s, sock=%s]",
         emaj, emin, reinterpret_cast<const char*>(glGetString(GL_RENDERER)),
         kCardApp, shell_sock_path_.c_str());

    std::string app = kCardApp;     // whose window is, or was last, open
    const std::string card_geom = geom_path_;
    const auto geom_of = [&](const std::string& id) {
        std::string g = card_geom;
        const size_t at = g.rfind(std::string(kCardApp) + "-cid");
        if (at != std::string::npos) g.replace(at, std::strlen(kCardApp), id);
        return g;
    };
    const std::string full_geom = geom_of(kFullApp);
    std::string geom = card_geom;
    WindowMode mode({[](bool full) { start_app(full ? kCardTitle : kFullTitle, full); },
                     [&](bool full) {
                         LOGI(kTag, "left full screen with the menu icon");
                         fullscreen_.store(full);
                         if (on_mode_) on_mode_(full);
                     },
                     [&] {
                         LOGW(kTag, "the other window did not open");
                         if (on_mode_failed_) on_mode_failed_();
                     }});
    bool mode_wanted = false;
    uint64_t next_app_check_ms = 0;

    Window win = None;
    EGLSurface surf = EGL_NO_SURFACE;
    int win_w = kViewAreas[kViewAreaCard].w;
    int win_h = kViewAreas[kViewAreaCard].h;
    int cur_view_area = kViewAreaCard;

    int owner_fd = -1;
    std::string owner_buf;

    struct PendingClient {
        int fd = -1;
        std::string buf;
        uint64_t created_ms = 0;
    };
    std::vector<PendingClient> pending;

    bool render_active = false;
    uint64_t cooldown_until_ms = 0;
    uint64_t force_redraw_until_ms = 0;
    uint64_t last_swap_ms = 0;
    uint64_t last_i2v_poll_ms = 0;
    bool i2v_visible = false;
    ScreenRect i2v_rect{};
    std::vector<ScreenRect> i2v_occlusions;
    bool had_video = false;
    bool ui_was_drawn = false;

    auto draw_one_frame = [&](bool force_upload_check) {
        if (win == None || surf == EGL_NO_SURFACE) return;
        std::shared_ptr<DecodedVideoFrame> frame;
        uint64_t fgen = 0;
        {
            std::lock_guard<std::mutex> lk(frame_mu_);
            frame = latest_frame_;
            fgen = frame_gen_;
        }
        (void)force_upload_check;
        const bool has_video = (frame && frame->width > 0 && frame->height > 0);
        const int h = content_height(win_w, win_h);
        video_gl.draw(edpy, win_w, win_h, h, cur_view_area, frame, fgen);
        ui_was_drawn = ui.draw(win_w, h, has_video, now_ms());
        had_video = has_video;
        eglSwapBuffers(edpy, surf);
        last_swap_ms = now_ms();
    };

    auto close_window = [&]() {
        if (surf != EGL_NO_SURFACE) {
            eglMakeCurrent(edpy, pbuf, pbuf, ctx);
            eglDestroySurface(edpy, surf);
            surf = EGL_NO_SURFACE;
        }
        if (win != None) {
            XUnmapWindow(d, win);
            XDestroyWindow(d, win);
            XSync(d, False);
            LOGI(kTag, "Composite window CLOSED '%s' (win=0x%lx)",
                 app.c_str(), static_cast<unsigned long>(win));
            win = None;
            mode.closed();
            if (mode.switching()) {
                // The phone can lay out the new picture while QtCar opens the window for it.
                const int next = mode.target() ? kViewAreaMaximized : kViewAreaCard;
                if (next != cur_view_area) {
                    cur_view_area = next;
                    if (on_view_area_) on_view_area_(next);
                }
            }
        }
        render_active = false;
        cooldown_until_ms = 0;
        force_redraw_until_ms = 0;
    };

    auto open_window = [&](int w, int h, unsigned long shell_pid, const std::string& id) -> bool {
        close_window();
        app = id;
        geom = geom_of(id);
        const std::string name = "WebApp." + id;
        win_w = std::clamp(w, 64, 4096);
        win_h = std::clamp(h, 64, 4096);

        XSetWindowAttributes swa{};
        swa.colormap = cmap;
        swa.background_pixel = 0x0b0f17;
        swa.border_pixel = 0;
        swa.override_redirect = False;
        swa.event_mask = StructureNotifyMask | ExposureMask;

        win = XCreateWindow(d, root, 1200, 0,
                            static_cast<unsigned int>(win_w), static_cast<unsigned int>(win_h),
                            0, depth, InputOutput, visual,
                            CWColormap | CWBackPixel | CWBorderPixel | CWOverrideRedirect | CWEventMask,
                            &swa);
        if (win == None) {
            LOGE(kTag, "XCreateWindow('%s') failed", name.c_str());
            return false;
        }

        XStoreName(d, win, name.c_str());
        Atom net_wm_name = XInternAtom(d, "_NET_WM_NAME", False);
        Atom utf8_str = XInternAtom(d, "UTF8_STRING", False);
        XChangeProperty(d, win, net_wm_name, utf8_str, 8, PropModeReplace,
                        reinterpret_cast<const unsigned char*>(name.c_str()),
                        static_cast<int>(name.size()));

        Atom net_wm_pid = XInternAtom(d, "_NET_WM_PID", False);
        unsigned long pid_prop = shell_pid ? shell_pid : static_cast<unsigned long>(::getpid());
        XChangeProperty(d, win, net_wm_pid, XA_CARDINAL, 32, PropModeReplace,
                        reinterpret_cast<const unsigned char*>(&pid_prop), 1);

        XClassHint cls{const_cast<char*>("chromium-browser"), const_cast<char*>("Chromium-browser")};
        XSetClassHint(d, win, &cls);

        XSizeHints hints{};
        hints.flags = USPosition | USSize;
        hints.x = 1200;
        hints.y = 0;
        hints.width = win_w;
        hints.height = win_h;
        XSetWMNormalHints(d, win, &hints);

        surf = eglCreateWindowSurface(edpy, cfg, static_cast<EGLNativeWindowType>(win), nullptr);
        if (surf == EGL_NO_SURFACE || !eglMakeCurrent(edpy, surf, surf, ctx)) {
            LOGE(kTag, "eglCreateWindowSurface/MakeCurrent failed for '%s'", name.c_str());
            close_window();
            return false;
        }
        // Offscreen composite window (+1200+0): never stall on CRTC vblank; QtCar handles display vsync.
        eglSwapInterval(edpy, 0);

        XMapWindow(d, win);
        XSync(d, False);

        int want_va = view_area_for_window(win_w, win_h);
        if (want_va != cur_view_area) {
            cur_view_area = want_va;
            if (on_view_area_) on_view_area_(cur_view_area);
        }

        render_active = true;
        cooldown_until_ms = 0;
        force_redraw_until_ms = now_ms() + 600;
        draw_one_frame(true);

        LOGI(kTag, "Composite window OPEN '%s' %dx%d (win=0x%lx, shell_pid=%lu, viewArea=%d)",
             name.c_str(), win_w, win_h, static_cast<unsigned long>(win), pid_prop, cur_view_area);
        mode.opened(app == kFullApp, now_ms());
        return true;
    };

    auto handle_command = [&](int fd, std::string line, bool& keep_as_owner) {
        keep_as_owner = false;
        // "PAUSE tesla.carplay": during a switch the old app's messages can come after the new window.
        const size_t space = line.find(' ');
        if (space != std::string::npos && line.rfind("OPEN ", 0) != 0) {
            const bool stale = line.compare(space + 1, std::string::npos, app) != 0;
            line.resize(space);
            if (stale) {
                if (line == "CLOSE") write_reply(fd, "BYE\n");
                return;
            }
        }
        if (line.rfind("OPEN ", 0) == 0) {
            int w = 1180, h = 1040;
            unsigned long spid = 0;
            char id[64] = "";
            std::sscanf(line.c_str() + 5, "%d %d %lu %63s", &w, &h, &spid, id);
            if (owner_fd >= 0 && owner_fd != fd) {
                ::close(owner_fd);
                owner_fd = -1;
                owner_buf.clear();
            }
            if (open_window(w, h, spid, std::strcmp(id, kFullApp) == 0 ? kFullApp : kCardApp)) {
                owner_fd = fd;
                owner_buf.clear();
                keep_as_owner = true;
                write_reply(fd, "OK\n");
            } else {
                write_reply(fd, "ERR\n");
            }
        } else if (line == "CLOSE") {
            close_window();
            write_reply(fd, "BYE\n");
            if (fd == owner_fd) {
                ::close(owner_fd);
                owner_fd = -1;
                owner_buf.clear();
            }
        } else if (line == "WAKE") {
            if (win != None) {
                render_active = true;
                cooldown_until_ms = 0;
                force_redraw_until_ms = now_ms() + 600;
                LOGD(kTag, "Composite WAKE (expand animation started)");
            }
        } else if (line == "PAUSE") {
            if (win != None && cooldown_until_ms == 0) {
                cooldown_until_ms = now_ms() + kCollapseCooldownMs;
                LOGD(kTag, "Composite PAUSE (cooling down %lums for slide-out animation)",
                     static_cast<unsigned long>(kCollapseCooldownMs));
            }
        }
    };

    const int xfd = ConnectionNumber(d);

    while (!stop_.load()) {
        // 1. Accept any incoming connections on shell_sock_path_
        for (;;) {
            int cfd = ::accept4(listen_fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (cfd < 0) break;
            pending.push_back(PendingClient{cfd, {}, now_ms()});
        }

        // 2. Service pending client sockets (OPEN / WAKE / PAUSE)
        for (auto it = pending.begin(); it != pending.end();) {
            char buf[128];
            ssize_t n = ::read(it->fd, buf, sizeof(buf));
            if (n > 0) {
                it->buf.append(buf, static_cast<size_t>(n));
            }
            bool close_it = false;
            bool promoted = false;
            size_t nl = it->buf.find('\n');
            if (nl != std::string::npos) {
                std::string cmd = it->buf.substr(0, nl);
                if (!cmd.empty() && cmd.back() == '\r') cmd.pop_back();
                handle_command(it->fd, cmd, promoted);
                if (!promoted) close_it = true;
            } else if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR) ||
                       (now_ms() - it->created_ms > 2000) || it->buf.size() > 128) {
                close_it = true;
            }

            if (promoted) {
                it = pending.erase(it);
            } else if (close_it) {
                ::close(it->fd);
                it = pending.erase(it);
            } else {
                ++it;
            }
        }

        // 3. Service active owner socket (CLOSE / disconnect)
        if (owner_fd >= 0) {
            char buf[128];
            ssize_t n = ::read(owner_fd, buf, sizeof(buf));
            if (n > 0) {
                owner_buf.append(buf, static_cast<size_t>(n));
                size_t nl = owner_buf.find('\n');
                while (nl != std::string::npos && owner_fd >= 0) {
                    std::string cmd = owner_buf.substr(0, nl);
                    if (!cmd.empty() && cmd.back() == '\r') cmd.pop_back();
                    owner_buf.erase(0, nl + 1);
                    bool dummy = false;
                    handle_command(owner_fd, cmd, dummy);
                    nl = owner_buf.find('\n');
                }
            } else if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
                LOGI(kTag, "carplay-shell owner disconnected; closing composite window");
                close_window();
                ::close(owner_fd);
                owner_fd = -1;
                owner_buf.clear();
            }
        }

        // 4. Drain X11 events (ConfigureNotify / Expose / DestroyNotify)
        while (XPending(d) > 0) {
            XEvent xev{};
            XNextEvent(d, &xev);
            if (win != None && xev.xany.window == win) {
                if (xev.type == ConfigureNotify) {
                    int nw = std::clamp(xev.xconfigure.width, 64, 4096);
                    int nh = std::clamp(xev.xconfigure.height, 64, 4096);
                    if (nw != win_w || nh != win_h) {
                        win_w = nw;
                        win_h = nh;
                        int want_va = view_area_for_window(win_w, win_h);
                        if (want_va != cur_view_area) {
                            cur_view_area = want_va;
                            if (on_view_area_) on_view_area_(cur_view_area);
                        }
                        LOGI(kTag, "Composite window RESIZE %dx%d (viewArea=%d)", win_w, win_h, cur_view_area);
                    }
                    // QtCar moves WebApp.tesla.carplay to +1200+0 right when attaching XComposite;
                    // force fresh frames so ExternalDisplayView receives immediate damage & pixels.
                    force_redraw_until_ms = std::max(force_redraw_until_ms, now_ms() + 400);
                } else if (xev.type == Expose) {
                    force_redraw_until_ms = std::max(force_redraw_until_ms, now_ms() + 150);
                } else if (xev.type == DestroyNotify) {
                    if (surf != EGL_NO_SURFACE) {
                        eglMakeCurrent(edpy, pbuf, pbuf, ctx);
                        eglDestroySurface(edpy, surf);
                        surf = EGL_NO_SURFACE;
                    }
                    win = None;
                    render_active = false;
                }
            }
        }

        // 5. Sync i2v geometry for TouchInput & expand/collapse animation gating (every ~16ms)
        uint64_t now = now_ms();
        if (now - last_i2v_poll_ms >= 16) {
            last_i2v_poll_ms = now;
            GeomState gs;
            bool want_show = false;
            if (parse_i2v_geom(geom, gs) && gs.valid && gs.area.w >= 100 && gs.area.h >= 100) {
                Region vis = build_visible_region(gs.area, gs.occlusions);
                if (!XEmptyRegion(vis)) {
                    want_show = true;
                } else {
                    gs.fully_occluded = true;
                }
                XDestroyRegion(vis);
            }

            if (fullscreen_.load() != mode_wanted) mode.want(mode_wanted = fullscreen_.load(), now);
            if (want_show) mode.visible(app == kFullApp, now);
            mode.tick(now);
            if (now >= next_app_check_ms) {
                next_app_check_ms = now + 2000;
                // QtCar makes this file for every app it knows; it reads the app folders at its start.
                ui_.set_fullscreen_available(::access(full_geom.c_str(), F_OK) == 0);
            }

            if (want_show) {
                i2v_rect = gs.area;
                i2v_occlusions = gs.occlusions;
                if (!i2v_visible) {
                    i2v_visible = true;
                    if (win != None) {
                        render_active = true;
                        cooldown_until_ms = 0;
                        force_redraw_until_ms = std::max(force_redraw_until_ms, now + 400);
                    }
                    LOGI(kTag, "Card INTERACTIVE %dx%d+%d+%d (occ=%zu)",
                         i2v_rect.w, i2v_rect.h, i2v_rect.x, i2v_rect.y, i2v_occlusions.size());
                    if (on_visible_) on_visible_(true);
                }
            } else if (i2v_visible) {
                i2v_visible = false;
                i2v_occlusions.clear();
                if (win != None && cooldown_until_ms == 0) {
                    cooldown_until_ms = now + kCollapseCooldownMs;
                }
                LOGI(kTag, "Card HIDDEN (fully_occluded=%d, cooling down %lums)",
                     gs.fully_occluded ? 1 : 0, static_cast<unsigned long>(kCollapseCooldownMs));
                if (on_visible_) on_visible_(false);
            }

            std::lock_guard<std::mutex> lk(state_mu_);
            state_.visible = i2v_visible;
            state_.rect = i2v_rect;
            state_.occlusions = i2v_occlusions;
            state_.active_view_area = cur_view_area;
        }

        // 6. Smart event-driven EGL rendering into WebApp.tesla.carplay
        bool bg_waiting_tick = false;
        if (win != None && render_active) {
            uint64_t fgen = 0;
            bool has_video = false;
            {
                std::lock_guard<std::mutex> lk(frame_mu_);
                fgen = frame_gen_;
                has_video = (latest_frame_ && latest_frame_->width > 0 && latest_frame_->height > 0);
            }

            const bool new_video = (has_video && fgen != video_gl.uploaded_gen);
            const bool video_cleared = (!has_video && had_video);
            const bool ui_active = (!has_video || ui_.wants_touch() || ui_.has_alert(now) || ui_was_drawn);
            const bool forced = (now < force_redraw_until_ms);
            const bool cooldown_done = (!i2v_visible && cooldown_until_ms > 0 && now >= cooldown_until_ms);

            bool should_draw = false;
            if (new_video || video_cleared || cooldown_done) {
                should_draw = true;
            } else if ((ui_active || forced) && (now - last_swap_ms >= kUiFrameStepMs)) {
                should_draw = true;
            }

            if (should_draw) {
                draw_one_frame(false);
                if (cooldown_done) {
                    render_active = false;
                    cooldown_until_ms = 0;
                    LOGD(kTag, "Composite IDLE (bg_render=%d)", bg_render_.load() ? 1 : 0);
                }
            }
        } else if (win != None && bg_render_.load()) {
            // Optional ~4 FPS background keep-fresh while collapsed: only submits when a new
            // decoded frame (or disconnect clear) actually arrived, so expand starts fresh at t=0ms.
            uint64_t fgen = 0;
            bool has_video = false;
            {
                std::lock_guard<std::mutex> lk(frame_mu_);
                fgen = frame_gen_;
                has_video = (latest_frame_ && latest_frame_->width > 0 && latest_frame_->height > 0);
            }
            const bool changed = (has_video && fgen != video_gl.uploaded_gen) || (!has_video && had_video);
            if (changed) {
                if (now >= last_swap_ms + kBgRenderIntervalMs) {
                    draw_one_frame(false);
                } else {
                    bg_waiting_tick = true;
                }
            }
        }

        // 7. Unified poll() across shell sockets, X11 fd, and frame wake_pipe
        std::vector<struct pollfd> pfds;
        pfds.push_back({listen_fd, POLLIN, 0});
        pfds.push_back({xfd, POLLIN, 0});
        if (wake_pipe_[0] >= 0) pfds.push_back({wake_pipe_[0], POLLIN, 0});
        if (owner_fd >= 0) pfds.push_back({owner_fd, POLLIN, 0});
        for (const auto& c : pending) pfds.push_back({c.fd, POLLIN, 0});

        int timeout_ms = (win == None || !render_active) ? 30 : 12;
        if (bg_waiting_tick) {
            uint64_t t = now_ms();
            uint64_t due = last_swap_ms + kBgRenderIntervalMs;
            int rem = (due > t) ? static_cast<int>(due - t) : 1;
            timeout_ms = std::min(timeout_ms, std::max(1, rem));
        }
        if (win != None && render_active) {
            uint64_t t = now_ms();
            bool ui_or_force = (!had_video || ui_.wants_touch() || ui_.has_alert(t) || ui_was_drawn ||
                                t < force_redraw_until_ms);
            if (ui_or_force) {
                uint64_t elapsed = (t >= last_swap_ms) ? (t - last_swap_ms) : 0;
                timeout_ms = (elapsed >= kUiFrameStepMs) ? 1 : static_cast<int>(kUiFrameStepMs - elapsed);
            }
        }

        ::poll(pfds.data(), pfds.size(), timeout_ms);
        if (wake_pipe_[0] >= 0) {
            char drain[64];
            while (::read(wake_pipe_[0], drain, sizeof(drain)) > 0) {}
        }
    }

    // Shutdown cleanup
    close_window();
    if (owner_fd >= 0) ::close(owner_fd);
    for (auto& c : pending) ::close(c.fd);
    ::close(listen_fd);
    ::unlink(shell_sock_path_.c_str());

    eglMakeCurrent(edpy, pbuf, pbuf, ctx);
    video_gl.destroy();
    ui.destroy();
    eglMakeCurrent(edpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroySurface(edpy, pbuf);
    eglDestroyContext(edpy, ctx);
    eglTerminate(edpy);
    XFreeColormap(d, cmap);
    XSync(d, False);
    XCloseDisplay(d);
    LOGI(kTag, "EGL composite renderer shut down cleanly");
}

// ============================================================================
// Legacy Overlay Mode (fallback via --overlay-window):
// Floating TeslaTest X11 window positioned from i2v with XShape cutouts.
// ============================================================================
void EglRenderer::render_loop_overlay() {
    ::setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);

    Display* d = nullptr;
    while (!stop_.load()) {
        d = XOpenDisplay(nullptr);
        if (d) break;
        LOGW(kTag, "XOpenDisplay failed, retrying in 1s...");
        for (int i = 0; i < 10 && !stop_.load(); ++i) ::usleep(100000);
    }
    if (!d) return;

    int scr = DefaultScreen(d);
    Window root = RootWindow(d, scr);

    EGLDisplay edpy = eglGetDisplay(reinterpret_cast<EGLNativeDisplayType>(d));
    EGLint emaj = 0, emin = 0;
    if (edpy == EGL_NO_DISPLAY || !eglInitialize(edpy, &emaj, &emin)) {
        LOGE(kTag, "eglInitialize failed");
        XCloseDisplay(d);
        return;
    }
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint cfg_attrs[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 0,
        EGL_NONE
    };
    EGLConfig cfg = nullptr;
    EGLint ncfg = 0;
    if (!eglChooseConfig(edpy, cfg_attrs, &cfg, 1, &ncfg) || ncfg < 1) {
        LOGE(kTag, "eglChooseConfig failed");
        eglTerminate(edpy);
        XCloseDisplay(d);
        return;
    }

    EGLint vid = 0;
    eglGetConfigAttrib(edpy, cfg, EGL_NATIVE_VISUAL_ID, &vid);
    XVisualInfo vtmpl{};
    vtmpl.visualid = static_cast<VisualID>(vid);
    int nvis = 0;
    XVisualInfo* vinfo = XGetVisualInfo(d, VisualIDMask, &vtmpl, &nvis);
    if (!vinfo) {
        eglTerminate(edpy);
        XCloseDisplay(d);
        return;
    }

    Colormap cmap = XCreateColormap(d, root, vinfo->visual, AllocNone);
    XSetWindowAttributes swa{};
    swa.colormap = cmap;
    swa.background_pixel = 0x0b0f17;
    swa.override_redirect = False;
    swa.event_mask = StructureNotifyMask | ExposureMask;

    ScreenRect cur{740, 60, kViewAreas[kViewAreaCard].w, kViewAreas[kViewAreaCard].h};
    Window win = XCreateWindow(d, root, cur.x, cur.y, cur.w, cur.h,
                               0, vinfo->depth, InputOutput, vinfo->visual,
                               CWColormap | CWBackPixel | CWOverrideRedirect | CWEventMask, &swa);
    XFree(vinfo);

    XStoreName(d, win, kOverlayWinName);
    Atom net_wm_name = XInternAtom(d, "_NET_WM_NAME", False);
    Atom utf8_str = XInternAtom(d, "UTF8_STRING", False);
    XChangeProperty(d, win, net_wm_name, utf8_str, 8, PropModeReplace,
                    reinterpret_cast<const unsigned char*>(kOverlayWinName),
                    static_cast<int>(std::strlen(kOverlayWinName)));
    XClassHint cls{const_cast<char*>(kOverlayWinName), const_cast<char*>(kOverlayWinName)};
    XSetClassHint(d, win, &cls);
    XWMHints wmh{};
    wmh.flags = InputHint;
    wmh.input = False;
    XSetWMHints(d, win, &wmh);
    XShapeCombineRectangles(d, win, ShapeInput, 0, 0, nullptr, 0, ShapeSet, Unsorted);

    EGLSurface surf = eglCreateWindowSurface(edpy, cfg, static_cast<EGLNativeWindowType>(win), nullptr);
    const EGLint ctx_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    EGLContext ctx = eglCreateContext(edpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
    if (surf == EGL_NO_SURFACE || ctx == EGL_NO_CONTEXT || !eglMakeCurrent(edpy, surf, surf, ctx)) {
        LOGE(kTag, "EGL surface/context bind failed");
        if (surf != EGL_NO_SURFACE) eglDestroySurface(edpy, surf);
        if (ctx != EGL_NO_CONTEXT) eglDestroyContext(edpy, ctx);
        eglTerminate(edpy);
        XDestroyWindow(d, win);
        XFreeColormap(d, cmap);
        XCloseDisplay(d);
        return;
    }
    eglSwapInterval(edpy, 1);
    LOGI(kTag, "EGL %d.%d ready (%s) [Legacy Overlay: %s], watching %s",
         emaj, emin, reinterpret_cast<const char*>(glGetString(GL_RENDERER)),
         kOverlayWinName, geom_path_.c_str());

    VideoGlPipeline video_gl;
    video_gl.init();
    UiCompositor ui(ui_);
    ui.init();

    bool shown = false;
    int cur_view_area = 0;
    std::vector<ScreenRect> cur_occlusions;

    while (!stop_.load()) {
        GeomState gs;
        bool want_show = false;
        Region vis_region = nullptr;
        if (parse_i2v_geom(geom_path_, gs) && gs.valid && gs.area.w >= 100 && gs.area.h >= 100) {
            vis_region = build_visible_region(gs.area, gs.occlusions);
            if (!XEmptyRegion(vis_region)) {
                want_show = true;
            } else {
                gs.fully_occluded = true;
            }
        }

        if (want_show) {
            bool geom_changed = (gs.area != cur);
            bool occ_changed = (gs.occlusions != cur_occlusions);
            int want_va = view_area_for_window(gs.area.w, gs.area.h);
            if (!shown) {
                cur = gs.area;
                cur_occlusions = gs.occlusions;
                XWindowChanges wc{};
                wc.x = cur.x; wc.y = cur.y; wc.width = cur.w; wc.height = cur.h;
                wc.stack_mode = Above;
                XConfigureWindow(d, win, CWX | CWY | CWWidth | CWHeight | CWStackMode, &wc);
                XShapeCombineRegion(d, win, ShapeBounding, 0, 0, vis_region, ShapeSet);
                XMapWindow(d, win);
                XSync(d, False);
                shown = true;
                LOGI(kTag, "Window SHOW %dx%d+%d+%d (viewArea=%d occ=%zu)",
                     cur.w, cur.h, cur.x, cur.y, want_va, cur_occlusions.size());
                if (on_visible_) on_visible_(true);
            } else if (geom_changed || occ_changed) {
                cur = gs.area;
                cur_occlusions = gs.occlusions;
                if (geom_changed) {
                    XWindowChanges wc{};
                    wc.x = cur.x; wc.y = cur.y; wc.width = cur.w; wc.height = cur.h;
                    XConfigureWindow(d, win, CWX | CWY | CWWidth | CWHeight, &wc);
                }
                XShapeCombineRegion(d, win, ShapeBounding, 0, 0, vis_region, ShapeSet);
                XSync(d, False);
                if (geom_changed) {
                    LOGI(kTag, "Window RESIZE %dx%d+%d+%d (viewArea=%d occ=%zu)",
                         cur.w, cur.h, cur.x, cur.y, want_va, cur_occlusions.size());
                } else {
                    LOGI(kTag, "Window PARTIAL OCCLUSION updated: %zu rect(s) punched out via XShape",
                         cur_occlusions.size());
                }
            }
            if (want_va != cur_view_area) {
                cur_view_area = want_va;
                if (on_view_area_) on_view_area_(cur_view_area);
            }
        } else if (shown) {
            XUnmapWindow(d, win);
            XSync(d, False);
            shown = false;
            cur_occlusions.clear();
            LOGI(kTag, "Window HIDE (fully_occluded=%d area=%dx%d)",
                 gs.fully_occluded ? 1 : 0, gs.area.w, gs.area.h);
            if (on_visible_) on_visible_(false);
        }

        if (vis_region) XDestroyRegion(vis_region);

        {
            std::lock_guard<std::mutex> lk(state_mu_);
            state_.visible = shown;
            state_.rect = cur;
            state_.occlusions = cur_occlusions;
            state_.active_view_area = cur_view_area;
        }

        while (XPending(d) > 0) {
            XEvent xev;
            XNextEvent(d, &xev);
        }

        if (!shown) {
            ::usleep(16000);
            continue;
        }

        std::shared_ptr<DecodedVideoFrame> frame;
        uint64_t fgen = 0;
        {
            std::lock_guard<std::mutex> lk(frame_mu_);
            frame = latest_frame_;
            fgen = frame_gen_;
        }

        const bool has_video = (frame && frame->width > 0 && frame->height > 0);
        video_gl.draw(edpy, cur.w, cur.h, cur.h, cur_view_area, frame, fgen);
        ui.draw(cur.w, cur.h, has_video, now_ms());
        eglSwapBuffers(edpy, surf);
    }

    video_gl.destroy();
    ui.destroy();
    eglMakeCurrent(edpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroySurface(edpy, surf);
    eglDestroyContext(edpy, ctx);
    eglTerminate(edpy);
    XUnmapWindow(d, win);
    XDestroyWindow(d, win);
    XFreeColormap(d, cmap);
    XSync(d, False);
    XCloseDisplay(d);
    LOGI(kTag, "EGL overlay renderer shut down cleanly");
}

} // namespace carplay
