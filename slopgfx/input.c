/* Keyboards, mice and tablets, also those that are plugged in later. The supervisor opens and grabs
 * them; the grab belongs to the open descriptor, so it ends with the renderer that got it. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "channel.h"
#include "input.h"
#include "terminal.h"

/* evdev, netlink(7) and unix(7), D-006. */
enum { EVIOCGRAB = 0x40044590, KOBJECT_UEVENT = 15, SCM_RIGHTS = 1, MSG_CMSG_CLOEXEC = 0x40000000 };
struct netlink_address {
    unsigned short family, pad;
    unsigned pid, groups;
};
_Static_assert(sizeof(struct event) == 24 && sizeof(struct netlink_address) == 12, "input ABI");

int input_watch(void)
{
    struct netlink_address kernel = {AF_NETLINK, 0, 0, 1};
    int fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, KOBJECT_UEVENT);
    if (fd >= 0 && bind(fd, (const struct sockaddr *)&kernel, sizeof kernel)) {
        (void)close(fd);
        fd = -1;
    }
    return fd;
}

/* The kernel sends "add@/devices/.../event5" after it has made /dev/input/event5. */
int input_appeared(int watch)
{
    char message[512];
    int found = 0;
    for (;;) {
        ssize_t n = recv(watch, message, sizeof message-1, MSG_DONTWAIT);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0) /* ENOBUFS: a message was lost, perhaps this one. */
            return found || errno == ENOBUFS;
        message[n] = 0;
        const char *name = strrchr(message, '/');
        found |= !strncmp(message, "add@", 4) && name && !strncmp(name, "/event", 6);
    }
}

/* The range of both axes, if the device has a position on them. */
static int device_range(int fd, int range[2][3])
{
    for (unsigned axis = 0; axis < 2; axis++) {
        int info[6]; /* value, minimum, maximum, fuzz, flat, resolution */
        if (ioctl(fd, 0x80184540UL + axis, info) < 0 || info[1] >= info[2] ||
            (int64_t)info[2]-info[1] > INT32_MAX) /* EVIOCGABS */
            return -1;
        range[axis][0] = info[1];
        range[axis][1] = info[2];
        range[axis][2] = info[0];
    }
    return 0;
}

static unsigned device_kinds(int fd, int range[2][3])
{
    memset(range, 0, 2*sizeof range[0]);
    unsigned char keys[64] = {0}, axes[4] = {0};
    unsigned kinds = 0;
    if (ioctl(fd, 0x80404521UL, keys) < 0) /* EVIOCGBIT(EV_KEY,64) */
        return 0;
    /* Codes 1 to 83 are the keys that type, with the number pad. */
    unsigned typing = (keys[0] & 0xfe) | (keys[10] & 0x0f);
    for (unsigned i = 1; i < 10; i++)
        typing |= keys[i];
    if (typing)
        kinds |= INPUT_KEYS;
    if (!(keys[272/8] & 1))
        return kinds;
    /* EVIOCGBIT(EV_REL,4). A tablet has EV_ABS axes. So has a touchpad, which says that it
     * feels a finger (code 325): a position there is not one on the screen. */
    if (ioctl(fd, 0x80044522UL, axes) >= 0 && (axes[0] & 3) == 3)
        kinds |= INPUT_POINTER;
    else if (ioctl(fd, 0x80044523UL, axes) >= 0 && (axes[0] & 3) == 3 &&
             !(keys[325/8] & (1 << 325%8)) && !device_range(fd, range))
        kinds |= INPUT_POINTER;
    return kinds;
}

static int pass(int channel, int fd)
{
    char byte = fd >= 0;
    struct iovec vec = {&byte, 1};
    union {
        struct cmsghdr header;
        unsigned char space[CMSG_SPACE(sizeof fd)];
    } control;
    struct msghdr msg = {.msg_iov = &vec, .msg_iovlen = 1};
    if (fd >= 0) {
        memset(&control, 0, sizeof control);
        control.header = (struct cmsghdr){CMSG_LEN(sizeof fd), SOL_SOCKET, SCM_RIGHTS};
        memcpy(CMSG_DATA(&control.header), &fd, sizeof fd);
        msg.msg_control = &control;
        msg.msg_controllen = sizeof control;
    }
    return sendmsg(channel, &msg, MSG_NOSIGNAL | MSG_DONTWAIT) == 1 ? 0 : -1;
}

