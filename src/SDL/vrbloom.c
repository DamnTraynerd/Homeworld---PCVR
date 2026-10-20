/*=============================================================================
    Name    : vrbloom.c
    Purpose : PC VR 0.25 - a soft glow (bloom) around the bright parts of each
              eye's picture: engine glows, explosions, weapon fire, the
              Mothership's lights.

    How it works, per eye, after the battle is drawn and before the hands and
    pointers go on top:
      1. bright pass - the eye image is shrunk to a quarter of its size, a
         4x4 average per pixel (so single bright pixels such as stars cannot
         flicker in and out), keeping only what is brighter than a threshold
      2. blur - two rounds of a separable Gaussian, across then down
      3. add - the blurred result is added back over the eye image

    Desktop GL only (GLSL 1.10, compatibility profile); the Quest's gl4es path
    never calls it. If anything is missing the bloom quietly turns itself off
    and says so once in the log.
=============================================================================*/

#if defined(HW_ENABLE_VR) && !defined(HW_VR_GL4ES)

#include <string.h>
#include <SDL2/SDL.h>
#include "glinc.h"
#include "Types.h"

#ifndef APIENTRY
#define APIENTRY
#endif

typedef unsigned int (APIENTRY *bmCreateShader_t)(unsigned int type);
typedef void (APIENTRY *bmShaderSource_t)(unsigned int shader, int count, char const* const* src, int const* len);
typedef void (APIENTRY *bmCompileShader_t)(unsigned int shader);
typedef void (APIENTRY *bmGetShaderiv_t)(unsigned int shader, unsigned int pname, int* out);
typedef void (APIENTRY *bmGetShaderInfoLog_t)(unsigned int shader, int max, int* len, char* log);
typedef unsigned int (APIENTRY *bmCreateProgram_t)(void);
typedef void (APIENTRY *bmAttachShader_t)(unsigned int program, unsigned int shader);
typedef void (APIENTRY *bmLinkProgram_t)(unsigned int program);
typedef void (APIENTRY *bmGetProgramiv_t)(unsigned int program, unsigned int pname, int* out);
typedef void (APIENTRY *bmUseProgram_t)(unsigned int program);
typedef int (APIENTRY *bmGetUniformLocation_t)(unsigned int program, char const* name);
typedef void (APIENTRY *bmUniform1i_t)(int loc, int v);
typedef void (APIENTRY *bmUniform1f_t)(int loc, float v);
typedef void (APIENTRY *bmUniform2f_t)(int loc, float a, float b);
typedef void (APIENTRY *bmGenFramebuffers_t)(int n, unsigned int* ids);
typedef void (APIENTRY *bmBindFramebuffer_t)(unsigned int target, unsigned int fbo);
typedef void (APIENTRY *bmFramebufferTexture2D_t)(unsigned int target, unsigned int attachment,
                                                   unsigned int textarget, unsigned int tex, int level);
typedef unsigned int (APIENTRY *bmCheckFramebufferStatus_t)(unsigned int target);
typedef void (APIENTRY *bmDeleteFramebuffers_t)(int n, unsigned int const* ids);
typedef void (APIENTRY *bmActiveTexture_t)(unsigned int unit);
typedef void (APIENTRY *bmBlitFramebuffer_t)(int, int, int, int, int, int, int, int, unsigned int, unsigned int);

#define BM_FRAGMENT_SHADER   0x8B30
#define BM_VERTEX_SHADER     0x8B31
#define BM_COMPILE_STATUS    0x8B81
#define BM_LINK_STATUS       0x8B82
#define BM_FRAMEBUFFER       0x8D40
#define BM_READ_FRAMEBUFFER  0x8CA8
#define BM_DRAW_FRAMEBUFFER  0x8CA9
#define BM_COLOR_ATTACHMENT0 0x8CE0
#define BM_FRAMEBUFFER_COMPLETE 0x8CD5
#define BM_TEXTURE0          0x84C0
#define BM_SRGB_DECODE       0x8A48     /* GL_TEXTURE_SRGB_DECODE_EXT */
#define BM_SKIP_DECODE       0x8A4A     /* GL_SKIP_DECODE_EXT */

