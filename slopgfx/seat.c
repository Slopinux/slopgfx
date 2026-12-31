/* G4b, dedicated QEMU graphics image. The parent owns the VT and opens input devices
 * (input.c), but keeps none of the evdev grabs. During login the prompt shares the
 * renderer's grabs. */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "desktop.h"
#include "channel.h"
#include "fb.h"
#include "ui.h"
#include "terminal.h"
#include "viewer.h"
#include "greeter.h"

/* Linux x86_64 evdev and vt_ioctl(4), D-006. */
struct vt_mode {
    unsigned char mode, wait;
    short release, acquire, force;
};
struct vt_state { unsigned short active, signal, state; };
_Static_assert(sizeof(struct vt_mode) == 8, "seat ABI");
enum {
    VT_GETMODE = 0x5601, VT_SETMODE = 0x5602, VT_GETSTATE = 0x5603,
    VT_RELDISP = 0x5605
};

static void cannot_open(struct desktop *d, const char *title, const char *why)
{
    char what[sizeof d->told];
    (void)snprintf(what, sizeof what, "%s cannot start", title);
    panel_tell(d, what, why);
    (void)fprintf(stderr, "slopgfx: cannot open window: %s: %s\n", title, why);
}

static void disconnect(struct desktop *d, struct peer *peers, unsigned id)
{
    struct peer *p = &peers[id-1];
    const char *title = d->titles[id-1];
    int opened = p->front_serial || p->close_by;
    desktop_disconnect(d, id);
    int status = peer_stop(p);
    if (!opened) {
        char why[sizeof d->why];
        peer_reason(status, why, sizeof why);
        cannot_open(d, title, why);
    }
}

static void request_close(struct desktop *d, struct peer *peers, unsigned id)
{
    int64_t now = milliseconds();
    if (now < 0 || peer_close(&peers[id-1], now))
        disconnect(d, peers, id);
}

static void toggle_window(struct desktop *d, struct peer *peers, unsigned id)
{
    struct peer *p = &peers[id-1];
    if (peer_resizing(p) || p->close_by)
        return;
    desktop_toggle(d);
    if (d->resize_id && peer_resize(p, d->resize_w, d->resize_h))
        disconnect(d, peers, id);
}

/* After CLOSE, wait for exit rather than treating socket hangup as a
 * reason to kill a child that may still be cleaning up. */
static int close_timeout(struct desktop *d, struct peer *peers)
{
    int timeout = -1;
    for (unsigned i = 0; i < WINDOWS; i++) {
        struct peer *p = &peers[i];
        if (!p->close_by)
            continue;
        if (peer_closing(p)) {
            int status;
            pid_t pid;
            do {
                pid = waitpid(p->pid, &status, WNOHANG);
            } while (pid < 0 && errno == EINTR);
            if (pid == p->pid || (pid < 0 && errno == ECHILD)) {
                p->pid = 0;
                disconnect(d, peers, i+1);
                continue;
            }
        }
        int64_t now = milliseconds();
        if (now < 0 || now >= p->close_by)
            disconnect(d, peers, i+1);
        else if (timeout < 0 || p->close_by - now < timeout)
            timeout = (int)(p->close_by - now);
    }
    return timeout;
}

static void start_app(struct desktop *d, struct peer *peers, struct automation *ui,
                      const struct application *app)
{
    for (unsigned i = 0; i < WINDOWS; i++) {
        if (peers[i].fd >= 0)
            continue;
        /* A disconnect and a launch may share a poll turn. Never carry a
         * script's authority over to a replacement in the same slot. */
        if (ui->target == &peers[i])
            ui_revoke(ui);
        if (!peer_start(&peers[i], app, -1)) {
            if (!desktop_open(d, i+1, app, CASCADE))
                return;
            (void)peer_stop(&peers[i]);
        }
        cannot_open(d, app->title, strerror(errno));
        return;
    }
    d->menu = 1; /* It says that all windows are in use. */
    panel_draw(d);
    (void)fputs("slopgfx: cannot open window: the limit is reached\n", stderr);
}

