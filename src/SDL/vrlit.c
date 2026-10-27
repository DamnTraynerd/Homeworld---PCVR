/*=============================================================================
    Name    : vrlit.c
    Purpose : PC VR 0.26 - smoother hull lighting and ship shadows in the
              headset.

    Smooth lighting: Homeworld lights hulls on the CPU, once per vertex
    (Shader.c, shColourSet0), and the GPU blends the colours across each
    triangle. On a headset that shows as visible facets and bands across
    large hulls. Here the same terms - ambient, the mission's one or two
    lights, the docking light - are worked out per pixel instead, plus a
    soft highlight from the main light that moves as a ship turns. Faces the
    artists made flat stay flat.

    Shadows: once per frame the ships near the view are drawn from the main
    light into a depth map; when the hulls are drawn, each pixel checks it,
    so ships shade each other and themselves (a Mothership's shadow over a
    frigate docking beside it).

    Cel shaded (PC VR 0.28): the same light snapped into three hard bands,
    a cool rim of light just inside each silhouette so ships stand out
    against black space, and ink lines drawn by redrawing each hull's back
    faces pushed out a fixed number of pixels.

    Desktop GL only; the Quest's gl4es path never calls this. Anything
    missing turns it off and the classic lighting carries on.
=============================================================================*/

#if defined(HW_ENABLE_VR) && !defined(HW_VR_GL4ES)

#include <math.h>
#include <string.h>
#include <stdlib.h>
#include <SDL2/SDL.h>
#include "glinc.h"
#include "Types.h"
#include "Vector.h"
#include "Shader.h"
#include "render.h"
#include "vr.h"
#include "HullDamage.h"
#include "Universe.h"
#include "File.h"
#include "stb_image.h"

extern udword rndTextureEnviron;

#ifndef APIENTRY
#define APIENTRY
#endif

typedef unsigned int (APIENTRY *vlCreateShader_t)(unsigned int type);
typedef void (APIENTRY *vlShaderSource_t)(unsigned int shader, int count, char const* const* src, int const* len);
typedef void (APIENTRY *vlCompileShader_t)(unsigned int shader);
typedef void (APIENTRY *vlGetShaderiv_t)(unsigned int shader, unsigned int pname, int* out);
typedef void (APIENTRY *vlGetShaderInfoLog_t)(unsigned int shader, int max, int* len, char* log);
typedef unsigned int (APIENTRY *vlCreateProgram_t)(void);
typedef void (APIENTRY *vlAttachShader_t)(unsigned int program, unsigned int shader);
typedef void (APIENTRY *vlLinkProgram_t)(unsigned int program);
typedef void (APIENTRY *vlGetProgramiv_t)(unsigned int program, unsigned int pname, int* out);
typedef void (APIENTRY *vlGetProgramInfoLog_t)(unsigned int program, int max, int* len, char* log);
typedef void (APIENTRY *vlUseProgram_t)(unsigned int program);
typedef int (APIENTRY *vlGetUniformLocation_t)(unsigned int program, char const* name);
typedef void (APIENTRY *vlUniform1i_t)(int loc, int v);
typedef void (APIENTRY *vlUniform1f_t)(int loc, float v);
typedef void (APIENTRY *vlUniform2f_t)(int loc, float a, float b);
typedef void (APIENTRY *vlUniform4fv_t)(int loc, int count, float const* v);
typedef void (APIENTRY *vlUniform2fv_t)(int loc, int count, float const* v);
typedef void (APIENTRY *vlUniform3f_t)(int loc, float a, float b, float c);
typedef void (APIENTRY *vlUniform4f_t)(int loc, float a, float b, float c, float d);
typedef void (APIENTRY *vlUniformMatrix4fv_t)(int loc, int count, unsigned char transpose, float const* m);
typedef void (APIENTRY *vlGenFramebuffers_t)(int n, unsigned int* ids);
typedef void (APIENTRY *vlBindFramebuffer_t)(unsigned int target, unsigned int fbo);
typedef void (APIENTRY *vlFramebufferTexture2D_t)(unsigned int target, unsigned int attachment,
                                                   unsigned int textarget, unsigned int tex, int level);
typedef unsigned int (APIENTRY *vlCheckFramebufferStatus_t)(unsigned int target);
typedef void (APIENTRY *vlActiveTexture_t)(unsigned int unit);

#define VL_FRAGMENT_SHADER      0x8B30
#define VL_VERTEX_SHADER        0x8B31
#define VL_COMPILE_STATUS       0x8B81
#define VL_LINK_STATUS          0x8B82
#define VL_FRAMEBUFFER          0x8D40
#define VL_FRAMEBUFFER_BINDING  0x8CA6
#define VL_DEPTH_ATTACHMENT     0x8D00
#define VL_FRAMEBUFFER_COMPLETE 0x8CD5
#define VL_TEXTURE0             0x84C0
#define VL_DEPTH_COMPONENT24    0x81A6
#define VL_TEXTURE_COMPARE_MODE 0x884C
#define VL_TEXTURE_COMPARE_FUNC 0x884D
#define VL_COMPARE_REF_TO_TEXTURE 0x884E
#define VL_CLAMP_TO_BORDER      0x812D

#define VL_SHADOW_SIZE  2048
#define VL_OUTLINE_MIN_PX  12.0f  /* PC VR 0.29: no ink below this on-screen radius */
#define VL_OUTLINE_FULL_PX 48.0f  /* ...full width this much above it */
#define VL_SHADOW_UNIT  2       /* texture unit the shadow map lives on */
#define VL_DECAL_UNIT   3       /* PC VR 0.30: damage decal sheet */
#define VL_GLOW_UNIT    4       /* PC VR 0.30: its hot parts */
#define VL_PART_MARKS   24      /* PC VR 0.32: nearest marks given to each part */
#define VL_GENERATE_MIPMAP 0x8191

static struct
{
    bool32 tried, ok;
    vlCreateShader_t CreateShader;
    vlShaderSource_t ShaderSource;
    vlCompileShader_t CompileShader;
    vlGetShaderiv_t GetShaderiv;
    vlGetShaderInfoLog_t GetShaderInfoLog;
    vlCreateProgram_t CreateProgram;
    vlAttachShader_t AttachShader;
    vlLinkProgram_t LinkProgram;
    vlGetProgramiv_t GetProgramiv;
    vlGetProgramInfoLog_t GetProgramInfoLog;
    vlUseProgram_t UseProgram;
    vlGetUniformLocation_t GetUniformLocation;
    vlUniform1i_t Uniform1i;
    vlUniform1f_t Uniform1f;
    vlUniform2f_t Uniform2f;
    vlUniform4fv_t Uniform4fv;
    vlUniform2fv_t Uniform2fv;
    vlUniform3f_t Uniform3f;
    vlUniform4f_t Uniform4f;
    vlUniformMatrix4fv_t UniformMatrix4fv;
    vlGenFramebuffers_t GenFramebuffers;
    vlBindFramebuffer_t BindFramebuffer;
    vlFramebufferTexture2D_t FramebufferTexture2D;
    vlCheckFramebufferStatus_t CheckFramebufferStatus;
    vlActiveTexture_t ActiveTexture;