static struct
{
    bool32 tried, ok, skipDecode;
    bmCreateShader_t CreateShader;
    bmShaderSource_t ShaderSource;
    bmCompileShader_t CompileShader;
    bmGetShaderiv_t GetShaderiv;
    bmGetShaderInfoLog_t GetShaderInfoLog;
    bmCreateProgram_t CreateProgram;
    bmAttachShader_t AttachShader;
    bmLinkProgram_t LinkProgram;
    bmGetProgramiv_t GetProgramiv;
    bmUseProgram_t UseProgram;
    bmGetUniformLocation_t GetUniformLocation;
    bmUniform1i_t Uniform1i;
    bmUniform1f_t Uniform1f;
    bmUniform2f_t Uniform2f;
    bmGenFramebuffers_t GenFramebuffers;
    bmBindFramebuffer_t BindFramebuffer;
    bmFramebufferTexture2D_t FramebufferTexture2D;
    bmCheckFramebufferStatus_t CheckFramebufferStatus;
    bmDeleteFramebuffers_t DeleteFramebuffers;
    bmActiveTexture_t ActiveTexture;
    bmBlitFramebuffer_t BlitFramebuffer;

    unsigned int progBright, progBlur, progAdd;
    int brightSrc, brightBg, brightTexel, brightThreshold;
    int blurSrc, blurStep;
    int addSrc, addIntensity;

    unsigned int tex[2], fbo[2];
    int w, h;                   /* quarter-size buffers */
    unsigned int bgTex, bgFbo;  /* the backdrop alone, full size */
    int bgW, bgH;
    unsigned int bgFormat;
    bool32 bgValid;
} bm;

static char const* const bmVertex =
    "varying vec2 uv;\n"
    "void main() { uv = gl_Vertex.xy * 0.5 + 0.5; gl_Position = vec4(gl_Vertex.xy, 0.0, 1.0); }\n";

/* 4x4 source texels per output pixel: four bilinear taps, each the average of
   a 2x2 block, so a lone bright pixel (a star) cannot flicker in and out.
   Only what was drawn over the backdrop counts: the nebulae are bright and
   would otherwise wash the whole sky white. Then a soft knee above the
   threshold on brightness. */
static char const* const bmBright =
    "uniform sampler2D src; uniform sampler2D bg; uniform vec2 texel; uniform float threshold;\n"
    "varying vec2 uv;\n"
    "vec3 tap(vec2 o, out float mask) {\n"
    "  vec3 c = texture2D(src, uv + texel * o).rgb;\n"
    "  vec3 d = abs(c - texture2D(bg, uv + texel * o).rgb);\n"
    "  mask = smoothstep(0.03, 0.12, max(d.r, max(d.g, d.b)));\n"
    "  return c;\n"
    "}\n"
    "void main() {\n"
    "  float m0, m1, m2, m3;\n"
    "  vec3 c = vec3(0.0);\n"
    "  vec3 a = tap(vec2(-1.0, -1.0), m0); c += a * m0;\n"
    "  a = tap(vec2( 1.0, -1.0), m1); c += a * m1;\n"
    "  a = tap(vec2(-1.0,  1.0), m2); c += a * m2;\n"
    "  a = tap(vec2( 1.0,  1.0), m3); c += a * m3;\n"
    "  c *= 0.25;\n"
    "  float l = dot(c, vec3(0.299, 0.587, 0.114));\n"
    "  float b = max(l, 0.8 * max(c.r, max(c.g, c.b)));\n"
    "  float k = smoothstep(threshold, threshold + 0.2, b);\n"
    "  gl_FragColor = vec4(c * k, 1.0);\n"
    "}\n";

/* 9-tap Gaussian folded into five bilinear taps */
static char const* const bmBlur =
    "uniform sampler2D src; uniform vec2 step;\n"
    "varying vec2 uv;\n"
    "void main() {\n"
    "  vec3 c = texture2D(src, uv).rgb * 0.2270270;\n"
    "  c += texture2D(src, uv + step * 1.3846154).rgb * 0.3162162;\n"
    "  c += texture2D(src, uv - step * 1.3846154).rgb * 0.3162162;\n"
    "  c += texture2D(src, uv + step * 3.2307692).rgb * 0.0702703;\n"
    "  c += texture2D(src, uv - step * 3.2307692).rgb * 0.0702703;\n"
    "  gl_FragColor = vec4(c, 1.0);\n"
    "}\n";

static char const* const bmAdd =
    "uniform sampler2D src; uniform float intensity;\n"
    "varying vec2 uv;\n"
    "void main() { gl_FragColor = vec4(texture2D(src, uv).rgb * intensity, 1.0); }\n";