/* 0 when the desktop can end now. Otherwise it asks first. */
static int stays(struct desktop *d, const struct peer peers[WINDOWS])
{
    for (unsigned i = 0; i < WINDOWS; i++)
        if (peer_unsaved(&peers[i])) {
            panel_ask(d);
            return 1;
        }
    return 0;
}

static int interact(struct desktop *d, int parent, struct input *in,
                    struct peer peers[WINDOWS], struct automation *ui, const struct session *session)
{
    sigset_t mask;
    if (sigemptyset(&mask) || sigaddset(&mask, SIGCHLD))
        return 1;
    int children = signalfd(-1, &mask, SFD_CLOEXEC);
    if (children < 0)
        return 1;
    enum { CHILDREN = 1, SCRIPT, FLIP, CLIENTS, DEVICES = CLIENTS+WINDOWS, FDS = DEVICES+INPUT_FDS };
    struct pollfd fds[FDS] = {
        {parent,POLLIN,0}, {children,POLLIN,0}, {-1,POLLIN,0}, {-1,POLLIN,0}};
    static struct input_event events[INPUT_EVENTS];
    int showing = 0;
    unsigned refused = 0;
    /* Each line in one write: the shell may show its prompt at the same time. */
    if (printf("slopgfx: desktop ready renderer=%d\n", (int)getpid()) < 0 ||
        printf("slopgfx: clients=%d", (int)peers[0].pid) < 0 ||
        (peers[1].fd >= 0 && printf(",%d", (int)peers[1].pid) < 0) ||
        putchar('\n') < 0 || fflush(stdout) != 0 || ui_start(ui, session, peers))
        return 1;
    for (;;) {
        int timeout = close_timeout(d, peers);
        int next = ui_step(ui, fds[SCRIPT].revents, milliseconds());
        if (showing != (ui->fd >= 0)) {
            showing = ui->fd >= 0;
            desktop_grant(d, showing ? session->target : 0, session->invoke);
        }
        fds[SCRIPT].revents = 0;
        if (next >= 0 && (timeout < 0 || next < timeout))
            timeout = next;
        fds[SCRIPT].fd = ui->fd;
        fds[SCRIPT].events = ui->request.op ? 0 : POLLIN;
        struct kms *k = d->kms;
        if (k && !k->pending &&
            (d->scene.pending || d->old_x != d->x || d->old_y != d->y)) {
            unsigned n = d->scene.pending;
            desktop_compose(d);
            desktop_scanout(d, n, k->next, k->buffers[k->next]);
            if (kms_submit(k)) {
                if (k->serial || kms_close(k))
                    return 1;
                if (puts("slopgfx: flip unavailable; fallback fbdev (unsynchronised)") < 0 ||
                    fflush(stdout))
                    return 1;
                d->kms = k = NULL;
                scene_damage(&d->scene, (struct region){0,0,d->display.width,d->display.height});
            }
        }
        if (!k)
            desktop_present(d);
        fds[FLIP].fd = k && k->pending ? k->fd : -1;
        if (fds[FLIP].fd >= 0) {
            int64_t now = milliseconds();
            if (now < 0 || now >= k->deadline)
                return 1;
            if (timeout < 0 || k->deadline-now < timeout)
                timeout = (int)(k->deadline-now);
        }
        for (unsigned i = 0; i < WINDOWS; i++)
            fds[CLIENTS+i] = (struct pollfd){peer_closing(&peers[i]) ? -1 : peers[i].fd, POLLIN, 0};
        input_fds(in, fds+DEVICES);
        if (poll(fds, FDS, input_wait(in, timeout)) < 0) {
            if (errno == EINTR) {
                fds[SCRIPT].revents = 0;
                continue;
            }
            return 1;
        }
        if (fds[0].revents)
            return 1;
        if (fds[FLIP].revents) {
            if (!k || fds[FLIP].revents != POLLIN || kms_complete(k))
                return 1;
            if (k->serial == 1 &&
                (puts("slopgfx: KMS flip event received") < 0 || fflush(stdout)))
                return 1;
        }
        if (fds[CHILDREN].revents) {
            struct signalfd_siginfo info;
            if (fds[CHILDREN].revents != POLLIN || read(children, &info, sizeof info) != sizeof info)
                return 1;
        }
        /* At most one packet per client per turn, even under a flood. */
        for (unsigned i = 0; i < WINDOWS; i++) {
            short events = fds[CLIENTS+i].revents;
            if (events && (events != POLLIN || peer_dispatch(&peers[i], d, i+1)))
                disconnect(d, peers, i+1);
        }
        unsigned count = input_read(in, fds+DEVICES, events);
        if (in->refused > refused)
            panel_tell(d, "Too many keyboards and mice",
                       "The new one is not used. Pull out another one and plug it in again.");
        refused = in->refused;
        if (d->locks != in->locks) {
            d->locks = in->locks;
            panel_draw(d);
        }
        for (unsigned j = 0; j < count; j++) {
            struct input_event e = events[j];
            unsigned mods = e.mods & ~LEFT_ALT, alt = e.mods & LEFT_ALT;
            if (e.type != 1 || e.code == 272) {
                desktop_mouse(d, e.type, e.code, e.value);
                if (d->resize_id &&
                    peer_resize(&peers[d->resize_id-1], d->resize_w, d->resize_h))
                    disconnect(d, peers, d->resize_id);
                if (d->toggle_id)
                    toggle_window(d, peers, d->toggle_id);
                if (d->close_id)
                    request_close(d, peers, d->close_id);
                if (d->pressed &&
                    peer_press(&peers[d->pressed-1], d->local_x, d->local_y))
                    disconnect(d, peers, d->pressed);
            } else {
                if (e.value == 1 && e.code == 66)
                    ui_revoke(ui);
                if (e.value == 2 && (d->menu || d->asking))
                    continue;
                if (e.value == 1 && (!d->asking || d->asking == NOTICE) &&
                    ends_desktop(e.code, e.mods)) {
                    if (!stays(d, peers))
                        return 0;
                    continue;
                }
                if (e.value == 1 && panel_key(d, e.code))
                    goto action;
                unsigned focus = desktop_focus(d);
                if (e.value == 2 && focus && peers[focus-1].pad &&
                    e.code == 31 && (mods & CTRL_MASK))
                    continue;
                if (!alt && focus && (peers[focus-1].terminal || peers[focus-1].fields ||
                    peers[focus-1].files ||
                    (peers[focus-1].counter && e.value == 1 && !(mods & (CTRL_MASK|ALTGR)))) &&
                    peer_key(&peers[focus-1], e.code, mods))
                    disconnect(d, peers, focus);
                if (e.value == 2)
                    continue;
                if (alt && e.code == 20 && !d->grab)
                    start_app(d, peers, ui, app_find("terminal"));
                if (alt && e.code == 67)
                    desktop_minimise(d);
                if (alt && e.code >= 2 && e.code < 2+WINDOWS)
                    desktop_task(d, e.code-1);
                if (alt && e.code == 15)
                    desktop_cycle(d);
                unsigned id = desktop_focus(d);
                if (alt && e.code == 62 && id)
                    request_close(d, peers, id);
                if (alt && e.code == 68 && id)
                    toggle_window(d, peers, id);
                if (!alt && e.code == 28 && id && !peers[id-1].terminal &&
                    peer_activate(&peers[id-1]))
                    disconnect(d, peers, id);
            }
action:
            if (d->action) {
                unsigned row = d->action;
                d->action = 0;
                if (row == DISCARD || (row == MENU_EXIT && !stays(d, peers)))
                    return 0;
                if (row <= APP_COUNT)
                    start_app(d, peers, ui, &catalogue[row-1]);
            }
        }
    }
}

