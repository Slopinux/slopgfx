#ifndef SLOPGFX_INPUT_H
#define SLOPGFX_INPUT_H

#include <poll.h>

#include "greeter.h"

/* All keyboards, mice and tablets of the session. The supervisor, which is root, opens and grabs
 * them and passes each one to the renderer, which has no right to open a device. */
enum {
    INPUTS = 16, REFUSED = 16, INPUT_FDS = 1+INPUTS+REFUSED, INPUT_BATCH = 32,
    INPUT_TURN = INPUTS*INPUT_BATCH, /* the most events that one input_read handles */
    INPUT_EVENTS = 2*(INPUT_TURN+INPUTS)
};
enum { INPUT_KEYS = 1, INPUT_POINTER = 2 };

/* Supervisor. A socket on which the kernel says that a device appeared, or -1. */
int input_watch(void);
int input_appeared(int watch);
/* Pass each device that nobody has grabbed yet, then one packet without a device. */
void input_scan(int channel, unsigned kinds);

/* Renderer. */
struct input_device {
    int fd;
    unsigned kinds, mods, button, dropped;
    int low[2], span[2], at[2]; /* the axes of a tablet; the span of a mouse is 0 */
    /* What was read and not handled yet, from `next` on. It can stay until the next input_read. */
    struct event batch[INPUT_BATCH];
    unsigned next, count;
    int more, gone; /* there can be more to read; the device is no longer there */
};
struct input {
    int channel;
    unsigned scans, size[2]; /* of the screen */
    unsigned refused; /* devices above INPUTS: open and so grabbed, but unused */
    int refused_fds[REFUSED];
    unsigned locks; /* CAPS_LOCK and NUM_LOCK */
    struct input_device devices[INPUTS];
};
/* A key press or repeat (type 1, code below 256) with the modifiers of all keyboards and
 * Caps Lock, the number pad already as main keys; or
 * an event for desktop_mouse, where a position (type 3) is in pixels. */
struct input_event {
    unsigned short type, code;
    int value;
    unsigned mods;
};

void input_init(struct input *in, int channel);
/* Take what is there now, wait until all of `kinds` are present for up to `ms` more. */
int input_open(struct input *in, unsigned kinds, int parent, int ms);
/* Ask the supervisor for devices that nobody has. */
int input_rescan(struct input *in);
/* `range` is the lowest, highest and present position on each axis of a tablet, or NULL. */
int input_add(struct input *in, int fd, unsigned kinds, int range[2][3]);
unsigned input_kinds(const struct input *in);
void input_fds(const struct input *in, struct pollfd fds[INPUT_FDS]);
/* The time for that poll: `ms`, or 0 while there are events that poll does not know of. */
int input_wait(const struct input *in, int ms);
/* After poll: new devices, lost devices and events, in the order in which they happened on all
 * devices. Returns the number of events. */
unsigned input_read(struct input *in, const struct pollfd fds[INPUT_FDS],
                    struct input_event out[INPUT_EVENTS]);
/* Forget what was typed until now. -1 if a device does not stop sending. */
int input_drain(struct input *in);

#endif
