// GLES runs only on the rendering and capture threads.
#include "compose.h"
#include <android/log.h>
#define EGL_EGLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <algorithm>
#include <cmath>
#include <map>

using android::GraphicBuffer;
using android::sp;

namespace {

constexpr char vertex[] = R"(
attribute vec4 point;
varying highp vec2 uv;
void main() {
    gl_Position = vec4(point.xy, 0.0, 1.0);
    uv = point.zw;
}
)";

constexpr char fragment[] = R"(
#ifndef UPLOAD_RGBA
#extension GL_OES_EGL_image_external : require
#endif
precision highp float;
varying vec2 uv;
#ifdef UPLOAD_RGBA
uniform sampler2D source;
#else
uniform samplerExternalOES source;
#endif
uniform bool textured, opaque;
uniform vec3 color;
uniform float opacity;
)";

// Discards what the ancestors' rotated or rounded crops cut off.
constexpr char masking[] = R"(
uniform int masks;
uniform vec4 rowX[4], rowY[4], radiiX[4], radiiY[4];
void applyMasks() {
    for (int i = 0; i < 4; ++i) {
        if (i >= masks) break;
        vec3 p = vec3(gl_FragCoord.xy, 1.0);
        vec2 local = vec2(dot(rowX[i].xyz, p), dot(rowY[i].xyz, p));
        vec2 size = vec2(rowX[i].w, rowY[i].w);
        if (any(lessThan(local, vec2(0.0))) || any(greaterThanEqual(local, size))) discard;
        int corner = (local.y < size.y * .5 ? 0 : 2) + (local.x < size.x * .5 ? 0 : 1);
        vec2 radius = min(vec2(radiiX[i][corner], radiiY[i][corner]), size * .5);
        vec2 d = radius - min(local, size - local);
        if (d.x > 0.0 && d.y > 0.0 && dot(d / radius, d / radius) > 1.0) discard;
    }
}
)";

constexpr char convert[] = R"(
#ifdef CONVERT
uniform int transfer;
uniform float gammaIn, maxNits;
uniform mat3 gamut;

vec3 decode(vec3 c) {
    if (transfer == 2) return c;
    c = max(c, 0.0);
    if (transfer == 1)
        return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(0.04045, c));
    if (transfer == 5) return pow(c, vec3(gammaIn));
    if (transfer == 3) {
        vec3 p = pow(c, vec3(1.0 / 78.84375));
        return 10000.0 * pow(max(p - 0.8359375, 0.0) / (18.8515625 - 18.6875 * p),
                             vec3(1.0 / 0.1593017578125));
    }
    return mix(c * c / 3.0, (exp((c - 0.55991073) / 0.17883277) + 0.28466892) / 12.0,
               step(0.5, c));
}

float toneMap(float nits) {
    const float peak = 203.0, x1 = 152.25;
    if (maxNits <= peak) return nits;
    float x2 = x1 + (maxNits - x1) / 2.0, y2 = x1 + (peak - x1) * 0.75;
    float h12 = x2 - x1, h23 = maxNits - x2;
    float m1 = (y2 - x1) / h12, m3 = (peak - y2) / h23, m2 = (m1 + m3) / 2.0;
    if (nits < x1) return nits;
    if (nits >= maxNits) return peak;
    bool low = nits < x2;
    float h = low ? h12 : h23, t = (nits - (low ? x1 : x2)) / h, s = 1.0 - t;
    float a = low ? x1 : y2, b = low ? y2 : peak, ma = low ? m1 : m2, mb = low ? m2 : m3;
    return (a * (1.0 + 2.0 * t) + h * ma * t) * s * s + (b * (3.0 - 2.0 * t) + h * mb * (t - 1.0)) * t * t;
}

vec3 toSrgb(vec3 c) {
    c = decode(c);
    if (maxNits > 0.0) {
        const vec3 luma = vec3(0.2627, 0.6780, 0.0593);
        if (transfer == 4) c *= 1000.0 * pow(max(dot(c, luma), 1e-6), 0.2);
        float nits = dot(c, luma);
        if (nits > 0.0) c *= toneMap(nits) / nits / 203.0;
    }
    c = clamp(gamut * c, 0.0, 1.0);
    return mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, step(0.0031308, c));
}
#endif
)";

// Stretch is the overscroll curve of SkiaRenderEngine. Both warps move the
// sampling point in layer space.
constexpr char warp[] = R"(
#ifdef WARP
uniform vec3 toLocalX, toLocalY, toUvX, toUvY;
uniform vec4 edge;
uniform bool extended, stretched;
uniform vec2 overscroll, area, scroll;