/* Poll even on a late frame so loss of the supervisor cannot go unnoticed. */
int bench_cancelled(int parent, struct input *in, int ms)
{
    struct pollfd fds[1+INPUT_FDS] = {{parent, POLLIN, 0}};
    static struct input_event events[INPUT_EVENTS];
    input_fds(in, fds+1);
    if (poll(fds, 1+INPUT_FDS, input_wait(in, ms)) < 0 || fds[0].revents)
        return 1;
    unsigned count = input_read(in, fds+1, events);
    for (unsigned i = 0; i < count; i++)
        if (events[i].type == 1 && events[i].value == 1 &&
            (events[i].code == 1 || events[i].code == 60))
            return 1;
    return 0;
}

static int view_image(int parent, struct input *in, struct gfx_surface *s,
                      const struct gfx_image *image)
{
    struct viewer v;
    if (viewer_init(&v, s, image) || viewer_draw(&v))
        return 1;
    (void)printf("slopgfx: viewer ready %ux%u renderer=%d\n",
                 image->width, image->height, getpid());
    (void)fflush(stdout);
    static struct input_event events[INPUT_EVENTS];
    for (;;) {
        struct pollfd fds[1+INPUT_FDS] = {{parent, POLLIN, 0}};
        input_fds(in, fds+1);
        if (poll(fds, 1+INPUT_FDS, input_wait(in, -1)) < 0) {
            if (errno == EINTR)
                continue;
            return 1;
        }
        if (fds[0].revents)
            return 1;
        int redraw = 0;
        unsigned count = input_read(in, fds+1, events);
        for (unsigned i = 0; i < count; i++) {
            enum viewer_action action = viewer_event(VIEW_IGNORE, events[i].type, events[i].code,
                                                     events[i].value);
            if (action == VIEW_EXIT)
                return 0;
            if (action == VIEW_KEY)
                redraw |= viewer_key(&v, events[i].code);
        }
        if (redraw && viewer_draw(&v))
            return 1;
    }
}

