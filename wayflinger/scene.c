#include "scene.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

static bool valid(struct extent size)
{
    return size.width > 0 && size.width <= 8192 && size.height > 0 && size.height <= 8192;
}

bool scene_buffer_size(struct extent logical, uint32_t scale, struct extent *pixels)
{
    if (!valid(logical) || !scale || scale > 960)
        return false;
    struct extent size = {(logical.width * scale + 60) / 120, (logical.height * scale + 60) / 120};
    if (!valid(size))
        return false;
    *pixels = size;
    return true;
}

void image_unref(struct image *image)
{
    if (image && --image->refs == 0)
        image->destroy(image);
}

void scene_clear(struct scene *s)
{
    for (size_t i = 0; i < s->count; i++)
        image_unref(s->layers[i].image);
    free(s->layers);
    s->layers = NULL;
    s->count = 0;
}

bool scene_configure(struct scene *s, struct extent size)
{
    if (!valid(size))
        return false;
    if (!s->generation || size.width != s->size.width || size.height != s->size.height) {
        s->size = size;
        s->generation++;
    }
    return true;
}

static int order(const void *a, const void *b)
{
    const struct layer *left = a, *right = b;
    if (left->z != right->z)
        return left->z < right->z ? -1 : 1;
    return (left->id > right->id) - (left->id < right->id);
}

static bool valid_layer(const struct layer *l)
{
    if (!l->id || !valid(l->size))
        return false;
    const struct image *im = l->image;
    if (!im)
        return true;
    size_t row = (size_t)l->size.width * 4;
    return im->refs && im->destroy && im->pixels && im->size.width == l->size.width &&
           im->size.height == l->size.height && im->stride >= row && im->length >= row &&
           (size_t)(l->size.height - 1) <= (im->length - row) / im->stride;
}

enum { MAX_LAYERS = 256 };

static int validate_tree(const struct layer *layers, size_t count)
{
    size_t parents[MAX_LAYERS];
    for (size_t i = 0; i < count; i++) {
        const struct layer *l = &layers[i];
        if (!valid_layer(l))
            return -EINVAL;
        parents[i] = count;
        for (size_t j = 0; j < count; j++) {
            if (j < i && layers[j].id == l->id)
                return -EEXIST;
            if (l->parent && layers[j].id == l->parent)
                parents[i] = j;
        }
        if (l->parent && parents[i] == count)
            return -ENOENT;
    }
    for (size_t i = 0; i < count; i++) {
        size_t parent = parents[i];
        for (size_t depth = 0; parent != count; depth++) {
            if (depth >= count || parent == i)
                return -ELOOP;
            parent = parents[parent];
        }
    }
    return 0;
}

int scene_commit(struct scene *s, const struct transaction *t)
{
    if (!s->task || t->task != s->task)
        return -EPERM;
    if (!s->generation || t->generation != s->generation || t->serial <= s->serial)
        return -ESTALE;
    if (t->count > MAX_LAYERS)
        return -E2BIG;
    if (t->count && !t->layers)
        return -EINVAL;
    int status = validate_tree(t->layers, t->count);
    if (status)
        return status;

    struct layer *next = NULL;
    if (t->count) {
        next = malloc(t->count * sizeof(*next));
        if (!next)
            return -ENOMEM;
        memcpy(next, t->layers, t->count * sizeof(*next));
        qsort(next, t->count, sizeof(*next), order);
        for (size_t i = 0; i < t->count; i++)
            if (next[i].image)
                next[i].image->refs++;
    }
    struct scene old = *s;
    s->layers = next;
    s->count = t->count;
    s->serial = t->serial;
    scene_clear(&old);
    return 0;
}

struct rect {
    int left, top, right, bottom;
};

static int bound(int64_t value, int lo, int hi)
{
    return value < lo ? lo : value > hi ? hi : (int)value;
}

struct target {
    uint32_t *pixels;
    struct extent size, fit;
    int left, top;
    int columns[8192];
};

// The first destination sample whose source coordinate reaches edge.
static int edge_at(int edge, int src, int dst)
{
    return (edge * dst + src - 1) / src;
}

// Map destination pixel centers to 8.8 fixed-point source coordinates.
static int sample_at(int i, int src, int dst)
{
    return (int)(((2LL * i + 1) * src * 128) / dst) - 128;
}