float stretchAxis(float at, float amount) {
    float distance = 1.0 / (1.0 + abs(amount));
    if (amount > 0.0) {
        if (at > 1.0) return at + distance - 1.0;
        float offset = 1.0 - at;
        return distance - offset / (1.0 + amount * mix(1.0, offset, 0.7));
    }
    if (amount < 0.0) {
        if (at < 0.0) return at + 1.0 - distance;
        return 1.0 - (distance - at / (1.0 - amount * mix(1.0, at, 0.7)));
    }
    return at;
}

vec2 warped(vec2 p) {
    vec2 at = vec2(dot(toLocalX, vec3(p, 1.0)), dot(toLocalY, vec3(p, 1.0)));
    if (extended) at = clamp(at, edge.xy, edge.zw);
    if (stretched) {
        vec2 unit = at / area + scroll;
        at = (vec2(stretchAxis(unit.x, overscroll.x), stretchAxis(unit.y, overscroll.y)) - scroll) * area;
    }
    return vec2(dot(toUvX, vec3(at, 1.0)), dot(toUvY, vec3(at, 1.0)));
}
#endif
)";

constexpr char content[] = R"(
#ifdef TINT
uniform mat4 tint;
#endif
void main() {
    applyMasks();
    vec4 pixel = vec4(color, 1.0);
#ifdef WARP
    vec2 uv = warped(gl_FragCoord.xy);
#endif
    if (textured) {
        if (any(lessThan(uv, vec2(0.0))) || any(greaterThanEqual(uv, vec2(1.0)))) discard;
        pixel = texture2D(source, uv);
        if (opaque) pixel.a = 1.0;
#if defined(CONVERT) || defined(TINT)
        if (pixel.a > 0.0) {
            vec3 straight = pixel.rgb / pixel.a;
#ifdef CONVERT
            straight = toSrgb(straight);
#endif
#ifdef TINT
            straight = clamp((tint * vec4(straight, 1.0)).rgb, 0.0, 1.0);
#endif
            pixel.rgb = straight * pixel.a;
        }
#endif
    }
    gl_FragColor = pixel * opacity;
}
)";

// Shadows, blurred backdrops and borders share the signed distance to a
// rounded rectangle in layer space.
constexpr char decoration[] = R"(
precision highp float;
varying vec2 uv;
uniform sampler2D source;
uniform vec3 toLocalX, toLocalY;
uniform vec4 shape, radii, hole, color;
uniform int kind;
uniform float sigma, stroke, zoom, opacity;
uniform bool hollow;

float outline(vec2 p, vec4 box, float grow) {
    vec2 middle = (box.xy + box.zw) * 0.5, half_ = (box.zw - box.xy) * 0.5 + grow;
    vec2 at = p - middle;
    float radius = at.y < 0.0 ? (at.x < 0.0 ? radii.x : radii.y) : (at.x < 0.0 ? radii.z : radii.w);
    radius = min(radius > 0.0 ? radius + grow : 0.0, min(half_.x, half_.y));
    vec2 q = abs(at) - half_ + radius;
    return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - radius;
}
float erf(float x) {
    float a = abs(x);
    float d = 1.0 + (0.278393 + (0.230389 + 0.078108 * a * a) * a) * a;
    d *= d;
    return sign(x) * (1.0 - 1.0 / (d * d));
}
float inside(float distance) { return clamp(0.5 - distance, 0.0, 1.0); }

void main() {
    applyMasks();
    vec2 p = vec2(dot(toLocalX, vec3(gl_FragCoord.xy, 1.0)), dot(toLocalY, vec3(gl_FragCoord.xy, 1.0)));
    float cover;
    if (kind == 0) {
        float d = outline(p, shape, 0.0);
        cover = sigma > 0.0 ? 0.5 - 0.5 * erf(d / (1.41421356 * sigma)) : inside(d);
        if (hollow) cover *= 1.0 - inside(outline(p, hole, 0.0));
    } else if (kind == 2) {
        cover = inside(outline(p, shape, stroke)) * (1.0 - inside(outline(p, shape, 0.0)));
    } else {
        cover = inside(outline(p, shape, 0.0));
    }
    cover *= color.a * opacity;
    vec3 rgb = kind == 1 ? texture2D(source, (uv - 0.5) / zoom + 0.5).rgb : color.rgb;
    gl_FragColor = vec4(rgb * cover, cover);
}
)";