    unsigned int program;
    int uTex, uUseTex, uReplace, uBase, uDir0, uDir1, uDiff0, uDiff1, uDock;
    int uSpec, uFog, uShadowMap, uShadowOn, uShadowMat, uShadowTexel, uDebug;
    int uCel;                       /* PC VR 0.28: cel shading on */
    unsigned int outline;           /* PC VR 0.28: ink outline program */
    int uOutWidth, uOutViewport, uOutInk, uOutFog;
    bool32 outlineOk;
    real32 shipRadius;              /* PC VR 0.29: ship being drawn, or 0 */
    real32 shipMvInv[16];           /* PC VR 0.29: eye -> that ship's own space */
    sdword dmgCount;                /* PC VR 0.29: damage marks reaching the part being drawn */
    sdword allCount;                /* PC VR 0.30: all of the ship's marks */
    /* PC VR 0.32: each mark's projection worked out once per ship: centre and
       half size (for culling), the decal's U and V axes with offsets (so the
       shader's uv is two dot products), the shot direction with its offset,
       and sheet cell, glow, half size */
    real32 allDmg[HD_MARKS * 4], allU[HD_MARKS * 4], allV[HD_MARKS * 4], allDir[HD_MARKS * 4], allInfo[HD_MARKS * 4];
    bool32 decalTried, decalOk;     /* PC VR 0.30: decal sheets loaded */
    unsigned int decalTex, glowTex;
    int uDecalTex, uGlowTex;
    real32 dmgU[VL_PART_MARKS * 4], dmgV[VL_PART_MARKS * 4], dmgDir[VL_PART_MARKS * 4], dmgInfo[VL_PART_MARKS * 4];
    int uDmgCount, uDmgU, uDmgV, uDmgDir, uDmgInfo, uDmgMat;
    bool32 decalGrad;               /* PC VR 0.32: shader skips marks a pixel isn't under */
    real32 shipEyeZ;                /* its centre's depth in eye space */
    sdword shipLod;                 /* PC VR 0.33: its detail level */

    bool32 inUse;                   /* program bound for the current object */

    /* shadows */
    bool32 shadowTried, shadowOk;
    unsigned int shadowTex, shadowFbo;
    real32 lightViewProj[16];       /* world -> light clip */
    bool32 shadowReady;             /* map drawn this frame */
    real32 shadowMat[16];           /* eye space -> shadow map, this eye */
    bool32 shadowMatValid;
} vl;

/*----------------------------------------------------------------------------
    Shaders. Everything happens in the object's own space, the space Shader.c
    hands its light directions over in, so no normal matrix is needed.
----------------------------------------------------------------------------*/
static char const* const vlVertex =
    "uniform mat4 shadowMat; uniform mat4 dmgMat;\n"
    "varying vec3 n; varying vec3 v; varying vec3 eye; varying vec4 sc; varying float fogz; varying vec3 sp; varying vec3 sn;\n"
    "void main() {\n"
    "  vec4 ev = gl_ModelViewMatrix * gl_Vertex;\n"
    "  n = gl_Normal; v = gl_Vertex.xyz;\n"
    "  eye = (gl_ModelViewMatrixInverse * vec4(0.0, 0.0, 0.0, 1.0)).xyz;\n"
    "  sc = shadowMat * ev;\n"
    "  sp = (dmgMat * gl_Vertex).xyz; sn = (dmgMat * vec4(gl_Normal, 0.0)).xyz;\n"
    "  fogz = abs(ev.z);\n"
    "  gl_TexCoord[0] = gl_MultiTexCoord0;\n"
    /* PC VR 0.33.4: user clip planes (the hyperspace window that reveals a
       ship as it arrives) only apply to shaders that write gl_ClipVertex */
    "  gl_ClipVertex = ev;\n"
    "  gl_Position = gl_ProjectionMatrix * ev;\n"
    "}\n";

