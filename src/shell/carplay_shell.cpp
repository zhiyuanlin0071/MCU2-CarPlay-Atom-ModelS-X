// Lightweight native lifecycle sentinel & fallback X11 placeholder for WebApp.tesla.carplay.
//
// Normal mode (Direct Composite):
//   Connects to carplayd's Unix socket (/run/thirdparty/carplay/shell.sock) and asks carplayd
//   to create and render 60 FPS EGL directly into WebApp.tesla.carplay. Because carplayd runs
//   outside freezer:/chromium, QtCar's ExternalDisplayView composites live CarPlay frames
//   natively throughout expand/collapse animations (zero black screen) and stacks popups on top.
//   On SIGTERM (OEM Browser switch / close), carplay-shell tells carplayd to destroy the window
//   synchronously before exiting.
//
// Notify mode (--notify wake|pause):
//   Called by /etc/sv/chromium/control/c (expand) and control/p (collapse) via tesla.carplay/config
//   to poke carplayd in <1 ms at animation start.
//
// Fallback mode (--standalone, or if carplayd is not running):
//   Creates a <2 MB dark X11 placeholder window named WebApp.tesla.carplay so QtCar never hangs.

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace {

int g_sig_pipe[2] = {-1, -1};

void on_signal(int) {
    if (g_sig_pipe[1] >= 0) {
        char b = 1;
        ssize_t r = ::write(g_sig_pipe[1], &b, 1);
        (void)r;
    }
}

bool sig_received() {
    if (g_sig_pipe[0] < 0) return false;
    struct pollfd p { g_sig_pipe[0], POLLIN, 0 };
    return ::poll(&p, 1, 0) > 0 && (p.revents & POLLIN);
}

void print_usage(const char* argv0) {
    std::fprintf(stderr,
        "Usage: %s [--name TITLE] [--width W] [--height H] [--pos-x X] [--pos-y Y]\n"
        "          [--socket PATH] [--standalone] [--notify wake|pause]\n",
        argv0);
}

int connect_unix(const std::string& path, int timeout_ms) {
    if (path.empty() || path.size() >= sizeof(sockaddr_un::sun_path)) return -1;
    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);

    int rc = ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    if (rc < 0 && errno == EINPROGRESS) {
        struct pollfd p { fd, POLLOUT, 0 };
        if (::poll(&p, 1, timeout_ms) > 0 && (p.revents & POLLOUT)) {
            int err = 0;
            socklen_t elen = sizeof(err);
            if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) == 0 && err == 0) {
                rc = 0;
            }
        }
    }
    if (rc < 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

bool write_all(int fd, const char* data, size_t len, int timeout_ms) {
    size_t sent = 0;
    while (sent < len) {
        struct pollfd p { fd, POLLOUT, 0 };
        int rc = ::poll(&p, 1, timeout_ms);
        if (rc <= 0) return false;
        ssize_t n = ::write(fd, data + sent, len - sent);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool read_line(int fd, std::string& out, int timeout_ms, bool watch_sig) {
    out.clear();
    char ch = 0;
    int elapsed = 0;
    while (elapsed < timeout_ms && out.size() < 128) {
        struct pollfd fds[2];
        int nfds = 1;
        fds[0].fd = fd;
        fds[0].events = POLLIN;
        fds[0].revents = 0;
        if (watch_sig && g_sig_pipe[0] >= 0) {
            fds[1].fd = g_sig_pipe[0];
            fds[1].events = POLLIN;
            fds[1].revents = 0;
            nfds = 2;
        }
        int step = (timeout_ms - elapsed > 50) ? 50 : (timeout_ms - elapsed);
        int rc = ::poll(fds, nfds, step);
        if (rc < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (rc == 0) {
            elapsed += step;
            continue;
        }
        if (nfds == 2 && (fds[1].revents & POLLIN)) return false;
        if (fds[0].revents & (POLLERR | POLLNVAL)) return false;
        if (fds[0].revents & (POLLIN | POLLHUP)) {
            ssize_t n = ::read(fd, &ch, 1);
            if (n <= 0) return !out.empty();
            if (ch == '\n') return true;
            if (ch != '\r') out.push_back(ch);
        }
    }
    return false;
}

// "tesla.carplay" for the window "WebApp.tesla.carplay"
std::string app_of(const std::string& win_name) {
    return win_name.rfind("WebApp.", 0) == 0 ? win_name.substr(7) : win_name;
}

int run_notify(const std::string& sock_path, const std::string& cmd, const std::string& app) {
    std::string msg;
    if (cmd == "wake" || cmd == "WAKE") msg = "WAKE " + app + "\n";
    else if (cmd == "pause" || cmd == "PAUSE") msg = "PAUSE " + app + "\n";
    else return 2;

    int fd = connect_unix(sock_path, 100);
    if (fd < 0) return 0; // carplayd not running; never block runit control scripts
    write_all(fd, msg.c_str(), msg.size(), 100);
    ::close(fd);
    return 0;
}

int run_standalone_x11(const std::string& win_name, int width, int height, int pos_x, int pos_y) {
    Display* d = nullptr;
    for (int attempt = 0; attempt < 30 && !sig_received(); ++attempt) {
        d = XOpenDisplay(nullptr);
        if (d) break;
        ::usleep(100000);
    }
    if (!d) {
        std::fprintf(stderr, "carplay-shell: XOpenDisplay failed (DISPLAY=%s)\n",
                     std::getenv("DISPLAY") ? std::getenv("DISPLAY") : "(null)");
        return 1;
    }

    const int scr = DefaultScreen(d);
    const Window root = RootWindow(d, scr);

    XSetWindowAttributes swa{};
    swa.background_pixel = 0x0b0f17;
    swa.border_pixel = 0;
    swa.override_redirect = False;
    swa.event_mask = ExposureMask | StructureNotifyMask;

    Window win = XCreateWindow(
        d, root, pos_x, pos_y,
        static_cast<unsigned int>(width), static_cast<unsigned int>(height),
        0, CopyFromParent, InputOutput, CopyFromParent,
        CWBackPixel | CWBorderPixel | CWOverrideRedirect | CWEventMask, &swa);

    XStoreName(d, win, win_name.c_str());

    Atom net_wm_name = XInternAtom(d, "_NET_WM_NAME", False);
    Atom utf8_str = XInternAtom(d, "UTF8_STRING", False);
    XChangeProperty(d, win, net_wm_name, utf8_str, 8, PropModeReplace,
                    reinterpret_cast<const unsigned char*>(win_name.c_str()),
                    static_cast<int>(win_name.size()));

    Atom net_wm_pid = XInternAtom(d, "_NET_WM_PID", False);
    unsigned long pid = static_cast<unsigned long>(::getpid());
    XChangeProperty(d, win, net_wm_pid, XA_CARDINAL, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char*>(&pid), 1);

    XClassHint cls{};
    cls.res_name = const_cast<char*>("chromium-browser");
    cls.res_class = const_cast<char*>("Chromium-browser");
    XSetClassHint(d, win, &cls);

    XSizeHints hints{};
    hints.flags = USPosition | USSize;
    hints.x = pos_x;
    hints.y = pos_y;
    hints.width = width;
    hints.height = height;
    XSetWMNormalHints(d, win, &hints);

    XMapWindow(d, win);
    XClearWindow(d, win);
    XFlush(d);

    std::fprintf(stderr, "carplay-shell: fallback X11 mapped '%s' (%dx%d+%d+%d, win=0x%lx, pid=%lu)\n",
                 win_name.c_str(), width, height, pos_x, pos_y,
                 static_cast<unsigned long>(win), pid);
    std::fflush(stderr);

    const int xfd = ConnectionNumber(d);
    bool running = true;
    while (running) {
        while (XPending(d) > 0) {
            XEvent ev{};
            XNextEvent(d, &ev);
            if (ev.type == Expose || ev.type == ConfigureNotify) {
                XClearWindow(d, win);
                XFlush(d);
            } else if (ev.type == DestroyNotify) {
                running = false;
                break;
            }
        }
        if (!running) break;

        struct pollfd fds[2];
        fds[0].fd = xfd;
        fds[0].events = POLLIN;
        fds[0].revents = 0;
        fds[1].fd = g_sig_pipe[0];
        fds[1].events = POLLIN;
        fds[1].revents = 0;

        int rc = ::poll(fds, 2, -1);
        if (rc < 0) continue;
        if (fds[1].revents & POLLIN) break;
        if (fds[0].revents & (POLLHUP | POLLERR | POLLNVAL)) break;
    }

    XUnmapWindow(d, win);
    XDestroyWindow(d, win);
    XFlush(d);
    XCloseDisplay(d);
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    std::string win_name = "WebApp.tesla.carplay";
    std::string sock_path = "/run/thirdparty/carplay/shell.sock";
    std::string notify_cmd;
    int width = 1180;
    int height = 1040;
    int pos_x = 1200;
    int pos_y = 0;
    bool standalone = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--name" && i + 1 < argc) {
            win_name = argv[++i];
        } else if (arg == "--width" && i + 1 < argc) {
            width = std::atoi(argv[++i]);
        } else if (arg == "--height" && i + 1 < argc) {
            height = std::atoi(argv[++i]);
        } else if (arg == "--pos-x" && i + 1 < argc) {
            pos_x = std::atoi(argv[++i]);
        } else if (arg == "--pos-y" && i + 1 < argc) {
            pos_y = std::atoi(argv[++i]);
        } else if (arg == "--socket" && i + 1 < argc) {
            sock_path = argv[++i];
        } else if (arg == "--notify" && i + 1 < argc) {
            notify_cmd = argv[++i];
        } else if (arg == "--standalone") {
            standalone = true;
        } else if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            return 0;
        } else {
            print_usage(argv[0]);
            return 2;
        }
    }

    ::signal(SIGPIPE, SIG_IGN);

    if (!notify_cmd.empty()) {
        return run_notify(sock_path, notify_cmd, app_of(win_name));
    }

    if (width < 64 || width > 4096) width = 1180;
    if (height < 64 || height > 4096) height = 1040;

    if (::pipe(g_sig_pipe) != 0) {
        std::perror("pipe");
        return 1;
    }
    for (int i = 0; i < 2; ++i) {
        ::fcntl(g_sig_pipe[i], F_SETFD, FD_CLOEXEC);
        int flags = ::fcntl(g_sig_pipe[i], F_GETFL, 0);
        if (flags >= 0) ::fcntl(g_sig_pipe[i], F_SETFL, flags | O_NONBLOCK);
    }

    struct sigaction sa{};
    sa.sa_handler = on_signal;
    ::sigemptyset(&sa.sa_mask);
    ::sigaction(SIGINT, &sa, nullptr);
    ::sigaction(SIGTERM, &sa, nullptr);

    int rc = 0;
    bool delegated = false;

    if (!standalone && !sock_path.empty()) {
        int fd = -1;
        for (int attempt = 0; attempt < 10 && !sig_received(); ++attempt) {
            fd = connect_unix(sock_path, 80);
            if (fd >= 0) break;
            ::usleep(40000);
        }

        if (fd >= 0) {
            char open_cmd[256];
            int n = std::snprintf(open_cmd, sizeof(open_cmd), "OPEN %d %d %lu %s\n",
                                  width, height, static_cast<unsigned long>(::getpid()), app_of(win_name).c_str());
            std::string reply;
            if (n > 0 && write_all(fd, open_cmd, static_cast<size_t>(n), 500) &&
                read_line(fd, reply, 2000, true) && reply == "OK") {
                delegated = true;
                std::fprintf(stderr, "carplay-shell: delegated '%s' (%dx%d, pid=%lu) to carplayd\n",
                             win_name.c_str(), width, height, static_cast<unsigned long>(::getpid()));
                std::fflush(stderr);

                // Sentinel loop: stay alive inside freezer:/chromium until SIGTERM (OEM Browser / close)
                // or carplayd disconnect. If carplayd restarts before SIGTERM, seamlessly re-OPEN.
                while (!sig_received()) {
                    if (fd >= 0) {
                        struct pollfd fds[2];
                        fds[0].fd = g_sig_pipe[0];
                        fds[0].events = POLLIN;
                        fds[0].revents = 0;
                        fds[1].fd = fd;
                        fds[1].events = POLLIN;
                        fds[1].revents = 0;

                        int prc = ::poll(fds, 2, -1);
                        if (prc < 0) continue;
                        if (fds[0].revents & POLLIN) break;
                        if (fds[1].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) {
                            char tmp[64];
                            ssize_t r = ::read(fd, tmp, sizeof(tmp));
                            if (r <= 0) {
                                std::fprintf(stderr, "carplay-shell: carplayd disconnected; waiting for reconnect/SIGTERM\n");
                                std::fflush(stderr);
                                ::close(fd);
                                fd = -1;
                            }
                        }
                    } else {
                        struct pollfd p { g_sig_pipe[0], POLLIN, 0 };
                        int prc = ::poll(&p, 1, 250);
                        if (prc > 0 && (p.revents & POLLIN)) break;
                        int nfd = connect_unix(sock_path, 80);
                        if (nfd >= 0) {
                            std::string r2;
                            if (write_all(nfd, open_cmd, static_cast<size_t>(n), 500) &&
                                read_line(nfd, r2, 2000, true) && r2 == "OK") {
                                fd = nfd;
                                std::fprintf(stderr, "carplay-shell: re-delegated '%s' to carplayd\n",
                                             win_name.c_str());
                                std::fflush(stderr);
                            } else {
                                ::close(nfd);
                            }
                        }
                    }
                }

                // Graceful shutdown: ask carplayd to synchronously destroy WebApp.tesla.carplay
                // before carplay-shell exits so QtCar sees onAppWindowClosed cleanly.
                if (fd >= 0) {
                    const std::string close_cmd = "CLOSE " + app_of(win_name) + "\n";
                    if (write_all(fd, close_cmd.c_str(), close_cmd.size(), 300)) {
                        std::string bye;
                        read_line(fd, bye, 500, false);
                    }
                    ::close(fd);
                }
            } else {
                ::close(fd);
            }
        }
    }

    if (!delegated && !sig_received()) {
        std::fprintf(stderr, "carplay-shell: carplayd socket unavailable (%s), falling back to local X11 placeholder\n",
                     sock_path.c_str());
        std::fflush(stderr);
        rc = run_standalone_x11(win_name, width, height, pos_x, pos_y);
    }

    ::close(g_sig_pipe[0]);
    ::close(g_sig_pipe[1]);
    return rc;
}