constexpr char gaussian[] = R"(
precision highp float;
varying vec2 uv;
uniform sampler2D source;
uniform vec2 step_;
uniform float sigma;
void main() {
    vec4 sum = texture2D(source, uv);
    float total = 1.0;
    for (int i = 1; i <= 12; ++i) {
        float x = float(i);
        if (sigma <= 0.0 || x > 3.0 * sigma) break;
        float weight = exp(-x * x / (2.0 * sigma * sigma));
        sum += (texture2D(source, uv + step_ * x) + texture2D(source, uv - step_ * x)) * weight;
        total += 2.0 * weight;
    }
    gl_FragColor = sum / total;
}
)";

constexpr char colorTransform[] = R"(
precision highp float;
varying vec2 uv;
uniform sampler2D source;
uniform mat4 matrix;
void main() {
    gl_FragColor = matrix * vec4(texture2D(source, uv).rgb, 1.0);
}
)";

GLuint compile(GLenum type, const char* text) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &text, nullptr);
    glCompileShader(shader);
    GLint ok;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (ok) return shader;
    char log[512] = {};
    glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
    __android_log_print(ANDROID_LOG_WARN, "Wayflinger", "GLES shader: %s", log);
    glDeleteShader(shader);
    return 0;
}

GLuint makeProgram(const char* body) {
    GLuint vs = compile(GL_VERTEX_SHADER, vertex);
    GLuint fs = compile(GL_FRAGMENT_SHADER, body);
    GLuint program = 0;
    if (vs && fs) {
        program = glCreateProgram();
        glAttachShader(program, vs);
        glAttachShader(program, fs);
        glBindAttribLocation(program, 0, "point");
        glLinkProgram(program);
        GLint ok;
        glGetProgramiv(program, GL_LINK_STATUS, &ok);
        if (!ok) {
            glDeleteProgram(program);
            program = 0;
        }
    }
    if (vs) glDeleteShader(vs);
    if (fs) glDeleteShader(fs);
    return program;
}

struct Texture {
    GLuint name = 0;

    void create(GLenum target, GLint sampling = GL_NEAREST) {
        glGenTextures(1, &name);
        glBindTexture(target, name);
        glTexParameteri(target, GL_TEXTURE_MIN_FILTER, sampling);
        glTexParameteri(target, GL_TEXTURE_MAG_FILTER, sampling);
        glTexParameteri(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }

    void allocate(extent size, const void* data = nullptr, GLint sampling = GL_NEAREST) {
        create(GL_TEXTURE_2D, sampling);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, size.width, size.height, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, data);
    }

    bool bind(EGLDisplay display, GraphicBuffer& buffer, GLenum target) {
        auto native = reinterpret_cast<EGLClientBuffer>(buffer.getNativeBuffer());
        auto image = eglCreateImageKHR(display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID,
                                       native, nullptr);
        if (!image) return false;
        create(target);
        glEGLImageTargetTexture2DOES(target, image);
        eglDestroyImageKHR(display, image);
        return glGetError() == GL_NO_ERROR;
    }

    ~Texture() { glDeleteTextures(1, &name); }
};

struct Target {
    Texture texture;
    GLuint fbo = 0;

    bool bind(EGLDisplay display, GraphicBuffer& buffer) {
        return texture.bind(display, buffer, GL_TEXTURE_2D) && attach();
    }
    bool attach() {
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture.name, 0);
        return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    }
    ~Target() { glDeleteFramebuffers(1, &fbo); }
};

class Offscreen {
    EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLContext context = EGL_NO_CONTEXT;
    EGLSurface surface = EGL_NO_SURFACE;
    bool ready = false;
    GLuint filter = 0, effects = 0, blur = 0;
    std::map<std::string, GLuint> programs;
    static constexpr float quad[] = {-1,-1,0,0, 1,-1,1,0, -1,1,0,1, 1,1,1,1};