static int renderer(int parent, int lifetime, int devices, const struct session *session)
{
    static struct input in;
    struct fbdev fb;
    struct desktop d;
    /* Only the supervisor stays in the launching shell's terminal session. */
    if (setsid() < 0)
        return 1;
    /* USB enumeration and module probes can finish after the Live shell starts. */
    input_init(&in, devices);
    if (input_open(&in, INPUT_KEYS | (session->viewer ? 0 : INPUT_POINTER), parent,
                   session->live ? 4000 : 0) || fbdev_open_console(&fb) < 0)
        return 1;
    struct gfx_surface s = fb.surface;
    if (s.red.offset != 16 || s.green.offset != 8 || s.blue.offset || s.stride % 4 ||
        s.width < 640 || s.height < 480 || s.width > 4096 || s.height > 2160) {
        errno = EOPNOTSUPP;
        return 1;
    }
    in.size[0] = s.width;
    in.size[1] = s.height;
    struct plane p = {fb.map, fb.map_length/4, s.width, s.height, s.stride/4};
    struct kms kms = {.fd = -1};
    if (session->kms && kms_open(&kms, fb.number, p.width, p.height)) {
        int error = errno;
        if (kms_close(&kms))
            return 1;
        (void)printf("slopgfx: KMS unavailable errno=%d; fallback fbdev (unsynchronised)\n", error);
    }
    if (session->login) {
        int result = greeter_login(&s, &in, parent);
        if (result)
            return result;
        /* What was plugged in during the login was the prompt's, and nobody has it now. */
        if (close(lifetime) || input_drain(&in) || input_rescan(&in))
            return LOGIN_FAILED;
    } else if (setgroups(0, NULL) || setgid(65534) || setuid(65534))
        return 1;
    if (session->viewer)
        return view_image(parent, &in, &s, session->viewer);
    if (desktop_init(&d, p, session) < 0)
        return 1;
    d.kms = kms.fd >= 0 ? &kms : NULL;
    d.locks = in.locks;
    panel_draw(&d);
    struct peer peers[WINDOWS] = {0};
    for (unsigned i = 0; i < WINDOWS; i++)
        peers[i].fd = -1;
    int grant[2] = {-1,-1};
    if (session->invoke && pipe2(grant, O_CLOEXEC))
        return 1;
    struct automation ui = {.fd = -1, .writer = grant[1]};
    int result = 1;
    if (!peer_start(&peers[0], session->apps[0], session->target == 1 ? grant[0] : -1) &&
        (!session->apps[1] || !peer_start(&peers[1], session->apps[1],
                                         session->target == 2 ? grant[0] : -1)))
        result = session->benchmark ? desktop_bench(&d, peers, parent, &in) :
                 interact(&d, parent, &in, peers, &ui, session);
    ui_stop(&ui);
    if (grant[0] >= 0)
        (void)close(grant[0]);
    for (unsigned i = 0; i < WINDOWS; i++)
        (void)peer_stop(&peers[i]);
    if (kms_close(&kms))
        result = 1;
    desktop_destroy(&d);
    return result;
}

