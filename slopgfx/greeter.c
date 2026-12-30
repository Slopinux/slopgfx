/* One attempt per process. Passwords never enter the renderer, client IPC,
 * clipboard or SlopUI. login_program() decides (login.c); only numeric IDs return. */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include "greeter.h"
#include "input.h"
#include "font.h"
#include "terminal.h"

#define PASSWORD_MAX 128
/* Far more than one password hash takes on the slowest test machine. */
#define LOGIN_CHECK_MS 120000

/* An installed system has the program only in the profile of its packages. */
const char *login_program(void)
{
    static const char *const paths[] = {
        "/bin/login-verify", "/var/lib/spam/profiles/default/current/tree/bin/login-verify"};
    for (unsigned i = 0; i < sizeof paths / sizeof *paths; i++)
        if (!access(paths[i], X_OK))
            return paths[i];
    return NULL;
}

static void draw(struct gfx_surface *s, const char *name, unsigned active,
                 unsigned length, int denied, unsigned locks)
{
    unsigned x = s->width/2-200, y = s->height/2-130;
    gfx_fill_rect(s, x, y, 400, 260, 0x192640);
    gfx_fill_rect(s, x, y, 400, 4, denied ? 0xfda4af : 0x76ebce);
    gfx_draw_text(s, &gfx_font_5x7, "Slopinux", x+24, y+20, 0xffffff, 3);
    for (unsigned row = 0; row < 2; row++) {
        unsigned top = y+76+row*72;
        gfx_draw_text(s, &gfx_font_5x7, row ? "Password" : "User", x+24, top-16, 0x93c5fd, 1);
        gfx_fill_rect(s, x+24, top, 352, 36, row == active ? 0x76ebce : 0x64748b);
        gfx_fill_rect(s, x+26, top+2, 348, 32, 0x0b162b);
        if (!row)
            gfx_draw_text(s, &gfx_font_5x7, name, x+34, top+11, 0xffffff, 2);
        else
            for (unsigned i = 0; i < length && i < 27; i++)
                gfx_fill_rect(s, x+36+i*12, top+15, 6, 6, 0xffffff);
    }
    gfx_draw_text(s, &gfx_font_5x7, denied ? "Login incorrect" :
                  locks & CAPS_LOCK ? "Caps Lock is on" : "Enter: sign in   Esc: exit",
                  x+24, y+216, denied ? 0xfda4af : 0xffffff, 2);
}

/* What the prompt tells the renderer: who, and the locks that were set meanwhile. */
struct answer {
    struct identity id;
    unsigned locks;
};

struct entry {
    char name[28], password[PASSWORD_MAX+1];
    unsigned active;
};

/* Take one key. Returns -1 to go on, or how the prompt ends. */
static int typed(struct gfx_surface *s, struct entry *p, struct input_event e,
                 unsigned locks, int channel, int parent)
{
    char *line = p->active ? p->password : p->name;
    size_t n = strlen(line);
    if (e.code == 1)
        return LOGIN_CANCELLED;
    if (e.code == 15) {
        p->active ^= 1;
        gfx_wipe(p->password, sizeof p->password);
    } else if (e.code == 28 || e.code == 96) {
        if (p->active && p->name[0]) {
            struct login_check c;
            struct identity id;
            const char *program = login_program();
            if (!program || login_check(&c, program, LOGIN_CHECK_MS, parent, p->name,
                                        p->password, sizeof p->password, &id))
                return LOGIN_FAILED;
            int denied = !id.uid && !id.gid;
            if (denied)
                draw(s, p->name, p->active, 0, 1, locks);
            /* The program ends a refusal with the two-second delay. */
            if (login_check_end(&c, denied))
                return LOGIN_FAILED;
            if (denied)
                return LOGIN_DENIED;
            struct answer answer = {id, locks};
            return write(channel, &answer, sizeof answer) == sizeof answer ? 0 : 1;
        }
        p->active = !!p->name[0];
    } else if (e.code == 14) {
        if (n)
            line[n-1] = 0;
    } else {
        uint32_t c;
        if (term_key(e.code, e.mods & (SHIFT_MASK|CAPS_LOCK), &c) != 1 || c < 32 || c > 126)
            return -1;
        if (n+1 >= (p->active ? sizeof p->password : sizeof p->name))
            return LOGIN_DENIED;
        line[n] = (char)c;
    }
    draw(s, p->name, p->active, strlen(p->password), 0, locks);
    return -1;
}

static int prompt(struct gfx_surface *s, struct input *in, int channel, int parent)
{
    struct entry p = {0};
    static struct input_event events[INPUT_EVENTS];
    int result = -1;
    unsigned shown = in->locks;
    gfx_fill(s, 0x0b162b);
    draw(s, p.name, 0, 0, 0, shown);
    while (result < 0) {
        struct pollfd fds[2+INPUT_FDS] = {{channel, 0, 0}, {parent, POLLIN, 0}};
        input_fds(in, fds+2);
        if (poll(fds, 2+INPUT_FDS, input_wait(in, -1)) < 0 || fds[0].revents || fds[1].revents) {
            result = LOGIN_FAILED;
            break;
        }
        unsigned count = input_read(in, fds+2, events);
        for (unsigned i = 0; i < count && result < 0; i++)
            if (events[i].type == 1 && events[i].code != 272 && events[i].value == 1)
                result = typed(s, &p, events[i], in->locks, channel, parent);
        if (result < 0 && shown != in->locks) {
            shown = in->locks;
            draw(s, p.name, p.active, strlen(p.password), 0, shown);
        }
    }
    gfx_wipe(&p, sizeof p);
    gfx_wipe(events, sizeof events);
    gfx_wipe(in->devices, sizeof in->devices); /* This process ends now, also with keys after Enter. */
    return result;
}

static int become(struct identity id)
{
    return setgroups(0, NULL) || setgid(id.gid) || setuid(id.uid) ||
           getuid() != id.uid || geteuid() != id.uid || getgid() != id.gid ||
           getegid() != id.gid || getgroups(0, NULL);
}

int greeter_login(struct gfx_surface *s, struct input *in, int parent)
{
    int fd[2], status;
    if (pipe2(fd, O_CLOEXEC))
        return LOGIN_FAILED;
    pid_t pid = fork();
    if (!pid) {
        if (close(fd[0]) || prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0))
            _exit(1);
        _exit(prompt(s, in, fd[1], parent));
    }
    if (close(fd[1]) || pid < 0) {
        (void)close(fd[0]);
        return LOGIN_FAILED;
    }
    if (printf("slopgfx: login renderer=%d prompt=%d\n", (int)getpid(), (int)pid) < 0 ||
        fflush(stdout)) {
        (void)close(fd[0]);
        return LOGIN_FAILED;
    }
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) {
            (void)close(fd[0]);
            return LOGIN_FAILED;
        }
    gfx_fill(s, 0x0b162b);
    struct answer answer = {0};
    ssize_t got = read(fd[0], &answer, sizeof answer);
    struct identity id = answer.id;
    if (close(fd[0]) || !WIFEXITED(status))
        return LOGIN_FAILED;
    int result = WEXITSTATUS(status);
    if (!got && (result == LOGIN_DENIED || result == LOGIN_CANCELLED))
        return result;
    if (result || got != sizeof answer || !id.uid || !id.gid || id.uid == 65534 ||
        become(id) || chdir("/"))
        return LOGIN_FAILED;
    in->locks = answer.locks;
    return 0;
}
