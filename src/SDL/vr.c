/*=============================================================================
    Name    : vr.c
    Purpose : OpenXR presentation layer (Meta Quest / Android).

    See vr.h for the theater-mode overview. The OpenXR session shares the
    EGL context SDL created; the runtime's swapchain textures live in that
    context, so the finished frame can be copied straight out of the window
    framebuffer with glCopyTexSubImage2D (through gl4es).

    Created 24/07/2026
=============================================================================*/

#ifdef HW_ENABLE_VR

#include "vr.h"
#include "vrkeys.h"
#include "vrworld.h"

#include <math.h>
#include <string.h>

#include <SDL2/SDL.h>

#include "glinc.h"

/* Two graphics bindings share this file:
     Android (Quest, Steam Frame APK): gl4es over an EGL OpenGL ES 3.0 context
     Windows (PC VR):                  native desktop OpenGL through WGL
   Everything platform-specific is confined to the loader, instance, session
   and raw-GL setup below; the swapchain image type is aliased so the rest of
   the file is shared. */
#if defined(__ANDROID__)
    #include <dlfcn.h>
    #include <jni.h>
    #include <EGL/egl.h>
    #define XR_USE_PLATFORM_ANDROID
    #define XR_USE_GRAPHICS_API_OPENGL_ES
#elif defined(_WIN32)
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <windows.h>
    #include <unknwn.h>
    #define XR_USE_PLATFORM_WIN32
    #define XR_USE_GRAPHICS_API_OPENGL
#elif defined(__linux__)
    /* Desktop Linux (SteamVR, Monado, WiVRn): GLX, the X11 context SDL makes */
    #include <X11/Xlib.h>
    #include <GL/glx.h>
    #define XR_USE_PLATFORM_XLIB
    #define XR_USE_GRAPHICS_API_OPENGL
#else
    #error "VR is implemented for Android, Windows and Linux only"
#endif
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#if defined(XR_USE_GRAPHICS_API_OPENGL_ES)
    typedef XrSwapchainImageOpenGLESKHR VrSwapchainImage;
    #define VR_TYPE_SWAPCHAIN_IMAGE XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR
    #define VR_GL_ENABLE_EXTENSION  XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME
#else
    typedef XrSwapchainImageOpenGLKHR VrSwapchainImage;
    #define VR_TYPE_SWAPCHAIN_IMAGE XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_KHR
    #define VR_GL_ENABLE_EXTENSION  XR_KHR_OPENGL_ENABLE_EXTENSION_NAME
#endif

/* GL enums vr.c cares about; not in the GL 1.x headers the game uses. */
#ifndef GL_RGBA8
#define GL_RGBA8        0x8058
#endif
#ifndef GL_SRGB8_ALPHA8
#define GL_SRGB8_ALPHA8 0x8C43
#endif
#define VR_GL_READ_FRAMEBUFFER   0x8CA8
#define VR_GL_DRAW_FRAMEBUFFER   0x8CA9
#define VR_GL_COLOR_ATTACHMENT0  0x8CE0
#define VR_GL_COLOR_BUFFER_BIT   0x00004000
#define VR_GL_NEAREST            0x2600
#define VR_GL_LINEAR             0x2601
#define VR_GL_EXTENSIONS         0x1F03
#define VR_GL_FRAMEBUFFER_SRGB   0x8DB9     /* EXT_sRGB_write_control */

#define VR_MAX_SWAPCHAIN_IMAGES 8

/* Virtual screen: ~2m away, 4:3 like the game's default resolution */
#define VR_SCREEN_DISTANCE  2.0f
#define VR_SCREEN_WIDTH     2.4f

/* Full-screen managers (Build/Launch/Research/Trade) are dense 2D screens
   and the panel is the only way back out of one, so it is placed relative
   to the head at a fixed readable size, biased toward the ship it concerns
   but always well inside the field of view. */
#define VR_MANAGER_DISTANCE      1.80f  /* metres in front of the head      */
#define VR_MANAGER_WIDTH         2.20f  /* ~63 degrees wide: desktop-legible*/
#define VR_MANAGER_CONE_COS      0.940f /* open within 20 deg of the gaze:  */
#define VR_MANAGER_CONE_SIN      0.342f /* far edge still inside the FOV    */
#define VR_MANAGER_LOST_COS      0.64f  /* >~50 deg off gaze: glide back    */
#define VR_MANAGER_HOME_COS      0.985f /* settled in front again           */
#define VR_MANAGER_PITCH_SIN     0.259f /* hold within 15 deg of eye level  */
#define VR_MANAGER_FOLLOW_ALPHA  0.12f  /* ~0.3s glide (72Hz frame fraction)*/
#define VR_MANAGER_PENDING_FRAMES 200   /* escape hatch if never presentable*/

/* Wrist cards: extra quad layers with content this file draws itself, rather
   than a copy of the game's framebuffer. The controls reference rides
   outboard of the left wrist panel; the status readout rides the right wrist.
   Content is laid out in the game's logical UI pixels (prim2d/font space) and
   blitted out of a scratch corner of the window framebuffer. */
/* PC VR 0.11: one tablet in the left hand (ship list, fleet status,
   controls, settings) replaces the two wrist cards */
#define VR_CARD_TABLET     0
#define VR_CARD_SHIPS      VR_CARD_TABLET
#define VR_CARD_KEYS_L     1    /* PC VR 0.13: button map beside each controller */
#define VR_CARD_KEYS_R     2
#define VR_CARD_COUNT      3
#define VR_KEYS_WIN_W      340
#define VR_KEYS_WIN_H      200
#define VR_KEYS_WIDTH      0.17f
#define VR_MOVE_TAP_NS     400000000LL /* A shorter than this latches the move */
#define VR_TABLET_FAINT    0.45f /* tablet opacity when not in use (PC VR 0.13) */


#define VR_SHIPLIST_WIN_W        340
#define VR_SHIPLIST_WIN_H        432   /* PC VR 0.29: room for the group Set row */
#define VR_SHIPLIST_WIDTH        0.25f  /* a small tablet held in the left hand */
#define VR_CARD_SS               2      /* PC VR 0.25: cards drawn at 2x for a sharper tablet */

#define VR_HAND_LEFT   0
#define VR_HAND_RIGHT  1
#define VR_HAND_COUNT  2

#define VR_EYE_COUNT   2

/* PC VR 0.15.2: periodic VRDBG dumps only with HW_VR_DEBUG=1 */
unsigned vrDebugInterval(void)
{
    static int on = -1;

    if (on < 0)
    {
        on = getenv("HW_VR_DEBUG") != NULL;
    }
    return on ? 120u : 0x7fffffffu;
}
#define VR_DEBUG_INTERVAL (vrDebugInterval())

/* PC VR 0.17: the cinema screen for cutscenes and movies */
#define VR_CINEMA_WIDTH    5.5f   /* PC VR 0.29: was 4.2 */
#define VR_CINEMA_DISTANCE 3.5f
bool32 vrCinemaActive(void);
/* PC VR 0.24: left-handed play. The trigger, grip, stick and stick click,
   the laser and the tablet trade hands; face buttons and the d-pad stay
   where they physically are. 'hand' everywhere is the LOGICAL hand (right =
   the pointing hand); vrPhys turns it into the physical controller. */
static bool32 vrLeftHanded = FALSE;

static bool32 vrFpsShown(void);

static uword vrPhys(uword hand)
{
    return vrLeftHanded ? (uword)(VR_HAND_COUNT - 1 - hand) : hand;
}
#ifndef HW_VR_GL4ES
static void vrEyeMsaaRebuild(void);
#endif
static bool32 vrCinemaMovie(void)
{
    extern int aviIsPlaying;

    return aviIsPlaying != 0;
}

#define VR_GESTURE_NONE          0
#define VR_SELECT_PANEL          1
#define VR_SELECT_CLICK          2
#define VR_SELECT_SWEEP          3
#define VR_SELECT_PATH           4
#define VR_SELECT_TARGETS        5
#define VR_SELECT_KEYBOARD       6
#define VR_CONTEXT_PANEL         1
#define VR_CONTEXT_ORDER         2
#define VR_CONTEXT_MOVE          3

#define VR_DOUBLE_TRIGGER_NS 350000000LL
#define VR_MOVE_DEPTH_DEADZONE 0.20f
#define VR_MOVE_DEPTH_RATE     0.35f   /* destination height: share of the camera
                                          distance per second at full stick */
#define VR_TURN_RATE           1.40f   /* smooth turn, radians/s at full stick */
#define VR_ZOOM_RATE           1.60f   /* zoom, e-folds/s at full stick */
#define VR_ZOOM_FLOW_SECONDS   0.35f   /* held at the zoom limit this long to
                                          flow into / out of the sensor view */
#define VR_MOVE_DEPTH_ACCEL    2.40f   /* rate multiplier gained per second held */
#define VR_MOVE_DEPTH_ACCEL_MAX 6.0f   /* ceiling on that multiplier */

/* How many game-world units one real-world metre of head movement is
   worth. Homeworld ships are hundreds of units long; at 1000 the fleet
   reads as a room-sized hologram. Used for the menus; in-game the scale
   follows from the view placement - see vrViewAnchor. */
#define VR_WORLD_SCALE 1000.0f
#define VR_WORLD_SCALE_MIN 250.0f
#define VR_WORLD_SCALE_MAX 8000.0f
#define VR_WORLD_SCALE_STEP 1.25f

#define VR_VIEW_TABLE   0
/* PC VR 0.10 "Command view": one view, Homeworld's own - the camera's focus
   point a little over an arm's length ahead at chest height, zoom changing
   the battle's scale about it. (The table and bridge presets were dropped:
   neither felt like Homeworld in the playtest.) */
#define VR_TABLE_AHEAD  1.00f   /* metres in front of the eyes */
#define VR_TABLE_BELOW  0.45f   /* metres below the eyes */
#define VR_TABLE_DIST   1.10f   /* view distance: the battle's size */
#define VR_MAP_DROP     0.35f   /* PC VR 0.33.1: sensor map this much lower ... */
#define VR_MAP_PULL     0.25f   /* ... and this much nearer, to point down at it */
#define VR_VIEW_DIST_MIN 0.08f
#define VR_VIEW_DIST_MAX 40.0f
#define VR_TABLE_RIM_RADIUS 0.05f   /* the focus marker on the movement plane */

/* Floating in-game HUD: the game's 2D interface (training text and its Next
   button, notices, the taskbar, menus) on a see-through panel in front of
   the player. Same size and distance the managers have always used. */
#define VR_HUD_DISTANCE 1.80f
#define VR_HUD_WIDTH    2.20f

extern SDL_Window *sdlwindow;

#include "Camera.h"
#include "FEFlow.h"
#include "File.h"
#include "regkey.h"
#include <stdio.h>
#include <stdlib.h>
#include "font.h"
#include "FontReg.h"
#include "Globals.h"
#include "main.h"
#include "Objectives.h"
#include "Options.h"
#include "prim2d.h"
#include "render.h"
#include "Select.h"
#include "ShipSelect.h"
#include "HorseRace.h"
#include "Universe.h"
#include "texreg.h"
#include "TaskBar.h"
extern void rndMainViewRenderFunction(Camera *camera);
/* PC VR 0.32 test aid: HW_GL_CHECK=1 logs where a GL error first appears */
void vrGlCheckpoint(char const* where)
{
    static int on = -1;
    static char seen[32][48];
    static int nSeen = 0;
    GLenum e;
    int i;

    if (on < 0)
    {
        on = getenv("HW_GL_CHECK") != NULL;
    }
    if (!on || (e = glGetError()) == GL_NO_ERROR)
    {
        return;
    }
    for (i = 0; i < nSeen; i++)
    {
        if (strcmp(seen[i], where) == 0)
        {
            return;
        }
    }
    if (nSeen < 32)
    {
        snprintf(seen[nSeen++], 48, "%s", where);
    }
    SDL_Log("GLCHECK error 0x%x first seen at %s", (unsigned)e, where);
}
extern Camera *mrCamera;
extern bool32 gameIsRunning;

/* The frame copy must talk to the driver directly: the game's GL calls go
   through gl4es, which keeps its own texture-id namespace, and the
   swapchain textures belong to the runtime (driver ids). */
typedef void (*rawGlGetIntegerv_t)(unsigned int pname, int* params);
typedef unsigned int (*rawGlGetError_t)(void);
typedef void (*rawGlGenFramebuffers_t)(int n, unsigned int* ids);
typedef void (*rawGlBindFramebuffer_t)(unsigned int target, unsigned int framebuffer);
typedef void (*rawGlFramebufferTexture2D_t)(unsigned int target, unsigned int attachment,
                                            unsigned int textarget, unsigned int texture, int level);
typedef void (*rawGlBlitFramebuffer_t)(int srcX0, int srcY0, int srcX1, int srcY1,
                                       int dstX0, int dstY0, int dstX1, int dstY1,
                                       unsigned int mask, unsigned int filter);
typedef void (*rawGlDeleteFramebuffers_t)(int n, unsigned int const* ids);
typedef void (*rawGlDisable_t)(unsigned int cap);
typedef unsigned char const* (*rawGlGetString_t)(unsigned int name);
#ifndef HW_VR_GL4ES
/* PC VR renders each eye straight into its swapchain image, which needs a
   depth renderbuffer per eye (GL 3.0 / ARB_framebuffer_object). */
typedef void (*rawGlGenRenderbuffers_t)(int n, unsigned int* ids);
typedef void (*rawGlBindRenderbuffer_t)(unsigned int target, unsigned int renderbuffer);
typedef void (*rawGlRenderbufferStorage_t)(unsigned int target, unsigned int internalformat,
                                           int width, int height);
typedef void (*rawGlFramebufferRenderbuffer_t)(unsigned int target, unsigned int attachment,
                                               unsigned int renderbuffertarget,
                                               unsigned int renderbuffer);
typedef void (*rawGlDeleteRenderbuffers_t)(int n, unsigned int const* ids);
typedef unsigned int (*rawGlCheckFramebufferStatus_t)(unsigned int target);
typedef void (*rawGlRenderbufferStorageMultisample_t)(unsigned int target, int samples,
                                                      unsigned int internalformat,
                                                      int width, int height);
#define VR_GL_MAX_SAMPLES          0x8D57
#define VR_GL_FRAMEBUFFER          0x8D40
#define VR_GL_RENDERBUFFER         0x8D41
#define VR_GL_DEPTH_COMPONENT24    0x81A6
#define VR_GL_DEPTH_ATTACHMENT     0x8D00
#define VR_GL_FRAMEBUFFER_COMPLETE 0x8CD5
#endif

/* Manager presentation is tracked separately from the game's own manager
   state. Modal input suppression is gated on VISIBLE - reached only once the
   compositor has accepted a frame containing a valid manager panel - so a
   presentation failure can never turn into a trap the user has to quit out
   of. */
typedef enum
{
    VR_MGR_HIDDEN = 0,
    VR_MGR_PENDING,                 /* open, no presentable panel yet */
    VR_MGR_VISIBLE                  /* a valid panel pose was submitted */
} vrmanagerstate;

typedef struct {
    XrSwapchain  swapchain;
    uint32_t     imageCount;
    VrSwapchainImage images[VR_MAX_SWAPCHAIN_IMAGES];
    sdword       winWidth, winHeight;   /* layout size, logical UI pixels */
    sdword       texWidth, texHeight;   /* swapchain size */
    real32       widthMetres;
    XrPosef      pose;
    bool32       poseValid;
    bool32       failed;                /* swapchain creation gave up */
} vrcard;

typedef struct {
    XrInstance   instance;
    XrSystemId   systemId;
    XrSession    session;
    XrSpace      space;
    XrSpace      viewSpace;
    bool32       quadPlaced;
    XrPosef      quadPose;
    XrPosef      anchorPose;        /* head pose the world is anchored to */
    bool32       quadFollowing;     /* screen gliding back into view */
    XrSwapchain  swapchain;
    XrSwapchain  eyeSwapchain[VR_EYE_COUNT];
    uint32_t     eyeImageCount[VR_EYE_COUNT];
    VrSwapchainImage eyeImages[VR_EYE_COUNT][VR_MAX_SWAPCHAIN_IMAGES];
    sdword       eyeWidth, eyeHeight;
    bool32       eyeActive;         /* inside a per-eye world render pass */
    bool32       eyeViewSuspended;  /* rebuilding a lookat without the head */
    XrFovf       eyeFov;
    real32       eyeViewMatrix[16];
    XrCompositionLayerProjectionView projViews[VR_EYE_COUNT];
    XrCompositionLayerProjection projLayer;
    uint32_t     imageCount;
    VrSwapchainImage images[VR_MAX_SWAPCHAIN_IMAGES];
    sdword       width, height;
    XrSessionState state;
    bool32       sessionRunning;
    bool32       active;
    udword       frameCount;
    udword       errorsLogged;
    bool32       inFrame;          /* guards re-entry through rndFlush */
    udword       reentryLogged;
    sdword       debugEye;         /* -1 mono, 0 left eye, 1 right eye */
    udword       debugPassFrame[3];
    udword       debugObjectFrame[3][2]; /* first ship/asteroid in each pass */
    XrPosef      debugAimPose[VR_HAND_COUNT];
    unsigned int blitFbo;
    XrActionSet  actionSet;
    XrAction     aimAction;
    /* PC VR 0.34: the default buttons for each controller are in
       vrCreateActions; players can rebind any of them in SteamVR. */
    XrAction     selectAction;      /* trigger: select / click (both hands)     */
    XrAction     contextAction;     /* move / smart order (right A)             */
    XrAction     backAction;        /* cancel / back / skip / game menu         */
    XrAction     stickAction;       /* right: turn and zoom, left: glide        */
    XrAction     stickClickAction;  /* right: follow, left: pause (hold: focus) */
    XrAction     gripAction;        /* right grip held: add to selection (Shift) */
    XrAction     gripPoseAction;
    XrAction     hapticAction;
    XrAction     pauseAction;       /* pause / resume (either hand) */
    XrAction     undoAction;        /* special ability (either hand) */
    XrAction     viewModeAction;    /* sensor view (either hand) */
    XrAction     attackAction;      /* attack / attack box (either hand) */
    XrAction     guardAction;       /* guard / guard box (either hand) */
    bool32       guardActive;       /* shoulder held: guard tool */
    sdword       guardPick;         /* 0.35 tablet Guard: 1 wait for trigger
                                       release, 2 next trigger guards */
    Uint32       guardPickUntilMs;
    bool32       awayPause;         /* 0.36 player gone: pause when possible */
    bool32       welcomeDone;       /* 0.36 the first-run card has been read */
    bool32       welcomeUp;         /* and is on the HUD now */
    bool32       welcomeSwallow;    /* the pull that closed it, until released */
    bool32       boxGuard;          /* the box is a guard box */
    bool32       prevGuard;
    bool32       attackViaBack;     /* other controllers: attack held on B */
    bool32       prevAttack;
    XrTime       attackPressTime;
    /* PC VR 0.11 band box: select (trigger held on empty space) or attack
       (X held). Frame fixed to the head when the button went down. */
    bool32       boxLive;
    bool32       boxAttack;
    sdword       boxHand;
    XrTime       boxPressTime;
    real32       boxEye[3];
    real32       boxAxes[3][3];     /* right, up, forward; LOCAL */
    real32       boxStart[2];       /* view tangents at the press */
    real32       boxRect[4];
    sdword       boxCount;
    bool32       prevViewMode;
    bool32       frameExtension;    /* XR_VALVE_frame_controller_interaction on */
    bool32       dpadExtension;     /* XR_EXT_dpad_binding on */
    bool32       pauseOnDpad;       /* the pause action is bound this session */
    bool32       prevPause;
    bool32       prevUndo;
    XrPath       handPath[VR_HAND_COUNT];
    XrSpace      aimSpace[VR_HAND_COUNT];
    XrSpace      gripSpace[VR_HAND_COUNT];
    real32       quadWidth;         /* current screen width in metres */
    bool32       prevSelect[VR_HAND_COUNT];
    bool32       prevContext[VR_HAND_COUNT];
    bool32       prevBack[VR_HAND_COUNT];
    bool32       prevGripLeft;
    bool32       prevStickClick[VR_HAND_COUNT];
    sdword       selectGestureHand;
    sdword       selectGestureMode;
    bool32       selectAdditive;
    XrTime       lastSelectTime[VR_HAND_COUNT];
    sdword       contextGestureHand;
    sdword       contextGestureMode;
    sdword       attackGestureHand;  /* B held: attack preview owns this hand */
    sdword       backKey[VR_HAND_COUNT];
    sdword       stickClickKey[VR_HAND_COUNT];
    bool32       stickRotating;     /* left stick currently orbiting the camera */
    real32       wheelAccum;
    sdword       pointerX, pointerY;
    bool32       pointerValid;
    sdword       pointerHand;
    bool32       worldInteractive;  /* game world exists; native 3D interaction on */
    real32       panelHitT;         /* metres to the panel along the pointer ray */
    real32       moveDepthInput;    /* right-stick deflection driving order depth */
    real32       moveDepthHeld;     /* seconds the depth stick has been held */
    XrTime       lastInputTime;
    bool32       panelHidden;       /* wrist panel toggled off in-game */
    bool32       prevBriefing;      /* mission-driven Sensors was up last frame */
    vrcard       card[VR_CARD_COUNT];
    fonthandle   cardFont;
    bool32       cardFontTried;
    bool32       cardOverflowLogged;
    real32       worldScale;        /* game units per metre, runtime */
    bool32       leftStickPushed;   /* PC VR 0.32: left stick zoom-to-ship latch */
    void*        leftZoomShip;
    real32       scaleBeforeSensors;/* restored when the sensor view closes */
    bool32       prevSensorsOverlay;
    vrmanagerstate managerState;
    udword       managerFrames;     /* frames since the manager opened */
    udword       managerPendingFrames; /* consecutive frames not presentable */
    bool32       managerPlaced;     /* panel pose established in space */
    bool32       managerPoseValid;  /* this frame's pose is submittable */
    bool32       managerFollowing;  /* panel gliding back into view */
    sdword       prevCycleDir;      /* right-stick flick edge state */
    XrVector3f   worldOffset;       /* where the hologram sits in the room,
                                       metres. Set by recentring, which is a
                                       presentation concern - it moves the
                                       hologram around the player, not the
                                       game camera through the world. */
    /* In-game placement (PC VR 0.8). The point the game camera looks at is
       pinned to viewPos in the room, the battle is kept level with the
       floor, and viewDist sets its size: the game's view is reproduced as
       if seen from viewDist metres away. See vrViewAnchor. */
    sdword       viewMode;          /* always VR_VIEW_TABLE (command view) */
    bool32       viewPlaced;
    XrVector3f   viewPos;           /* LOCAL metres */
    real32       viewYaw;           /* radians about +Y */
    real32       mapLower;          /* PC VR 0.33.1: 0..1, sensor map lowered */
    XrTime       mapLowerAt;
    real32       viewDist;          /* metres; bigger = bigger battle */
    real32       viewDistBeforeSensors;
    bool32       viewLogPending;
    XrPosef      handPose[VR_HAND_COUNT];   /* grip (or aim) pose, LOCAL */
    bool32       handPoseValid[VR_HAND_COUNT];
    bool32       handTrigger[VR_HAND_COUNT];
    real32       handCurlIndex[VR_HAND_COUNT];   /* PC VR 0.23: eased finger curl */
    real32       handCurlGrip[VR_HAND_COUNT];
    bool32       handGrip[VR_HAND_COUNT];
    bool32       cinemaPlaced;      /* PC VR 0.17: cutscene / movie screen */
    Uint32       cinemaHintUntilMs; /* PC VR 0.21: "B  skip" hint */
    Uint64       fpsLastCounter;    /* PC VR 0.24: frame-rate readout */
    real32       fpsFrameMs;        /* smoothed frame time */
    real32       fpsTargetHz;       /* the headset's refresh rate */
    /* PC VR 0.32: a once-a-minute performance line in the log */
    Uint64       perfStart, perfLastWaitEnd;
    sdword       perfFrames, perfLate;
    double       perfSumInterval, perfSumBusy, perfMaxBusy, perfSumGpu, perfMaxGpu;
    sdword       perfGpuSamples;
    unsigned int perfQuery[4];
    sdword       perfQueryNext, perfQueryReady;
    bool32       boxFocus;          /* PC VR 0.18: left-trigger focus box */
    bool32       leftFocusActive;   /* PC VR 0.18: left trigger held */
    unsigned int cardTex, cardFbo;  /* PC VR 0.18: cards draw off-screen */
    sdword       cardFboW, cardFboH;
    sdword       winLogW, winLogH;  /* PC VR 0.18: window size/state log */
    Uint32       winLogFlags;
    XrPosef      cinemaPose;
    XrPosef      cinemaSavedPose;
    real32       cinemaSavedWidth;
    bool32       leftFollowPrev;    /* PC VR 0.16: left trigger edge */
    XrPosef      eyePose[VR_EYE_COUNT];
    XrPosef      frameAnchor;       /* anchor pose in use this frame */
    XrSpace      stageSpace;        /* floor reference, when the runtime has one */
    real32       floorY;
    bool32       floorValid;
    /* floating HUD panel (in-game 2D UI) */
    bool32       hudPlaced;
    bool32       hudFollowing;
    bool32       hudLoggedSeeThrough;
    sdword       prevFlickDir;      /* right-stick fleet cycle edge state */
    bool32       prevModifier;      /* left X held: add-to-selection (Shift) */
    real32       zoomAtLimit;       /* seconds the zoom has pushed at its limit */
    bool32       zoomLatched;       /* a flow happened: wait for stick centre */
    real32       scaleSmooth;       /* displayed scale, eased toward the target */
    XrTime       scaleSmoothAt;
    sdword       listHover;         /* ship-list item under the right ray */
    sdword       listScroll;        /* first visible ship-list row */
    real32       listScrollAccum;
    sdword       tabletTab;         /* VR_TAB_* shown on the tablet */
    bool32       tabletTabChosen;   /* the player picked it: don't auto-switch */
    sdword       prevSelectedCount;
    real32       snapPending;       /* radians of 30-degree turn still to play */
    sdword       snapDir;
    XrTime       snapNextAt;
    XrTime       leftClickAt;       /* left stick click: tap pauses, hold focuses */
    bool32       leftClickHeld;
    bool32       leftClickFired;
    rawGlGetIntegerv_t          rawGetIntegerv;
    rawGlGetError_t             rawGetError;
    rawGlGenFramebuffers_t      rawGenFramebuffers;
    rawGlBindFramebuffer_t      rawBindFramebuffer;
    rawGlFramebufferTexture2D_t rawFramebufferTexture2D;
    rawGlBlitFramebuffer_t      rawBlitFramebuffer;
    rawGlDeleteFramebuffers_t   rawDeleteFramebuffers;
    rawGlDisable_t              rawDisable;
    rawGlGetString_t            rawGetString;
#ifndef HW_VR_GL4ES
    rawGlGenRenderbuffers_t        rawGenRenderbuffers;
    rawGlBindRenderbuffer_t        rawBindRenderbuffer;
    rawGlRenderbufferStorage_t     rawRenderbufferStorage;
    rawGlFramebufferRenderbuffer_t rawFramebufferRenderbuffer;
    rawGlDeleteRenderbuffers_t     rawDeleteRenderbuffers;
    rawGlCheckFramebufferStatus_t  rawCheckFramebufferStatus;
    rawGlRenderbufferStorageMultisample_t rawRenderbufferStorageMultisample;
    /* Per-eye render targets at the runtime's recommended size. When
       eyeDirect is FALSE (no FBO support, or setup failed) the eyes fall
       back to rendering through the window, capped at its size. */
    bool32       eyeDirect;
    unsigned int eyeFbo[VR_EYE_COUNT];
    /* PC VR 0.12 desktop mirror: the left eye and the HUD, kept so the
       monitor can show what the headset shows */
    unsigned int mirrorEyeTex, mirrorEyeFbo;
    unsigned int mirrorHudTex, mirrorHudFbo;
    sdword       mirrorEyeW, mirrorEyeH, mirrorHudW, mirrorHudH;
    bool32       mirrorEyeValid, mirrorHudValid;
    /* PC VR 0.12 Steam Frame left d-pad left: tap = next group, hold =
       every combat ship */
    XrAction     groupsAction;
    bool32       prevGroups;
    XrTime       groupsPressTime;
    bool32       groupsHoldDone;
    sdword       lastGroup;
    bool32       cardPointValid[VR_CARD_COUNT];   /* PC VR 0.15: laser dot on cards */
    real32       cardPointX[VR_CARD_COUNT], cardPointY[VR_CARD_COUNT];
    sdword       ordersArmed;       /* Scuttle/Kamikaze waiting for a second tap */
    Uint32       ordersArmedUntilMs;
    sdword       moveToggleStage;   /* 1 A down, 2 latched by a tap */
    XrTime       movePressTime;
    bool32       tabletLooked;      /* the head is facing the tablet */
    real32       tabletFade;        /* 1 solid .. VR_TABLET_FAINT */
    Uint32       noticeUntilMs;     /* "Orders unavailable" shown until */
    char         infoText[96];      /* PC VR 0.19: short info banner */
    char const*  infoTitle;
    bool32       hyperReadyPrev;    /* PC VR 0.22 */
    Uint32       infoUntilMs;
    bool32       infoGood;
    unsigned int eyeDepth[VR_EYE_COUNT];
    /* Optional multisampling: each eye renders into eyeMsaaFbo and is
       resolved into the swapchain image through eyeFbo. eyeSamples is 0 when
       MSAA is off or unavailable. */
    sdword       eyeSamples;
    unsigned int eyeMsaaFbo[VR_EYE_COUNT];
    unsigned int eyeMsaaColor[VR_EYE_COUNT];
    unsigned int eyeMsaaDepth[VR_EYE_COUNT];
#endif
    int64_t      colorFormat;       /* swapchain format, all three chains */
    bool32       srgbWrite;         /* sRGB chain + write conversion off */
} vrstate;

static vrstate vr;

/*-----------------------------------------------------------------------------
    PC VR 0.32: performance log. Once a minute: frames, how many missed the
    headset's deadline, the time the game spent working on each frame (the
    frame interval less the time it sat waiting for the headset), and how
    long the graphics card took to draw both eyes (timer queries, read back
    a few frames late so they never stall).
----------------------------------------------------------------------------*/
typedef void (APIENTRY *vrGenQueries_t)(int n, unsigned int* ids);
typedef void (APIENTRY *vrBeginQuery_t)(unsigned int target, unsigned int id);
typedef void (APIENTRY *vrEndQuery_t)(unsigned int target);
typedef void (APIENTRY *vrGetQueryObjectiv_t)(unsigned int id, unsigned int pname, int* v);
typedef void (APIENTRY *vrGetQueryObjectui64v_t)(unsigned int id, unsigned int pname, unsigned long long* v);
static struct
{
    int tried, ok;
    vrGenQueries_t gen;
    vrBeginQuery_t begin;
    vrEndQuery_t end;
    vrGetQueryObjectiv_t getiv;
    vrGetQueryObjectui64v_t getui64;
} vrPerfGl;
#define VR_GL_TIME_ELAPSED 0x88BF
#define VR_GL_QUERY_RESULT 0x8866
#define VR_GL_QUERY_RESULT_AVAILABLE 0x8867

static bool32 vrPerfGlInit(void)
{
    if (!vrPerfGl.tried)
    {
        vrPerfGl.tried = 1;
        vrPerfGl.gen = (vrGenQueries_t)SDL_GL_GetProcAddress("glGenQueries");
        vrPerfGl.begin = (vrBeginQuery_t)SDL_GL_GetProcAddress("glBeginQuery");
        vrPerfGl.end = (vrEndQuery_t)SDL_GL_GetProcAddress("glEndQuery");
        vrPerfGl.getiv = (vrGetQueryObjectiv_t)SDL_GL_GetProcAddress("glGetQueryObjectiv");
        vrPerfGl.getui64 = (vrGetQueryObjectui64v_t)SDL_GL_GetProcAddress("glGetQueryObjectui64v");
        vrPerfGl.ok = vrPerfGl.gen && vrPerfGl.begin && vrPerfGl.end && vrPerfGl.getiv && vrPerfGl.getui64;
        if (vrPerfGl.ok)
        {
            vrPerfGl.gen(4, vr.perfQuery);
        }
    }
    return vrPerfGl.ok;
}

static void vrPerfGpuBegin(void)
{
    if (!vrPerfGlInit())
    {
        return;
    }
    /* collect the oldest query first, if the card has finished it */
    if (vr.perfQueryReady >= 4)
    {
        unsigned int q = vr.perfQuery[vr.perfQueryNext];
        int available = 0;

        vrPerfGl.getiv(q, VR_GL_QUERY_RESULT_AVAILABLE, &available);
        if (available)
        {
            unsigned long long ns = 0;
            double ms;

            vrPerfGl.getui64(q, VR_GL_QUERY_RESULT, &ns);
            ms = (double)ns / 1.0e6;
            vr.perfSumGpu += ms;
            vr.perfMaxGpu = ms > vr.perfMaxGpu ? ms : vr.perfMaxGpu;
            vr.perfGpuSamples++;
        }
    }
    vrPerfGl.begin(VR_GL_TIME_ELAPSED, vr.perfQuery[vr.perfQueryNext]);
}

static void vrPerfGpuEnd(void)
{
    if (!vrPerfGl.ok)
    {
        return;
    }
    vrPerfGl.end(VR_GL_TIME_ELAPSED);
    vr.perfQueryNext = (vr.perfQueryNext + 1) & 3;
    if (vr.perfQueryReady < 4)
    {
        vr.perfQueryReady++;
    }
}

static void vrPerfFrame(Uint64 waitStart, Uint64 waitEnd, XrDuration period)
{
    double freq = (double)SDL_GetPerformanceFrequency();
    double periodMs = period > 0 ? (double)period / 1.0e6 : 11.1;

    if (vr.perfLastWaitEnd != 0)
    {
        double interval = (double)(waitEnd - vr.perfLastWaitEnd) * 1000.0 / freq;
        double waited = (double)(waitEnd - waitStart) * 1000.0 / freq;
        double busy = interval - waited;

        vr.perfFrames++;
        vr.perfSumInterval += interval;
        vr.perfSumBusy += busy;
        vr.perfMaxBusy = busy > vr.perfMaxBusy ? busy : vr.perfMaxBusy;
        if (interval > periodMs * 1.5)
        {
            vr.perfLate++;
        }
    }
    else
    {
        vr.perfStart = waitEnd;
    }
    vr.perfLastWaitEnd = waitEnd;
    if ((double)(waitEnd - vr.perfStart) / freq >= 60.0 && vr.perfFrames > 0)
    {
        extern udword lodVrDrawn[4];
        double perEye = 2.0 * vr.perfFrames;

        SDL_Log("PERF last %.0f s: %d frames (headset %.1f Hz), %d late (%.1f%%), "
                "frame interval avg %.1f ms, game busy avg %.1f ms max %.1f ms, "
                "GPU both eyes avg %.1f ms max %.1f ms, "
                "ships per eye by detail level 0/1/2/3: %.0f/%.0f/%.0f/%.0f",
                (double)(waitEnd - vr.perfStart) / freq, (int)vr.perfFrames, 1000.0 / periodMs,
                (int)vr.perfLate, 100.0 * vr.perfLate / vr.perfFrames,
                vr.perfSumInterval / vr.perfFrames, vr.perfSumBusy / vr.perfFrames, vr.perfMaxBusy,
                vr.perfGpuSamples > 0 ? vr.perfSumGpu / vr.perfGpuSamples : 0.0, vr.perfMaxGpu,
                lodVrDrawn[0] / perEye, lodVrDrawn[1] / perEye, lodVrDrawn[2] / perEye, lodVrDrawn[3] / perEye);
        memset(lodVrDrawn, 0, sizeof(lodVrDrawn));
        vr.perfStart = waitEnd;
        vr.perfFrames = vr.perfLate = 0;
        vr.perfSumInterval = vr.perfSumBusy = vr.perfMaxBusy = 0.0;
        vr.perfSumGpu = vr.perfMaxGpu = 0.0;
        vr.perfGpuSamples = 0;
    }
}


static void vrLogResult(char const* what, XrResult result)
{
    char buffer[XR_MAX_RESULT_STRING_SIZE] = "";
    if (vr.instance != XR_NULL_HANDLE)
    {
        xrResultToString(vr.instance, result, buffer);
    }
    SDL_Log("VR: %s failed: %s (%d)", what, buffer, (int)result);
}

#define VR_CHECK(what, call)                        \
    {                                               \
        XrResult res_ = (call);                     \
        if (XR_FAILED(res_))                        \
        {                                           \
            vrLogResult(what, res_);                \
            return FALSE;                           \
        }                                           \
    }

#if defined(__ANDROID__)

/*-----------------------------------------------------------------------------
    OpenXR requires the Android loader to know the JavaVM and activity
    before anything else is called.
----------------------------------------------------------------------------*/
static bool32 vrInitLoader(void)
{
    JNIEnv* env = (JNIEnv*)SDL_AndroidGetJNIEnv();
    JavaVM* vm = NULL;
    jobject activity;
    PFN_xrInitializeLoaderKHR initializeLoader = NULL;
    XrLoaderInitInfoAndroidKHR loaderInfo;

    if (env == NULL || (*env)->GetJavaVM(env, &vm) != 0)
    {
        SDL_Log("VR: no JavaVM available");
        return FALSE;
    }
    activity = (jobject)SDL_AndroidGetActivity();
    if (activity == NULL)
    {
        SDL_Log("VR: no activity available");
        return FALSE;
    }

    if (XR_FAILED(xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR",
                                        (PFN_xrVoidFunction*)&initializeLoader))
        || initializeLoader == NULL)
    {
        SDL_Log("VR: xrInitializeLoaderKHR unavailable");
        return FALSE;
    }

    memset(&loaderInfo, 0, sizeof(loaderInfo));
    loaderInfo.type = XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR;
    loaderInfo.applicationVM = vm;
    loaderInfo.applicationContext = (*env)->NewGlobalRef(env, activity);
    VR_CHECK("xrInitializeLoaderKHR", initializeLoader((XrLoaderInitInfoBaseHeaderKHR*)&loaderInfo));
    return TRUE;
}

static bool32 vrCreateInstance(void)
{
    JNIEnv* env = (JNIEnv*)SDL_AndroidGetJNIEnv();
    JavaVM* vm = NULL;
    XrInstanceCreateInfoAndroidKHR androidInfo;
    XrInstanceCreateInfo createInfo;
    static char const* extensions[] = {
        XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME,
        XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME,
    };
    XrSystemGetInfo systemInfo;

    (*env)->GetJavaVM(env, &vm);

    memset(&androidInfo, 0, sizeof(androidInfo));
    androidInfo.type = XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR;
    androidInfo.applicationVM = vm;
    androidInfo.applicationActivity = (*env)->NewGlobalRef(env, (jobject)SDL_AndroidGetActivity());

    memset(&createInfo, 0, sizeof(createInfo));
    createInfo.type = XR_TYPE_INSTANCE_CREATE_INFO;
    createInfo.next = &androidInfo;
    strncpy(createInfo.applicationInfo.applicationName, "Homeworld", XR_MAX_APPLICATION_NAME_SIZE - 1);
    strncpy(createInfo.applicationInfo.engineName, "GoK", XR_MAX_ENGINE_NAME_SIZE - 1);
    createInfo.applicationInfo.applicationVersion = 1;
    createInfo.applicationInfo.apiVersion = XR_API_VERSION_1_0;
    createInfo.enabledExtensionCount = sizeof(extensions) / sizeof(extensions[0]);
    createInfo.enabledExtensionNames = extensions;

    VR_CHECK("xrCreateInstance", xrCreateInstance(&createInfo, &vr.instance));

    memset(&systemInfo, 0, sizeof(systemInfo));
    systemInfo.type = XR_TYPE_SYSTEM_GET_INFO;
    systemInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    VR_CHECK("xrGetSystem", xrGetSystem(vr.instance, &systemInfo, &vr.systemId));

    return TRUE;
}

/*-----------------------------------------------------------------------------
    Find the EGLConfig of the context SDL created (SDL does not expose it,
    but the config id can be queried and matched).
----------------------------------------------------------------------------*/
static EGLConfig vrCurrentEglConfig(EGLDisplay display, EGLContext context)
{
    EGLint configId = 0, count = 0, i;
    EGLConfig configs[256];

    eglQueryContext(display, context, EGL_CONFIG_ID, &configId);
    if (eglGetConfigs(display, configs, 256, &count))
    {
        for (i = 0; i < count; i++)
        {
            EGLint id = 0;
            eglGetConfigAttrib(display, configs[i], EGL_CONFIG_ID, &id);
            if (id == configId)
            {
                return configs[i];
            }
        }
    }
    return NULL;
}

static bool32 vrCreateSession(void)
{
    PFN_xrGetOpenGLESGraphicsRequirementsKHR getRequirements = NULL;
    XrGraphicsRequirementsOpenGLESKHR requirements;
    XrGraphicsBindingOpenGLESAndroidKHR binding;
    XrSessionCreateInfo createInfo;
    XrReferenceSpaceCreateInfo spaceInfo;
    EGLDisplay display = eglGetCurrentDisplay();
    EGLContext context = eglGetCurrentContext();

    if (display == EGL_NO_DISPLAY || context == EGL_NO_CONTEXT)
    {
        SDL_Log("VR: no current EGL context");
        return FALSE;
    }

    /* Mandatory before session creation */
    VR_CHECK("get xrGetOpenGLESGraphicsRequirementsKHR",
             xrGetInstanceProcAddr(vr.instance, "xrGetOpenGLESGraphicsRequirementsKHR",
                                   (PFN_xrVoidFunction*)&getRequirements));
    memset(&requirements, 0, sizeof(requirements));
    requirements.type = XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_ES_KHR;
    VR_CHECK("xrGetOpenGLESGraphicsRequirementsKHR",
             getRequirements(vr.instance, vr.systemId, &requirements));
    SDL_Log("VR: runtime wants GLES %d.%d - %d.%d",
            XR_VERSION_MAJOR(requirements.minApiVersionSupported),
            XR_VERSION_MINOR(requirements.minApiVersionSupported),
            XR_VERSION_MAJOR(requirements.maxApiVersionSupported),
            XR_VERSION_MINOR(requirements.maxApiVersionSupported));

    memset(&binding, 0, sizeof(binding));
    binding.type = XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR;
    binding.display = display;
    binding.config = vrCurrentEglConfig(display, context);
    binding.context = context;

    memset(&createInfo, 0, sizeof(createInfo));
    createInfo.type = XR_TYPE_SESSION_CREATE_INFO;
    createInfo.next = &binding;
    createInfo.systemId = vr.systemId;
    VR_CHECK("xrCreateSession", xrCreateSession(vr.instance, &createInfo, &vr.session));

    memset(&spaceInfo, 0, sizeof(spaceInfo));
    spaceInfo.type = XR_TYPE_REFERENCE_SPACE_CREATE_INFO;
    spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    spaceInfo.poseInReferenceSpace.orientation.w = 1.0f;
    VR_CHECK("xrCreateReferenceSpace", xrCreateReferenceSpace(vr.session, &spaceInfo, &vr.space));

    spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    VR_CHECK("xrCreateReferenceSpace (view)", xrCreateReferenceSpace(vr.session, &spaceInfo, &vr.viewSpace));

    return TRUE;
}

#else /* desktop: OpenGL through WGL (Windows) or GLX (Linux) */

/* The desktop loader needs no initialisation. */
static bool32 vrInitLoader(void)
{
    return TRUE;
}

#define VR_FRAME_EXTENSION "XR_VALVE_frame_controller_interaction"
#define VR_DPAD_EXTENSION  "XR_EXT_dpad_binding"
#define VR_BINDMOD_EXTENSION "XR_KHR_binding_modification"  /* d-pad needs it */

static bool32 vrCreateInstance(void)
{
    XrInstanceCreateInfo createInfo;
    static char const* extensions[4] = {
        XR_KHR_OPENGL_ENABLE_EXTENSION_NAME,
        NULL,
        NULL,
        NULL,
    };
    uint32_t extensionCount = 1;
    XrSystemGetInfo systemInfo;

    /* Optional extensions:
       - Steam Frame controllers have their own layout (a d-pad on the left
         controller, A/B/X/Y on the right); without it SteamVR presents them
         as Touch controllers.
       - D-pad binding lets the Valve Index trackpad act as four buttons. */
    {
        XrExtensionProperties props[64];
        uint32_t count = 0, i;

        for (i = 0; i < 64; i++)
        {
            memset(&props[i], 0, sizeof(props[i]));
            props[i].type = XR_TYPE_EXTENSION_PROPERTIES;
        }
        if (XR_SUCCEEDED(xrEnumerateInstanceExtensionProperties(NULL, 64, &count, props)))
        {
            bool32 dpad = FALSE, bindMod = FALSE;

            for (i = 0; i < count && i < 64; i++)
            {
                if (strcmp(props[i].extensionName, VR_FRAME_EXTENSION) == 0)
                {
                    extensions[extensionCount++] = VR_FRAME_EXTENSION;
                    vr.frameExtension = TRUE;
                    SDL_Log("VR: Steam Frame controller layout available");
                }
                else if (strcmp(props[i].extensionName, VR_DPAD_EXTENSION) == 0)
                {
                    dpad = TRUE;
                }
                else if (strcmp(props[i].extensionName, VR_BINDMOD_EXTENSION) == 0)
                {
                    bindMod = TRUE;
                }
            }
            if (dpad && bindMod)
            {
                extensions[extensionCount++] = VR_BINDMOD_EXTENSION;
                extensions[extensionCount++] = VR_DPAD_EXTENSION;
                vr.dpadExtension = TRUE;
                SDL_Log("VR: trackpad d-pad binding available");
            }
        }
    }

    memset(&createInfo, 0, sizeof(createInfo));
    createInfo.type = XR_TYPE_INSTANCE_CREATE_INFO;
    strncpy(createInfo.applicationInfo.applicationName, "Homeworld", XR_MAX_APPLICATION_NAME_SIZE - 1);
    strncpy(createInfo.applicationInfo.engineName, "GoK", XR_MAX_ENGINE_NAME_SIZE - 1);
    createInfo.applicationInfo.applicationVersion = 1;
    createInfo.applicationInfo.apiVersion = XR_API_VERSION_1_0;
    createInfo.enabledExtensionCount = extensionCount;
    createInfo.enabledExtensionNames = extensions;

    if (extensionCount > 1
        && XR_FAILED(xrCreateInstance(&createInfo, &vr.instance)))
    {
        SDL_Log("VR: instance with optional controller extensions refused; retrying without");
        vr.frameExtension = FALSE;
        vr.dpadExtension = FALSE;
        extensionCount = 1;
        createInfo.enabledExtensionCount = 1;
        vr.instance = XR_NULL_HANDLE;
    }
    if (extensionCount == 1)
    {
        VR_CHECK("xrCreateInstance", xrCreateInstance(&createInfo, &vr.instance));
    }

    memset(&systemInfo, 0, sizeof(systemInfo));
    systemInfo.type = XR_TYPE_SYSTEM_GET_INFO;
    systemInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    VR_CHECK("xrGetSystem", xrGetSystem(vr.instance, &systemInfo, &vr.systemId));

    return TRUE;
}

static bool32 vrCreateSession(void)
{
    PFN_xrGetOpenGLGraphicsRequirementsKHR getRequirements = NULL;
    XrGraphicsRequirementsOpenGLKHR requirements;
    XrSessionCreateInfo createInfo;
    XrReferenceSpaceCreateInfo spaceInfo;
#ifdef _WIN32
    XrGraphicsBindingOpenGLWin32KHR binding;
    HDC dc = wglGetCurrentDC();
    HGLRC context = wglGetCurrentContext();

    if (dc == NULL || context == NULL)
    {
        SDL_Log("VR: no current WGL context");
        return FALSE;
    }
#else
    XrGraphicsBindingOpenGLXlibKHR binding;
    Display* display = glXGetCurrentDisplay();
    GLXContext context = glXGetCurrentContext();
    GLXDrawable drawable = glXGetCurrentDrawable();
    GLXFBConfig* configs = NULL;
    XVisualInfo* visual = NULL;
    int configId = 0, configCount = 0;
    int configAttribs[] = { GLX_FBCONFIG_ID, 0, None };

    if (display == NULL || context == NULL)
    {
        SDL_Log("VR: no current GLX context");
        return FALSE;
    }
    /* SDL does not expose the FBConfig; recover it from the context */
    glXQueryContext(display, context, GLX_FBCONFIG_ID, &configId);
    configAttribs[1] = configId;
    configs = glXChooseFBConfig(display, DefaultScreen(display), configAttribs, &configCount);
    if (configs == NULL || configCount < 1)
    {
        SDL_Log("VR: cannot find the GLX FBConfig of the current context");
        return FALSE;
    }
    visual = glXGetVisualFromFBConfig(display, configs[0]);
#endif

    /* Mandatory before session creation */
    VR_CHECK("get xrGetOpenGLGraphicsRequirementsKHR",
             xrGetInstanceProcAddr(vr.instance, "xrGetOpenGLGraphicsRequirementsKHR",
                                   (PFN_xrVoidFunction*)&getRequirements));
    memset(&requirements, 0, sizeof(requirements));
    requirements.type = XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_KHR;
    VR_CHECK("xrGetOpenGLGraphicsRequirementsKHR",
             getRequirements(vr.instance, vr.systemId, &requirements));
    SDL_Log("VR: runtime wants GL %d.%d - %d.%d",
            XR_VERSION_MAJOR(requirements.minApiVersionSupported),
            XR_VERSION_MINOR(requirements.minApiVersionSupported),
            XR_VERSION_MAJOR(requirements.maxApiVersionSupported),
            XR_VERSION_MINOR(requirements.maxApiVersionSupported));

    memset(&binding, 0, sizeof(binding));
#ifdef _WIN32
    binding.type = XR_TYPE_GRAPHICS_BINDING_OPENGL_WIN32_KHR;
    binding.hDC = dc;
    binding.hGLRC = context;
#else
    binding.type = XR_TYPE_GRAPHICS_BINDING_OPENGL_XLIB_KHR;
    binding.xDisplay = display;
    binding.visualid = visual != NULL ? (uint32_t)visual->visualid : 0;
    binding.glxFBConfig = configs[0];
    binding.glxDrawable = drawable;
    binding.glxContext = context;
    if (visual != NULL)
    {
        XFree(visual);
    }
    XFree(configs);
#endif

    memset(&createInfo, 0, sizeof(createInfo));
    createInfo.type = XR_TYPE_SESSION_CREATE_INFO;
    createInfo.next = &binding;
    createInfo.systemId = vr.systemId;
    VR_CHECK("xrCreateSession", xrCreateSession(vr.instance, &createInfo, &vr.session));

    memset(&spaceInfo, 0, sizeof(spaceInfo));
    spaceInfo.type = XR_TYPE_REFERENCE_SPACE_CREATE_INFO;
    spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    spaceInfo.poseInReferenceSpace.orientation.w = 1.0f;
    VR_CHECK("xrCreateReferenceSpace", xrCreateReferenceSpace(vr.session, &spaceInfo, &vr.space));

    spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    VR_CHECK("xrCreateReferenceSpace (view)", xrCreateReferenceSpace(vr.session, &spaceInfo, &vr.viewSpace));

    return TRUE;
}

#endif /* platform session setup */

/* v rotated by quaternion q */
static void vrQuatRotate(XrQuaternionf q, XrVector3f v, XrVector3f* out)
{
    XrVector3f t = {2.0f * (q.y * v.z - q.z * v.y),
                    2.0f * (q.z * v.x - q.x * v.z),
                    2.0f * (q.x * v.y - q.y * v.x)};
    XrVector3f c = {q.y * t.z - q.z * t.y,
                    q.z * t.x - q.x * t.z,
                    q.x * t.y - q.y * t.x};

    out->x = v.x + q.w * t.x + c.x;
    out->y = v.y + q.w * t.y + c.y;
    out->z = v.z + q.w * t.z + c.z;
}

static bool32 vrCreateSwapchain(void)
{
    int64_t formats[256];
    uint32_t formatCount = 0, i;
    int64_t chosen = 0, wanted;
    XrSwapchainCreateInfo createInfo;

    /* Two-call idiom: get the count first, then fetch (capped) */
    VR_CHECK("xrEnumerateSwapchainFormats (count)",
             xrEnumerateSwapchainFormats(vr.session, 0, &formatCount, NULL));
    if (formatCount > 256)
    {
        formatCount = 256;
    }
    VR_CHECK("xrEnumerateSwapchainFormats",
             xrEnumerateSwapchainFormats(vr.session, formatCount, &formatCount, formats));

    /* The game's pixels are already display-referred, so the swapchain has to
       say so - see vrConfigureColorSpace. Without the write-control extension
       an sRGB chain would double-darken instead, so fall back to linear. */
    wanted = vr.srgbWrite ? GL_SRGB8_ALPHA8 : GL_RGBA8;
    for (i = 0; i < formatCount; i++)
    {
        if (formats[i] == wanted)
        {
            chosen = formats[i];
            break;
        }
    }
    if (chosen == 0 && vr.srgbWrite)
    {
        /* The runtime does not offer sRGB after all. The disabled write
           conversion is a no-op against a linear target, so nothing needs
           undoing beyond the bookkeeping. */
        for (i = 0; i < formatCount; i++)
        {
            if (formats[i] == GL_RGBA8)
            {
                chosen = formats[i];
                break;
            }
        }
        if (chosen != 0)
        {
            vr.srgbWrite = FALSE;
            SDL_Log("VR: no sRGB swapchain format offered, falling back to linear");
        }
    }
    if (chosen == 0 && formatCount > 0)
    {
        chosen = formats[0];
        SDL_Log("VR: preferred swapchain format unavailable, using 0x%x", (unsigned)chosen);
    }
    vr.colorFormat = chosen;

    memset(&createInfo, 0, sizeof(createInfo));
    createInfo.type = XR_TYPE_SWAPCHAIN_CREATE_INFO;
    createInfo.usageFlags = XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    createInfo.format = chosen;
    createInfo.sampleCount = 1;
    createInfo.width = vr.width;
    createInfo.height = vr.height;
    createInfo.faceCount = 1;
    createInfo.arraySize = 1;
    createInfo.mipCount = 1;
    VR_CHECK("xrCreateSwapchain", xrCreateSwapchain(vr.session, &createInfo, &vr.swapchain));

    for (i = 0; i < VR_MAX_SWAPCHAIN_IMAGES; i++)
    {
        vr.images[i].type = VR_TYPE_SWAPCHAIN_IMAGE;
    }
    VR_CHECK("xrEnumerateSwapchainImages",
             xrEnumerateSwapchainImages(vr.swapchain, VR_MAX_SWAPCHAIN_IMAGES, &vr.imageCount,
                                        (XrSwapchainImageBaseHeader*)vr.images));
    SDL_Log("VR: swapchain %dx%d with %u images", (int)vr.width, (int)vr.height, vr.imageCount);
    return TRUE;
}

#if defined(__ANDROID__)
static bool32 vrLoadRawGles(void)
{
    void* handle = dlopen("libGLESv2.so", RTLD_NOW | RTLD_GLOBAL);

    if (handle == NULL)
    {
        SDL_Log("VR: cannot dlopen libGLESv2.so: %s", dlerror());
        return FALSE;
    }
    vr.rawGetIntegerv = (rawGlGetIntegerv_t)dlsym(handle, "glGetIntegerv");
    vr.rawGetError = (rawGlGetError_t)dlsym(handle, "glGetError");
    vr.rawGenFramebuffers = (rawGlGenFramebuffers_t)dlsym(handle, "glGenFramebuffers");
    vr.rawBindFramebuffer = (rawGlBindFramebuffer_t)dlsym(handle, "glBindFramebuffer");
    vr.rawFramebufferTexture2D = (rawGlFramebufferTexture2D_t)dlsym(handle, "glFramebufferTexture2D");
    vr.rawBlitFramebuffer = (rawGlBlitFramebuffer_t)dlsym(handle, "glBlitFramebuffer");
    vr.rawDeleteFramebuffers = (rawGlDeleteFramebuffers_t)dlsym(handle, "glDeleteFramebuffers");
    if (!vr.rawGetIntegerv || !vr.rawGetError || !vr.rawGenFramebuffers || !vr.rawBindFramebuffer
        || !vr.rawFramebufferTexture2D || !vr.rawBlitFramebuffer || !vr.rawDeleteFramebuffers)
    {
        SDL_Log("VR: missing GLES symbols");
        return FALSE;
    }
    /* Only needed to turn the sRGB write conversion off; absence costs
       colour accuracy, not the session, so it must not fail the init. */
    vr.rawDisable = (rawGlDisable_t)dlsym(handle, "glDisable");
    vr.rawGetString = (rawGlGetString_t)dlsym(handle, "glGetString");
    return TRUE;
}
#else
/* Desktop: no gl4es in the way, so these are simply the context's own GL
   entry points. glBlitFramebuffer and friends are GL 3.0, which opengl32.dll
   does not export, so they come through the driver like any extension. */
static bool32 vrLoadRawGles(void)
{
    vr.rawGetIntegerv = (rawGlGetIntegerv_t)SDL_GL_GetProcAddress("glGetIntegerv");
    vr.rawGetError = (rawGlGetError_t)SDL_GL_GetProcAddress("glGetError");
    vr.rawGenFramebuffers = (rawGlGenFramebuffers_t)SDL_GL_GetProcAddress("glGenFramebuffers");
    vr.rawBindFramebuffer = (rawGlBindFramebuffer_t)SDL_GL_GetProcAddress("glBindFramebuffer");
    vr.rawFramebufferTexture2D = (rawGlFramebufferTexture2D_t)SDL_GL_GetProcAddress("glFramebufferTexture2D");
    vr.rawBlitFramebuffer = (rawGlBlitFramebuffer_t)SDL_GL_GetProcAddress("glBlitFramebuffer");
    vr.rawDeleteFramebuffers = (rawGlDeleteFramebuffers_t)SDL_GL_GetProcAddress("glDeleteFramebuffers");
    if (!vr.rawGetIntegerv || !vr.rawGetError || !vr.rawGenFramebuffers || !vr.rawBindFramebuffer
        || !vr.rawFramebufferTexture2D || !vr.rawBlitFramebuffer || !vr.rawDeleteFramebuffers)
    {
        SDL_Log("VR: the GL driver lacks framebuffer objects (GL 3.0)");
        return FALSE;
    }
    vr.rawDisable = (rawGlDisable_t)SDL_GL_GetProcAddress("glDisable");
    vr.rawGetString = (rawGlGetString_t)SDL_GL_GetProcAddress("glGetString");
    /* optional: without them the eyes render through the window instead */
    vr.rawGenRenderbuffers = (rawGlGenRenderbuffers_t)SDL_GL_GetProcAddress("glGenRenderbuffers");
    vr.rawBindRenderbuffer = (rawGlBindRenderbuffer_t)SDL_GL_GetProcAddress("glBindRenderbuffer");
    vr.rawRenderbufferStorage = (rawGlRenderbufferStorage_t)SDL_GL_GetProcAddress("glRenderbufferStorage");
    vr.rawFramebufferRenderbuffer = (rawGlFramebufferRenderbuffer_t)SDL_GL_GetProcAddress("glFramebufferRenderbuffer");
    vr.rawDeleteRenderbuffers = (rawGlDeleteRenderbuffers_t)SDL_GL_GetProcAddress("glDeleteRenderbuffers");
    vr.rawCheckFramebufferStatus = (rawGlCheckFramebufferStatus_t)SDL_GL_GetProcAddress("glCheckFramebufferStatus");
    vr.rawRenderbufferStorageMultisample = (rawGlRenderbufferStorageMultisample_t)
        SDL_GL_GetProcAddress("glRenderbufferStorageMultisample");
    return TRUE;
}
#endif

/*-----------------------------------------------------------------------------
    Name        : vrConfigureColorSpace
    Description : Decide what colour space the swapchains live in, and stop
                  the driver from re-encoding what the game writes.

        The compositor reads a swapchain according to the format it was
        created with. A linear format (GL_RGBA8) declares "these are linear
        light values", so the runtime gamma-encodes them on the way to the
        display. But this engine is from 1999: its colours are already
        display-referred, so that encode is a second one, and it lifts every
        midtone. Measured on a Quest 3, a hull side that the shader put at
        0.19 reached the panel at 0.45 - which flattens the sunlit/shadowed
        split the whole art direction rests on.

        The fix is to declare the truth, GL_SRGB8_ALPHA8, so the compositor
        decodes before re-encoding and the two cancel. GLES 3.0 then wants to
        convert on *write* into such a target - also wrong for us, for the
        same reason - and EXT_sRGB_write_control is what turns that off. The
        conversion also applies to glBlitFramebuffer, which is how every one
        of our passes reaches its swapchain, so this is not optional.

        No extension means no way to suppress the write conversion, so we
        stay on the linear format: washed out beats double-dark.
    Inputs      : none (requires a current GL context)
    Outputs     : sets vr.srgbWrite, disables GL_FRAMEBUFFER_SRGB
    Return      : void
----------------------------------------------------------------------------*/
static void vrConfigureColorSpace(void)
{
    unsigned char const* extensions;

    vr.srgbWrite = FALSE;
    if (vr.rawDisable == NULL || vr.rawGetString == NULL)
    {
        SDL_Log("VR: no glDisable/glGetString, keeping the linear swapchain");
        return;
    }
    extensions = vr.rawGetString(VR_GL_EXTENSIONS);
    /* ES needs EXT_sRGB_write_control to switch the write conversion off.
       Desktop GL has always had the switch (GL_FRAMEBUFFER_SRGB, off by
       default) via ARB/EXT_framebuffer_sRGB. */
    if (extensions == NULL
        || (strstr((char const*)extensions, "GL_EXT_sRGB_write_control") == NULL
            && strstr((char const*)extensions, "GL_ARB_framebuffer_sRGB") == NULL
            && strstr((char const*)extensions, "GL_EXT_framebuffer_sRGB") == NULL))
    {
        SDL_Log("VR: no EXT_sRGB_write_control, keeping the linear swapchain "
                "(midtones will read bright)");
        return;
    }

    /* Enabled by default on an ES 3.0 context - the extension exists purely
       to let us switch it off. */
    vr.rawDisable(VR_GL_FRAMEBUFFER_SRGB);
    vr.srgbWrite = TRUE;
    SDL_Log("VR: sRGB swapchains, write conversion off");
}

/*-----------------------------------------------------------------------------
    Touch controller input: aim ray + trigger/buttons, mapped onto the
    virtual screen as mouse input.
----------------------------------------------------------------------------*/
/* PC VR 0.34: per-controller default layouts. These are only SteamVR's
   starting point - players can rebind every action in SteamVR (Settings ->
   Controllers -> Manage Controller Bindings), and the tablet's Help tab and
   controller cards read back whatever is actually bound. */
struct vrprofilebinding { XrAction* action; char const* path; };

#define VR_COMMON_BINDINGS(trigger)                                         \
    { &vr.aimAction,        "/user/hand/left/input/aim/pose" },             \
    { &vr.aimAction,        "/user/hand/right/input/aim/pose" },            \
    { &vr.selectAction,     "/user/hand/left/input/" trigger },             \
    { &vr.selectAction,     "/user/hand/right/input/" trigger },            \
    { &vr.gripPoseAction,   "/user/hand/left/input/grip/pose" },            \
    { &vr.gripPoseAction,   "/user/hand/right/input/grip/pose" },           \
    { &vr.hapticAction,     "/user/hand/left/output/haptic" },              \
    { &vr.hapticAction,     "/user/hand/right/output/haptic" }

static bool32 vrSuggestProfile(char const* profile,
                               struct vrprofilebinding const* list, uword count)
{
    XrActionSuggestedBinding bindings[48];
    XrInteractionProfileSuggestedBinding suggested;
    uword j;

    if (count > sizeof(bindings) / sizeof(bindings[0]))
    {
        SDL_Log("VR: %u bindings for %s exceeds capacity", (unsigned)count, profile);
        return FALSE;
    }
    for (j = 0; j < count; j++)
    {
        bindings[j].action = *list[j].action;
        if (XR_FAILED(xrStringToPath(vr.instance, list[j].path, &bindings[j].binding)))
        {
            SDL_Log("VR: bad binding path %s", list[j].path);
            return FALSE;
        }
    }
    memset(&suggested, 0, sizeof(suggested));
    suggested.type = XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING;
    if (XR_FAILED(xrStringToPath(vr.instance, profile, &suggested.interactionProfile)))
    {
        return FALSE;
    }
    suggested.countSuggestedBindings = (uint32_t)count;
    suggested.suggestedBindings = bindings;
    if (XR_FAILED(xrSuggestInteractionProfileBindings(vr.instance, &suggested)))
    {
        SDL_Log("VR: bindings for %s rejected", profile);
        return FALSE;
    }
    SDL_Log("VR: bindings for %s suggested (%u)", profile, (unsigned)count);
    return TRUE;
}

static bool32 vrCreateActions(void)
{
    XrActionSetCreateInfo setInfo;
    XrActionCreateInfo actionInfo;
    XrInteractionProfileSuggestedBinding suggested;
    XrSessionActionSetsAttachInfo attachInfo;
    XrActionSpaceCreateInfo spaceInfo;
    XrPath profilePath;
    uword i;

    xrStringToPath(vr.instance, "/user/hand/left", &vr.handPath[VR_HAND_LEFT]);
    xrStringToPath(vr.instance, "/user/hand/right", &vr.handPath[VR_HAND_RIGHT]);

    memset(&setInfo, 0, sizeof(setInfo));
    setInfo.type = XR_TYPE_ACTION_SET_CREATE_INFO;
    strcpy(setInfo.actionSetName, "gameplay");
    strcpy(setInfo.localizedActionSetName, "Gameplay");
    VR_CHECK("xrCreateActionSet", xrCreateActionSet(vr.instance, &setInfo, &vr.actionSet));

    memset(&actionInfo, 0, sizeof(actionInfo));
    actionInfo.type = XR_TYPE_ACTION_CREATE_INFO;
    actionInfo.countSubactionPaths = VR_HAND_COUNT;
    actionInfo.subactionPaths = vr.handPath;

    actionInfo.actionType = XR_ACTION_TYPE_POSE_INPUT;
    strcpy(actionInfo.actionName, "aim");
    strcpy(actionInfo.localizedActionName, "Aim");
    VR_CHECK("xrCreateAction aim", xrCreateAction(vr.actionSet, &actionInfo, &vr.aimAction));

    actionInfo.actionType = XR_ACTION_TYPE_BOOLEAN_INPUT;
    strcpy(actionInfo.actionName, "select");
    strcpy(actionInfo.localizedActionName, "Select / laser trigger");
    VR_CHECK("xrCreateAction select", xrCreateAction(vr.actionSet, &actionInfo, &vr.selectAction));

    strcpy(actionInfo.actionName, "context_menu");
    strcpy(actionInfo.localizedActionName, "Move / smart order");
    VR_CHECK("xrCreateAction context", xrCreateAction(vr.actionSet, &actionInfo, &vr.contextAction));

    strcpy(actionInfo.actionName, "back");
    strcpy(actionInfo.localizedActionName, "Cancel / back / skip cutscene / game menu");
    VR_CHECK("xrCreateAction back", xrCreateAction(vr.actionSet, &actionInfo, &vr.backAction));

    strcpy(actionInfo.actionName, "stick_click");
    strcpy(actionInfo.localizedActionName, "Stick click: follow, focus (left tap: pause)");
    VR_CHECK("xrCreateAction stick_click", xrCreateAction(vr.actionSet, &actionInfo, &vr.stickClickAction));

    strcpy(actionInfo.actionName, "grip");
    strcpy(actionInfo.localizedActionName, "Add to selection (right hand, hold)");
    VR_CHECK("xrCreateAction grip", xrCreateAction(vr.actionSet, &actionInfo, &vr.gripAction));

    strcpy(actionInfo.actionName, "pause");
    strcpy(actionInfo.localizedActionName, "Pause");
    VR_CHECK("xrCreateAction pause", xrCreateAction(vr.actionSet, &actionInfo, &vr.pauseAction));

    strcpy(actionInfo.actionName, "undo");
    strcpy(actionInfo.localizedActionName, "Special ability");
    VR_CHECK("xrCreateAction undo", xrCreateAction(vr.actionSet, &actionInfo, &vr.undoAction));

    strcpy(actionInfo.actionName, "view_mode");
    strcpy(actionInfo.localizedActionName, "Sensor view");
    VR_CHECK("xrCreateAction view_mode", xrCreateAction(vr.actionSet, &actionInfo, &vr.viewModeAction));

    strcpy(actionInfo.actionName, "attack");
    strcpy(actionInfo.localizedActionName, "Attack (hold for attack box)");
    VR_CHECK("xrCreateAction attack", xrCreateAction(vr.actionSet, &actionInfo, &vr.attackAction));

    strcpy(actionInfo.actionName, "guard");
    strcpy(actionInfo.localizedActionName, "Guard (hold for guard box)");
    VR_CHECK("xrCreateAction guard", xrCreateAction(vr.actionSet, &actionInfo, &vr.guardAction));

    strcpy(actionInfo.actionName, "groups");
    strcpy(actionInfo.localizedActionName, "Next group (hold: all combat ships)");
    VR_CHECK("xrCreateAction groups", xrCreateAction(vr.actionSet, &actionInfo, &vr.groupsAction));

    actionInfo.actionType = XR_ACTION_TYPE_VECTOR2F_INPUT;
    strcpy(actionInfo.actionName, "thumbstick");
    strcpy(actionInfo.localizedActionName, "Thumbstick: move, turn, zoom");
    VR_CHECK("xrCreateAction thumbstick", xrCreateAction(vr.actionSet, &actionInfo, &vr.stickAction));

    actionInfo.actionType = XR_ACTION_TYPE_POSE_INPUT;
    strcpy(actionInfo.actionName, "grip_pose");
    strcpy(actionInfo.localizedActionName, "Grip pose");
    VR_CHECK("xrCreateAction grip_pose", xrCreateAction(vr.actionSet, &actionInfo, &vr.gripPoseAction));

    actionInfo.actionType = XR_ACTION_TYPE_VIBRATION_OUTPUT;
    strcpy(actionInfo.actionName, "haptic");
    strcpy(actionInfo.localizedActionName, "Haptic feedback");
    VR_CHECK("xrCreateAction haptic", xrCreateAction(vr.actionSet, &actionInfo, &vr.hapticAction));

    /* Quest / Touch: right A orders, B cancels; left X sensor view, left Y
       attack, left grip guard, left menu the game menu. Required: every
       runtime knows it. */
    {
        static struct vrprofilebinding const touch[] = {
            VR_COMMON_BINDINGS("trigger/value"),
            { &vr.viewModeAction,   "/user/hand/left/input/x/click" },
            { &vr.attackAction,     "/user/hand/left/input/y/click" },
            { &vr.backAction,       "/user/hand/left/input/menu/click" },
            { &vr.contextAction,    "/user/hand/right/input/a/click" },
            { &vr.backAction,       "/user/hand/right/input/b/click" },
            { &vr.stickAction,      "/user/hand/left/input/thumbstick" },
            { &vr.stickAction,      "/user/hand/right/input/thumbstick" },
            { &vr.stickClickAction, "/user/hand/left/input/thumbstick/click" },
            { &vr.stickClickAction, "/user/hand/right/input/thumbstick/click" },
            { &vr.gripAction,       "/user/hand/left/input/squeeze/value" },
            { &vr.gripAction,       "/user/hand/right/input/squeeze/value" },
            { &vr.guardAction,      "/user/hand/left/input/squeeze/value" },  /* 0.34.1 */
        };

        if (!vrSuggestProfile("/interaction_profiles/oculus/touch_controller",
                              touch, (uword)(sizeof(touch) / sizeof(touch[0]))))
        {
            SDL_Log("VR: xrSuggestInteractionProfileBindings failed for Touch");
            return FALSE;
        }
    }

#ifndef HW_VR_GL4ES
    /* Valve Index: as Touch, with the left trackpad as a four-way pad
       (pause, special, groups, game menu) and a firm squeeze of the right
       trackpad for guard. Without the d-pad extension a firm press of the
       left trackpad is the game menu. */
    {
        static struct vrprofilebinding const index[] = {
            VR_COMMON_BINDINGS("trigger/value"),
            { &vr.viewModeAction,   "/user/hand/left/input/a/click" },
            { &vr.attackAction,     "/user/hand/left/input/b/click" },
            { &vr.contextAction,    "/user/hand/right/input/a/click" },
            { &vr.backAction,       "/user/hand/right/input/b/click" },
            { &vr.stickAction,      "/user/hand/left/input/thumbstick" },
            { &vr.stickAction,      "/user/hand/right/input/thumbstick" },
            { &vr.stickClickAction, "/user/hand/left/input/thumbstick/click" },
            { &vr.stickClickAction, "/user/hand/right/input/thumbstick/click" },
            { &vr.gripAction,       "/user/hand/left/input/squeeze/value" },
            { &vr.gripAction,       "/user/hand/right/input/squeeze/value" },
            { &vr.guardAction,      "/user/hand/right/input/trackpad/force" },
        };
        static struct vrprofilebinding const indexDpad[] = {
            { &vr.pauseAction,      "/user/hand/left/input/trackpad/dpad_up" },
            { &vr.undoAction,       "/user/hand/left/input/trackpad/dpad_down" },
            { &vr.groupsAction,     "/user/hand/left/input/trackpad/dpad_left" },
            { &vr.backAction,       "/user/hand/left/input/trackpad/dpad_right" },
        };
        static struct vrprofilebinding const indexPress[] = {
            { &vr.backAction,       "/user/hand/left/input/trackpad/force" },
        };
        struct vrprofilebinding list[40];
        uword n = (uword)(sizeof(index) / sizeof(index[0])), k;
        bool32 done = FALSE;

        memcpy(list, index, sizeof(index));
        if (vr.dpadExtension)
        {
            for (k = 0; k < sizeof(indexDpad) / sizeof(indexDpad[0]); k++)
            {
                list[n + k] = indexDpad[k];
            }
            done = vrSuggestProfile("/interaction_profiles/valve/index_controller",
                                    list, n + k);
        }
        if (!done)
        {
            for (k = 0; k < sizeof(indexPress) / sizeof(indexPress[0]); k++)
            {
                list[n + k] = indexPress[k];
            }
            done = vrSuggestProfile("/interaction_profiles/valve/index_controller",
                                    list, n + k);
        }
        if (!done)
        {
            SDL_Log("VR: Index bindings rejected; relying on Touch remapping");
        }
    }
#endif

#ifndef HW_VR_GL4ES
    /* Older and simpler controllers. Without ABXY buttons the trackpad or
       stick click stands in for A (order) and the menu button for B/Y. The
       runtime picks whichever profile matches the controllers in use, and
       logs which one it picked (see vrLogInteractionProfiles). */
    {
        /* Vive wands: trackpads steer, the left pad's click pauses (held:
           focus), left grip the sensor view; the right pad orders. */
        static struct vrprofilebinding const vive[] = {
            VR_COMMON_BINDINGS("trigger/value"),
            { &vr.stickAction,      "/user/hand/left/input/trackpad" },
            { &vr.stickAction,      "/user/hand/right/input/trackpad" },
            { &vr.stickClickAction, "/user/hand/left/input/trackpad/click" },
            { &vr.viewModeAction,   "/user/hand/left/input/squeeze/click" },
            { &vr.backAction,       "/user/hand/left/input/menu/click" },
            { &vr.contextAction,    "/user/hand/right/input/trackpad/click" },
            { &vr.backAction,       "/user/hand/right/input/menu/click" },
            { &vr.gripAction,       "/user/hand/right/input/squeeze/click" },
        };
        /* Windows Mixed Reality: sticks steer, the left trackpad is the
           sensor view and the left grip attack; the right trackpad orders. */
        static struct vrprofilebinding const wmr[] = {
            VR_COMMON_BINDINGS("trigger/value"),
            { &vr.stickAction,      "/user/hand/left/input/thumbstick" },
            { &vr.stickAction,      "/user/hand/right/input/thumbstick" },
            { &vr.stickClickAction, "/user/hand/left/input/thumbstick/click" },
            { &vr.stickClickAction, "/user/hand/right/input/thumbstick/click" },
            { &vr.viewModeAction,   "/user/hand/left/input/trackpad/click" },
            { &vr.attackAction,     "/user/hand/left/input/squeeze/click" },
            { &vr.backAction,       "/user/hand/left/input/menu/click" },
            { &vr.contextAction,    "/user/hand/right/input/trackpad/click" },
            { &vr.backAction,       "/user/hand/right/input/menu/click" },
            { &vr.gripAction,       "/user/hand/right/input/squeeze/click" },
        };
        static struct vrprofilebinding const simple[] = {
            VR_COMMON_BINDINGS("select/click"),
            { &vr.backAction,       "/user/hand/left/input/menu/click" },
            { &vr.backAction,       "/user/hand/right/input/menu/click" },
        };
        struct { char const* profile; struct vrprofilebinding const* list; uword count; } extra[] = {
            { "/interaction_profiles/htc/vive_controller", vive,
              (uword)(sizeof(vive) / sizeof(vive[0])) },
            { "/interaction_profiles/microsoft/motion_controller", wmr,
              (uword)(sizeof(wmr) / sizeof(wmr[0])) },
            { "/interaction_profiles/khr/simple_controller", simple,
              (uword)(sizeof(simple) / sizeof(simple[0])) },
        };
        /* Steam Frame (native layout). Left d-pad: up pause, down special
           ability, left next group, right (or View) game menu. Right: A
           move, B cancel, X attack, Y sensor view, shoulder guard. */
        static struct vrprofilebinding const frame[] = {
            { &vr.aimAction,        "/user/hand/left/input/aim/pose" },
            { &vr.aimAction,        "/user/hand/right/input/aim/pose" },
            { &vr.selectAction,     "/user/hand/left/input/trigger/value" },
            { &vr.selectAction,     "/user/hand/right/input/trigger/value" },
            { &vr.groupsAction,     "/user/hand/left/input/dpad_left/click" },
            { &vr.contextAction,    "/user/hand/right/input/a/click" },
            { &vr.backAction,       "/user/hand/left/input/dpad_right/click" },
            { &vr.backAction,       "/user/hand/left/input/view/click" },
            { &vr.backAction,       "/user/hand/right/input/b/click" },
            { &vr.pauseAction,      "/user/hand/left/input/dpad_up/click" },
            { &vr.undoAction,       "/user/hand/left/input/dpad_down/click" },
            { &vr.viewModeAction,   "/user/hand/right/input/y/click" },
            { &vr.attackAction,     "/user/hand/right/input/x/click" },
            { &vr.stickAction,      "/user/hand/left/input/thumbstick" },
            { &vr.stickAction,      "/user/hand/right/input/thumbstick" },
            { &vr.stickClickAction, "/user/hand/left/input/thumbstick/click" },
            { &vr.stickClickAction, "/user/hand/right/input/thumbstick/click" },
            { &vr.gripAction,       "/user/hand/left/input/squeeze/value" },
            { &vr.gripAction,       "/user/hand/right/input/squeeze/value" },
            { &vr.gripPoseAction,   "/user/hand/left/input/grip/pose" },
            { &vr.gripPoseAction,   "/user/hand/right/input/grip/pose" },
            { &vr.hapticAction,     "/user/hand/left/output/haptic" },
            { &vr.hapticAction,     "/user/hand/right/output/haptic" },
        };
        uword e, j;

        if (vr.frameExtension)
        {
            XrActionSuggestedBinding list[32];
            uword n = (uword)(sizeof(frame) / sizeof(frame[0]));

            for (j = 0; j < n; j++)
            {
                list[j].action = *frame[j].action;
                xrStringToPath(vr.instance, frame[j].path, &list[j].binding);
            }
            xrStringToPath(vr.instance, "/interaction_profiles/valve/frame_controller_valve",
                           &profilePath);
            memset(&suggested, 0, sizeof(suggested));
            suggested.type = XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING;
            suggested.interactionProfile = profilePath;
            suggested.suggestedBindings = list;
            /* PC VR 0.20: guard on the right shoulder button. The exact input
               name is not documented here, so try the likely ones in turn; a
               refused name must not cost the rest of the layout. */
            {
                static char const* const shoulder[] = {
                    "/user/hand/right/input/shoulder/click",
                    "/user/hand/right/input/shoulder/value",
                    "/user/hand/right/input/bumper/click",
                    "/user/hand/right/input/bumper/value",
                };
                uword sh;
                bool32 accepted = FALSE;

                for (sh = 0; sh < sizeof(shoulder) / sizeof(shoulder[0]) && !accepted; sh++)
                {
                    list[n].action = vr.guardAction;
                    xrStringToPath(vr.instance, shoulder[sh], &list[n].binding);
                    suggested.countSuggestedBindings = n + 1;
                    if (XR_SUCCEEDED(xrSuggestInteractionProfileBindings(vr.instance, &suggested)))
                    {
                        accepted = TRUE;
                        SDL_Log("VR: Steam Frame guard bound to %s", shoulder[sh]);
                    }
                    else
                    {
                        SDL_Log("VR: Steam Frame refused %s for guard", shoulder[sh]);
                    }
                }
                if (accepted)
                {
                    goto frameBindingsDone;
                }
                SDL_Log("VR: no shoulder button for guard; guard stays on the tablet");
            }
            suggested.countSuggestedBindings = n;
            if (XR_FAILED(xrSuggestInteractionProfileBindings(vr.instance, &suggested)))
            {
                /* PC VR 0.11: right X is new; if the runtime does not know
                   it, keep the rest of the layout (attack falls back to a
                   held B) rather than losing the whole profile */
                uword k = 0;

                for (j = 0; j < n; j++)
                {
                    if (frame[j].action != &vr.attackAction)
                    {
                        list[k++] = list[j];
                    }
                }
                suggested.countSuggestedBindings = k;
                SDL_Log("VR: Steam Frame right X refused; retrying without it");
            }
            else
            {
                suggested.countSuggestedBindings = 0;
            }
            if (suggested.countSuggestedBindings != 0
                && XR_FAILED(xrSuggestInteractionProfileBindings(vr.instance, &suggested)))
            {
                SDL_Log("VR: Steam Frame bindings rejected; using Touch layout");
            }
            else
            {
                SDL_Log("VR: Steam Frame bindings suggested");
            }
frameBindingsDone:
            ;
        }

        for (e = 0; e < sizeof(extra) / sizeof(extra[0]); e++)
        {
            vrSuggestProfile(extra[e].profile, extra[e].list, extra[e].count);
        }
    }
#endif

    memset(&attachInfo, 0, sizeof(attachInfo));
    attachInfo.type = XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO;
    attachInfo.countActionSets = 1;
    attachInfo.actionSets = &vr.actionSet;
    VR_CHECK("xrAttachSessionActionSets", xrAttachSessionActionSets(vr.session, &attachInfo));

    memset(&spaceInfo, 0, sizeof(spaceInfo));
    spaceInfo.type = XR_TYPE_ACTION_SPACE_CREATE_INFO;
    spaceInfo.action = vr.aimAction;
    spaceInfo.poseInActionSpace.orientation.w = 1.0f;
    for (i = 0; i < VR_HAND_COUNT; i++)
    {
        spaceInfo.subactionPath = vr.handPath[i];
        VR_CHECK("xrCreateActionSpace", xrCreateActionSpace(vr.session, &spaceInfo, &vr.aimSpace[i]));
    }
    spaceInfo.action = vr.gripPoseAction;
    for (i = 0; i < VR_HAND_COUNT; i++)
    {
        spaceInfo.subactionPath = vr.handPath[i];
        VR_CHECK("xrCreateActionSpace (grip)", xrCreateActionSpace(vr.session, &spaceInfo, &vr.gripSpace[i]));
    }

    return TRUE;
}

/* Heading-only version of a head pose: the hologram is anchored to it, and
   inheriting the head's pitch and roll tilts the entire battle relative to
   the room for as long as the session lasts. Keep the yaw, drop the rest. */
static void vrAnchorFromHead(XrPosef head, XrPosef* out)
{
    real32 yaw = atan2f(2.0f * (head.orientation.w * head.orientation.y
                              + head.orientation.x * head.orientation.z),
                        1.0f - 2.0f * (head.orientation.y * head.orientation.y
                                     + head.orientation.x * head.orientation.x));

    out->position = head.position;
    out->orientation.x = 0.0f;
    out->orientation.y = sinf(yaw * 0.5f);
    out->orientation.z = 0.0f;
    out->orientation.w = cosf(yaw * 0.5f);
}

/* v rotated by the inverse of q (q assumed unit length) */
static void vrQuatUnrotate(XrQuaternionf q, XrVector3f v, XrVector3f* out)
{
    XrQuaternionf conj = {-q.x, -q.y, -q.z, q.w};
    vrQuatRotate(conj, v, out);
}

static void vrQuatMul(XrQuaternionf a, XrQuaternionf b, XrQuaternionf* out)
{
    out->w = a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z;
    out->x = a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y;
    out->y = a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x;
    out->z = a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w;
}

static XrQuaternionf vrYawQuat(real32 yaw)
{
    XrQuaternionf q;

    q.x = 0.0f;
    q.y = sinf(yaw * 0.5f);
    q.z = 0.0f;
    q.w = cosf(yaw * 0.5f);
    return q;
}

/* Lazy-follow screen: stable in space while being read/clicked, and glides
   over when the user turns well away - so it can never be lost either. */

/* PC VR 0.35: the panel glides were tuned as a fraction per frame at the
   Quest's 72 Hz, so at 90-144 Hz they ran up to twice as fast. Scale a
   72 Hz per-frame fraction to the headset's real refresh rate so the glide
   takes the same time at any rate. */
static real32 vrRateAlpha(real32 alpha72)
{
    real32 hz = vr.fpsTargetHz;

    if (hz < 30.0f || hz > 360.0f)
    {
        return alpha72;                         /* rate not known yet */
    }
    return 1.0f - powf(1.0f - alpha72, 72.0f / hz);
}

static void vrNlerp(XrQuaternionf a, XrQuaternionf b, real32 t, XrQuaternionf* out)
{
    real32 dot = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    real32 sign = (dot < 0.0f) ? -1.0f : 1.0f;
    real32 mag;

    out->x = a.x + (b.x * sign - a.x) * t;
    out->y = a.y + (b.y * sign - a.y) * t;
    out->z = a.z + (b.z * sign - a.z) * t;
    out->w = a.w + (b.w * sign - a.w) * t;
    mag = sqrtf(out->x * out->x + out->y * out->y + out->z * out->z + out->w * out->w);
    if (mag > 0.0f)
    {
        out->x /= mag; out->y /= mag; out->z /= mag; out->w /= mag;
    }
}

/* orientation looking along f (unit, LOCAL space) with world up */
static void vrLookOrientation(XrVector3f f, XrQuaternionf* out)
{
    XrVector3f zaxis = {-f.x, -f.y, -f.z};                  /* local -Z = forward */
    XrVector3f xaxis, yaxis;
    real32 mag, trace;

    xaxis.x = 1.0f * zaxis.z - 0.0f * zaxis.y;              /* up(0,1,0) x z */
    xaxis.y = 0.0f * zaxis.x - 0.0f * zaxis.z;
    xaxis.z = 0.0f * zaxis.y - 1.0f * zaxis.x;
    mag = sqrtf(xaxis.x * xaxis.x + xaxis.y * xaxis.y + xaxis.z * xaxis.z);
    if (mag < 1e-4f)
    {
        out->x = out->y = out->z = 0.0f;
        out->w = 1.0f;
        return;
    }
    xaxis.x /= mag; xaxis.y /= mag; xaxis.z /= mag;
    yaxis.x = zaxis.y * xaxis.z - zaxis.z * xaxis.y;
    yaxis.y = zaxis.z * xaxis.x - zaxis.x * xaxis.z;
    yaxis.z = zaxis.x * xaxis.y - zaxis.y * xaxis.x;

    /* rotation matrix (columns x,y,z) -> quaternion */
    trace = xaxis.x + yaxis.y + zaxis.z;
    if (trace > 0.0f)
    {
        real32 s = sqrtf(trace + 1.0f) * 2.0f;

        out->w = 0.25f * s;
        out->x = (yaxis.z - zaxis.y) / s;
        out->y = (zaxis.x - xaxis.z) / s;
        out->z = (xaxis.y - yaxis.x) / s;
    }
    else if (xaxis.x > yaxis.y && xaxis.x > zaxis.z)
    {
        real32 s = sqrtf(1.0f + xaxis.x - yaxis.y - zaxis.z) * 2.0f;

        out->w = (yaxis.z - zaxis.y) / s;
        out->x = 0.25f * s;
        out->y = (yaxis.x + xaxis.y) / s;
        out->z = (zaxis.x + xaxis.z) / s;
    }
    else if (yaxis.y > zaxis.z)
    {
        real32 s = sqrtf(1.0f + yaxis.y - xaxis.x - zaxis.z) * 2.0f;

        out->w = (zaxis.x - xaxis.z) / s;
        out->x = (yaxis.x + xaxis.y) / s;
        out->y = 0.25f * s;
        out->z = (zaxis.y + yaxis.z) / s;
    }
    else
    {
        real32 s = sqrtf(1.0f + zaxis.z - xaxis.x - yaxis.y) * 2.0f;

        out->w = (xaxis.y - yaxis.x) / s;
        out->x = (zaxis.x + xaxis.z) / s;
        out->y = (zaxis.y + yaxis.z) / s;
        out->z = 0.25f * s;
    }
}

/* Managers ride the wrist too, but wider than the menu panel. 32cm carries
   the main menu because that is a handful of big buttons; Construction and
   Research are dense 1024x768 screens of ship lists, costs and small type.
   The head-relative panel they used to get was 2.2m seen from about 2m, so
   ~58 degrees across; 46cm at the wrist's ~45cm subtends about the same, so
   the type stays the size it was and only the anchor changes. */

/*-----------------------------------------------------------------------------
    Scripted controller input, for testing without a headset. Off unless the
    HW_VR_TEST_INPUT environment variable names a text file; that file is
    re-read every frame and replaces both controllers. One command per line:
        pos   L|R x y z          hand position, metres (LOCAL space)
        aim   L|R yaw pitch      pointing direction, degrees (+yaw = left)
        btn   L|R select|context|back|grip|stickclick 0|1
        stick L|R x y
----------------------------------------------------------------------------*/
typedef struct {
    bool32 active;
    char   path[512];
    XrPosef pose[VR_HAND_COUNT];
    bool32 button[VR_HAND_COUNT][11];
    real32 stick[VR_HAND_COUNT][2];
    real32 awaySeconds;
} vrtestinput;

static vrtestinput vrTest;

static void vrTestInputInit(void)
{
    char const* path = getenv("HW_VR_TEST_INPUT");
    uword hand;

    memset(&vrTest, 0, sizeof(vrTest));
    if (path == NULL || path[0] == '\0')
    {
        return;
    }
    vrTest.active = TRUE;
    strncpy(vrTest.path, path, sizeof(vrTest.path) - 1);
    for (hand = 0; hand < VR_HAND_COUNT; hand++)
    {
        vrTest.pose[hand].orientation.w = 1.0f;
        vrTest.pose[hand].position.x = hand == VR_HAND_LEFT ? -0.2f : 0.2f;
        vrTest.pose[hand].position.y = -0.3f;
        vrTest.pose[hand].position.z = -0.3f;
    }
    SDL_Log("VR: scripted test input from %s", vrTest.path);
}

static void vrTestInputRead(void)
{
    FILE* file;
    char line[256];

    if (!vrTest.active || (file = fopen(vrTest.path, "r")) == NULL)
    {
        return;
    }
    while (fgets(line, sizeof(line), file) != NULL)
    {
        char cmd[16], which[16], name[16];
        float a = 0.0f, b = 0.0f, c = 0.0f;
        uword hand;

        if (sscanf(line, "%15s %15s", cmd, which) < 2)
        {
            continue;
        }
        hand = (which[0] == 'L' || which[0] == 'l') ? VR_HAND_LEFT : VR_HAND_RIGHT;
        if (strcmp(cmd, "pos") == 0 && sscanf(line, "%*s %*s %f %f %f", &a, &b, &c) == 3)
        {
            vrTest.pose[hand].position.x = a;
            vrTest.pose[hand].position.y = b;
            vrTest.pose[hand].position.z = c;
        }
        else if (strcmp(cmd, "aim") == 0 && sscanf(line, "%*s %*s %f %f", &a, &b) == 2)
        {
            XrQuaternionf yawQ = vrYawQuat(a * 0.0174533f), pitchQ;

            pitchQ.x = sinf(b * 0.0174533f * 0.5f);
            pitchQ.y = 0.0f;
            pitchQ.z = 0.0f;
            pitchQ.w = cosf(b * 0.0174533f * 0.5f);
            vrQuatMul(yawQ, pitchQ, &vrTest.pose[hand].orientation);
        }
        else if (strcmp(cmd, "btn") == 0 && sscanf(line, "%*s %*s %15s %f", name, &a) == 2)
        {
            static char const* names[11] = {"select", "context", "back", "grip",
                                            "stickclick", "pause", "undo", "view",
                                            "attack", "groups", "guard"};
            uword i;

            for (i = 0; i < 11; i++)
            {
                if (strcmp(name, names[i]) == 0)
                {
                    vrTest.button[hand][i] = a != 0.0f;
                }
            }
        }
        else if (strcmp(cmd, "tab") == 0)       /* PC VR 0.28: tab <0-5> */
        {
            sdword tab = atoi(which);

            if (tab >= 0 && tab < 6)             /* VR_TAB_COUNT, defined further down */
            {
                vr.tabletTab = tab;
                vr.tabletTabChosen = TRUE;
            }
        }
        else if (strcmp(cmd, "do") == 0)        /* PC VR 0.29: do selall | do store <n>, once per change */
        {
            static char lastDo[64] = "";

            if (strncmp(lastDo, line, sizeof(lastDo) - 1) != 0)
            {
                strncpy(lastDo, line, sizeof(lastDo) - 1);
                if (strcmp(which, "selall") == 0)
                {
                    vrWorldCommand(VRW_CMD_SELECT_ALL, 0);
                }
                else if (strcmp(which, "store") == 0 && sscanf(line, "%*s %*s %f", &a) == 1)
                {
                    vrWorldCommand(VRW_CMD_GROUP_STORE, (sdword)a);
                }
                else if (strcmp(which, "away") == 0 && sscanf(line, "%*s %*s %f", &a) == 1)
                {
                    vrTest.awaySeconds = a;             /* PC VR 0.36 */
                }
                else if (strcmp(which, "quicksave") == 0)
                {
                    SDL_Log("VR: test quick save -> %d (paused %d)",
                            (int)vrWorldQuickSave(), (int)universePause);
                }
            }
        }
        else if (strcmp(cmd, "stick") == 0 && sscanf(line, "%*s %*s %f %f", &a, &b) == 2)
        {
            vrTest.stick[hand][0] = a;
            vrTest.stick[hand][1] = b;
        }
    }
    fclose(file);
}

/* Test aid: when the file named by HW_VR_TEST_DUMP exists, the next frame
   of the UI quad is written next to it as a PPM, and the trigger removed. */
/* Test aid (PC VR 0.28): when the file named by HW_VR_TEST_CARDDUMP
   exists, the tablet as just drawn (at its full card resolution) is written
   next to it as <name>-<tab>.ppm, and the trigger removed. */
static void vrTestDumpCardTo(vrcard const* card, char const* env, sdword tag,
                             bool32 consume);

static void vrTestDumpCard(vrcard const* card)
{
    vrTestDumpCardTo(card, "HW_VR_TEST_CARDDUMP", (sdword)vr.tabletTab, TRUE);
}

/* PC VR 0.34: HW_VR_TEST_KEYDUMP does the same for the two controller
   cards (tags 100 left, 101 right) */
static void vrTestDumpCardTo(vrcard const* card, char const* env, sdword tag,
                             bool32 consume)
{
    char const* trigger = getenv(env);
    char out[600];
    FILE* file;
    unsigned char* pixels;
    sdword w = card->winWidth * VR_CARD_SS, h = card->winHeight * VR_CARD_SS;
    sdword vh = vr.height * VR_CARD_SS, y;

    if (!vrTest.active || trigger == NULL || (file = fopen(trigger, "r")) == NULL)
    {
        return;
    }
    fclose(file);
    if (consume)
    {
        remove(trigger);
    }
    pixels = (unsigned char*)malloc((size_t)w * h * 4);
    if (pixels == NULL)
    {
        return;
    }
    glReadPixels(0, vh - h, w, h, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    snprintf(out, sizeof(out), "%s-%d.ppm", trigger, (int)tag);
    if ((file = fopen(out, "wb")) != NULL)
    {
        fprintf(file, "P6\n%d %d\n255\n", (int)w, (int)h);
        for (y = h - 1; y >= 0; y--)
        {
            sdword x;

            for (x = 0; x < w; x++)
            {
                fwrite(pixels + ((size_t)y * w + x) * 4, 1, 3, file);
            }
        }
        fclose(file);
    }
    free(pixels);
}

static void vrTestDumpFrame(void)
{
    char const* trigger = getenv("HW_VR_TEST_DUMP");
    char out[600];
    FILE* file;
    unsigned char* pixels;
    sdword y;

    if (!vrTest.active || trigger == NULL || (file = fopen(trigger, "r")) == NULL)
    {
        return;
    }
    fclose(file);
    remove(trigger);
    pixels = (unsigned char*)malloc((size_t)vr.width * vr.height * 4);
    if (pixels == NULL)
    {
        return;
    }
    vr.rawBindFramebuffer(VR_GL_READ_FRAMEBUFFER, 0);
    glReadPixels(0, 0, vr.width, vr.height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    snprintf(out, sizeof(out), "%s.ppm", trigger);
    if ((file = fopen(out, "wb")) != NULL)
    {
        fprintf(file, "P6\n%d %d\n255\n", (int)vr.width, (int)vr.height);
        for (y = vr.height - 1; y >= 0; y--)
        {
            sdword x;

            for (x = 0; x < vr.width; x++)
            {
                unsigned char const* p = pixels + ((size_t)y * vr.width + x) * 4;
                /* show see-through areas as grey so they are visible */
                unsigned char a = p[3];
                unsigned char rgb[3];

                rgb[0] = (unsigned char)((p[0] * a + 96 * (255 - a)) / 255);
                rgb[1] = (unsigned char)((p[1] * a + 96 * (255 - a)) / 255);
                rgb[2] = (unsigned char)((p[2] * a + 96 * (255 - a)) / 255);
                fwrite(rgb, 1, 3, file);
            }
        }
        fclose(file);
        SDL_Log("VR: test dump written to %s", out);
    }
    free(pixels);
}

/* Hold and repeat times, stretched under scripted input: a software-rendered
   test runs at a frame every few seconds, where a real tap cannot happen. */
static XrTime vrTestScaled(XrTime ns)
{
    return vrTest.active ? ns * 12 : ns;
}

static XrResult vrLocateHandSpace(XrSpace space, XrSpace base, XrTime time,
                                  XrSpaceLocation* location)
{
    uword hand;

    if (vrTest.active)
    {
        for (hand = 0; hand < VR_HAND_COUNT; hand++)
        {
            if (space == vr.aimSpace[hand] || space == vr.gripSpace[hand])
            {
                location->pose = vrTest.pose[hand];
                location->locationFlags = XR_SPACE_LOCATION_POSITION_VALID_BIT
                                        | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT
                                        | XR_SPACE_LOCATION_POSITION_TRACKED_BIT
                                        | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
                return XR_SUCCESS;
            }
        }
    }
    return xrLocateSpace(space, base, time, location);
}

static void vrPushKey(SDL_Keycode sym, SDL_Scancode scancode, bool32 down);

/* also rejects NaN: neither comparison holds for it */
static bool32 vrFinite(real32 v)
{
    return v > -1.0e9f && v < 1.0e9f;
}

/* A pose the compositor will accept: finite position, unit quaternion. */
static bool32 vrPoseSubmittable(XrPosef const* pose)
{
    real32 norm = pose->orientation.x * pose->orientation.x
                + pose->orientation.y * pose->orientation.y
                + pose->orientation.z * pose->orientation.z
                + pose->orientation.w * pose->orientation.w;

    return vrFinite(pose->position.x) && vrFinite(pose->position.y)
        && vrFinite(pose->position.z)
        && norm > 0.99f && norm < 1.01f;
}

/* Hold a direction within VR_MANAGER_PITCH_SIN of eye level so a manager
   never opens at the user's feet or above their head. */
static void vrClampPitch(XrVector3f* dir, XrVector3f fallback)
{
    real32 limit = VR_MANAGER_PITCH_SIN;
    real32 horizontal, want, wantHorizontal, rescale;

    if (dir->y <= limit && dir->y >= -limit)
    {
        return;
    }
    want = dir->y > 0.0f ? limit : -limit;
    wantHorizontal = sqrtf(1.0f - want * want);
    horizontal = sqrtf(dir->x * dir->x + dir->z * dir->z);
    if (horizontal < 1e-4f)
    {                                                       //straight up/down
        horizontal = sqrtf(fallback.x * fallback.x + fallback.z * fallback.z);
        if (horizontal < 1e-4f)
        {
            dir->x = 0.0f;
            dir->y = want;
            dir->z = -wantHorizontal;
            return;
        }
        dir->x = fallback.x;
        dir->z = fallback.z;
    }
    rescale = wantHorizontal / horizontal;
    dir->x *= rescale;
    dir->z *= rescale;
    dir->y = want;
}

/* Panel pose VR_MANAGER_DISTANCE along dir from the head, facing back at it.
   Returns FALSE when the result is not submittable. */
static bool32 vrManagerPoseAlong(XrVector3f headPos, XrVector3f dir, XrPosef* out)
{
    real32 mag = sqrtf(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);

    if (!(mag > 1e-4f) || !vrFinite(mag))
    {
        return FALSE;
    }
    dir.x /= mag;
    dir.y /= mag;
    dir.z /= mag;
    out->position.x = headPos.x + dir.x * VR_MANAGER_DISTANCE;
    out->position.y = headPos.y + dir.y * VR_MANAGER_DISTANCE;
    out->position.z = headPos.z + dir.z * VR_MANAGER_DISTANCE;
    vrLookOrientation(dir, &out->orientation);
    return vrPoseSubmittable(out);
}

/* Manager panel placement. On the opening frame the panel is aimed at the
   ship the manager concerns, clamped into a cone around the current gaze so
   it is always substantially in view. After that it stays put in space (it
   is a screen being read and clicked) and only glides back if the user turns
   well away from it. Returns TRUE once a submittable pose exists. */
static bool32 vrUpdateManagerPanel(XrTime displayTime)
{
    XrSpaceLocation head;
    XrVector3f gaze = {0.0f, 0.0f, -1.0f};
    XrVector3f forward, desired, toPanel;
    XrPosef pose;
    real32 mag, dot;

    memset(&head, 0, sizeof(head));
    head.type = XR_TYPE_SPACE_LOCATION;
    if (XR_FAILED(xrLocateSpace(vr.viewSpace, vr.space, displayTime, &head))
        || !(head.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)
        || !(head.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT))
    {
        if (vr.managerFrames % VR_DEBUG_INTERVAL == 1)
        {
            SDL_Log("VR: manager '%s' panel: head not located (flags 0x%x)",
                    vrWorldManagerName(), (unsigned)head.locationFlags);
        }
        return FALSE;
    }
    vrQuatRotate(head.pose.orientation, gaze, &forward);
    vr.quadWidth = VR_MANAGER_WIDTH;

    if (!vr.managerPlaced)
    {
        real32 shipPos[3], shipRadius = 0.0f;
        bool32 biased = FALSE;

        desired = forward;
        if (vrWorldManagerPanelAnchor(shipPos, &shipRadius))
        {
            XrVector3f toShip;
            real32 distance;

            toShip.x = shipPos[0] - head.pose.position.x;
            toShip.y = shipPos[1] - head.pose.position.y;
            toShip.z = shipPos[2] - head.pose.position.z;
            distance = sqrtf(toShip.x * toShip.x + toShip.y * toShip.y
                           + toShip.z * toShip.z);
            if (distance > 1e-3f && vrFinite(distance))
            {
                toShip.x /= distance;
                toShip.y /= distance;
                toShip.z /= distance;
                dot = toShip.x * forward.x + toShip.y * forward.y
                    + toShip.z * forward.z;
                if (dot >= VR_MANAGER_CONE_COS)
                {                                           //already in view
                    desired = toShip;
                    biased = TRUE;
                }
                else
                {
                    /* rotate the gaze exactly to the cone edge, in the
                       plane containing the ship - the panel leans toward
                       the ship without ever leaving the field of view */
                    XrVector3f perp;

                    perp.x = toShip.x - forward.x * dot;
                    perp.y = toShip.y - forward.y * dot;
                    perp.z = toShip.z - forward.z * dot;
                    mag = sqrtf(perp.x * perp.x + perp.y * perp.y
                              + perp.z * perp.z);
                    if (mag > 1e-4f)
                    {
                        desired.x = forward.x * VR_MANAGER_CONE_COS
                                  + (perp.x / mag) * VR_MANAGER_CONE_SIN;
                        desired.y = forward.y * VR_MANAGER_CONE_COS
                                  + (perp.y / mag) * VR_MANAGER_CONE_SIN;
                        desired.z = forward.z * VR_MANAGER_CONE_COS
                                  + (perp.z / mag) * VR_MANAGER_CONE_SIN;
                        biased = TRUE;
                    }
                }
            }
        }
        vrClampPitch(&desired, forward);
        if (!vrManagerPoseAlong(head.pose.position, desired, &pose))
        {
            SDL_Log("VR: manager '%s' panel pose rejected: head=(%.2f %.2f %.2f) "
                    "dir=(%.3f %.3f %.3f) biased=%d",
                    vrWorldManagerName(), head.pose.position.x,
                    head.pose.position.y, head.pose.position.z,
                    desired.x, desired.y, desired.z, (int)biased);
            return FALSE;
        }
        vr.quadPose = pose;
        vr.managerPlaced = TRUE;
        vr.managerFollowing = FALSE;
        SDL_Log("VR: manager '%s' panel placed at (%.2f %.2f %.2f) "
                "dir=(%.3f %.3f %.3f) width=%.2f biased=%d shipRadius=%.2f "
                "camAge=%u frame=%u",
                vrWorldManagerName(), vr.quadPose.position.x,
                vr.quadPose.position.y, vr.quadPose.position.z,
                desired.x, desired.y, desired.z, vr.quadWidth, (int)biased,
                shipRadius, (unsigned)vrWorldGameCameraAge(),
                (unsigned)vr.frameCount);
        return TRUE;
    }

    /* established: keep the panel where it is, but never let it be lost */
    toPanel.x = vr.quadPose.position.x - head.pose.position.x;
    toPanel.y = vr.quadPose.position.y - head.pose.position.y;
    toPanel.z = vr.quadPose.position.z - head.pose.position.z;
    mag = sqrtf(toPanel.x * toPanel.x + toPanel.y * toPanel.y
              + toPanel.z * toPanel.z);
    if (!(mag > 0.20f) || !vrFinite(mag))
    {                                                       //walked into it
        vr.managerPlaced = FALSE;
        return FALSE;
    }
    dot = (forward.x * toPanel.x + forward.y * toPanel.y
         + forward.z * toPanel.z) / mag;
    if (dot < VR_MANAGER_LOST_COS)
    {
        vr.managerFollowing = TRUE;
    }
    if (vr.managerFollowing)
    {
        desired = forward;
        vrClampPitch(&desired, forward);
        if (vrManagerPoseAlong(head.pose.position, desired, &pose))
        {
            real32 const alpha = vrRateAlpha(VR_MANAGER_FOLLOW_ALPHA);

            vr.quadPose.position.x += (pose.position.x - vr.quadPose.position.x) * alpha;
            vr.quadPose.position.y += (pose.position.y - vr.quadPose.position.y) * alpha;
            vr.quadPose.position.z += (pose.position.z - vr.quadPose.position.z) * alpha;
            vrNlerp(vr.quadPose.orientation, pose.orientation, alpha,
                    &vr.quadPose.orientation);
        }
        if (dot > VR_MANAGER_HOME_COS)
        {
            vr.managerFollowing = FALSE;
        }
    }
    else
    {
        /* re-aim only: the panel turns to face the user as they move
           around it, without drifting from where it was placed */
        XrQuaternionf facing;
        XrVector3f unit;

        unit.x = toPanel.x / mag;
        unit.y = toPanel.y / mag;
        unit.z = toPanel.z / mag;
        vrLookOrientation(unit, &facing);
        vr.quadPose.orientation = facing;
    }
    if (!vrPoseSubmittable(&vr.quadPose))
    {
        SDL_Log("VR: manager '%s' panel pose went bad: pos=(%.2f %.2f %.2f) "
                "q=(%.4f %.4f %.4f %.4f) - re-placing",
                vrWorldManagerName(), vr.quadPose.position.x,
                vr.quadPose.position.y, vr.quadPose.position.z,
                vr.quadPose.orientation.x, vr.quadPose.orientation.y,
                vr.quadPose.orientation.z, vr.quadPose.orientation.w);
        vr.managerPlaced = FALSE;
        return FALSE;
    }
    if (vr.managerFrames % VR_DEBUG_INTERVAL == 1)
    {
        SDL_Log("VR: manager '%s' panel pos=(%.2f %.2f %.2f) distance=%.2f "
                "gazeDot=%.3f following=%d state=%d frames=%u",
                vrWorldManagerName(), vr.quadPose.position.x,
                vr.quadPose.position.y, vr.quadPose.position.z, mag, dot,
                (int)vr.managerFollowing, (int)vr.managerState,
                (unsigned)vr.managerFrames);
    }
    return TRUE;
}

/*-----------------------------------------------------------------------------
    In-game view placement (PC VR 0.8)

    The game camera looks at a point (its focus) from some distance d. That
    point is pinned to vr.viewPos in the room, and the battle is drawn as the
    game camera sees it, but as if from vr.viewDist metres away - so one
    game unit is d / viewDist metres' worth, and viewDist is in effect the
    battle's size. The camera's tilt is taken back out, so the battle's plane
    stays level with the floor however the game camera looks down at it:
    orbiting the game camera turns the battle about the pinned point like a
    turntable, and zooming the game camera grows or shrinks it about that
    point. Everything the old head anchor did still happens - the transform
    is just a different anchor pose and scale - so rays, the eye renders and
    every world verb are unchanged.
----------------------------------------------------------------------------*/

static void vrHapticPulse(uword hand, real32 amplitude, XrDuration duration);

static real32 vrHeadYaw(XrPosef head)
{
    return atan2f(2.0f * (head.orientation.w * head.orientation.y
                        + head.orientation.x * head.orientation.z),
                  1.0f - 2.0f * (head.orientation.y * head.orientation.y
                               + head.orientation.x * head.orientation.x));
}

static bool32 vrLocateHead(XrTime time, XrPosef* out)
{
    XrSpaceLocation head;

    memset(&head, 0, sizeof(head));
    head.type = XR_TYPE_SPACE_LOCATION;
    if (XR_FAILED(xrLocateSpace(vr.viewSpace, vr.space, time, &head))
        || !(head.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)
        || !(head.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT))
    {
        return FALSE;
    }
    *out = head.pose;
    return TRUE;
}

static char const* vrViewModeName(sdword mode)
{
    (void)mode;
    return "command";
}

/* Put the battle in front of the player for a view mode. resetSize puts its
   size back to the mode's default too; otherwise the player's own sizing is
   kept and only the position follows them. */
static void vrViewPlace(XrTime time, sdword mode, bool32 resetSize)
{
    XrPosef head;
    real32 ahead, below, yaw;

    if (!vrLocateHead(time, &head))
    {
        SDL_Log("VR: view placement skipped, head not located");
        return;
    }
    ahead = VR_TABLE_AHEAD;
    below = VR_TABLE_BELOW;
    yaw = vrHeadYaw(head);
    vr.viewMode = mode;
    vr.viewYaw = yaw;
    /* forward of a pure yaw is (-sin, 0, -cos) */
    vr.viewPos.x = head.position.x - sinf(yaw) * ahead;
    vr.viewPos.y = head.position.y - below;
    vr.viewPos.z = head.position.z - cosf(yaw) * ahead;
    if (resetSize || !vr.viewPlaced || !(vr.viewDist > 0.0f))
    {
        vr.viewDist = VR_TABLE_DIST;
    }
    vr.viewPlaced = TRUE;
    vr.viewLogPending = TRUE;
    vr.scaleSmoothAt = 0;
    SDL_Log("VR: %s view placed at (%.2f %.2f %.2f), head (%.2f %.2f %.2f), "
            "yaw %.1f deg, size %.2f", vrViewModeName(mode),
            vr.viewPos.x, vr.viewPos.y, vr.viewPos.z,
            head.position.x, head.position.y, head.position.z,
            yaw * 57.29578f, vr.viewDist);
}

/* This frame's anchor pose and scale for the game world. Falls back to the
   old head anchor before a view has been placed or without a usable game
   camera, and says so by returning FALSE. */
static bool32 vrViewAnchor(XrPosef* out, real32* scaleOut, XrTime time)
{
    Camera const* cam = mrCamera;
    real32 fx, fy, fz, d, horizontal, decl;
    XrQuaternionf yawQ, pitchQ, q;
    XrVector3f back, offset;

    if (vr.viewPlaced && cam != NULL && gameIsRunning)
    {
        fx = cam->lookatpoint.x - cam->eyeposition.x;
        fy = cam->lookatpoint.y - cam->eyeposition.y;
        fz = cam->lookatpoint.z - cam->eyeposition.z;
        d = sqrtf(fx * fx + fy * fy + fz * fz);
        if (d > 1.0f && vrFinite(d) && vr.viewDist > 0.0f)
        {
            horizontal = sqrtf(fx * fx + fy * fy);
            decl = atan2f(-fz, horizontal);         /* +ve looking down; game is Z-up */
            yawQ = vrYawQuat(vr.viewYaw);
            pitchQ.x = sinf(-decl * 0.5f);
            pitchQ.y = 0.0f;
            pitchQ.z = 0.0f;
            pitchQ.w = cosf(-decl * 0.5f);
            vrQuatMul(yawQ, pitchQ, &q);
            /* Ease the displayed scale toward the camera's, in log space,
               so every change of scale - zooming, a focus change, and above
               all going into and out of the sensor view - is a smooth pull
               back or dive in rather than a cut. The focus stays pinned. */
            {
                real32 target = d / vr.viewDist;

                if (!(vr.scaleSmooth > 0.0f) || vr.scaleSmoothAt == 0
                    || time <= vr.scaleSmoothAt)
                {
                    vr.scaleSmooth = target;
                }
                else
                {
                    real32 dt = (real32)((double)(time - vr.scaleSmoothAt) / 1e9);
                    real32 k = 1.0f - expf(-(dt > 0.1f ? 0.1f : dt) / 0.22f);

                    vr.scaleSmooth *= powf(target / vr.scaleSmooth, k);
                }
                vr.scaleSmoothAt = time;
            }
            back.x = 0.0f;
            back.y = 0.0f;
            back.z = d / vr.scaleSmooth;
            vrQuatRotate(q, back, &offset);
            out->orientation = q;
            out->position.x = vr.viewPos.x + offset.x;
            out->position.y = vr.viewPos.y + offset.y;
            out->position.z = vr.viewPos.z + offset.z;
            /* PC VR 0.33.1: the sensor map sits lower and a little nearer -
               about waist height - so the laser points down onto it. Level
               with the hands, a move had to be aimed along the map, where a
               twitch of the wrist threw the destination kilometres. Eased
               over about half a second either way. */
            {
                real32 want = vrWorldSensorsOverlayActive() ? 1.0f : 0.0f;

                if (vr.mapLowerAt != 0 && time > vr.mapLowerAt)
                {
                    real32 dt = (real32)((double)(time - vr.mapLowerAt) / 1e9);
                    real32 step = dt / 0.5f;

                    if (vr.mapLower < want)
                    {
                        vr.mapLower = vr.mapLower + step < want ? vr.mapLower + step : want;
                    }
                    else if (vr.mapLower > want)
                    {
                        vr.mapLower = vr.mapLower - step > want ? vr.mapLower - step : want;
                    }
                }
                if (time > vr.mapLowerAt)
                {
                    vr.mapLowerAt = time;
                }
                if (vr.mapLower > 0.0f)
                {
                    real32 e = vr.mapLower * vr.mapLower * (3.0f - 2.0f * vr.mapLower);

                    out->position.y -= VR_MAP_DROP * e;
                    /* toward the head: back along the view's forward (-sin, 0, -cos) */
                    out->position.x += sinf(vr.viewYaw) * VR_MAP_PULL * e;
                    out->position.z += cosf(vr.viewYaw) * VR_MAP_PULL * e;
                }
            }
            *scaleOut = vr.scaleSmooth;
            if (vr.frameCount % 600 == 1 || vr.viewLogPending)
            {
                vr.viewLogPending = FALSE;
                SDL_Log("VR: view %s: camera distance %.0f, looking down %.1f deg, "
                        "%.0f units/m, pinned at (%.2f %.2f %.2f)",
                        vrViewModeName(vr.viewMode), d, decl * 57.29578f,
                        *scaleOut, vr.viewPos.x, vr.viewPos.y, vr.viewPos.z);
            }
            if (vrPoseSubmittable(out) && vrFinite(*scaleOut) && *scaleOut > 0.0f)
            {
                return TRUE;
            }
        }
    }
    *out = vr.anchorPose;
    out->position.x += vr.worldOffset.x;
    out->position.y += vr.worldOffset.y;
    out->position.z += vr.worldOffset.z;
    *scaleOut = vr.worldScale;
    return FALSE;
}

/* Grow or shrink the battle about its pinned point (the wheel's
   Bigger / Smaller wedges). */
static bool32 vrViewSizeStep(real32 factor)
{
    real32 wanted = vr.viewDist * factor;

    if (wanted < VR_VIEW_DIST_MIN)
    {
        wanted = VR_VIEW_DIST_MIN;
    }
    else if (wanted > VR_VIEW_DIST_MAX)
    {
        wanted = VR_VIEW_DIST_MAX;
    }
    if (!vrFinite(wanted) || wanted == vr.viewDist)
    {
        return FALSE;
    }
    SDL_Log("VR: battle size %.2f -> %.2f", vr.viewDist, wanted);
    vr.viewDist = wanted;
    return TRUE;
}

static void vrManagerPanelReset(void)
{
    if (vr.managerState != VR_MGR_HIDDEN)
    {
        SDL_Log("VR: manager panel closed after %u frames (state=%d)",
                (unsigned)vr.managerFrames, (int)vr.managerState);
    }
    vr.managerState = VR_MGR_HIDDEN;
    vr.managerFrames = 0;
    vr.managerPendingFrames = 0;
    vr.managerPlaced = FALSE;
    vr.managerPoseValid = FALSE;
    vr.managerFollowing = FALSE;
}

/* The in-game HUD panel: forms in front of the player at eye level, stays
   put while it is being read and clicked, and glides back in front if the
   player turns well away from it. Most of it is see-through - see
   vrHudTransparent - so it can be big without hiding the battle. */
static void vrUpdateHudPanel(XrTime displayTime)
{
    XrPosef head, pose;
    XrVector3f gaze = {0.0f, 0.0f, -1.0f}, forward, desired, toPanel;
    real32 mag, dot;

    vr.quadWidth = VR_HUD_WIDTH;
    if (!vrLocateHead(displayTime, &head))
    {
        return;
    }
    vrQuatRotate(head.orientation, gaze, &forward);
    desired = forward;
    vrClampPitch(&desired, forward);
    if (!vr.hudPlaced)
    {
        if (vrManagerPoseAlong(head.position, desired, &pose))
        {
            vr.quadPose = pose;
            vr.quadPlaced = TRUE;
            vr.hudPlaced = TRUE;
            vr.hudFollowing = FALSE;
        }
        return;
    }
    toPanel.x = vr.quadPose.position.x - head.position.x;
    toPanel.y = vr.quadPose.position.y - head.position.y;
    toPanel.z = vr.quadPose.position.z - head.position.z;
    mag = sqrtf(toPanel.x * toPanel.x + toPanel.y * toPanel.y
              + toPanel.z * toPanel.z);
    if (!(mag > 0.20f) || !vrFinite(mag))
    {
        vr.hudPlaced = FALSE;
        return;
    }
    dot = (forward.x * toPanel.x + forward.y * toPanel.y
         + forward.z * toPanel.z) / mag;
    if (dot < VR_MANAGER_LOST_COS)
    {
        vr.hudFollowing = TRUE;
    }
    if (vr.hudFollowing)
    {
        if (vrManagerPoseAlong(head.position, desired, &pose))
        {
            real32 const alpha = vrRateAlpha(0.08f);

            vr.quadPose.position.x += (pose.position.x - vr.quadPose.position.x) * alpha;
            vr.quadPose.position.y += (pose.position.y - vr.quadPose.position.y) * alpha;
            vr.quadPose.position.z += (pose.position.z - vr.quadPose.position.z) * alpha;
            vrNlerp(vr.quadPose.orientation, pose.orientation, alpha,
                    &vr.quadPose.orientation);
        }
        if (dot > VR_MANAGER_HOME_COS)
        {
            vr.hudFollowing = FALSE;
        }
    }
    else
    {
        XrVector3f unit;

        unit.x = toPanel.x / mag;
        unit.y = toPanel.y / mag;
        unit.z = toPanel.z / mag;
        vrLookOrientation(unit, &vr.quadPose.orientation);
    }
    if (!vrPoseSubmittable(&vr.quadPose))
    {
        vr.hudPlaced = FALSE;
    }
}

static void vrUpdateScreenPose(XrTime displayTime)
{
    XrSpaceLocation location;
    XrVector3f forward = {0.0f, 0.0f, -VR_SCREEN_DISTANCE}, offset;
    XrVector3f gaze = {0.0f, 0.0f, -1.0f}, facing, toQuad;
    XrPosef desired;
    real32 mag, dot;

    /* PC VR 0.17: cinema. The screen is set once, level, straight ahead of
       where the player is looking when the scene starts, and stays put; the
       previous screen comes back afterwards. */
    if (vrCinemaActive())
    {
        if (!vr.cinemaPlaced)
        {
            XrVector3f ahead = {0.0f, 0.0f, -1.0f}, f;
            real32 yaw, len;

            memset(&location, 0, sizeof(location));
            location.type = XR_TYPE_SPACE_LOCATION;
            if (XR_FAILED(xrLocateSpace(vr.viewSpace, vr.space, displayTime, &location))
                || !(location.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)
                || !(location.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT))
            {
                return;
            }
            vrQuatRotate(location.pose.orientation, ahead, &f);
            len = sqrtf(f.x * f.x + f.z * f.z);
            if (len < 1e-3f)
            {
                f.x = 0.0f; f.z = -1.0f; len = 1.0f;
            }
            f.x /= len; f.z /= len;
            yaw = atan2f(-f.x, -f.z);
            vr.cinemaSavedPose = vr.quadPose;
            vr.cinemaSavedWidth = vr.quadWidth;
            vr.cinemaPose.orientation.x = 0.0f;
            vr.cinemaPose.orientation.y = sinf(yaw * 0.5f);
            vr.cinemaPose.orientation.z = 0.0f;
            vr.cinemaPose.orientation.w = cosf(yaw * 0.5f);
            vr.cinemaPose.position.x = location.pose.position.x + f.x * VR_CINEMA_DISTANCE;
            vr.cinemaPose.position.y = location.pose.position.y;
            vr.cinemaPose.position.z = location.pose.position.z + f.z * VR_CINEMA_DISTANCE;
            vr.cinemaPlaced = TRUE;
            vr.cinemaHintUntilMs = SDL_GetTicks() + 8000u;
            SDL_Log("VR: cinema screen on, %.1fm wide at %.1fm",
                    VR_CINEMA_WIDTH, VR_CINEMA_DISTANCE);
        }
        vr.quadPose = vr.cinemaPose;
        vr.quadWidth = VR_CINEMA_WIDTH;
        vr.quadPlaced = TRUE;
        return;
    }
    if (vr.cinemaPlaced)
    {
        vr.cinemaPlaced = FALSE;
        vr.quadPose = vr.cinemaSavedPose;
        vr.quadWidth = vr.cinemaSavedWidth;
        vr.hudPlaced = FALSE;                   /* the HUD re-forms ahead */
        SDL_Log("VR: cinema screen off");
    }

    if (vr.worldInteractive && vrWorldManagerActive())
    {
        if (vr.managerState == VR_MGR_HIDDEN)
        {
            vr.managerState = VR_MGR_PENDING;
            vr.managerFrames = 0;
            vr.managerPendingFrames = 0;
            vr.managerPlaced = FALSE;
            vr.managerFollowing = FALSE;
            SDL_Log("VR: manager '%s' opened: presentation pending, camAge=%u",
                    vrWorldManagerName(), (unsigned)vrWorldGameCameraAge());
        }
        vr.managerFrames++;
        /* PC VR 0.8: managers open on a large panel in front of the player
           again, aimed toward the ship they concern, rather than on the
           wrist. The state machine below is unchanged: input is still modal
           while one is visible, and the escape hatch still fires if the
           panel never becomes presentable. */
        vr.managerPoseValid = vrUpdateManagerPanel(displayTime);
        vr.hudPlaced = FALSE;                   /* HUD re-forms ahead after */
        if (vr.managerPoseValid)
        {
            vr.quadPlaced = TRUE;
            vr.managerPendingFrames = 0;
            return;
        }

        vr.managerPendingFrames++;
        if (vr.managerState == VR_MGR_VISIBLE)
        {
            /* The panel stopped being presentable - tracking dropout, or a
               pose that went bad. Hand the world controls straight back:
               a manager the user cannot see must never also be modal. */
            SDL_Log("VR: manager '%s' panel no longer presentable at frame %u "
                    "- input no longer modal", vrWorldManagerName(),
                    (unsigned)vr.managerFrames);
            vr.managerState = VR_MGR_PENDING;
        }
        if (vr.managerPendingFrames > VR_MANAGER_PENDING_FRAMES)
        {
            /* The panel is the only way out of a manager. If one never
               becomes presentable, close it rather than stranding the user
               in a screen they can neither see nor dismiss. */
            SDL_Log("VR: manager '%s' not presentable for %u frames - closing",
                    vrWorldManagerName(), (unsigned)vr.managerPendingFrames);
            if (!vrWorldCloseManagers())
            {
                vrPushKey(SDLK_ESCAPE, SDL_SCANCODE_ESCAPE, TRUE);
                vrPushKey(SDLK_ESCAPE, SDL_SCANCODE_ESCAPE, FALSE);
            }
            vrManagerPanelReset();
        }
        return;
    }

    vrManagerPanelReset();
    if (vr.worldInteractive)
    {
        vrUpdateHudPanel(displayTime);
        return;
    }
    else
    {
        vr.quadWidth = VR_SCREEN_WIDTH;
        vr.hudPlaced = FALSE;                   /* re-form ahead next mission */
    }

    memset(&location, 0, sizeof(location));
    location.type = XR_TYPE_SPACE_LOCATION;
    if (XR_FAILED(xrLocateSpace(vr.viewSpace, vr.space, displayTime, &location))
        || !(location.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)
        || !(location.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT))
    {
        return;
    }

    vrQuatRotate(location.pose.orientation, forward, &offset);
    desired.position.x = location.pose.position.x + offset.x;
    desired.position.y = location.pose.position.y + offset.y;
    desired.position.z = location.pose.position.z + offset.z;
    desired.orientation = location.pose.orientation;

    if (!vr.quadPlaced)
    {
        vr.quadPose = desired;
        vrAnchorFromHead(location.pose, &vr.anchorPose);    //world anchor
        vr.quadPlaced = TRUE;
        vr.quadFollowing = FALSE;
        SDL_Log("VR: screen anchored at (%.2f, %.2f, %.2f), anchor yaw q=(%.3f %.3f)",
                desired.position.x, desired.position.y, desired.position.z,
                vr.anchorPose.orientation.y, vr.anchorPose.orientation.w);
        return;
    }

    /* how far off gaze is the screen? */
    vrQuatRotate(location.pose.orientation, gaze, &facing);
    toQuad.x = vr.quadPose.position.x - location.pose.position.x;
    toQuad.y = vr.quadPose.position.y - location.pose.position.y;
    toQuad.z = vr.quadPose.position.z - location.pose.position.z;
    mag = sqrtf(toQuad.x * toQuad.x + toQuad.y * toQuad.y + toQuad.z * toQuad.z);
    if (mag < 0.25f)
    {
        return;
    }
    dot = (facing.x * toQuad.x + facing.y * toQuad.y + facing.z * toQuad.z) / mag;

    if (dot < 0.55f)                                        //> ~57 degrees off gaze
    {
        vr.quadFollowing = TRUE;
    }
    if (vr.quadFollowing)
    {
        real32 const alpha = vrRateAlpha(0.08f);            //~0.4s glide at any rate

        vr.quadPose.position.x += (desired.position.x - vr.quadPose.position.x) * alpha;
        vr.quadPose.position.y += (desired.position.y - vr.quadPose.position.y) * alpha;
        vr.quadPose.position.z += (desired.position.z - vr.quadPose.position.z) * alpha;
        vrNlerp(vr.quadPose.orientation, desired.orientation, alpha, &vr.quadPose.orientation);
        if (dot > 0.996f)                                   //settled in front again
        {
            vr.quadFollowing = FALSE;
        }
    }
}

/* Height of the main UI quad for a given width.

   This is the LOGICAL aspect, not the framebuffer's. The game lays its UI and
   its mono world out for rndAspectRatio, which is
   MAIN_WindowWidth/MAIN_WindowHeight - 4:3 - and then rasterises that into a
   4128x2208 framebuffer, roughly 1.87:1. Sizing the quad by the framebuffer
   aspect therefore displayed 4:3 content in a 1.87:1 rectangle and stretched
   everything about 1.4x horizontally. Sizing it by the logical aspect undoes
   the rasterisation stretch exactly, with nothing cropped or letterboxed.

   The pointer intersection has to use the same figure or clicks land at the
   wrong height, which is why both go through here. */
static real32 vrQuadHeightFor(real32 width)
{
    if (MAIN_WindowWidth <= 0)
    {
        return width * (real32)vr.height / (real32)vr.width;
    }
    return width * (real32)MAIN_WindowHeight / (real32)MAIN_WindowWidth;
}

/* Intersect a hand's aim ray with the virtual screen; returns TRUE and the
   game-window pixel coordinates on hit. */
static bool32 vrPointerFromHand(uword hand, XrTime time, sdword* px, sdword* py,
                                real32* hitT)
{
    XrSpaceLocation location;
    XrVector3f origin, forward = {0.0f, 0.0f, -1.0f}, direction, local, localDir;
    real32 t, quadHeight, u, v;

    memset(&location, 0, sizeof(location));
    location.type = XR_TYPE_SPACE_LOCATION;
    if (XR_FAILED(vrLocateHandSpace(vr.aimSpace[vrPhys(hand)], vr.space, time, &location))
        || !(location.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)
        || !(location.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT))
    {
        return FALSE;
    }

    /* ray into the quad's local frame (quad plane is z=0) */
    vrQuatRotate(location.pose.orientation, forward, &direction);
    origin.x = location.pose.position.x - vr.quadPose.position.x;
    origin.y = location.pose.position.y - vr.quadPose.position.y;
    origin.z = location.pose.position.z - vr.quadPose.position.z;
    vrQuatUnrotate(vr.quadPose.orientation, origin, &local);
    vrQuatUnrotate(vr.quadPose.orientation, direction, &localDir);

    if (localDir.z > -1e-5f)                                //parallel or pointing away
    {
        return FALSE;
    }
    t = -local.z / localDir.z;
    if (t <= 0.0f)
    {
        return FALSE;
    }

    quadHeight = vrQuadHeightFor(vr.quadWidth);
    u = (local.x + t * localDir.x) / vr.quadWidth + 0.5f;
    v = 0.5f - (local.y + t * localDir.y) / quadHeight;
    if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f)
    {
        return FALSE;
    }

    *px = (sdword)(u * (real32)vr.width);
    *py = (sdword)(v * (real32)vr.height);
    *hitT = t;                                              //ray clip distance, metres
    return TRUE;
}

/* TRUE while the in-game HUD panel should be see-through: the game world is
   up and no full-screen manager owns the panel. mainrgn.c clears the mono
   view to transparent behind the 2D interface while this holds, and the
   panel is composited with its alpha. */
/* PC VR 0.17: cinema - in-game cutscenes (NIS) and the between-mission
   movies play on one large flat screen in a dark room, rather than in 3D
   around the player with the camera swinging about. */
bool32 vrCinemaActive(void)
{
    extern bool32 nisIsRunning;
    extern int aviIsPlaying;

    return vr.active && (aviIsPlaying || (gameIsRunning && nisIsRunning));
}

bool32 vrHudTransparent(void)
{
    return vr.active && vr.worldInteractive && !vrWorldManagerActive()
        && !vrWorldSensorsBriefing() && !vrCinemaActive();
}

/* PC VR 0.11: with the HUD see-through, nothing of the mono world render
   is ever seen - the eyes draw the world themselves - so that pass stops
   after the camera capture. The game's auto-LOD then counts the left eye's
   polygons instead of the mono pass's. */
bool32 vrMonoWorldSkipped(void)
{
    return vrHudTransparent() && !vr.eyeActive;
}

bool32 vrLodCountingPass(void)
{
    if (!vr.eyeActive)
    {
        return !vrHudTransparent();
    }
    return vrHudTransparent() && vr.debugEye == 0;
}

bool32 vrHudCursorHidden(void)
{
    return vrHudTransparent() && !vr.pointerValid;
}

/* Is there interface (rather than see-through space) on the HUD near a
   game-window pixel? Read from the window framebuffer, which at this point
   holds this frame's interface. A small neighbourhood, so a ray on the gap
   between two letters still belongs to the text box.

   PC VR 0.33: reading pixels straight back made the processor wait for the
   graphics card to finish everything queued so far, every frame a laser
   crossed the HUD. Now each hand's patch is copied into a buffer in the
   background and looked at two frames later (about 20 ms - far quicker
   than a hand moves off a button), so nothing waits. The first frame after
   a laser arrives on the HUD still reads directly. */
static bool32 vrHudPatchOpaque(unsigned char const* pixels)
{
    sdword i;

    for (i = 0; i < 7 * 7; i++)
    {
        if (pixels[i * 4 + 3] > 40)
        {
            return TRUE;
        }
    }
    return FALSE;
}

typedef void (APIENTRY *vrGenBuffers_t)(int n, unsigned int* ids);
typedef void (APIENTRY *vrBindBuffer_t)(unsigned int target, unsigned int id);
typedef void (APIENTRY *vrBufferData_t)(unsigned int target, ptrdiff_t size, void const* data, unsigned int usage);
typedef void* (APIENTRY *vrMapBuffer_t)(unsigned int target, unsigned int access);
typedef unsigned char (APIENTRY *vrUnmapBuffer_t)(unsigned int target);
#define VR_GL_PIXEL_PACK_BUFFER 0x88EB
#define VR_GL_STREAM_READ       0x88E1
#define VR_GL_READ_ONLY         0x88B8
#define VR_HUD_RING 3

static struct
{
    int tried, ok;
    vrGenBuffers_t gen;
    vrBindBuffer_t bind;
    vrBufferData_t data;
    vrMapBuffer_t map;
    vrUnmapBuffer_t unmap;
    unsigned int pbo[VR_HAND_COUNT][VR_HUD_RING];
    bool32 filled[VR_HAND_COUNT][VR_HUD_RING];
    sdword next[VR_HAND_COUNT];
    udword lastFrame[VR_HAND_COUNT];
    bool32 result[VR_HAND_COUNT];
} vrHud;

static bool32 vrHudAsyncInit(void)
{
    if (!vrHud.tried)
    {
        sdword h, k;

        vrHud.tried = 1;
        vrHud.gen = (vrGenBuffers_t)SDL_GL_GetProcAddress("glGenBuffers");
        vrHud.bind = (vrBindBuffer_t)SDL_GL_GetProcAddress("glBindBuffer");
        vrHud.data = (vrBufferData_t)SDL_GL_GetProcAddress("glBufferData");
        vrHud.map = (vrMapBuffer_t)SDL_GL_GetProcAddress("glMapBuffer");
        vrHud.unmap = (vrUnmapBuffer_t)SDL_GL_GetProcAddress("glUnmapBuffer");
        vrHud.ok = vrHud.gen && vrHud.bind && vrHud.data && vrHud.map && vrHud.unmap;
        if (vrHud.ok)
        {
            for (h = 0; h < VR_HAND_COUNT; h++)
            {
                vrHud.gen(VR_HUD_RING, vrHud.pbo[h]);
                for (k = 0; k < VR_HUD_RING; k++)
                {
                    vrHud.bind(VR_GL_PIXEL_PACK_BUFFER, vrHud.pbo[h][k]);
                    vrHud.data(VR_GL_PIXEL_PACK_BUFFER, 7 * 7 * 4, NULL, VR_GL_STREAM_READ);
                }
            }
            vrHud.bind(VR_GL_PIXEL_PACK_BUFFER, 0);
        }
        SDL_Log("VR: HUD pointer test %s", vrHud.ok ? "in the background" : "direct");
    }
    return vrHud.ok;
}

static bool32 vrHudOpaqueAt(uword hand, sdword px, sdword py)
{
    unsigned char pixels[7 * 7 * 4];
    sdword x0 = px - 3, y0 = (vr.height - 1 - py) - 3, k;
    bool32 fresh;

    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x0 > vr.width - 7) x0 = vr.width - 7;
    if (y0 > vr.height - 7) y0 = vr.height - 7;
    if (x0 < 0 || y0 < 0)
    {
        return TRUE;
    }
    vr.rawBindFramebuffer(VR_GL_READ_FRAMEBUFFER, 0);
    if (hand >= VR_HAND_COUNT || !vrHudAsyncInit())
    {
        memset(pixels, 0, sizeof(pixels));
        glReadPixels(x0, y0, 7, 7, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
        return vrHudPatchOpaque(pixels);
    }
    /* a laser just arriving on the HUD: answer directly this once, and
       forget whatever was queued from its last visit */
    fresh = vrHud.lastFrame[hand] + 1 != vr.frameCount;
    vrHud.lastFrame[hand] = vr.frameCount;
    if (fresh)
    {
        for (k = 0; k < VR_HUD_RING; k++)
        {
            vrHud.filled[hand][k] = FALSE;
        }
        memset(pixels, 0, sizeof(pixels));
        glReadPixels(x0, y0, 7, 7, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
        vrHud.result[hand] = vrHudPatchOpaque(pixels);
    }
    /* queue this frame's patch */
    k = vrHud.next[hand];
    vrHud.bind(VR_GL_PIXEL_PACK_BUFFER, vrHud.pbo[hand][k]);
    glReadPixels(x0, y0, 7, 7, GL_RGBA, GL_UNSIGNED_BYTE, (void*)0);
    vrHud.filled[hand][k] = TRUE;
    k = (k + 1) % VR_HUD_RING;
    vrHud.next[hand] = k;
    /* and look at the oldest one, queued two frames ago */
    if (vrHud.filled[hand][k])
    {
        unsigned char const* mapped;

        vrHud.bind(VR_GL_PIXEL_PACK_BUFFER, vrHud.pbo[hand][k]);
        mapped = (unsigned char const*)vrHud.map(VR_GL_PIXEL_PACK_BUFFER, VR_GL_READ_ONLY);
        if (mapped != NULL)
        {
            vrHud.result[hand] = vrHudPatchOpaque(mapped);
            vrHud.unmap(VR_GL_PIXEL_PACK_BUFFER);
        }
        vrHud.filled[hand][k] = FALSE;
    }
    vrHud.bind(VR_GL_PIXEL_PACK_BUFFER, 0);
    return vrHud.result[hand];
}

static void vrPushMouseButton(ubyte button, bool32 down)
{
    SDL_Event event;

    memset(&event, 0, sizeof(event));
    event.type = down ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
    event.button.windowID = SDL_GetWindowID(sdlwindow);
    event.button.button = button;
    event.button.state = down ? SDL_PRESSED : SDL_RELEASED;
    event.button.clicks = 1;
    event.button.x = vr.pointerX;
    event.button.y = vr.pointerY;
    SDL_PushEvent(&event);
    /* One choke point for every synthesized mouse button, so a press that
       never reaches a region can be told from one that was never sent. */
    SDL_Log("VRCLICK button=%u %s at (%d,%d) manager=%s",
            (unsigned)button, down ? "down" : "up",
            (int)vr.pointerX, (int)vr.pointerY,
            vr.worldInteractive ? vrWorldManagerName() : "n/a");
}

static void vrPushKey(SDL_Keycode sym, SDL_Scancode scancode, bool32 down)
{
    SDL_Event event;

    memset(&event, 0, sizeof(event));
    event.type = down ? SDL_KEYDOWN : SDL_KEYUP;
    event.key.windowID = SDL_GetWindowID(sdlwindow);
    event.key.state = down ? SDL_PRESSED : SDL_RELEASED;
    event.key.keysym.sym = sym;
    event.key.keysym.scancode = scancode;
    SDL_PushEvent(&event);
}

/* PC VR 0.14: Settings -> Haptics. 0 Full, 1 Reduced (default: no faint
   ticks, softer pulses), 2 Off */
static sdword vrHapticsLevel = 1;

static void vrHapticPulse(uword hand, real32 amplitude, XrDuration duration)
{
    XrHapticActionInfo info;
    XrHapticVibration vibration;

    if (vr.hapticAction == XR_NULL_HANDLE || vr.state != XR_SESSION_STATE_FOCUSED)
    {
        return;
    }
    if (vrHapticsLevel == 2 || (vrHapticsLevel == 1 && amplitude < 0.15f))
    {
        return;
    }
    if (vrHapticsLevel == 1)
    {
        amplitude *= 0.7f;
    }
    memset(&info, 0, sizeof(info));
    info.type = XR_TYPE_HAPTIC_ACTION_INFO;
    info.action = vr.hapticAction;
    info.subactionPath = vr.handPath[vrPhys(hand)];
    memset(&vibration, 0, sizeof(vibration));
    vibration.type = XR_TYPE_HAPTIC_VIBRATION;
    vibration.duration = duration;
    vibration.frequency = XR_FREQUENCY_UNSPECIFIED;
    vibration.amplitude = amplitude;
    xrApplyHapticFeedback(vr.session, &info, (XrHapticBaseHeader const*)&vibration);
}

/* The pointer is in framebuffer pixels, which on Quest is an integer multiple
   of the logical UI resolution prim2d and the front end draw in (4128x2208 vs
   1032x552). Anything drawn or hit-tested in UI space needs this. */
static void vrPanelLogical(sdword x, sdword y, sdword* lx, sdword* ly)
{
    *lx = vr.width  > 0 ? x * MAIN_WindowWidth  / vr.width  : x;
    *ly = vr.height > 0 ? y * MAIN_WindowHeight / vr.height : y;
}

/* The game cursor is drawn before vrFrame updates the OpenXR pointer. Draw a
   small current-frame reticle into the same framebuffer copied to the wrist
   quad, making the visual hit exact even though the beam is in another
   compositor layer. */
static void vrDrawPanelReticle(void)
{
    color const shadow = colRGB(8, 18, 24);
    color const cyan = colRGB(70, 230, 255);
    bool32 const wasPrimMode = primModeEnabled;
    sdword x, y;

    if (!vr.pointerValid || vr.width <= 0 || vr.height <= 0 || vrCinemaActive())
    {
        return;
    }
    /* Drawing it unscaled put the reticle off the panel entirely. */
    vrPanelLogical(vr.pointerX, vr.pointerY, &x, &y);
    primModeSet2();
    primLineThick2(x - 11, y, x - 4, y, 4, shadow);
    primLineThick2(x + 4, y, x + 11, y, 4, shadow);
    primLineThick2(x, y - 11, x, y - 4, 4, shadow);
    primLineThick2(x, y + 4, x, y + 11, 4, shadow);
    primLineThick2(x - 10, y, x - 4, y, 2, cyan);
    primLineThick2(x + 4, y, x + 10, y, 2, cyan);
    primLineThick2(x, y - 10, x, y - 4, 2, cyan);
    primLineThick2(x, y + 4, x, y + 10, 2, cyan);
    if (!wasPrimMode)
    {
        primModeClear2();
    }
    glFlush();
}

static fonthandle vrCardFont(void);

/* "PAUSED" across the top of the HUD while the game is paused, since nothing
   else in the headset would say so - the battle simply stops moving. */
static void vrPauseKeyText(char* out, size_t size);

static void vrDrawPausedBanner(void)
{
    bool32 const wasPrimMode = primModeEnabled;
    fonthandle previousFont;
    rectangle r;
    char const* title = "PAUSED";
    char key[96], hint[160];
    sdword cx = MAIN_WindowWidth / 2;

    if (!vr.worldInteractive || !universePause || vrWorldManagerActive())
    {
        return;
    }
    /* PC VR 0.36: the player's own pause button, whatever it is */
    vrPauseKeyText(key, sizeof(key));
    snprintf(hint, sizeof(hint), "orders still work - %s to resume", key);
    static fonthandle bigFont = 0;
    sdword titleHeight;

    if (bigFont == 0)
    {
        bigFont = frFontRegister("Arial_b17.hff");
    }
    primModeSet2();
    previousFont = fontMakeCurrent(bigFont != 0 ? bigFont : vrCardFont());
    titleHeight = fontHeight("Ay");
    r.x0 = cx - 200; r.x1 = cx + 200;
    r.y0 = 64; r.y1 = 64 + titleHeight + 34;
    primRectSolid2(&r, colRGB(14, 22, 32));
    primRectOutline2(&r, 2, colRGB(255, 205, 110));
    fontPrint(cx - fontWidth((char*)title) / 2, r.y0 + 6, colRGB(255, 205, 110),
              (char*)title);
    fontMakeCurrent(vrCardFont());
    fontPrint(cx - fontWidth((char*)hint) / 2, r.y0 + titleHeight + 14,
              colRGB(210, 225, 235), (char*)hint);
    fontMakeCurrent(previousFont);
    if (!wasPrimMode)
    {
        primModeClear2();
    }
    glFlush();
}

/* PC VR 0.36: the first time a battle comes up, say where everything is -
   a new player otherwise has no way to know the tablet exists. Once only
   (vrsettings.cfg, welcomed=). */
static void vrDrawWelcomeCard(void)
{
    static char const* const lines[] = {
        "Your fleet is on the table in front of you.",
        "",
        "Raise your %s hand: it holds a tablet with your ships,",
        "orders and settings. Its Help tab lists every button.",
        "",
        "Point at a ship with your %s hand and pull the trigger",
        "to select it. The sticks move, turn and zoom the view.",
    };
    bool32 const wasPrimMode = primModeEnabled;
    static fonthandle bigFont = 0;
    fonthandle previousFont;
    rectangle r;
    sdword cx = MAIN_WindowWidth / 2, i, y, lh, th;
    char const* title = "WELCOME, COMMANDER";
    char const* close = "Pull a trigger to close";

    if (vr.welcomeDone || !vr.worldInteractive || vrWorldManagerActive()
        || vrWorldSensorsBriefing() || vrCinemaActive() || universePause)
    {
        vr.welcomeUp = FALSE;
        return;
    }
    if (!vr.welcomeUp)
    {
        vr.welcomeUp = TRUE;
        SDL_Log("VR: welcome card shown");
    }
    if (bigFont == 0)
    {
        bigFont = frFontRegister("Arial_b17.hff");
    }
    primModeSet2();
    previousFont = fontMakeCurrent(bigFont != 0 ? bigFont : vrCardFont());
    th = fontHeight("Ay");
    fontMakeCurrent(vrCardFont());
    lh = fontHeight("Ay") + 4;
    r.x0 = cx - 230; r.x1 = cx + 230;
    r.y0 = 110;
    r.y1 = r.y0 + th + 24 + lh * (sdword)(sizeof(lines) / sizeof(lines[0]) + 2);
    primRectSolid2(&r, colRGB(14, 22, 32));
    primRectOutline2(&r, 2, colRGB(120, 230, 255));
    fontMakeCurrent(bigFont != 0 ? bigFont : vrCardFont());
    fontPrint(cx - fontWidth((char*)title) / 2, r.y0 + 8, colRGB(120, 230, 255), (char*)title);
    fontMakeCurrent(vrCardFont());
    y = r.y0 + th + 20;
    for (i = 0; i < (sdword)(sizeof(lines) / sizeof(lines[0])); i++)
    {
        char text[160];

        snprintf(text, sizeof(text), lines[i],
                 (i < 4) == !vrLeftHanded ? "left" : "right");
        fontPrint(cx - fontWidth(text) / 2, y, colRGB(210, 225, 235), text);
        y += lh;
    }
    fontPrint(cx - fontWidth((char*)close) / 2, y + lh / 2, colRGB(255, 205, 110),
              (char*)close);
    fontMakeCurrent(previousFont);
    if (!wasPrimMode)
    {
        primModeClear2();
    }
    glFlush();
}

/* PC VR 0.13: "Orders unavailable" for a couple of seconds after an order
   was refused because orders are locked, so the button does not just seem
   broken. Sits under where the PAUSED banner goes. */
static void vrDrawNoticeBanner(void)
{
    bool32 const wasPrimMode = primModeEnabled;
    fonthandle previousFont;
    rectangle r;
    char line[160];
    char const* title = "Orders unavailable";
    sdword cx = MAIN_WindowWidth / 2;
    sdword lineHeight;

    /* PC VR 0.24: frame-rate readout (Settings -> Frame rate), top left */
    if (vrFpsShown() && vr.fpsFrameMs > 0.0f && !vrCinemaActive())
    {
        bool32 const wasPrim = primModeEnabled;
        fonthandle prevFont;
        char text[64];
        real32 fps = 1000.0f / vr.fpsFrameMs;
        bool32 behind = vr.fpsTargetHz > 0.0f && fps < vr.fpsTargetHz * 0.92f;
        rectangle r;

        snprintf(text, sizeof(text), "%.0f fps  %.1f ms  (headset %.0f Hz)",
                 fps, vr.fpsFrameMs, vr.fpsTargetHz);
        primModeSet2();
        prevFont = fontMakeCurrent(vrCardFont());
        r.x0 = 16; r.y0 = 16;
        r.x1 = r.x0 + fontWidth(text) + 16;
        r.y1 = r.y0 + fontHeight("Ay") + 10;
        primRectSolid2(&r, colRGB(14, 22, 32));
        primRectOutline2(&r, 1, behind ? colRGB(255, 140, 110) : colRGB(90, 160, 120));
        fontPrint(r.x0 + 8, r.y0 + 5, behind ? colRGB(255, 170, 140) : colRGB(170, 235, 190), text);
        fontMakeCurrent(prevFont);
        if (!wasPrim)
        {
            primModeClear2();
        }
    }
    /* PC VR 0.21: a quiet "B  skip" in the corner of the cinema screen for
       the first few seconds */
    if (vrCinemaActive() && SDL_GetTicks() < vr.cinemaHintUntilMs)
    {
        bool32 const wasPrim = primModeEnabled;
        fonthandle prevFont;
        char const* hint = "B  skip";
        sdword w, lh;
        rectangle r;

        primModeSet2();
        prevFont = fontMakeCurrent(vrCardFont());
        w = fontWidth((char*)hint);
        lh = fontHeight("Ay");
        r.x1 = MAIN_WindowWidth - 24;
        r.x0 = r.x1 - w - 20;
        r.y1 = MAIN_WindowHeight - 24;
        r.y0 = r.y1 - lh - 12;
        primRectSolid2(&r, colRGB(14, 22, 32));
        primRectOutline2(&r, 1, colRGB(90, 120, 150));
        fontPrint(r.x0 + 10, r.y0 + 6, colRGB(210, 225, 235), (char*)hint);
        fontMakeCurrent(prevFont);
        if (!wasPrim)
        {
            primModeClear2();
        }
    }
    /* PC VR 0.22: say so when the mission's hyperspace becomes available */
    {
        bool32 ready = vr.worldInteractive && vrWorldHyperspaceReady();

        if (ready && !vr.hyperReadyPrev)
        {
            vr.infoTitle = "Hyperspace ready";
            snprintf(vr.infoText, sizeof(vr.infoText), "Tablet: Fleet or Orders tab");
            vr.infoGood = TRUE;
            vr.infoUntilMs = SDL_GetTicks() + 6000u;
            vrHapticPulse(VR_HAND_LEFT, 0.30f, 26000000);
            vr.tabletTab = 2;                      /* Fleet tab */
            SDL_Log("VR: mission hyperspace is ready");
        }
        vr.hyperReadyPrev = ready;
    }
    /* PC VR 0.19: info banner - a special ability's result, or "Guard"
       while right grip + A is aimed at one of your ships */
    if (vr.worldInteractive && !vrWorldManagerActive() && SDL_GetTicks() >= vr.noticeUntilMs)
    {
        char const* title = NULL;
        char const* text = NULL;
        bool32 good = TRUE;

        if (SDL_GetTicks() < vr.infoUntilMs)
        {
            title = vr.infoTitle != NULL ? vr.infoTitle : "Special ability";
            text = vr.infoText;
            good = vr.infoGood;
        }
        if (title != NULL)
        {
            bool32 const wasPrim = primModeEnabled;
            fonthandle prevFont;
            rectangle r;
            sdword cx = MAIN_WindowWidth / 2, lh;

            primModeSet2();
            prevFont = fontMakeCurrent(vrCardFont());
            lh = fontHeight("Ay");
            r.x0 = cx - 190; r.x1 = cx + 190;
            r.y0 = 150; r.y1 = r.y0 + lh * 2 + 18;
            primRectSolid2(&r, colRGB(14, 22, 32));
            primRectOutline2(&r, 2, good ? colRGB(120, 230, 170) : colRGB(150, 160, 175));
            fontPrint(cx - fontWidth((char*)title) / 2, r.y0 + 6,
                      good ? colRGB(150, 255, 190) : colRGB(190, 200, 210), (char*)title);
            fontPrint(cx - fontWidth((char*)text) / 2, r.y0 + 10 + lh,
                      colRGB(210, 225, 235), (char*)text);
            fontMakeCurrent(prevFont);
            if (!wasPrim)
            {
                primModeClear2();
            }
        }
    }
    if (vrWorldTakeOrdersRefused() && vr.worldInteractive)
    {
        if (SDL_GetTicks() >= vr.noticeUntilMs)
        {
            vrHapticPulse(VR_HAND_RIGHT, 0.25f, 18000000);
            vrHapticPulse(VR_HAND_LEFT, 0.25f, 18000000);
        }
        vr.noticeUntilMs = SDL_GetTicks() + (vrTest.active ? 30000u : 2500u);
        SDL_Log("VR: order refused - %s", vrWorldOrdersLockReason());
    }
    if (!vr.worldInteractive || SDL_GetTicks() >= vr.noticeUntilMs
        || vrWorldManagerActive())
    {
        return;
    }
    snprintf(line, sizeof(line), "%s", vrWorldOrdersLockReason());
    primModeSet2();
    previousFont = fontMakeCurrent(vrCardFont());
    lineHeight = fontHeight("Ay");
    r.x0 = cx - 190; r.x1 = cx + 190;
    r.y0 = 150; r.y1 = r.y0 + lineHeight * 2 + 18;
    primRectSolid2(&r, colRGB(14, 22, 32));
    primRectOutline2(&r, 2, colRGB(255, 110, 90));
    fontPrint(cx - fontWidth((char*)title) / 2, r.y0 + 6, colRGB(255, 150, 120),
              (char*)title);
    fontPrint(cx - fontWidth(line) / 2, r.y0 + 10 + lineHeight,
              colRGB(210, 225, 235), line);
    fontMakeCurrent(previousFont);
    if (!wasPrimMode)
    {
        primModeClear2();
    }
    glFlush();
}

/* Bright border around the panel while a manager owns the screen. On device
   this separates the two ways a manager can look wrong: no border means the
   quad is not where the user is looking (or was not submitted), a border
   around empty space means the game drew nothing into the framebuffer. */
static void vrDrawManagerBorder(void)
{
    color const edge = colRGB(255, 140, 20);
    bool32 const wasPrimMode = primModeEnabled;
    /* prim2d works in logical window space, which maps to the whole
       framebuffer - and so to the whole quad - however it is scaled */
    sdword right = MAIN_WindowWidth - 1;
    sdword bottom = MAIN_WindowHeight - 1;

    if (!vr.worldInteractive || !vrWorldManagerActive())
    {
        return;
    }
    primModeSet2();
    primLineThick2(0, 2, right, 2, 5, edge);
    primLineThick2(0, bottom - 2, right, bottom - 2, 5, edge);
    primLineThick2(2, 0, 2, bottom, 5, edge);
    primLineThick2(right - 2, 0, right - 2, bottom, 5, edge);
    if (!wasPrimMode)
    {
        primModeClear2();
    }
    glFlush();
}

/*-----------------------------------------------------------------------------
    Wrist cards
----------------------------------------------------------------------------*/
static bool32 vrActionPressedHand(XrAction action, uword hand);
static void vrActionStick(uword hand, real32* x, real32* y);
static void vrHapticPulse(uword hand, real32 amplitude, XrDuration duration);

static void vrCardInit(void)
{
    vr.card[VR_CARD_SHIPS].winWidth = VR_SHIPLIST_WIN_W;
    vr.card[VR_CARD_SHIPS].winHeight = VR_SHIPLIST_WIN_H;
    vr.card[VR_CARD_SHIPS].widthMetres = VR_SHIPLIST_WIDTH;
    vr.card[VR_CARD_KEYS_L].winWidth = vr.card[VR_CARD_KEYS_R].winWidth = VR_KEYS_WIN_W;
    vr.card[VR_CARD_KEYS_L].winHeight = vr.card[VR_CARD_KEYS_R].winHeight = VR_KEYS_WIN_H;
    vr.card[VR_CARD_KEYS_L].widthMetres = vr.card[VR_CARD_KEYS_R].widthMetres = VR_KEYS_WIDTH;
}

/* Created on first use, like the eye buffers: a card is a convenience, so a
   failure here must never take the session down with it. */
static bool32 vrCardSwapchain(sdword index)
{
    vrcard* card = &vr.card[index];
    XrSwapchainCreateInfo createInfo;
    uint32_t i;

    if (card->swapchain != XR_NULL_HANDLE)
    {
        return TRUE;
    }
    if (card->failed)
    {
        return FALSE;
    }
    /* Size the swapchain to the framebuffer-space footprint of the layout so
       the blit out of it is exactly 1:1. It used to downscale (4x source into
       a 2x texture) with a LINEAR filter, which GLES forbids when the read
       buffer is multisampled - so MSAA would have silently broken every card. */
    if (MAIN_WindowWidth <= 0 || MAIN_WindowHeight <= 0)
    {
        card->failed = TRUE;
        return FALSE;
    }
    card->texWidth = card->winWidth * vr.width * VR_CARD_SS / MAIN_WindowWidth;
    card->texHeight = card->winHeight * vr.height * VR_CARD_SS / MAIN_WindowHeight;

    memset(&createInfo, 0, sizeof(createInfo));
    createInfo.type = XR_TYPE_SWAPCHAIN_CREATE_INFO;
    createInfo.usageFlags = XR_SWAPCHAIN_USAGE_SAMPLED_BIT
                          | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    /* Cards must share the world's colour space or the wrist panels drift
       away from the scene they sit in front of. */
    createInfo.format = vr.colorFormat;
    createInfo.sampleCount = 1;
    createInfo.width = card->texWidth;
    createInfo.height = card->texHeight;
    createInfo.faceCount = 1;
    createInfo.arraySize = 1;
    createInfo.mipCount = 1;
    if (XR_FAILED(xrCreateSwapchain(vr.session, &createInfo, &card->swapchain)))
    {
        SDL_Log("VR: card %d swapchain %dx%d failed", (int)index,
                (int)card->texWidth, (int)card->texHeight);
        card->swapchain = XR_NULL_HANDLE;
        card->failed = TRUE;
        return FALSE;
    }
    for (i = 0; i < VR_MAX_SWAPCHAIN_IMAGES; i++)
    {
        card->images[i].type = VR_TYPE_SWAPCHAIN_IMAGE;
    }
    if (XR_FAILED(xrEnumerateSwapchainImages(card->swapchain,
                                             VR_MAX_SWAPCHAIN_IMAGES,
                                             &card->imageCount,
                                             (XrSwapchainImageBaseHeader*)card->images)))
    {
        SDL_Log("VR: card %d image enumeration failed", (int)index);
        card->failed = TRUE;
        return FALSE;
    }
    SDL_Log("VR: card %d swapchain %dx%d with %u images, %.2fm wide",
            (int)index, (int)card->texWidth, (int)card->texHeight,
            card->imageCount, card->widthMetres);
    return TRUE;
}

static fonthandle vrCardFont(void)
{
    if (!vr.cardFontTried)
    {
        vr.cardFontTried = TRUE;
        vr.cardFont = frFontRegister("default.hff");
        SDL_Log("VR: card font handle %u", (unsigned)vr.cardFont);
    }
    return vr.cardFont;
}

/* One row of "label ... value" inside the card, in logical UI pixels */
static void vrCardRow(sdword x, sdword y, sdword width, char const* label,
                      char const* value, color labelColor, color valueColor)
{
    fontPrint(x, y, labelColor, (char*)label);
    if (value != NULL)
    {
        fontPrint(x + width - fontWidth((char*)value), y, valueColor,
                  (char*)value);
    }
}

/* Print text broken at spaces to fit a pixel width, stopping at maxY, and
   return the y below the last line drawn. Measured with fontWidthN over the
   very run fontPrintN then prints, so the break cannot disagree with the
   glyphs. A word longer than the width degrades to one character per line
   rather than looping. */
/* PC VR 0.34: fontPrintN's font-page path (the one the cards use) ignores
   its length and prints the whole string, so print a copy instead */
static void vrPrintN(sdword x, sdword y, color c, char const* text, sdword n)
{
    char line[256];

    if (n > (sdword)sizeof(line) - 1)
    {
        n = (sdword)sizeof(line) - 1;
    }
    memcpy(line, text, (size_t)n);
    line[n] = '\0';
    fontPrint(x, y, c, line);
}

static sdword vrCardWrapped(sdword x, sdword y, sdword width,
                            sdword lineHeight, color c, char const* text,
                            sdword maxY)
{
    sdword len = text != NULL ? (sdword)strlen(text) : 0;
    sdword start = 0;

    while (start < len && y + lineHeight <= maxY)
    {
        sdword fit = len - start;
        sdword brk;

        while (fit > 1 && fontWidthN((char*)text + start, fit) > width)
        {
            fit--;
        }
        if (start + fit < len)
        {
            for (brk = fit; brk > 1; brk--)
            {
                if (text[start + brk] == ' ')
                {
                    fit = brk;
                    break;
                }
            }
        }
        vrPrintN(x, y, c, text + start, fit);
        y += lineHeight;
        start += fit;
        while (start < len && text[start] == ' ')
        {
            start++;
        }
    }
    return y;
}

/* PC VR 0.34: the buttons each action is really bound to, read back from
   the runtime (SteamVR's binding screen may have changed any of them), so
   the Help tab and the controller cards never describe a button the player
   no longer has. Refreshed when the controllers change and every few
   seconds, which also catches edits made in the SteamVR dashboard while the
   game runs. */
enum
{
    VR_BIND_SELECT, VR_BIND_CONTEXT, VR_BIND_BACK, VR_BIND_STICKCLICK,
    VR_BIND_GRIP, VR_BIND_PAUSE, VR_BIND_SPECIAL, VR_BIND_VIEW,
    VR_BIND_ATTACK, VR_BIND_GUARD, VR_BIND_GROUPS, VR_BIND_STICK,
    VR_BIND_COUNT
};
#define VR_BIND_NAME 48

static struct
{
    char   name[VR_BIND_COUNT][VR_HAND_COUNT][VR_BIND_NAME];
    Uint32 nextMs;
    bool32 dirty;
} vrBind = { {{{0}}}, 0, TRUE };

static XrAction vrBindActionOf(sdword b)
{
    switch (b)
    {
        case VR_BIND_SELECT:     return vr.selectAction;
        case VR_BIND_CONTEXT:    return vr.contextAction;
        case VR_BIND_BACK:       return vr.backAction;
        case VR_BIND_STICKCLICK: return vr.stickClickAction;
        case VR_BIND_GRIP:       return vr.gripAction;
        case VR_BIND_PAUSE:      return vr.pauseAction;
        case VR_BIND_SPECIAL:    return vr.undoAction;
        case VR_BIND_VIEW:       return vr.viewModeAction;
        case VR_BIND_ATTACK:     return vr.attackAction;
        case VR_BIND_GUARD:      return vr.guardAction;
        case VR_BIND_GROUPS:     return vr.groupsAction;
        case VR_BIND_STICK:      return vr.stickAction;
        default:                 return XR_NULL_HANDLE;
    }
}

/* "A Button" -> "A", "Left Index Controller Trigger" -> "Trigger": the
   card has room for a short name, and which hand it is on is shown
   separately. Runtimes differ in how much of the name they give, whatever
   was asked for. */
static void vrBindTidy(char* name)
{
    /* the hand only at the front: "D-Pad Left Button" is a direction */
    static char const* const hands[] = { "Left Hand ", "Right Hand ", "Left ", "Right " };
    static char const* const drop[] = {
        "Valve Index Controller ", "Index Controller ", "Oculus Touch Controller ",
        "Oculus Touch ", "Touch Controller ", "Vive Controller ", "HTC Vive ",
        "Windows Mixed Reality Controller ", "Mixed Reality Controller ",
        "Motion Controller ", "Steam Frame Controller ", "Frame Controller ",
        "Controller ", " Button", " button",
    };
    uword d, pass;
    char original[128];

    strncpy(original, name, sizeof(original) - 1);
    original[sizeof(original) - 1] = '\0';
    for (pass = 0; pass < 2; pass++)            /* before and after the controller's name */
    {
        for (d = 0; d < sizeof(hands) / sizeof(hands[0]); d++)
        {
            if (strncmp(name, hands[d], strlen(hands[d])) == 0)
            {
                memmove(name, name + strlen(hands[d]), strlen(name + strlen(hands[d])) + 1);
                break;
            }
        }
        if (pass > 0)
        {
            break;
        }
        for (d = 0; d < sizeof(drop) / sizeof(drop[0]); d++)
        {
            char* at;

            while ((at = strstr(name, drop[d])) != NULL)
            {
                memmove(at, at + strlen(drop[d]), strlen(at + strlen(drop[d])) + 1);
            }
        }
    }
    while (name[0] == ' ')
    {
        memmove(name, name + 1, strlen(name));
    }
    if (name[0] == '\0')
    {
        strcpy(name, original);             /* nothing left: keep it whole */
    }
}

/* The default layouts (vrCreateActions), by controller, as names */
static bool32 vrBindDefaults(char const* profile,
                             char out[VR_BIND_COUNT][VR_HAND_COUNT][VR_BIND_NAME])
{
    typedef char const* vrbindtable[VR_BIND_COUNT][VR_HAND_COUNT];
    /* select, move, back, stick click, add, pause, special, sensor view,
       attack, guard, groups, stick */
    static vrbindtable const touch = {
        { "Trigger", "Trigger" }, { "", "A" }, { "Menu", "B" },
        { "Thumbstick click", "Thumbstick click" }, { "Grip", "Grip" }, { "", "" },
        { "", "" }, { "X", "" }, { "Y", "" }, { "Grip", "" }, { "", "" },
        { "Thumbstick", "Thumbstick" },
    };
    static vrbindtable const index = {
        { "Trigger", "Trigger" }, { "", "A" }, { "Trackpad Right", "B" },
        { "Thumbstick click", "Thumbstick click" }, { "Grip", "Grip" }, { "Trackpad Up", "" },
        { "Trackpad Down", "" }, { "A", "" }, { "B", "" }, { "", "Trackpad squeeze" },
        { "Trackpad Left", "" }, { "Thumbstick", "Thumbstick" },
    };
    static vrbindtable const indexPress = {
        { "Trigger", "Trigger" }, { "", "A" }, { "Trackpad squeeze", "B" },
        { "Thumbstick click", "Thumbstick click" }, { "Grip", "Grip" }, { "", "" },
        { "", "" }, { "A", "" }, { "B", "" }, { "", "Trackpad squeeze" },
        { "", "" }, { "Thumbstick", "Thumbstick" },
    };
    static vrbindtable const frame = {
        { "Trigger", "Trigger" }, { "", "A" }, { "D-pad Right / View", "B" },
        { "Thumbstick click", "Thumbstick click" }, { "Grip", "Grip" }, { "D-pad Up", "" },
        { "D-pad Down", "" }, { "", "Y" }, { "", "X" }, { "", "Shoulder" },
        { "D-pad Left", "" }, { "Thumbstick", "Thumbstick" },
    };
    static vrbindtable const vive = {
        { "Trigger", "Trigger" }, { "", "Trackpad click" }, { "Menu", "Menu" },
        { "Trackpad click", "" }, { "", "Grip" }, { "", "" },
        { "", "" }, { "Grip", "" }, { "", "" }, { "", "" }, { "", "" },
        { "Trackpad", "Trackpad" },
    };
    static vrbindtable const wmr = {
        { "Trigger", "Trigger" }, { "", "Trackpad click" }, { "Menu", "Menu" },
        { "Thumbstick click", "Thumbstick click" }, { "", "Grip" }, { "", "" },
        { "", "" }, { "Trackpad click", "" }, { "Grip", "" }, { "", "" }, { "", "" },
        { "Thumbstick", "Thumbstick" },
    };
    vrbindtable const* table = NULL;
    sdword b;
    uword hand;

    if (strstr(profile, "frame") != NULL)              table = &frame;
    else if (strstr(profile, "index") != NULL)         table = vr.dpadExtension ? &index : &indexPress;
    else if (strstr(profile, "touch") != NULL)         table = &touch;
    else if (strstr(profile, "vive") != NULL)          table = &vive;
    else if (strstr(profile, "motion_controller") != NULL
             || strstr(profile, "wmr") != NULL)        table = &wmr;
    if (table == NULL)
    {
        return FALSE;
    }
    for (b = 0; b < VR_BIND_COUNT; b++)
    {
        for (hand = 0; hand < VR_HAND_COUNT; hand++)
        {
            strncpy(out[b][hand], (*table)[b][hand], VR_BIND_NAME - 1);
            out[b][hand][VR_BIND_NAME - 1] = '\0';
        }
    }
    return TRUE;
}

static void vrBindRefresh(void)
{
    /* one action per frame, so a slow runtime query never costs a frame */
    static char fresh[VR_BIND_COUNT][VR_HAND_COUNT][VR_BIND_NAME];
    static sdword cursor = -1;
    Uint32 now = SDL_GetTicks();
    sdword b;

    if (vr.session == XR_NULL_HANDLE)
    {
        return;
    }
    if (vrBind.dirty)
    {
        vrBind.dirty = FALSE;
        cursor = 0;                                 /* (re)start a sweep */
    }
    else if (cursor < 0)
    {
        if ((sdword)(now - vrBind.nextMs) < 0)
        {
            return;
        }
        cursor = 0;
    }
    /* test aid: HW_VR_TEST_BINDS=touch|index|frame|vive|wmr stands in for
       the names a real runtime reports (the simulator has no controllers) */
    if (vrTest.active && getenv("HW_VR_TEST_BINDS") != NULL)
    {
        cursor = -1;
        vrBind.nextMs = now + 3000u;
        vrBindDefaults(getenv("HW_VR_TEST_BINDS"), vrBind.name);
        return;
    }
    b = cursor;
    {
        XrBoundSourcesForActionEnumerateInfo info;
        XrPath sources[16];
        uint32_t count = 0, k;
        uword hand;

        for (hand = 0; hand < VR_HAND_COUNT; hand++)
        {
            fresh[b][hand][0] = '\0';
        }
        memset(&info, 0, sizeof(info));
        info.type = XR_TYPE_BOUND_SOURCES_FOR_ACTION_ENUMERATE_INFO;
        info.action = vrBindActionOf(b);
        if (info.action == XR_NULL_HANDLE
            || XR_FAILED(xrEnumerateBoundSourcesForAction(vr.session, &info, 16, &count, sources)))
        {
            count = 0;
        }
        for (k = 0; k < count && k < 16; k++)
        {
            char path[XR_MAX_PATH_LENGTH];
            char label[128];
            uint32_t len = 0;
            XrInputSourceLocalizedNameGetInfo nameInfo;
            char* slot;

            path[0] = '\0';
            if (XR_FAILED(xrPathToString(vr.instance, sources[k], sizeof(path), &len, path)))
            {
                continue;
            }
            if (strncmp(path, "/user/hand/left/", 16) == 0)
            {
                hand = VR_HAND_LEFT;
            }
            else if (strncmp(path, "/user/hand/right/", 17) == 0)
            {
                hand = VR_HAND_RIGHT;
            }
            else
            {
                continue;
            }
            memset(&nameInfo, 0, sizeof(nameInfo));
            nameInfo.type = XR_TYPE_INPUT_SOURCE_LOCALIZED_NAME_GET_INFO;
            nameInfo.sourcePath = sources[k];
            nameInfo.whichComponents = XR_INPUT_SOURCE_LOCALIZED_NAME_COMPONENT_BIT;
            label[0] = '\0';
            if (XR_FAILED(xrGetInputSourceLocalizedName(vr.session, &nameInfo,
                                                        sizeof(label), &len, label))
                || label[0] == '\0')
            {
                /* no name from the runtime: the last part of the path */
                char const* tail = strstr(path, "/input/");

                strncpy(label, tail != NULL ? tail + 7 : path, sizeof(label) - 1);
                label[sizeof(label) - 1] = '\0';
            }
            vrBindTidy(label);
            if (b == VR_BIND_STICKCLICK && strstr(label, "lick") == NULL
                && strstr(label, "ress") == NULL && strlen(label) + 7 < sizeof(label))
            {
                strcat(label, " click");            /* not the stick itself */
            }
            slot = fresh[b][hand];
            {
                /* the same control twice (e.g. click and value): skip */
                char padded[VR_BIND_NAME + 8], want[136];

                snprintf(padded, sizeof(padded), " / %s / ", slot);
                snprintf(want, sizeof(want), " / %s / ", label);
                if (strstr(padded, want) != NULL)
                {
                    continue;
                }
            }
            if (slot[0] != '\0' && strlen(slot) + 3 + strlen(label) < VR_BIND_NAME)
            {
                strcat(slot, " / ");
                strcat(slot, label);
            }
            else if (slot[0] == '\0')
            {
                strncpy(slot, label, VR_BIND_NAME - 1);
                slot[VR_BIND_NAME - 1] = '\0';
            }
        }
    }
    if (++cursor < VR_BIND_COUNT)
    {
        return;
    }
    cursor = -1;
    vrBind.nextMs = now + 3000u;
    {
        /* A runtime that binds the controllers but can't say to what (the
           OpenXR calls are optional in practice): show the default layout
           for the controller in use rather than "not bound" everywhere. */
        static char const zero[VR_BIND_COUNT][VR_HAND_COUNT][VR_BIND_NAME];

        if (memcmp(fresh, zero, sizeof(fresh)) == 0)
        {
            XrInteractionProfileState state;
            char profile[XR_MAX_PATH_LENGTH];
            uint32_t len = 0;
            uword hand;

            for (hand = 0; hand < VR_HAND_COUNT; hand++)
            {
                memset(&state, 0, sizeof(state));
                state.type = XR_TYPE_INTERACTION_PROFILE_STATE;
                profile[0] = '\0';
                if (XR_SUCCEEDED(xrGetCurrentInteractionProfile(vr.session, vr.handPath[hand], &state))
                    && state.interactionProfile != XR_NULL_PATH
                    && XR_SUCCEEDED(xrPathToString(vr.instance, state.interactionProfile,
                                                   sizeof(profile), &len, profile))
                    && vrBindDefaults(profile, fresh))
                {
                    break;
                }
            }
        }
    }
    if (memcmp(fresh, vrBind.name, sizeof(fresh)) != 0)
    {
        static char const* const what[VR_BIND_COUNT] = {
            "select", "move", "back", "stick click", "add", "pause", "special",
            "sensor view", "attack", "guard", "groups", "stick"
        };

        memcpy(vrBind.name, fresh, sizeof(fresh));
        for (b = 0; b < VR_BIND_COUNT; b++)
        {
            SDL_Log("VR: %-11s left [%s] right [%s]", what[b],
                    vrBind.name[b][VR_HAND_LEFT], vrBind.name[b][VR_HAND_RIGHT]);
        }
    }
}

/* The bound name on one physical hand, or NULL when nothing is bound there */
static char const* vrBindOn(sdword b, uword hand)
{
    return vrBind.name[b][hand][0] != '\0' ? vrBind.name[b][hand] : NULL;
}

/* PC VR 0.36: left-handed mode on controllers whose two hands differ. The
   trigger, grip and stick click follow the main hand (vrPhys); a layout that
   only has one of them on one hand would lose it there, so it is used
   wherever it is:
   - add-to-selection with a grip on one hand only (Vive, WMR): that grip;
   - a single stick click (Vive): the pause / focus one, not follow.
   Returns the physical hand, or VR_HAND_COUNT for nowhere. */
static uword vrRoleHand(sdword b, uword role)
{
    uword phys = vrPhys(role), other = (uword)(VR_HAND_COUNT - 1 - phys);

    if (!vrLeftHanded)
    {
        return phys;
    }
    if (b == VR_BIND_GRIP && role == VR_HAND_RIGHT
        && vrBindOn(b, phys) == NULL && vrBindOn(b, other) != NULL)
    {
        return other;
    }
    if (b == VR_BIND_STICKCLICK)
    {
        bool32 here = vrBindOn(b, phys) != NULL, there = vrBindOn(b, other) != NULL;

        if (role == VR_HAND_LEFT && !here && there)
        {
            return other;
        }
        if (role == VR_HAND_RIGHT && here && !there)
        {
            return VR_HAND_COUNT;
        }
    }
    return phys;
}

/* PC VR 0.36: is guard on the very control that adds to the selection? On
   Quest the left grip is guard and, left-handed, also the main hand's grip.
   Guard then moves to the other grip. Returns the physical hand whose grip
   stands in for guard, or VR_HAND_COUNT when nothing clashes. */
static uword vrGuardGripHand(void)
{
    uword add = vrRoleHand(VR_BIND_GRIP, VR_HAND_RIGHT);
    char const* guard;
    char const* grip;

    if (!vrLeftHanded || add >= VR_HAND_COUNT)
    {
        return VR_HAND_COUNT;
    }
    guard = vrBindOn(VR_BIND_GUARD, add);
    grip = vrBindOn(VR_BIND_GRIP, add);
    if (guard == NULL || grip == NULL || strcmp(guard, grip) != 0
        || vrBindOn(VR_BIND_GRIP, (uword)(VR_HAND_COUNT - 1 - add)) == NULL)
    {
        return VR_HAND_COUNT;
    }
    return (uword)(VR_HAND_COUNT - 1 - add);
}

/* What an action's button is called on a physical hand, once left-handed
   mode has had its say: the Help tab and controller cards use these. */
static char const* vrBindShown(sdword b, uword hand)
{
    if (b == VR_BIND_GUARD && vrGuardGripHand() < VR_HAND_COUNT)
    {
        return hand == vrGuardGripHand() ? vrBindOn(VR_BIND_GRIP, hand) : NULL;
    }
    return vrBindOn(b, hand);
}

/* Every bound button for an action, "L Y" or "L Menu, R B"; "Tablet" when
   the player has left it unbound (callers show that as "not bound") */
static char const* vrBindText(sdword b, char* out, size_t size)
{
    static char const* const prefix[VR_HAND_COUNT] = { "L ", "R " };
    uword hand;

    out[0] = '\0';
    for (hand = 0; hand < VR_HAND_COUNT; hand++)
    {
        char const* name = vrBindShown(b, hand);

        if (name == NULL)
        {
            continue;
        }
        if (out[0] != '\0')
        {
            strncat(out, ", ", size - strlen(out) - 1);
        }
        strncat(out, prefix[hand], size - strlen(out) - 1);
        {
            /* on both hands: the first button of each, to fit the row */
            bool32 both = vrBindShown(b, VR_HAND_LEFT) != NULL
                       && vrBindShown(b, VR_HAND_RIGHT) != NULL;
            char const* slash = both ? strstr(name, " / ") : NULL;
            size_t n = slash != NULL ? (size_t)(slash - name) : strlen(name);
            size_t room = size - strlen(out) - 1;

            strncat(out, name, n < room ? n : room);
        }
    }
    if (out[0] == '\0')
    {
        strncpy(out, "Tablet", size - 1);
        out[size - 1] = '\0';
    }
    return out;
}

/* One physical hand only: "R Trigger"; "-" when not on that hand */
static char const* vrBindHandText(sdword b, uword hand, char* out, size_t size)
{
    char const* name = vrBindOn(b, hand);

    snprintf(out, size, "%s%s", name != NULL ? (hand == VR_HAND_LEFT ? "L " : "R ") : "",
             name != NULL ? name : "-");
    return out;
}

/* fontPrint clipped to a width, so a long button name cannot run into the
   description beside it */
static void vrPrintFit(sdword x, sdword y, color c, char const* text, sdword width)
{
    sdword n = (sdword)strlen(text);

    while (n > 1 && fontWidthN((char*)text, n) > width)
    {
        n--;
    }
    vrPrintN(x, y, c, text, n);
}

/* The button that pauses, spelt out: "left D-Pad Up", "right Thumbstick click" */
static void vrPauseKeyText(char* out, size_t size)
{
    sdword b = vr.pauseOnDpad ? VR_BIND_PAUSE : VR_BIND_STICKCLICK;
    uword hand = vr.pauseOnDpad ? VR_HAND_LEFT : vrRoleHand(b, VR_HAND_LEFT);

    if (vr.pauseOnDpad && vrBindOn(b, hand) == NULL)
    {
        hand = VR_HAND_RIGHT;
    }
    if (hand >= VR_HAND_COUNT || vrBindOn(b, hand) == NULL)
    {
        snprintf(out, size, "%s", vr.pauseOnDpad ? "pause button" : "stick click");
        return;
    }
    snprintf(out, size, "%s %s", hand == VR_HAND_LEFT ? "left" : "right", vrBindOn(b, hand));
}

static bool32 vrActionBound(XrAction action, uword hand);

static void vrCardDrawControls(vrcard const* card, sdword top)
{
    /* PC VR 0.34: every key named here is read back from the runtime, so a
       player who rebinds in SteamVR sees their own buttons. POINT is the
       laser hand (right, or left in left-handed mode), VIEW the other one;
       ALL lists every hand the action is on. */
    enum { ALL = -1, POINT = -2, VIEW = -3, PHYS_LEFT = VR_HAND_LEFT,
           PHYS_RIGHT = VR_HAND_RIGHT, HEAD = -4, GAP = -5 };
    struct { sdword b; sdword hand; char const* suffix; char const* what; } rows[] = {
        { 0, HEAD, NULL, "SELECT AND ORDER" },
        { VR_BIND_SELECT,     POINT, "",       "on a ship: select (twice: all)" },
        { VR_BIND_SELECT,     POINT, " drag",  "select box (green)" },
        { VR_BIND_GRIP,       POINT, " hold",  "+ select: add to selection" },
        { VR_BIND_CONTEXT,    ALL,   "",       "move: tap, aim, tap" },
        { VR_BIND_ATTACK,     ALL,   "",       "attack (hold: attack box)" },
        { VR_BIND_GUARD,      ALL,   "",       "on own ship: guard (hold: box)" },
        { VR_BIND_SPECIAL,    ALL,   "",       "special ability" },
        { VR_BIND_GROUPS,     ALL,   "",       "next group (hold: warships)" },
        { VR_BIND_BACK,       ALL,   "",       "cancel / back / skip cutscene" },
        { 0, GAP, NULL, NULL },
        { 0, HEAD, NULL, "VIEW" },
        { VR_BIND_STICK,      POINT, "",       "turn / zoom" },
        { VR_BIND_STICK,      VIEW,  "",       "glide (laser on ship: zoom)" },
        { VR_BIND_SELECT,     VIEW,  "",       "follow what it points at" },
        { VR_BIND_SELECT,     VIEW,  " drag",  "focus box (yellow)" },
        { VR_BIND_STICKCLICK, POINT, "",       "follow the selection" },
        { VR_BIND_STICKCLICK, VIEW,  "",       NULL },
        { VR_BIND_PAUSE,      ALL,   "",       "pause / resume" },
        { VR_BIND_VIEW,       ALL,   "",       "sensor view" },
        { VR_BIND_BACK,       PHYS_LEFT, "",   "game menu" },
        { 0, GAP, NULL, NULL },
        { 0, HEAD, NULL, "CHANGE BUTTONS" },
    };
    sdword const count = (sdword)(sizeof(rows) / sizeof(rows[0]));
    color const heading = colRGB(120, 230, 255);
    color const label = colRGB(210, 225, 235);
    color const value = colRGB(255, 205, 110);
    color const dim = colRGB(130, 145, 155);
    sdword lineHeight = fontHeight("Ay");
    sdword inner = 10;
    sdword keyW = 124;
    sdword width = card->winWidth - inner * 2;
    sdword bottom = card->winHeight - inner;
    sdword y = top + 2;
    sdword i;

    if (lineHeight <= 0)
    {
        lineHeight = 12;
    }
    for (i = 0; i < count && y + lineHeight < bottom; i++)
    {
        char key[96];
        char const* what = rows[i].what;
        sdword hand = rows[i].hand;
        bool32 bound;

        if (hand == HEAD)
        {
            fontPrint(inner, y, heading, (char*)what);
            y += lineHeight;
            continue;
        }
        if (hand == GAP)
        {
            y += lineHeight / 2;
            continue;
        }
        if (hand == POINT || hand == VIEW)
        {
            uword role = hand == POINT ? VR_HAND_RIGHT : VR_HAND_LEFT;

            hand = (sdword)vrRoleHand(rows[i].b, role);     /* 0.36 */
            if (hand >= VR_HAND_COUNT)
            {
                continue;               /* this controller has no such button */
            }
        }
        if (hand == ALL)
        {
            vrBindText(rows[i].b, key, sizeof(key));
            bound = strcmp(key, "Tablet") != 0;
        }
        else
        {
            bound = vrBindOn(rows[i].b, (uword)hand) != NULL;
            vrBindHandText(rows[i].b, (uword)hand, key, sizeof(key));
        }
        if (rows[i].b == VR_BIND_STICKCLICK && what == NULL)
        {
            what = vr.pauseOnDpad ? "focus on selection" : "pause (hold: focus)";
        }
        if (!bound)
        {
            if (rows[i].b == VR_BIND_PAUSE)
            {
                continue;                       /* the stick click pauses */
            }
            if (rows[i].b == VR_BIND_ATTACK && vrBindOn(VR_BIND_BACK, VR_HAND_RIGHT) != NULL)
            {
                /* no attack button: right back attacks with nothing to cancel */
                vrBindHandText(VR_BIND_BACK, VR_HAND_RIGHT, key, sizeof(key));
                what = "nothing to cancel: attack";
                bound = TRUE;
            }
            else if (rows[i].b == VR_BIND_SPECIAL)
            {
                strcpy(key, "Tablet: Orders");      /* 0.34.1: say where it is */
                bound = TRUE;
            }
            else if (rows[i].b == VR_BIND_GROUPS)
            {
                strcpy(key, "Tablet: Ships");
                bound = TRUE;
            }
            else if (rows[i].b == VR_BIND_GUARD)
            {
                strcpy(key, "Tablet: Orders");      /* 0.35 */
                what = "Guard, then trigger a ship";
                bound = TRUE;
            }
            else
            {
                strcpy(key, "not bound");
            }
        }
        else if (rows[i].suffix != NULL && rows[i].suffix[0] != '\0')
        {
            strncat(key, rows[i].suffix, sizeof(key) - strlen(key) - 1);
        }
        vrPrintFit(inner, y, bound ? value : dim, key, keyW);
        vrPrintFit(inner + keyW + 6, y, bound ? label : dim, what, width - keyW - 6);
        y += lineHeight;
    }
    if (i == count)
    {
        y = vrCardWrapped(inner, y, width, lineHeight, label,
                          "SteamVR > Settings > Controllers > Manage Controller "
                          "Bindings, then choose Homeworld. Any action can go on "
                          "any button; this page updates to match.", bottom);
    }
    if (i < count && !vr.cardOverflowLogged)
    {
        vr.cardOverflowLogged = TRUE;
        SDL_Log("VR: controls card OVERFLOW: only %d of %d rows fit "
                "(lineHeight=%d, have %d)", (int)i, (int)count, (int)lineHeight,
                (int)card->winHeight);
    }
}


static void vrCardDrawStatus(vrcard const* card, sdword top)
{
    color const heading = colRGB(120, 230, 255);
    color const label = colRGB(210, 225, 235);
    color const value = colRGB(255, 205, 110);
    sdword lineHeight = fontHeight("Ay");
    sdword inner = 10;
    sdword width = card->winWidth - inner * 2;
    sdword y = top + 2;
    char text[64];

    if (lineHeight <= 0)
    {
        lineHeight = 12;
    }
    fontPrint(inner, y, heading, "FLEET STATUS");
    y += lineHeight + lineHeight / 3;

    if (universe.curPlayerPtr == NULL)
    {
        fontPrint(inner, y, label, "no player");
        return;
    }
    sprintf(text, "%d", (int)universe.curPlayerPtr->resourceUnits);
    vrCardRow(inner, y, width, "resource units", text, label, value);
    y += lineHeight;

    sprintf(text, "%d", (int)universe.curPlayerPtr->totalships);
    vrCardRow(inner, y, width, "ships", text, label, value);
    y += lineHeight;

    sprintf(text, "%d", (int)selSelected.numShips);
    vrCardRow(inner, y, width, "selected", text, label, value);
    y += lineHeight;

    sprintf(text, "%d", (int)universe.curPlayerPtr->sensorLevel);
    vrCardRow(inner, y, width, "sensors level", text, label, value);
    y += lineHeight;

    sprintf(text, "%d", (int)universe.curPlayerPtr->classtotals[CLASS_Fighter]);
    vrCardRow(inner, y, width, "fighters", text, label, value);
    y += lineHeight;

    sprintf(text, "%d", (int)universe.curPlayerPtr->classtotals[CLASS_Corvette]);
    vrCardRow(inner, y, width, "corvettes", text, label, value);
    y += lineHeight;

    sprintf(text, "%d", (int)universe.curPlayerPtr->classtotals[CLASS_Frigate]);
    vrCardRow(inner, y, width, "frigates", text, label, value);
    y += lineHeight;

    /* While an order is being placed, depth is the one thing stereo cannot
       convey: past ~10m of hologram the disparity is indistinguishable from
       infinity, so the number is the only real feedback the player gets. */
    if (vrWorldMoveActive())
    {
        color const active = colRGB(120, 255, 170);

        y += lineHeight / 3;
        sprintf(text, "%d", (int)vrWorldCursorDist());
        vrCardRow(inner, y, width, "order depth", text, active, active);
        y += lineHeight;
    }

    /* Mission objectives. Homeworld shows these in a task bar list that
       shares one slot with the Hyperspace button - see tbSetupHyperspace -
       so on any mission where the player can hyperspace they are scrolled
       off entirely and there is no way to read them at all. The right wrist
       is always up and owns nothing else, so they live here instead. */
    if (singlePlayerGame && objectivesUsed > 0 && objectives != NULL)
    {
        color const done = colRGB(120, 255, 170);
        color const secondary = colRGB(150, 165, 180);
        sdword const maxY = card->winHeight - inner;
        sdword const mark = fontWidth("[x] ");
        sdword i;

        y += lineHeight / 2;
        fontPrint(inner, y, heading, "OBJECTIVES");
        y += lineHeight + lineHeight / 3;

        for (i = 0; i < objectivesUsed && y + lineHeight <= maxY; i++)
        {
            Objective const* objective = objectives[i];
            color c;

            if (objective == NULL || objective->description == NULL)
            {
                continue;
            }
            c = objective->status ? done
              : (objective->primary ? label : secondary);
            fontPrint(inner, y, c, objective->status ? "[x]" : "[ ]");
            y = vrCardWrapped(inner + mark, y, width - mark, lineHeight, c,
                              objective->description, maxY);
            y += lineHeight / 4;
        }
    }
}

/*-----------------------------------------------------------------------------
    Ship list (PC VR 0.9): the current selection, grouped by ship type, on a
    small tablet held in the left hand and worked with the right hand's ray.

    One layout routine serves both drawing and hit-testing, so what is drawn
    and what a trigger pull lands on can never disagree. Geometry is fixed in
    layout pixels rather than measured from the font, because hit-testing
    runs during input, when no font is current.
----------------------------------------------------------------------------*/
#define VR_LIST_ROW_H        24
#define VR_LIST_TOP          34
#define VR_LIST_ROWS_BOTTOM  286   /* PC VR 0.14: room for the formation row */
#define VR_LIST_MAX_ITEMS    96
#define VR_LIST_MAX_TYPES    32

typedef enum
{
    VR_LI_NONE = 0,
    VR_LI_EXPAND,           /* open / close a type's ships */
    VR_LI_ONLY_TYPE,        /* keep only this type */
    VR_LI_ADD_TYPE,         /* add every ship of this type in view */
    VR_LI_REMOVE_TYPE,
    VR_LI_ONLY_SHIP,
    VR_LI_REMOVE_SHIP,
    VR_LI_ALL,
    VR_LI_CLEAR,
    VR_LI_FOCUS,
    VR_LI_GROUP,            /* value = group number: select it (PC VR 0.29) */
    VR_LI_GROUP_SET,        /* PC VR 0.29: value = group number: assign the selection */
    VR_LI_TASKBAR,          /* PC VR 0.29: open / close the game's task bar */
    VR_LI_GUARDPICK,        /* PC VR 0.35: guard from the tablet */
    VR_LI_QUICKSAVE,        /* PC VR 0.36 */
    VR_LI_TAB,              /* value = tab */
    VR_LI_SETTING_DOWN,     /* value = setting */
    VR_LI_SETTING_UP,
    VR_LI_FORMATION,
    VR_LI_COMMAND
} vrlistkind;

#define VR_TAB_SHIPS     0
#define VR_TAB_ORDERS    1      /* PC VR 0.14 */
#define VR_TAB_FLEET     2
#define VR_TAB_CONTROLS  3      /* shown as "Help" */
#define VR_TAB_SETTINGS  4      /* shown as "Comfort" (PC VR 0.28) */
#define VR_TAB_DISPLAY   5      /* PC VR 0.28: graphics and display settings */
#define VR_TAB_COUNT     6

typedef struct {
    vrlistkind kind;
    sdword     x0, y0, x1, y1;
    sdword     value;       /* ship type or group number */
    void*      ship;
} vrlistitem;

typedef struct {
    sdword shiptype;
    sdword count;
    real32 healthSum;
} vrlisttype;

static vrlistitem vrListItems[VR_LIST_MAX_ITEMS];
static sdword     vrListItemCount;
static bool32     vrListExpanded[TOTAL_NUM_SHIPS];

static real32 vrShipHealth(Ship const* ship)
{
    real32 max = ship->staticinfo != NULL ? ship->staticinfo->maxhealth : 0.0f;

    if (!(max > 0.0f))
    {
        return 1.0f;
    }
    return ship->health / max < 0.0f ? 0.0f
         : (ship->health / max > 1.0f ? 1.0f : ship->health / max);
}

static void vrListAdd(vrlistkind kind, sdword x0, sdword y0, sdword x1, sdword y1,
                      sdword value, void* ship)
{
    vrlistitem* item;

    if (vrListItemCount >= VR_LIST_MAX_ITEMS)
    {
        return;
    }
    item = &vrListItems[vrListItemCount++];
    item->kind = kind;
    item->x0 = x0; item->y0 = y0; item->x1 = x1; item->y1 = y1;
    item->value = value;
    item->ship = ship;
}

static void vrListBar(sdword x0, sdword y, sdword x1, real32 fraction)
{
    rectangle back, fill;
    color c = fraction > 0.66f ? colRGB(90, 220, 120)
            : (fraction > 0.33f ? colRGB(240, 200, 70) : colRGB(240, 80, 70));

    back.x0 = x0; back.x1 = x1; back.y0 = y + 7; back.y1 = y + 14;
    primRectSolid2(&back, colRGB(30, 40, 50));
    fill = back;
    fill.x1 = x0 + (sdword)((real32)(x1 - x0) * fraction);
    if (fill.x1 > fill.x0)
    {
        primRectSolid2(&fill, c);
    }
}

static void vrListButton(sdword x0, sdword y0, sdword x1, sdword y1,
                         char const* label, bool32 hover, bool32 draw)
{
    rectangle r;

    if (!draw)
    {
        return;
    }
    r.x0 = x0; r.y0 = y0; r.x1 = x1; r.y1 = y1;
    primRectSolid2(&r, hover ? colRGB(40, 96, 130) : colRGB(20, 34, 46));
    primRectOutline2(&r, 1, hover ? colRGB(120, 214, 255) : colRGB(60, 100, 130));
    fontPrint((x0 + x1) / 2 - fontWidth((char*)label) / 2,
              (y0 + y1) / 2 - fontHeight("Ay") / 2,
              hover ? colRGB(255, 238, 165) : colRGB(228, 238, 246), (char*)label);
}

/* PC VR 0.29: the groups - a number button per group that selects it,
   showing how many ships are in it (dim when empty), and a Set button under
   each that makes the current selection that group. On the Ships and Fleet
   tabs. 60 px tall. */
static void vrGroupRows(sdword y, bool32 draw)
{
    sdword i;
    char text[16];

    if (draw)
    {
        fontPrint(8, y + 10, colRGB(150, 165, 180), "Groups");
    }
    for (i = 1; i <= 9; i++)
    {
        sdword x0 = 62 + (i - 1) * 30, x1 = x0 + 27;
        sdword count = vrWorldGroupSize(i);
        bool32 hover;

        vrListAdd(VR_LI_GROUP, x0, y, x1, y + 34, i, NULL);
        hover = vr.listHover == vrListItemCount - 1;
        if (draw)
        {
            rectangle r;
            sdword lh = fontHeight("Ay");

            r.x0 = x0; r.y0 = y; r.x1 = x1; r.y1 = y + 34;
            primRectSolid2(&r, hover ? colRGB(40, 96, 130)
                                     : (count > 0 ? colRGB(24, 48, 64) : colRGB(14, 22, 30)));
            primRectOutline2(&r, 1, hover ? colRGB(120, 214, 255)
                                          : (count > 0 ? colRGB(90, 170, 210) : colRGB(44, 64, 80)));
            sprintf(text, "%d", (int)i);
            fontPrint((x0 + x1) / 2 - fontWidth(text) / 2, y + 3,
                      count > 0 ? colRGB(255, 238, 165) : colRGB(110, 125, 140), text);
            if (count > 0)
            {
                sprintf(text, "%d", (int)count);
                fontPrint((x0 + x1) / 2 - fontWidth(text) / 2, y + 31 - lh,
                          colRGB(170, 215, 235), text);
            }
        }
        vrListAdd(VR_LI_GROUP_SET, x0, y + 38, x1, y + 60, i, NULL);
        vrListButton(x0, y + 38, x1, y + 60, "Set",
                     vr.listHover == vrListItemCount - 1, draw && selSelected.numShips > 0);
        if (draw && selSelected.numShips == 0)
        {
            rectangle r;

            r.x0 = x0; r.y0 = y + 38; r.x1 = x1; r.y1 = y + 60;
            primRectOutline2(&r, 1, colRGB(36, 50, 62));
            fontPrint((x0 + x1) / 2 - fontWidth("Set") / 2, y + 49 - fontHeight("Ay") / 2,
                      colRGB(70, 82, 94), "Set");
        }
    }
}

/* Lay the list out, recording every hit box; draw it too when asked. */
static void vrShipListLayout(vrcard const* card, bool32 draw)   /* Ships tab */
{
    vrlisttype types[VR_LIST_MAX_TYPES];
    sdword typeCount = 0, i, j, row = 0, y;
    sdword const width = card->winWidth;
    sdword const visibleRows = (VR_LIST_ROWS_BOTTOM - VR_LIST_TOP) / VR_LIST_ROW_H;
    sdword hover = vr.listHover;
    sdword totalRows = 0;
    char text[64];

    for (i = 0; i < selSelected.numShips; i++)
    {
        Ship const* ship = selSelected.ShipPtr[i];

        for (j = 0; j < typeCount; j++)
        {
            if (types[j].shiptype == (sdword)ship->shiptype)
            {
                break;
            }
        }
        if (j == typeCount)
        {
            if (typeCount >= VR_LIST_MAX_TYPES)
            {
                continue;
            }
            types[j].shiptype = (sdword)ship->shiptype;
            types[j].count = 0;
            types[j].healthSum = 0.0f;
            typeCount++;
        }
        types[j].count++;
        types[j].healthSum += vrShipHealth(ship);
    }
    for (j = 0; j < typeCount; j++)
    {
        totalRows++;
        if (types[j].shiptype >= 0 && types[j].shiptype < TOTAL_NUM_SHIPS
            && vrListExpanded[types[j].shiptype])
        {
            totalRows += types[j].count;
        }
    }
    if (vr.listScroll > totalRows - visibleRows)
    {
        vr.listScroll = totalRows - visibleRows;
    }
    if (vr.listScroll < 0)
    {
        vr.listScroll = 0;
    }

    if (draw)
    {
        if (selSelected.numShips == 0)
        {
            fontPrint(12, VR_LIST_TOP + 8, colRGB(150, 165, 180),
                      "No ships selected.");
            fontPrint(12, VR_LIST_TOP + 26, colRGB(150, 165, 180),
                      "Point at a ship and pull the trigger,");
            fontPrint(12, VR_LIST_TOP + 40, colRGB(150, 165, 180),
                      "or hold the trigger and drag a box.");
        }
        if (vr.listScroll > 0)
        {
            fontPrint(width - 14, VR_LIST_TOP - 2, colRGB(150, 165, 180), "^");
        }
        if (vr.listScroll + visibleRows < totalRows)
        {
            fontPrint(width - 24, VR_LIST_ROWS_BOTTOM - 4, colRGB(150, 165, 180), "v");
        }
    }

    for (j = 0; j < typeCount; j++)
    {
        sdword type = types[j].shiptype;
        bool32 expanded = type >= 0 && type < TOTAL_NUM_SHIPS && vrListExpanded[type];
        char const* name = ShipTypeToNiceStr((ShipType)type);

        if (name == NULL)
        {
            name = "ship";
        }
        if (row >= vr.listScroll && row < vr.listScroll + visibleRows)
        {
            y = VR_LIST_TOP + (row - vr.listScroll) * VR_LIST_ROW_H;
            vrListAdd(VR_LI_EXPAND, 4, y, 26, y + VR_LIST_ROW_H - 2, type, NULL);
            vrListButton(4, y + 1, 26, y + VR_LIST_ROW_H - 3, expanded ? "v" : ">",
                         hover == vrListItemCount - 1, draw);
            vrListAdd(VR_LI_ONLY_TYPE, 30, y, 228, y + VR_LIST_ROW_H - 2, type, NULL);
            if (draw)
            {
                rectangle r;

                if (hover == vrListItemCount - 1)
                {
                    r.x0 = 30; r.x1 = 228; r.y0 = y + 1; r.y1 = y + VR_LIST_ROW_H - 3;
                    primRectSolid2(&r, colRGB(30, 74, 104));
                }
                sprintf(text, "%s", name);
                fontPrint(34, y + 5, colRGB(228, 238, 246), text);
                sprintf(text, "x%d", (int)types[j].count);
                fontPrint(224 - fontWidth(text), y + 5, colRGB(255, 205, 110), text);
                vrListBar(232, y, 278, types[j].healthSum / (real32)types[j].count);
            }
            vrListAdd(VR_LI_ADD_TYPE, 284, y, 308, y + VR_LIST_ROW_H - 2, type, NULL);
            vrListButton(284, y + 1, 308, y + VR_LIST_ROW_H - 3, "+",
                         hover == vrListItemCount - 1, draw);
            vrListAdd(VR_LI_REMOVE_TYPE, 312, y, 336, y + VR_LIST_ROW_H - 2, type, NULL);
            vrListButton(312, y + 1, 336, y + VR_LIST_ROW_H - 3, "-",
                         hover == vrListItemCount - 1, draw);
        }
        row++;
        if (!expanded)
        {
            continue;
        }
        {
            sdword number = 0;

            for (i = 0; i < selSelected.numShips; i++)
            {
                Ship* ship = selSelected.ShipPtr[i];

                if ((sdword)ship->shiptype != type)
                {
                    continue;
                }
                number++;
                if (row >= vr.listScroll && row < vr.listScroll + visibleRows)
                {
                    y = VR_LIST_TOP + (row - vr.listScroll) * VR_LIST_ROW_H;
                    vrListAdd(VR_LI_ONLY_SHIP, 30, y, 228, y + VR_LIST_ROW_H - 2,
                              type, ship);
                    if (draw)
                    {
                        rectangle r;

                        if (hover == vrListItemCount - 1)
                        {
                            r.x0 = 30; r.x1 = 228; r.y0 = y + 1;
                            r.y1 = y + VR_LIST_ROW_H - 3;
                            primRectSolid2(&r, colRGB(30, 74, 104));
                        }
                        sprintf(text, "%s %d", name, (int)number);
                        fontPrint(46, y + 5, colRGB(170, 185, 200), text);
                        vrListBar(232, y, 278, vrShipHealth(ship));
                    }
                    vrListAdd(VR_LI_REMOVE_SHIP, 312, y, 336, y + VR_LIST_ROW_H - 2,
                              type, ship);
                    vrListButton(312, y + 1, 336, y + VR_LIST_ROW_H - 3, "-",
                                 hover == vrListItemCount - 1, draw);
                }
                row++;
            }
        }
    }

    /* PC VR 0.14: formations for the current selection */
    y = VR_LIST_ROWS_BOTTOM + 8;
    {
        static char const* const formNames[7] = {"Delta", "Broad", "X", "Claw",
                                                 "Wall", "Sphere", "Custom"};
        static vrworldcommand const formCmds[7] = {
            VRW_CMD_FORM_DELTA, VRW_CMD_FORM_BROAD, VRW_CMD_FORM_X, VRW_CMD_FORM_CLAW,
            VRW_CMD_FORM_WALL, VRW_CMD_FORM_SPHERE, VRW_CMD_FORM_CUSTOM };

        for (i = 0; i < 7; i++)
        {
            sdword x0 = 6 + i * 47;

            vrListAdd(VR_LI_FORMATION, x0, y, x0 + 44, y + 24, (sdword)formCmds[i], NULL);
            vrListButton(x0, y, x0 + 44, y + 24, formNames[i],
                         hover == vrListItemCount - 1
                         || (draw && vrWorldCommandActive(formCmds[i])), draw);
        }
    }

    /* the selection as a whole */
    y = VR_LIST_ROWS_BOTTOM + 40;
    vrListAdd(VR_LI_ALL, 6, y, 112, y + 26, 0, NULL);
    vrListButton(6, y, 112, y + 26, "Select all", hover == vrListItemCount - 1, draw);
    vrListAdd(VR_LI_CLEAR, 117, y, 223, y + 26, 0, NULL);
    vrListButton(117, y, 223, y + 26, "Clear", hover == vrListItemCount - 1, draw);
    vrListAdd(VR_LI_FOCUS, 228, y, 334, y + 26, 0, NULL);
    vrListButton(228, y, 334, y + 26, "Focus", hover == vrListItemCount - 1, draw);
    y += 32;
    vrGroupRows(y, draw);
}

/*-----------------------------------------------------------------------------
    VR settings (PC VR 0.11): comfort and preference choices, kept between
    sessions in vrsettings.cfg next to Homeworld.cfg, and changed on the
    tablet's Settings tab.
----------------------------------------------------------------------------*/
#define VR_SET_TURNING     0
#define VR_SET_TURN_SPEED  1
#define VR_SET_GLIDE_SPEED 2
#define VR_SET_ZOOM_SPEED  3
#define VR_SET_LASER_SNAP  4
#define VR_SET_RANGE       5
#define VR_SET_HUD         6
#define VR_SET_MIRROR      7
#define VR_SET_LABELS      8
#define VR_SET_HAPTICS     9
#define VR_SET_MSAA        10   /* PC VR 0.24 */
#define VR_SET_FPS         11
#define VR_SET_HANDED      12
#define VR_SET_BLOOM       13   /* PC VR 0.25 */
#define VR_SET_LIGHTING    14   /* PC VR 0.26 */
#define VR_SET_TEXTURES    15   /* PC VR 0.27 */
#define VR_SET_DAMAGE      16   /* PC VR 0.30 */
#define VR_SET_EFFECTS     17   /* PC VR 0.32.1 */
#define VR_SET_COUNT       18

typedef struct {
    char const* key;            /* in vrsettings.cfg */
    char const* label;          /* on the tablet */
    sdword      count;
    sdword      initial;
    char const* names[4];
} vrsettingdef;

static vrsettingdef const vrSettingDefs[VR_SET_COUNT] = {
    { "turning",     "Turning",      2, 0, { "Smooth", "30 deg steps" } },
    { "turn_speed",  "Turn speed",   3, 1, { "Slow", "Medium", "Fast" } },
    { "glide_speed", "Glide speed",  3, 1, { "Slow", "Medium", "Fast" } },
    { "zoom_speed",  "Zoom speed",   3, 1, { "Slow", "Medium", "Fast" } },
    { "laser_snap",  "Laser snap",   4, 2, { "Off", "Low", "Normal", "High" } },
    { "range",       "View range",   3, 1, { "3x", "6x", "10x" } },
    { "hud",         "Floating HUD", 2, 0, { "Shown", "Hidden" } },
    { "monitor",     "Monitor shows", 2, 1, { "Interface", "Headset view" } },
    { "labels",      "Button labels", 3, 0, { "When looking", "Always", "Off" } },
    { "haptics",     "Haptics",      3, 1, { "Full", "Reduced", "Off" } },
    { "antialiasing","Anti-aliasing", 4, 2, { "Off", "2x", "4x", "8x" } },
    { "framerate",   "Frame rate",   2, 0, { "Hidden", "Shown" } },
    { "main_hand",   "Main hand",    2, 0, { "Right", "Left" } },
    { "bloom",       "Glow (bloom)", 3, 1, { "Off", "Low", "High" } },
    { "lighting",    "Hull lighting", 4, 2, { "Classic", "Smooth", "Shadows", "Cel shaded" } },
    { "textures",    "Textures",     3, 1, { "Original", "HD", "Illustrated" } },
    { "battle_damage", "Battle damage", 2, 0, { "On", "Off" } },
    { "effects",     "Effects",      2, 0, { "Full", "Reduced" } },
};

static sdword vrSettings[VR_SET_COUNT];
static bool32 vrMsaaSaved = FALSE;          /* PC VR 0.24: in the file? */

static bool32 vrFpsShown(void)
{
    return vrSettings[VR_SET_FPS] == 1;
}


static real32 vrSettingTurnRate(void)
{
    static real32 const rates[3] = {0.9f, 1.4f, 2.1f};
    return rates[vrSettings[VR_SET_TURN_SPEED]];
}

static real32 vrSettingGlideScale(void)
{
    static real32 const scales[3] = {0.55f, 1.0f, 1.7f};
    return scales[vrSettings[VR_SET_GLIDE_SPEED]];
}

static real32 vrSettingZoomRate(void)
{
    static real32 const rates[3] = {1.0f, 1.6f, 2.5f};
    return rates[vrSettings[VR_SET_ZOOM_SPEED]];
}

/* push the stored choices out to where they take effect */
static void vrSettingsApply(void)
{
    static real32 const cones[4] = {0.0f, 0.02f, 0.045f, 0.075f};
    static real32 const ranges[3] = {3.0f, 6.0f, 10.0f};

    vrWorldSetAimAssist(cones[vrSettings[VR_SET_LASER_SNAP]]);
    vrWorldViewDistanceSet(ranges[vrSettings[VR_SET_RANGE]]);
    /* PC VR 0.28.1: the Floating HUD switch is gone - hiding the panel also
       hid the tablet, leaving no way to bring either back. Always shown;
       an old "Hidden" in vrsettings.cfg is ignored. */
    vr.panelHidden = FALSE;
    vrSettings[VR_SET_HUD] = 0;
    vrHapticsLevel = vrSettings[VR_SET_HAPTICS];
    vrLeftHanded = vrSettings[VR_SET_HANDED] == 1;
    trHDTexturesSet(vrSettings[VR_SET_TEXTURES]);        /* PC VR 0.27: instant */
#ifndef HW_VR_GL4ES
    {
        static sdword const samples[4] = {0, 2, 4, 8};
        extern sdword vrMsaaRequested;
        sdword want = samples[vrSettings[VR_SET_MSAA]];

        if (want != vrMsaaRequested)
        {
            vrMsaaRequested = want;
            vrEyeMsaaRebuild();
        }
    }
#endif
}

static void vrSettingsPath(char* out, size_t size)
{
#ifdef _WIN32
    char const* home = getenv("APPDATA");
#else
    char const* home = getenv("HOME");
#endif

    if (home != NULL && home[0] != '\0')
    {
        snprintf(out, size, "%s/%s", home, CONFIGDIR);
        fileMakeDirectory(out);
        snprintf(out, size, "%s/%s/vrsettings.cfg", home, CONFIGDIR);
    }
    else
    {
        snprintf(out, size, "vrsettings.cfg");
    }
}

static void vrSettingsSave(void)
{
    char path[1024];
    FILE* file;
    sdword i;

    vrSettingsPath(path, sizeof(path));
    if ((file = fopen(path, "wt")) == NULL)
    {
        SDL_Log("VR: could not save settings to %s", path);
        return;
    }
    fprintf(file, "# Homeworld: Unbound PC VR settings - changed on the left-hand tablet\n");
    for (i = 0; i < VR_SET_COUNT; i++)
    {
        fprintf(file, "%s=%s\n", vrSettingDefs[i].key,
                vrSettingDefs[i].names[vrSettings[i]]);
    }
    fprintf(file, "welcomed=%s\n", vr.welcomeDone ? "yes" : "no");
    fclose(file);
}

static void vrSettingsLoad(void)
{
    char path[1024], line[256];
    FILE* file;
    sdword i, j;

    for (i = 0; i < VR_SET_COUNT; i++)
    {
        vrSettings[i] = vrSettingDefs[i].initial;
    }
    vrSettingsPath(path, sizeof(path));
    vr.welcomeDone = FALSE;
    if ((file = fopen(path, "rt")) != NULL)
    {
        /* PC VR 0.36: a settings file without the line is from before the
           welcome card existed - that player knows their way around */
        vr.welcomeDone = TRUE;
        while (fgets(line, sizeof(line), file) != NULL)
        {
            char* eq = strchr(line, '=');
            char* end;

            if (eq == NULL || line[0] == '#')
            {
                continue;
            }
            *eq++ = '\0';
            for (end = eq; *end != '\0' && *end != '\n' && *end != '\r'; end++)
                ;
            *end = '\0';
            if (strcmp(line, "welcomed") == 0)
            {
                vr.welcomeDone = strcmp(eq, "no") != 0;
            }
            for (i = 0; i < VR_SET_COUNT; i++)
            {
                if (strcmp(line, vrSettingDefs[i].key) != 0)
                {
                    continue;
                }
                for (j = 0; j < vrSettingDefs[i].count; j++)
                {
                    if (strcmp(eq, vrSettingDefs[i].names[j]) == 0)
                    {
                        vrSettings[i] = j;
                        if (i == VR_SET_MSAA)
                        {
                            vrMsaaSaved = TRUE;
                        }
                    }
                }
            }
        }
        fclose(file);
        SDL_Log("VR: settings loaded from %s", path);
    }
#ifndef HW_VR_GL4ES
    if (!vrMsaaSaved)
    {
        extern sdword vrMsaaRequested;

        vrSettings[VR_SET_MSAA] = vrMsaaRequested >= 8 ? 3 : vrMsaaRequested >= 4 ? 2
                                : vrMsaaRequested >= 2 ? 1 : 0;
    }
#endif
    vrSettingsApply();
}

static void vrSettingsChange(sdword which, sdword delta)
{
    sdword count;

    if (which < 0 || which >= VR_SET_COUNT)
    {
        return;
    }
    count = vrSettingDefs[which].count;
    vrSettings[which] = (vrSettings[which] + delta + count) % count;
    vrSettingsApply();
    vrSettingsSave();
    SDL_Log("VR: setting %s -> %s", vrSettingDefs[which].key,
            vrSettingDefs[which].names[vrSettings[which]]);
}

/* Something else changed a setting (the wheel's Range or HUD wedges):
   bring the stored choice in line and keep it. */
static void vrSettingsSync(void)
{
    real32 range = vrWorldViewDistance();

    vrSettings[VR_SET_RANGE] = range < 4.5f ? 0 : (range < 8.0f ? 1 : 2);
    vrSettings[VR_SET_HUD] = vr.panelHidden ? 1 : 0;
    vrSettingsSave();
}

/* PC VR 0.28: the settings split over two tabs - Comfort (how moving and
   pointing feel) and Display (what you see and how it is drawn) */
static sdword const vrComfortSettings[] = {
    VR_SET_TURNING, VR_SET_TURN_SPEED, VR_SET_GLIDE_SPEED, VR_SET_ZOOM_SPEED,
    VR_SET_LASER_SNAP, VR_SET_HAPTICS, VR_SET_HANDED, VR_SET_LABELS
};
static sdword const vrDisplaySettings[] = {
    VR_SET_RANGE, VR_SET_MIRROR, VR_SET_MSAA,
    VR_SET_FPS, VR_SET_BLOOM, VR_SET_LIGHTING, VR_SET_TEXTURES, VR_SET_DAMAGE, VR_SET_EFFECTS
};

static void vrSettingsTabLayout(vrcard const* card, bool32 draw)
{
    sdword row, i, rows;
    sdword const* list;

    if (vr.tabletTab == VR_TAB_DISPLAY)
    {
        list = vrDisplaySettings;
        rows = sizeof(vrDisplaySettings) / sizeof(vrDisplaySettings[0]);
    }
    else
    {
        list = vrComfortSettings;
        rows = sizeof(vrComfortSettings) / sizeof(vrComfortSettings[0]);
    }
    for (row = 0; row < rows; row++)
    {
        sdword y = VR_LIST_TOP + 4 + row * 30;      /* PC VR 0.28: 8 rows a tab */

        i = list[row];

        if (draw)
        {
            fontPrint(12, y + 6, colRGB(210, 225, 235), (char*)vrSettingDefs[i].label);
            fontPrint(240 - fontWidth((char*)vrSettingDefs[i].names[vrSettings[i]]) / 2,
                      y + 6, colRGB(255, 205, 110),
                      (char*)vrSettingDefs[i].names[vrSettings[i]]);
        }
        /* PC VR 0.28: taller arrows, now there is room */
        vrListAdd(VR_LI_SETTING_DOWN, 150, y, 180, y + 24, i, NULL);
        vrListButton(150, y, 180, y + 24, "<", vr.listHover == vrListItemCount - 1, draw);
        vrListAdd(VR_LI_SETTING_UP, 300, y, 330, y + 24, i, NULL);
        vrListButton(300, y, 330, y + 24, ">", vr.listHover == vrListItemCount - 1, draw);
    }
    if (draw)
    {
        fontPrint(12, VR_LIST_TOP + 8 + rows * 30, colRGB(150, 165, 180),
                  "Saved automatically.");
    }
}

/* PC VR 0.14: the Orders tab - everything the command wheel offers that
   has no other home: the managers, tactics and ship orders. Greyed when the
   game would refuse it (nothing selected, wrong ship types, orders locked);
   the current tactic is lit. Scuttle and Kamikaze ask for a second tap. */
static void vrOrdersButton(vrworldcommand cmd, char const* label,
                           sdword x0, sdword y0, sdword x1, sdword y1, bool32 draw)
{
    bool32 enabled, active, hover, armed;
    rectangle r;
    char const* text = label;

    vrListAdd(VR_LI_COMMAND, x0, y0, x1, y1, (sdword)cmd, NULL);
    if (!draw)
    {
        return;
    }
    enabled = vrWorldCommandEnabled(cmd, 0);
    active = vrWorldCommandActive(cmd);
    hover = vr.listHover == vrListItemCount - 1;
    armed = vr.ordersArmed == (sdword)cmd && SDL_GetTicks() < vr.ordersArmedUntilMs;
    if (armed)
    {
        text = "Tap again";
    }
    r.x0 = x0; r.y0 = y0; r.x1 = x1; r.y1 = y1;
    primRectSolid2(&r, armed ? colRGB(110, 30, 26)
                       : active ? colRGB(40, 96, 130)
                       : hover && enabled ? colRGB(30, 60, 80) : colRGB(18, 30, 42));
    primRectOutline2(&r, 1, active ? colRGB(120, 214, 255)
                            : enabled ? colRGB(60, 100, 130) : colRGB(36, 50, 62));
    fontPrint((x0 + x1) / 2 - fontWidth((char*)text) / 2,
              (y0 + y1) / 2 - fontHeight("Ay") / 2,
              !enabled ? colRGB(90, 102, 112)
              : active ? colRGB(255, 238, 165) : colRGB(228, 238, 246), (char*)text);
}

static void vrOrdersTabLayout(vrcard const* card, bool32 draw)
{
    static struct { vrworldcommand cmd; char const* label; } const managers[4] = {
        { VRW_CMD_BUILD, "Build" }, { VRW_CMD_RESEARCH, "Research" },
        { VRW_CMD_LAUNCH, "Launch" }, { VRW_CMD_HYPERSPACE, "Hyperspace" } };
    static struct { vrworldcommand cmd; char const* label; } const tactics[3] = {
        { VRW_CMD_TACTIC_EVASIVE, "Evasive" }, { VRW_CMD_TACTIC_NEUTRAL, "Neutral" },
        { VRW_CMD_TACTIC_AGGRESSIVE, "Aggressive" } };
    static struct { vrworldcommand cmd; char const* label; } const orders[8] = {
        { VRW_CMD_HALT, "Halt" }, { VRW_CMD_HARVEST, "Harvest" },
        { VRW_CMD_DOCK, "Dock" }, { VRW_CMD_SPECIAL, "Special" },
        { VRW_CMD_RETIRE, "Retire" }, { VRW_CMD_KAMIKAZE, "Kamikaze" },
        { VRW_CMD_SCUTTLE, "Scuttle" }, { VRW_CMD_NONE, "Guard" } };
    color const heading = colRGB(120, 230, 255);
    sdword y = VR_LIST_TOP + 4, i, w = card->winWidth - 12;

    if (draw) fontPrint(8, y, heading, "MANAGERS");
    y += 16;
    for (i = 0; i < 2; i++)
    {
        sdword x0 = 6 + i * (w / 2);

        vrOrdersButton(managers[i].cmd, managers[i].label, x0, y, x0 + w / 2 - 4, y + 34, draw);
        vrOrdersButton(managers[i + 2].cmd, managers[i + 2].label, x0, y + 38,
                       x0 + w / 2 - 4, y + 72, draw);
    }
    y += 84;
    if (draw) fontPrint(8, y, heading, "TACTICS");
    y += 16;
    for (i = 0; i < 3; i++)
    {
        sdword x0 = 6 + i * (w / 3);

        vrOrdersButton(tactics[i].cmd, tactics[i].label, x0, y, x0 + w / 3 - 4, y + 30, draw);
    }
    y += 42;
    if (draw) fontPrint(8, y, heading, "SHIP ORDERS");
    y += 16;
    for (i = 0; i < 8; i++)
    {
        sdword col = i < 4 ? i : i - 4;
        sdword x0 = 6 + col * (w / 4);
        sdword y0 = i < 4 ? y : y + 34;

        if (i == 7)
        {
            /* PC VR 0.35: guard for controllers with no guard button - arms
               the next right trigger as the guard tool */
            bool32 enabled = vrWorldCommandEnabled(VRW_CMD_HALT, 0);
            bool32 hover;
            rectangle r;

            vrListAdd(VR_LI_GUARDPICK, x0, y0, x0 + w / 4 - 4, y0 + 30, 0, NULL);
            if (!draw)
            {
                continue;
            }
            hover = vr.listHover == vrListItemCount - 1;
            r.x0 = x0; r.y0 = y0; r.x1 = x0 + w / 4 - 4; r.y1 = y0 + 30;
            primRectSolid2(&r, vr.guardPick ? colRGB(40, 96, 130)
                               : hover && enabled ? colRGB(30, 60, 80) : colRGB(18, 30, 42));
            primRectOutline2(&r, 1, vr.guardPick ? colRGB(120, 214, 255)
                                    : enabled ? colRGB(60, 100, 130) : colRGB(36, 50, 62));
            fontPrint((r.x0 + r.x1) / 2 - fontWidth("Guard") / 2,
                      (r.y0 + r.y1) / 2 - fontHeight("Ay") / 2,
                      !enabled ? colRGB(90, 102, 112)
                      : vr.guardPick ? colRGB(255, 238, 165) : colRGB(228, 238, 246), "Guard");
            continue;
        }
        vrOrdersButton(orders[i].cmd, orders[i].label, x0, y0, x0 + w / 4 - 4, y0 + 30, draw);
    }
    y += 72;
    /* PC VR 0.16: the wheel is gone; Undo had no other home on controllers
       without a d-pad */
    vrOrdersButton(VRW_CMD_UNDO, "Undo order", 6, y, 6 + w / 3 - 4, y + 28, draw);
    /* PC VR 0.29: the task bar opens from here only - the screen's bottom
       edge no longer bumps it up as a laser sweeps past */
    vrListAdd(VR_LI_TASKBAR, 6 + w / 3, y, 6 + 2 * (w / 3) - 4, y + 28, 0, NULL);
    vrListButton(6 + w / 3, y, 6 + 2 * (w / 3) - 4, y + 28,
                 tbTaskBarActive ? "Close task bar" : "Open task bar",
                 vr.listHover == vrListItemCount - 1, draw);
    /* PC VR 0.36: Homeworld's quick save was on the keyboard only */
    vrListAdd(VR_LI_QUICKSAVE, 6 + 2 * (w / 3), y, 6 + w - 4, y + 28, 0, NULL);
    vrListButton(6 + 2 * (w / 3), y, 6 + w - 4, y + 28, "Quick save",
                 vr.listHover == vrListItemCount - 1, draw);
    y += 36;
    if (draw)
    {
        fontPrint(8, y, colRGB(150, 165, 180), "Orders apply to the ships you have selected.");
    }
}

/* The tablet: a row of tabs, then the chosen tab's page. */
static void vrTabletLayout(vrcard const* card, bool32 draw)
{
    static char const* const names[VR_TAB_COUNT] = {"Ships", "Orders", "Fleet", "Help", "Comfort", "Display"};
    sdword t;

    vrListItemCount = 0;
    for (t = 0; t < VR_TAB_COUNT; t++)
    {
        sdword x0 = 3 + t * 56, x1 = x0 + 53;      /* PC VR 0.28: six tabs */
        char label[32];

        if (t == VR_TAB_SHIPS && selSelected.numShips > 0)
        {
            sprintf(label, "Ships %d", (int)selSelected.numShips);
        }
        else
        {
            sprintf(label, "%s", names[t]);
        }
        vrListAdd(VR_LI_TAB, x0, 3, x1, 27, t, NULL);
        if (draw)
        {
            rectangle r;
            bool32 current = vr.tabletTab == t;
            bool32 hover = vr.listHover == vrListItemCount - 1;

            r.x0 = x0; r.y0 = 3; r.x1 = x1; r.y1 = 27;
            primRectSolid2(&r, current ? colRGB(40, 96, 130)
                                       : (hover ? colRGB(30, 60, 80) : colRGB(16, 26, 36)));
            primRectOutline2(&r, 1, current ? colRGB(120, 214, 255) : colRGB(60, 100, 130));
            fontPrint((x0 + x1) / 2 - fontWidth(label) / 2, 9,
                      current ? colRGB(255, 238, 165) : colRGB(200, 215, 228), label);
        }
    }
    switch (vr.tabletTab)
    {
        case VR_TAB_ORDERS:
            vrOrdersTabLayout(card, draw);
            break;
        case VR_TAB_FLEET:
            if (draw)
            {
                vrCardDrawStatus(card, VR_LIST_TOP);
            }
            /* PC VR 0.29: groups here too, to call one up with nothing selected */
            vrGroupRows(card->winHeight - 146, draw);
            /* PC VR 0.22: the end-of-mission jump, front and centre */
            if (vrWorldHyperspaceReady())
            {
                vrOrdersButton(VRW_CMD_HYPERSPACE, "Hyperspace - mission complete",
                               6, card->winHeight - 76, card->winWidth - 6,
                               card->winHeight - 42, draw);
            }
            /* PC VR 0.14: the wheel's "Mothership" focus, here too */
            vrListAdd(VR_LI_COMMAND, 6, card->winHeight - 34, card->winWidth - 6,
                      card->winHeight - 8, (sdword)VRW_CMD_MOTHERSHIP, NULL);
            vrListButton(6, card->winHeight - 34, card->winWidth - 6, card->winHeight - 8,
                         "Focus on the Mothership", vr.listHover == vrListItemCount - 1, draw);
            break;
        case VR_TAB_CONTROLS:
            if (draw)
            {
                vrCardDrawControls(card, VR_LIST_TOP);
            }
            break;
        case VR_TAB_SETTINGS:
        case VR_TAB_DISPLAY:
            vrSettingsTabLayout(card, draw);
            break;
        default:
            vrShipListLayout(card, draw);
            break;
    }
}

static void vrCardDrawShipList(vrcard const* card)
{
    vrTabletLayout(card, TRUE);
}

/* Where a hand's ray meets a card, in the card's layout pixels. */
static bool32 vrCardRayHit(vrcard const* card, uword hand, XrTime time,
                           real32* x, real32* y, real32* hitT)
{
    XrSpaceLocation location;
    XrVector3f forward = {0.0f, 0.0f, -1.0f}, direction, origin, local, localDir;
    real32 t, height, u, v;

    if (!card->poseValid || card->winWidth <= 0)
    {
        return FALSE;
    }
    memset(&location, 0, sizeof(location));
    location.type = XR_TYPE_SPACE_LOCATION;
    if (XR_FAILED(vrLocateHandSpace(vr.aimSpace[vrPhys(hand)], vr.space, time, &location))
        || !(location.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)
        || !(location.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT))
    {
        return FALSE;
    }
    vrQuatRotate(location.pose.orientation, forward, &direction);
    origin.x = location.pose.position.x - card->pose.position.x;
    origin.y = location.pose.position.y - card->pose.position.y;
    origin.z = location.pose.position.z - card->pose.position.z;
    vrQuatUnrotate(card->pose.orientation, origin, &local);
    vrQuatUnrotate(card->pose.orientation, direction, &localDir);
    if (localDir.z > -1e-5f)
    {
        return FALSE;
    }
    t = -local.z / localDir.z;
    if (t <= 0.0f)
    {
        return FALSE;
    }
    height = card->widthMetres * (real32)card->winHeight / (real32)card->winWidth;
    u = (local.x + t * localDir.x) / card->widthMetres + 0.5f;
    v = 0.5f - (local.y + t * localDir.y) / height;
    if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f)
    {
        return FALSE;
    }
    *x = u * (real32)card->winWidth;
    *y = v * (real32)card->winHeight;
    *hitT = t;
    return TRUE;
}

/* Right hand on the ship list. Returns TRUE while the ray is on it, in which
   case the right trigger and right stick belong to it. */
static bool32 vrUpdateShipList(XrTime time, bool32 triggerPressed, real32 stickY,
                               real32 deltaSeconds)
{
    vrcard const* card = &vr.card[VR_CARD_SHIPS];
    real32 x, y, t;
    sdword i, hit = -1;
    vrlistitem item;
    bool32 changed = FALSE;

    vr.cardPointValid[VR_CARD_TABLET] = FALSE;
    if (!card->poseValid || !vrCardRayHit(card, VR_HAND_RIGHT, time, &x, &y, &t))
    {
        vr.listHover = -1;
        vr.listScrollAccum = 0.0f;
        return FALSE;
    }
    vrWorldSetRayLimit(VR_HAND_RIGHT, t);
    vr.cardPointValid[VR_CARD_TABLET] = TRUE;
    vr.cardPointX[VR_CARD_TABLET] = x;
    vr.cardPointY[VR_CARD_TABLET] = y;

    /* the stick scrolls while the ray is on the list */
    if (vr.tabletTab == VR_TAB_SHIPS && (stickY > 0.3f || stickY < -0.3f))
    {
        vr.listScrollAccum -= stickY * 8.0f * deltaSeconds;
        while (vr.listScrollAccum >= 1.0f)
        {
            vr.listScroll++;
            vr.listScrollAccum -= 1.0f;
        }
        while (vr.listScrollAccum <= -1.0f)
        {
            vr.listScroll--;
            vr.listScrollAccum += 1.0f;
        }
    }

    vrTabletLayout(card, FALSE);
    for (i = 0; i < vrListItemCount; i++)
    {
        if (x >= (real32)vrListItems[i].x0 && x < (real32)vrListItems[i].x1
            && y >= (real32)vrListItems[i].y0 && y < (real32)vrListItems[i].y1)
        {
            hit = i;
            break;
        }
    }
    if (hit != vr.listHover && hit >= 0)
    {
        vrHapticPulse(VR_HAND_RIGHT, 0.10f, 8000000);
    }
    vr.listHover = hit;
    if (triggerPressed && hit < 0)
    {
        SDL_Log("VR: ship list trigger at (%.0f, %.0f) - nothing there", x, y);
    }
    if (!triggerPressed || hit < 0)
    {
        return TRUE;
    }

    item = vrListItems[hit];
    switch (item.kind)
    {
        case VR_LI_EXPAND:
            if (item.value >= 0 && item.value < TOTAL_NUM_SHIPS)
            {
                vrListExpanded[item.value] = !vrListExpanded[item.value];
                changed = TRUE;
            }
            break;
        case VR_LI_ONLY_TYPE:   changed = vrWorldSelectionKeepType(item.value);   break;
        case VR_LI_ADD_TYPE:    changed = vrWorldSelectionAddType(item.value);    break;
        case VR_LI_REMOVE_TYPE: changed = vrWorldSelectionRemoveType(item.value); break;
        case VR_LI_ONLY_SHIP:   changed = vrWorldSelectionOnlyShip(item.ship);    break;
        case VR_LI_REMOVE_SHIP: changed = vrWorldSelectionRemoveShip(item.ship);  break;
        case VR_LI_ALL:         changed = vrWorldCommand(VRW_CMD_SELECT_ALL, 0);  break;
        case VR_LI_CLEAR:       changed = vrWorldSelectionClear();                break;
        case VR_LI_FOCUS:
            vrWorldCameraFocusSelection();
            changed = TRUE;
            break;
        case VR_LI_GROUP:                       /* PC VR 0.29: select the group */
            changed = vrWorldCommand(VRW_CMD_GROUP_RECALL, item.value);
            if (!changed)
            {
                vr.infoTitle = "Group empty";
                snprintf(vr.infoText, sizeof(vr.infoText), "Select ships, then Set under %d",
                         (int)item.value);
                vr.infoGood = FALSE;
                vr.infoUntilMs = SDL_GetTicks() + 2500u;
            }
            break;
        case VR_LI_GROUP_SET:                   /* PC VR 0.29: assign the selection */
            changed = vrWorldCommand(VRW_CMD_GROUP_STORE, item.value);
            if (changed)
            {
                static char title[32];

                snprintf(title, sizeof(title), "Group %d set", (int)item.value);
                vr.infoTitle = title;
                snprintf(vr.infoText, sizeof(vr.infoText), "%d ship%s",
                         (int)vrWorldGroupSize(item.value),
                         vrWorldGroupSize(item.value) == 1 ? "" : "s");
                vr.infoGood = TRUE;
                vr.infoUntilMs = SDL_GetTicks() + 2500u;
                vrHapticPulse(VR_HAND_LEFT, 0.30f, 22000000);
            }
            break;
        case VR_LI_TASKBAR:                     /* PC VR 0.29 */
            tbForceTaskbar(!tbTaskBarActive);
            changed = TRUE;
            break;
        case VR_LI_QUICKSAVE:                   /* PC VR 0.36 */
        {
            bool32 allowed = vrWorldQuickSaveAllowed();

            changed = allowed && vrWorldQuickSave();
            vr.infoTitle = changed ? "Game saved" : allowed ? "Save failed" : "Can't save right now";
            snprintf(vr.infoText, sizeof(vr.infoText), "%s",
                     changed ? "To come back to this point: Load Game, then Quick Save"
                     : allowed ? "The save file could not be written"
                     : "Not allowed at this point in the mission");
            vr.infoGood = changed;
            vr.infoUntilMs = SDL_GetTicks() + 4000u;
            SDL_Log("VR: quick save %s", changed ? "written" : allowed ? "FAILED" : "refused");
            break;
        }
        case VR_LI_GUARDPICK:                   /* PC VR 0.35 */
            if (vr.guardPick)
            {
                vr.guardPick = 0;               /* second tap: never mind */
                vrWorldSetGuardTool(FALSE);
            }
            else if (vrWorldCommandEnabled(VRW_CMD_HALT, 0))
            {
                vr.guardPick = 1;
                vr.guardPickUntilMs = SDL_GetTicks() + 15000u;
                vrWorldSetGuardTool(TRUE);
                vr.infoTitle = "Guard";
                snprintf(vr.infoText, sizeof(vr.infoText), "%s",
                         "Point at a ship of yours and pull the trigger (drag: box)");
                vr.infoGood = TRUE;
                vr.infoUntilMs = SDL_GetTicks() + 6000u;
            }
            changed = TRUE;
            break;
        case VR_LI_TAB:
            changed = vr.tabletTab != item.value;
            vr.tabletTab = item.value;
            vr.tabletTabChosen = TRUE;
            break;
        case VR_LI_SETTING_DOWN:
            vrSettingsChange(item.value, -1);
            changed = TRUE;
            break;
        case VR_LI_SETTING_UP:
            vrSettingsChange(item.value, 1);
            changed = TRUE;
            break;
        case VR_LI_FORMATION:
            changed = vrWorldCommand((vrworldcommand)item.value, 0);
            break;
        case VR_LI_COMMAND:
            /* destructive orders take a second tap within three seconds */
            if ((item.value == (sdword)VRW_CMD_SCUTTLE || item.value == (sdword)VRW_CMD_KAMIKAZE)
                && !(vr.ordersArmed == item.value && SDL_GetTicks() < vr.ordersArmedUntilMs))
            {
                vr.ordersArmed = item.value;
                vr.ordersArmedUntilMs = SDL_GetTicks() + 3000u;
                changed = TRUE;
                break;
            }
            vr.ordersArmed = -1;
            changed = vrWorldCommand((vrworldcommand)item.value, 0);
            break;
        default:
            break;
    }
    vrHapticPulse(VR_HAND_RIGHT, changed ? 0.40f : 0.08f, changed ? 28000000 : 12000000);
    SDL_Log("VR: ship list action %d (value %d) changed=%d, %d selected",
            (int)item.kind, (int)item.value, (int)changed, (int)selSelected.numShips);
    return TRUE;
}

/* PC VR 0.13: the button map. A small card beside each controller with a
   drawing of its buttons and what each one does, shown when you turn the
   controller to look at it (or always, or never - Settings). */
static void vrCardDrawKeys(vrcard const* card, uword hand)
{
    /* PC VR 0.34: a list of what is really bound on this controller, read
       back from the runtime, rather than a drawing of one fixed layout.
       'hand' is the physical controller; what its trigger, grip and stick do
       depends on which hand plays the pointing role (PC VR 0.24). */
    bool32 pointer = vrPhys(hand) == VR_HAND_RIGHT;
    bool32 attackBound = vrBindOn(VR_BIND_ATTACK, VR_HAND_LEFT) != NULL
                      || vrBindOn(VR_BIND_ATTACK, VR_HAND_RIGHT) != NULL;
    struct { sdword b; char const* what; } rows[] = {
        { VR_BIND_SELECT,     pointer ? "select (hold: box)" : "follow it (drag: focus box)" },
        { VR_BIND_GRIP,       hand == vrRoleHand(VR_BIND_GRIP, VR_HAND_RIGHT)
                              ? "hold: add to selection" : NULL },
        { VR_BIND_CONTEXT,    "move: tap, aim, tap" },
        { VR_BIND_ATTACK,     "attack (hold: box)" },
        { VR_BIND_GUARD,      "guard (hold: box)" },
        { VR_BIND_SPECIAL,    "special ability" },
        { VR_BIND_GROUPS,     "next group (hold: all)" },
        { VR_BIND_VIEW,       "sensor view" },
        { VR_BIND_PAUSE,      "pause / resume" },
        { VR_BIND_BACK,       hand == VR_HAND_LEFT ? "game menu / cancel / skip"
                              : attackBound ? "cancel / back / skip"
                              : "cancel / skip (else attack)" },
        { VR_BIND_STICK,      pointer ? "turn / zoom" : "glide (on a ship: zoom)" },
        { VR_BIND_STICKCLICK, hand == vrRoleHand(VR_BIND_STICKCLICK, VR_HAND_RIGHT)
                              ? "follow the selection"
                              : vr.pauseOnDpad ? "focus on selection"
                              : "pause (hold: focus)" },
    };
    sdword const count = (sdword)(sizeof(rows) / sizeof(rows[0]));
    sdword lh = fontHeight("Ay");
    sdword keyW = 118;
    sdword x = 8, y = 6;
    sdword bottom = VR_KEYS_WIN_H - 2;
    sdword i, shown = 0;

    (void)card;
    if (lh <= 0)
    {
        lh = 12;
    }
    fontPrint(x, y, colRGB(120, 230, 255),
              hand == VR_HAND_RIGHT ? "RIGHT HAND" : "LEFT HAND");
    {
        char const* hint = "change: SteamVR bindings";

        fontPrint(VR_KEYS_WIN_W - 8 - fontWidth((char*)hint), y,
                  colRGB(130, 145, 155), (char*)hint);
    }
    y += lh + 4;
    for (i = 0; i < count; i++)
    {
        char const* name = vrBindShown(rows[i].b, hand);

        if (name == NULL || rows[i].what == NULL)
        {
            continue;
        }
        if (y + lh > bottom)
        {
            fontPrint(x, y - 2, colRGB(130, 145, 155), "... more on the tablet's Help tab");
            break;
        }
        vrPrintFit(x, y, colRGB(255, 205, 110), name, keyW);
        vrPrintFit(x + keyW + 6, y, colRGB(215, 228, 238), rows[i].what,
                   VR_KEYS_WIN_W - 8 - (x + keyW + 6));
        y += lh + 2;
        shown++;
    }
    if (shown == 0)
    {
        fontPrint(x, y, colRGB(215, 228, 238), "Nothing bound on this controller.");
    }
}

/* Lay a card out in the top-left of the window framebuffer and blit it into
   its swapchain. Runs after the game frame has already been copied to the UI
   quad and before the eye passes clear the framebuffer, so the scratch
   drawing is never seen and never survives. */
/* PC VR 0.18: the off-screen buffer cards are drawn into */
static void vrCardTarget(void)
{
    sdword const fboW = vr.width * VR_CARD_SS, fboH = vr.height * VR_CARD_SS;

    if (vr.cardTex != 0 && vr.cardFboW == fboW && vr.cardFboH == fboH)
    {
        return;
    }
    if (vr.cardTex == 0)
    {
        glGenTextures(1, (GLuint*)&vr.cardTex);
    }
    if (vr.cardFbo == 0)
    {
        vr.rawGenFramebuffers(1, &vr.cardFbo);
    }
    glPushAttrib(GL_TEXTURE_BIT);
    glBindTexture(GL_TEXTURE_2D, vr.cardTex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, fboW, fboH, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glPopAttrib();
    vr.rawBindFramebuffer(VR_GL_DRAW_FRAMEBUFFER, vr.cardFbo);
    vr.rawFramebufferTexture2D(VR_GL_DRAW_FRAMEBUFFER, VR_GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, vr.cardTex, 0);
    vr.rawBindFramebuffer(VR_GL_DRAW_FRAMEBUFFER, 0);
    vr.cardFboW = fboW;
    vr.cardFboH = fboH;
    SDL_Log("VR: card buffer %dx%d (off-screen, %dx)", (int)fboW, (int)fboH, VR_CARD_SS);
}

static void vrCardRender(sdword index, uint32_t imageIndex)
{
    vrcard const* card = &vr.card[index];
    color const backdrop = colRGB(10, 16, 24);
    color const edge = colRGB(60, 140, 180);
    bool32 const wasPrimMode = primModeEnabled;
    fonthandle previousFont;
    rectangle rect;
    sdword srcX1, srcY0;

    GLboolean const hadScissor = glIsEnabled(GL_SCISSOR_TEST);
    GLint savedViewport[4];

    rect.x0 = 0;
    rect.y0 = 0;
    rect.x1 = card->winWidth;
    rect.y1 = card->winHeight;

    /* PC VR 0.18: draw the card into an off-screen buffer the size of the
       window rather than into the window itself. The window's own pixels are
       at the mercy of the desktop - covered, moved or resized (seen when a
       controller was switched on mid-game), the top of the tablet, which is
       laid out at the top of the window, came out sliced off. */
    glGetIntegerv(GL_VIEWPORT, savedViewport);
    vrCardTarget();
    vr.rawBindFramebuffer(VR_GL_DRAW_FRAMEBUFFER, vr.cardFbo);
    vr.rawBindFramebuffer(VR_GL_READ_FRAMEBUFFER, vr.cardFbo);
    glViewport(0, 0, vr.width * VR_CARD_SS, vr.height * VR_CARD_SS);

    /* The game can leave a scissor rectangle on from its own interface (seen
       in 0.9: with ships selected, only the bottom of the ship list reached
       the headset). A scissor clips glBlitFramebuffer's destination too, so
       it cut every card down to whatever band of the window it covered. */
    glDisable(GL_SCISSOR_TEST);
    primThicknessScale = (real32)VR_CARD_SS;   /* lines keep their look at 2x */
    glLineWidth((GLfloat)VR_CARD_SS);
    primModeSet2();
    primRectSolid2(&rect, backdrop);
    primRectOutline2(&rect, 2, edge);
    previousFont = fontMakeCurrent(vrCardFont());
    if (index == VR_CARD_KEYS_L || index == VR_CARD_KEYS_R)
    {
        vrCardDrawKeys(card, index == VR_CARD_KEYS_L ? VR_HAND_LEFT : VR_HAND_RIGHT);
        vrTestDumpCardTo(card, "HW_VR_TEST_KEYDUMP", index == VR_CARD_KEYS_L ? 100 : 101,
                         index == VR_CARD_KEYS_R);
    }
    else
    {
        vrCardDrawShipList(card);               /* the tablet, all tabs */
        vrTestDumpCard(card);
        if (vr.tabletFade < 0.99f)
        {
            /* fade the whole card - colour and alpha together, so it stays
               premultiplied for the compositor's source-alpha blend */
            GLboolean blendOn = glIsEnabled(GL_BLEND);
            sdword fade = (sdword)(vr.tabletFade * 255.0f);

            glEnable(GL_BLEND);
            glBlendFunc(GL_ZERO, GL_SRC_ALPHA);
            primRectSolid2(&rect, colRGBA(0, 0, 0, fade < 0 ? 0 : (fade > 255 ? 255 : fade)));
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            if (!blendOn)
            {
                glDisable(GL_BLEND);
            }
        }
    }
    /* PC VR 0.15: where the laser meets the card. The headset draws cards
       over the 3D world, so the beam itself is hidden behind them. */
    {
        bool32 hit = vr.cardPointValid[index];

        if (hit)
        {
            sdword px = (sdword)vr.cardPointX[index], py = (sdword)vr.cardPointY[index];

            primCircleSolid2(px, py, 7, 12, colRGB(10, 16, 24));
            primCircleSolid2(px, py, 5, 12, colRGB(120, 230, 255));
            primCircleSolid2(px, py, 2, 8, colRGB(255, 255, 255));
        }
    }
    fontMakeCurrent(previousFont);
    primThicknessScale = 1.0f;
    glLineWidth(1.0f);
    if (!wasPrimMode)
    {
        primModeClear2();
    }
    glFlush();

    /* prim2d's origin is top-left in logical UI pixels; GL row 0 is the
       bottom of the framebuffer, so the laid-out block is the top-left
       corner scaled up by the framebuffer/UI ratio. */
    /* 1:1 and NEAREST - see vrCardSwapchain.

       Note this is still NOT legal from a multisampled read buffer, even at
       1:1: a resolve requires the source and destination rectangles to be
       identical, not merely the same size, and this reads from srcY0 while
       writing to 0 because the layout is drawn at the top of the framebuffer
       whereas GL row 0 is the bottom. Enabling window MSAA therefore turns
       every card black - the blit fails with INVALID_OPERATION and nothing is
       written - which is exactly what happened. vrCopyFrame and vrBlitEye
       survive it because their rectangles genuinely are identical.

       This is moot if antialiasing arrives via multisampled eye framebuffers
       rather than a multisampled window, which is the direction worth taking
       anyway for cost reasons: the window stays single-sampled and these
       blits stay legal. */
    srcX1 = card->texWidth;
    srcY0 = vr.height * VR_CARD_SS - card->texHeight;
    vr.rawBindFramebuffer(VR_GL_DRAW_FRAMEBUFFER, vr.blitFbo);
    vr.rawFramebufferTexture2D(VR_GL_DRAW_FRAMEBUFFER, VR_GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, card->images[imageIndex].image, 0);
    vr.rawBindFramebuffer(VR_GL_READ_FRAMEBUFFER, vr.cardFbo);
    vr.rawBlitFramebuffer(0, srcY0, srcX1, vr.height * VR_CARD_SS,
                          0, 0, card->texWidth, card->texHeight,
                          VR_GL_COLOR_BUFFER_BIT, VR_GL_NEAREST);
    vr.rawBindFramebuffer(VR_GL_DRAW_FRAMEBUFFER, 0);
    vr.rawBindFramebuffer(VR_GL_READ_FRAMEBUFFER, 0);
    glViewport(savedViewport[0], savedViewport[1], savedViewport[2], savedViewport[3]);
    if (hadScissor)
    {
        glEnable(GL_SCISSOR_TEST);
    }
}

/* Button map cards: lying on the controller's top face, beside it on the
   outside, readable when you tip the controller's face toward you. */
static void vrUpdateKeysPoses(XrTime displayTime, bool32 inGame)
{
    uword hand;
    sdword mode = vrSettings[VR_SET_LABELS];            //0 looking, 1 always, 2 off

    for (hand = 0; hand < VR_HAND_COUNT; hand++)
    {
        vrcard* card = &vr.card[hand == VR_HAND_LEFT ? VR_CARD_KEYS_L : VR_CARD_KEYS_R];
        XrSpaceLocation aim;

        card->poseValid = FALSE;
        if (!inGame || mode == 2)
        {
            continue;
        }
        memset(&aim, 0, sizeof(aim));
        aim.type = XR_TYPE_SPACE_LOCATION;
        if (XR_FAILED(vrLocateHandSpace(vr.aimSpace[hand], vr.space, displayTime, &aim))
            || !(aim.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)
            || !(aim.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT))
        {
            continue;
        }
        {
            /* -90 degrees about X: the quad's face (+Z) turns to the
               controller's top (+Y), its up to the controller's forward */
            XrQuaternionf flat = {-0.7071068f, 0.0f, 0.0f, 0.7071068f};
            XrVector3f off = {hand == VR_HAND_LEFT ? -0.10f : 0.10f, 0.02f, 0.02f};
            XrVector3f up = {0.0f, 1.0f, 0.0f};
            XrVector3f worldOff, faceUp;
            real32 hx = (vr.eyePose[0].position.x + vr.eyePose[1].position.x) * 0.5f;
            real32 hy = (vr.eyePose[0].position.y + vr.eyePose[1].position.y) * 0.5f;
            real32 hz = (vr.eyePose[0].position.z + vr.eyePose[1].position.z) * 0.5f;
            real32 dx, dy, dz, len;

            vrQuatMul(aim.pose.orientation, flat, &card->pose.orientation);
            vrQuatRotate(aim.pose.orientation, off, &worldOff);
            card->pose.position.x = aim.pose.position.x + worldOff.x;
            card->pose.position.y = aim.pose.position.y + worldOff.y;
            card->pose.position.z = aim.pose.position.z + worldOff.z;
            vrQuatRotate(aim.pose.orientation, up, &faceUp);
            dx = hx - card->pose.position.x;
            dy = hy - card->pose.position.y;
            dz = hz - card->pose.position.z;
            len = sqrtf(dx * dx + dy * dy + dz * dz);
            if (mode == 0 && (len < 0.01f
                || (faceUp.x * dx + faceUp.y * dy + faceUp.z * dz) / len < 0.6f))
            {
                continue;                                   //not turned toward you
            }
            card->poseValid = vrPoseSubmittable(&card->pose);
        }
    }
}

/* Cards ride the wrists alongside the panel, so they follow the same
   visibility rule: in-game, panel not hidden, no manager owning the screen. */
static void vrUpdateCardPoses(XrTime displayTime)
{
    vrcard* tablet = &vr.card[VR_CARD_TABLET];
    bool32 wanted = vr.worldInteractive && !vr.panelHidden
                 && !vrWorldManagerActive() && !vrWorldSensorsBriefing()
                 && !vrCinemaActive();
    XrSpaceLocation aim;

    tablet->poseValid = FALSE;
    if (!wanted)
    {
        return;
    }
    /* The tablet: held above the left controller like a phone. It turns
       with the hand, so the player can tip it toward the right hand's ray,
       and it drops out of view when the hand drops. */
    memset(&aim, 0, sizeof(aim));
    aim.type = XR_TYPE_SPACE_LOCATION;
    if (XR_SUCCEEDED(vrLocateHandSpace(vr.aimSpace[vrPhys(VR_HAND_LEFT)], vr.space,
                                       displayTime, &aim))
        && (aim.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)
        && (aim.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT))
    {
        XrQuaternionf tilt = {-0.2474f, 0.0f, 0.0f, 0.9689f}; /* face tipped up 28deg */
        XrVector3f up = {0.0f, 0.18f, 0.0f}, offset;

        vrQuatMul(aim.pose.orientation, tilt, &tablet->pose.orientation);
        vrQuatRotate(tablet->pose.orientation, up, &offset);
        tablet->pose.position.x = aim.pose.position.x + offset.x;
        tablet->pose.position.y = aim.pose.position.y + offset.y;
        tablet->pose.position.z = aim.pose.position.z + offset.z;
        tablet->poseValid = vrPoseSubmittable(&tablet->pose);
    }
    /* looking straight at it: within about 22 degrees of the head's forward */
    vr.tabletLooked = FALSE;
    if (tablet->poseValid)
    {
        XrVector3f fwd = {0.0f, 0.0f, -1.0f}, hf;
        real32 hx = (vr.eyePose[0].position.x + vr.eyePose[1].position.x) * 0.5f;
        real32 hy = (vr.eyePose[0].position.y + vr.eyePose[1].position.y) * 0.5f;
        real32 hz = (vr.eyePose[0].position.z + vr.eyePose[1].position.z) * 0.5f;
        real32 dx = tablet->pose.position.x - hx;
        real32 dy = tablet->pose.position.y - hy;
        real32 dz = tablet->pose.position.z - hz;
        real32 len = sqrtf(dx * dx + dy * dy + dz * dz);

        vrQuatRotate(vr.eyePose[0].orientation, fwd, &hf);
        if (len > 0.01f)
        {
            vr.tabletLooked = (hf.x * dx + hf.y * dy + hf.z * dz) / len > 0.64f;  /* within ~50 deg */
        }
    }
    vrUpdateKeysPoses(displayTime, wanted);
}

/* Draw, blit and describe one card as a quad layer. Returns FALSE when the
   card should not be submitted this frame. */
static bool32 vrCardSubmit(sdword index, XrCompositionLayerQuad* quad)
{
    vrcard const* card = &vr.card[index];
    XrSwapchainImageAcquireInfo acquireInfo;
    XrSwapchainImageWaitInfo waitInfo;
    XrSwapchainImageReleaseInfo releaseInfo;
    uint32_t imageIndex = 0;

    if (!card->poseValid || !vrCardSwapchain(index) || vr.blitFbo == 0)
    {
        return FALSE;
    }
    memset(&acquireInfo, 0, sizeof(acquireInfo));
    acquireInfo.type = XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO;
    memset(&waitInfo, 0, sizeof(waitInfo));
    waitInfo.type = XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO;
    waitInfo.timeout = XR_INFINITE_DURATION;
    memset(&releaseInfo, 0, sizeof(releaseInfo));
    releaseInfo.type = XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO;

    if (XR_FAILED(xrAcquireSwapchainImage(card->swapchain, &acquireInfo, &imageIndex))
        || XR_FAILED(xrWaitSwapchainImage(card->swapchain, &waitInfo)))
    {
        return FALSE;
    }
    vrCardRender(index, imageIndex);
    xrReleaseSwapchainImage(card->swapchain, &releaseInfo);

    memset(quad, 0, sizeof(*quad));
    quad->type = XR_TYPE_COMPOSITION_LAYER_QUAD;
    quad->space = vr.space;
    quad->eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    quad->subImage.swapchain = card->swapchain;
    quad->subImage.imageRect.extent.width = card->texWidth;
    quad->subImage.imageRect.extent.height = card->texHeight;
    quad->pose = card->pose;
    if (index == VR_CARD_TABLET)
    {
        quad->layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    }
    quad->size.width = card->widthMetres;
    quad->size.height = card->widthMetres * (real32)card->winHeight
                      / (real32)card->winWidth;
    return TRUE;
}

static bool32 vrActionPressedHand(XrAction action, uword hand)
{
    XrActionStateGetInfo getInfo;
    XrActionStateBoolean state;

    /* PC VR 0.24: trigger, grip and stick click follow the main hand */
    if (action == vr.selectAction)
    {
        hand = vrPhys(hand);
    }
    else if (action == vr.gripAction || action == vr.stickClickAction)
    {
        hand = vrRoleHand(action == vr.gripAction ? VR_BIND_GRIP : VR_BIND_STICKCLICK, hand);
        if (hand >= VR_HAND_COUNT)
        {
            return FALSE;
        }
    }

    if (vrTest.active)
    {
        if (action == vr.selectAction)     return vrTest.button[hand][0];
        if (action == vr.contextAction)    return vrTest.button[hand][1];
        if (action == vr.backAction)       return vrTest.button[hand][2];
        if (action == vr.gripAction)       return vrTest.button[hand][3];
        if (action == vr.stickClickAction) return vrTest.button[hand][4];
        if (action == vr.pauseAction)      return vrTest.button[hand][5];
        if (action == vr.undoAction)       return vrTest.button[hand][6];
        if (action == vr.viewModeAction)   return vrTest.button[hand][7];
        if (action == vr.attackAction)     return vrTest.button[hand][8];
        if (action == vr.groupsAction)     return vrTest.button[hand][9];
        if (action == vr.guardAction)      return vrTest.button[hand][10];
    }

    memset(&getInfo, 0, sizeof(getInfo));
    getInfo.type = XR_TYPE_ACTION_STATE_GET_INFO;
    getInfo.action = action;
    getInfo.subactionPath = vr.handPath[hand];
    memset(&state, 0, sizeof(state));
    state.type = XR_TYPE_ACTION_STATE_BOOLEAN;
    return XR_SUCCEEDED(xrGetActionStateBoolean(vr.session, &getInfo, &state))
           && state.isActive && state.currentState;
}

/* Is anything bound to this action on this hand right now? */
static bool32 vrActionBound(XrAction action, uword hand)
{
    XrActionStateGetInfo getInfo;
    XrActionStateBoolean state;

    if (vrTest.active)
    {
        return TRUE;                    /* scripted input acts as a Steam Frame */
    }
    memset(&getInfo, 0, sizeof(getInfo));
    getInfo.type = XR_TYPE_ACTION_STATE_GET_INFO;
    getInfo.action = action;
    getInfo.subactionPath = vr.handPath[hand];
    memset(&state, 0, sizeof(state));
    state.type = XR_TYPE_ACTION_STATE_BOOLEAN;
    return XR_SUCCEEDED(xrGetActionStateBoolean(vr.session, &getInfo, &state))
           && state.isActive;
}

/* PC VR 0.34: single-purpose buttons (pause, special, groups, sensor view,
   attack, guard) work from whichever hand the player bound them to.
   *pressedHand (optional) gets the hand holding it, for haptics. */
static bool32 vrActionPressedAny(XrAction action, uword* pressedHand)
{
    uword hand;

    for (hand = 0; hand < VR_HAND_COUNT; hand++)
    {
        if (vrActionPressedHand(action, hand))
        {
            if (pressedHand != NULL)
            {
                *pressedHand = hand;
            }
            return TRUE;
        }
    }
    return FALSE;
}

/* PC VR 0.36: guard, minding a grip that left-handed mode gave to
   add-to-selection. 'grip' is by role, as vrUpdateInput reads it. */
static bool32 vrGuardPressed(bool32 const* grip)
{
    uword stand = vrGuardGripHand();
    uword hand;

    if (stand >= VR_HAND_COUNT)
    {
        return vrActionPressedAny(vr.guardAction, NULL);
    }
    for (hand = 0; hand < VR_HAND_COUNT; hand++)
    {
        /* a guard button the player bound on the other hand still counts */
        if (hand == stand && vrActionPressedHand(vr.guardAction, hand))
        {
            return TRUE;
        }
    }
    return grip[VR_HAND_LEFT];
}

static bool32 vrActionBoundAny(XrAction action)
{
    return vrActionBound(action, VR_HAND_LEFT) || vrActionBound(action, VR_HAND_RIGHT);
}

static void vrActionStick(uword hand, real32* x, real32* y)
{
    XrActionStateGetInfo getInfo;
    XrActionStateVector2f state;

    hand = vrPhys(hand);                    /* PC VR 0.24: main hand */

    *x = *y = 0.0f;
    if (vrTest.active)
    {
        *x = vrTest.stick[hand][0];
        *y = vrTest.stick[hand][1];
        return;
    }
    memset(&getInfo, 0, sizeof(getInfo));
    getInfo.type = XR_TYPE_ACTION_STATE_GET_INFO;
    getInfo.action = vr.stickAction;
    getInfo.subactionPath = vr.handPath[hand];
    memset(&state, 0, sizeof(state));
    state.type = XR_TYPE_ACTION_STATE_VECTOR2F;
    if (XR_SUCCEEDED(xrGetActionStateVector2f(vr.session, &getInfo, &state)) && state.isActive)
    {
        *x = state.currentState.x;
        *y = state.currentState.y;
    }
}

/* Aim pose of a hand in LOCAL space: position in metres + forward dir */
static bool32 vrHandAimLocal(uword hand, XrTime time, real32 pos[3], real32 dir[3])
{
    XrSpaceLocation location;
    XrVector3f forward = {0.0f, 0.0f, -1.0f}, d;

    memset(&location, 0, sizeof(location));
    location.type = XR_TYPE_SPACE_LOCATION;
    if (XR_FAILED(vrLocateHandSpace(vr.aimSpace[vrPhys(hand)], vr.space, time, &location))
        || !(location.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)
        || !(location.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT))
    {
        return FALSE;
    }
    pos[0] = location.pose.position.x;
    pos[1] = location.pose.position.y;
    pos[2] = location.pose.position.z;
    vr.debugAimPose[hand] = location.pose;
    vrQuatRotate(location.pose.orientation, forward, &d);
    dir[0] = d.x;
    dir[1] = d.y;
    dir[2] = d.z;
    return TRUE;
}

/* PC VR 0.11 band box. The box is a rectangle of view directions, as the
   desktop band-box is a rectangle of the screen: a frame is fixed to the
   head when the button goes down, and each beam is turned into a direction
   from the eye by where it crosses a plane a metre ahead in that frame. */
#define VR_BOX_DRAG_TAN 0.03f    /* PC VR 0.18: drag this far to open a box */   /* PC VR 0.14: a quarter second */
#define VR_BOX_PLANE   0.65f   /* PC VR 0.32: was 1 m - easier to draw closer */

static void vrBoxFrameCapture(void)
{
    XrVector3f ax[3] = {{1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, -1.0f}};
    XrVector3f out;
    uword i;

    vr.boxEye[0] = (vr.eyePose[0].position.x + vr.eyePose[1].position.x) * 0.5f;
    vr.boxEye[1] = (vr.eyePose[0].position.y + vr.eyePose[1].position.y) * 0.5f;
    vr.boxEye[2] = (vr.eyePose[0].position.z + vr.eyePose[1].position.z) * 0.5f;
    for (i = 0; i < 3; i++)
    {
        vrQuatRotate(vr.eyePose[0].orientation, ax[i], &out);
        vr.boxAxes[i][0] = out.x;
        vr.boxAxes[i][1] = out.y;
        vr.boxAxes[i][2] = out.z;
    }
}

static bool32 vrBoxTangent(real32 const pos[3], real32 const dir[3], real32 out[2])
{
    real32 const* f = vr.boxAxes[2];
    real32 denom = dir[0] * f[0] + dir[1] * f[1] + dir[2] * f[2];
    real32 rel[3], t, p[3];
    uword i;

    if (denom < 0.05f)
    {
        return FALSE;                                       //beam not forward
    }
    for (i = 0; i < 3; i++)
    {
        rel[i] = vr.boxEye[i] + f[i] * VR_BOX_PLANE - pos[i];
    }
    t = (rel[0] * f[0] + rel[1] * f[1] + rel[2] * f[2]) / denom;
    for (i = 0; i < 3; i++)
    {
        p[i] = pos[i] + dir[i] * t - vr.boxEye[i];
    }
    out[0] = (p[0] * vr.boxAxes[0][0] + p[1] * vr.boxAxes[0][1] + p[2] * vr.boxAxes[0][2])
           / VR_BOX_PLANE;
    out[1] = (p[0] * vr.boxAxes[1][0] + p[1] * vr.boxAxes[1][1] + p[2] * vr.boxAxes[1][2])
           / VR_BOX_PLANE;
    return TRUE;
}

static void vrBoxBegin(uword hand, bool32 attack, XrTime time,
                       real32 const pos[3], real32 const dir[3], bool32 tracked)
{
    vr.boxLive = FALSE;
    vr.boxAttack = attack;
    vr.boxFocus = FALSE;
    vr.boxGuard = FALSE;
    vr.boxHand = (sdword)hand;
    vr.boxPressTime = time;
    vr.boxCount = 0;
    vrBoxFrameCapture();
    if (!tracked || !vrBoxTangent(pos, dir, vr.boxStart))
    {
        vr.boxStart[0] = vr.boxStart[1] = 0.0f;
    }
}

static void vrBoxEnd(void)
{
    if (vr.boxLive)
    {
        vrWorldBoxCancel();
    }
    vr.boxLive = FALSE;
    vr.boxHand = -1;
    vr.boxPressTime = 0;
    vr.boxCount = 0;
}

/* while the button is held: after a quarter second the box opens from where
   the beam was at the press, and follows the beam from then on */
static void vrBoxTick(XrTime time, real32 const pos[3], real32 const dir[3], bool32 tracked)
{
    real32 cur[2];

    if (vr.boxHand < 0)
    {
        return;
    }
    if (!tracked || !vrBoxTangent(pos, dir, cur))
    {
        return;                                             //keep the last rect
    }
    if (!vr.boxLive)
    {
        /* PC VR 0.18: no waiting - the box opens as soon as the laser moves
           a little (about 1.7 degrees) with the button held; a press and
           release without moving stays a click */
        real32 dx = cur[0] - vr.boxStart[0], dy = cur[1] - vr.boxStart[1];

        if (dx * dx + dy * dy < VR_BOX_DRAG_TAN * VR_BOX_DRAG_TAN)
        {
            return;
        }
        vr.boxLive = TRUE;
        vrHapticPulse((uword)vr.boxHand, 0.25f, 20000000);
        SDL_Log("VR: %s box open", vr.boxGuard ? "guard" : vr.boxFocus ? "focus"
                : vr.boxAttack ? "attack" : "select");
    }
    vr.boxRect[0] = cur[0] < vr.boxStart[0] ? cur[0] : vr.boxStart[0];
    vr.boxRect[1] = cur[1] < vr.boxStart[1] ? cur[1] : vr.boxStart[1];
    vr.boxRect[2] = cur[0] > vr.boxStart[0] ? cur[0] : vr.boxStart[0];
    vr.boxRect[3] = cur[1] > vr.boxStart[1] ? cur[1] : vr.boxStart[1];
    if (vr.boxFocus || vr.boxGuard)
    {
        return;                         //focus and guard boxes have no preview
    }
    {
        sdword count = vrWorldBoxUpdate(vr.boxAttack, vr.boxEye,
                                        (real32 const (*)[3])vr.boxAxes, vr.boxRect);

        if (count > vr.boxCount)
        {
            vrHapticPulse((uword)vr.boxHand, 0.10f, 8000000);
        }
        vr.boxCount = count;
    }
}

/* Where the hands and the floor are this frame, for drawing them. */
static void vrLocateHands(XrTime time)
{
    uword hand;

    for (hand = 0; hand < VR_HAND_COUNT; hand++)
    {
        XrSpaceLocation location;
        uword attempt;

        vr.handPoseValid[hand] = FALSE;
        /* grip first: it is the hand's own pose. Some runtimes leave it
           untracked, so fall back to the aim pose */
        for (attempt = 0; attempt < 2 && !vr.handPoseValid[hand]; attempt++)
        {
            XrSpace space = attempt == 0 ? vr.gripSpace[vrPhys(hand)]
                                         : vr.aimSpace[vrPhys(hand)];

            if (space == XR_NULL_HANDLE)
            {
                continue;
            }
            memset(&location, 0, sizeof(location));
            location.type = XR_TYPE_SPACE_LOCATION;
            if (XR_SUCCEEDED(vrLocateHandSpace(space, vr.space, time, &location))
                && (location.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)
                && (location.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)
                && vrPoseSubmittable(&location.pose))
            {
                vr.handPose[hand] = location.pose;
                vr.handPoseValid[hand] = TRUE;
            }
        }
    }
    if (vr.stageSpace != XR_NULL_HANDLE)
    {
        XrSpaceLocation stage;

        memset(&stage, 0, sizeof(stage));
        stage.type = XR_TYPE_SPACE_LOCATION;
        vr.floorValid = XR_SUCCEEDED(xrLocateSpace(vr.stageSpace, vr.space, time, &stage))
                     && (stage.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)
                     && vrFinite(stage.pose.position.y);
        if (vr.floorValid)
        {
            vr.floorY = stage.pose.position.y;
        }
    }
}

/* Step turning (a comfort setting): flick the right stick sideways to turn
   30 degrees about the focus, played as a quick 0.15 s turn rather than a
   jump so the player keeps track of what moved where; keep holding to go
   on turning a step at a time. Stick right turns you right. */
#define VR_SNAP_ANGLE    0.5235988f     /* 30 degrees */
#define VR_SNAP_RATE     3.49f          /* radians per second: 30 deg in 0.15 s */
#define VR_SNAP_FIRST_NS 500000000LL    /* hold this long before repeating */
#define VR_SNAP_REPEAT_NS 400000000LL

static void vrUpdateSnapTurn(XrTime time, real32 rx, real32 deltaSeconds)
{
    sdword dir = (rx > 0.7f) ? 1 : (rx < -0.7f) ? -1 : 0;

    if (dir != 0 && (dir != vr.snapDir || time >= vr.snapNextAt))
    {
        vr.snapPending -= VR_SNAP_ANGLE * (real32)dir;
        vr.snapNextAt = time + vrTestScaled(dir != vr.snapDir ? VR_SNAP_FIRST_NS
                                                              : VR_SNAP_REPEAT_NS);
        vrHapticPulse(VR_HAND_RIGHT, 0.22f, 14000000);
    }
    if (dir == 0 && rx < 0.4f && rx > -0.4f)
    {
        vr.snapDir = 0;
    }
    else if (dir != 0)
    {
        vr.snapDir = dir;
    }
    if (vr.snapPending != 0.0f)
    {
        real32 step = VR_SNAP_RATE * deltaSeconds;

        if (vr.snapPending > 0.0f)
        {
            step = step < vr.snapPending ? step : vr.snapPending;
        }
        else
        {
            step = -step > vr.snapPending ? -step : vr.snapPending;
        }
        vr.viewYaw += step;
        vr.snapPending -= step;
        if (vr.snapPending < 1e-4f && vr.snapPending > -1e-4f)
        {
            vr.snapPending = 0.0f;
        }
    }
}

/* The game's own pause (its P key), with orders allowed while paused - the
   point of pausing at a table is to plan. Single player only, as the game
   itself rules; the training only allows it once it has been taught. */
/* PC VR 0.34.1: returns FALSE, with a note on the HUD, when the game
   would ignore the key (mission start, cutscene, training) - the button used
   to buzz as if it had worked. */
static bool32 vrTogglePause(void)
{
    if (!vrWorldPauseAllowed())
    {
        vr.infoTitle = "Can't pause right now";
        snprintf(vr.infoText, sizeof(vr.infoText), "%s",
                 "Not allowed at this point in the mission");
        vr.infoGood = FALSE;
        vr.infoUntilMs = SDL_GetTicks() + (vrTest.active ? 30000u : 2200u);
        SDL_Log("VR: pause refused - the game isn't accepting it now");
        return FALSE;
    }
    opPauseOrders = 1;
    /* the game ignores P with Shift down, and Shift is held while the
       add-to-selection grip is: lift it around the key */
    if (vr.prevGripLeft)
    {
        vrPushKey(SDLK_LSHIFT, SDL_SCANCODE_LSHIFT, FALSE);
    }
    vrPushKey(SDLK_p, SDL_SCANCODE_P, TRUE);
    vrPushKey(SDLK_p, SDL_SCANCODE_P, FALSE);
    if (vr.prevGripLeft)
    {
        vrPushKey(SDLK_LSHIFT, SDL_SCANCODE_LSHIFT, TRUE);
    }
    SDL_Log("VR: pause toggled (was %s)", universePause ? "paused" : "running");
    return TRUE;
}

static void vrUpdateInput(XrTime time)
{
    XrActiveActionSet activeSet;
    XrActionsSyncInfo syncInfo;
    real32 pos[VR_HAND_COUNT][3], dir[VR_HAND_COUNT][3];
    real32 panelT[VR_HAND_COUNT] = {0.0f, 0.0f};
    sdword panelX[VR_HAND_COUNT] = {0, 0};
    sdword panelY[VR_HAND_COUNT] = {0, 0};
    bool32 tracked[VR_HAND_COUNT] = {FALSE, FALSE};
    bool32 grip[VR_HAND_COUNT];
    bool32 hoverChanged[VR_HAND_COUNT] = {FALSE, FALSE};
    bool32 panelHit[VR_HAND_COUNT] = {FALSE, FALSE};
    bool32 panelOwns[VR_HAND_COUNT] = {FALSE, FALSE};
    bool32 select[VR_HAND_COUNT], context[VR_HAND_COUNT], back[VR_HAND_COUNT];
    bool32 managerOpen, managerActive, keysOpen;
    bool32 listOwnsRight = FALSE;
    uword const handOrder[VR_HAND_COUNT] = {VR_HAND_RIGHT, VR_HAND_LEFT};
    real32 deltaSeconds = 1.0f / 72.0f;
    uword hand, orderIndex;

    if (vr.state != XR_SESSION_STATE_FOCUSED)
    {
        return;
    }

    activeSet.actionSet = vr.actionSet;
    activeSet.subactionPath = XR_NULL_PATH;
    memset(&syncInfo, 0, sizeof(syncInfo));
    syncInfo.type = XR_TYPE_ACTIONS_SYNC_INFO;
    syncInfo.countActiveActionSets = 1;
    syncInfo.activeActionSets = &activeSet;
    if (XR_FAILED(xrSyncActions(vr.session, &syncInfo)))
    {
        return;
    }
    vrTestInputRead();
    if (vr.lastInputTime != 0 && time > vr.lastInputTime)
    {
        deltaSeconds = (real32)((double)(time - vr.lastInputTime) / 1000000000.0);
        if (deltaSeconds > 0.05f)
        {
            deltaSeconds = 0.05f;
        }
    }
    vr.lastInputTime = time;
    vrBindRefresh();
    for (hand = 0; hand < VR_HAND_COUNT; hand++)
    {
        grip[hand] = vrActionPressedHand(vr.gripAction, hand);
        select[hand] = vrActionPressedHand(vr.selectAction, hand);
        context[hand] = vrActionPressedHand(vr.contextAction, hand);
        back[hand] = vrActionPressedHand(vr.backAction, hand);
        vr.handTrigger[hand] = select[hand];
        vr.handGrip[hand] = grip[hand];
    }
    vrLocateHands(time);

    /* PC VR 0.36: the welcome card closes on any trigger, B, or opening the
       Help tab, and that press does nothing else */
    if (vr.welcomeUp && !vr.welcomeSwallow)
    {
        if (vr.tabletTab == VR_TAB_CONTROLS || select[VR_HAND_LEFT] || select[VR_HAND_RIGHT]
            || back[VR_HAND_LEFT] || back[VR_HAND_RIGHT])
        {
            vr.welcomeUp = FALSE;
            vr.welcomeDone = TRUE;
            vr.welcomeSwallow = TRUE;
            vrSettingsSave();
            SDL_Log("VR: welcome card closed");
        }
    }
    if (vr.welcomeSwallow)
    {
        bool32 held = FALSE;

        for (hand = 0; hand < VR_HAND_COUNT; hand++)
        {
            held = held || select[hand] || back[hand];
            select[hand] = back[hand] = FALSE;
        }
        vr.welcomeSwallow = held;
    }

    /* the tablet follows the selection: Ships when something is picked,
       Fleet when it is cleared - unless the player is reading Controls or
       Settings, which they chose */
    if (selSelected.numShips > 0 && vr.prevSelectedCount == 0
        && vr.tabletTab != VR_TAB_CONTROLS && vr.tabletTab != VR_TAB_SETTINGS
        && vr.tabletTab != VR_TAB_DISPLAY && vr.tabletTab != VR_TAB_ORDERS)
    {
        vr.tabletTab = VR_TAB_SHIPS;
    }
    else if (selSelected.numShips == 0 && vr.prevSelectedCount > 0
             && vr.tabletTab == VR_TAB_SHIPS)
    {
        vr.tabletTab = VR_TAB_FLEET;
    }
    vr.prevSelectedCount = selSelected.numShips;

    /* Steam Frame left d-pad: up pauses, down undoes. Where nothing is
       bound to them (other controllers), pause stays on a left stick tap. */
    {
        uword pauseHand = VR_HAND_LEFT, undoHand = VR_HAND_LEFT;
        bool32 pause = vrActionPressedAny(vr.pauseAction, &pauseHand);
        bool32 undo = vrActionPressedAny(vr.undoAction, &undoHand);
        bool32 bound = vrActionBoundAny(vr.pauseAction);

        if (bound != vr.pauseOnDpad)
        {
            vr.pauseOnDpad = bound;
            SDL_Log("VR: pause is on %s", bound ? "its own button" : "a left stick tap");
        }
        if (pause && !vr.prevPause && vr.worldInteractive)
        {
            bool32 ok = vrTogglePause();

            vrHapticPulse(pauseHand, ok ? 0.30f : 0.10f, ok ? 26000000 : 14000000);
        }
        /* PC VR 0.19: d-pad down is the selection's special ability
           (Homeworld's Z); undo stays on the tablet's Orders tab */
        if (undo && !vr.prevUndo && vr.worldInteractive && !vrWorldManagerActive())
        {
            sdword used = vrWorldSpecialActivate(vr.infoText, (sdword)sizeof(vr.infoText));

            vr.infoTitle = "Special ability";
            vr.infoGood = used > 0;
            vr.infoUntilMs = SDL_GetTicks() + (vrTest.active ? 30000u : 2200u);
            vrHapticPulse(undoHand, used > 0 ? 0.40f : 0.12f,
                          used > 0 ? 32000000 : 16000000);
            SDL_Log("VR: special ability button - %d ship(s): %s", (int)used, vr.infoText);
        }
        vr.prevPause = pause;
        vr.prevUndo = undo;
    }

    /* PC VR 0.12 Steam Frame left d-pad left: tap steps through the saved
       groups (1, 2, 3 ... as Homeworld's number keys), hold selects every
       combat ship in view */
    {
        static uword groupsHand = VR_HAND_LEFT;
        bool32 groups = vrActionPressedAny(vr.groupsAction, &groupsHand);
        bool32 usable = vr.worldInteractive && gameIsRunning
                     && !vrWorldManagerActive() && !vrWorldSensorsBriefing();

        if (groups && !vr.prevGroups)
        {
            vr.groupsPressTime = time;
            vr.groupsHoldDone = FALSE;
        }
        else if (groups && usable && !vr.groupsHoldDone
                 && time - vr.groupsPressTime >= vrTestScaled(500000000LL))
        {
            bool32 done = vrWorldSelectCombat();

            vr.groupsHoldDone = TRUE;
            vrHapticPulse(groupsHand, done ? 0.40f : 0.10f,
                          done ? 35000000 : 14000000);
        }
        else if (!groups && vr.prevGroups && usable && !vr.groupsHoldDone)
        {
            sdword next = vrWorldNextGroup(vr.lastGroup);
            bool32 done = next >= 0 && vrWorldCommand(VRW_CMD_GROUP_RECALL, next);

            if (done)
            {
                vr.lastGroup = next;
            }
            vrHapticPulse(groupsHand, done ? 0.32f : 0.10f,
                          done ? 26000000 : 14000000);
            SDL_Log("VR: groups button -> group %d (%s)", (int)next,
                    done ? "selected" : "no saved groups");
        }
        vr.prevGroups = groups;
    }

    /* Steam Frame right Y: switch between the table and bridge views */
    {
        uword viewHand = VR_HAND_RIGHT;
        bool32 viewMode = vrActionPressedAny(vr.viewModeAction, &viewHand);

        /* PC VR 0.10: right Y moves between the normal and sensor views */
        if (viewMode && !vr.prevViewMode && vr.worldInteractive && gameIsRunning
            && !vrWorldSensorsBriefing())
        {
            bool32 open = vrWorldCommand(VRW_CMD_SENSORS, 0)
                        && vrWorldSensorsOverlayActive();

            vr.zoomLatched = TRUE;
            vrHapticPulse(viewHand, 0.40f, 40000000);
            SDL_Log("VR: sensor view button -> %s", open ? "on" : "off");
        }
        vr.prevViewMode = viewMode;
    }
    /* A manager owns the pointer as soon as the game opens it, but it only
       takes input away from the world once its panel has actually reached
       the compositor. Otherwise a presentation failure locks the user out
       of every control they could use to recover. */
    managerOpen = vr.worldInteractive && vrWorldManagerActive();
    managerActive = managerOpen && vr.managerState == VR_MGR_VISIBLE;

    /* Typing is not only a menu activity: the escape menu's save-game name and
       the in-game chat both ask for text with a world up and the wheel owning
       the left trigger. While the keyboard is on screen it behaves like an
       open manager - the panel is shown whatever the player toggled, it owns
       any ray that crosses it, and the wheel stands down - because a keyboard
       you cannot see or click is worse than none.

       One frame behind, since vrKeysUpdate runs below once the pointer has
       been resolved. At 72Hz that is the frame the key appears on, not one
       where a press could go astray: the keyboard is not hittable yet either. */
    keysOpen = vrKeysActive();

    /* The mission has taken the sensors map to show the player something. The
       hands are hidden for the duration (vrWorldSetRay invalidates the rays),
       so end whatever gesture they were in the middle of: releasing a button
       the player can no longer aim would otherwise commit an order at a
       destination frozen at the moment the briefing started. A path already
       committed goes on being flown - that fleet has its orders. */
    {
        bool32 briefing = vr.worldInteractive && vrWorldSensorsBriefing();

        if (briefing && !vr.prevBriefing)
        {
            if (vrWorldMoveActive())
            {
                vrWorldMoveCancel();
            }
            if (vrWorldPathDrawing())
            {
                vrWorldPathCancel();
            }
            vrWorldSweepCancel();
            vrWorldTargetSweepCancel();
            vr.selectGestureHand = -1;
            vr.selectGestureMode = VR_GESTURE_NONE;
            vr.contextGestureHand = -1;
            vr.contextGestureMode = VR_GESTURE_NONE;
            vr.attackGestureHand = -1;
            vr.attackViaBack = FALSE;
            vrBoxEnd();
            vr.moveDepthInput = 0.0f;
            vr.moveDepthHeld = 0.0f;
            SDL_Log("VR: mission sensors briefing - hands hidden");
        }
        else if (!briefing && vr.prevBriefing)
        {
            SDL_Log("VR: mission sensors briefing over - hands back");
        }
        vr.prevBriefing = briefing;
    }

    /* feed both aim rays into the world-interaction layer (in-game only;
       vrWorldFrameBegin gates on a live game world) */
    if (vr.worldInteractive)
    {
        memset(pos, 0, sizeof(pos));
        memset(dir, 0, sizeof(dir));
        for (hand = 0; hand < VR_HAND_COUNT; hand++)
        {
            tracked[hand] = vrHandAimLocal(hand, time, pos[hand], dir[hand]);
            hoverChanged[hand] =
                vrWorldSetRay((sdword)hand, pos[hand], dir[hand], tracked[hand]);
        }
        /* PC VR 0.29: the head, for panning and fading sound */
        {
            XrVector3f f = {0.0f, 0.0f, -1.0f}, r = {1.0f, 0.0f, 0.0f}, hf, hr;
            real32 hp[3], fw[3], rt[3];

            hp[0] = (vr.eyePose[0].position.x + vr.eyePose[1].position.x) * 0.5f;
            hp[1] = (vr.eyePose[0].position.y + vr.eyePose[1].position.y) * 0.5f;
            hp[2] = (vr.eyePose[0].position.z + vr.eyePose[1].position.z) * 0.5f;
            vrQuatRotate(vr.eyePose[0].orientation, f, &hf);
            vrQuatRotate(vr.eyePose[0].orientation, r, &hr);
            fw[0] = hf.x; fw[1] = hf.y; fw[2] = hf.z;
            rt[0] = hr.x; rt[1] = hr.y; rt[2] = hr.z;
            vrWorldSetHead(hp, fw, rt, (vr.eyePose[0].orientation.w * vr.eyePose[0].orientation.w
                                         + vr.eyePose[0].orientation.y * vr.eyePose[0].orientation.y) > 0.0f);
        }
        if (vr.frameCount % VR_DEBUG_INTERVAL == 1)
        {
            XrPosef const* aim = &vr.debugAimPose[VR_HAND_RIGHT];

            SDL_Log("VRDBG AIM frame=%u R tracked=%d pos=(%.4f %.4f %.4f) "
                    "q=(%.4f %.4f %.4f %.4f) minusZ=(%.4f %.4f %.4f)",
                    (unsigned)vr.frameCount, (int)tracked[VR_HAND_RIGHT],
                    pos[VR_HAND_RIGHT][0], pos[VR_HAND_RIGHT][1], pos[VR_HAND_RIGHT][2],
                    aim->orientation.x, aim->orientation.y,
                    aim->orientation.z, aim->orientation.w,
                    dir[VR_HAND_RIGHT][0], dir[VR_HAND_RIGHT][1],
                    dir[VR_HAND_RIGHT][2]);
        }
    }
    if (vr.worldInteractive && !managerActive && !keysOpen
        && vr.selectGestureHand != VR_HAND_RIGHT
        && vr.contextGestureHand != VR_HAND_RIGHT)
    {
        real32 srx, sry;

        vrActionStick(VR_HAND_RIGHT, &srx, &sry);
        listOwnsRight = vrUpdateShipList(time, select[VR_HAND_RIGHT]
                                               && !vr.prevSelect[VR_HAND_RIGHT],
                                         sry, deltaSeconds);
    }
    else
    {
        vr.listHover = -1;
    }
    /* PC VR 0.13: the tablet is faint, so ships behind it show through,
       until the laser is on it or you look straight at it */
    {
        real32 target = (listOwnsRight || vr.tabletLooked) ? 1.0f : VR_TABLET_FAINT;
        real32 step = deltaSeconds * 5.0f;

        if (vrTest.active)
        {
            vr.tabletFade = target;                          //no easing at 1 fps
        }
        else if (vr.tabletFade < target)
        {
            vr.tabletFade = vr.tabletFade + step > target ? target : vr.tabletFade + step;
        }
        else
        {
            vr.tabletFade = vr.tabletFade - step < target ? target : vr.tabletFade - step;
        }
    }

    if (!vr.worldInteractive)
    {
        /* menu mode: left stick synthesizes Homeworld's right-button drag */
        real32 lx, ly;

        vrActionStick(VR_HAND_LEFT, &lx, &ly);
        if (lx * lx + ly * ly > 0.04f)
        {
            if (!vr.stickRotating)
            {
                vrPushMouseButton(SDL_BUTTON_RIGHT, TRUE);
                vr.stickRotating = TRUE;
            }
            vr.pointerX += (sdword)(lx * 22.0f);
            vr.pointerY -= (sdword)(ly * 22.0f);
            if (vr.pointerX < 0) vr.pointerX = 0;
            if (vr.pointerY < 0) vr.pointerY = 0;
            if (vr.pointerX >= vr.width)  vr.pointerX = vr.width - 1;
            if (vr.pointerY >= vr.height) vr.pointerY = vr.height - 1;
            SDL_WarpMouseInWindow(sdlwindow, (int)vr.pointerX, (int)vr.pointerY);
        }
        else if (vr.stickRotating)
        {
            vrPushMouseButton(SDL_BUTTON_RIGHT, FALSE);
            vr.stickRotating = FALSE;
        }
    }
    else
    {
        /* in-game: left stick turns the battle (orbits the game camera),
           right stick up/down zooms, and a sideways flick of the right stick
           steps through the fleet. The flick has to be a clear sideways one
           - well past the zoom's deadzone across, and close to level - so
           zooming never fires it by accident. */
        real32 lx, ly, rx, ry;

        vrActionStick(VR_HAND_LEFT, &lx, &ly);
        vrActionStick(VR_HAND_RIGHT, &rx, &ry);
        if (vr.frameCount % VR_DEBUG_INTERVAL == 1)
        {
            SDL_Log("VRDBG INPUT frame=%u source=sticks L=(%.5f %.5f) "
                    "R=(%.5f %.5f) deadzoneL=%d",
                    (unsigned)vr.frameCount, lx, ly, rx, ry,
                    (int)(lx * lx + ly * ly > 0.04f));
        }

        /* Pull the hologram back to the whole battlespace when the sensor
           view comes up, and put it back afterwards. Watched as a state
           change rather than done at the toggle, so both the wheel and the
           stick click get it without either having to know about scale.

           The clamp is deliberately bypassed: VR_WORLD_SCALE_MAX exists to
           stop the battle being shrunk past the point of being playable, and
           the sensor view is the one case where seeing all of it at once is
           the entire point. */
        if (vr.worldInteractive
            && vrWorldSensorsOverlayActive() != vr.prevSensorsOverlay)
        {
            vr.prevSensorsOverlay = vrWorldSensorsOverlayActive();
            if (vr.prevSensorsOverlay)
            {
                /* The sensor view holds the camera at 1.8x the battlespace's
                   span from its centre (VRW_SENSOR_CAM_FACTOR); this size
                   fits that span into the view's diameter, centred on the
                   table. */
                real32 metres = vrWorldSensorsViewMetres();

                vr.viewDistBeforeSensors = vr.viewDist;
                vr.viewDist = metres * 0.5f * 1.8f;
                SDL_Log("VR: sensor view size %.2f -> %.2f (span %.0f)",
                        vr.viewDistBeforeSensors, vr.viewDist,
                        vrWorldSensorsSpan());
            }
            else if (vr.viewDistBeforeSensors > 0.0f)
            {
                SDL_Log("VR: sensor view size restored to %.2f",
                        vr.viewDistBeforeSensors);
                vr.viewDist = vr.viewDistBeforeSensors;
            }
        }

        /* The Sensors Manager is a 3D strategic map, not a flat screen, and
           it is where long-range moves and hyperspace are issued - so it has
           to be navigable. Its own camera takes the sticks while it is open;
           without this the sticks were simply suppressed along with every
           other manager's, leaving a strategic view that could be pointed at
           but never moved. Selection there already works, since dragging the
           ray band-boxes exactly as dragging a mouse does. */
        if (managerActive)
        {
            vrWorldGlideStop();     //PC VR 0.15.1: no lurch when it closes
        }
        if (vrWorldSensorsActive())
        {
            if (lx * lx + ly * ly > 0.04f)
            {
                vrWorldSensorsOrbit(-lx * 0.030f, ly * 0.022f);
            }
            if (ry > 0.25f || ry < -0.25f)
            {
                vrWorldSensorsZoom(1.0f - ry * 0.030f);
            }
        }
        else if (!managerActive)
        {
            /* PC VR 0.10: the left stick glides the view's focus across the
               flat movement plane, in the direction the player is facing. */
            {
                /* PC VR 0.15: called every frame, so the glide can ease in
                   and out; a curved response gives fine control near the
                   centre of the stick */
                XrPosef head;
                real32 yawFromView = 0.0f;
                real32 mag = sqrtf(lx * lx + ly * ly);
                real32 gx = 0.0f, gy = 0.0f;

                if (mag > 0.15f)
                {
                    real32 k = (mag - 0.15f) / 0.85f;

                    k = (k > 1.0f ? 1.0f : k);
                    k = k * sqrtf(k) / mag;                 //response ^1.5
                    gx = lx * k;
                    gy = ly * k;
                }
                if (vrLocateHead(time, &head))
                {
                    yawFromView = vrHeadYaw(head) - vr.viewYaw;
                }
                /* PC VR 0.32: if the left laser is on a ship as the stick
                   starts moving, up/down zooms around that ship instead of
                   gliding - decided at the start of the push, so a glide
                   across a battle never flips into a zoom */
                if (mag > 0.15f && !vr.leftStickPushed)
                {
                    vr.leftStickPushed = TRUE;
                    /* PC VR 0.33.1: never on the sensor map - the zoom can't
                       run there, and the latch left the stick dead */
                    vr.leftZoomShip = vrWorldSensorsOverlayActive() ? NULL
                                    : vrWorldHandShip(VR_HAND_LEFT);
                    if (vr.leftZoomShip != NULL)
                    {
                        vrHapticPulse(VR_HAND_LEFT, 0.25f, 20000000);
                        SDL_Log("VR: left stick zooms toward the ship under the left laser");
                    }
                }
                else if (mag <= 0.12f)
                {
                    vr.leftStickPushed = FALSE;
                    vr.leftZoomShip = NULL;
                }
                if (vr.leftZoomShip != NULL)
                {
                    vrWorldGlideStop();
                    if (ly > 0.2f || ly < -0.2f)
                    {
                        real32 amount = (ly > 0.0f ? ly - 0.2f : ly + 0.2f) / 0.8f;

                        if (!vrWorldZoomAround(vr.leftZoomShip,
                                               expf(-amount * vrSettingZoomRate() * deltaSeconds)))
                        {
                            vr.leftZoomShip = NULL;         //gone: the rest of the push does nothing
                        }
                    }
                }
                else if (!vr.leftStickPushed || vr.leftZoomShip == NULL)
                {
                    vrWorldGlide(gy * vrSettingGlideScale(), gx * vrSettingGlideScale(),
                                 yawFromView, deltaSeconds);
                }
            }
        }

        /* Right stick (PC VR 0.10): sideways turns smoothly, up/down zooms.
           Zooming out past the furthest view flows into the sensor view, and
           zooming in past its nearest flows back - Homeworld's own rhythm of
           pulling back to the map and diving into the fight. A transition
           waits for the stick to come back to centre before another one can
           happen, so holding the stick never bounces between the two. */
        if (!managerActive && !vrWorldSensorsActive() && !listOwnsRight
            && !vrWorldMoveActive())
        {
            if (rx > 0.2f || rx < -0.2f)
            {
                real32 turn = (rx > 0.0f ? rx - 0.2f : rx + 0.2f) / 0.8f;

                if (vrSettings[VR_SET_TURNING] == 0)
                {
                    vr.viewYaw -= turn * vrSettingTurnRate() * deltaSeconds;
                }
            }
            if (vrSettings[VR_SET_TURNING] == 1)
            {
                vrUpdateSnapTurn(time, rx, deltaSeconds);
            }
            if (ry > 0.25f || ry < -0.25f)
            {
                real32 amount = (ry > 0.0f ? ry - 0.25f : ry + 0.25f) / 0.75f;
                real32 ratio = expf(-amount * vrSettingZoomRate() * deltaSeconds);
                bool32 atLimit;

                if (vrWorldSensorsOverlayActive())
                {
                    atLimit = vrWorldSensorsZoom(ratio) && ry > 0.0f;
                }
                else
                {
                    real32 residual = vrWorldCameraZoom(ratio);

                    atLimit = ry < 0.0f && residual > 1.0001f;
                }
                /* PC VR 0.32: zooming no longer opens or closes the sensor
                   view - that is the Y button's job alone */
                atLimit = FALSE;
                if (atLimit && !vr.zoomLatched)
                {
                    vr.zoomAtLimit += deltaSeconds;
                    if (vr.zoomAtLimit > VR_ZOOM_FLOW_SECONDS)
                    {
                        bool32 open = vrWorldToggleSensors();

                        vr.zoomLatched = TRUE;
                        vr.zoomAtLimit = 0.0f;
                        vrHapticPulse(VR_HAND_RIGHT, 0.34f, 30000000);
                        SDL_Log("VR: zoom flowed %s the sensor view",
                                open ? "into" : "out of");
                    }
                }
                else
                {
                    vr.zoomAtLimit = 0.0f;
                }
            }
            else
            {
                vr.zoomAtLimit = 0.0f;
                vr.zoomLatched = FALSE;
            }
        }
        if (vr.stickRotating)
        {
            vrPushMouseButton(SDL_BUTTON_RIGHT, FALSE);
            vr.stickRotating = FALSE;
        }
    }

    if (!vr.worldInteractive)
    {
        /* zoom: right stick Y accumulates into mouse wheel ticks */
        real32 rx, ry;

        vrActionStick(VR_HAND_RIGHT, &rx, &ry);
        if (ry > 0.25f || ry < -0.25f)
        {
            vr.wheelAccum += ry * 0.12f;
        }
        while (vr.wheelAccum >= 1.0f || vr.wheelAccum <= -1.0f)
        {
            SDL_Event event;
            sdword step = (vr.wheelAccum > 0.0f) ? 1 : -1;

            memset(&event, 0, sizeof(event));
            event.type = SDL_MOUSEWHEEL;
            event.wheel.windowID = SDL_GetWindowID(sdlwindow);
            event.wheel.y = step;
            SDL_PushEvent(&event);
            vr.wheelAccum -= (real32)step;
        }
    }

    /* Resolve each hand against both surfaces. The nearest physical hit owns
       input; manager screens explicitly take priority. A gesture that began
       on the panel remains locked to that hand until its button is released. */
    vr.pointerValid = FALSE;
    vr.pointerHand = -1;
    if (!vr.stickRotating)
    {
        /* A mission briefing on the sensors map takes the pointer too, or the
           reticle would go on tracking a beam that is no longer drawn. The
           game ignores clicks there anyway - Sensors.c gates them on
           smFleetIntel - so nothing is lost by not aiming at it. */
        bool32 panelAvailable = (!vr.worldInteractive || !vr.panelHidden
                                 || managerOpen || keysOpen)
                             && !(vr.worldInteractive && vrWorldSensorsBriefing());
        sdword lockedPanelHand = -1;
        sdword pointerCandidate = -1;
        bool32 hudSeeThrough = vrHudTransparent() && !keysOpen;

        for (hand = 0; hand < VR_HAND_COUNT; hand++)
        {
            real32 worldT;

            if (!panelAvailable)
            {
                continue;
            }
            panelHit[hand] = vrPointerFromHand(hand, time, &panelX[hand],
                                               &panelY[hand], &panelT[hand]);
            /* the HUD is mostly see-through: only its interface catches
               the ray, and the battle behind the rest stays pointable */
            if (panelHit[hand] && hudSeeThrough
                && !vrHudOpaqueAt(hand, panelX[hand], panelY[hand]))
            {
                panelHit[hand] = FALSE;
            }
            if (!panelHit[hand])
            {
                continue;
            }
            worldT = vr.worldInteractive ? vrWorldHandHitDistance((sdword)hand) : -1.0f;
            /* The panel is composited over the battle, so whatever is drawn
               on it is in front of everything as far as the eye can tell -
               and the see-through parts were already ruled out above. */
            panelOwns[hand] = !vr.worldInteractive || managerOpen || keysOpen
                           || hudSeeThrough
                           || worldT < 0.0f || panelT[hand] <= worldT;
            if (panelOwns[hand] && vr.worldInteractive)
            {
                vrWorldSetRayLimit((sdword)hand, panelT[hand]);
            }
        }

        if (vr.selectGestureMode == VR_SELECT_PANEL)
        {
            lockedPanelHand = vr.selectGestureHand;
        }
        else if (vr.contextGestureMode == VR_CONTEXT_PANEL)
        {
            lockedPanelHand = vr.contextGestureHand;
        }
        if (lockedPanelHand >= 0 && panelHit[lockedPanelHand])
        {
            pointerCandidate = lockedPanelHand;
        }
        else if (panelOwns[VR_HAND_RIGHT])
        {
            pointerCandidate = VR_HAND_RIGHT;
        }
        else if (panelOwns[VR_HAND_LEFT])
        {
            pointerCandidate = VR_HAND_LEFT;
        }

        if (pointerCandidate >= 0)
        {
            vr.pointerX = panelX[pointerCandidate];
            vr.pointerY = panelY[pointerCandidate];
            vr.panelHitT = panelT[pointerCandidate];
            vr.pointerHand = pointerCandidate;
            vr.pointerValid = TRUE;
            SDL_WarpMouseInWindow(sdlwindow, vr.pointerX, vr.pointerY);
        }
    }
    if (vr.worldInteractive)
    {
        for (hand = 0; hand < VR_HAND_COUNT; hand++)
        {
            /* a tick as the beam crosses a ship: only with Haptics: Full */
            if (!managerActive && hoverChanged[hand] && !panelOwns[hand]
                && vrHapticsLevel == 0)
            {
                vrHapticPulse(hand, 0.16f, 12000000);
            }
        }
    }

    /* The keyboard overlay decides for itself whether it is up, and needs the
       pointer before the trigger is looked at so a press lands on the key the
       player can see highlighted. */
    {
        sdword keyX, keyY;

        vrPanelLogical(vr.pointerX, vr.pointerY, &keyX, &keyY);
        vrKeysUpdate(vr.pointerValid, keyX, keyY);
    }

    /* Trigger selection is captured by the hand and surface on press. This
       prevents the other controller, or a ray crossing the wrist panel,
       from stealing the release. */
    for (orderIndex = 0; orderIndex < VR_HAND_COUNT; orderIndex++)
    {
        hand = handOrder[orderIndex];
        if (hand == VR_HAND_LEFT && vr.worldInteractive && !keysOpen)
        {
            vr.prevSelect[hand] = select[hand];             //left trigger: follow (handled above)
            continue;
        }
        if (hand == VR_HAND_RIGHT && listOwnsRight
            && vr.selectGestureHand != (sdword)hand)
        {
            vr.prevSelect[hand] = select[hand];             //pointing at the tablet
            continue;
        }
        if (select[hand] && !vr.prevSelect[hand])
        {
            if (vr.attackGestureHand == (sdword)hand)
            {
                /* the attack button owns this hand while it is held */
            }
            /* The trigger is otherwise unbound during a move preview, so it
               is what draws a freehand flight path: sweep with both held and
               the swept curve becomes the waypoints. */
            else if (vr.contextGestureMode == VR_CONTEXT_MOVE
                && vr.contextGestureHand == (sdword)hand
                && vrWorldMoveActive())
            {
                vrWorldPathBegin((sdword)hand);
                vr.selectGestureHand = hand;
                vr.selectGestureMode = VR_SELECT_PATH;
                vrHapticPulse(hand, 0.30f, 22000000);
            }
            /* Same grammar one step across: A previews an order, and sweeping
               the trigger during it elaborates that order. During a move it
               draws a route; during an attack it collects more targets, which
               all go out as one clWrapAttack when A is released. */
            else if (vr.contextGestureMode == VR_CONTEXT_ORDER
                     && vr.contextGestureHand == (sdword)hand
                     && vrWorldContextIntent((sdword)hand) == VRW_INTENT_ATTACK)
            {
                vrWorldTargetSweepBegin((sdword)hand);
                vr.selectGestureHand = hand;
                vr.selectGestureMode = VR_SELECT_TARGETS;
                vrHapticPulse(hand, 0.30f, 22000000);
            }
            else if (vr.selectGestureHand < 0 && vr.contextGestureHand < 0)
            {
                if (panelOwns[hand])
                {
                    sdword keyX, keyY;

                    vr.pointerX = panelX[hand];
                    vr.pointerY = panelY[hand];
                    vr.panelHitT = panelT[hand];
                    vr.pointerHand = hand;
                    vr.pointerValid = TRUE;
                    SDL_WarpMouseInWindow(sdlwindow, vr.pointerX, vr.pointerY);
                    /* The keyboard is drawn over the game's own screen, so it
                       gets first refusal on a press landing inside it: what is
                       underneath a key must never also be clicked. */
                    vrPanelLogical(vr.pointerX, vr.pointerY, &keyX, &keyY);
                    if (vrKeysPress(keyX, keyY))
                    {
                        vrHapticPulse(hand, 0.28f, 18000000);
                        vr.selectGestureHand = hand;
                        vr.selectGestureMode = VR_SELECT_KEYBOARD;
                    }
                    else
                    {
                        vrPushMouseButton(SDL_BUTTON_LEFT, TRUE);
                        vr.selectGestureHand = hand;
                        vr.selectGestureMode = VR_SELECT_PANEL;
                    }
                }
                else if (hand == VR_HAND_RIGHT && vr.guardPick == 2 && vr.worldInteractive)
                {
                    /* PC VR 0.35: armed from the tablet - the guard code
                       below takes this press */
                }
                else if (vr.worldInteractive && !managerActive)
                {
                    bool32 changed = FALSE;

                    /* PC VR 0.16: the right grip adds (the hand that selects) */
                    vr.selectAdditive = grip[VR_HAND_RIGHT];
                    vr.selectGestureHand = hand;
                    /* Homeworld's left button both selects and issues the
                       default order, told apart by what is under it: one of
                       your own ships selects, a hostile or a resource orders
                       the current selection to act on it (mrObjectClick).
                       Mirror that - point at a rock with harvesters up and
                       pull, point at a derelict with a Salvage Corvette and
                       pull. The trigger is the fast path; A/X stays for orders
                       that need a previewed position in 3D. */
                    if (vrWorldHandHasTarget((sdword)hand)
                        && !vrWorldHandHasSelectable((sdword)hand)
                        && selSelected.numShips > 0)
                    {
                        vrworldintent intent = vrWorldContextIntent((sdword)hand);
                        bool32 issued = vrWorldContextOrder((sdword)hand);

                        vr.selectGestureMode = VR_SELECT_CLICK;
                        vr.lastSelectTime[hand] = 0;
                        vrHapticPulse(hand, issued ? 0.46f : 0.12f,
                                      issued ? 38000000 : 16000000);
                        SDL_Log("VR: hand %u trigger order intent=%d issued=%d",
                                (unsigned)hand, (int)intent, (int)issued);
                    }
                    else if (vrWorldHandHasTarget((sdword)hand))
                    {
                        bool32 doubleTrigger =
                            vrWorldHandHasSelectable((sdword)hand)
                            && vr.lastSelectTime[hand] != 0
                            && time > vr.lastSelectTime[hand]
                            && time - vr.lastSelectTime[hand] <= VR_DOUBLE_TRIGGER_NS;

                        if (doubleTrigger)
                        {
                            changed = vrWorldSelectType((sdword)hand, vr.selectAdditive);
                            vr.lastSelectTime[hand] = 0;
                            SDL_Log("VR: hand %u double-trigger type select additive=%d changed=%d",
                                    (unsigned)hand, (int)vr.selectAdditive, (int)changed);
                        }
                        else
                        {
                            changed = vrWorldSelectClick((sdword)hand, vr.selectAdditive);
                            vr.lastSelectTime[hand] =
                                vrWorldHandHasSelectable((sdword)hand) ? time : 0;
                            SDL_Log("VR: hand %u trigger select additive=%d changed=%d",
                                    (unsigned)hand, (int)vr.selectAdditive, (int)changed);
                        }
                        vr.selectGestureMode = VR_SELECT_CLICK;
                    }
                    else
                    {
                        /* PC VR 0.11: empty space. A short pull clears the
                           selection; held for a quarter second it opens a
                           select box instead (the old sweep brush is gone) */
                        vr.lastSelectTime[hand] = 0;
                        vrBoxBegin(hand, FALSE, time, pos[hand], dir[hand],
                                   tracked[hand]);
                        vr.selectGestureMode = VR_SELECT_SWEEP;
                        SDL_Log("VR: hand %u select box pending additive=%d",
                                (unsigned)hand, (int)vr.selectAdditive);
                    }
                    if (changed)
                    {
                        vrHapticPulse(hand, 0.38f, 30000000);
                    }
                }
            }
        }
        else if (!select[hand] && vr.prevSelect[hand]
                 && vr.selectGestureHand == (sdword)hand)
        {
            bool32 changed = FALSE;

            if (grip[VR_HAND_RIGHT])
            {
                vr.selectAdditive = TRUE;   //PC VR 0.16: grip any time before release
            }

            if (vr.selectGestureMode == VR_SELECT_PANEL)
            {
                vrPushMouseButton(SDL_BUTTON_LEFT, FALSE);
            }
            else if (vr.selectGestureMode == VR_SELECT_KEYBOARD)
            {
                vrKeysRelease();
            }
            else if (vr.selectGestureMode == VR_SELECT_SWEEP)
            {
                if (vr.boxLive)
                {
                    vr.boxLive = FALSE;
                    changed = vrWorldBoxCommit((sdword)hand, vr.selectAdditive);
                    SDL_Log("VR: hand %u select box commit additive=%d changed=%d",
                            (unsigned)hand, (int)vr.selectAdditive, (int)changed);
                }
                else if (!vr.selectAdditive)
                {
                    changed = vrWorldSelectionClear();
                    SDL_Log("VR: hand %u click on empty space, cleared=%d",
                            (unsigned)hand, (int)changed);
                }
                vrBoxEnd();
            }
            else if (vr.selectGestureMode == VR_SELECT_PATH)
            {
                changed = vrWorldPathFinishStroke();
                SDL_Log("VR: hand %u path stroke committed=%d points=%d",
                        (unsigned)hand, (int)changed,
                        (int)vrWorldPathPointCount());
            }
            else if (vr.selectGestureMode == VR_SELECT_TARGETS)
            {
                /* Keep the list; the order button's release is what issues the
                   order. Lift the brush though, or the ray would go on adding
                   whatever it crosses while the player looks around. */
                vrWorldTargetSweepPaint(FALSE);
                SDL_Log("VR: hand %u target sweep holding %d target(s)",
                        (unsigned)hand, (int)vrWorldTargetSweepCount());
            }
            if (changed)
            {
                vrHapticPulse(hand, 0.42f, 35000000);
            }
            vr.selectGestureHand = -1;
            vr.selectGestureMode = VR_GESTURE_NONE;
        }
        vr.prevSelect[hand] = select[hand];
    }

    /* A/X previews a native smart order while held and commits it on
       release. Empty space starts a move preview; an invalid target never
       falls through into an accidental move. */
    for (orderIndex = 0; orderIndex < VR_HAND_COUNT; orderIndex++)
    {
        hand = handOrder[orderIndex];
        if (context[hand] && !vr.prevContext[hand])
        {
            SDL_Log("VR: hand %u A/X press (gestures ctx=%d sel=%d atk=%d panel=%d)",
                    (unsigned)hand, (int)vr.contextGestureHand,
                    (int)vr.selectGestureHand, (int)vr.attackGestureHand,
                    (int)panelOwns[hand]);
            /* attackGestureHand too: two order previews on one hand would
               each think they owned the trigger */
            if (vr.contextGestureHand < 0 && vr.selectGestureHand < 0
                && vr.attackGestureHand < 0)
            {
                if (hand == VR_HAND_LEFT && vr.worldInteractive && !managerActive
                    && !keysOpen && !panelOwns[hand])
                {
                    /* Left X is a held modifier in-game: add to the
                       selection (Shift), and store rather than recall on the
                       groups. */
                    vrHapticPulse(hand, 0.12f, 12000000);
                }
                else if (panelOwns[hand])
                {
                    sdword keyX, keyY;

                    vr.pointerX = panelX[hand];
                    vr.pointerY = panelY[hand];
                    vr.panelHitT = panelT[hand];
                    vr.pointerHand = hand;
                    vr.pointerValid = TRUE;
                    SDL_WarpMouseInWindow(sdlwindow, vr.pointerX, vr.pointerY);
                    vrPanelLogical(vr.pointerX, vr.pointerY, &keyX, &keyY);
                    /* The keyboard has no right-button verb, but the screen
                       underneath does, and a key press must not reach it. */
                    if (!vrKeysCovers(keyX, keyY))
                    {
                        vrPushMouseButton(SDL_BUTTON_RIGHT, TRUE);
                        vr.contextGestureHand = hand;
                        vr.contextGestureMode = VR_CONTEXT_PANEL;
                    }
                }
                else if (vr.worldInteractive && !managerActive)
                {
                    vrworldintent intent = vrWorldContextIntent((sdword)hand);

                    vr.contextGestureHand = hand;
                    /* PC VR 0.10: with ships selected, A is always the move
                       gesture - aim along the movement plane, stick for
                       height, release to go. Released on an object, it
                       becomes that object's order instead (see release). */
                    if (vrWorldMoveBegin((sdword)hand))
                    {
                        vr.contextGestureMode = VR_CONTEXT_MOVE;
                        vr.moveToggleStage = 1;
                        vr.movePressTime = time;
                        vr.moveDepthInput = 0.0f;
                        vr.moveDepthHeld = 0.0f;
                        vrHapticPulse(hand, 0.24f, 26000000);
                        SDL_Log("VR: hand %u move preview begin", (unsigned)hand);
                    }
                    else if (vrWorldHandHasTarget((sdword)hand))
                    {
                        vr.contextGestureMode = VR_CONTEXT_ORDER;
                        vrHapticPulse(hand,
                                      intent == VRW_INTENT_INVALID ? 0.10f : 0.26f,
                                      intent == VRW_INTENT_INVALID ? 18000000 : 28000000);
                        SDL_Log("VR: hand %u smart-order preview intent=%d",
                                (unsigned)hand, (int)intent);
                    }
                    else if (intent == VRW_INTENT_MOVE
                             && vrWorldMoveBegin((sdword)hand))
                    {
                        vr.contextGestureMode = VR_CONTEXT_MOVE;
                        vr.moveDepthInput = 0.0f;
                        vr.moveDepthHeld = 0.0f;
                        vrHapticPulse(hand, 0.24f, 26000000);
                        SDL_Log("VR: hand %u move preview begin", (unsigned)hand);
                    }
                    else
                    {
                        vr.contextGestureHand = -1;
                    }
                }
            }
        }
        /* PC VR 0.13.1: A is a toggle as well as a hold. A quick tap starts
           the move preview and leaves it running - aim, set the height,
           draw a path - and a second tap sends it. Held past a moment, it
           works as before: let go to send. B cancels either way. */
        else if (!context[hand] && vr.prevContext[hand]
                 && vr.contextGestureHand == (sdword)hand
                 && vr.contextGestureMode == VR_CONTEXT_MOVE
                 && vr.moveToggleStage == 1
                 && time - vr.movePressTime < vrTestScaled(VR_MOVE_TAP_NS))
        {
            vr.moveToggleStage = 2;                         //wait for the second tap
            vrHapticPulse(hand, 0.14f, 12000000);
            SDL_Log("VR: hand %u move preview latched (tap A again to send)",
                    (unsigned)hand);
        }
        else if (!context[hand] && vr.prevContext[hand]
                 && vr.contextGestureHand == (sdword)hand)
        {
            bool32 issued = FALSE;

            if (vr.contextGestureMode == VR_CONTEXT_PANEL)
            {
                vrPushMouseButton(SDL_BUTTON_RIGHT, FALSE);
            }
            else if (vr.contextGestureMode == VR_CONTEXT_ORDER)
            {
                if (vrWorldTargetSweepCount() > 0)
                {
                    sdword targets = vrWorldTargetSweepCount();

                    issued = vrWorldTargetSweepCommit();
                    SDL_Log("VR: hand %u multi-attack commit issued=%d targets=%d",
                            (unsigned)hand, (int)issued, (int)targets);
                }
                else
                {
                    vrWorldTargetSweepCancel();
                    issued = vrWorldContextOrder((sdword)hand);
                    SDL_Log("VR: hand %u smart-order commit issued=%d",
                            (unsigned)hand, (int)issued);
                }
                if (vr.selectGestureMode == VR_SELECT_TARGETS)
                {
                    vr.selectGestureHand = -1;
                    vr.selectGestureMode = VR_GESTURE_NONE;
                }
            }
            else if (vr.contextGestureMode == VR_CONTEXT_MOVE)
            {
                /* A drawn path replaces the single destination: finish an
                   in-progress stroke, then fly whatever curve was laid down. */
                if (vrWorldPathDrawing())
                {
                    vrWorldPathFinishStroke();
                }
                /* Pending, not merely present: a path that is already being
                   flown still has all its points, and asking for those would
                   re-commit the curve in the air instead of issuing the move
                   the player just aimed. */
                if (vrWorldMoveSnapped() && !vrWorldPathPending())
                {
                    /* released on an object: its own order - go to it,
                       dock, harvest, salvage or attack, as Homeworld would */
                    vrWorldMoveCancel();
                    issued = vrWorldContextOrder((sdword)hand);
                    SDL_Log("VR: hand %u move released on an object (intent %d): order issued=%d",
                            (unsigned)hand, (int)vrWorldContextIntent((sdword)hand),
                            (int)issued);
                }
                else if (vrWorldPathPending())
                {
                    vrWorldMoveCancel();
                    issued = vrWorldPathCommit();
                    SDL_Log("VR: hand %u path commit issued=%d points=%d",
                            (unsigned)hand, (int)issued,
                            (int)vrWorldPathPointCount());
                }
                else
                {
                    issued = vrWorldMoveCommit();
                    SDL_Log("VR: hand %u move commit issued=%d depth=%.0f",
                            (unsigned)hand, (int)issued, vrWorldCursorDist());
                }
                if (vr.selectGestureMode == VR_SELECT_PATH)
                {
                    vr.selectGestureHand = -1;
                    vr.selectGestureMode = VR_GESTURE_NONE;
                }
            }
            if (issued)
            {
                vrHapticPulse(hand, 0.52f, 45000000);
            }
            vr.contextGestureHand = -1;
            vr.contextGestureMode = VR_GESTURE_NONE;
            vr.moveDepthInput = 0.0f;
            vr.moveDepthHeld = 0.0f;
            vr.moveToggleStage = 0;
        }
        vr.prevContext[hand] = context[hand];
    }

    if (vr.contextGestureMode != VR_CONTEXT_MOVE)
    {
        vr.moveToggleStage = 0;                             //cancelled or done
    }
    if (vr.contextGestureMode == VR_CONTEXT_MOVE
        && vr.contextGestureHand >= 0 && vrWorldMoveActive())
    {
        real32 rx, ry;

        /* Raw deflection, deadzoned. vrworld scales the cursor's distance by
           it, so no accumulator is needed here and the depth cannot drift. */
        vrActionStick(VR_HAND_RIGHT, &rx, &ry);
        vr.moveDepthInput = 0.0f;
        if (fabsf(ry) > VR_MOVE_DEPTH_DEADZONE)
        {
            vr.moveDepthInput = (fabsf(ry) - VR_MOVE_DEPTH_DEADZONE)
                              / (1.0f - VR_MOVE_DEPTH_DEADZONE);
            if (ry < 0.0f)
            {
                vr.moveDepthInput = -vr.moveDepthInput;
            }
        }
        /* Time-based so depth speed does not follow the frame rate, and
           accelerating while held: the useful depth range spans two orders of
           magnitude, so a single rate is either too coarse to aim with or too
           slow to cross it. */
        if (vr.moveDepthInput != 0.0f)
        {
            vr.moveDepthHeld += deltaSeconds;
        }
        else
        {
            vr.moveDepthHeld = 0.0f;
        }
        {
            real32 ramp = 1.0f + vr.moveDepthHeld * VR_MOVE_DEPTH_ACCEL;

            if (ramp > VR_MOVE_DEPTH_ACCEL_MAX)
            {
                ramp = VR_MOVE_DEPTH_ACCEL_MAX;
            }
            vrWorldMoveUpdate(vr.contextGestureHand, vr.moveDepthInput
                              * VR_MOVE_DEPTH_RATE * ramp * deltaSeconds);
        }
        /* after the destination has been recomputed for this frame, so the
           stroke records the depth the stick is currently dialling in */
        vrWorldPathSample(vr.contextGestureHand);
    }

    /* B/Y cancels an order preview first, then closes any open manager - that
       path is unconditional, so a manager is always escapable no matter what
       its panel is doing. What is left over differs by hand: Y on the
       commander's hand toggles the wrist panel, and B on the pointing hand is
       the attack button, held to aim and released to fire.

       B only means attack while the game world is live. In the front end and
       the briefings it is still Escape, which is the one thing a back button
       must do in a menu. In game, Escape is the d-pad's game-menu button. */
    for (orderIndex = 0; orderIndex < VR_HAND_COUNT; orderIndex++)
    {
        hand = handOrder[orderIndex];
        if (back[hand] && !vr.prevBack[hand])
        {
            SDL_Log("VR: hand %u B/Y press grips=%d/%d move=%d manager=%s state=%d",
                    (unsigned)hand, (int)grip[VR_HAND_LEFT],
                    (int)grip[VR_HAND_RIGHT], (int)vrWorldMoveActive(),
                    vrWorldManagerName(), (int)vr.managerState);
            /* PC VR 0.21: B (or Y) skips a cutscene or movie, as Escape does */
            if (vrCinemaActive())
            {
                vr.backKey[hand] = SDLK_ESCAPE;
                SDL_Log("VR: hand %u skips the cutscene", (unsigned)hand);
                vrPushKey(SDLK_ESCAPE, SDL_SCANCODE_ESCAPE, TRUE);
                vrHapticPulse(hand, 0.20f, 16000000);
            }
            /* An order still being placed is cancelled by either back
               button. (A path already being flown is stopped with Halt on
               the tablet's Orders tab; Y is the game menu.) */
            else if (vrWorldMoveActive() || vrWorldPathDrawing()
                || vrWorldTargetSweepCount() > 0 || vr.boxHand >= 0)
            {
                if (vr.boxHand >= 0)
                {
                    if (vr.selectGestureMode == VR_SELECT_SWEEP)
                    {
                        vr.selectGestureHand = -1;
                        vr.selectGestureMode = VR_GESTURE_NONE;
                    }
                    vrBoxEnd();
                }
                vrWorldMoveCancel();
                vrWorldPathCancel();
                vrWorldTargetSweepCancel();
                if (vr.contextGestureMode == VR_CONTEXT_MOVE)
                {
                    vr.contextGestureHand = -1;
                    vr.contextGestureMode = VR_GESTURE_NONE;
                    vr.moveDepthInput = 0.0f;
                }
                if (vr.selectGestureMode == VR_SELECT_PATH
                    || vr.selectGestureMode == VR_SELECT_TARGETS)
                {
                    vr.selectGestureHand = -1;
                    vr.selectGestureMode = VR_GESTURE_NONE;
                }
                vr.attackGestureHand = -1;
                vrHapticPulse(hand, 0.30f, 30000000);
                SDL_Log("VR: order preview cancelled");
            }
            else if (vrWorldManagerActive())
            {
                bool32 closed = vrWorldCloseManagers();

                SDL_Log("VR: manager close requested, remaining=%s closed=%d",
                        vrWorldManagerName(), (int)closed);
                if (!closed)
                {                                           //trader GUI: Escape is its exit
                    vr.backKey[hand] = SDLK_ESCAPE;
                    vrPushKey(SDLK_ESCAPE, SDL_SCANCODE_ESCAPE, TRUE);
                }
                else
                {
                    /* hand the quad straight back to the wrist so the panel
                       does not linger a frame at manager size and distance */
                    vrUpdateScreenPose(time);
                }
                vrHapticPulse(hand, 0.38f, 35000000);
            }
            else if (vr.worldInteractive && hand == VR_HAND_RIGHT
                     && feStack[feStackIndex].screen == NULL)
            {
                /* PC VR 0.11: on controllers without the Frame's right X,
                   B with nothing to cancel is the attack button: tap it on
                   an enemy, or hold it for the attack box */
                if (!vrActionBoundAny(vr.attackAction)
                    && !managerActive && vr.attackGestureHand < 0
                    && vr.selectGestureHand < 0 && vr.contextGestureHand < 0)
                {
                    vr.attackViaBack = TRUE;
                    vr.attackGestureHand = VR_HAND_RIGHT;
                    vrBoxBegin(VR_HAND_RIGHT, TRUE, time, pos[VR_HAND_RIGHT],
                               dir[VR_HAND_RIGHT], tracked[VR_HAND_RIGHT]);
                    SDL_Log("VR: B starts an attack (no right X here)");
                }
                vrHapticPulse(hand, 0.08f, 10000000);
            }
            else
            {
                vr.backKey[hand] = SDLK_ESCAPE;
                SDL_Log("VR: hand %u dispatching Escape", (unsigned)hand);
                vrPushKey(SDLK_ESCAPE, SDL_SCANCODE_ESCAPE, TRUE);
            }
        }
        else if (!back[hand] && vr.prevBack[hand])
        {
            if (vr.backKey[hand] != 0)
            {
                vrPushKey(vr.backKey[hand], SDL_SCANCODE_ESCAPE, FALSE);
                vr.backKey[hand] = 0;
            }
        }
        vr.prevBack[hand] = back[hand];
    }

    /* PC VR 0.11 attack button (Frame right X; B elsewhere): a tap on an
       enemy attacks it, held a quarter second it opens the red attack box and
       letting go attacks everything inside it. */
    if (vr.worldInteractive)
    {
        /* PC VR 0.34: the button may be on either hand (left Y on Touch);
           the box always follows the right laser */
        bool32 attackDown = vrActionPressedAny(vr.attackAction, NULL);
        bool32 held = attackDown || (vr.attackViaBack && back[VR_HAND_RIGHT]);

        if (attackDown && !vr.prevAttack && vr.attackGestureHand < 0
            && vr.selectGestureHand != VR_HAND_RIGHT
            && vr.contextGestureHand != VR_HAND_RIGHT
            && !managerActive && !keysOpen)
        {
            vr.attackViaBack = FALSE;
            vr.attackGestureHand = VR_HAND_RIGHT;
            vrBoxBegin(VR_HAND_RIGHT, TRUE, time, pos[VR_HAND_RIGHT],
                       dir[VR_HAND_RIGHT], tracked[VR_HAND_RIGHT]);
            vrHapticPulse(VR_HAND_RIGHT, 0.15f, 12000000);
        }
        vr.prevAttack = attackDown;
        if (vr.attackGestureHand >= 0)
        {
            if (vr.boxHand != vr.attackGestureHand)
            {
                vrWorldAttackPreview(-1);
                vr.attackGestureHand = -1;                  //cancelled with B
                vr.attackViaBack = FALSE;
            }
            else if (held)
            {
                vrBoxTick(time, pos[VR_HAND_RIGHT], dir[VR_HAND_RIGHT],
                          tracked[VR_HAND_RIGHT]);
                vrWorldAttackPreview(vr.boxLive ? -1 : VR_HAND_RIGHT);
            }
            else
            {
                bool32 issued;
                sdword count = vr.boxCount;
                bool32 boxed = vr.boxLive;

                if (boxed)
                {
                    vr.boxLive = FALSE;
                    issued = vrWorldBoxCommit(VR_HAND_RIGHT, FALSE);
                }
                else
                {
                    issued = vrWorldAttackOrder(VR_HAND_RIGHT);
                }
                vrBoxEnd();
                vrWorldAttackPreview(-1);
                vr.attackGestureHand = -1;
                vr.attackViaBack = FALSE;
                vrHapticPulse(VR_HAND_RIGHT, issued ? 0.52f : 0.10f,
                              issued ? 45000000 : 16000000);
                SDL_Log("VR: attack %s issued=%d targets=%d",
                        boxed ? "box" : "tap", (int)issued, (int)count);
            }
        }
        /* PC VR 0.20 right shoulder: guard. Held, a shield rides the laser;
           released without moving on one of your ships, the selection guards
           it; dragged, a violet guard box - the selection guards every one of
           your ships inside it. */
        {
            bool32 guardDown = vrGuardPressed(grip);

            /* PC VR 0.35: the tablet's Guard button arms the right trigger:
               wait for the tap on the tablet to be let go, then the next
               pull guards. B, a second tap or 15 s unused disarms it. */
            if (vr.guardPick == 1 && !select[VR_HAND_RIGHT])
            {
                vr.guardPick = 2;
            }
            if (vr.guardPick && !vr.guardActive
                && ((sdword)(SDL_GetTicks() - vr.guardPickUntilMs) > 0
                    || back[VR_HAND_LEFT] || back[VR_HAND_RIGHT]
                    || !vr.worldInteractive))
            {
                vr.guardPick = 0;
                vrWorldSetGuardTool(FALSE);
            }
            if (vr.guardPick == 2 && select[VR_HAND_RIGHT]
                && (vr.guardActive || !listOwnsRight))
            {
                guardDown = TRUE;
            }

            if (guardDown && !vr.prevGuard && !managerActive && !keysOpen
                && vr.boxHand < 0 && vr.attackGestureHand < 0
                && vr.selectGestureHand != VR_HAND_RIGHT
                && vr.contextGestureHand != VR_HAND_RIGHT)
            {
                vrBoxBegin(VR_HAND_RIGHT, FALSE, time, pos[VR_HAND_RIGHT],
                           dir[VR_HAND_RIGHT], tracked[VR_HAND_RIGHT]);
                vr.boxGuard = TRUE;
                vr.guardActive = TRUE;
                vrWorldSetGuardTool(TRUE);
                vrHapticPulse(VR_HAND_RIGHT, 0.15f, 12000000);
            }
            else if (vr.guardActive && vr.boxHand != VR_HAND_RIGHT)
            {
                vr.guardActive = FALSE;                     //cancelled with B
                vr.guardPick = 0;
                vrWorldSetGuardTool(FALSE);
            }
            else if (vr.guardActive && guardDown)
            {
                vrBoxTick(time, pos[VR_HAND_RIGHT], dir[VR_HAND_RIGHT],
                          tracked[VR_HAND_RIGHT]);
            }
            else if (vr.guardActive && !guardDown)
            {
                bool32 boxed = vr.boxLive, done;

                if (boxed)
                {
                    done = vrWorldGuardBox(vr.boxEye, (real32 const (*)[3])vr.boxAxes,
                                           vr.boxRect);
                    vr.boxLive = FALSE;
                }
                else
                {
                    done = vrWorldGuardPointed(VR_HAND_RIGHT);
                }
                vrBoxEnd();
                vr.boxGuard = FALSE;
                vr.guardActive = FALSE;
                vr.guardPick = 0;
                vrWorldSetGuardTool(FALSE);
                vrHapticPulse(VR_HAND_RIGHT, done ? 0.46f : 0.10f,
                              done ? 38000000 : 14000000);
                SDL_Log("VR: guard %s issued=%d", boxed ? "box" : "tap", (int)done);
            }
            vr.prevGuard = guardDown;
        }
        /* PC VR 0.18 left trigger: tap follows what the left laser is on;
           press and drag draws a yellow box, and letting go focuses the view
           on everything inside it - any side, rocks included */
        {
            bool32 leftDown = select[VR_HAND_LEFT];

            if (leftDown && !vr.leftFollowPrev && !managerActive && !keysOpen
                && vr.boxHand < 0)
            {
                vrBoxBegin(VR_HAND_LEFT, FALSE, time, pos[VR_HAND_LEFT],
                           dir[VR_HAND_LEFT], tracked[VR_HAND_LEFT]);
                vr.boxFocus = TRUE;
                vr.leftFocusActive = TRUE;
            }
            else if (vr.leftFocusActive && vr.boxHand != VR_HAND_LEFT)
            {
                vr.leftFocusActive = FALSE;                 //cancelled elsewhere
            }
            else if (vr.leftFocusActive && leftDown)
            {
                vrBoxTick(time, pos[VR_HAND_LEFT], dir[VR_HAND_LEFT],
                          tracked[VR_HAND_LEFT]);
            }
            else if (vr.leftFocusActive && !leftDown)
            {
                bool32 done;

                if (vr.boxLive)
                {
                    done = vrWorldFocusBox(vr.boxEye, (real32 const (*)[3])vr.boxAxes,
                                           vr.boxRect);
                    vr.boxLive = FALSE;
                }
                else
                {
                    done = vrWorldFollowPointed(VR_HAND_LEFT);
                }
                vrBoxEnd();
                vr.boxFocus = FALSE;
                vr.leftFocusActive = FALSE;
                vrHapticPulse(VR_HAND_LEFT, done ? 0.34f : 0.10f,
                              done ? 26000000 : 14000000);
            }
            vr.leftFollowPrev = leftDown;
        }
        if (vr.selectGestureMode == VR_SELECT_SWEEP && vr.selectGestureHand >= 0
            && vr.boxHand == vr.selectGestureHand)
        {
            uword h = (uword)vr.selectGestureHand;

            vrBoxTick(time, pos[h], dir[h], tracked[h]);
        }
    }

    /* Ray color communicates what the next trigger/A-X action will do. */
    if (vr.worldInteractive)
    {
        for (hand = 0; hand < VR_HAND_COUNT; hand++)
        {
            vrworldintent intent = VRW_INTENT_IDLE;

            if (panelOwns[hand]
                || (vr.selectGestureHand == (sdword)hand
                    && vr.selectGestureMode == VR_SELECT_PANEL)
                || (vr.contextGestureHand == (sdword)hand
                    && vr.contextGestureMode == VR_CONTEXT_PANEL))
            {
                intent = VRW_INTENT_PANEL;
            }
            else if (managerActive)
            {
                intent = VRW_INTENT_INVALID;
            }
            /* Once a button has declared attack, the ray says only whether
               the thing under it can be shot - it must not fall through to
               the select colour just because the trigger is also down. */
            else if (vr.attackGestureHand == (sdword)hand
                     || (vr.selectGestureHand == (sdword)hand
                         && vr.selectGestureMode == VR_SELECT_TARGETS))
            {
                intent = vrWorldHandAttackable((sdword)hand)
                       ? VRW_INTENT_ATTACK : VRW_INTENT_INVALID;
            }
            else if (vr.selectGestureHand == (sdword)hand)
            {
                intent = vr.selectAdditive ? VRW_INTENT_ADD_SELECT : VRW_INTENT_SELECT;
            }
            else if (vr.contextGestureHand == (sdword)hand)
            {
                if (vr.contextGestureMode == VR_CONTEXT_MOVE)
                {
                    intent = VRW_INTENT_MOVE;
                }
                else
                {
                    intent = vrWorldContextIntent((sdword)hand);
                }
            }
            else if (vrWorldHandHasSelectable((sdword)hand))
            {
                intent = grip[VR_HAND_RIGHT]
                       ? VRW_INTENT_ADD_SELECT : VRW_INTENT_SELECT;
            }
            else if (vrWorldHandHasTarget((sdword)hand))
            {
                intent = vrWorldContextIntent((sdword)hand);
            }
            vrWorldSetIntent((sdword)hand, intent);
        }
    }

    /* left X held: Shift, for adding to the selection. Never leak a
       modifier into a modal manager panel. */
    {
        bool32 gripLeft = !managerActive && vr.worldInteractive
                        && grip[VR_HAND_RIGHT];     /* PC VR 0.16: right grip */

        if (gripLeft != vr.prevGripLeft)
        {
            vrPushKey(SDLK_LSHIFT, SDL_SCANCODE_LSHIFT, gripLeft);
            vr.prevGripLeft = gripLeft;
        }
    }

    /* In-game stick clicks focus the selection / toggle Sensors. Suppress
       both while a manager owns interaction. */
    {
        uword hand;

        for (hand = 0; hand < VR_HAND_COUNT; hand++)
        {
            bool32 pressed = vrActionPressedHand(vr.stickClickAction, hand);

            /* Left stick click (PC VR 0.9): a tap pauses or resumes; held
               for half a second it focuses on the selection and brings the
               battle back in front of the player, as a click used to. */
            if (hand == VR_HAND_LEFT && vr.worldInteractive)
            {
                if (pressed && !vr.prevStickClick[hand] && vr.pauseOnDpad)
                {
                    /* pause has its own button: a click focuses at once */
                    vrWorldCameraFocusSelection();
                    vrViewPlace(time, vr.viewMode, FALSE);
                    vrHapticPulse(hand, 0.34f, 30000000);
                    vr.leftClickHeld = FALSE;
                }
                else if (pressed && !vr.prevStickClick[hand])
                {
                    vr.leftClickAt = time;
                    vr.leftClickHeld = TRUE;
                    vr.leftClickFired = FALSE;
                }
                else if (pressed && vr.leftClickHeld && !vr.leftClickFired
                         && time - vr.leftClickAt >= vrTestScaled(500000000LL))
                {
                    vr.leftClickFired = TRUE;
                    vrWorldCameraFocusSelection();
                    vrViewPlace(time, vr.viewMode, FALSE);
                    vrHapticPulse(hand, 0.34f, 30000000);
                    SDL_Log("VR: focus and bring the battle back (left stick held)");
                }
                else if (!pressed && vr.prevStickClick[hand] && vr.leftClickHeld)
                {
                    if (!vr.leftClickFired)
                    {
                        bool32 ok = vrTogglePause();

                        vrHapticPulse(hand, ok ? 0.30f : 0.10f, ok ? 26000000 : 14000000);
                    }
                    vr.leftClickHeld = FALSE;
                }
                vr.prevStickClick[hand] = pressed;
                continue;
            }

            /* Right stick click (PC VR 0.10): jump - the view flies to
               whatever the right beam is on, as clicking does in Homeworld;
               from the sensor view it also comes back down to the normal
               view there. With the engine's own sensors manager up (mission
               briefings), it closes that instead, as it always has. */
            if (hand == VR_HAND_RIGHT && vr.worldInteractive
                && pressed != vr.prevStickClick[hand])
            {
                vr.prevStickClick[hand] = pressed;
                if (pressed)
                {
                    if (vrWorldSensorsActive())
                    {
                        vrWorldToggleSensors();
                        vrHapticPulse(hand, 0.34f, 30000000);
                    }
                    else
                    {
                        /* PC VR 0.15: follows the selection only - never
                           whatever the laser happens to be near. Nothing
                           selected, nothing happens. */
                        bool32 followed = vrWorldFollowSelection();

                        vr.zoomLatched = TRUE;
                        vrHapticPulse(hand, followed ? 0.34f : 0.10f,
                                      followed ? 30000000 : 12000000);
                        SDL_Log("VR: right stick click - follow selection %s",
                                followed ? "on" : "(nothing selected)");
                    }
                }
                continue;
            }

            if (managerActive)
            {
                if (vr.stickClickKey[hand] != 0)
                {
                    vrPushKey(vr.stickClickKey[hand],
                              (vr.stickClickKey[hand] == SDLK_r) ? SDL_SCANCODE_R :
                              (vr.stickClickKey[hand] == SDLK_m) ? SDL_SCANCODE_M :
                                                                  SDL_SCANCODE_SPACE,
                              FALSE);
                    vr.stickClickKey[hand] = 0;
                }
                vr.prevStickClick[hand] = pressed;
                continue;
            }
            if (pressed == vr.prevStickClick[hand])
            {
                continue;
            }
            if (pressed)
            {
                if (hand == VR_HAND_LEFT)
                {
                    if (vr.worldInteractive)
                    {
                        /* F equivalent: focus the camera on the selection,
                           and bring the hologram back home */
                        /* One intent, "bring me back to my fleet": focus the
                           game camera on the selection and put the hologram
                           back in front of the player. Zeroing worldOffset
                           was the old behaviour and did the opposite of
                           useful - it snapped back to the anchor captured on
                           the main menu. */
                        vrWorldCameraFocusSelection();
                        vrViewPlace(time, vr.viewMode, FALSE);
                        vr.prevStickClick[hand] = pressed;
                        vr.stickClickKey[hand] = 0;
                        continue;
                    }
                    vr.stickClickKey[hand] = SDLK_m;
                }
                else
                {
                    vr.stickClickKey[hand] = SDLK_SPACE;
                }
                vrPushKey(vr.stickClickKey[hand],
                          (vr.stickClickKey[hand] == SDLK_r) ? SDL_SCANCODE_R :
                          (vr.stickClickKey[hand] == SDLK_m) ? SDL_SCANCODE_M : SDL_SCANCODE_SPACE,
                          TRUE);
            }
            else if (vr.stickClickKey[hand] != 0)
            {
                vrPushKey(vr.stickClickKey[hand],
                          (vr.stickClickKey[hand] == SDLK_r) ? SDL_SCANCODE_R :
                          (vr.stickClickKey[hand] == SDLK_m) ? SDL_SCANCODE_M : SDL_SCANCODE_SPACE,
                          FALSE);
            }
            vr.prevStickClick[hand] = pressed;
        }
    }
}

/* OpenXR can stop delivering action updates while the app is unfocused.
   Release every synthesized hold and cancel previews at that boundary so
   returning from the system UI cannot leave a mouse button or key stuck. */
static void vrReleaseInputCapture(void)
{
    uword hand;

    if (vr.selectGestureMode == VR_SELECT_PANEL)
    {
        vrPushMouseButton(SDL_BUTTON_LEFT, FALSE);
    }
    else if (vr.selectGestureMode == VR_SELECT_SWEEP)
    {
        vrWorldSweepCancel();
        vrBoxEnd();
    }
    else if (vr.selectGestureMode == VR_SELECT_PATH)
    {
        /* an unfinished stroke is meaningless; a committed path keeps flying */
        if (vrWorldPathDrawing())
        {
            vrWorldPathCancel();
        }
    }
    else if (vr.selectGestureMode == VR_SELECT_TARGETS)
    {
        vrWorldTargetSweepCancel();
    }
    /* the brush stops with the trigger, so a held attack preview can be
       carrying a target list the branch above never saw */
    if (vr.attackGestureHand >= 0)
    {
        vrWorldTargetSweepCancel();
    }
    vrBoxEnd();
    vrWorldAttackPreview(-1);
    if (vr.contextGestureMode == VR_CONTEXT_PANEL)
    {
        vrPushMouseButton(SDL_BUTTON_RIGHT, FALSE);
    }
    if (vrWorldMoveActive())
    {
        vrWorldMoveCancel();
    }
    if (vr.stickRotating)
    {
        vrPushMouseButton(SDL_BUTTON_RIGHT, FALSE);
    }
    if (vr.prevGripLeft)
    {
        vrPushKey(SDLK_LSHIFT, SDL_SCANCODE_LSHIFT, FALSE);
    }
    for (hand = 0; hand < VR_HAND_COUNT; hand++)
    {
        if (vr.backKey[hand] != 0)
        {
            vrPushKey(vr.backKey[hand], SDL_SCANCODE_ESCAPE, FALSE);
        }
        if (vr.stickClickKey[hand] != 0)
        {
            vrPushKey(vr.stickClickKey[hand],
                      vr.stickClickKey[hand] == SDLK_r ? SDL_SCANCODE_R :
                      vr.stickClickKey[hand] == SDLK_m ? SDL_SCANCODE_M :
                                                        SDL_SCANCODE_SPACE,
                      FALSE);
        }
    }

    memset(vr.prevSelect, 0, sizeof(vr.prevSelect));
    memset(vr.prevContext, 0, sizeof(vr.prevContext));
    memset(vr.prevBack, 0, sizeof(vr.prevBack));
    memset(vr.prevStickClick, 0, sizeof(vr.prevStickClick));
    memset(vr.backKey, 0, sizeof(vr.backKey));
    memset(vr.stickClickKey, 0, sizeof(vr.stickClickKey));
    vr.prevGripLeft = FALSE;
    vr.selectGestureHand = -1;
    vr.selectGestureMode = VR_GESTURE_NONE;
    vr.contextGestureHand = -1;
    vr.contextGestureMode = VR_GESTURE_NONE;
    vr.attackGestureHand = -1;
    vr.attackViaBack = FALSE;
    vrBoxEnd();
    vr.stickRotating = FALSE;
    vr.pointerValid = FALSE;
    vr.pointerHand = -1;
    vr.moveDepthInput = 0.0f;
    vr.moveDepthHeld = 0.0f;
    vr.lastInputTime = 0;
}

/*-----------------------------------------------------------------------------
    Stereo world rendering: the game's world is drawn once per eye with the
    headset's tracked pose layered on top of the game camera, and submitted
    as an OpenXR projection layer behind the UI quad.
----------------------------------------------------------------------------*/

/* q as a 3x3 rotation, R[row][col] flattened row-major */
static void vrQuatToMat3(XrQuaternionf q, real32 R[9])
{
    R[0] = 1.0f - 2.0f * (q.y * q.y + q.z * q.z);
    R[1] = 2.0f * (q.x * q.y - q.z * q.w);
    R[2] = 2.0f * (q.x * q.z + q.y * q.w);
    R[3] = 2.0f * (q.x * q.y + q.z * q.w);
    R[4] = 1.0f - 2.0f * (q.x * q.x + q.z * q.z);
    R[5] = 2.0f * (q.y * q.z - q.x * q.w);
    R[6] = 2.0f * (q.x * q.z - q.y * q.w);
    R[7] = 2.0f * (q.y * q.z + q.x * q.w);
    R[8] = 1.0f - 2.0f * (q.x * q.x + q.y * q.y);
}

/* Column-major model matrix of a pose, translation scaled into game units */
static void vrPoseToModelMatrix(XrPosef pose, real32 scale, real32 out[16])
{
    real32 R[9];
    sdword r, c;

    vrQuatToMat3(pose.orientation, R);
    for (c = 0; c < 3; c++)
    {
        for (r = 0; r < 3; r++)
        {
            out[c * 4 + r] = R[r * 3 + c];
        }
        out[c * 4 + 3] = 0.0f;
    }
    out[12] = pose.position.x * scale;
    out[13] = pose.position.y * scale;
    out[14] = pose.position.z * scale;
    out[15] = 1.0f;
}

/* Column-major inverse (view) matrix of a rigid pose */
static void vrPoseToViewMatrix(XrPosef pose, real32 scale, real32 out[16])
{
    real32 R[9], t[3];
    sdword r, c;

    vrQuatToMat3(pose.orientation, R);
    t[0] = pose.position.x * scale;
    t[1] = pose.position.y * scale;
    t[2] = pose.position.z * scale;
    for (c = 0; c < 3; c++)
    {
        for (r = 0; r < 3; r++)
        {
            out[c * 4 + r] = R[c * 3 + r];                  /* R transposed */
        }
        out[c * 4 + 3] = 0.0f;
    }
    for (r = 0; r < 3; r++)
    {
        out[12 + r] = -(R[0 * 3 + r] * t[0] + R[1 * 3 + r] * t[1] + R[2 * 3 + r] * t[2]);
    }
    out[15] = 1.0f;
}

/* C = A * B, all column-major */
static void vrMatMul(real32 const A[16], real32 const B[16], real32 C[16])
{
    sdword r, c, k;

    for (c = 0; c < 4; c++)
    {
        for (r = 0; r < 4; r++)
        {
            real32 sum = 0.0f;
            for (k = 0; k < 4; k++)
            {
                sum += A[k * 4 + r] * B[c * 4 + k];
            }
            C[c * 4 + r] = sum;
        }
    }
}

bool32 vrEyeProjection(real32 zNear, real32 zFar)
{
    real32 m[16];
    real32 l, r, b, t;

    if (!vr.eyeActive)
    {
        return FALSE;
    }

    l = zNear * tanf(vr.eyeFov.angleLeft);
    r = zNear * tanf(vr.eyeFov.angleRight);
    b = zNear * tanf(vr.eyeFov.angleDown);
    t = zNear * tanf(vr.eyeFov.angleUp);

    memset(m, 0, sizeof(m));
    m[0] = 2.0f * zNear / (r - l);
    m[5] = 2.0f * zNear / (t - b);
    m[8] = (r + l) / (r - l);
    m[9] = (t + b) / (t - b);
    m[10] = -(zFar + zNear) / (zFar - zNear);
    m[11] = -1.0f;
    m[14] = -2.0f * zFar * zNear / (zFar - zNear);
    glMultMatrixf(m);
    return TRUE;
}

/* Pixel density of the eye pass in progress, at the centre of the view, or 0
   outside one. For sizing things the engine sizes in pixels (star points)
   so they cover the same angle whatever the headset's resolution. */
real32 vrEyePixelsPerDegree(void)
{
    real32 span;

    if (!vr.eyeActive || vr.eyeWidth <= 0)
    {
        return 0.0f;
    }
    span = tanf(vr.eyeFov.angleRight) - tanf(vr.eyeFov.angleLeft);
    if (!(span > 0.0f))
    {
        return 0.0f;
    }
    return ((real32)vr.eyeWidth / span) * (3.14159265f / 180.0f);
}

/* PC VR 0.25: how much wider than the engine's pixel widths lines should be
   in the eye pass in progress, or 0 outside one. The engine's line widths
   (weapon tracers, bullets) are in pixels picked for a ~10 pixels-per-degree
   monitor; a headset eye has about twice that, so a 1-pixel tracer becomes
   a hair-thin line that shimmers. */
/* PC VR 0.26: the hull lighting wanted in the eye pass in progress - 0
   classic (or not in an eye pass), 1 smooth, 2 smooth with shadows,
   3 (PC VR 0.28) cel shaded: banded light, shadows, rim light, ink lines */
/* PC VR 0.30: battle damage decals shown (tablet Display -> Battle damage) */
bool32 vrBattleDamageShown(void)
{
    return vrSettings[VR_SET_DAMAGE] == 0;
}

/* PC VR 0.32.1: tablet Display -> Effects: Reduced halves how often effects
   may repeat and how many particles each one throws */
bool32 vrEffectsReduced(void)
{
    return vrSettings[VR_SET_EFFECTS] == 1;
}

sdword vrEyeLightingMode(void)
{
    /* test aid: HW_TEST_FLATLIT=<0-3> applies a lighting mode to the flat
       (monitor) picture when no headset is running, for screenshots */
    static int flat = -2;

    if (flat == -2)
    {
        char const* v = getenv("HW_TEST_FLATLIT");

        flat = v != NULL ? atoi(v) : -1;
    }
    if (smSensorsActive)
    {
        return 0;
    }
    if (!vr.eyeActive)
    {
        /* PC VR 0.30.1: playing on the monitor (no headset) uses the Hull
           lighting setting too - battle damage decals need it */
        if (!vrActive())
        {
            return flat >= 0 ? flat : vrSettings[VR_SET_LIGHTING];
        }
        return 0;
    }
    return vrSettings[VR_SET_LIGHTING];
}

/* PC VR 0.28: ink outline width in pixels - wider in the headset, whose
   pixels are about 1.7x denser per degree than a monitor's */
/* PC VR 0.33.2: the battle's size in the room (the focus-to-camera
   distance, in metres, that the game camera's distance maps onto) */
real32 vrViewSizeMetres(void)
{
    return vr.viewDist > 0.0f ? vr.viewDist : VR_TABLE_DIST;
}

real32 vrCelOutlineWidth(void)
{
    return vr.eyeActive ? 4.0f : 2.5f;
}

/* PC VR 0.25: called by the renderer once the backdrop is drawn, so bloom
   can tell the battle from the sky */
void vrEyeBackgroundDone(void)
{
#ifndef HW_VR_GL4ES
    if (vr.eyeActive && vr.eyeDirect && vrSettings[VR_SET_BLOOM] > 0 && !smSensorsActive
        && vr.debugEye >= 0 && vr.debugEye < VR_EYE_COUNT)
    {
        sdword eye = vr.debugEye;

        vrBloomCaptureBackground(vr.eyeSamples > 1 ? vr.eyeMsaaFbo[eye] : vr.eyeFbo[eye],
                                 vr.eyeWidth, vr.eyeHeight, (unsigned int)vr.colorFormat);
    }
#endif
}

real32 vrEyeLineScale(void)
{
    real32 scale = vrEyePixelsPerDegree() / 10.0f;

    if (!(scale > 0.0f))
    {
        return 0.0f;
    }
    return scale < 1.0f ? 1.0f : (scale > 3.0f ? 3.0f : scale);
}

void vrEyeApplyView(void)
{
    if (vr.eyeActive && !vr.eyeViewSuspended)
    {
        glMultMatrixf(vr.eyeViewMatrix);
    }
}

/* Take the head back out of the next rgluLookAt. Every rgluLookAt in an eye
   pass multiplies the eye view in through vrEyeApplyView, which is how the
   head reaches the world at all - but it means anything wanting the game
   camera ON ITS OWN, such as the capture that places the hands, gets the head
   folded in and then cancels it against the render. That leaves the hands
   welded to the face. Wrap such a rebuild in these. */
bool32 vrEyeViewSuspend(void)
{
    bool32 was = vr.eyeViewSuspended;

    vr.eyeViewSuspended = TRUE;
    return was;
}

void vrEyeViewResume(bool32 previous)
{
    vr.eyeViewSuspended = previous;
}

bool32 vrEyePassActive(void)
{
    return vr.eyeActive;
}

static sdword vrDebugPassIndex(void)
{
    return vr.eyeActive ? vr.debugEye + 1 : 0;
}

static char const* vrDebugPassName(sdword pass)
{
    static char const* names[3] = {"mono", "left", "right"};

    return (pass >= 0 && pass < 3) ? names[pass] : "unknown";
}

static real32 vrDebugRotationDeterminant(real32 const m[16])
{
    return m[0] * (m[5] * m[10] - m[9] * m[6])
         - m[4] * (m[1] * m[10] - m[9] * m[2])
         + m[8] * (m[1] * m[6] - m[5] * m[2]);
}

void vrDebugRenderPass(real32 const view[16], real32 const projection[16],
                       real32 const eye[3], real32 const lookat[3])
{
    sdword pass = vrDebugPassIndex();
    GLint matrixMode = 0, modelDepth = 0, projectionDepth = 0;

    if (!vr.active || vr.frameCount % VR_DEBUG_INTERVAL != 1
        || vr.debugPassFrame[pass] == vr.frameCount)
    {
        return;
    }
    vr.debugPassFrame[pass] = vr.frameCount;
    glGetIntegerv(GL_MATRIX_MODE, &matrixMode);
    glGetIntegerv(GL_MODELVIEW_STACK_DEPTH, &modelDepth);
    glGetIntegerv(GL_PROJECTION_STACK_DEPTH, &projectionDepth);
    SDL_Log("VRDBG PASS frame=%u pass=%s eye=(%.1f %.1f %.1f) "
            "look=(%.1f %.1f %.1f) det=%.5f mode=0x%x stacks=%d/%d",
            (unsigned)vr.frameCount, vrDebugPassName(pass),
            eye[0], eye[1], eye[2], lookat[0], lookat[1], lookat[2],
            vrDebugRotationDeterminant(view), (unsigned)matrixMode,
            (int)modelDepth, (int)projectionDepth);
    SDL_Log("VRDBG VIEW %s r0=(%.4f %.4f %.4f %.2f) "
            "r1=(%.4f %.4f %.4f %.2f) r2=(%.4f %.4f %.4f %.2f)",
            vrDebugPassName(pass),
            view[0], view[4], view[8], view[12],
            view[1], view[5], view[9], view[13],
            view[2], view[6], view[10], view[14]);
    SDL_Log("VRDBG PROJ %s diag=(%.4f %.4f %.4f %.4f) offset=(%.4f %.4f)",
            vrDebugPassName(pass), projection[0], projection[5],
            projection[10], projection[14], projection[8], projection[9]);
}

void vrDebugRenderObject(sdword objtype, real32 const worldPos[3], sdword lod)
{
    sdword pass = vrDebugPassIndex();
    sdword kind;
    GLfloat actual[16];
    real32 camera[4], clip[4];
    real32 ndcX = 0.0f, ndcY = 0.0f, ndcZ = 0.0f;
    real32 delta;
    real32 const* view = (real32 const*)&rndCameraMatrix;
    real32 const* projection = (real32 const*)&rndProjectionMatrix;

    if (objtype == OBJ_ShipType)
    {
        kind = 0;
    }
    else if (objtype == OBJ_AsteroidType)
    {
        kind = 1;
    }
    else
    {
        return;
    }
    if (!vr.active || vr.frameCount % VR_DEBUG_INTERVAL != 1
        || vr.debugObjectFrame[pass][kind] == vr.frameCount)
    {
        return;
    }
    vr.debugObjectFrame[pass][kind] = vr.frameCount;

    camera[0] = view[0] * worldPos[0] + view[4] * worldPos[1]
              + view[8] * worldPos[2] + view[12];
    camera[1] = view[1] * worldPos[0] + view[5] * worldPos[1]
              + view[9] * worldPos[2] + view[13];
    camera[2] = view[2] * worldPos[0] + view[6] * worldPos[1]
              + view[10] * worldPos[2] + view[14];
    camera[3] = 1.0f;
    clip[0] = projection[0] * camera[0] + projection[4] * camera[1]
            + projection[8] * camera[2] + projection[12];
    clip[1] = projection[1] * camera[0] + projection[5] * camera[1]
            + projection[9] * camera[2] + projection[13];
    clip[2] = projection[2] * camera[0] + projection[6] * camera[1]
            + projection[10] * camera[2] + projection[14];
    clip[3] = projection[3] * camera[0] + projection[7] * camera[1]
            + projection[11] * camera[2] + projection[15];
    if (fabsf(clip[3]) > 1e-6f)
    {
        ndcX = clip[0] / clip[3];
        ndcY = clip[1] / clip[3];
        ndcZ = clip[2] / clip[3];
    }

    /* Called immediately after glMultMatrixf(objectTransform): the model
       origin must land at the same camera-space point as view * worldPos. */
    glGetFloatv(GL_MODELVIEW_MATRIX, actual);
    delta = fabsf(actual[12] - camera[0]) + fabsf(actual[13] - camera[1])
          + fabsf(actual[14] - camera[2]);
    SDL_Log("VRDBG OBJ frame=%u pass=%s kind=%s lod=%d "
            "world=(%.1f %.1f %.1f) cam=(%.1f %.1f %.1f) "
            "actual=(%.1f %.1f %.1f) delta=%.4f ndc=(%.3f %.3f %.3f)",
            (unsigned)vr.frameCount, vrDebugPassName(pass),
            kind == 0 ? "ship" : "asteroid", (int)lod,
            worldPos[0], worldPos[1], worldPos[2],
            camera[0], camera[1], camera[2],
            actual[12], actual[13], actual[14], delta, ndcX, ndcY, ndcZ);
}

/* Create both eye swapchains at width x height. */
static bool32 vrCreateEyeSwapchainsSized(sdword width, sdword height)
{
    XrSwapchainCreateInfo createInfo;
    uint32_t i, j;

    vr.eyeWidth = width;
    vr.eyeHeight = height;

    memset(&createInfo, 0, sizeof(createInfo));
    createInfo.type = XR_TYPE_SWAPCHAIN_CREATE_INFO;
    createInfo.usageFlags = XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    createInfo.format = vr.colorFormat;
    createInfo.sampleCount = 1;
    createInfo.width = vr.eyeWidth;
    createInfo.height = vr.eyeHeight;
    createInfo.faceCount = 1;
    createInfo.arraySize = 1;
    createInfo.mipCount = 1;
    for (i = 0; i < VR_EYE_COUNT; i++)
    {
        VR_CHECK("xrCreateSwapchain (eye)",
                 xrCreateSwapchain(vr.session, &createInfo, &vr.eyeSwapchain[i]));
        for (j = 0; j < VR_MAX_SWAPCHAIN_IMAGES; j++)
        {
            vr.eyeImages[i][j].type = VR_TYPE_SWAPCHAIN_IMAGE;
        }
        VR_CHECK("xrEnumerateSwapchainImages (eye)",
                 xrEnumerateSwapchainImages(vr.eyeSwapchain[i], VR_MAX_SWAPCHAIN_IMAGES,
                                            &vr.eyeImageCount[i],
                                            (XrSwapchainImageBaseHeader*)vr.eyeImages[i]));
    }
    return TRUE;
}

#ifndef HW_VR_GL4ES
/* Requested MSAA sample count for the eye renders; set from /vrMSAA before
   the session starts. 0 or 1 turns it off. */
sdword vrMsaaRequested = 4;

static void vrDestroyEyeMsaa(void)
{
    uword i;

    for (i = 0; i < VR_EYE_COUNT; i++)
    {
        if (vr.eyeMsaaFbo[i] != 0 && vr.rawDeleteFramebuffers != NULL)
        {
            vr.rawDeleteFramebuffers(1, &vr.eyeMsaaFbo[i]);
        }
        if (vr.eyeMsaaColor[i] != 0 && vr.rawDeleteRenderbuffers != NULL)
        {
            vr.rawDeleteRenderbuffers(1, &vr.eyeMsaaColor[i]);
        }
        if (vr.eyeMsaaDepth[i] != 0 && vr.rawDeleteRenderbuffers != NULL)
        {
            vr.rawDeleteRenderbuffers(1, &vr.eyeMsaaDepth[i]);
        }
        vr.eyeMsaaFbo[i] = vr.eyeMsaaColor[i] = vr.eyeMsaaDepth[i] = 0;
    }
    vr.eyeSamples = 0;
}

/* Multisampled colour + depth per eye. The colour buffer uses the swapchain's
   own format so the resolve blit is a straight copy between identical
   formats (no conversion, with GL_FRAMEBUFFER_SRGB already off). Failure
   just leaves MSAA off: the eyes still render, only without anti-aliasing. */
static void vrCreateEyeMsaa(void)
{
    int maxSamples = 0;
    sdword samples = vrMsaaRequested;
    uword i;

    vr.eyeSamples = 0;
    if (samples <= 1)
    {
        SDL_Log("VR: eye anti-aliasing off");
        return;
    }
    if (vr.rawRenderbufferStorageMultisample == NULL)
    {
        SDL_Log("VR: no multisample renderbuffers; eye anti-aliasing off");
        return;
    }
    vr.rawGetIntegerv(VR_GL_MAX_SAMPLES, &maxSamples);
    if (maxSamples < 2)
    {
        SDL_Log("VR: GPU reports no multisampling; eye anti-aliasing off");
        return;
    }
    if (samples > maxSamples)
    {
        samples = maxSamples;
    }
    for (i = 0; i < VR_EYE_COUNT; i++)
    {
        unsigned int status;

        vr.rawGenFramebuffers(1, &vr.eyeMsaaFbo[i]);
        vr.rawGenRenderbuffers(1, &vr.eyeMsaaColor[i]);
        vr.rawGenRenderbuffers(1, &vr.eyeMsaaDepth[i]);

        vr.rawBindRenderbuffer(VR_GL_RENDERBUFFER, vr.eyeMsaaColor[i]);
        vr.rawRenderbufferStorageMultisample(VR_GL_RENDERBUFFER, samples,
                                             (unsigned int)vr.colorFormat,
                                             vr.eyeWidth, vr.eyeHeight);
        vr.rawBindRenderbuffer(VR_GL_RENDERBUFFER, vr.eyeMsaaDepth[i]);
        vr.rawRenderbufferStorageMultisample(VR_GL_RENDERBUFFER, samples,
                                             VR_GL_DEPTH_COMPONENT24,
                                             vr.eyeWidth, vr.eyeHeight);
        vr.rawBindRenderbuffer(VR_GL_RENDERBUFFER, 0);

        vr.rawBindFramebuffer(VR_GL_FRAMEBUFFER, vr.eyeMsaaFbo[i]);
        vr.rawFramebufferRenderbuffer(VR_GL_FRAMEBUFFER, VR_GL_COLOR_ATTACHMENT0,
                                      VR_GL_RENDERBUFFER, vr.eyeMsaaColor[i]);
        vr.rawFramebufferRenderbuffer(VR_GL_FRAMEBUFFER, VR_GL_DEPTH_ATTACHMENT,
                                      VR_GL_RENDERBUFFER, vr.eyeMsaaDepth[i]);
        status = vr.rawCheckFramebufferStatus(VR_GL_FRAMEBUFFER);
        vr.rawBindFramebuffer(VR_GL_FRAMEBUFFER, 0);
        if (status != VR_GL_FRAMEBUFFER_COMPLETE)
        {
            SDL_Log("VR: %dx MSAA eye framebuffer incomplete (0x%x); anti-aliasing off",
                    (int)samples, status);
            vrDestroyEyeMsaa();
            return;
        }
    }
    vr.eyeSamples = samples;
    SDL_Log("VR: eye anti-aliasing %dx MSAA", (int)samples);
}

/* PC VR 0.24: the tablet's Anti-aliasing setting, applied on the spot */
static void vrEyeMsaaRebuild(void)
{
    if (vr.eyeFbo[0] == 0)
    {
        return;                         //eyes not set up yet: used when they are
    }
    vrDestroyEyeMsaa();
    vrCreateEyeMsaa();
}

static void vrDestroyEyeTargets(void)
{
    uword i;

    for (i = 0; i < VR_EYE_COUNT; i++)
    {
        if (vr.eyeFbo[i] != 0 && vr.rawDeleteFramebuffers != NULL)
        {
            vr.rawDeleteFramebuffers(1, &vr.eyeFbo[i]);
        }
        if (vr.eyeDepth[i] != 0 && vr.rawDeleteRenderbuffers != NULL)
        {
            vr.rawDeleteRenderbuffers(1, &vr.eyeDepth[i]);
        }
        vr.eyeFbo[i] = 0;
        vr.eyeDepth[i] = 0;
    }
    vrDestroyEyeMsaa();
    vr.eyeDirect = FALSE;
}

/* One framebuffer and one depth buffer per eye, at the eye swapchains' size.
   The colour attachment is the swapchain image acquired each frame, so the
   eye renders straight into what the compositor reads - no window in
   between, and so no cap at the monitor's resolution. */
static bool32 vrCreateEyeTargets(void)
{
    uword i;

    if (vr.rawGenRenderbuffers == NULL || vr.rawBindRenderbuffer == NULL
        || vr.rawRenderbufferStorage == NULL || vr.rawFramebufferRenderbuffer == NULL
        || vr.rawCheckFramebufferStatus == NULL)
    {
        SDL_Log("VR: no renderbuffer support; eyes render through the window");
        return FALSE;
    }
    for (i = 0; i < VR_EYE_COUNT; i++)
    {
        unsigned int status;

        vr.rawGenFramebuffers(1, &vr.eyeFbo[i]);
        vr.rawGenRenderbuffers(1, &vr.eyeDepth[i]);
        vr.rawBindRenderbuffer(VR_GL_RENDERBUFFER, vr.eyeDepth[i]);
        vr.rawRenderbufferStorage(VR_GL_RENDERBUFFER, VR_GL_DEPTH_COMPONENT24,
                                  vr.eyeWidth, vr.eyeHeight);
        vr.rawBindRenderbuffer(VR_GL_RENDERBUFFER, 0);

        vr.rawBindFramebuffer(VR_GL_FRAMEBUFFER, vr.eyeFbo[i]);
        vr.rawFramebufferRenderbuffer(VR_GL_FRAMEBUFFER, VR_GL_DEPTH_ATTACHMENT,
                                      VR_GL_RENDERBUFFER, vr.eyeDepth[i]);
        /* completeness can only be judged with a colour image attached */
        vr.rawFramebufferTexture2D(VR_GL_FRAMEBUFFER, VR_GL_COLOR_ATTACHMENT0,
                                   GL_TEXTURE_2D, vr.eyeImages[i][0].image, 0);
        status = vr.rawCheckFramebufferStatus(VR_GL_FRAMEBUFFER);
        vr.rawBindFramebuffer(VR_GL_FRAMEBUFFER, 0);
        if (status != VR_GL_FRAMEBUFFER_COMPLETE)
        {
            SDL_Log("VR: eye %u framebuffer incomplete (0x%x); eyes render through the window",
                    (unsigned)i, status);
            vrDestroyEyeTargets();
            return FALSE;
        }
    }
    vr.eyeDirect = TRUE;
    vrCreateEyeMsaa();
    return TRUE;
}
#endif

static bool32 vrCreateStereoSwapchains(void)
{
    XrViewConfigurationView views[VR_EYE_COUNT];
    uint32_t viewCount = 0, i;
    sdword wantWidth, wantHeight;

    for (i = 0; i < VR_EYE_COUNT; i++)
    {
        memset(&views[i], 0, sizeof(views[i]));
        views[i].type = XR_TYPE_VIEW_CONFIGURATION_VIEW;
    }
    VR_CHECK("xrEnumerateViewConfigurationViews",
             xrEnumerateViewConfigurationViews(vr.instance, vr.systemId,
                                               XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                               VR_EYE_COUNT, &viewCount, views));
    wantWidth = (sdword)views[0].recommendedImageRectWidth;
    wantHeight = (sdword)views[0].recommendedImageRectHeight;

#ifndef HW_VR_GL4ES
    /* PC VR: render each eye at the runtime's recommended size (which
       follows SteamVR's resolution setting), bounded by what the runtime
       allows and by a sanity cap. */
    {
        sdword maxWidth = (sdword)views[0].maxImageRectWidth;
        sdword maxHeight = (sdword)views[0].maxImageRectHeight;

        if (maxWidth > 0 && wantWidth > maxWidth)    wantWidth = maxWidth;
        if (maxHeight > 0 && wantHeight > maxHeight) wantHeight = maxHeight;
        if (wantWidth > 4096)  wantWidth = 4096;
        if (wantHeight > 4096) wantHeight = 4096;
        if (vrTest.active)
        {                                       /* testing on a software renderer */
            wantWidth /= 2;
            wantHeight /= 2;
        }

        if (vrCreateEyeSwapchainsSized(wantWidth, wantHeight) && vrCreateEyeTargets())
        {
            SDL_Log("VR: stereo eye buffers %dx%d, rendered directly (recommended %ux%u)",
                    (int)vr.eyeWidth, (int)vr.eyeHeight,
                    views[0].recommendedImageRectWidth, views[0].recommendedImageRectHeight);
            return TRUE;
        }
        /* fall back to the window path below with fresh, window-sized chains */
        for (i = 0; i < VR_EYE_COUNT; i++)
        {
            if (vr.eyeSwapchain[i] != XR_NULL_HANDLE)
            {
                xrDestroySwapchain(vr.eyeSwapchain[i]);
                vr.eyeSwapchain[i] = XR_NULL_HANDLE;
            }
        }
        wantWidth = (sdword)views[0].recommendedImageRectWidth;
        wantHeight = (sdword)views[0].recommendedImageRectHeight;
    }
#endif

    /* Window path: the eye views render through the window framebuffer, so
       they cannot exceed its size */
    if (wantWidth > vr.width)   wantWidth = vr.width;
    if (wantHeight > vr.height) wantHeight = vr.height;
    if (!vrCreateEyeSwapchainsSized(wantWidth, wantHeight))
    {
        return FALSE;
    }
    SDL_Log("VR: stereo eye buffers %dx%d via the window", (int)vr.eyeWidth, (int)vr.eyeHeight);
    return TRUE;
}

/*-----------------------------------------------------------------------------
    PC VR 0.12 desktop mirror. With "Monitor shows: Headset view", the
    monitor gets the left eye's picture with the floating HUD laid over it,
    so people in the room can watch. Two small copies a frame.
----------------------------------------------------------------------------*/
static bool32 vrMirrorWanted(void)
{
#ifdef HW_VR_GL4ES
    return FALSE;
#else
    return vrSettings[VR_SET_MIRROR] == 1 && vrHudTransparent();
#endif
}

static bool32 vrMirrorTarget(unsigned int* tex, unsigned int* fbo,
                             sdword* curW, sdword* curH, sdword w, sdword h)
{
    if (*tex != 0 && *curW == w && *curH == h)
    {
        return TRUE;
    }
    if (*tex == 0)
    {
        glGenTextures(1, (GLuint*)tex);
    }
    if (*fbo == 0)
    {
        vr.rawGenFramebuffers(1, fbo);
    }
    glPushAttrib(GL_TEXTURE_BIT);
    glBindTexture(GL_TEXTURE_2D, *tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
    glPopAttrib();
    vr.rawBindFramebuffer(VR_GL_DRAW_FRAMEBUFFER, *fbo);
    vr.rawFramebufferTexture2D(VR_GL_DRAW_FRAMEBUFFER, VR_GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, *tex, 0);
    vr.rawBindFramebuffer(VR_GL_DRAW_FRAMEBUFFER, 0);
    *curW = w;
    *curH = h;
    SDL_Log("VR: desktop mirror buffer %dx%d", (int)w, (int)h);
    return TRUE;
}

/* copy whatever framebuffer is bound for reading into a mirror texture */
static void vrMirrorCopy(unsigned int fbo, sdword w, sdword h)
{
    GLboolean const hadScissor = glIsEnabled(GL_SCISSOR_TEST);

    glDisable(GL_SCISSOR_TEST);
    vr.rawBindFramebuffer(VR_GL_DRAW_FRAMEBUFFER, fbo);
    vr.rawBlitFramebuffer(0, 0, w, h, 0, 0, w, h,
                          VR_GL_COLOR_BUFFER_BIT, VR_GL_NEAREST);
    vr.rawBindFramebuffer(VR_GL_DRAW_FRAMEBUFFER, 0);
    if (hadScissor)
    {
        glEnable(GL_SCISSOR_TEST);
    }
}

/* the HUD, straight after the game drew it (window framebuffer) */
static void vrMirrorCaptureHud(void)
{
    vr.mirrorHudValid = FALSE;
    if (!vrMirrorWanted())
    {
        return;
    }
    vrMirrorTarget(&vr.mirrorHudTex, &vr.mirrorHudFbo, &vr.mirrorHudW,
                   &vr.mirrorHudH, vr.width, vr.height);
    vr.rawBindFramebuffer(VR_GL_READ_FRAMEBUFFER, 0);
    vrMirrorCopy(vr.mirrorHudFbo, vr.width, vr.height);
    vr.mirrorHudValid = TRUE;
}

/* the left eye, once rendered: from its own framebuffer (readFbo), or from
   the window where eyes are rendered through it (readFbo 0) */
static void vrMirrorCaptureEye(unsigned int readFbo)
{
    vr.mirrorEyeValid = FALSE;
    if (!vrMirrorWanted())
    {
        return;
    }
    vrMirrorTarget(&vr.mirrorEyeTex, &vr.mirrorEyeFbo, &vr.mirrorEyeW,
                   &vr.mirrorEyeH, vr.eyeWidth, vr.eyeHeight);
    vr.rawBindFramebuffer(VR_GL_READ_FRAMEBUFFER, readFbo);
    vrMirrorCopy(vr.mirrorEyeFbo, vr.eyeWidth, vr.eyeHeight);
    vr.rawBindFramebuffer(VR_GL_READ_FRAMEBUFFER, 0);
    vr.mirrorEyeValid = TRUE;
}

/* fill the window: the eye, cropped to the window's shape, then the HUD */
static void vrMirrorPresent(void)
{
    sdword sx0 = 0, sy0 = 0, sx1 = vr.mirrorEyeW, sy1 = vr.mirrorEyeH;
    real32 winAspect, eyeAspect;
    GLboolean const hadScissor = glIsEnabled(GL_SCISSOR_TEST);

    if (!vr.mirrorEyeValid || !vrMirrorWanted() || vr.width <= 0 || vr.height <= 0
        || vr.mirrorEyeW <= 0 || vr.mirrorEyeH <= 0)
    {
        return;
    }
    winAspect = (real32)vr.width / (real32)vr.height;
    eyeAspect = (real32)vr.mirrorEyeW / (real32)vr.mirrorEyeH;
    if (eyeAspect > winAspect)
    {
        sdword w = (sdword)((real32)vr.mirrorEyeH * winAspect);

        sx0 = (vr.mirrorEyeW - w) / 2;
        sx1 = sx0 + w;
    }
    else
    {
        sdword h = (sdword)((real32)vr.mirrorEyeW / winAspect);

        sy0 = (vr.mirrorEyeH - h) / 2;
        sy1 = sy0 + h;
    }
    glDisable(GL_SCISSOR_TEST);
    vr.rawBindFramebuffer(VR_GL_READ_FRAMEBUFFER, vr.mirrorEyeFbo);
    vr.rawBindFramebuffer(VR_GL_DRAW_FRAMEBUFFER, 0);
    vr.rawBlitFramebuffer(sx0, sy0, sx1, sy1, 0, 0, vr.width, vr.height,
                          VR_GL_COLOR_BUFFER_BIT, VR_GL_LINEAR);
    vr.rawBindFramebuffer(VR_GL_READ_FRAMEBUFFER, 0);

    if (vr.mirrorHudValid && vr.mirrorHudW == vr.width && vr.mirrorHudH == vr.height)
    {
        GLint matrixMode;

        glGetIntegerv(GL_MATRIX_MODE, &matrixMode);
        glPushAttrib(GL_ALL_ATTRIB_BITS);
        glViewport(0, 0, vr.width, vr.height);
        glMatrixMode(GL_PROJECTION);
        glPushMatrix();
        glLoadIdentity();
        glMatrixMode(GL_MODELVIEW);
        glPushMatrix();
        glLoadIdentity();
        glMatrixMode(GL_TEXTURE);
        glPushMatrix();
        glLoadIdentity();
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_LIGHTING);
        glDisable(GL_FOG);
        glDisable(GL_CULL_FACE);
        glDisable(GL_ALPHA_TEST);
        glDisable(GL_SCISSOR_TEST);
        glEnable(GL_TEXTURE_2D);
        glBindTexture(GL_TEXTURE_2D, vr.mirrorHudTex);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
        glBegin(GL_QUADS);
        glTexCoord2f(0.0f, 0.0f); glVertex2f(-1.0f, -1.0f);
        glTexCoord2f(1.0f, 0.0f); glVertex2f( 1.0f, -1.0f);
        glTexCoord2f(1.0f, 1.0f); glVertex2f( 1.0f,  1.0f);
        glTexCoord2f(0.0f, 1.0f); glVertex2f(-1.0f,  1.0f);
        glEnd();
        glMatrixMode(GL_TEXTURE);
        glPopMatrix();
        glMatrixMode(GL_MODELVIEW);
        glPopMatrix();
        glMatrixMode(GL_PROJECTION);
        glPopMatrix();
        glPopAttrib();
        glMatrixMode((GLenum)matrixMode);
    }
    if (hadScissor)
    {
        glEnable(GL_SCISSOR_TEST);
    }
}

/* Blit the freshly rendered eye view (bottom-left of the window
   framebuffer) into the eye's swapchain image. */
static void vrBlitEye(uword eye, uint32_t imageIndex)
{
    vr.rawBindFramebuffer(VR_GL_DRAW_FRAMEBUFFER, vr.blitFbo);
    vr.rawFramebufferTexture2D(VR_GL_DRAW_FRAMEBUFFER, VR_GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, vr.eyeImages[eye][imageIndex].image, 0);
    vr.rawBindFramebuffer(VR_GL_READ_FRAMEBUFFER, 0);
    vr.rawBlitFramebuffer(0, 0, vr.eyeWidth, vr.eyeHeight,
                          0, 0, vr.eyeWidth, vr.eyeHeight,
                          VR_GL_COLOR_BUFFER_BIT, VR_GL_NEAREST);
    vr.rawBindFramebuffer(VR_GL_DRAW_FRAMEBUFFER, 0);
}

/* Render the game world once per eye and fill in the projection layer.
   Returns TRUE when the layer should be submitted this frame. */
/*-----------------------------------------------------------------------------
    Things in the room rather than in the battle: wireframe hands at the
    controllers, a ring on the floor under the player, and the rim of the
    table the battle sits on. Drawn in real metres from the eye's own pose,
    after the battle, on top of it.
----------------------------------------------------------------------------*/
static void vrRoomPoint(XrPosef const* pose, real32 x, real32 y, real32 z)
{
    XrVector3f local = {x, y, z}, world;

    vrQuatRotate(pose->orientation, local, &world);
    glVertex3f(pose->position.x + world.x, pose->position.y + world.y,
               pose->position.z + world.z);
}

static void vrRoomLine(XrPosef const* pose, real32 const a[3], real32 const b[3])
{
    vrRoomPoint(pose, a[0], a[1], a[2]);
    vrRoomPoint(pose, b[0], b[1], b[2]);
}

/* PC VR 0.23: solid holographic hands. Each part is a four-sided prism
   between two points (palm, finger bones, thumb, forearm), lit from above,
   see-through, with brighter edges - "commander's gloves" in the HUD's own
   colours. The index finger curls with the trigger, the other three close
   on the grip, all easing rather than snapping. */
typedef struct { real32 p[8][3]; } vrhandprism;

static void vrHandPrism(XrPosef const* pose, real32 const a[3], real32 const b[3],
                        real32 wa, real32 ha, real32 wb, real32 hb,
                        real32 const upHint[3], vrhandprism* out)
{
    real32 d[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
    real32 len = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    real32 sideV[3], upV[3];
    real32 m;
    sdword k, end;

    if (len < 1e-5f)
    {
        len = 1e-5f;
    }
    d[0] /= len; d[1] /= len; d[2] /= len;
    /* side = d x up, up = side x d */
    sideV[0] = d[1] * upHint[2] - d[2] * upHint[1];
    sideV[1] = d[2] * upHint[0] - d[0] * upHint[2];
    sideV[2] = d[0] * upHint[1] - d[1] * upHint[0];
    m = sqrtf(sideV[0] * sideV[0] + sideV[1] * sideV[1] + sideV[2] * sideV[2]);
    if (m < 1e-5f)
    {
        sideV[0] = 1.0f; sideV[1] = 0.0f; sideV[2] = 0.0f; m = 1.0f;
    }
    for (k = 0; k < 3; k++) sideV[k] /= m;
    upV[0] = sideV[1] * d[2] - sideV[2] * d[1];
    upV[1] = sideV[2] * d[0] - sideV[0] * d[2];
    upV[2] = sideV[0] * d[1] - sideV[1] * d[0];
    for (end = 0; end < 2; end++)
    {
        real32 const* c = end == 0 ? a : b;
        real32 w = (end == 0 ? wa : wb) * 0.5f, h = (end == 0 ? ha : hb) * 0.5f;
        real32 const cs[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};

        for (k = 0; k < 4; k++)
        {
            XrVector3f local, world;

            local.x = c[0] + sideV[0] * w * cs[k][0] + upV[0] * h * cs[k][1];
            local.y = c[1] + sideV[1] * w * cs[k][0] + upV[1] * h * cs[k][1];
            local.z = c[2] + sideV[2] * w * cs[k][0] + upV[2] * h * cs[k][1];
            vrQuatRotate(pose->orientation, local, &world);
            out->p[end * 4 + k][0] = pose->position.x + world.x;
            out->p[end * 4 + k][1] = pose->position.y + world.y;
            out->p[end * 4 + k][2] = pose->position.z + world.z;
        }
    }
}

static void vrHandPrismDraw(vrhandprism const* pr, real32 const eye[3],
                            real32 const rgb[3], real32 alpha)
{
    static sdword const faces[6][4] = {
        {0, 1, 2, 3}, {4, 7, 6, 5}, {0, 4, 5, 1}, {1, 5, 6, 2}, {2, 6, 7, 3}, {3, 7, 4, 0}
    };
    real32 centre[3] = {0, 0, 0};
    sdword f, k;

    for (k = 0; k < 8; k++)
    {
        centre[0] += pr->p[k][0] * 0.125f;
        centre[1] += pr->p[k][1] * 0.125f;
        centre[2] += pr->p[k][2] * 0.125f;
    }
    for (f = 0; f < 6; f++)
    {
        real32 const* v0 = pr->p[faces[f][0]];
        real32 const* v1 = pr->p[faces[f][1]];
        real32 const* v2 = pr->p[faces[f][2]];
        real32 e1[3] = {v1[0] - v0[0], v1[1] - v0[1], v1[2] - v0[2]};
        real32 e2[3] = {v2[0] - v0[0], v2[1] - v0[1], v2[2] - v0[2]};
        real32 n[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2],
                       e1[0] * e2[1] - e1[1] * e2[0]};
        real32 fc[3] = {0, 0, 0}, m, toEye, light, shade;

        for (k = 0; k < 4; k++)
        {
            fc[0] += pr->p[faces[f][k]][0] * 0.25f;
            fc[1] += pr->p[faces[f][k]][1] * 0.25f;
            fc[2] += pr->p[faces[f][k]][2] * 0.25f;
        }
        /* outward, whatever the winding came out as */
        if (n[0] * (fc[0] - centre[0]) + n[1] * (fc[1] - centre[1])
            + n[2] * (fc[2] - centre[2]) < 0.0f)
        {
            n[0] = -n[0]; n[1] = -n[1]; n[2] = -n[2];
        }
        m = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        if (m < 1e-9f)
        {
            continue;
        }
        n[0] /= m; n[1] /= m; n[2] /= m;
        toEye = n[0] * (eye[0] - fc[0]) + n[1] * (eye[1] - fc[1]) + n[2] * (eye[2] - fc[2]);
        if (toEye <= 0.0f)
        {
            continue;                                       //facing away
        }
        light = n[0] * 0.30f + n[1] * 0.90f + n[2] * 0.30f; //from above
        shade = 0.62f + 0.38f * (light > 0.0f ? light : 0.0f);
        glColor4f(rgb[0] * shade, rgb[1] * shade, rgb[2] * shade, alpha);
        glBegin(GL_QUADS);
        for (k = 0; k < 4; k++)
        {
            glVertex3f(pr->p[faces[f][k]][0], pr->p[faces[f][k]][1], pr->p[faces[f][k]][2]);
        }
        glEnd();
        /* glowing rim on the visible faces */
        glColor4f(rgb[0] * 0.6f + 0.4f, rgb[1] * 0.6f + 0.4f, rgb[2] * 0.6f + 0.4f, 0.55f);
        glBegin(GL_LINE_LOOP);
        for (k = 0; k < 4; k++)
        {
            glVertex3f(pr->p[faces[f][k]][0], pr->p[faces[f][k]][1], pr->p[faces[f][k]][2]);
        }
        glEnd();
    }
}

/* one finger: three bones from 'base', pointing -Z, curling down by 'curl'
   (0 straight, 1 closed); 'spread' turns it sideways a little */
static void vrHandFinger(XrPosef const* pose, real32 const base[3], real32 scale,
                         real32 curl, real32 spread, real32 width,
                         real32 const eye[3], real32 const rgb[3], real32 alpha)
{
    static real32 const bone[3] = {0.042f, 0.026f, 0.020f};
    static real32 const bend[3] = {1.20f, 1.55f, 1.05f};   //radians at full curl
    real32 a[3] = {base[0], base[1], base[2]};
    real32 ang = 0.10f;                                     //a slight natural droop
    real32 up[3] = {0.0f, 1.0f, 0.0f};
    sdword j;

    for (j = 0; j < 3; j++)
    {
        real32 b[3];
        real32 l = bone[j] * scale;
        vrhandprism pr;
        real32 w = width * (1.0f - 0.12f * (real32)j);

        ang += curl * bend[j];
        b[0] = a[0] + sinf(spread) * cosf(ang) * l;
        b[1] = a[1] - sinf(ang) * l;
        b[2] = a[2] - cosf(spread) * cosf(ang) * l;
        vrHandPrism(pose, a, b, w, w * 0.85f, w * 0.92f, w * 0.80f, up, &pr);
        vrHandPrismDraw(&pr, eye, rgb, alpha);
        a[0] = b[0]; a[1] = b[1]; a[2] = b[2];
    }
}

static void vrDrawHand(uword hand, uword eye)
{
    XrPosef const* pose = &vr.handPose[hand];
    real32 const side = (vrPhys(hand) == VR_HAND_RIGHT) ? 1.0f : -1.0f;
    real32 eyePos[3];
    real32 rgb[3] = {0.45f, 0.85f, 1.0f};
    real32 up[3] = {0.0f, 1.0f, 0.0f};
    real32 const alpha = 0.72f;
    vrhandprism pr;
    real32 indexTarget, gripTarget;

    if (!vr.handPoseValid[hand])
    {
        return;
    }
    eyePos[0] = vr.eyePose[eye].position.x;
    eyePos[1] = vr.eyePose[eye].position.y;
    eyePos[2] = vr.eyePose[eye].position.z;
    if (hand == VR_HAND_RIGHT && vr.guardActive)
    {
        rgb[0] = 0.76f; rgb[1] = 0.60f; rgb[2] = 1.0f;     /* guard: violet */
    }
    else if (vr.handGrip[hand])
    {
        rgb[0] = 1.0f; rgb[1] = 0.72f; rgb[2] = 0.30f;     /* grip held: amber */
    }

    /* ease the fingers (once a frame, on the first eye) */
    indexTarget = vr.handTrigger[hand] ? 0.95f : 0.18f;
    gripTarget = vr.handGrip[hand] ? 1.0f : 0.72f;          //round the handle
    if (eye == 0)
    {
        vr.handCurlIndex[hand] += (indexTarget - vr.handCurlIndex[hand]) * vrRateAlpha(0.30f);
        vr.handCurlGrip[hand] += (gripTarget - vr.handCurlGrip[hand]) * vrRateAlpha(0.30f);
    }

    /* palm: from the wrist forward to the knuckles, a little narrower at
       the wrist */
    {
        real32 wrist[3] = {0.0f, 0.018f, 0.050f};
        real32 knuck[3] = {side * 0.002f, 0.026f, -0.040f};

        vrHandPrism(pose, wrist, knuck, 0.058f, 0.030f, 0.074f, 0.024f, up, &pr);
        vrHandPrismDraw(&pr, eyePos, rgb, alpha);
    }
    /* four fingers along the knuckle row: index on the thumb side */
    {
        static real32 const xs[4] = {-0.026f, -0.009f, 0.008f, 0.024f};
        static real32 const scale[4] = {0.96f, 1.0f, 0.94f, 0.78f};
        static real32 const spread[4] = {-0.06f, -0.02f, 0.02f, 0.07f};
        sdword f;

        for (f = 0; f < 4; f++)
        {
            real32 base[3] = {side * xs[f], 0.028f, -0.040f};
            real32 curl = f == 0 ? vr.handCurlIndex[hand] : vr.handCurlGrip[hand];

            vrHandFinger(pose, base, scale[f], curl, side * spread[f],
                         f == 3 ? 0.015f : 0.017f, eyePos, rgb, alpha);
        }
    }
    /* thumb: from the inside of the palm, resting across the top buttons */
    {
        real32 t0[3] = {-side * 0.030f, 0.018f, 0.022f};
        real32 t1[3] = {-side * 0.036f, 0.032f, -0.012f};
        real32 t2[3] = {-side * 0.022f, 0.040f, -0.040f};

        vrHandPrism(pose, t0, t1, 0.022f, 0.020f, 0.019f, 0.017f, up, &pr);
        vrHandPrismDraw(&pr, eyePos, rgb, alpha);
        vrHandPrism(pose, t1, t2, 0.018f, 0.016f, 0.015f, 0.013f, up, &pr);
        vrHandPrismDraw(&pr, eyePos, rgb, alpha);
    }
    /* forearm, fading back toward the elbow */
    {
        real32 w0[3] = {0.0f, 0.014f, 0.052f};
        real32 w1[3] = {0.0f, -0.012f, 0.135f};

        vrHandPrism(pose, w0, w1, 0.050f, 0.034f, 0.054f, 0.040f, up, &pr);
        vrHandPrismDraw(&pr, eyePos, rgb, 0.22f);
    }
}

static void vrDrawRoomCircle(real32 cx, real32 cy, real32 cz, real32 radius,
                             sdword segments)
{
    sdword i;

    glBegin(GL_LINE_LOOP);
    for (i = 0; i < segments; i++)
    {
        real32 a = 6.2831853f * (real32)i / (real32)segments;

        glVertex3f(cx + cosf(a) * radius, cy, cz + sinf(a) * radius);
    }
    glEnd();
}

static void vrDrawRoomOverlays(uword eye)
{
    real32 view[16];
    GLint matrixMode;
    uword hand;

    glGetIntegerv(GL_MATRIX_MODE, &matrixMode);
    glMatrixMode(GL_PROJECTION);
    glPushMatrix();
    glLoadIdentity();
    vrEyeProjection(0.02f, 200.0f);
    glMatrixMode(GL_MODELVIEW);
    glPushMatrix();
    vrPoseToViewMatrix(vr.eyePose[eye], 1.0f, view);
    glLoadMatrixf(view);

    rndLightingEnable(FALSE);
    rndTextureEnable(FALSE);
    glDisable(GL_TEXTURE_2D);
    glDisable(GL_FOG);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glLineWidth(2.0f);

    /* floor ring under the player's head, when the runtime knows the floor */
    if (vr.floorValid)
    {
        real32 hx = (vr.eyePose[0].position.x + vr.eyePose[1].position.x) * 0.5f;
        real32 hz = (vr.eyePose[0].position.z + vr.eyePose[1].position.z) * 0.5f;
        sdword i;

        glColor4f(0.35f, 0.60f, 0.80f, 0.45f);
        vrDrawRoomCircle(hx, vr.floorY + 0.005f, hz, 0.35f, 48);
        glColor4f(0.35f, 0.60f, 0.80f, 0.20f);
        vrDrawRoomCircle(hx, vr.floorY + 0.005f, hz, 0.70f, 64);
        glBegin(GL_LINES);
        for (i = 0; i < 8; i++)
        {
            real32 a = 6.2831853f * (real32)i / 8.0f;

            glVertex3f(hx + cosf(a) * 0.35f, vr.floorY + 0.005f, hz + sinf(a) * 0.35f);
            glVertex3f(hx + cosf(a) * 0.70f, vr.floorY + 0.005f, hz + sinf(a) * 0.70f);
        }
        glEnd();
    }

    /* the table's rim: where the battle is pinned, at the height it sits */
    if (vr.viewPlaced && vr.viewMode == VR_VIEW_TABLE && vr.worldInteractive
        && !vrWorldSensorsOverlayActive())
    {
        sdword i;

        glColor4f(0.40f, 0.80f, 0.95f, 0.28f);
        vrDrawRoomCircle(vr.viewPos.x, vr.viewPos.y, vr.viewPos.z,
                         VR_TABLE_RIM_RADIUS, 72);
        glBegin(GL_LINES);
        for (i = 0; i < 4; i++)
        {
            real32 a = vr.viewYaw + 1.5707963f * (real32)i;

            glVertex3f(vr.viewPos.x + cosf(a) * VR_TABLE_RIM_RADIUS,
                       vr.viewPos.y,
                       vr.viewPos.z + sinf(a) * VR_TABLE_RIM_RADIUS);
            glVertex3f(vr.viewPos.x + cosf(a) * (VR_TABLE_RIM_RADIUS + 0.04f),
                       vr.viewPos.y,
                       vr.viewPos.z + sinf(a) * (VR_TABLE_RIM_RADIUS + 0.04f));
        }
        glEnd();
    }

    /* PC VR 0.23: solid hands need to hide their own far side, but must
       never be hidden by the battle - so depth-test them among themselves
       in a sliver at the very front of the depth range */
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    glDepthFunc(GL_LEQUAL);
    glDepthRange(0.0, 0.002);
    glLineWidth(1.5f);
    for (hand = 0; hand < VR_HAND_COUNT; hand++)
    {
        vrDrawHand(hand, eye);
    }
    glDepthRange(0.0, 1.0);
    glDisable(GL_DEPTH_TEST);
    glLineWidth(2.0f);

    /* PC VR 0.11 band box: red to attack, green to select, drawn on the
       plane a metre ahead it was measured on */
    if (vr.boxLive)
    {
        real32 c[4][3];
        real32 tx[4], ty[4];
        sdword i, k;

        tx[0] = vr.boxRect[0]; ty[0] = vr.boxRect[1];
        tx[1] = vr.boxRect[2]; ty[1] = vr.boxRect[1];
        tx[2] = vr.boxRect[2]; ty[2] = vr.boxRect[3];
        tx[3] = vr.boxRect[0]; ty[3] = vr.boxRect[3];
        for (i = 0; i < 4; i++)
        {
            for (k = 0; k < 3; k++)
            {
                c[i][k] = vr.boxEye[k]
                        + (vr.boxAxes[2][k] + vr.boxAxes[0][k] * tx[i]
                           + vr.boxAxes[1][k] * ty[i]) * VR_BOX_PLANE;
            }
        }
        /* PC VR 0.16: cyan with a "+" while the right grip makes it add */
        bool32 adding = !vr.boxAttack && !vr.boxFocus && !vr.boxGuard
                     && (vr.selectAdditive || vr.handGrip[VR_HAND_RIGHT]);

        if (vr.boxGuard)       glColor4f(0.74f, 0.58f, 1.0f, 0.12f);
        else if (vr.boxFocus)  glColor4f(1.0f, 0.85f, 0.25f, 0.10f);
        else if (vr.boxAttack) glColor4f(1.0f, 0.25f, 0.20f, 0.12f);
        else if (adding)   glColor4f(0.25f, 0.85f, 1.0f, 0.12f);
        else               glColor4f(0.30f, 1.0f, 0.45f, 0.10f);
        glBegin(GL_QUADS);
        for (i = 0; i < 4; i++) glVertex3f(c[i][0], c[i][1], c[i][2]);
        glEnd();
        if (vr.boxGuard)       glColor4f(0.78f, 0.64f, 1.0f, 0.95f);
        else if (vr.boxFocus)  glColor4f(1.0f, 0.88f, 0.35f, 0.95f);
        else if (vr.boxAttack) glColor4f(1.0f, 0.30f, 0.25f, 0.90f);
        else if (adding)   glColor4f(0.35f, 0.90f, 1.0f, 0.95f);
        else               glColor4f(0.35f, 1.0f, 0.50f, 0.90f);
        glLineWidth(2.0f);
        glBegin(GL_LINE_LOOP);
        for (i = 0; i < 4; i++) glVertex3f(c[i][0], c[i][1], c[i][2]);
        glEnd();
        if (vr.boxGuard)
        {
            /* a shield in the top corner, like the "+" on an adding box */
            real32 xr = tx[0] > tx[1] ? tx[0] : tx[1];
            real32 yt = ty[0] > ty[2] ? ty[0] : ty[2];
            real32 a = 0.018f, cx = xr - 0.036f, cy = yt - 0.040f;
            real32 const sx[6] = {-1.0f, 1.0f, 1.0f, 0.0f, -1.0f, -1.0f};
            real32 const sy[6] = { 1.0f, 1.0f, -0.1f, -1.3f, -0.1f, 1.0f};

            glLineWidth(3.0f);
            glBegin(GL_LINE_STRIP);
            for (i = 0; i < 6; i++)
            {
                real32 px = cx + sx[i] * a, py = cy + sy[i] * a;

                glVertex3f(vr.boxEye[0] + (vr.boxAxes[2][0] + vr.boxAxes[0][0] * px + vr.boxAxes[1][0] * py) * VR_BOX_PLANE,
                           vr.boxEye[1] + (vr.boxAxes[2][1] + vr.boxAxes[0][1] * px + vr.boxAxes[1][1] * py) * VR_BOX_PLANE,
                           vr.boxEye[2] + (vr.boxAxes[2][2] + vr.boxAxes[0][2] * px + vr.boxAxes[1][2] * py) * VR_BOX_PLANE);
            }
            glEnd();
        }
        if (adding)
        {
            real32 xr = tx[0] > tx[1] ? tx[0] : tx[1];
            real32 yt = ty[0] > ty[2] ? ty[0] : ty[2];
            real32 arm = 0.022f, cx = xr - 0.036f, cy = yt - 0.036f;
            real32 px[4] = {cx - arm, cx + arm, cx, cx};
            real32 py[4] = {cy, cy, cy - arm, cy + arm};

            glLineWidth(3.0f);
            glBegin(GL_LINES);
            for (i = 0; i < 4; i++)
            {
                glVertex3f(vr.boxEye[0] + (vr.boxAxes[2][0] + vr.boxAxes[0][0] * px[i] + vr.boxAxes[1][0] * py[i]) * VR_BOX_PLANE,
                           vr.boxEye[1] + (vr.boxAxes[2][1] + vr.boxAxes[0][1] * px[i] + vr.boxAxes[1][1] * py[i]) * VR_BOX_PLANE,
                           vr.boxEye[2] + (vr.boxAxes[2][2] + vr.boxAxes[0][2] * px[i] + vr.boxAxes[1][2] * py[i]) * VR_BOX_PLANE);
            }
            glEnd();
        }
    }

    glLineWidth(1.0f);
    glMatrixMode(GL_PROJECTION);
    glPopMatrix();
    glMatrixMode(GL_MODELVIEW);
    glPopMatrix();
    glMatrixMode((GLenum)matrixMode);
}

static bool32 vrRenderEyes(XrTime displayTime)
{
    XrViewLocateInfo locateInfo;
    XrViewState viewState;
    XrView views[VR_EYE_COUNT];
    uint32_t viewCount = 0;
    real32 anchorModel[16], eyeView[16];
    real32 savedCameraMatrix[16], savedProjectionMatrix[16];
    GLfloat savedGlModelView[16], savedGlProjection[16];
    GLint savedViewport[4], savedMatrixMode;
    GLint savedModelDepth, savedProjectionDepth;
    GLboolean hadScissor, hadLighting, hadTexture, hadFog;
    GLboolean hadDepth, hadBlend, hadCull;
    uword eye;

    static bool32 stereoFailed = FALSE;

    /* hrRunning: the loading bar is up, which means a level is being loaded.
       That matters here because vrFrame is driven from rndFlush, and the bar
       calls rndFlush every time it advances - so without this the stereo
       world is rendered from inside singlePlayerLoadNewLevel, while
       trRegistryRefresh is midway through tearing down and reloading every
       texture. meshObjectRender then asks for one that no longer exists and
       trNoPalMakeCurrent dereferences it. That is a hard crash on the
       hyperspace jump out of any mission, and it took a symbolised backtrace
       to see, because the faulting frame is fifteen deep and in the renderer
       rather than anywhere near the VR code that caused it.

       Nothing is lost by skipping it: there is no coherent world to draw
       during a load, and the UI quad still carries the loading bar. */
    if (!gameIsRunning || mrCamera == NULL || !vr.quadPlaced || stereoFailed
        || hrRunning)
    {
        return FALSE;
    }

    /* Eye buffers are created on first use: swapchains that exist but are
       never presented keep some runtimes stuck on the loading screen. */
    if (vr.eyeSwapchain[0] == XR_NULL_HANDLE)
    {
        if (!vrCreateStereoSwapchains())
        {
            stereoFailed = TRUE;
            return FALSE;
        }
    }

    memset(&locateInfo, 0, sizeof(locateInfo));
    locateInfo.type = XR_TYPE_VIEW_LOCATE_INFO;
    locateInfo.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    locateInfo.displayTime = displayTime;
    locateInfo.space = vr.space;
    memset(&viewState, 0, sizeof(viewState));
    viewState.type = XR_TYPE_VIEW_STATE;
    for (eye = 0; eye < VR_EYE_COUNT; eye++)
    {
        memset(&views[eye], 0, sizeof(views[eye]));
        views[eye].type = XR_TYPE_VIEW;
    }
    if (XR_FAILED(xrLocateViews(vr.session, &locateInfo, &viewState,
                                VR_EYE_COUNT, &viewCount, views))
        || viewCount != VR_EYE_COUNT
        || !(viewState.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT))
    {
        return FALSE;
    }

    {
        /* the anchor this frame's rays were resolved against, so what the
           hands point at and what is drawn can never disagree */
        vrPoseToModelMatrix(vr.frameAnchor, vr.worldScale, anchorModel);
    }

    /* the eye renders overwrite the rndCamera/ProjectionMatrix globals with
       head-composed matrices; the rest of the engine (billboards, selection
       circles, tutorial pointers) must keep seeing the pure mono camera */
    memcpy(savedCameraMatrix, (void const*)&rndCameraMatrix, sizeof(savedCameraMatrix));
    memcpy(savedProjectionMatrix, (void const*)&rndProjectionMatrix, sizeof(savedProjectionMatrix));

    glGetIntegerv(GL_MATRIX_MODE, &savedMatrixMode);
    glGetIntegerv(GL_MODELVIEW_STACK_DEPTH, &savedModelDepth);
    glGetIntegerv(GL_PROJECTION_STACK_DEPTH, &savedProjectionDepth);
    glMatrixMode(GL_MODELVIEW);
    glGetFloatv(GL_MODELVIEW_MATRIX, savedGlModelView);
    glMatrixMode(GL_PROJECTION);
    glGetFloatv(GL_PROJECTION_MATRIX, savedGlProjection);
    glMatrixMode((GLenum)savedMatrixMode);
    glGetIntegerv(GL_VIEWPORT, savedViewport);
    hadScissor = glIsEnabled(GL_SCISSOR_TEST);
    hadLighting = glIsEnabled(GL_LIGHTING);
    hadTexture = glIsEnabled(GL_TEXTURE_2D);
    hadFog = glIsEnabled(GL_FOG);
    hadDepth = glIsEnabled(GL_DEPTH_TEST);
    hadBlend = glIsEnabled(GL_BLEND);
    hadCull = glIsEnabled(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST);

    if (vr.frameCount % VR_DEBUG_INTERVAL == 1)
    {
        SDL_Log("VRDBG XR frame=%u anchor pos=(%.4f %.4f %.4f) "
                "q=(%.4f %.4f %.4f %.4f) offset=(%.4f %.4f %.4f) "
                "entry stacks=%d/%d",
                (unsigned)vr.frameCount,
                vr.anchorPose.position.x, vr.anchorPose.position.y, vr.anchorPose.position.z,
                vr.anchorPose.orientation.x, vr.anchorPose.orientation.y,
                vr.anchorPose.orientation.z, vr.anchorPose.orientation.w,
                vr.worldOffset.x, vr.worldOffset.y, vr.worldOffset.z,
                (int)savedModelDepth, (int)savedProjectionDepth);
    }

#ifndef HW_VR_GL4ES
    /* PC VR 0.26: one shadow map per frame, shared by both eyes, from the
       ships around what the view is looking at */
    if (vrSettings[VR_SET_LIGHTING] >= 2 && gameIsRunning && mrCamera != NULL
        && !smSensorsActive && !vrCinemaActive())
    {
        real32 const center[3] = {mrCamera->lookatpoint.x, mrCamera->lookatpoint.y,
                                  mrCamera->lookatpoint.z};
        real32 dx = mrCamera->eyeposition.x - center[0];
        real32 dy = mrCamera->eyeposition.y - center[1];
        real32 dz = mrCamera->eyeposition.z - center[2];
        real32 radius = sqrtf(dx * dx + dy * dy + dz * dz) * 1.5f;

        radius = radius < 1500.0f ? 1500.0f : (radius > 40000.0f ? 40000.0f : radius);
        vrShadowRender(center, radius);
    }
    else
    {
        vrShadowSkip();
    }
#endif

    for (eye = 0; eye < VR_EYE_COUNT; eye++)
    {
        XrSwapchainImageAcquireInfo acquireInfo;
        XrSwapchainImageWaitInfo waitInfo;
        XrSwapchainImageReleaseInfo releaseInfo;
        uint32_t imageIndex = 0;

        memset(&acquireInfo, 0, sizeof(acquireInfo));
        acquireInfo.type = XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO;
        memset(&waitInfo, 0, sizeof(waitInfo));
        waitInfo.type = XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO;
        waitInfo.timeout = XR_INFINITE_DURATION;
        memset(&releaseInfo, 0, sizeof(releaseInfo));
        releaseInfo.type = XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO;

        if (XR_FAILED(xrAcquireSwapchainImage(vr.eyeSwapchain[eye], &acquireInfo, &imageIndex))
            || XR_FAILED(xrWaitSwapchainImage(vr.eyeSwapchain[eye], &waitInfo)))
        {
            glViewport(savedViewport[0], savedViewport[1], savedViewport[2], savedViewport[3]);
            if (hadScissor) glEnable(GL_SCISSOR_TEST);
            memcpy((void*)&rndCameraMatrix, savedCameraMatrix, sizeof(savedCameraMatrix));
            memcpy((void*)&rndProjectionMatrix, savedProjectionMatrix, sizeof(savedProjectionMatrix));
            return FALSE;
        }

        /* eye view = inverse(eye pose) * anchor pose: identity when the
           head sits exactly where the world was anchored */
        vrPoseToViewMatrix(views[eye].pose, vr.worldScale, eyeView);
        vrMatMul(eyeView, anchorModel, vr.eyeViewMatrix);
        vr.eyeFov = views[eye].fov;
        vr.debugEye = (sdword)eye;
        if (vr.frameCount % VR_DEBUG_INTERVAL == 1)
        {
            SDL_Log("VRDBG EYE frame=%u eye=%u pos=(%.4f %.4f %.4f) "
                    "q=(%.4f %.4f %.4f %.4f) relT=(%.2f %.2f %.2f) det=%.5f",
                    (unsigned)vr.frameCount, (unsigned)eye,
                    views[eye].pose.position.x, views[eye].pose.position.y,
                    views[eye].pose.position.z, views[eye].pose.orientation.x,
                    views[eye].pose.orientation.y, views[eye].pose.orientation.z,
                    views[eye].pose.orientation.w, vr.eyeViewMatrix[12],
                    vr.eyeViewMatrix[13], vr.eyeViewMatrix[14],
                    vrDebugRotationDeterminant(vr.eyeViewMatrix));
        }

#ifndef HW_VR_GL4ES
        if (vr.eyeDirect)
        {
            /* the resolve target is always this frame's swapchain image */
            vr.rawBindFramebuffer(VR_GL_FRAMEBUFFER, vr.eyeFbo[eye]);
            vr.rawFramebufferTexture2D(VR_GL_FRAMEBUFFER, VR_GL_COLOR_ATTACHMENT0,
                                       GL_TEXTURE_2D, vr.eyeImages[eye][imageIndex].image, 0);
            if (vr.eyeSamples > 1)
            {
                vr.rawBindFramebuffer(VR_GL_FRAMEBUFFER, vr.eyeMsaaFbo[eye]);
                /* on by default in GL; set anyway so nothing upstream can
                   quietly turn the anti-aliasing off */
                glEnable(0x809D /* GL_MULTISAMPLE */);
            }
        }
#endif
        glViewport(0, 0, vr.eyeWidth, vr.eyeHeight);
        /* The game's own background colour, not black. The backdrop dome does
           not reach the poles, and on a flat screen the camera's declination
           clamp means nobody ever looks there - in VR the head can, and a
           black clear made the gap read as a hole punched in the sky. Filling
           it with the colour the game itself clears to leaves the tint of the
           nebula instead. */
        glClearColor((real32)colRed(universe.backgroundColor) / 255.0f,
                     (real32)colGreen(universe.backgroundColor) / 255.0f,
                     (real32)colBlue(universe.backgroundColor) / 255.0f, 1.0f);
        vrGlCheckpoint("before eye clear");
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        vrGlCheckpoint("eye clear");

        vr.eyeActive = TRUE;
#ifndef HW_VR_GL4ES
        vrLitEyeBegin();
#endif
        rndMainViewRenderFunction(mrCamera);
        vrGlCheckpoint("main view");
#ifndef HW_VR_GL4ES
        /* PC VR 0.25: glow around the bright parts of the battle - before
           the pointers, rings and hands, which should stay crisp */
        if (vr.eyeDirect && vrSettings[VR_SET_BLOOM] > 0 && !smSensorsActive)
        {
            unsigned int target = vr.eyeFbo[eye];

            if (vr.eyeSamples > 1)
            {
                vr.rawBindFramebuffer(VR_GL_READ_FRAMEBUFFER, vr.eyeMsaaFbo[eye]);
                vr.rawBindFramebuffer(VR_GL_DRAW_FRAMEBUFFER, vr.eyeFbo[eye]);
                vr.rawBlitFramebuffer(0, 0, vr.eyeWidth, vr.eyeHeight,
                                      0, 0, vr.eyeWidth, vr.eyeHeight,
                                      VR_GL_COLOR_BUFFER_BIT, VR_GL_NEAREST);
                target = vr.eyeMsaaFbo[eye];
            }
            if (!vrBloomApply(vr.eyeImages[eye][imageIndex].image, vr.eyeWidth,
                              vr.eyeHeight, target, vrSettings[VR_SET_BLOOM]))
            {
                vr.rawBindFramebuffer(VR_GL_FRAMEBUFFER, target);
            }
        }
#endif
        vrGlCheckpoint("bloom");
        vrWorldDrawOverlays();                              //rays, rings, move disc
        vr.eyePose[eye] = views[eye].pose;
        vrDrawRoomOverlays(eye);                            //hands, floor, table rim
        vr.eyeActive = FALSE;
        vr.debugEye = -1;
#ifndef HW_VR_GL4ES
        if (vr.eyeDirect)
        {
            if (vr.eyeSamples > 1)
            {
                /* resolve the multisampled render into the swapchain image */
                vr.rawBindFramebuffer(VR_GL_READ_FRAMEBUFFER, vr.eyeMsaaFbo[eye]);
                vr.rawBindFramebuffer(VR_GL_DRAW_FRAMEBUFFER, vr.eyeFbo[eye]);
                vr.rawBlitFramebuffer(0, 0, vr.eyeWidth, vr.eyeHeight,
                                      0, 0, vr.eyeWidth, vr.eyeHeight,
                                      VR_GL_COLOR_BUFFER_BIT, VR_GL_NEAREST);
            }
            if (eye == 0)
            {
                vrMirrorCaptureEye(vr.eyeFbo[eye]);
            }
            /* already in the swapchain image; back to the window for the
               rest of the frame */
            vr.rawBindFramebuffer(VR_GL_FRAMEBUFFER, 0);
            glFlush();
        }
        else
#endif
        {
            glFlush();
            vrBlitEye(eye, imageIndex);
            if (eye == 0)
            {
                vrMirrorCaptureEye(0);
            }
        }
        xrReleaseSwapchainImage(vr.eyeSwapchain[eye], &releaseInfo);

        memset(&vr.projViews[eye], 0, sizeof(vr.projViews[eye]));
        vr.projViews[eye].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
        vr.projViews[eye].pose = views[eye].pose;
        vr.projViews[eye].fov = views[eye].fov;
        vr.projViews[eye].subImage.swapchain = vr.eyeSwapchain[eye];
        vr.projViews[eye].subImage.imageRect.extent.width = vr.eyeWidth;
        vr.projViews[eye].subImage.imageRect.extent.height = vr.eyeHeight;
    }
    vrMirrorPresent();

    {
        GLint endModelDepth = 0, endProjectionDepth = 0;

        glGetIntegerv(GL_MODELVIEW_STACK_DEPTH, &endModelDepth);
        glGetIntegerv(GL_PROJECTION_STACK_DEPTH, &endProjectionDepth);
        if (vr.frameCount % VR_DEBUG_INTERVAL == 1
            || endModelDepth != savedModelDepth || endProjectionDepth != savedProjectionDepth)
        {
            SDL_Log("VRDBG GL frame=%u eye-pass stacks before=%d/%d after=%d/%d "
                    "error=0x%x",
                    (unsigned)vr.frameCount, (int)savedModelDepth,
                    (int)savedProjectionDepth, (int)endModelDepth,
                    (int)endProjectionDepth, (unsigned)glGetError());
        }
    }

    /* The eye passes render through the game's global fixed-function
       context. Restore both actual GL state and the globals so no head pose
       can leak into the next mono frame copied to the wrist quad. */
    glMatrixMode(GL_PROJECTION);
    glLoadMatrixf(savedGlProjection);
    glMatrixMode(GL_MODELVIEW);
    glLoadMatrixf(savedGlModelView);
    glMatrixMode((GLenum)savedMatrixMode);
    glViewport(savedViewport[0], savedViewport[1], savedViewport[2], savedViewport[3]);
    if (hadScissor) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
    rndLightingEnable(hadLighting);
    rndTextureEnable(hadTexture);
    if (hadFog) glEnable(GL_FOG); else glDisable(GL_FOG);
    if (hadDepth) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
    if (hadBlend) glEnable(GL_BLEND); else glDisable(GL_BLEND);
    if (hadCull) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
    memcpy((void*)&rndCameraMatrix, savedCameraMatrix, sizeof(savedCameraMatrix));
    memcpy((void*)&rndProjectionMatrix, savedProjectionMatrix, sizeof(savedProjectionMatrix));

    memset(&vr.projLayer, 0, sizeof(vr.projLayer));
    vr.projLayer.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION;
    vr.projLayer.space = vr.space;
    vr.projLayer.viewCount = VR_EYE_COUNT;
    vr.projLayer.views = vr.projViews;
    return TRUE;
}

bool32 vrInit(sdword width, sdword height)
{
    sdword pass, kind;

    memset(&vr, 0, sizeof(vr));
    vr.width = width;
    vr.height = height;
    vr.quadWidth = VR_SCREEN_WIDTH;
    vr.worldScale = VR_WORLD_SCALE;
    vr.debugEye = -1;
    vr.selectGestureHand = -1;
    vr.contextGestureHand = -1;
    vr.attackGestureHand = -1;
    vr.boxHand = -1;
    vr.attackViaBack = FALSE;
    vr.lastGroup = -1;
    vr.ordersArmed = -1;
    vr.pointerHand = -1;
    vr.viewMode = VR_VIEW_TABLE;
    vr.tabletTab = VR_TAB_FLEET;
    vrTestInputInit();
    /* test aid (PC VR 0.28): HW_VR_TEST_TAB=<0-5> opens the tablet on that
       tab, with scripted input only */
    if (vrTest.active && getenv("HW_VR_TEST_TAB") != NULL)
    {
        sdword tab = atoi(getenv("HW_VR_TEST_TAB"));

        if (tab >= 0 && tab < VR_TAB_COUNT)
        {
            vr.tabletTab = tab;
            vr.tabletTabChosen = TRUE;
        }
    }
    vrCardInit();
    vrSettingsLoad();
    for (pass = 0; pass < 3; pass++)
    {
        vr.debugPassFrame[pass] = (udword)-1;
        for (kind = 0; kind < 2; kind++)
        {
            vr.debugObjectFrame[pass][kind] = (udword)-1;
        }
    }
    vr.state = XR_SESSION_STATE_UNKNOWN;

    if (!vrLoadRawGles() || !vrInitLoader() || !vrCreateInstance() || !vrCreateSession())
    {
        vrShutdown();
        return FALSE;
    }

    /* Between the session and the first swapchain: it decides the format
       every swapchain is then created with. */
    vrConfigureColorSpace();

    if (!vrCreateSwapchain() || !vrCreateActions())
    {
        vrShutdown();
        return FALSE;
    }

    /* The floor, for the ring drawn under the player. Optional: a runtime
       without a stage space just doesn't get one. */
    {
        XrReferenceSpaceCreateInfo stageInfo;

        memset(&stageInfo, 0, sizeof(stageInfo));
        stageInfo.type = XR_TYPE_REFERENCE_SPACE_CREATE_INFO;
        stageInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE;
        stageInfo.poseInReferenceSpace.orientation.w = 1.0f;
        if (XR_FAILED(xrCreateReferenceSpace(vr.session, &stageInfo, &vr.stageSpace)))
        {
            vr.stageSpace = XR_NULL_HANDLE;
            SDL_Log("VR: no stage space - floor ring off");
        }
    }

    vr.active = TRUE;
    SDL_Log("VR: OpenXR initialized");
    return TRUE;
}

bool32 vrActive(void)
{
    return vr.active;
}

static Uint32 vrTestAwayUntilMs = 0;

static void vrHandleSessionState(XrEventDataSessionStateChanged const* event)
{
    XrSessionBeginInfo beginInfo;

    if (vr.state == XR_SESSION_STATE_FOCUSED
        && event->state != XR_SESSION_STATE_FOCUSED)
    {
        vrReleaseInputCapture();
        vr.awayPause = TRUE;                /* PC VR 0.36: see vrAwayPauseTick */
    }
    vr.state = event->state;
    SDL_Log("VR: session state -> %d", (int)event->state);
    switch (event->state)
    {
        case XR_SESSION_STATE_READY:
            memset(&beginInfo, 0, sizeof(beginInfo));
            beginInfo.type = XR_TYPE_SESSION_BEGIN_INFO;
            beginInfo.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
            if (XR_SUCCEEDED(xrBeginSession(vr.session, &beginInfo)))
            {
                vr.sessionRunning = TRUE;
                SDL_Log("VR: session running");
            }
            break;
        case XR_SESSION_STATE_FOCUSED:
            /* User (re)entered the app - put the screen in front of them,
               including an open manager's panel */
            vr.quadPlaced = FALSE;
            vr.managerPlaced = FALSE;
            vr.managerFollowing = FALSE;
            vr.hudPlaced = FALSE;
            break;
        case XR_SESSION_STATE_STOPPING:
            xrEndSession(vr.session);
            vr.sessionRunning = FALSE;
            SDL_Log("VR: session stopped");
            break;
        case XR_SESSION_STATE_LOSS_PENDING:
        case XR_SESSION_STATE_EXITING:
            vr.sessionRunning = FALSE;
            vr.active = FALSE;
            break;
        default:
            break;
    }
}

/* Test aid (PC VR 0.36): "do away <seconds>" in the input script acts out the
   dashboard opening and closing again. */
static void vrTestAwayTick(void)
{
    XrEventDataSessionStateChanged event;

    if (!vrTest.active || (vrTest.awaySeconds <= 0.0f && vrTestAwayUntilMs == 0))
    {
        return;
    }
    memset(&event, 0, sizeof(event));
    if (vrTest.awaySeconds > 0.0f && vr.state == XR_SESSION_STATE_FOCUSED)
    {
        vrTestAwayUntilMs = SDL_GetTicks() + (Uint32)(vrTest.awaySeconds * 1000.0f);
        vrTest.awaySeconds = 0.0f;
        event.state = XR_SESSION_STATE_VISIBLE;
        vrHandleSessionState(&event);
    }
    else if (vrTestAwayUntilMs != 0 && (sdword)(SDL_GetTicks() - vrTestAwayUntilMs) > 0)
    {
        vrTestAwayUntilMs = 0;
        event.state = XR_SESSION_STATE_FOCUSED;
        vrHandleSessionState(&event);
    }
}

/* Which controller layout the runtime matched, per hand. The first thing
   to look at in a log when a button does nothing. */
static void vrLogInteractionProfiles(void)
{
    uword hand;

    for (hand = 0; hand < VR_HAND_COUNT; hand++)
    {
        XrInteractionProfileState state;
        char name[XR_MAX_PATH_LENGTH];
        uint32_t length = 0;

        memset(&state, 0, sizeof(state));
        state.type = XR_TYPE_INTERACTION_PROFILE_STATE;
        if (XR_FAILED(xrGetCurrentInteractionProfile(vr.session, vr.handPath[hand], &state)))
        {
            SDL_Log("VR: %s hand: interaction profile unavailable",
                    hand == VR_HAND_LEFT ? "left" : "right");
            continue;
        }
        if (state.interactionProfile == XR_NULL_PATH)
        {
            SDL_Log("VR: %s hand: no controller bound",
                    hand == VR_HAND_LEFT ? "left" : "right");
            continue;
        }
        name[0] = '\0';
        xrPathToString(vr.instance, state.interactionProfile, sizeof(name), &length, name);
        SDL_Log("VR: %s hand: controller profile %s",
                hand == VR_HAND_LEFT ? "left" : "right", name);
    }
}

/* PC VR 0.36: with the SteamVR dashboard open or the headset off, input
   stops but the battle used to carry on without the player. Pause it, as
   soon as the game allows, and leave it paused: coming back to a fight
   already moving is worse than one button. Coming back before it could be
   paused (a cutscene) drops the request. */
static void vrAwayPauseTick(void)
{
    bool32 was = universePause;

    if (!vr.awayPause)
    {
        return;
    }
    if (vr.state == XR_SESSION_STATE_FOCUSED || !gameIsRunning)
    {
        vr.awayPause = FALSE;
        return;
    }
    if (vrWorldPauseAway())
    {
        vr.awayPause = FALSE;
        SDL_Log("VR: player away (session state %d) - %s", (int)vr.state,
                was ? "already paused" : "paused the game");
    }
}

static void vrPollEvents(void)
{
    XrEventDataBuffer event;

    for (;;)
    {
        memset(&event, 0, sizeof(event));
        event.type = XR_TYPE_EVENT_DATA_BUFFER;
        if (xrPollEvent(vr.instance, &event) != XR_SUCCESS)
        {
            break;
        }
        switch (event.type)
        {
            case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED:
                vrHandleSessionState((XrEventDataSessionStateChanged const*)&event);
                break;
            case XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING:
                /* Tracking space recentered (headset donned, Meta-button
                   recenter, ...) - the old anchor is meaningless now */
                vr.quadPlaced = FALSE;
                vr.managerPlaced = FALSE;
                vr.managerFollowing = FALSE;
                vr.hudPlaced = FALSE;
                vr.viewPlaced = FALSE;
                SDL_Log("VR: reference space changed, re-anchoring");
                break;
            case XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED:
                vrLogInteractionProfiles();
                vrBind.dirty = TRUE;
                break;
            case XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING:
                vr.sessionRunning = FALSE;
                vr.active = FALSE;
                break;
            default:
                break;
        }
    }
}

/*-----------------------------------------------------------------------------
    Copy the finished frame (window framebuffer, pre-swap) into the
    acquired swapchain texture.
----------------------------------------------------------------------------*/
static void vrCopyFrame(uint32_t imageIndex)
{
    unsigned int error;

    /* Blit rather than glCopyTexSubImage2D: the window surface (RGBX) and
       the swapchain texture (RGBA8) are not copy-compatible under ES rules.
       No Y-flip: the compositor samples GL swapchain textures with the
       usual GL orientation. */
    GLboolean const hadScissor = glIsEnabled(GL_SCISSOR_TEST);

    if (vr.blitFbo == 0)
    {
        vr.rawGenFramebuffers(1, &vr.blitFbo);
    }
    /* same reason as vrCardRender: a leftover scissor would crop the HUD */
    glDisable(GL_SCISSOR_TEST);
    /* PC VR 0.17: drop errors the game's own rendering left behind (a full
       mono render during cutscenes leaves some), so only the blit's count */
    {
        sdword drain;

        for (drain = 0; drain < 16 && vr.rawGetError() != 0; drain++)
        {
        }
    }
    vr.rawBindFramebuffer(VR_GL_DRAW_FRAMEBUFFER, vr.blitFbo);
    vr.rawFramebufferTexture2D(VR_GL_DRAW_FRAMEBUFFER, VR_GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, vr.images[imageIndex].image, 0);
    vr.rawBindFramebuffer(VR_GL_READ_FRAMEBUFFER, 0);
    vr.rawBlitFramebuffer(0, 0, vr.width, vr.height,
                          0, 0, vr.width, vr.height,
                          VR_GL_COLOR_BUFFER_BIT, VR_GL_NEAREST);
    error = vr.rawGetError();
    vr.rawBindFramebuffer(VR_GL_DRAW_FRAMEBUFFER, 0);
    vrMirrorCaptureHud();
    if (hadScissor)
    {
        glEnable(GL_SCISSOR_TEST);
    }

    if (error != 0 && vr.errorsLogged < 8)
    {
        vr.errorsLogged++;
        SDL_Log("VR: frame blit GL error 0x%x (tex %u, %dx%d)",
                error, vr.images[imageIndex].image, (int)vr.width, (int)vr.height);
    }
}

static void vrFrameInner(void)
{
    XrFrameState frameState;
    XrFrameWaitInfo waitInfo;
    XrFrameBeginInfo beginInfo;
    XrFrameEndInfo endInfo;
    XrCompositionLayerQuad quad;
    XrCompositionLayerQuad cardQuad[VR_CARD_COUNT];
    bool32 cardReady[VR_CARD_COUNT] = {FALSE, FALSE};
    XrCompositionLayerBaseHeader const* layers[2 + VR_CARD_COUNT];
    uint32_t layerCount = 0;
    bool32 managerQuadSubmitted = FALSE;

    if (!vr.active)
    {
        return;
    }

#ifdef __ANDROID__
    /* Take SIGSEGV back if the OpenXR runtime or SDL has claimed it. Done
       here because a crash handler that has been silently displaced reports
       nothing, which is exactly how a whole debugging session was lost. */
    mainCrashHandlerKeep();
#endif

    vrPollEvents();
    vrTestAwayTick();
    vrAwayPauseTick();
    if (!vr.sessionRunning)
    {
        return;
    }
    /* PC VR 0.18: note any change to the desktop window - the frames are
       copied out of it, so a resize, minimise or cover is worth a log line */
    {
        int w = 0, h = 0;
        Uint32 flags = SDL_GetWindowFlags(sdlwindow)
                     & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN | SDL_WINDOW_MAXIMIZED
                        | SDL_WINDOW_INPUT_FOCUS | SDL_WINDOW_FULLSCREEN);

        SDL_GL_GetDrawableSize(sdlwindow, &w, &h);
        if (w != vr.winLogW || h != vr.winLogH || flags != vr.winLogFlags)
        {
            SDL_Log("VR: window %dx%d (frames copied as %dx%d) minimized=%d hidden=%d "
                    "maximized=%d focus=%d fullscreen=%d",
                    w, h, (int)vr.width, (int)vr.height,
                    (flags & SDL_WINDOW_MINIMIZED) != 0, (flags & SDL_WINDOW_HIDDEN) != 0,
                    (flags & SDL_WINDOW_MAXIMIZED) != 0, (flags & SDL_WINDOW_INPUT_FOCUS) != 0,
                    (flags & SDL_WINDOW_FULLSCREEN) != 0);
            vr.winLogW = w;
            vr.winLogH = h;
            vr.winLogFlags = flags;
        }
    }

    memset(&waitInfo, 0, sizeof(waitInfo));
    waitInfo.type = XR_TYPE_FRAME_WAIT_INFO;
    memset(&frameState, 0, sizeof(frameState));
    frameState.type = XR_TYPE_FRAME_STATE;
    {
        Uint64 waitStart = SDL_GetPerformanceCounter();
        XrResult waited = xrWaitFrame(vr.session, &waitInfo, &frameState);

        if (XR_FAILED(waited))
        {
            return;
        }
        vrPerfFrame(waitStart, SDL_GetPerformanceCounter(), frameState.predictedDisplayPeriod);
    }
    /* PC VR 0.24: frame timing for the optional readout */
    {
        Uint64 now = SDL_GetPerformanceCounter();

        if (vr.fpsLastCounter != 0)
        {
            real32 ms = (real32)((double)(now - vr.fpsLastCounter) * 1000.0
                                 / (double)SDL_GetPerformanceFrequency());

            vr.fpsFrameMs = vr.fpsFrameMs <= 0.0f ? ms : vr.fpsFrameMs * 0.92f + ms * 0.08f;
        }
        vr.fpsLastCounter = now;
        if (frameState.predictedDisplayPeriod > 0)
        {
            vr.fpsTargetHz = (real32)(1.0e9 / (double)frameState.predictedDisplayPeriod);
        }
    }

    memset(&beginInfo, 0, sizeof(beginInfo));
    beginInfo.type = XR_TYPE_FRAME_BEGIN_INFO;
    if (XR_FAILED(xrBeginFrame(vr.session, &beginInfo)))
    {
        return;
    }

    if (frameState.shouldRender)
    {
        XrSwapchainImageAcquireInfo acquireInfo;
        XrSwapchainImageWaitInfo imageWaitInfo;
        XrSwapchainImageReleaseInfo releaseInfo;
        uint32_t imageIndex = 0;

        /* capture the pure game camera matrix (the eye passes overwrite
           rndCameraMatrix later) and refresh the LOCAL->world transforms */
        {
            XrPosef anchor;
            real32 scale;
            real32 anchorPos[3], anchorQuat[4];
            bool32 was = vr.worldInteractive;

            /* A battle starts on the table in front of the player; leaving
               the game forgets the placement so the next one does too. */
            if (!gameIsRunning)
            {
                vr.viewPlaced = FALSE;
            }
            else if (!vr.viewPlaced && mrCamera != NULL)
            {
                vrViewPlace(frameState.predictedDisplayTime, vr.viewMode, TRUE);
            }
            vrViewAnchor(&anchor, &scale, frameState.predictedDisplayTime);
            vr.worldScale = scale;
            vr.frameAnchor = anchor;
            anchorPos[0] = anchor.position.x;
            anchorPos[1] = anchor.position.y;
            anchorPos[2] = anchor.position.z;
            anchorQuat[0] = anchor.orientation.x;
            anchorQuat[1] = anchor.orientation.y;
            anchorQuat[2] = anchor.orientation.z;
            anchorQuat[3] = anchor.orientation.w;

            vr.worldInteractive = vrWorldFrameBegin(anchorPos, anchorQuat, vr.worldScale);
            if (vr.worldInteractive != was)
            {
                SDL_Log("VR: world interactive -> %d", (int)vr.worldInteractive);
            }
        }

        vrUpdateScreenPose(frameState.predictedDisplayTime);
        vrUpdateInput(frameState.predictedDisplayTime);
        vrUpdateCardPoses(frameState.predictedDisplayTime);
        vrDrawManagerBorder();
        vrKeysDraw();
        vrDrawPausedBanner();
        vrDrawNoticeBanner();
        vrDrawWelcomeCard();
        vrDrawPanelReticle();

        memset(&acquireInfo, 0, sizeof(acquireInfo));
        acquireInfo.type = XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO;
        memset(&imageWaitInfo, 0, sizeof(imageWaitInfo));
        imageWaitInfo.type = XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO;
        imageWaitInfo.timeout = XR_INFINITE_DURATION;
        memset(&releaseInfo, 0, sizeof(releaseInfo));
        releaseInfo.type = XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO;

        if (XR_SUCCEEDED(xrAcquireSwapchainImage(vr.swapchain, &acquireInfo, &imageIndex))
            && XR_SUCCEEDED(xrWaitSwapchainImage(vr.swapchain, &imageWaitInfo)))
        {
            vrTestDumpFrame();
            vrCopyFrame(imageIndex);
            xrReleaseSwapchainImage(vr.swapchain, &releaseInfo);

            /* Cards scribble their layout into the framebuffer, so they must
               come after the game frame has been copied out of it and before
               the eye passes clear it. */
            {
                sdword card;

                for (card = 0; card < VR_CARD_COUNT; card++)
                {
                    cardReady[card] = vrCardSubmit(card, &cardQuad[card]);
                }
            }

            /* stereo world behind the UI screen (in-game only; the window
               framebuffer is reused per eye, which is why the quad blit
               above must happen first) */
            /* test aid: HW_VR_TEST_EYE_EVERY=n draws the eyes only every
               nth frame, so the simulated game runs faster on the software
               renderer (scripted input only) */
            static sdword testEyeEvery = -1;

            if (testEyeEvery < 0)
            {
                char const* every = getenv("HW_VR_TEST_EYE_EVERY");

                testEyeEvery = (vrTest.active && every != NULL) ? atoi(every) : 1;
                testEyeEvery = testEyeEvery < 1 ? 1 : testEyeEvery;
            }
            {
                bool32 eyesDrawn = FALSE;

                /* PC VR 0.33.3: timed only when the eyes are actually drawn,
                   so cutscenes don't pull the PERF average down */
                if (!vrCinemaActive()
                    && (testEyeEvery == 1 || vr.frameCount % (udword)testEyeEvery == 0))
                {
                    vrPerfGpuBegin();
                    eyesDrawn = vrRenderEyes(frameState.predictedDisplayTime);
                    vrPerfGpuEnd();
                }
                if (eyesDrawn)
                {
                    layers[layerCount++] = (XrCompositionLayerBaseHeader const*)&vr.projLayer;
                }
            }

            /* While a manager is open the quad IS the manager screen, so it
               is submitted only with a pose this frame validated as
               submittable - never at a stale wrist pose. */
            {
                bool32 managerOpen = vr.worldInteractive && vrWorldManagerActive();
                /* The keyboard is drawn into this quad, so a panel toggled off
                   in game would hide the very thing the player is typing on. */
                bool32 showQuad = vrCinemaActive() ? vr.cinemaPlaced
                                : managerOpen
                                ? vr.managerPoseValid
                                : !(vr.worldInteractive && vr.panelHidden
                                    && !vrKeysActive());
                bool32 seeThrough = vrHudTransparent();

                if (seeThrough != vr.hudLoggedSeeThrough || vr.frameCount % 600 == 1)
                {
                    vr.hudLoggedSeeThrough = seeThrough;
                    SDL_Log("VR: HUD see-through=%d (world=%d manager=%s briefing=%d hidden=%d)",
                            (int)seeThrough, (int)vr.worldInteractive,
                            vrWorldManagerName(), (int)vrWorldSensorsBriefing(),
                            (int)vr.panelHidden);
                }

                if (showQuad && vrPoseSubmittable(&vr.quadPose))
                {
                    memset(&quad, 0, sizeof(quad));
                    quad.type = XR_TYPE_COMPOSITION_LAYER_QUAD;
                    quad.space = vr.space;
                    quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                    if (seeThrough)
                    {
                        /* the cleared view has alpha 0 and the interface
                           over it is effectively premultiplied (drawn with
                           ordinary blending onto transparent black) */
                        quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                    }
                    quad.subImage.swapchain = vr.swapchain;
                    quad.subImage.imageRect.extent.width = vr.width;
                    quad.subImage.imageRect.extent.height = vr.height;
                    quad.pose = vr.quadPose;
                    quad.size.width = vr.quadWidth;
                    quad.size.height = vrQuadHeightFor(vr.quadWidth);
                    layers[layerCount++] = (XrCompositionLayerBaseHeader const*)&quad;
                    managerQuadSubmitted = managerOpen;
                }
            }

            {
                sdword card;

                for (card = 0; card < VR_CARD_COUNT; card++)
                {
                    if (cardReady[card])
                    {
                        layers[layerCount++] =
                            (XrCompositionLayerBaseHeader const*)&cardQuad[card];
                    }
                }
            }
        }
    }

    memset(&endInfo, 0, sizeof(endInfo));
    endInfo.type = XR_TYPE_FRAME_END_INFO;
    endInfo.displayTime = frameState.predictedDisplayTime;
    endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    endInfo.layerCount = layerCount;
    endInfo.layers = layers;
    {
        XrResult result = xrEndFrame(vr.session, &endInfo);

        if (XR_FAILED(result))
        {
            if (vr.errorsLogged < 8)
            {
                vr.errorsLogged++;
                vrLogResult("xrEndFrame", result);
            }
            if (managerQuadSubmitted)
            {
                /* the compositor rejected the frame the manager panel was
                   in: keep presentation pending so input stays escapable */
                SDL_Log("VR: manager '%s' frame rejected, pose=(%.2f %.2f %.2f) "
                        "q=(%.4f %.4f %.4f %.4f) width=%.2f layers=%u",
                        vrWorldManagerName(), vr.quadPose.position.x,
                        vr.quadPose.position.y, vr.quadPose.position.z,
                        vr.quadPose.orientation.x, vr.quadPose.orientation.y,
                        vr.quadPose.orientation.z, vr.quadPose.orientation.w,
                        vr.quadWidth, (unsigned)layerCount);
            }
        }
        else if (managerQuadSubmitted && vr.managerState != VR_MGR_VISIBLE)
        {
            SDL_Log("VR: manager '%s' panel visible after %u frames "
                    "(pose=(%.2f %.2f %.2f) width=%.2f) - input now modal",
                    vrWorldManagerName(), (unsigned)vr.managerFrames,
                    vr.quadPose.position.x, vr.quadPose.position.y,
                    vr.quadPose.position.z, vr.quadWidth);
            vr.managerState = VR_MGR_VISIBLE;
        }
    }

    vr.frameCount++;
    if (vr.frameCount % 3600 == 1)
    {
        SDL_Log("VR: frame %u, state %d, shouldRender %d, layers %u",
                (unsigned)vr.frameCount, (int)vr.state,
                (int)frameState.shouldRender, (unsigned)layerCount);
    }
}

void vrFrame(void)
{
    /* The game re-enters the render flush from inside our own frame: opening
       a manager runs rndClear(), and every rndFlush() in it lands back here
       while xrBeginFrame is still outstanding. Nested OpenXR frames break
       the frame sequence the compositor relies on, and the nested
       vrUpdateInput would re-fire the still-held button that opened the
       manager - recursing until the stack gives out. Drop inner calls. */
    if (vr.inFrame)
    {
        if (vr.reentryLogged < 8)
        {
            vr.reentryLogged++;
            SDL_Log("VR: dropped re-entrant vrFrame at frame %u (manager=%s)",
                    (unsigned)vr.frameCount, vrWorldManagerName());
        }
        return;
    }
    vr.inFrame = TRUE;
    vrFrameInner();
    vr.inFrame = FALSE;
}

void vrShutdown(void)
{
    uword i;

    if (vr.blitFbo != 0 && vr.rawDeleteFramebuffers != NULL)
    {
        vr.rawDeleteFramebuffers(1, &vr.blitFbo);
        vr.blitFbo = 0;
    }
    for (i = 0; i < VR_HAND_COUNT; i++)
    {
        if (vr.aimSpace[i] != XR_NULL_HANDLE)
        {
            xrDestroySpace(vr.aimSpace[i]);
        }
        if (vr.gripSpace[i] != XR_NULL_HANDLE)
        {
            xrDestroySpace(vr.gripSpace[i]);
        }
    }
    if (vr.actionSet != XR_NULL_HANDLE)
    {
        xrDestroyActionSet(vr.actionSet);
    }
    if (vr.swapchain != XR_NULL_HANDLE)
    {
        xrDestroySwapchain(vr.swapchain);
    }
#ifndef HW_VR_GL4ES
    vrDestroyEyeTargets();
#endif
    for (i = 0; i < VR_EYE_COUNT; i++)
    {
        if (vr.eyeSwapchain[i] != XR_NULL_HANDLE)
        {
            xrDestroySwapchain(vr.eyeSwapchain[i]);
        }
    }
    for (i = 0; i < VR_CARD_COUNT; i++)
    {
        if (vr.card[i].swapchain != XR_NULL_HANDLE)
        {
            xrDestroySwapchain(vr.card[i].swapchain);
        }
    }
    if (vr.viewSpace != XR_NULL_HANDLE)
    {
        xrDestroySpace(vr.viewSpace);
    }
    if (vr.stageSpace != XR_NULL_HANDLE)
    {
        xrDestroySpace(vr.stageSpace);
    }
    if (vr.space != XR_NULL_HANDLE)
    {
        xrDestroySpace(vr.space);
    }
    if (vr.session != XR_NULL_HANDLE)
    {
        xrDestroySession(vr.session);
    }
    if (vr.instance != XR_NULL_HANDLE)
    {
        xrDestroyInstance(vr.instance);
    }
    memset(&vr, 0, sizeof(vr));
}

#endif /* HW_ENABLE_VR */