static unsigned int bmCompile(unsigned int type, char const* text)
{
    unsigned int shader = bm.CreateShader(type);
    int status = 0;

    bm.ShaderSource(shader, 1, &text, NULL);
    bm.CompileShader(shader);
    bm.GetShaderiv(shader, BM_COMPILE_STATUS, &status);
    if (!status)
    {
        char log[512];

        log[0] = 0;
        bm.GetShaderInfoLog(shader, sizeof(log), NULL, log);
        SDL_Log("VR: bloom shader failed to compile: %s", log);
        return 0;
    }
    return shader;
}

static unsigned int bmProgram(char const* fragment)
{
    unsigned int vs = bmCompile(BM_VERTEX_SHADER, bmVertex);
    unsigned int fs = bmCompile(BM_FRAGMENT_SHADER, fragment);
    unsigned int program;
    int status = 0;

    if (vs == 0 || fs == 0)
    {
        return 0;
    }
    program = bm.CreateProgram();
    bm.AttachShader(program, vs);
    bm.AttachShader(program, fs);
    bm.LinkProgram(program);
    bm.GetProgramiv(program, BM_LINK_STATUS, &status);
    if (!status)
    {
        SDL_Log("VR: bloom shader failed to link");
        return 0;
    }
    return program;
}

#define BM_LOAD(name) (bm.name = (bm##name##_t)SDL_GL_GetProcAddress("gl" #name)) != NULL

static bool32 bmInit(void)
{
    char const* extensions;

    if (bm.tried)
    {
        return bm.ok;
    }
    bm.tried = TRUE;
    if (!(BM_LOAD(CreateShader) && BM_LOAD(ShaderSource) && BM_LOAD(CompileShader)
          && BM_LOAD(GetShaderiv) && BM_LOAD(GetShaderInfoLog) && BM_LOAD(CreateProgram)
          && BM_LOAD(AttachShader) && BM_LOAD(LinkProgram) && BM_LOAD(GetProgramiv)
          && BM_LOAD(UseProgram) && BM_LOAD(GetUniformLocation) && BM_LOAD(Uniform1i)
          && BM_LOAD(Uniform1f) && BM_LOAD(Uniform2f) && BM_LOAD(GenFramebuffers)
          && BM_LOAD(BindFramebuffer) && BM_LOAD(FramebufferTexture2D)
          && BM_LOAD(CheckFramebufferStatus) && BM_LOAD(DeleteFramebuffers)
          && BM_LOAD(ActiveTexture)))
    {
        SDL_Log("VR: bloom off - the GL driver lacks shaders");
        return FALSE;
    }
    bm.progBright = bmProgram(bmBright);
    bm.progBlur = bmProgram(bmBlur);
    bm.progAdd = bmProgram(bmAdd);
    if (bm.progBright == 0 || bm.progBlur == 0 || bm.progAdd == 0)
    {
        SDL_Log("VR: bloom off - shaders unavailable");
        return FALSE;
    }
    bm.brightSrc = bm.GetUniformLocation(bm.progBright, "src");
    bm.brightBg = bm.GetUniformLocation(bm.progBright, "bg");
    bm.brightTexel = bm.GetUniformLocation(bm.progBright, "texel");
    bm.brightThreshold = bm.GetUniformLocation(bm.progBright, "threshold");
    bm.blurSrc = bm.GetUniformLocation(bm.progBlur, "src");
    bm.blurStep = bm.GetUniformLocation(bm.progBlur, "step");
    bm.addSrc = bm.GetUniformLocation(bm.progAdd, "src");
    bm.addIntensity = bm.GetUniformLocation(bm.progAdd, "intensity");

    /* The eye swapchains are sRGB-tagged but hold the game's colours as they
       are (see vrConfigureColorSpace); read them that way too, or the bright
       pass would see everything darker than it is. */
    extensions = (char const*)glGetString(GL_EXTENSIONS);
    bm.skipDecode = extensions != NULL && strstr(extensions, "GL_EXT_texture_sRGB_decode") != NULL;
    bm.ok = TRUE;
    SDL_Log("VR: bloom ready (sRGB decode skip %s)", bm.skipDecode ? "yes" : "no");
    return TRUE;
}