void input_scan(int channel, unsigned kinds)
{
    DIR *dir = opendir("/dev/input");
    struct dirent *e;
    while (dir && (e = readdir(dir))) {
        char path[32];
        int n = snprintf(path, sizeof path, "/dev/input/%s", e->d_name);
        if (strncmp(e->d_name, "event", 5) || n < 0 || (size_t)n >= sizeof path)
            continue;
        /* A device can go at any time. The renderer has already grabbed those it uses. */
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0)
            continue;
        int range[2][3];
        if ((device_kinds(fd, range) & kinds) && !ioctl_int(fd, EVIOCGRAB, 1) && pass(channel, fd))
            (void)fprintf(stderr, "slopgfx: %s: %s\n", path, strerror(errno));
        (void)close(fd);
    }
    if (dir)
        (void)closedir(dir);
    (void)pass(channel, -1); /* If the renderer has ended, SIGCHLD says so. */
}

void input_init(struct input *in, int channel)
{
    *in = (struct input){.channel = channel};
    for (unsigned i = 0; i < INPUTS; i++)
        in->devices[i].fd = -1;
}

int input_rescan(struct input *in)
{
    char byte = 0;
    return send(in->channel, &byte, 1, MSG_NOSIGNAL | MSG_DONTWAIT) == 1 ? 0 : -1;
}

unsigned input_kinds(const struct input *in)
{
    unsigned kinds = 0;
    for (unsigned i = 0; i < INPUTS; i++)
        kinds |= in->devices[i].kinds;
    return kinds;
}

int input_add(struct input *in, int fd, unsigned kinds, int range[2][3])
{
    for (unsigned i = 0; i < INPUTS; i++)
        if (in->devices[i].fd < 0) {
            struct input_device *d = &in->devices[i];
            *d = (struct input_device){.fd = fd, .kinds = kinds};
            for (unsigned axis = 0; range && axis < 2; axis++) {
                d->low[axis] = range[axis][0];
                d->span[axis] = range[axis][1]-range[axis][0];
                d->at[axis] = range[axis][2];
            }
            return 0;
        }
    /* It stays open until it is pulled out, so it stays grabbed: nothing typed on it reaches the
     * console. If there is no room even for that, the session ends, and with it all grabs. */
    (void)fprintf(stderr, "slopgfx: only %d input devices can be used\n", INPUTS);
    if (in->refused == REFUSED) {
        (void)fputs("slopgfx: too many input devices; the desktop ends\n", stderr);
        exit(1);
    }
    in->refused_fds[in->refused++] = fd;
    return -1;
}