static char const* const vlFragment =
    "uniform sampler2D tex; uniform int useTex; uniform int replace;\n"
    "uniform vec4 base; uniform vec3 dir0; uniform vec3 dir1; uniform vec3 diff0; uniform vec3 diff1;\n"
    "uniform vec4 dock; uniform float spec; uniform int fogOn; uniform int debugShadow; uniform int cel;\n"
    "uniform sampler2DShadow shadowMap; uniform int shadowOn; uniform float shadowTexel;\n"
    "varying vec3 n; varying vec3 v; varying vec3 eye; varying vec4 sc; varying float fogz; varying vec3 sp; varying vec3 sn;\n"
    "uniform int dmgCount; uniform vec4 dmgU[24]; uniform vec4 dmgV[24]; uniform vec4 dmgDir[24]; uniform vec4 dmgInfo[24];\n"
    "uniform sampler2D decalTex; uniform sampler2D glowTex;\n"
    "float lit(float ndl) {\n"
    "  if (shadowOn == 0) return 1.0;\n"
    "  vec3 p = sc.xyz / sc.w;\n"
    /* slope-scaled bias: surfaces the light grazes need more, or they
       shadow themselves in stripes */
    "  float c = clamp(ndl, 0.05, 1.0);\n"
    "  p.z -= 0.00005 + 0.00025 * min(sqrt(1.0 - c * c) / c, 8.0);\n"
    "  if (p.x <= 0.0 || p.x >= 1.0 || p.y <= 0.0 || p.y >= 1.0 || p.z >= 1.0) return 1.0;\n"
    "  float d = shadowTexel;\n"
    "  float s = shadow2D(shadowMap, p + vec3(-d, -d, 0.0)).r + shadow2D(shadowMap, p + vec3(d, -d, 0.0)).r\n"
    "          + shadow2D(shadowMap, p + vec3(-d,  d, 0.0)).r + shadow2D(shadowMap, p + vec3(d,  d, 0.0)).r;\n"
    "  return 0.25 * s;\n"
    "}\n"
    "void main() {\n"
    "  vec4 t = (useTex != 0) ? texture2D(tex, gl_TexCoord[0].st) : vec4(1.0);\n"
    "  vec4 o;\n"
    /* PC VR 0.30: battle damage decals, painted onto the hull's colour before
       it is lit. Each is projected along the shot's line of flight onto the
       surfaces that faced it, from where it met the collision box on.
       dmg = centre, half size; dmgDir = direction, turn; dmgInfo = sheet
       cell (row * 4 + column; rows 4-7 are the repaired patches), glow */
    "  float heat = 0.0;\n"
    "  if (dmgCount > 0 && !(useTex != 0 && replace != 0)) {\n"
    "    vec3 N2 = normalize(sn); vec4 P = vec4(sp, 1.0);\n"
    /* PC VR 0.32: the mip level comes from how the hull point moves across
       the screen, worked out once, so marks this pixel isn't under can be
       skipped without upsetting the texture filtering */
    "#if DGRAD\n"
    "    vec3 px = dFdx(sp); vec3 py = dFdy(sp);\n"
    "#endif\n"
    "    for (int i = 0; i < 24; i++) {\n"
    "      if (i >= dmgCount) break;\n"
    "      vec2 uv = vec2(dot(P, dmgU[i]), dot(P, dmgV[i]));\n"
    "      float tt = dot(P, dmgDir[i]);\n"
    "      float facing = smoothstep(0.02, 0.25, -dot(N2, dmgDir[i].xyz)) * step(-dmgInfo[i].z, tt);\n"
    "      float inside = step(0.0, uv.x) * step(uv.x, 1.0) * step(0.0, uv.y) * step(uv.y, 1.0);\n"
    "#if DGRAD\n"
    "      if (inside * facing <= 0.0) continue;\n"
    "#endif\n"
    "      float cell = dmgInfo[i].x; float row = floor(cell / 4.0 + 0.01); float col = cell - row * 4.0;\n"
    "      vec2 cuv = clamp(uv, 0.0, 1.0);\n"
    "      vec2 dc0 = (vec2(col, row) + cuv) * vec2(0.25, 0.125);\n"
    "      vec2 gl0 = (vec2(col, min(row, 3.0)) + cuv) * 0.25;\n"
    "#if DGRAD\n"
    "      vec2 gx = vec2(dot(px, dmgU[i].xyz), dot(px, dmgV[i].xyz)); vec2 gy = vec2(dot(py, dmgU[i].xyz), dot(py, dmgV[i].xyz));\n"
    "      vec4 dc = texture2DGradARB(decalTex, dc0, gx * vec2(0.25, 0.125), gy * vec2(0.25, 0.125));\n"
    "      float g = dmgInfo[i].y > 0.0 ? texture2DGradARB(glowTex, gl0, gx * 0.25, gy * 0.25).r : 0.0;\n"
    "#else\n"
    "      vec4 dc = texture2D(decalTex, dc0);\n"
    "      float g = texture2D(glowTex, gl0).r;\n"
    "#endif\n"
    "      float a = dc.a * inside * facing;\n"
    "      t.rgb = mix(t.rgb, dc.rgb, a);\n"
    "      heat = max(heat, g * a * dmgInfo[i].y);\n"
    "    }\n"
    "  }\n"
    "  if (useTex != 0 && replace != 0) {\n"
    "    o = t;\n"
    "  } else {\n"
    "    vec3 N = normalize(n);\n"
    "    float n0 = dot(N, dir0);\n"
    "    float sh = (n0 > 0.0) ? lit(n0) : 1.0;\n"
    "    vec3 c;\n"
    "    if (cel != 0) {\n"
    /* PC VR 0.28: light snapped to three bands - shadow, mid, lit - with a
       one-step soft edge so the band lines don't crawl; shadows land in the
       dark band; the fill light is a single on/off band */
    "      float d0 = sh * max(n0, 0.0);\n"
    /* the top band stops short of full light, and the total is
       capped below white, so pale hulls keep their markings */
    "      float q0 = 0.45 * smoothstep(0.10, 0.14, d0) + 0.33 * smoothstep(0.50, 0.54, d0);\n"
    "      float q1 = 0.5 * smoothstep(0.25, 0.29, max(dot(N, dir1), 0.0));\n"
    "      c = min(base.rgb + q0 * diff0 + q1 * diff1, vec3(0.9));\n"
    "    } else {\n"
    "      c = base.rgb + sh * max(n0, 0.0) * diff0 + max(dot(N, dir1), 0.0) * diff1;\n"
    "    }\n"
    "    if (dock.a != 0.0) { c = c * min(1.1 - dock.a, 1.0) + dock.a * dock.rgb; }\n"
    "    c = min(c, vec3(1.0));\n"
    "    o = t * vec4(c, base.a);\n"
    "    if (n0 > 0.0 && spec > 0.0) {\n"
    "      vec3 H = normalize(dir0 + normalize(eye - v));\n"
    "      float hl = pow(max(dot(N, H), 0.0), 24.0);\n"
    "      if (cel != 0) hl = 0.9 * smoothstep(0.45, 0.5, hl);\n"
    "      o.rgb += sh * spec * hl * diff0;\n"
    "    }\n"
    "  }\n"
    /* a hard, cool rim of light just inside the silhouette, so a
       ship's outline still reads against black space where the ink can't */
    /* PC VR 0.30: fresh hits glow for a few seconds */
    "  o.rgb += vec3(1.0, 0.42, 0.08) * heat * 0.9;\n"
    "  if (cel != 0 && !(useTex != 0 && replace != 0)) {\n"
    "    vec3 N = normalize(n); vec3 V = normalize(eye - v);\n"
    "    float r = 1.0 - abs(dot(N, V));\n"
    "    o.rgb += vec3(0.50, 0.62, 0.80) * 0.30 * smoothstep(0.66, 0.70, r);\n"
    "  }\n"
    "  if (debugShadow != 0 && useTex + replace < 2) { vec3 N = normalize(n); float d0 = dot(N, dir0); if (d0 > 0.0) o.rgb = mix(vec3(0.0, 0.3, 1.0), vec3(1.0, 1.0, 0.0), lit(d0)); }\n"
    "  if (fogOn != 0) {\n"
    "    float f = clamp((gl_Fog.end - fogz) * gl_Fog.scale, 0.0, 1.0);\n"
    "    o.rgb = mix(gl_Fog.color.rgb, o.rgb, f);\n"
    "  }\n"
    "  gl_FragColor = o;\n"
    "}\n";

/*----------------------------------------------------------------------------
    PC VR 0.28: ink outlines. Each hull is drawn a second time with only its
    back faces, every vertex pushed out along its normal by a fixed number
    of screen pixels (in clip space, so the line keeps its width at any
    zoom), in near-black. Where the hull itself is in front, the depth test
    hides it; around the silhouette it shows as an ink line.
----------------------------------------------------------------------------*/
static char const* const vlOutlineVertex =
    "uniform float width; uniform vec2 viewport;\n"
    "varying float fogz;\n"
    "void main() {\n"
    "  vec4 ev = gl_ModelViewMatrix * gl_Vertex;\n"
    "  vec4 p = gl_ProjectionMatrix * ev;\n"
    "  vec3 en = gl_NormalMatrix * gl_Normal;\n"
    "  vec2 d = (gl_ProjectionMatrix * vec4(en, 0.0)).xy;\n"
    "  float l = length(d);\n"
    "  if (l > 1e-6) p.xy += (d / l) * (width * 2.0 / viewport) * p.w;\n"
    "  fogz = abs(ev.z);\n"
    "  gl_ClipVertex = ev;\n"
    "  gl_Position = p;\n"
    "}\n";

static char const* const vlOutlineFragment =
    "uniform vec3 ink; uniform int fogOn;\n"
    "varying float fogz;\n"
    "void main() {\n"
    "  vec3 o = ink;\n"
    "  if (fogOn != 0) { float f = clamp((gl_Fog.end - fogz) * gl_Fog.scale, 0.0, 1.0); o = mix(gl_Fog.color.rgb, o, f); }\n"
    "  gl_FragColor = vec4(o, 1.0);\n"
    "}\n";

static unsigned int vlCompile(unsigned int type, char const* text)
{
    unsigned int shader = vl.CreateShader(type);
    int status = 0;

    vl.ShaderSource(shader, 1, &text, NULL);
    vl.CompileShader(shader);
    vl.GetShaderiv(shader, VL_COMPILE_STATUS, &status);
    if (!status)
    {
        char log[1024];

        log[0] = 0;
        vl.GetShaderInfoLog(shader, sizeof(log), NULL, log);
        SDL_Log("VR: hull lighting shader failed to compile: %s", log);
        return 0;
    }
    return shader;
}