static void paint(const struct scene *s, const struct layer *l, int64_t x, int64_t y,
                  struct rect clip, unsigned opacity, const struct target *target)
{
    uint32_t *out = target->pixels;
    opacity = opacity * (255 - l->transparency) / 255;
    if (l->hidden || !opacity)
        return;
    if (l->dim && !l->parent) {
        unsigned scale = 255 - l->dim;
        for (int i = 0; i < target->size.width * target->size.height; i++) {
            uint32_t p = out[i];
            unsigned r = ((p >> 16) & 255) * scale / 255;
            unsigned g = ((p >> 8) & 255) * scale / 255;
            unsigned b = (p & 255) * scale / 255;
            out[i] = (r << 16) | (g << 8) | b;
        }
    }
    x += l->x;
    y += l->y;
    clip.left = bound(x, clip.left, clip.right);
    clip.top = bound(y, clip.top, clip.bottom);
    clip.right = bound(x + l->size.width, clip.left, clip.right);
    clip.bottom = bound(y + l->size.height, clip.top, clip.bottom);
    if (l->cropped) {
        clip.left = bound(x + l->left, clip.left, clip.right);
        clip.top = bound(y + l->top, clip.top, clip.bottom);
        clip.right = bound(x + l->right, clip.left, clip.right);
        clip.bottom = bound(y + l->bottom, clip.top, clip.bottom);
    }
    if (clip.left == clip.right || clip.top == clip.bottom)
        return;

    for (size_t i = 0; i < s->count && s->layers[i].z < 0; i++)
        if (s->layers[i].parent == l->id)
            paint(s, &s->layers[i], x, y, clip, opacity, target);

    const struct image *im = l->image;
    if (im) {
        struct extent fit = target->fit;
        int top = edge_at(clip.top, s->size.height, fit.height);
        int bottom = edge_at(clip.bottom, s->size.height, fit.height);
        int left = edge_at(clip.left, s->size.width, fit.width);
        int right = edge_at(clip.right, s->size.width, fit.width);
        for (int row = top; row < bottom; row++) {
            int v = bound(sample_at(row, s->size.height, fit.height),
                          clip.top * 256, (clip.bottom - 1) * 256);
            const uint8_t *line = im->pixels + (v / 256 - y) * im->stride;
            unsigned fy = v & 255;
            const uint8_t *next = fy ? line + im->stride : line;
            uint32_t *dst = out + (row + target->top) * target->size.width + target->left + left;
            for (int col = left; col < right; col++, dst++) {
                int u = bound(target->columns[col], clip.left * 256, (clip.right - 1) * 256);
                unsigned fx = u & 255;
                size_t offset = (u / 256 - x) * 4;
                const uint8_t *p = line + offset;
                uint8_t filtered[4];
                if (fx || fy) {
                    const uint8_t *q = next + offset;
                    int dx = fx ? 4 : 0;
                    for (int c = 0; c < 4; ++c) {
                        unsigned a = p[c] * (256 - fx) + p[dx+c] * fx;
                        unsigned b = q[c] * (256 - fx) + q[dx+c] * fx;
                        filtered[c] = (a * (256 - fy) + b * fy + 32768) >> 16;
                    }
                    p = filtered;
                }
                unsigned inv = 255 - p[3] * opacity / 255;
                unsigned r = p[0] * opacity / 255, g = p[1] * opacity / 255, b = p[2] * opacity / 255;
                if (inv) {
                    r += ((*dst >> 16) & 255) * inv / 255;
                    g += ((*dst >> 8) & 255) * inv / 255;
                    b += (*dst & 255) * inv / 255;
                }
                *dst = (r << 16) | (g << 8) | b;
            }
        }
    }
    for (size_t i = 0; i < s->count; i++)
        if (s->layers[i].z >= 0 && s->layers[i].parent == l->id)
            paint(s, &s->layers[i], x, y, clip, opacity, target);
}

static struct extent fitted(struct extent from, struct extent to)
{
    int w = to.width, h = to.height;
    if (w * from.height > h * from.width)
        w = h * from.width / from.height;
    else
        h = w * from.height / from.width;
    if (!w)
        w = 1;
    if (!h)
        h = 1;
    return (struct extent){w, h};
}

bool scene_point(struct extent from, struct extent to, int *x, int *y)
{
    if (!valid(from) || !valid(to))
        return false;
    struct extent fit = fitted(from, to);
    int u = *x - (to.width - fit.width) / 2;
    int v = *y - (to.height - fit.height) / 2;
    if (u < 0 || v < 0 || u >= fit.width || v >= fit.height)
        return false;
    *x = u * from.width / fit.width;
    *y = v * from.height / fit.height;
    return true;
}

void scene_render_fit(const struct scene *s, uint32_t *out, struct extent size)
{
    if (!valid(s->size) || !valid(size))
        return;
    struct target target;
    target.pixels = out;
    target.size = size;
    target.fit = fitted(s->size, size);
    target.left = (size.width - target.fit.width) / 2;
    target.top = (size.height - target.fit.height) / 2;
    for (int i = 0; i < target.fit.width; ++i)
        target.columns[i] = sample_at(i, s->size.width, target.fit.width);
    struct rect clip = {0, 0, s->size.width, s->size.height};
    memset(out, 0, size.width * size.height * sizeof(*out));
    for (size_t i = 0; i < s->count; i++)
        if (!s->layers[i].parent)
            paint(s, &s->layers[i], 0, 0, clip, 255, &target);
}

void scene_render(const struct scene *s, uint32_t *out)
{
    scene_render_fit(s, out, s->size);
}
