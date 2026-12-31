#ifndef SLOPGFX_DESKTOP_H
#define SLOPGFX_DESKTOP_H

#include "scene.h"
#include "app.h"
#include "kms.h"
#include "input.h"

struct history {
    struct region dirty[16];
    unsigned count;
    int valid, x, y;
};

enum { WINDOWS = 6, BAR = 36 };
enum placement { PAIR, CENTRE, CASCADE };
enum { MENU_EXIT = APP_COUNT+1, DISCARD };
enum { ASK_STAY = 1, ASK_DISCARD, NOTICE };

struct desktop {
    uint16_t clipboard[TEXT_LIMIT+1];
    struct scene scene;
    struct plane display;
    struct history history[2];
    struct kms *kms;
    int x, y, old_x, old_y, dx, dy;
    int grab, offset_x, offset_y, button, dropped;
    unsigned pressed, local_x, local_y, close_id;
    unsigned resize_id, resize_w, resize_h;
    unsigned toggle_id;
    struct region restore[WINDOWS];
    const char *titles[WINDOWS];
    struct window hidden[WINDOWS];
    unsigned grant, menu, action, locks;
    unsigned asking; /* the selected answer, or 0 */
    char told[40], why[72]; /* the two lines of the notice */
    int invoke;
    uint32_t *storage;
};

int desktop_init(struct desktop *d, struct plane display, const struct session *session);
int desktop_open(struct desktop *d, unsigned id, const struct application *app, enum placement where);
struct window *desktop_window(struct desktop *d, unsigned id);
void desktop_minimise(struct desktop *d);
void desktop_task(struct desktop *d, unsigned id);
void panel_draw(struct desktop *d);
/* Ask before unsaved text is lost. The answer to leave is the action DISCARD. */
void panel_ask(struct desktop *d);
/* Show a notice until somebody closes it. */
void panel_tell(struct desktop *d, const char *what, const char *why);
int panel_click(struct desktop *d);
int panel_key(struct desktop *d, unsigned code);
void desktop_compose(struct desktop *d);
void desktop_destroy(struct desktop *d);
int desktop_commit(struct desktop *d, unsigned id, const uint32_t *pixels,
                   int width, int height);
void desktop_disconnect(struct desktop *d, unsigned id);
void desktop_cycle(struct desktop *d);
void desktop_toggle(struct desktop *d);
unsigned desktop_focus(const struct desktop *d);
/* Feed one mouse event. Changes take effect at SYN_REPORT. */
void desktop_mouse(struct desktop *d, unsigned type, unsigned code, int value);
void desktop_present(struct desktop *d);
size_t desktop_copy(struct desktop *d, unsigned regions);
size_t desktop_scanout(struct desktop *d, unsigned regions, int index, struct plane dst);
int bench_cancelled(int parent, struct input *in, int ms);
void *desktop_bench_layers(struct desktop *d);
int desktop_bench(struct desktop *d, struct peer peers[2], int parent, struct input *in);
void desktop_grant(struct desktop *d, unsigned target, int invoke);
int desktop_session(const struct session *session);
/* End the graphics mode of a console. -1 if that fails. */
int text_mode(int tty);

#endif
