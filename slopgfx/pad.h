#ifndef SLOPGFX_PAD_H
#define SLOPGFX_PAD_H

#include "fields.h"

enum { PAD_LINES = 128 };
struct pad {
    uint16_t lines[PAD_LINES][TEXT_LIMIT+1];
    uint16_t saved[PAD_LINES][TEXT_LIMIT+1];
    unsigned saved_count;
    unsigned row, count, top, left, dirty;
    char status[64];
    enum { PAD_QUIET, PAD_WENT_ON, PAD_FULL } notice; /* stays, unlike the status */
};

void pad_event(struct pad *p, struct fields *f, struct message m);
void pad_save(struct pad *p, const char *dir);
int pad_unsaved(void);
int pad_frame(struct gfx_surface *s, struct message m, unsigned *state);

#endif