static bool32 bmBuffers(int w, int h)
{
    int i;

    if (bm.tex[0] != 0 && bm.w == w && bm.h == h)
    {
        return TRUE;
    }
    if (bm.tex[0] == 0)
    {
        glGenTextures(2, (GLuint*)bm.tex);
        bm.GenFramebuffers(2, bm.fbo);
    }
    for (i = 0; i < 2; i++)
    {
        unsigned int status;

        glBindTexture(GL_TEXTURE_2D, bm.tex[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        bm.BindFramebuffer(BM_FRAMEBUFFER, bm.fbo[i]);
        bm.FramebufferTexture2D(BM_FRAMEBUFFER, BM_COLOR_ATTACHMENT0, GL_TEXTURE_2D, bm.tex[i], 0);
        status = bm.CheckFramebufferStatus(BM_FRAMEBUFFER);
        if (status != BM_FRAMEBUFFER_COMPLETE)
        {
            SDL_Log("VR: bloom off - buffer incomplete (0x%x)", status);
            bm.ok = FALSE;
            return FALSE;
        }
    }
    bm.w = w;
    bm.h = h;
    SDL_Log("VR: bloom buffers %dx%d", w, h);
    return TRUE;
}

/*-----------------------------------------------------------------------------
    Name        : vrBloomCaptureBackground
    Description : Keep a copy of the eye image with only the backdrop drawn,
                  so the glow can leave the nebulae alone.
    Inputs      : srcFbo - the eye's framebuffer (bound again on return)
                  w, h - its size; format - its colour format
----------------------------------------------------------------------------*/
void vrBloomCaptureBackground(unsigned int srcFbo, int w, int h, unsigned int format)
{
    bm.bgValid = FALSE;
    if (!bmInit() || w <= 0 || h <= 0)
    {
        return;
    }
    if (bm.bgTex == 0 || bm.bgW != w || bm.bgH != h || bm.bgFormat != format)
    {
        GLint oldTex = 0;

        if (bm.bgTex == 0)
        {
            glGenTextures(1, (GLuint*)&bm.bgTex);
            bm.GenFramebuffers(1, &bm.bgFbo);
        }
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &oldTex);
        glBindTexture(GL_TEXTURE_2D, bm.bgTex);
        glTexImage2D(GL_TEXTURE_2D, 0, (GLint)format, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        if (bm.skipDecode)
        {
            glTexParameteri(GL_TEXTURE_2D, BM_SRGB_DECODE, BM_SKIP_DECODE);
        }
        glBindTexture(GL_TEXTURE_2D, (GLuint)oldTex);
        bm.BindFramebuffer(BM_FRAMEBUFFER, bm.bgFbo);
        bm.FramebufferTexture2D(BM_FRAMEBUFFER, BM_COLOR_ATTACHMENT0, GL_TEXTURE_2D, bm.bgTex, 0);
        if (bm.CheckFramebufferStatus(BM_FRAMEBUFFER) != BM_FRAMEBUFFER_COMPLETE)
        {
            SDL_Log("VR: bloom backdrop buffer incomplete - glowing everything");
            bm.BindFramebuffer(BM_FRAMEBUFFER, srcFbo);
            bm.bgW = 0;
            return;
        }
        bm.bgW = w;
        bm.bgH = h;
        bm.bgFormat = format;
    }
    if (bm.BlitFramebuffer == NULL)
    {
        bm.BlitFramebuffer = (bmBlitFramebuffer_t)SDL_GL_GetProcAddress("glBlitFramebuffer");
    }
    if (bm.BlitFramebuffer != NULL)
    {
        GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);

        glDisable(GL_SCISSOR_TEST);
        bm.BindFramebuffer(BM_READ_FRAMEBUFFER, srcFbo);
        bm.BindFramebuffer(BM_DRAW_FRAMEBUFFER, bm.bgFbo);
        bm.BlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        bm.bgValid = TRUE;
        if (scissor)
        {
            glEnable(GL_SCISSOR_TEST);
        }
    }
    bm.BindFramebuffer(BM_FRAMEBUFFER, srcFbo);
}

static void bmQuad(void)
{
    glBegin(GL_QUADS);
    glVertex2f(-1.0f, -1.0f);
    glVertex2f(1.0f, -1.0f);
    glVertex2f(1.0f, 1.0f);
    glVertex2f(-1.0f, 1.0f);
    glEnd();
}

/*-----------------------------------------------------------------------------
    Name        : vrBloomApply
    Description : Add a glow around the bright parts of an eye image.
    Inputs      : srcTex - a single-sampled texture holding the eye image
                  w, h - its size
                  dstFbo - the framebuffer to add the glow into (left bound
                           on return)
                  level - 1 low, 2 high
    Return      : TRUE when the glow was added
----------------------------------------------------------------------------*/
bool32 vrBloomApply(unsigned int srcTex, int w, int h, unsigned int dstFbo, int level)
{
    int bw = (w + 3) / 4, bh = (h + 3) / 4;
    int i;
    float const threshold = (level >= 2) ? 0.62f : 0.75f;
    float const intensity = (level >= 2) ? 1.0f : 0.65f;

    if (level <= 0 || srcTex == 0 || w <= 0 || h <= 0 || !bmInit() || !bmBuffers(bw, bh))
    {
        return FALSE;
    }
    glPushAttrib(GL_ENABLE_BIT | GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_VIEWPORT_BIT
                 | GL_TEXTURE_BIT | GL_CURRENT_BIT | GL_SCISSOR_BIT | GL_POLYGON_BIT);
    bm.ActiveTexture(BM_TEXTURE0);
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    glDisable(GL_BLEND);
    glDisable(GL_ALPHA_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_LIGHTING);
    glDisable(GL_FOG);
    glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glEnable(GL_TEXTURE_2D);

    /* 1. bright pass, eye image -> tex[0] */
    glBindTexture(GL_TEXTURE_2D, srcTex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    if (bm.skipDecode)
    {
        glTexParameteri(GL_TEXTURE_2D, BM_SRGB_DECODE, BM_SKIP_DECODE);
    }
    bm.BindFramebuffer(BM_FRAMEBUFFER, bm.fbo[0]);
    glViewport(0, 0, bw, bh);
    /* the backdrop on unit 1; without one, compare against black */
    bm.ActiveTexture(BM_TEXTURE0 + 1);
    glBindTexture(GL_TEXTURE_2D, (bm.bgValid && bm.bgW == w && bm.bgH == h) ? bm.bgTex : bm.tex[1]);
    if (!(bm.bgValid && bm.bgW == w && bm.bgH == h))
    {
        /* tex[1] is about to be overwritten by the blur and is not black;
           without a backdrop, treat everything as foreground instead */
        glBindTexture(GL_TEXTURE_2D, 0);
    }
    bm.ActiveTexture(BM_TEXTURE0);
    bm.UseProgram(bm.progBright);
    bm.Uniform1i(bm.brightSrc, 0);
    bm.Uniform1i(bm.brightBg, 1);
    bm.Uniform2f(bm.brightTexel, 1.0f / (float)w, 1.0f / (float)h);
    bm.Uniform1f(bm.brightThreshold, threshold);
    bmQuad();

    /* 2. blur: across into tex[1], down back into tex[0]; twice */
    bm.UseProgram(bm.progBlur);
    bm.Uniform1i(bm.blurSrc, 0);
    for (i = 0; i < 4; i++)
    {
        int const across = (i % 2) == 0;

        bm.BindFramebuffer(BM_FRAMEBUFFER, bm.fbo[across ? 1 : 0]);
        glBindTexture(GL_TEXTURE_2D, bm.tex[across ? 0 : 1]);
        bm.Uniform2f(bm.blurStep, across ? 1.0f / (float)bw : 0.0f,
                     across ? 0.0f : 1.0f / (float)bh);
        bmQuad();
    }

    /* 3. add tex[0] over the eye */
    bm.BindFramebuffer(BM_FRAMEBUFFER, dstFbo);
    glViewport(0, 0, w, h);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_FALSE);
    bm.UseProgram(bm.progAdd);
    bm.Uniform1i(bm.addSrc, 0);
    bm.Uniform1f(bm.addIntensity, intensity);
    glBindTexture(GL_TEXTURE_2D, bm.tex[0]);
    bmQuad();

    bm.UseProgram(0);
    bm.ActiveTexture(BM_TEXTURE0 + 1);
    glBindTexture(GL_TEXTURE_2D, 0);
    bm.ActiveTexture(BM_TEXTURE0);
    glPopAttrib();
    bm.bgValid = FALSE;
    return TRUE;
}

#endif /* HW_ENABLE_VR && !HW_VR_GL4ES */
