#ifndef SLOPGFX_INPUT_H
#define SLOPGFX_INPUT_H

#include <poll.h>

#include "greeter.h"

/* All keyboards and mice of the session. The supervisor, which is root, opens and grabs
 * them and passes each one to the renderer, which has no right to open a device. */
enum { INPUTS = 16, INPUT_FDS = INPUTS+1, INPUT_BATCH = 32, INPUT_EVENTS = 2*INPUTS*INPUT_BATCH };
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
};
struct input {
    int channel;
    unsigned scans, refused;
    struct input_device devices[INPUTS];
};
/* A key press or repeat (type 1, code below 256) with the modifiers of all keyboards, or
 * an event for desktop_mouse. */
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
int input_add(struct input *in, int fd, unsigned kinds);
unsigned input_kinds(const struct input *in);
void input_fds(const struct input *in, struct pollfd fds[INPUT_FDS]);
/* After poll: new devices, lost devices and events. Returns the number of events. */
unsigned input_read(struct input *in, const struct pollfd fds[INPUT_FDS],
                    struct input_event out[INPUT_EVENTS]);
/* Forget what was typed until now. -1 if a device does not stop sending. */
int input_drain(struct input *in);

#endif