static unsigned int vlCompileFragment(bool32 grad)
{
    static char const* const withGrad = "#extension GL_ARB_shader_texture_lod : require\n#define DGRAD 1\n";
    static char const* const without = "#define DGRAD 0\n";
    char const* prefix = grad ? withGrad : without;
    size_t n = strlen(prefix) + strlen(vlFragment) + 1;
    char* text = (char*)malloc(n);
    unsigned int shader;

    if (text == NULL)
    {
        return 0;
    }
    strcpy(text, prefix);
    strcat(text, vlFragment);
    shader = vlCompile(VL_FRAGMENT_SHADER, text);
    free(text);
    return shader;
}

#define VL_LOAD(name) (vl.name = (vl##name##_t)SDL_GL_GetProcAddress("gl" #name)) != NULL

static bool32 vlInit(void)
{
    unsigned int vs, fs;
    int status = 0;

    if (vl.tried)
    {
        return vl.ok;
    }
    vl.tried = TRUE;
    if (!(VL_LOAD(CreateShader) && VL_LOAD(ShaderSource) && VL_LOAD(CompileShader)
          && VL_LOAD(GetShaderiv) && VL_LOAD(GetShaderInfoLog) && VL_LOAD(CreateProgram)
          && VL_LOAD(AttachShader) && VL_LOAD(LinkProgram) && VL_LOAD(GetProgramiv)
          && VL_LOAD(GetProgramInfoLog) && VL_LOAD(UseProgram) && VL_LOAD(GetUniformLocation)
          && VL_LOAD(Uniform1i) && VL_LOAD(Uniform1f) && VL_LOAD(Uniform2f) && VL_LOAD(Uniform4fv) && VL_LOAD(Uniform2fv) && VL_LOAD(Uniform3f) && VL_LOAD(Uniform4f)
          && VL_LOAD(UniformMatrix4fv) && VL_LOAD(GenFramebuffers) && VL_LOAD(BindFramebuffer)
          && VL_LOAD(FramebufferTexture2D) && VL_LOAD(CheckFramebufferStatus)
          && VL_LOAD(ActiveTexture)))
    {
        SDL_Log("VR: smooth lighting off - the GL driver lacks shaders");
        return FALSE;
    }
    vs = vlCompile(VL_VERTEX_SHADER, vlVertex);
    /* PC VR 0.32: the faster decal loop needs explicit texture gradients
       (ARB_shader_texture_lod, on every desktop card for years); without
       them the old always-sample loop is used */
    fs = vlCompileFragment(TRUE);
    vl.decalGrad = fs != 0;
    if (fs == 0)
    {
        fs = vlCompileFragment(FALSE);
    }
    if (vs == 0 || fs == 0)
    {
        return FALSE;
    }
    vl.program = vl.CreateProgram();
    vl.AttachShader(vl.program, vs);
    vl.AttachShader(vl.program, fs);
    vl.LinkProgram(vl.program);
    vl.GetProgramiv(vl.program, VL_LINK_STATUS, &status);
    if (!status)
    {
        char log[1024];

        log[0] = 0;
        vl.GetProgramInfoLog(vl.program, sizeof(log), NULL, log);
        SDL_Log("VR: hull lighting shader failed to link: %s", log);
        return FALSE;
    }
    vl.uTex = vl.GetUniformLocation(vl.program, "tex");
    vl.uUseTex = vl.GetUniformLocation(vl.program, "useTex");
    vl.uReplace = vl.GetUniformLocation(vl.program, "replace");
    vl.uBase = vl.GetUniformLocation(vl.program, "base");
    vl.uDir0 = vl.GetUniformLocation(vl.program, "dir0");
    vl.uDir1 = vl.GetUniformLocation(vl.program, "dir1");
    vl.uDiff0 = vl.GetUniformLocation(vl.program, "diff0");
    vl.uDiff1 = vl.GetUniformLocation(vl.program, "diff1");
    vl.uDock = vl.GetUniformLocation(vl.program, "dock");
    vl.uSpec = vl.GetUniformLocation(vl.program, "spec");
    vl.uFog = vl.GetUniformLocation(vl.program, "fogOn");
    vl.uShadowMap = vl.GetUniformLocation(vl.program, "shadowMap");
    vl.uShadowOn = vl.GetUniformLocation(vl.program, "shadowOn");
    vl.uShadowMat = vl.GetUniformLocation(vl.program, "shadowMat");
    vl.uShadowTexel = vl.GetUniformLocation(vl.program, "shadowTexel");
    vl.uDebug = vl.GetUniformLocation(vl.program, "debugShadow");
    vl.uCel = vl.GetUniformLocation(vl.program, "cel");
    vl.uDmgCount = vl.GetUniformLocation(vl.program, "dmgCount");
    vl.uDmgU = vl.GetUniformLocation(vl.program, "dmgU");
    vl.uDmgV = vl.GetUniformLocation(vl.program, "dmgV");
    vl.uDmgDir = vl.GetUniformLocation(vl.program, "dmgDir");
    vl.uDmgInfo = vl.GetUniformLocation(vl.program, "dmgInfo");
    vl.uDmgMat = vl.GetUniformLocation(vl.program, "dmgMat");
    vl.uDecalTex = vl.GetUniformLocation(vl.program, "decalTex");
    vl.uGlowTex = vl.GetUniformLocation(vl.program, "glowTex");
    /* PC VR 0.28: the outline program (optional - cel bands work without it) */
    vs = vlCompile(VL_VERTEX_SHADER, vlOutlineVertex);
    fs = vlCompile(VL_FRAGMENT_SHADER, vlOutlineFragment);
    if (vs != 0 && fs != 0)
    {
        vl.outline = vl.CreateProgram();
        vl.AttachShader(vl.outline, vs);
        vl.AttachShader(vl.outline, fs);
        vl.LinkProgram(vl.outline);
        status = 0;
        vl.GetProgramiv(vl.outline, VL_LINK_STATUS, &status);
        if (status)
        {
            vl.uOutWidth = vl.GetUniformLocation(vl.outline, "width");
            vl.uOutViewport = vl.GetUniformLocation(vl.outline, "viewport");
            vl.uOutInk = vl.GetUniformLocation(vl.outline, "ink");
            vl.uOutFog = vl.GetUniformLocation(vl.outline, "fogOn");
            vl.outlineOk = TRUE;
        }
    }
    vl.ok = TRUE;
    SDL_Log("VR: smooth hull lighting ready (decal skipping %s)", vl.decalGrad ? "on" : "off");
    return TRUE;
}

/*----------------------------------------------------------------------------
    Small column-major matrix helpers (GL layout)
----------------------------------------------------------------------------*/
static void vlMul(real32 out[16], real32 const a[16], real32 const b[16])
{
    real32 r[16];
    sdword i, j, k;

    for (i = 0; i < 4; i++)
    {
        for (j = 0; j < 4; j++)
        {
            real32 s = 0.0f;

            for (k = 0; k < 4; k++)
            {
                s += a[k * 4 + j] * b[i * 4 + k];
            }
            r[i * 4 + j] = s;
        }
    }
    memcpy(out, r, sizeof(r));
}

