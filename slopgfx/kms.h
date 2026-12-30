#ifndef SLOPGFX_KMS_H
#define SLOPGFX_KMS_H

#include "scene.h"

struct kms {
    int fd;
    uint32_t crtc, original, fb[2];
    struct plane buffers[2];
    uint64_t serial;
    int pending, next;
    int64_t deadline;
};

/* Find the name of the DRM card ("card1") in a sysfs directory. */
int kms_card(const char *directory, char *out, size_t size);
/* Open the card of framebuffer number `fb`. */
int kms_open(struct kms *k, unsigned fb, int width, int height);
int kms_submit(struct kms *k);
int kms_complete(struct kms *k);
int kms_wait(struct kms *k);
int kms_close(struct kms *k);

#endif