/* One packet of the supervisor. Returns 1, or 0 if there is none. */
static int receive(struct input *in)
{
    char byte;
    int fd;
    struct iovec vec = {&byte, 1};
    union {
        struct cmsghdr header;
        unsigned char space[CMSG_SPACE(sizeof fd)];
    } control;
    struct msghdr msg = {.msg_iov = &vec, .msg_iovlen = 1, .msg_control = &control,
                         .msg_controllen = sizeof control};
    ssize_t n;
    do {
        n = recvmsg(in->channel, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
    } while (n < 0 && errno == EINTR);
    if (n != 1)
        return 0;
    struct cmsghdr *header = CMSG_FIRSTHDR(&msg);
    if (!header) {
        in->scans++;
    } else if (header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS &&
               header->cmsg_len == CMSG_LEN(sizeof fd)) {
        memcpy(&fd, CMSG_DATA(header), sizeof fd);
        /* Start with the locks of the text console, as the lights show them: EVIOCGLED. The
         * lights stay so, because changing them needs the right to write to the device. */
        unsigned char lights[8] = {0};
        if (!in->scans && ioctl(fd, 0x80084519UL, lights) >= 0)
            in->locks |= (lights[0] & 1 ? NUM_LOCK : 0) | (lights[0] & 2 ? CAPS_LOCK : 0);
        int range[2][3];
        unsigned kinds = device_kinds(fd, range);
        (void)input_add(in, fd, kinds, range);
    }
    return 1;
}

int input_open(struct input *in, unsigned kinds, int parent, int ms)
{
    int64_t start = milliseconds();
    if (start < 0 || input_rescan(in))
        return -1;
    for (;;) {
        while (receive(in))
            continue;
        unsigned missing = kinds & ~input_kinds(in);
        if (!missing)
            return 0;
        int64_t now = milliseconds(), end = start + (in->scans ? ms : 5000);
        if (now < start || now >= end) {
            (void)fprintf(stderr, "slopgfx: no compatible %s found\n",
                          missing & INPUT_KEYS ? "keyboard" : "mouse or tablet");
            errno = ENODEV;
            return -1;
        }
        struct pollfd fds[] = {{parent, POLLIN, 0}, {in->channel, POLLIN, 0}};
        if (poll(fds, 2, (int)(end-now)) < 0 && errno != EINTR)
            return -1;
        if (fds[0].revents || (fds[1].revents & (POLLHUP | POLLERR))) {
            errno = EPIPE;
            return -1;
        }
    }
}

void input_fds(const struct input *in, struct pollfd fds[INPUT_FDS])
{
    fds[0] = (struct pollfd){in->channel, POLLIN, 0};
    for (unsigned i = 0; i < INPUTS; i++)
        fds[i+1] = (struct pollfd){in->devices[i].fd, POLLIN, 0};
    for (unsigned i = 0; i < REFUSED; i++) /* only its end is of interest, which needs no flag */
        fds[1+INPUTS+i] = (struct pollfd){i < in->refused ? in->refused_fds[i] : -1, 0, 0};
}

static unsigned modifiers(const struct input *in)
{
    unsigned mods = 0;
    for (unsigned i = 0; i < INPUTS; i++)
        mods |= in->devices[i].mods;
    return mods;
}

static unsigned button(const struct input *in)
{
    unsigned down = 0;
    for (unsigned i = 0; i < INPUTS; i++)
        down |= in->devices[i].button;
    return down;
}

static unsigned modifier(unsigned code)
{
    switch (code) {
    case 42: return LEFT_SHIFT;
    case 54: return RIGHT_SHIFT;
    case 29: return LEFT_CTRL;
    case 97: return RIGHT_CTRL;
    case 100: return ALTGR;
    case 56: return LEFT_ALT;
    default: return 0;
    }
}

/* At most two events for one of the device. */
static unsigned translate(struct input *in, struct input_device *d, struct event e,
                          struct input_event *out)
{
    const struct input_event report = {0, 0, 0, 0};
    unsigned bit = modifier(e.code);
    if (!e.type && e.code == 3) { /* SYN_DROPPED: this device's keys are unknown now. */
        d->dropped = 1;
        d->mods = d->button = 0;
        if (!(d->kinds & INPUT_POINTER))
            return 0;
        out[0] = (struct input_event){0, 3, 0, 0};
        out[1] = report;
        return 2;
    }
    if (d->dropped) {
        d->dropped = e.type || e.code;
        return 0;
    }
    if (e.type == 1 && e.code == 272) {
        unsigned before = button(in);
        d->button = e.value != 0;
        if (button(in) == before)
            return 0;
    } else if (e.type == 1 && bit) {
        d->mods = e.value ? d->mods | bit : d->mods & ~bit;
        return 0;
    } else if (e.type == 1) {
        if (e.code >= 256 || (e.value != 1 && e.value != 2))
            return 0;
        if (e.code == 58 || e.code == 69) {
            in->locks ^= e.value != 1 ? 0 : e.code == 58 ? CAPS_LOCK : NUM_LOCK;
            return 0;
        }
        unsigned mods = modifiers(in) | in->locks, code = keypad_key(e.code, &mods);
        *out = (struct input_event){1, (unsigned short)code, e.value, mods & ~NUM_LOCK};
        return code != 0;
    } else if (e.type == 3 && e.code < 2 && d->span[e.code] > 0) {
        /* The kernel sends only the axis that has changed. The pointer goes to both. */
        d->at[e.code] = e.value;
        for (unsigned short axis = 0; axis < 2; axis++) {
            int64_t last = in->size[axis]-1, span = d->span[axis];
            int64_t at = (((int64_t)d->at[axis] - d->low[axis]) * last + span/2) / span;
            out[axis] = (struct input_event){3, axis, at < 0 ? 0 : (int)(at < last ? at : last), 0};
        }
        return 2;
    } else if (!(d->kinds & INPUT_POINTER) || e.type > 2) {
        return 0;
    }
    *out = (struct input_event){e.type, e.code, e.value, 0};
    return 1;
}

/* The device is gone. Release what was held down on it. */
static unsigned forget(struct input *in, struct input_device *d, struct input_event *out)
{
    unsigned before = button(in);
    (void)close(d->fd);
    *d = (struct input_device){.fd = -1};
    if (button(in) == before)
        return 0;
    out[0] = (struct input_event){1, 272, 0, 0};
    out[1] = (struct input_event){0, 0, 0, 0};
    return 2;
}

static void fill(struct input_device *d)
{
    ssize_t n;
    do {
        n = read(d->fd, d->batch, sizeof d->batch);
    } while (n < 0 && errno == EINTR);
    d->next = d->count = 0;
    d->more = 0;
    if (n < 0 && errno == EAGAIN)
        return;
    if (n <= 0 || (size_t)n % sizeof d->batch[0]) {
        d->gone = 1;
        return;
    }
    d->count = (unsigned)((size_t)n / sizeof d->batch[0]);
    d->more = d->count == INPUT_BATCH;
}

static int before(const struct event *a, const struct event *b)
{
    return a->sec != b->sec ? a->sec < b->sec : a->usec < b->usec;
}

/* The device with the oldest event, or NULL. A key means what Shift was on every keyboard at that
 * moment, so nothing is handled before the next event of each device that has one is known. */
static struct input_device *oldest(struct input *in)
{
    struct input_device *first = NULL;
    for (unsigned i = 0; i < INPUTS; i++) {
        struct input_device *d = &in->devices[i];
        if (d->next == d->count && d->more)
            fill(d);
        if (d->next < d->count && (!first || before(&d->batch[d->next], &first->batch[first->next])))
            first = d;
    }
    return first;
}

static int waiting(const struct input *in)
{
    for (unsigned i = 0; i < INPUTS; i++)
        if (in->devices[i].next < in->devices[i].count)
            return 1;
    return 0;
}

int input_wait(const struct input *in, int ms)
{
    return waiting(in) ? 0 : ms;
}

unsigned input_read(struct input *in, const struct pollfd fds[INPUT_FDS],
                    struct input_event out[INPUT_EVENTS])
{
    unsigned count = 0;

    for (unsigned i = 0; i < INPUTS; i++)
        if (in->devices[i].fd >= 0 && fds[i+1].revents && !in->devices[i].gone)
            in->devices[i].more = 1;
    /* A device that never stops sending cannot hold up the caller: the rest waits for the next turn. */
    for (unsigned turn = 0; turn < INPUT_TURN; turn++) {
        struct input_device *d = oldest(in);
        if (!d)
            break;
        struct event *e = &d->batch[d->next++];
        count += translate(in, d, *e, out+count);
        gfx_wipe(e, sizeof *e); /* It may have been a password. */
    }
    for (unsigned i = 0; i < INPUTS; i++)
        if (in->devices[i].gone && in->devices[i].next == in->devices[i].count)
            count += forget(in, &in->devices[i], out+count);
    for (unsigned i = in->refused; i-- > 0;)
        if (fds[1+INPUTS+i].fd == in->refused_fds[i] && fds[1+INPUTS+i].revents) {
            (void)close(in->refused_fds[i]);
            in->refused_fds[i] = in->refused_fds[--in->refused];
        }
    if (fds[0].revents)
        while (receive(in))
            continue;
    return count;
}

int input_drain(struct input *in)
{
    static struct input_event unused[INPUT_EVENTS];
    int result = -1;
    for (unsigned i = 0; i < 128; i++) {
        struct pollfd fds[INPUT_FDS];
        input_fds(in, fds);
        int ready = poll(fds, INPUT_FDS, 0);
        if (ready < 0 && errno != EINTR)
            break;
        if (!ready && !waiting(in)) {
            result = 0;
            break;
        }
        if (ready >= 0)
            (void)input_read(in, fds, unused);
    }
    gfx_wipe(unused, sizeof unused);
    return result;
}