/* inverse of an affine matrix (last row 0 0 0 1) */
static bool32 vlInvertAffine(real32 out[16], real32 const m[16])
{
    real32 a = m[0], b = m[4], c = m[8];
    real32 d = m[1], e = m[5], f = m[9];
    real32 g = m[2], h = m[6], i = m[10];
    real32 A = e * i - f * h, B = -(d * i - f * g), C = d * h - e * g;
    real32 det = a * A + b * B + c * C;
    real32 r[16];

    if (fabsf(det) < 1e-12f)
    {
        return FALSE;
    }
    det = 1.0f / det;
    r[0] = A * det;               r[4] = -(b * i - c * h) * det;   r[8] = (b * f - c * e) * det;
    r[1] = B * det;               r[5] = (a * i - c * g) * det;    r[9] = -(a * f - c * d) * det;
    r[2] = C * det;               r[6] = -(a * h - b * g) * det;   r[10] = (a * e - b * d) * det;
    r[3] = 0.0f; r[7] = 0.0f; r[11] = 0.0f; r[15] = 1.0f;
    r[12] = -(r[0] * m[12] + r[4] * m[13] + r[8] * m[14]);
    r[13] = -(r[1] * m[12] + r[5] * m[13] + r[9] * m[14]);
    r[14] = -(r[2] * m[12] + r[6] * m[13] + r[10] * m[14]);
    memcpy(out, r, sizeof(r));
    return TRUE;
}

/*-----------------------------------------------------------------------------
    Name        : vlDecalLoad
    Description : PC VR 0.30 - the battle damage decal sheets from the HD
                  folder: damage_decals.png (4x4 cells of 256: gun, missile,
                  beam, heavy), damage_repaired.png (the same cells patched
                  over) and damage_glow.png (the hot parts of the first).
                  Stacked into one 1024x2048 sheet plus the glow. Without
                  them there are simply no marks.
----------------------------------------------------------------------------*/
static unsigned char* vlDecalImage(char const* name, int channels, int* w, int* h)
{
    char path[PATH_MAX];
    int n;
    unsigned char* pixels;

    snprintf(path, sizeof(path), "%sHD/%s", fileOverrideBigPath, name);
    pixels = stbi_load(path, w, h, &n, channels);
    if (pixels == NULL)
    {
        SDL_Log("VR: battle damage art %s not found (%s)", path, stbi_failure_reason());
    }
    return pixels;
}

static bool32 vlDecalLoad(void)
{
    unsigned char *dmg, *rep, *glow, *both;
    int w1, h1, w2, h2, w3, h3;
    GLint was;

    if (vl.decalTried)
    {
        return vl.decalOk;
    }
    vl.decalTried = TRUE;
    dmg = vlDecalImage("damage_decals.png", 4, &w1, &h1);
    rep = vlDecalImage("damage_repaired.png", 4, &w2, &h2);
    glow = vlDecalImage("damage_glow.png", 1, &w3, &h3);
    if (dmg != NULL && rep != NULL && glow != NULL && w1 == w2 && h1 == h2 && w1 == w3 && h1 == h3)
    {
        both = (unsigned char*)malloc((size_t)w1 * h1 * 8);
        if (both != NULL)
        {
            memcpy(both, dmg, (size_t)w1 * h1 * 4);
            memcpy(both + (size_t)w1 * h1 * 4, rep, (size_t)w1 * h1 * 4);
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &was);
            glGenTextures(1, &vl.decalTex);
            glBindTexture(GL_TEXTURE_2D, vl.decalTex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, VL_GENERATE_MIPMAP, GL_TRUE);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w1, h1 * 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, both);
            glGenTextures(1, &vl.glowTex);
            glBindTexture(GL_TEXTURE_2D, vl.glowTex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, VL_GENERATE_MIPMAP, GL_TRUE);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, w3, h3, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE, glow);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            glBindTexture(GL_TEXTURE_2D, (GLuint)was);
            free(both);
            vl.decalOk = TRUE;
            SDL_Log("VR: battle damage decals loaded (%dx%d)", w1, h1);
        }
    }
    stbi_image_free(dmg);
    stbi_image_free(rep);
    stbi_image_free(glow);
    return vl.decalOk;
}

/*-----------------------------------------------------------------------------
    Name        : vrLitBegin / vrLitMaterial / vrLitEnd
    Description : Bracket the drawing of one lit mesh object (Mesh.c,
                  meshObjectRenderLit). vrLitBegin returns FALSE when the
                  classic per-vertex path should be used instead; then the
                  other two must not be called.
----------------------------------------------------------------------------*/
/* PC VR 0.30: each part's bounding sphere, worked out once */
typedef struct { void const* part; real32 c[3], r; } vlbounds;
static vlbounds vlBoundsCache[4096];

static vlbounds const* vlPartBounds(real32 const* v, sdword count, sdword stride, void const* part)
{
    uintptr_t h = (uintptr_t)part;
    vlbounds* b;
    real32 lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f}, r2 = 0.0f;
    sdword i, k;

    h = (h ^ (h >> 13)) * 0x9E3779B1u;
    b = &vlBoundsCache[(h >> 7) & 4095];
    if (b->part == part)
    {
        return b;
    }
    for (i = 0; i < count; i++)
    {
        real32 const* p = (real32 const*)((char const*)v + (size_t)i * stride);

        for (k = 0; k < 3; k++)
        {
            lo[k] = p[k] < lo[k] ? p[k] : lo[k];
            hi[k] = p[k] > hi[k] ? p[k] : hi[k];
        }
    }
    for (k = 0; k < 3; k++)
    {
        b->c[k] = count > 0 ? 0.5f * (lo[k] + hi[k]) : 0.0f;
    }
    for (i = 0; i < count; i++)
    {
        real32 const* p = (real32 const*)((char const*)v + (size_t)i * stride);
        real32 dx = p[0] - b->c[0], dy = p[1] - b->c[1], dz = p[2] - b->c[2], d2 = dx * dx + dy * dy + dz * dz;

        r2 = d2 > r2 ? d2 : r2;
    }
    b->r = sqrtf(r2);
    b->part = part;
    return b;
}

