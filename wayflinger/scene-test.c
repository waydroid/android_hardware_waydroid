#include "scene.h"
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

static int releases;

static void released(struct image *image)
{
    assert(image->refs == 0);
    releases++;
}

static void test_transaction(void)
{
    struct scene s = {.task = 42};
    assert(scene_configure(&s, (struct extent){3, 2}));
    uint8_t rgba[] = {255, 0, 0, 255};
    struct image im = {{1, 1}, rgba, 4, sizeof(rgba), 1, released};
    struct layer layers[] = {
        {.id = 2, .parent = 1, .size = {1, 1}, .image = &im},
        {.id = 1, .size = {3, 2}},
    };
    struct transaction t = {42, 1, 1, layers, 2};
    assert(scene_commit(&s, &t) == 0);
    assert(im.refs == 2);
    assert(scene_commit(&s, &t) == -ESTALE);
    t.serial++;
    t.task++;
    assert(scene_commit(&s, &t) == -EPERM);
    t.task--;
    layers[1].parent = 2;
    assert(scene_commit(&s, &t) == -ELOOP);
    layers[1].parent = 99;
    assert(scene_commit(&s, &t) == -ENOENT);
    layers[1].parent = 0;
    layers[1].id = 2;
    layers[0].parent = 0;
    assert(scene_commit(&s, &t) == -EEXIST);
    assert(im.refs == 2 && s.serial == 1 && s.count == 2);
    uint32_t pixels[6];
    scene_render(&s, pixels);
    assert(pixels[0] == 0xff0000);

    assert(!scene_configure(&s, (struct extent){8193, 2}));
    assert(scene_configure(&s, (struct extent){3, 2}));
    assert(s.generation == 1);
    assert(scene_configure(&s, (struct extent){4, 2}));
    assert(scene_configure(&s, (struct extent){3, 2}));
    assert(scene_commit(&s, &t) == -ESTALE);
    t.generation = s.generation;
    t.count = 1;
    struct image short_buffer = {{1, 1}, rgba, 4, 3, 1, released};
    layers[0].image = &short_buffer;
    assert(scene_commit(&s, &t) == -EINVAL);
    layers[0].image = &im;
    image_unref(&im);
    assert(scene_commit(&s, &t) == 0);
    assert(!releases && im.refs == 1);
    t.count = 0;
    t.serial++;
    assert(scene_commit(&s, &t) == 0);
    assert(releases == 1);
    scene_clear(&s);
}

static void test_composition(void)
{
    struct scene s = {.task = 7};
    assert(scene_configure(&s, (struct extent){4, 2}));
    uint8_t blue[] = {0, 0, 255, 255, 0, 0, 255, 255};
    uint8_t red[] = {128, 0, 0, 128, 0, 0, 0, 0, 0, 255, 0, 255};
    struct image back = {{2, 1}, blue, 8, sizeof(blue), 1, released};
    struct image front = {{1, 2}, red, 8, sizeof(red), 1, released};
    struct layer layers[] = {
        {3, 1, 0, 0, 1, {1, 2}, false, &front, .dim = 0},
        {2, 1, -1, 0, -1, {2, 1}, false, &back, .dim = 0},
        {1, 0, 1, 0, 0, {2, 2}, false, NULL, .dim = 0},
    };
    struct transaction t = {7, 1, 1, layers, 3};
    uint32_t out[8];
    assert(scene_commit(&s, &t) == 0);
    scene_render(&s, out);
    assert(!memcmp(out, (uint32_t[]){0, 0x80007f, 0, 0, 0, 0x00ff00, 0, 0}, sizeof(out)));
    for (int w = 1; w <= 15; ++w) {
        for (int h = 1; h <= 15; ++h) {
            uint32_t scaled[225];
            scene_render_fit(&s, scaled, (struct extent){w,h});
            for (int i = 0; i < w*h; ++i) {
                int x = i % w, y = i / w;
                bool inside = scene_point(s.size, (struct extent){w,h}, &x, &y);
                if (!inside || x != 1)
                    assert(scaled[i] == 0);
                else
                    assert(scaled[i] != 0);
            }
        }
    }
    uint32_t smooth[32];
    scene_render_fit(&s, smooth, (struct extent){8,4});
    assert(smooth[2] == 0x80007f);
    assert(smooth[10] == 0x60405f);
    assert(smooth[18] == 0x20bf00);
    assert(smooth[26] == 0x00ff00);
    struct layer dimmed[4];
    memcpy(dimmed, layers, sizeof(layers));
    dimmed[3] = (struct layer){.id = 4, .z = 2, .size = {1, 1}, .dim = 153};
    t.serial++;
    assert(scene_commit(&s, &(struct transaction){7, 1, t.serial, dimmed, 4}) == 0);
    scene_render(&s, out);
    assert(out[1] == 0x330032 && out[5] == 0x006600);
    layers[0].z = -2;
    t.serial++;
    assert(scene_commit(&s, &t) == 0);
    scene_render(&s, out);
    assert(out[1] == 0x0000ff);
    layers[2].cropped = true;
    layers[2].top = 1;
    layers[2].right = 1;
    layers[2].bottom = 2;
    layers[2].transparency = 127;
    t.serial++;
    assert(scene_commit(&s, &t) == 0);
    scene_render(&s, out);
    assert(out[1] == 0 && out[5] == 0x008000);
    layers[2].cropped = false;
    layers[2].transparency = 0;
    layers[2].hidden = true;
    t.serial++;
    assert(scene_commit(&s, &t) == 0);
    scene_render(&s, out);
    assert(!memcmp(out, (uint32_t[8]){0}, sizeof(out)));
    layers[2].hidden = false;
    layers[0].x = INT_MAX;
    layers[1].x = INT_MIN;
    t.serial++;
    assert(scene_commit(&s, &t) == 0);
    scene_render(&s, out);
    assert(!memcmp(out, (uint32_t[8]){0}, sizeof(out)));
    scene_clear(&s);
    image_unref(&back);
    image_unref(&front);
    assert(releases == 3);
}

int main(void)
{
    struct extent pixels;
    assert(scene_buffer_size((struct extent){366,792}, 315, &pixels));
    assert(pixels.width == 961 && pixels.height == 2079);
    assert(scene_buffer_size((struct extent){365,777}, 180, &pixels));
    assert(pixels.width == 548 && pixels.height == 1166);
    assert(!scene_buffer_size((struct extent){8192,8192}, 240, &pixels));
    assert(!scene_buffer_size((struct extent){366,792}, 0, &pixels));
    test_transaction();
    test_composition();
    int x = 2, y = 0;
    assert(!scene_point((struct extent){1,2}, (struct extent){4,2}, &x, &y));
    x = 1; y = 1;
    assert(scene_point((struct extent){1,2}, (struct extent){4,2}, &x, &y));
    assert(x == 0 && y == 1);
    puts("scene tests passed");
}