/* Serve the renderer's requests for input devices until a signal arrives. */
static int next_signal(int signals, int devices, unsigned kinds, struct signalfd_siginfo *info)
{
    int watch = input_watch();
    if (watch < 0)
        (void)fputs("slopgfx: devices that are plugged in later are not found\n", stderr);
    struct pollfd fds[] = {{signals, POLLIN, 0}, {devices, POLLIN, 0}, {watch, POLLIN, 0}};
    for (;;) {
        if (poll(fds, 3, -1) < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (fds[0].revents) {
            ssize_t n = read(signals, info, sizeof *info);
            if (n < 0 && errno == EINTR)
                continue;
            if (watch >= 0)
                (void)close(watch);
            return n == sizeof *info ? (int)info->ssi_signo : 0;
        }
        int scan = 0;
        char byte;
        if (fds[1].revents) {
            ssize_t n = recv(devices, &byte, 1, MSG_DONTWAIT);
            if (n == 1)
                scan = 1;
            else if (n == 0 || (errno != EINTR && errno != EAGAIN))
                fds[1].fd = -1; /* The renderer ends: SIGCHLD follows. */
        }
        if (fds[2].revents && input_appeared(watch))
            scan = 1;
        if (scan)
            input_scan(devices, kinds);
    }
    if (watch >= 0)
        (void)close(watch);
    return 0;
}

static int supervise(int tty, int signals, int *release, const struct session *session)
{
    int pipefd[2], devices[2], status;
    if (pipe2(pipefd, O_CLOEXEC) < 0)
        return 1;
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, devices)) {
        (void)close(pipefd[0]);
        (void)close(pipefd[1]);
        return 1;
    }
    /* Only the renderer and prompt inherit this writer. Even if the renderer
     * dies between fork and PR_SET_PDEATHSIG, wait for the prompt's EOF. */
    int lifetime[2] = {-1, -1};
    const int login = session->login;
    if (login && pipe2(lifetime, O_CLOEXEC)) {
        (void)close(devices[0]);
        (void)close(devices[1]);
        (void)close(pipefd[0]);
        (void)close(pipefd[1]);
        return 1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        if (login) {
            (void)close(lifetime[0]);
            (void)close(lifetime[1]);
        }
        (void)close(devices[0]);
        (void)close(devices[1]);
        (void)close(pipefd[0]);
        (void)close(pipefd[1]);
        return 1;
    }
    if (!pid) {
        if (close(tty) || close(signals) || close(pipefd[1]) || close(devices[0]) ||
            (login && close(lifetime[0])))
            _exit(1);
        int result = renderer(pipefd[0], lifetime[1], devices[1], session);
        if (result == 1 && !session->benchmark)
            (void)fprintf(stderr, "slopgfx: renderer: %s\n", strerror(errno));
        _exit(result);
    }
    (void)close(pipefd[0]);
    (void)close(devices[1]);
    if (login)
        (void)close(lifetime[1]);
    struct signalfd_siginfo info = {0};
    int sig = next_signal(signals, devices[0], INPUT_KEYS | (session->viewer ? 0 : INPUT_POINTER), &info);
    (void)close(devices[0]);
    (void)close(pipefd[1]);
    *release = sig == SIGUSR1;
    int failed = 0;
    if ((sig != SIGCHLD || info.ssi_code == 5 /* CLD_STOPPED */) &&
        kill(pid, SIGKILL) < 0 && errno != ESRCH)
        failed = 1;
    while (!failed && waitpid(pid, &status, 0) < 0)
        failed = errno != EINTR;
    if (login) {
        char unused;
        ssize_t n;
        do {
            n = read(lifetime[0], &unused, 1);
        } while (n < 0 && errno == EINTR);
        if (close(lifetime[0]) || n != 0)
            return 1;
    }
    if (failed)
        return 1;
    if (sig != SIGCHLD)
        return *release ? session->benchmark : sig ? 128 + sig : 1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