bool32 vrLitBegin(real32 const* vertices, sdword vertexCount, sdword stride, void const* part)
{
    sdword mode = vrEyeLightingMode();

    vl.inUse = FALSE;
    if (mode <= 0 || !vlInit())
    {
        return FALSE;
    }
    vl.UseProgram(vl.program);
    vl.Uniform1i(vl.uTex, 0);
    vl.Uniform1i(vl.uShadowMap, VL_SHADOW_UNIT);
    if (mode >= 2 && vl.shadowReady && vl.shadowMatValid)
    {
        vl.ActiveTexture(VL_TEXTURE0 + VL_SHADOW_UNIT);
        glBindTexture(GL_TEXTURE_2D, vl.shadowTex);
        vl.ActiveTexture(VL_TEXTURE0);
        vl.UniformMatrix4fv(vl.uShadowMat, 1, 0, vl.shadowMat);
        vl.Uniform1i(vl.uShadowOn, 1);
        vl.Uniform1f(vl.uShadowTexel, 0.75f / (real32)VL_SHADOW_SIZE);
    }
    else
    {
        vl.Uniform1i(vl.uShadowOn, 0);
    }
    vl.Uniform1f(vl.uSpec, 0.22f);
    vl.Uniform1i(vl.uCel, mode >= 3 ? 1 : 0);
    /* test aid: HW_VR_TEST_SHADOWS=1 paints lit faces yellow, shadowed blue */
    {
        static int debug = -1;

        if (debug < 0)
        {
            debug = getenv("HW_VR_TEST_SHADOWS") != NULL ? 1 : 0;
        }
        vl.Uniform1i(vl.uDebug, debug);
    }
    /* PC VR 0.29: scorch marks, in the ship's own space - this part's
       modelview taken back through the ship's */
    vl.dmgCount = 0;
    if (vl.allCount > 0)
    {
        real32 mvNow[16], partToShip[16];
        vlbounds const* b = vlPartBounds(vertices, vertexCount, stride, part);
        real32 c[3], r, sx, dist2[HD_MARKS];
        sdword i, n = 0, pick[HD_MARKS];

        glGetFloatv(GL_MODELVIEW_MATRIX, mvNow);
        vlMul(partToShip, vl.shipMvInv, mvNow);
        /* the part's sphere in the ship's space; keep only the marks whose
           projection can reach it - so a big ship with many marks costs
           each part only the few near it */
        c[0] = partToShip[0] * b->c[0] + partToShip[4] * b->c[1] + partToShip[8] * b->c[2] + partToShip[12];
        c[1] = partToShip[1] * b->c[0] + partToShip[5] * b->c[1] + partToShip[9] * b->c[2] + partToShip[13];
        c[2] = partToShip[2] * b->c[0] + partToShip[6] * b->c[1] + partToShip[10] * b->c[2] + partToShip[14];
        sx = sqrtf(partToShip[0] * partToShip[0] + partToShip[1] * partToShip[1] + partToShip[2] * partToShip[2]);
        r = b->r * sx;
        for (i = 0; i < vl.allCount; i++)
        {
            real32 const* m = &vl.allDmg[i * 4];
            real32 const* d = &vl.allDir[i * 4];
            real32 rel[3], t, perp2, reach;

            rel[0] = c[0] - m[0]; rel[1] = c[1] - m[1]; rel[2] = c[2] - m[2];
            t = rel[0] * d[0] + rel[1] * d[1] + rel[2] * d[2];
            perp2 = rel[0] * rel[0] + rel[1] * rel[1] + rel[2] * rel[2] - t * t;
            reach = m[3] * 1.415f + r;
            if (t < -m[3] - r || perp2 > reach * reach)
            {
                continue;
            }
            pick[n] = i;
            dist2[n] = perp2;
            n++;
        }
        /* PC VR 0.32: at most the 24 nearest per part (a big part on a
           wrecked capital ship could otherwise loop over all 64 per pixel) */
        if (n > VL_PART_MARKS)
        {
            sdword j, k;

            for (j = 0; j < VL_PART_MARKS; j++)
            {
                sdword best = j;

                for (k = j + 1; k < n; k++)
                {
                    if (dist2[k] < dist2[best])
                    {
                        best = k;
                    }
                }
                if (best != j)
                {
                    real32 td = dist2[j];
                    sdword tp = pick[j];

                    dist2[j] = dist2[best]; pick[j] = pick[best];
                    dist2[best] = td; pick[best] = tp;
                }
            }
            n = VL_PART_MARKS;
        }
        for (i = 0; i < n; i++)
        {
            memcpy(&vl.dmgU[i * 4], &vl.allU[pick[i] * 4], sizeof(real32) * 4);
            memcpy(&vl.dmgV[i * 4], &vl.allV[pick[i] * 4], sizeof(real32) * 4);
            memcpy(&vl.dmgDir[i * 4], &vl.allDir[pick[i] * 4], sizeof(real32) * 4);
            memcpy(&vl.dmgInfo[i * 4], &vl.allInfo[pick[i] * 4], sizeof(real32) * 4);
        }
        vl.dmgCount = n;
        if (n > 0)
        {
            vl.ActiveTexture(VL_TEXTURE0 + VL_DECAL_UNIT);
            glBindTexture(GL_TEXTURE_2D, vl.decalTex);
            vl.ActiveTexture(VL_TEXTURE0 + VL_GLOW_UNIT);
            glBindTexture(GL_TEXTURE_2D, vl.glowTex);
            vl.ActiveTexture(VL_TEXTURE0);
            vl.Uniform1i(vl.uDecalTex, VL_DECAL_UNIT);
            vl.Uniform1i(vl.uGlowTex, VL_GLOW_UNIT);
            vl.UniformMatrix4fv(vl.uDmgMat, 1, 0, partToShip);
            vl.Uniform4fv(vl.uDmgU, n, vl.dmgU);
            vl.Uniform4fv(vl.uDmgV, n, vl.dmgV);
            vl.Uniform4fv(vl.uDmgDir, n, vl.dmgDir);
            vl.Uniform4fv(vl.uDmgInfo, n, vl.dmgInfo);
        }
    }
    vl.Uniform1i(vl.uDmgCount, vl.dmgCount);
    vl.inUse = TRUE;
    vrLitMaterial();
    return TRUE;
}

void vrLitMaterial(void)
{
    real32 base[4], dirs[2][3], diff[2][3], dock[4];

    if (!vl.inUse)
    {
        return;
    }
    shPixelLighting(base, dirs, diff, dock);
    vl.Uniform4f(vl.uBase, base[0], base[1], base[2], base[3]);
    vl.Uniform3f(vl.uDir0, dirs[0][0], dirs[0][1], dirs[0][2]);
    vl.Uniform3f(vl.uDir1, dirs[1][0], dirs[1][1], dirs[1][2]);
    vl.Uniform3f(vl.uDiff0, diff[0][0], diff[0][1], diff[0][2]);
    vl.Uniform3f(vl.uDiff1, diff[1][0], diff[1][1], diff[1][2]);
    vl.Uniform4f(vl.uDock, dock[0], dock[1], dock[2], dock[3]);
    vl.Uniform1i(vl.uUseTex, glIsEnabled(GL_TEXTURE_2D) ? 1 : 0);
    vl.Uniform1i(vl.uReplace, rndTextureEnviron == RTE_Replace ? 1 : 0);
    vl.Uniform1i(vl.uFog, glIsEnabled(GL_FOG) ? 1 : 0);
}

void vrLitEnd(void)
{
    if (vl.inUse)
    {
        vl.UseProgram(0);
        vl.inUse = FALSE;
    }
}

/*-----------------------------------------------------------------------------
    Name        : vrLitOutlineBegin / vrLitOutlineEnd
    Description : PC VR 0.28 - set up the ink outline pass for the hull just
                  drawn (back faces only, pushed out along the normals).
                  Returns FALSE when outlines aren't wanted; then don't draw
                  or call vrLitOutlineEnd.
----------------------------------------------------------------------------*/
static GLboolean vlOutlineCullWas;
static GLint vlOutlineCullFaceWas;

