#pragma once
#include "scene.h"

// All calls run on the presentation thread. update returns -EAGAIN while pending.
// A negative fd disables dispatch. Returning false from dispatch or submitted closes the task.
struct source {
    int fd;
    int (*update)(struct scene *scene);
    bool (*dispatch)(void);
    bool (*submitted)(unsigned frame);
    void (*close)(void);
    void (*render)(const struct scene *, uint32_t *);
    struct extent input;
};

int present(struct source source, uint64_t task);
