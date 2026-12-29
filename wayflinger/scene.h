#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct extent {
    int width, height;
};

// Premultiplied RGBA. The scene takes a reference only on successful commit.
struct image {
    struct extent size;
    const uint8_t *pixels;
    size_t stride, length;
    unsigned refs;
    void (*destroy)(struct image *);
};

void image_unref(struct image *image);

struct layer {
    uint64_t id, parent;
    int x, y, z;
    struct extent size;
    bool hidden;
    struct image *image;
    uint8_t dim, transparency;
    bool cropped;
    int left, top, right, bottom;
};

struct transaction {
    uint64_t task, generation, serial;
    const struct layer *layers;
    size_t count;
};

struct scene {
    uint64_t task, generation, serial;
    struct extent size;
    struct layer *layers;
    size_t count;
};

bool scene_buffer_size(struct extent logical, uint32_t scale, struct extent *pixels);
bool scene_configure(struct scene *scene, struct extent size);
int scene_commit(struct scene *scene, const struct transaction *transaction);
void scene_render(const struct scene *scene, uint32_t *xrgb);
bool scene_point(struct extent from, struct extent to, int *x, int *y);
void scene_render_fit(const struct scene *scene, uint32_t *out, struct extent size);
void scene_clear(struct scene *scene);