bool32 vrLitOutlineBegin(real32 partRadius)
{
    GLint viewport[4];
    real32 proj[16], mv[16], radius, eyeZ, pixels, fade;

    if (vrEyeLightingMode() < 3 || !vl.ok || !vl.outlineOk)
    {
        return FALSE;
    }
    /* PC VR 0.33: a ship small enough to be drawn with a simplified model
       is too small for its ink line to show - skip the second drawing */
    if (vl.shipRadius > 0.0f && vl.shipLod >= 2 && vrActive())
    {
        return FALSE;
    }
    glGetIntegerv(GL_VIEWPORT, viewport);
    /* PC VR 0.29: lines scale with how big the ship is on screen, and are
       left off altogether when it is small - a fixed width turned distant
       fighters into black blots */
    glGetFloatv(GL_PROJECTION_MATRIX, proj);
    if (vl.shipRadius > 0.0f)
    {
        radius = vl.shipRadius;
        eyeZ = vl.shipEyeZ;
    }
    else
    {
        glGetFloatv(GL_MODELVIEW_MATRIX, mv);
        radius = partRadius;
        eyeZ = mv[14];
    }
    if (eyeZ > -1.0f)
    {
        eyeZ = -1.0f;
    }
    pixels = radius * proj[5] / -eyeZ * (real32)viewport[3] * 0.5f;   /* radius on screen */
    fade = (pixels - VL_OUTLINE_MIN_PX) / VL_OUTLINE_FULL_PX;
    if (fade <= 0.08f)
    {
        return FALSE;
    }
    if (fade > 1.0f)
    {
        fade = 1.0f;
    }
    vlOutlineCullWas = glIsEnabled(GL_CULL_FACE);
    glGetIntegerv(GL_CULL_FACE_MODE, &vlOutlineCullFaceWas);
    glEnable(GL_CULL_FACE);
    glCullFace(GL_FRONT);
    vl.UseProgram(vl.outline);
    /* about 1.5 px on a monitor, scaled up for the headset's denser pixels */
    vl.Uniform1f(vl.uOutWidth, vrCelOutlineWidth() * fade);
    vl.Uniform2f(vl.uOutViewport, (real32)viewport[2], (real32)viewport[3]);
    vl.Uniform3f(vl.uOutInk, 0.035f, 0.04f, 0.055f);
    vl.Uniform1i(vl.uOutFog, glIsEnabled(GL_FOG) ? 1 : 0);
    return TRUE;
}

void vrLitOutlineEnd(void)
{
    vl.UseProgram(0);
    glCullFace((GLenum)vlOutlineCullFaceWas);
    if (!vlOutlineCullWas)
    {
        glDisable(GL_CULL_FACE);
    }
}

/*-----------------------------------------------------------------------------
    Name        : vrLitShipMatrix
    Description : Called with each ship's world matrix just after it is
                  multiplied onto the modelview, so the eye's view can be
                  recovered (view = modelview * world^-1) and the shadow
                  lookup matrix built for this eye.
----------------------------------------------------------------------------*/
void vrLitShipMatrix(real32 const* world)
{
    real32 mv[16], invMv[16], invView[16], m[16];
    static real32 const bias[16] = {0.5f, 0, 0, 0,  0, 0.5f, 0, 0,  0, 0, 0.5f, 0,  0.5f, 0.5f, 0.5f, 1.0f};

    if (!vl.shadowReady || vrEyeLightingMode() < 2)
    {
        return;
    }
    glGetFloatv(GL_MODELVIEW_MATRIX, mv);
    if (!vlInvertAffine(invMv, mv))
    {
        return;
    }
    vlMul(invView, world, invMv);                    /* world * mv^-1 = view^-1 */
    vlMul(m, vl.lightViewProj, invView);
    vlMul(vl.shadowMat, bias, m);
    vl.shadowMatValid = TRUE;
}

/* PC VR 0.29: the size of the ship whose parts are about to be drawn (its
   collision sphere), with the modelview already holding its position - or 0
   for anything that isn't a ship. The ink lines are sized from it. */
void vrLitShipSize(real32 radius)
{
    real32 mv[16];

    vl.shipRadius = radius;
    vl.shipLod = 0;
    vl.dmgCount = 0;
    vl.allCount = 0;
    if (radius > 0.0f)
    {
        glGetFloatv(GL_MODELVIEW_MATRIX, mv);
        vl.shipEyeZ = mv[14];
        if (!vlInvertAffine(vl.shipMvInv, mv))
        {
            vl.shipRadius = 0.0f;
        }
    }
}

/*-----------------------------------------------------------------------------
    Name        : vrLitShipDamage
    Description : PC VR 0.29 - the scorch marks of the ship about to be drawn
                  (call after vrLitShipSize). Packed once per ship per eye.
----------------------------------------------------------------------------*/
void vrLitShipDamage(void *ship)
{
    /* decal half size against the mark's radius, by kind: the art fills
       its cell by different amounts */
    static real32 const scale[4] = {1.7f, 1.3f, 1.6f, 1.2f};
    hdmark const *marks;
    sdword count, i;

    vl.allCount = 0;
    vl.shipLod = ship != NULL ? ((SpaceObj *)ship)->currentLOD : 0;
    if (vl.shipRadius <= 0.0f || ship == NULL || vrEyeLightingMode() <= 0
        || !vrBattleDamageShown() || !vlDecalLoad())
    {
        return;
    }
    hdTestInject((struct Ship *)ship);
    marks = hdMarks((struct Ship *)ship, &count);
    for (i = 0; i < count; i++)
    {
        real32 age = universe.totaltimeelapsed - marks[i].hitTime;
        sdword kind = marks[i].kind < 4 ? marks[i].kind : 0;
        real32 r = marks[i].radius > 0.01f ? marks[i].radius : 0.01f;

        real32 half = r * scale[kind];
        real32 c[3] = {marks[i].x, marks[i].y, marks[i].z};
        real32 dd[3] = {marks[i].dx, marks[i].dy, marks[i].dz};
        real32 a1[3], a2[3], ux[3], vy[3], len, cs = cosf(marks[i].spin), sw = sinf(marks[i].spin);
        real32 inv = 1.0f / (2.0f * half);
        sdword k;

        /* the same axes the shader used to build per pixel:
           a1 = normalize(cross(d, up)), a2 = cross(d, a1), turned by spin */
        if (fabsf(dd[1]) < 0.9f)
        {
            a1[0] = -dd[2]; a1[1] = 0.0f; a1[2] = dd[0];        /* cross(d, (0,1,0)) */
        }
        else
        {
            a1[0] = 0.0f; a1[1] = dd[2]; a1[2] = -dd[1];        /* cross(d, (1,0,0)) */
        }
        len = sqrtf(a1[0] * a1[0] + a1[1] * a1[1] + a1[2] * a1[2]);
        len = len > 1e-6f ? 1.0f / len : 0.0f;
        a1[0] *= len; a1[1] *= len; a1[2] *= len;
        a2[0] = dd[1] * a1[2] - dd[2] * a1[1];
        a2[1] = dd[2] * a1[0] - dd[0] * a1[2];
        a2[2] = dd[0] * a1[1] - dd[1] * a1[0];
        for (k = 0; k < 3; k++)
        {
            ux[k] = (a1[k] * cs - a2[k] * sw) * inv;
            vy[k] = (a1[k] * sw + a2[k] * cs) * inv;
            vl.allDmg[i * 4 + k] = c[k];
            vl.allU[i * 4 + k] = ux[k];
            vl.allV[i * 4 + k] = vy[k];
            vl.allDir[i * 4 + k] = dd[k];
        }
        vl.allDmg[i * 4 + 3] = half;
        vl.allU[i * 4 + 3] = 0.5f - (ux[0] * c[0] + ux[1] * c[1] + ux[2] * c[2]);
        vl.allV[i * 4 + 3] = 0.5f - (vy[0] * c[0] + vy[1] * c[1] + vy[2] * c[2]);
        vl.allDir[i * 4 + 3] = -(dd[0] * c[0] + dd[1] * c[1] + dd[2] * c[2]);
        vl.allInfo[i * 4 + 0] = (real32)(((marks[i].repaired ? 4 : 0) + kind) * 4 + (marks[i].variant & 3));
        vl.allInfo[i * 4 + 1] = (!marks[i].repaired && age >= 0.0f && age < 3.0f) ? 1.0f - age / 3.0f : 0.0f;
        vl.allInfo[i * 4 + 2] = half;
        vl.allInfo[i * 4 + 3] = 0.0f;
    }
    vl.allCount = count;
}