/* While a console is in graphics mode, the kernel does not scroll it: all lines that are written at the bottom
 * end up in the last row, and the shell's prompt would come on top of them. */
int text_mode(int tty)
{
    int result = ioctl_int(tty, KDSETMODE, KD_TEXT);
    (void)write(tty, "\033[K", 3); /* only the display, and it must not wait for a stopped console */
    return result;
}

int desktop_session(const struct session *session)
{
    sigset_t mask;
    if (getuid() || geteuid()) {
        (void)fputs("slopgfx: only root can use the screen, keyboard and mouse; log in as root\n", stderr);
        return 1;
    }
    /* Before the prompt, so that nobody types a password for nothing. */
    if (session->login && login_program_missing()) {
        (void)fputs("slopgfx: login failed: the program /bin/login-verify is missing\n", stderr);
        return 1;
    }
    int tty = open("/dev/tty1", O_RDWR | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
    struct vt_mode saved, managed = {1, 0, SIGUSR1, SIGUSR2, 0};
    struct vt_state state;
    int mode, release = 0, result = 1;
    if (tty < 0 || ioctl(tty, VT_GETSTATE, &state) || state.active != 1 ||
        ioctl(tty, VT_GETMODE, &saved) || saved.mode ||
        ioctl(tty, KDGETMODE, &mode) || mode != KD_TEXT ||
        sigemptyset(&mask) || sigaddset(&mask, SIGCHLD) ||
        sigaddset(&mask, SIGUSR1) || sigaddset(&mask, SIGUSR2) ||
        sigaddset(&mask, SIGINT) || sigaddset(&mask, SIGTERM) ||
        sigaddset(&mask, SIGTSTP) ||
        sigaddset(&mask, SIGHUP) || sigaddset(&mask, SIGQUIT) ||
        sigprocmask(SIG_BLOCK, &mask, NULL))
        goto failed;
    int signals = signalfd(-1, &mask, SFD_CLOEXEC);
    if (signals < 0 || ioctl(tty, VT_SETMODE, &managed))
        goto failed;
    if (!ioctl(tty, VT_GETSTATE, &state) && state.active == 1 &&
        !ioctl_int(tty, KDSETMODE, KD_GRAPHICS))
        result = supervise(tty, signals, &release, session);
    if (text_mode(tty))
        result = 1;
    if (release && ioctl_int(tty, VT_RELDISP, 1))
        result = 1;
    if (ioctl(tty, VT_SETMODE, &saved))
        result = 1;
    if (session->login && result == LOGIN_CANCELLED)
        return 0;
    if (session->login && (result == LOGIN_DENIED || result == LOGIN_FAILED)) {
        (void)fputs(result == LOGIN_DENIED ? "slopgfx: Login incorrect\n" :
                    "slopgfx: login failed: an error, and not a wrong password\n", stderr);
        return 1;
    }
    if (result != 1)
        return result;
failed:
    if (session->viewer) {
        (void)fputs("slopgfx: viewer requires free active tty1, keyboard and an XRGB framebuffer (640x480 to 4096x2160)\n",
                    stderr);
        return 1;
    }
    (void)fputs("slopgfx: desktop requires free active tty1, keyboard, mouse or tablet and an XRGB framebuffer (640x480 to 4096x2160)\n",
                stderr);
    return 1;
}