    static void drawQuad() {
        glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, quad);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }

    static void setRows(GLuint program, const char* x, const char* y, const android::ui::Transform& t,
                        float sx = 1, float sy = 1) {
        glUniform3f(glGetUniformLocation(program, x), t[0].x * sx, t[1].x * sx, t.tx() * sx);
        glUniform3f(glGetUniformLocation(program, y), t[0].y * sy, t[1].y * sy, t.ty() * sy);
    }

    static void setMasks(GLuint program, const std::vector<Clip>& clips) {
        glUniform1i(glGetUniformLocation(program, "masks"), clips.size());
        for (size_t i = 0; i < clips.size(); i++) {
            const auto& [b, t, r] = clips[i];
            auto set = [&](const char* name, float x, float y, float z, float w) {
                auto item = std::string(name) + "[" + std::to_string(i) + "]";
                glUniform4f(glGetUniformLocation(program, item.c_str()), x, y, z, w);
            };
            set("rowX", t[0].x, t[1].x, t.tx() - b.left, b.getWidth());
            set("rowY", t[0].y, t[1].y, t.ty() - b.top, b.getHeight());
            set("radiiX", r.topLeft.x, r.topRight.x, r.bottomLeft.x, r.bottomRight.x);
            set("radiiY", r.topLeft.y, r.topRight.y, r.bottomLeft.y, r.bottomRight.y);
        }
    }

    // Halve the backdrop until a short kernel covers the radius.
    bool blurBackdrop(extent size, float sigma, GLuint output, Texture& result) {
        if (!blur) blur = makeProgram(gaussian);
        if (!blur) return false;
        glDisable(GL_BLEND);
        glUseProgram(blur);
        auto run = [&](Texture& from, extent area, Texture& to, float dx, float dy, float s) {
            Target target;
            target.texture.allocate(area, nullptr, GL_LINEAR);
            if (!target.attach()) return false;
            glViewport(0, 0, area.width, area.height);
            glBindTexture(GL_TEXTURE_2D, from.name);
            glUniform2f(glGetUniformLocation(blur, "step_"), dx / area.width, dy / area.height);
            glUniform1f(glGetUniformLocation(blur, "sigma"), s);
            drawQuad();
            std::swap(target.texture.name, to.name);
            return glGetError() == GL_NO_ERROR;
        };
        result.create(GL_TEXTURE_2D, GL_LINEAR);
        glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 0, 0, size.width, size.height, 0);
        extent area = size;
        bool ok = true;
        while (ok && (sigma > 4 || area.width == size.width) && area.width > 8 && area.height > 8) {
            area = {(area.width + 1) / 2, (area.height + 1) / 2};
            sigma /= 2;
            ok = run(result, area, result, 0, 0, 0);
        }
        ok = ok && run(result, area, result, 1, 0, sigma) && run(result, area, result, 0, 1, sigma);
        glBindFramebuffer(GL_FRAMEBUFFER, output);
        glViewport(0, 0, size.width, size.height);
        glEnable(GL_BLEND);
        return ok;
    }

    bool drawEffect(const Plane& plane, extent size, GLuint output) {
        const auto& e = *plane.effect;
        Texture backdrop;
        if (e.kind == Effect::Blur && !blurBackdrop(size, e.sigma, output, backdrop)) return false;
        if (!effects) {
            std::string shader = decoration;
            shader.insert(shader.find("void main"), masking);
            effects = makeProgram(shader.c_str());
            if (!effects) return false;
        }
        glUseProgram(effects);
        auto uniform = [&](const char* name) { return glGetUniformLocation(effects, name); };
        auto box = [&](const char* name, const android::FloatRect& r) {
            glUniform4f(uniform(name), r.left, r.top, r.right, r.bottom);
        };
        setRows(effects, "toLocalX", "toLocalY", e.inverse);
        setMasks(effects, plane.clips);
        box("shape", e.shape);
        box("hole", e.hole);
        glUniform4f(uniform("radii"), e.corners.topLeft.x, e.corners.topRight.x,
                    e.corners.bottomLeft.x, e.corners.bottomRight.x);
        glUniform4f(uniform("color"), e.color.r, e.color.g, e.color.b, e.color.a);
        glUniform1i(uniform("kind"), e.kind);
        glUniform1i(uniform("hollow"), e.hollow);
        glUniform1f(uniform("sigma"), e.sigma);
        glUniform1f(uniform("stroke"), e.stroke);
        glUniform1f(uniform("zoom"), e.zoom);
        glUniform1f(uniform("opacity"), plane.opacity);
        if (e.kind == Effect::Blur) glBindTexture(GL_TEXTURE_2D, backdrop.name);
        const auto& b = plane.bounds;
        float points[4][4];
        for (int i = 0; i < 4; ++i) {
            float x = (i & 1 ? b.right : b.left) / size.width, y = (i & 2 ? b.bottom : b.top) / size.height;
            points[i][0] = 2 * x - 1;
            points[i][1] = 2 * y - 1;
            points[i][2] = x;
            points[i][3] = y;
        }
        glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, points);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        return glGetError() == GL_NO_ERROR;
    }

    bool draw(const Plane& plane, extent size, GraphicBuffer* source) {
        Texture input;
        float w = 1, h = 1;
        bool upload = source && plane.attachment && readableYuv(*source);
        // An upload is converted on the way in.
        const auto conversion = source && !upload ? plane.conversion() : std::nullopt;
        const bool warped = source && plane.warped(), tinted = source && plane.tinted();
        if (source) {
            if (upload) {
                std::shared_ptr<Pixels> pixels;
                if (readPixels(plane.attachment->buffer, pixels, plane.dataspace,
                               plane.maxNits) != android::OK)
                    return false;
                input.allocate(pixels->size, pixels->bytes.data());
            } else if (!input.bind(display, *source, GL_TEXTURE_EXTERNAL_OES)) {
                return false;
            }
            w = source->getWidth();
            h = source->getHeight();
        }
        std::string variant = upload ? "#define UPLOAD_RGBA\n" : "";
        if (conversion) variant += "#define CONVERT\n";
        if (warped) variant += "#define WARP\n";
        if (tinted) variant += "#define TINT\n";
        auto& program = programs[variant];
        if (!program) {
            auto shader = variant + fragment + masking + convert + warp + content;
            program = makeProgram(shader.c_str());
            if (!program) return false;
        }
        glUseProgram(program);
        auto uniform = [&](const char* name) { return glGetUniformLocation(program, name); };
        glUniform1i(uniform("textured"), source != nullptr);
        glUniform1i(uniform("opaque"), plane.opaque);
        glUniform1f(uniform("opacity"), plane.opacity);
        glUniform3f(uniform("color"), (plane.color >> 16) / 255.f,
                    ((plane.color >> 8) & 255) / 255.f, (plane.color & 255) / 255.f);
        setMasks(program, plane.clips);
        if (conversion) {
            glUniform1i(uniform("transfer"), conversion->transfer);
            glUniform1f(uniform("gammaIn"), conversion->gamma);
            glUniform1f(uniform("maxNits"), conversion->maxNits);
            glUniformMatrix3fv(uniform("gamut"), 1, GL_FALSE, conversion->gamut.asArray());
        }
        if (tinted) glUniformMatrix4fv(uniform("tint"), 1, GL_FALSE, plane.tint.asArray());
        if (warped) {
            const auto& s = plane.stretch;
            setRows(program, "toLocalX", "toLocalY", plane.local);
            setRows(program, "toUvX", "toUvY", plane.sample * plane.local.inverse(), 1 / w, 1 / h);
            glUniform1i(uniform("extended"), plane.edge.has_value());
            // Half a pixel in, so the clamp lands on the outermost texel.
            if (plane.edge)
                glUniform4f(uniform("edge"), plane.edge->left + .5f, plane.edge->top + .5f,
                            plane.edge->right - .5f, plane.edge->bottom - .5f);
            const bool stretched = s.hasEffect() && s.width > 0 && s.height > 0;
            glUniform1i(uniform("stretched"), stretched);
            if (stretched) {
                glUniform2f(uniform("overscroll"), s.vectorX, s.vectorY);
                glUniform2f(uniform("area"), s.width, s.height);
                glUniform2f(uniform("scroll"), s.mappedChildBounds.left / s.width,
                            s.mappedChildBounds.top / s.height);
            }
        }
        const auto& b = plane.bounds;
        float points[4][4];
        for (int i = 0; i < 4; ++i) {
            float x = i & 1 ? b.right : b.left, y = i & 2 ? b.bottom : b.top;
            auto sample = plane.sample.transform(x, y);
            points[i][0] = 2 * x / size.width - 1;
            points[i][1] = 2 * y / size.height - 1;
            points[i][2] = sample.x / w;
            points[i][3] = sample.y / h;
        }
        glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, points);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        return glGetError() == GL_NO_ERROR;
    }

    // Apply display effects after blending so intermediate colours don't clamp.
    bool transform(extent size, const android::mat4& matrix) {
        if (!filter) filter = makeProgram(colorTransform);
        if (!filter) return false;
        Texture frame;
        frame.create(GL_TEXTURE_2D);
        glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 0, 0, size.width, size.height, 0);
        glUseProgram(filter);
        glUniformMatrix4fv(glGetUniformLocation(filter, "matrix"), 1, GL_FALSE, matrix.asArray());
        glDisable(GL_BLEND);
        drawQuad();
        return glGetError() == GL_NO_ERROR;
    }

  public:
    Offscreen() {
        if (display == EGL_NO_DISPLAY || !eglInitialize(display, nullptr, nullptr)) return;
        const EGLint attrs[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                EGL_OPENGL_ES2_BIT, EGL_NONE};
        EGLConfig config;
        EGLint count;
        if (!eglChooseConfig(display, attrs, &config, 1, &count) || !count) return;
        const EGLint size[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
        surface = eglCreatePbufferSurface(display, config, size);
        const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
        context = eglCreateContext(display, config, EGL_NO_CONTEXT, version);
        ready = context && surface && eglMakeCurrent(display, surface, surface, context);
    }
    ~Offscreen() {
        for (auto& [variant, program] : programs) glDeleteProgram(program);
        if (effects) glDeleteProgram(effects);
        if (blur) glDeleteProgram(blur);
        if (filter) glDeleteProgram(filter);
        if (ready) eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (context) eglDestroyContext(display, context);
        if (surface) eglDestroySurface(display, surface);
        if (display) eglTerminate(display);
    }
    bool copy(GraphicBuffer& buffer, Pixels& pixels, android::ui::Dataspace dataspace,
              float maxNits) {
        if (!ready) return false;
        Target target;
        const bool direct = buffer.getPixelFormat() == android::PIXEL_FORMAT_RGBA_8888 ||
                buffer.getPixelFormat() == android::PIXEL_FORMAT_RGBX_8888;
        if (direct) {
            if (!target.bind(display, buffer)) return false;
        } else {
            // External-only images need sampling. A raw FBO can expose just the Y plane.
            target.texture.allocate(pixels.size);
            if (!target.attach()) return false;
            glViewport(0, 0, pixels.size.width, pixels.size.height);
            glEnableVertexAttribArray(0);
            glDisable(GL_BLEND);
            Plane plane{};
            plane.dataspace = dataspace;
            plane.maxNits = maxNits;
            plane.pixels = std::make_shared<Pixels>(); // marks content, for conversion()
            plane.bounds = {0, 0, float(pixels.size.width), float(pixels.size.height)};
            plane.opacity = 1;
            if (!draw(plane, pixels.size, &buffer)) return false;
        }
        glReadPixels(0, 0, pixels.size.width, pixels.size.height, GL_RGBA, GL_UNSIGNED_BYTE,
                     pixels.bytes.data());
        if (direct)
            if (auto conversion = conversionFor(dataspace, maxNits))
                convertPixels(pixels.bytes, *conversion);
        return glGetError() == GL_NO_ERROR;
    }

    bool compose(const std::vector<Plane>& planes, extent size, sp<GraphicBuffer>& output,
                 const android::mat4& matrix) {
        if (!ready) return false;
        if (!output || int(output->getWidth()) != size.width || int(output->getHeight()) != size.height) {
            constexpr uint64_t usage = GraphicBuffer::USAGE_HW_TEXTURE |
                    GraphicBuffer::USAGE_HW_RENDER | GraphicBuffer::USAGE_HW_COMPOSER;
            output = sp<GraphicBuffer>::make(size.width, size.height, android::PIXEL_FORMAT_RGBA_8888,
                                              1, usage, "Wayflinger");
            if (output->initCheck() != android::OK) {
                output.clear();
                return false;
            }
        }
        Target target;
        if (!target.bind(display, *output)) return false;
        glViewport(0, 0, size.width, size.height);
        glEnableVertexAttribArray(0);
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        bool ok = true;
        for (const auto& plane : planes) {
            auto source = plane.attachment ? plane.attachment->buffer.get() : nullptr;
            if (plane.pixels || plane.clips.size() > 4 ||
                !(plane.effect ? drawEffect(plane, size, target.fbo) : draw(plane, size, source))) {
                ok = false;
                break;
            }
        }
        if (ok && matrix != android::mat4{}) ok = transform(size, matrix);
        // The worker returns its inputs and the presenter imports the output without fences.
        glFinish();
        return ok && glGetError() == GL_NO_ERROR;
    }
};

Offscreen& renderer() {
    thread_local Offscreen context;
    return context;
}

}  // namespace

bool readTexture(GraphicBuffer& buffer, Pixels& pixels, android::ui::Dataspace dataspace,
                 float maxNits) {
    return renderer().copy(buffer, pixels, dataspace, maxNits);
}

bool composeGles(const std::vector<Plane>& planes, extent size, sp<GraphicBuffer>& output,
                 const android::mat4& matrix) {
    return renderer().compose(planes, size, output, matrix);
}