/* the start of each eye: the shadow matrix must be rebuilt for it */
void vrLitEyeBegin(void)
{
    vl.shadowMatValid = FALSE;
}

/*-----------------------------------------------------------------------------
    Name        : vrShadowRender
    Description : Draw the ships near the view into the shadow map, from the
                  main light. Once per frame, before the eyes.
    Inputs      : center - world point the view is looking at
                  radius - how far around it shadows are wanted
----------------------------------------------------------------------------*/
void vrShadowRender(real32 const center[3], real32 radius)
{
    real32 L[3], len, up[3], x[3], y[3], z[3];
    real32 view[16], proj[16];
    real32 texel, cx, cy;
    GLint oldFbo = 0, viewport[4];
    sdword k;

    vl.shadowReady = FALSE;
    if (!vlInit())
    {
        return;
    }
    if (!vl.shadowTried)
    {
        unsigned int status;

        vl.shadowTried = TRUE;
        glGenTextures(1, (GLuint*)&vl.shadowTex);
        glBindTexture(GL_TEXTURE_2D, vl.shadowTex);
        glTexImage2D(GL_TEXTURE_2D, 0, VL_DEPTH_COMPONENT24, VL_SHADOW_SIZE, VL_SHADOW_SIZE, 0,
                     GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, VL_TEXTURE_COMPARE_MODE, VL_COMPARE_REF_TO_TEXTURE);
        glTexParameteri(GL_TEXTURE_2D, VL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
        glBindTexture(GL_TEXTURE_2D, 0);
        glGetIntegerv(VL_FRAMEBUFFER_BINDING, &oldFbo);
        vl.GenFramebuffers(1, &vl.shadowFbo);
        vl.BindFramebuffer(VL_FRAMEBUFFER, vl.shadowFbo);
        vl.FramebufferTexture2D(VL_FRAMEBUFFER, VL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, vl.shadowTex, 0);
        glDrawBuffer(GL_NONE);
        glReadBuffer(GL_NONE);
        status = vl.CheckFramebufferStatus(VL_FRAMEBUFFER);
        vl.BindFramebuffer(VL_FRAMEBUFFER, (unsigned int)oldFbo);
        if (status != VL_FRAMEBUFFER_COMPLETE)
        {
            SDL_Log("VR: shadows off - depth buffer incomplete (0x%x)", status);
            return;
        }
        vl.shadowOk = TRUE;
        SDL_Log("VR: ship shadows ready (%dx%d)", VL_SHADOW_SIZE, VL_SHADOW_SIZE);
    }
    if (!vl.shadowOk || radius <= 0.0f)
    {
        return;
    }

    /* light space: z along the light's travel, looking from the light */
    shWorldLightDirection(L);
    len = sqrtf(L[0] * L[0] + L[1] * L[1] + L[2] * L[2]);
    if (len < 1e-5f)
    {
        return;
    }
    for (k = 0; k < 3; k++)
    {
        z[k] = L[k] / len;                  /* toward the light = the camera's back */
    }
    up[0] = 0.0f; up[1] = 0.0f; up[2] = 1.0f;
    if (fabsf(z[2]) > 0.9f)
    {
        up[0] = 1.0f; up[2] = 0.0f;
    }
    x[0] = up[1] * z[2] - up[2] * z[1];
    x[1] = up[2] * z[0] - up[0] * z[2];
    x[2] = up[0] * z[1] - up[1] * z[0];
    len = sqrtf(x[0] * x[0] + x[1] * x[1] + x[2] * x[2]);
    for (k = 0; k < 3; k++) x[k] /= len;
    y[0] = z[1] * x[2] - z[2] * x[1];
    y[1] = z[2] * x[0] - z[0] * x[2];
    y[2] = z[0] * x[1] - z[1] * x[0];

    /* snap the centre to whole shadow texels so the edges don't crawl as
       the view glides */
    texel = 2.0f * radius / (real32)VL_SHADOW_SIZE;
    cx = floorf((x[0] * center[0] + x[1] * center[1] + x[2] * center[2]) / texel) * texel;
    cy = floorf((y[0] * center[0] + y[1] * center[1] + y[2] * center[2]) / texel) * texel;

    memset(view, 0, sizeof(view));
    view[0] = x[0]; view[4] = x[1]; view[8] = x[2];
    view[1] = y[0]; view[5] = y[1]; view[9] = y[2];
    view[2] = z[0]; view[6] = z[1]; view[10] = z[2];
    view[12] = -cx;
    view[13] = -cy;
    view[14] = -(z[0] * center[0] + z[1] * center[1] + z[2] * center[2]) - 3.0f * radius;
    view[15] = 1.0f;

    /* orthographic: +-radius across, depth 0..6 radius in front */
    memset(proj, 0, sizeof(proj));
    proj[0] = 1.0f / radius;
    proj[5] = 1.0f / radius;
    proj[10] = -2.0f / (6.0f * radius);
    proj[14] = -1.0f;
    proj[15] = 1.0f;
    vlMul(vl.lightViewProj, proj, view);

    glGetIntegerv(VL_FRAMEBUFFER_BINDING, &oldFbo);
    glGetIntegerv(GL_VIEWPORT, viewport);
    glPushAttrib(GL_ENABLE_BIT | GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_POLYGON_BIT
                 | GL_SCISSOR_BIT | GL_TEXTURE_BIT | GL_LIGHTING_BIT);
    vl.BindFramebuffer(VL_FRAMEBUFFER, vl.shadowFbo);
    glViewport(0, 0, VL_SHADOW_SIZE, VL_SHADOW_SIZE);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_TEXTURE_2D);
    glDisable(GL_FOG);
    glDisable(GL_CULL_FACE);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glDepthMask(GL_TRUE);
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    glEnable(GL_POLYGON_OFFSET_FILL);
    glPolygonOffset(2.0f, 4.0f);
    glClear(GL_DEPTH_BUFFER_BIT);

    glMatrixMode(GL_PROJECTION);
    glPushMatrix();
    glLoadMatrixf(proj);
    glMatrixMode(GL_MODELVIEW);
    glPushMatrix();
    rndShadowCasters(view, center, radius * 1.5f);
    glPopMatrix();
    glMatrixMode(GL_PROJECTION);
    glPopMatrix();
    glMatrixMode(GL_MODELVIEW);

    glPopAttrib();
    vl.BindFramebuffer(VL_FRAMEBUFFER, (unsigned int)oldFbo);
    glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    vl.shadowReady = TRUE;
}

/* no shadows this frame (cinema, sensors, setting off) */
void vrShadowSkip(void)
{
    vl.shadowReady = FALSE;
}

#endif /* HW_ENABLE_VR && !HW_VR_GL4ES */
