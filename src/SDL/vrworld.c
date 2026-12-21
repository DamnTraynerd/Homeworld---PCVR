/*=============================================================================
    Name    : vrworld.c
    Purpose : VR-native interaction with the game world (see vrworld.h).

    Coordinate pipeline: rendered geometry goes
        game world -> [game camera lookat] -> [anchor, scaled] -> LOCAL -> eye
    so a controller pose in LOCAL space maps into the game world through the
    inverses: world = lookat^-1 * anchor^-1 * (pose * VR_WORLD_SCALE).
    The pure lookat matrix is pushed in from rndMainViewRenderFunction via
    vrWorldCaptureGameCamera. Sampling rndCameraMatrix here instead does not
    work: ShipView and the sensors manager overwrite that global with their
    own cameras, and every full-screen manager clears mrRenderMainScreen so
    the mono main-view render - the only thing that refreshes it - stops.

    Created 24/07/2026
=============================================================================*/

#ifdef HW_ENABLE_VR

#include "Tweak.h"
#include "vrworld.h"
real32 vrViewSizeMetres(void);                  /* vr.c (PC VR 0.33.2) */
bool32 vrCinemaActive(void);                    /* vr.c */

#include <math.h>
#include <string.h>

#include "Alliance.h"
#include "Blobs.h"
#include "Camera.h"
#include "CameraCommand.h"
#include "ConsMgr.h"
#include "FastMath.h"
#include "LaunchMgr.h"
#include "ResearchGUI.h"
#include "Sensors.h"
#include "SoundEvent.h"
#include "SoundEventDefs.h"
#include "CommandDefs.h"
#include "CommandLayer.h"
#include "Formation.h"
#include "FormationDefs.h"
#include "Undo.h"
#include "CommandWrap.h"
#include "Dock.h"
#include "InfoOverlay.h"
#include "Matrix.h"
#include "ObjTypes.h"
#include "SinglePlayer.h"
#include "Ping.h"
#include "prim2d.h"
#include "prim3d.h"
#include "render.h"
#include <stdlib.h>
#include "Select.h"
#include "ProximitySensor.h"

extern real32 selShipHealthGreenFactor;
extern real32 selShipHealthYellowFactor;
extern color selShipHealthGreen, selShipHealthYellow, selShipHealthRed;
#include "ShipSelect.h"
#include "SpaceObj.h"
#include "Tactical.h"
#include "Tactics.h"
#include "TradeMgr.h"
#include "Tutor.h"
#include "Universe.h"
#include "Vector.h"
#include "mainrgn.h"
#include "GamePick.h"
#include "NIS.h"
#include "Options.h"

extern Camera *mrCamera;                                    //mainrgn.c
extern Camera smCamera;                                     //Sensors.c
extern bool32 gameIsRunning;                                //Globals.c

#define VRW_HAND_COUNT     2
#define VRW_PICK_MARGIN    1.25f    /* collision sphere inflation for picking */
#define VRW_PICK_MARGIN_MAX 150.0f  /* cap the margin so capitals stay fair */
/* The Mothership is the one hull where the collision sphere is a bad stand-in
   for the ship: it is long and thin, so the sphere containing it reaches far
   out into empty space on every side. That empty space is exactly where you
   work - docking, building, moving escorts around it - and aiming at a
   fighter parked alongside picks the Mothership instead. Both the ring that
   says "selected" and the sphere that decides what the ray hit are scaled by
   this, together, so the two never disagree about how big the ship is. */
#define VRW_MOTHERSHIP_SCALE 0.5f
#define VRW_PICK_TIE_ANGLE  0.004f  /* aims this close in angle count as equal */
#define VRW_PICK_STICKY_ANGLE 0.006f /* angular credit for the previous target */
/* PC VR 0.10 "sticky aim": small or distant ships were hard to hit, so the
   beam picks up anything within about 2.6 degrees. Ranking stays by angle,
   so the ship you point most directly at still wins over a nearby bigger
   one; only the reach of the cone grew. */
#define VRW_PICK_CONE_TAN  0.045f   /* default; the Laser snap setting changes it */
#define VRW_PICK_CONE_MAX  1500.0f  /* cap distant-target assistance */
#define VRW_SWEEP_CONE_TAN 0.070f   /* ~4 degree brush: sweeping paints over
                                       a group rather than threading between
                                       ships one aim-cone at a time */
#define VRW_SWEEP_MARGIN   1.60f    /* collision inflation while sweeping */
#define VRW_SWEEP_TRAIL    48       /* samples of the swept path to remember */
#define VRW_MAX_SWEEP_TARGETS 256   /* well under COMMAND_MAX_SHIPS: commit runs
                                       MakeShipMastersIncludeSlaves, which GROWS
                                       the list, so filling it here first would
                                       overflow the array */
#define VRW_RAY_LENGTH     100000.0f
#define VRW_POINTER_LENGTH 0.9f       /* PC VR 0.29: drawn pointer, metres */
#define VRW_CURSOR_MIN     400.0f   /* nearest the cursor may sit: 50 units is
                                       5cm of hologram, i.e. inside the hand */
/* PC VR 0.15.2: the periodic VRDBG dumps are opt-in (HW_VR_DEBUG=1); off,
   only the first frame's set is written, which keeps the log small */
#define VRW_DEBUG_INTERVAL (vrDebugInterval())

/* Freehand path drawing */
#define VRW_PATH_MAX_SAMPLES 64     /* raw swept points before decimation */
#define VRW_PATH_MAX_POINTS  192    /* curve points, evenly spaced by arc length */
#define VRW_PATH_SPLINE_STEPS 16    /* spline evaluations per raw segment */
#define VRW_PATH_SMOOTH_PASSES 2    /* [1 2 1] passes over the raw samples */
#define VRW_PATH_KNOT_MIN   0.001f  /* floor on knot spacing, guards a div0 */

/* How far ahead of the fleet the carrot rides, and why 10 seconds of travel:
   aishipFlyToPointAvoidingObjsFunc asks for a velocity of
   VELOCITY_SCALE_FACTOR (0.1) times the distance left, capped at the ship's
   maximum. Below ten seconds of travel that product is the cap, so the group
   throttles back in proportion to how close the target is. Ten seconds out is
   exactly where full speed is commanded. */
#define VRW_PATH_LEAD_SECONDS 10.0f
/* ...but never more than this fraction of the whole path, or a short curl
   would be flown as a straight line to a point past its own end. Shape wins
   over speed on a small stroke; on a long one the cap never binds. */
#define VRW_PATH_LEAD_MAX_FRAC 0.35f
#define VRW_PATH_LEAD_HULLS   3.0f  /* floor: clear of the group's own bulk */
#define VRW_PATH_SEARCH_LEADS 2.0f  /* forward window when projecting onto the curve */
#define VRW_PATH_REISSUE_FRAC 0.25f /* of the lead, before a fallback re-order */
#define VRW_PATH_STALL_TIME  20.0f  /* seconds of not moving before giving up */

/* Sensor blob shells in the hologram. Dimmer than the map's, because there
   they sit on a black screen and here they are drawn over a lit battle. */
#define VRW_SENSOR_BLOB_COLOR colRGB(90, 120, 220)
#define VRW_SENSOR_OPEN_MIN    20000.0f  /* sensor view opens at least this wide */
#define VRW_SENSOR_COVER_COLOR colRGB(70, 200, 110)  /* space your sensors cover */
#define VRW_SENSOR_COVER_SHELL colRGB(28, 78, 44)    /* its wire globe: dim (0.15) */
#define VRW_SENSOR_COVER_ALPHA 34                    /* its glow: a tint, not a lamp */
#define VRW_SENSOR_RESOURCE_COLOR colRGB(214, 150, 70)
#define VRW_PROX_RING_COLOR    colRGB(90, 220, 235)  /* Proximity Sensor range */
#define VRW_SENSOR_GLOW_ALPHA    110    /* additive, so this goes a long way */
#define VRW_SENSOR_GLOW_SEGMENTS 20
/* How much of the room the battlespace is scaled into when the sensor view
   comes up. Slightly less than arm's reach across, so the whole thing can be
   seen at once and still be leaned into. */
#define VRW_SENSOR_VIEW_METRES   1.6f
/* Camera distance as a multiple of the span. Above 1 so the far edge is
   inside the view rather than exactly on it. */
#define VRW_SENSOR_CAM_FACTOR    1.8f
/* The manual's legend, for the ship points */
#define VRW_SENSOR_OWN_COLOR     colRGB(60, 230, 90)
#define VRW_SENSOR_ALLY_COLOR    colRGB(230, 220, 70)
#define VRW_SENSOR_ENEMY_COLOR   colRGB(235, 60, 55)
#define VRW_SENSOR_SHIP_POINT    4.0f
#define VRW_SENSOR_ENEMY_MARK    1.3f    /* enemy diamond, multiples of a class glyph */
#define VRW_SENSOR_SEL_COLOR     colRGB(120, 255, 140)
#define VRW_SENSOR_SEL_RING      1.9f    /* multiples of a class glyph */
#define VRW_SENSOR_FLASH_PERIOD  0.28f   /* seconds per half cycle */
/* Class glyph size as a fraction of the view span, so it holds its apparent
   size however far the camera has been pulled back. */
#define VRW_GUARD_COLOR         colRGB(190, 150, 255)   /* PC VR 0.20: violet */
#define VRW_SENSOR_GLYPH_FRAC    0.0075f  /* PC VR 0.15: smaller (was 0.010) */
/* Camera range in the sensor view, as multiples of the span */
#define VRW_SENSOR_ZOOM_MIN      0.06f
#define VRW_SENSOR_ZOOM_MAX      3.0f
#define VRW_SENSOR_PING_MIN      2.2f    /* multiples of a class glyph */
#define VRW_SENSOR_PING_PULSE    1.35f

typedef struct {
    bool32  valid;
    vector  origin;                 /* game world units */
    vector  dir;                    /* unit direction   */
    SpaceObjRotImpTarg *hover;      /* object under this ray, if any */
    real32  hoverT;                 /* ray parameter of the hover hit */
    real32  limitT;                 /* draw clip (panel hit), 0 = none */
    /* Sensors map only. The map's unit of interest is the blob, not the
       ship: from outside one there is nothing else to point at, and the
       ships within are what the blob resolves into once the hand is inside
       it. hover carries the ship in that second case, as everywhere else. */
    blob   *hoverBlob;
    vrworldintent intent;
} vrwray;

static struct {
    bool32  worldValid;
    bool32  sensorsOverlay;         /* sensor representation in the hologram */
    real32  sensorDistance;         /* the sensor view owns the camera range */
    vector  sensorLookat;           /* ...and where it is aimed */
    vector  lookatBefore;           /* PC VR 0.16: where the view was */
    real32  camDistanceBefore;      /* main camera, restored on the way out */
    real32  camNearBefore;
    real32  camFarBefore;
    real32  scale;                  /* metres -> game units */
    real32  gameCam[16];            /* pure mono main-view camera matrix */
    bool32  gameCamValid;
    udword  gameCamAge;             /* frames since the last capture */
    real32  lookatInv[16];          /* inverse of the game camera lookat */
    real32  anchorInv[16];          /* inverse of the scaled anchor pose */
    real32  lookatFwd[16];          /* forward transforms (world -> LOCAL) */
    real32  anchorFwd[16];
    vrwray  ray[VRW_HAND_COUNT];

    /* sweep select */
    bool32  sweepActive;
    sdword  sweepHand;
    MaxSelection sweepPreview;
    vector  sweepTrail[VRW_SWEEP_TRAIL];    /* far edge of the brush, recent */
    sdword  sweepTrailCount;
    real32  sweepReach;                     /* how far down the ray to draw */

    /* PC VR 0.11: band box (select or attack), drawn from the eyes */
    bool32  boxActive;
    bool32  boxAttack;
    SpaceObjRotImpTarg* attackPreview;  /* what a tap of the attack button hits */
    void*   followShip;                 /* the ship a jump locked the view onto */
    real32  glideVel[2];                /* eased glide velocity, game units/s */
    bool32  glideInSensors;
    bool32  ordersRefused;              /* an order hit vrwOrdersBlocked */

    /* attack target sweep, during an order preview */
    bool32  targetSweepActive;
    bool32  targetSweepPainting;    /* the trigger is down: brush is live */
    sdword  targetSweepHand;
    MaxAnySelection targetSweep;

    /* move order */
    bool32  moveActive;
    sdword  moveHand;
    vector  moveDestination;        /* point on the ray at cursorDist */
    bool32  moveAimFresh;           /* PC VR 0.33.1: next aim point taken as is */
    void*   sensorEntry;            /* PC VR 0.33.1: focus entry the map last wrote */
    /* PC VR 0.10 move: the destination is where the beam meets the
       movement plane (through the selection), raised or lowered by
       moveHeight; on an object it snaps to the object instead */
    real32  movePlaneZ;
    real32  moveHeight;
    bool32  moveSnapped;
    /* PC VR 0.10 free look: the camera's focus point moved by gliding or
       jumping rather than by the focus stack. Ends by itself the moment the
       focus stack changes (the player or the game focuses on something). */
    bool32  freeLook;
    vector  freeLookat;
    vector  freeTarget;
    void*   freeEntry;
    void*   freeFirstShip;
    sdword  freeShipCount;
    real32  pickConeTan;            /* aim assist reach, tan of the half-angle */
    bool32  pickConeSet;
    real32  cursorDist;             /* depth along the ray, game units */
    bool32  cursorManual;           /* stick has overridden the auto depth */

    /* freehand path: raw stroke */
    bool32  pathDrawing;
    sdword  pathHand;
    vector  pathSample[VRW_PATH_MAX_SAMPLES];
    sdword  pathSampleCount;
    real32  pathMinSampleDist;      /* decimation threshold, game units */

    /* freehand path: the curve, resampled to even arc length so that
       "the point s units along" is one divide and one lerp */
    vector  pathPoint[VRW_PATH_MAX_POINTS];
    sdword  pathCount;
    real32  pathSpacing;            /* arc length between adjacent points */
    real32  pathLength;             /* arc length of the whole curve */

    /* freehand path: the follower */
    bool32  pathActive;
    MaxSelection pathSelection;
    real32  pathProgress;           /* arc length the fleet has reached */
    real32  pathLead;               /* how far ahead of that the carrot sits */
    real32  pathArrive;             /* centre this close to the end = done */
    vector  pathIssued;             /* destination the command layer was last given */
    bool32  pathSteering;           /* driving the command directly, not re-ordering */
    vector  pathStallWhere;         /* centre when the stall clock last reset */
    real32  pathStallSince;
    real32  pathLastUpdate;

    /* diagnostics */
    udword  debugFrame;
    vector  dbgLocalPos[VRW_HAND_COUNT];
    vector  dbgLocalDir[VRW_HAND_COUNT];
} vrw;

/*-----------------------------------------------------------------------------
    Small column-major matrix helpers (duplicating vr.c's private ones keeps
    this file free of OpenXR types).
----------------------------------------------------------------------------*/
static void vrwQuatToMat3(real32 const q[4], real32 R[9])   /* q = x,y,z,w */
{
    R[0] = 1.0f - 2.0f * (q[1] * q[1] + q[2] * q[2]);
    R[1] = 2.0f * (q[0] * q[1] - q[2] * q[3]);
    R[2] = 2.0f * (q[0] * q[2] + q[1] * q[3]);
    R[3] = 2.0f * (q[0] * q[1] + q[2] * q[3]);
    R[4] = 1.0f - 2.0f * (q[0] * q[0] + q[2] * q[2]);
    R[5] = 2.0f * (q[1] * q[2] - q[0] * q[3]);
    R[6] = 2.0f * (q[0] * q[2] - q[1] * q[3]);
    R[7] = 2.0f * (q[1] * q[2] + q[0] * q[3]);
    R[8] = 1.0f - 2.0f * (q[0] * q[0] + q[1] * q[1]);
}

/* inverse of a rigid transform given rotation R (row-major 3x3) and
   translation t, written as a column-major 4x4 */
static void vrwRigidInverse(real32 const R[9], real32 const t[3], real32 out[16])
{
    sdword r, c;

    for (c = 0; c < 3; c++)
    {
        for (r = 0; r < 3; r++)
        {
            out[c * 4 + r] = R[c * 3 + r];                  /* R^T: element (r,c) = R[c][r] */
        }
        out[c * 4 + 3] = 0.0f;
    }
    for (r = 0; r < 3; r++)
    {
        /* -(R^T t): note the transposed indexing, k*3+r */
        out[12 + r] = -(R[0 * 3 + r] * t[0] + R[1 * 3 + r] * t[1] + R[2 * 3 + r] * t[2]);
    }
    out[15] = 1.0f;
}

static void vrwTransformPoint(real32 const m[16], vector const* in, vector* out)
{
    out->x = m[0] * in->x + m[4] * in->y + m[8]  * in->z + m[12];
    out->y = m[1] * in->x + m[5] * in->y + m[9]  * in->z + m[13];
    out->z = m[2] * in->x + m[6] * in->y + m[10] * in->z + m[14];
}

static void vrwTransformDir(real32 const m[16], vector const* in, vector* out)
{
    out->x = m[0] * in->x + m[4] * in->y + m[8]  * in->z;
    out->y = m[1] * in->x + m[5] * in->y + m[9]  * in->z;
    out->z = m[2] * in->x + m[6] * in->y + m[10] * in->z;
}

/* also rejects NaN: neither comparison holds for it */
static bool32 vrwFinite(real32 v)
{
    return v > -1.0e18f && v < 1.0e18f;
}

static void vrwPathFollow(void);
static real32 vrwDistance(vector const* a, vector const* b);
static bool32 vrwOrdersBlocked(void);
static bool32 vrwOrdersLocked(void);
static void vrwSelectionVoice(void);
static bool32 vrwPlayerShipSelectable(SpaceObjRotImpTarg const* obj);

/* Place the move cursor on a hand's ray at the current depth. Shared so the
   destination is consistent whether the ray moved or the depth did. */
static void vrwSensorsFleetCentre(vector* out);   /* PC VR 0.33.1, below */
static void vrwCameraTouched(sdword flags);

static void vrwMoveRecompute(sdword hand)
{
    vrwray const* ray = &vrw.ray[hand];
    real32 t;

    if (!ray->valid)
    {
        return;
    }
    /* On an object: the order goes to it, so the ghost sits on it. Not while
       drawing a path - a curve that snapped to passing ships would kink. */
    vrw.moveSnapped = FALSE;
    /* PC VR 0.32: the move tool never locks onto ships - the destination is
       always where the beam meets the movement plane. (The laser still
       snaps for picking.) */
    if (FALSE && !vrw.pathDrawing && ray->hover != NULL && !(ray->hover->flags & SOF_Dead))
    {
        /* Only when the beam is genuinely on the object - through its
           actual hull, not the aim-assist cone that helps pick small ships.
           In the playtest build a move aimed past the Mothership kept
           snapping to it, because its picking sphere is enormous. */
        vector toObj;
        real32 along, missSqr, hull;

        vecSub(toObj, ray->hover->collInfo.collPosition, ray->origin);
        along = vecDotProduct(toObj, ray->dir);
        missSqr = vecMagnitudeSquared(toObj) - along * along;
        hull = ray->hover->staticinfo->staticheader.staticCollInfo.collspheresize * 0.8f;
        if (along > 0.0f && missSqr < hull * hull)
        {
            vrw.moveDestination = ray->hover->collInfo.collPosition;
            vrw.moveSnapped = TRUE;
            return;
        }
    }
    /* Where the beam meets the movement plane, as on the desktop's movement
       disc, then lifted by the height the stick has dialled in. A beam
       nearly level with the plane, or pointing away from it, keeps the last
       good point rather than flinging the destination across the map. */
    if (ray->dir.z > 1e-4f || ray->dir.z < -1e-4f)
    {
        t = (vrw.movePlaneZ - ray->origin.z) / ray->dir.z;
        if (t > 0.0f && t < VRW_RAY_LENGTH)
        {
            real32 x = ray->origin.x + ray->dir.x * t;
            real32 y = ray->origin.y + ray->dir.y * t;
            real32 steep = ray->dir.z < 0.0f ? -ray->dir.z : ray->dir.z;
            real32 follow;

            /* PC VR 0.33.1: on the sensor map, keep the point on the map -
               within the area the view can show around the fleet - so a
               beam skimming the plane can't send it off past the edge */
            if (vrw.sensorsOverlay)
            {
                vector centre;
                real32 reach = vrWorldSensorsSpan() * 1.05f, dx, dy, d;

                vrwSensorsFleetCentre(&centre);
                dx = x - centre.x;
                dy = y - centre.y;
                d = fsqrt(dx * dx + dy * dy);
                if (d > reach && d > 0.0f)
                {
                    x = centre.x + dx * reach / d;
                    y = centre.y + dy * reach / d;
                }
            }
            /* ... and when the beam meets the plane at a shallow angle
               (under about 15 degrees), where a tiny wrist movement moves
               the point a long way, it follows the beam more slowly - the
               shallower, the steadier. Steep aims respond at once. */
            follow = steep >= 0.26f ? 1.0f : (steep / 0.26f > 0.12f ? steep / 0.26f : 0.12f);
            if (vrw.moveAimFresh || vrw.moveSnapped)
            {
                follow = 1.0f;
                vrw.moveAimFresh = FALSE;
            }
            vrw.moveDestination.x += (x - vrw.moveDestination.x) * follow;
            vrw.moveDestination.y += (y - vrw.moveDestination.y) * follow;
            {
                real32 ox = vrw.moveDestination.x - ray->origin.x;
                real32 oy = vrw.moveDestination.y - ray->origin.y;
                real32 oz = vrw.movePlaneZ - ray->origin.z;

                vrw.cursorDist = fsqrt(ox * ox + oy * oy + oz * oz);
            }
        }
    }
    vrw.moveDestination.z = vrw.movePlaneZ + vrw.moveHeight;
}

void vrWorldCaptureGameCamera(real32 const view[16])
{
    memcpy(vrw.gameCam, view, sizeof(vrw.gameCam));
    vrw.gameCamValid = TRUE;
    vrw.gameCamAge = 0;
}

udword vrWorldGameCameraAge(void)
{
    return vrw.gameCamValid ? vrw.gameCamAge : (udword)-1;
}

/* Defined below, used by the sensor view's per-frame camera hold above them.
   Without these the uses would compile as implicit non-static declarations
   and then clash with the real definitions. */
static Camera* vrwActualCamera(void);
static Camera* vrwRememberCamera(void);
static void vrwKeepHeadingBegin(void);       /* PC VR 0.33.1, below */
static void vrwKeepHeadingEnd(void);
#define VRW_KEEP_HEADING(statement) \
    do { vrwKeepHeadingBegin(); statement; vrwKeepHeadingEnd(); } while (0)

void vrWorldSetAimAssist(real32 coneTan)
{
    vrw.pickConeTan = coneTan >= 0.0f ? coneTan : 0.0f;
    vrw.pickConeSet = TRUE;
}

bool32 vrWorldFrameBegin(real32 const anchorPos[3], real32 const anchorQuat[4], real32 scale)
{
    real32 R[9], t[3];
    real32 const* look;
    real32 lookR[9], lookT[3];
    sdword r, c;

    vrw.worldValid = FALSE;
    if (!gameIsRunning || mrCamera == NULL)
    {
        return FALSE;
    }
    /* PC VR 0.33.1: hold the sensor map's zoom and centre against the game.
       Every few seconds Homeworld checks its camera focus; opening the map
       empties it, so the game re-focused on the fleet and reset the camera
       to its default distance - the map snapped in to close range wherever
       its centre happened to be. Only when something else has changed the
       camera is it put back, so this never fights the per-tick easing. */
    if (vrw.sensorsOverlay)
    {
        Camera* remember = vrwRememberCamera();
        void* entry = (void*)currentCameraStackEntry(&universe.mainCameraCommand);
        real32 want = vrw.sensorDistance;
        vector d;

        vecSub(d, remember->lookatpoint, vrw.sensorLookat);
        if (entry != vrw.sensorEntry
            || remember->distance < want * 0.95f || remember->distance > want * 1.05f
            || vecMagnitudeSquared(d) > (want * 0.01f) * (want * 0.01f))
        {
            Camera* actual = vrwActualCamera();

            if (vrw.sensorEntry != NULL)
            {
                SDL_Log("VR: sensor map held (the game had moved the camera to %.0f)", remember->distance);
            }
            actual->distance = remember->distance = want;
            actual->lookatpoint = remember->lookatpoint = vrw.sensorLookat;
            vrwCameraTouched(CAM_USER_MOVED | CAM_USER_ZOOMED);
            vrw.sensorEntry = entry;
        }
    }
    else
    {
        vrw.sensorEntry = NULL;
    }

    /* The sensor view deliberately does NOT hold the camera here.

       An earlier version wrote distance and lookat every render frame to
       stop the focus stack pulling the view around. It did stop that, and
       cost two worse things. CameraChase eases actualcamera toward
       remembercam on the universe tick, which runs at a different rate from
       this: writing both every render frame meant the two were never quite
       agreed and the whole view shimmered. And any camera movement between
       the previous frame's capture and this frame's render leaves the
       controller rays - resolved through lookatInv, built from that capture
       - solving against a camera that no longer exists, so they drift off
       the hands.

       ccCancelFocus on entry plus CAM_USER_MOVED|CAM_USER_ZOOMED is what
       actually keeps the camera still, which is what the interaction
       document prescribes. Set it on entry and on zoom, then leave it
       alone. */
    /* Never sample rndCameraMatrix directly here - see the file header. The
       captured matrix goes stale while a manager holds the main view down,
       which is correct: stale means "the last real main-view camera", and
       camera motion is suppressed for as long as a manager owns input. */
    if (vrw.gameCamValid)
    {
        look = vrw.gameCam;
        if (vrw.gameCamAge < (udword)-1)
        {
            vrw.gameCamAge++;
        }
    }
    else
    {
        look = (real32 const*)&rndCameraMatrix;
    }
    vrw.scale = scale;

    /* anchor inverse (anchor translation is stored in metres; the composed
       pipeline treats LOCAL as metres * scale, so scale it here too) */
    vrwQuatToMat3(anchorQuat, R);
    t[0] = anchorPos[0] * scale;
    t[1] = anchorPos[1] * scale;
    t[2] = anchorPos[2] * scale;
    vrwRigidInverse(R, t, vrw.anchorInv);

    /* lookat inverse: rndCameraMatrix is column-major (from glGetFloatv) */
    for (r = 0; r < 3; r++)
    {
        for (c = 0; c < 3; c++)
        {
            lookR[r * 3 + c] = look[c * 4 + r];             /* to row-major */
        }
        lookT[r] = look[12 + r];
    }
    vrwRigidInverse(lookR, lookT, vrw.lookatInv);

    /* forward transforms for placing panels at world positions */
    memcpy(vrw.lookatFwd, look, sizeof(vrw.lookatFwd));
    for (c = 0; c < 3; c++)
    {
        for (r = 0; r < 3; r++)
        {
            vrw.anchorFwd[c * 4 + r] = R[r * 3 + c];
        }
        vrw.anchorFwd[c * 4 + 3] = 0.0f;
    }
    vrw.anchorFwd[12] = t[0];
    vrw.anchorFwd[13] = t[1];
    vrw.anchorFwd[14] = t[2];
    vrw.anchorFwd[15] = 1.0f;

    vrw.worldValid = TRUE;
    vrwPathFollow();                        //advance any committed flight path

    /* periodic diagnostics: camera matrix health. Ray roundtrips are logged
       in vrWorldSetRay, after the current frame's ray has been transformed. */
    vrw.debugFrame++;
    if (vrw.debugFrame % VRW_DEBUG_INTERVAL == 1)
    {
        real32 lookDet;
        real32 anchorDet;

        lookDet = look[0] * (look[5] * look[10] - look[9] * look[6])
                - look[4] * (look[1] * look[10] - look[9] * look[2])
                + look[8] * (look[1] * look[6] - look[5] * look[2]);
        anchorDet = vrw.anchorFwd[0] * (vrw.anchorFwd[5] * vrw.anchorFwd[10]
                  - vrw.anchorFwd[9] * vrw.anchorFwd[6])
                  - vrw.anchorFwd[4] * (vrw.anchorFwd[1] * vrw.anchorFwd[10]
                  - vrw.anchorFwd[9] * vrw.anchorFwd[2])
                  + vrw.anchorFwd[8] * (vrw.anchorFwd[1] * vrw.anchorFwd[6]
                  - vrw.anchorFwd[5] * vrw.anchorFwd[2]);
        SDL_Log("VRDBG L: rot0=(%.3f %.3f %.3f) t=(%.1f %.1f %.1f) camEye=(%.1f %.1f %.1f)",
                look[0], look[4], look[8], look[12], look[13], look[14],
                mrCamera->eyeposition.x, mrCamera->eyeposition.y, mrCamera->eyeposition.z);
        SDL_Log("VRDBG CHAIN frame=%u lookDet=%.5f anchorDet=%.5f "
                "anchorPosM=(%.4f %.4f %.4f) q=(%.4f %.4f %.4f %.4f) "
                "camAge=%u manager=%s",
                (unsigned)vrw.debugFrame, lookDet, anchorDet,
                anchorPos[0], anchorPos[1], anchorPos[2],
                anchorQuat[0], anchorQuat[1], anchorQuat[2], anchorQuat[3],
                (unsigned)vrWorldGameCameraAge(), vrWorldManagerName());
        SDL_Log("VRDBG CAMERA frame=%u angle=%.6f decl=%.6f distance=%.2f "
                "userFlags=0x%x look=(%.1f %.1f %.1f)",
                (unsigned)vrw.debugFrame, mrCamera->angle,
                mrCamera->declination, mrCamera->distance,
                (unsigned)universe.mainCameraCommand.UserControlled,
                mrCamera->lookatpoint.x, mrCamera->lookatpoint.y,
                mrCamera->lookatpoint.z);
    }
    return TRUE;
}

bool32 vrWorldManagerActive(void)
{
    /* Sensors belongs here too: it is full-screen and clears
       mrRenderMainScreen like the rest, so without it the sensors map would
       be shown on the 32cm wrist panel. */
    return cmActive || lmActive || rmGUIActive || tmTraderGUIActive()
        || smSensorsActive;
}

char const* vrWorldManagerName(void)
{
    if (cmActive)            return "construction";
    if (lmActive)            return "launch";
    if (rmGUIActive)         return "research";
    if (tmTraderGUIActive()) return "trade";
    if (smSensorsActive)     return "sensors";
    return "none";
}

bool32 vrWorldCloseManagers(void)
{
    if (cmActive)        cmCloseIfOpen();
    if (lmActive)        lmCloseIfOpen();
    if (rmGUIActive)     rmCloseIfOpen();
    if (smSensorsActive) smSensorsCloseForGood();
    /* The trader GUI has no close entry point; its own panel button and the
       Escape key are the way out, so it is reported as still open here. */
    return !vrWorldManagerActive();
}

bool32 vrWorldManagerPanelAnchor(real32 outPosMetres[3], real32* outRadiusMetres)
{
    vector world, cam, local;
    Ship* anchorShip = NULL;
    real32 radius;

    if (!vrw.worldValid || !vrWorldManagerActive() || vrw.scale <= 0.0f)
    {
        return FALSE;
    }
    if (selSelected.numShips > 0
        && !(selSelected.ShipPtr[0]->flags & SOF_Dead))
    {
        anchorShip = selSelected.ShipPtr[0];
    }
    else if (cmActive && universe.curPlayerPtr != NULL
             && universe.curPlayerPtr->PlayerMothership != NULL)
    {
        anchorShip = universe.curPlayerPtr->PlayerMothership;
    }

    if (anchorShip != NULL)
    {
        world = anchorShip->collInfo.collPosition;
        radius = anchorShip->staticinfo->staticheader.staticCollInfo.collspheresize
               / vrw.scale;
    }
    else
    {
        world = selCentrePoint;
        radius = 0.10f;
    }
    vrwTransformPoint(vrw.lookatFwd, &world, &cam);
    vrwTransformPoint(vrw.anchorFwd, &cam, &local);
    if (!vrwFinite(local.x) || !vrwFinite(local.y) || !vrwFinite(local.z)
        || !vrwFinite(radius))
    {
        SDL_Log("VR: manager anchor rejected: world=(%.1f %.1f %.1f) "
                "local=(%.1f %.1f %.1f) radius=%.3f camAge=%u",
                world.x, world.y, world.z, local.x, local.y, local.z,
                radius, (unsigned)vrWorldGameCameraAge());
        return FALSE;
    }
    outPosMetres[0] = local.x / vrw.scale;
    outPosMetres[1] = local.y / vrw.scale;
    outPosMetres[2] = local.z / vrw.scale;
    *outRadiusMetres = radius < 0.0f ? 0.0f : (radius > 20.0f ? 20.0f : radius);
    return TRUE;
}

/*-----------------------------------------------------------------------------
    Command wheel dispatch

    Every leaf here goes through a seam the mouse already uses: the mr*
    right-click-menu callbacks (all of which guard atom != NULL, so (NULL,
    NULL) is safe), or clWrap* for the orders with no menu entry. Never a
    synthesized keystroke, and never a bare cl* - CommandWrap.c is what
    marshals multiplayer packets and recordings.
----------------------------------------------------------------------------*/
static TypeOfFormation const vrwCommandFormation[] = {
    DELTA_FORMATION, BROAD_FORMATION, DELTA3D_FORMATION, CLAW_FORMATION,
    WALL_FORMATION, SPHERE_FORMATION, CUSTOM_FORMATION
};

static bool32 vrwCommandIsFormation(vrworldcommand cmd)
{
    return cmd >= VRW_CMD_FORM_DELTA && cmd <= VRW_CMD_FORM_CUSTOM;
}

static TacticsType vrwCommandTactic(vrworldcommand cmd)
{
    return (TacticsType)(Evasive + (cmd - VRW_CMD_TACTIC_EVASIVE));
}

sdword vrWorldGroupSize(sdword group)
{
    if (group < 0 || group >= SEL_NumberHotKeyGroups)
    {
        return 0;
    }
    return selHotKeyGroup[group].numShips;
}

/* View distance: RENDER_VIEW_DISTANCE_SCALE scales both the render-list cull
   and its fade (UnivUpdate.c reads it every frame), so changing it here takes
   effect on the next frame. The far clip plane is NOT touched - it is sized
   once for VR_VIEW_DISTANCE_MAX in Camera.c. */
real32 vrWorldViewDistance(void)
{
    return RENDER_VIEW_DISTANCE_SCALE;
}

void vrWorldViewDistanceSet(real32 scale)
{
    if (!(scale >= 1.0f))
    {
        scale = 1.0f;
    }
    if (scale > VR_VIEW_DISTANCE_MAX)
    {
        scale = VR_VIEW_DISTANCE_MAX;
    }
    RENDER_VIEW_DISTANCE_SCALE = scale;
    SDL_Log("VR: view distance %.0fx", scale);
}

void vrWorldViewDistanceCycle(void)
{
    static real32 const presets[] = { 3.0f, 6.0f, VR_VIEW_DISTANCE_MAX };
    sdword i, count = (sdword)(sizeof(presets) / sizeof(presets[0]));
    real32 now = RENDER_VIEW_DISTANCE_SCALE;

    /* the next preset above the current value, wrapping to the first; a value
       set from the command line between presets steps to the next one up */
    for (i = 0; i < count; i++)
    {
        if (presets[i] > now + 0.01f)
        {
            vrWorldViewDistanceSet(presets[i]);
            return;
        }
    }
    vrWorldViewDistanceSet(presets[0]);
}

/* The wheel's special-ability wedge fires a target-less special, which a
   Salvage Corvette cannot perform - salvaging needs something to salvage.
   clWrapSpecial now drops them rather than dereferencing the NULL target
   list, so this is no longer a crash, but a selection of nothing but
   salcaps would still be a wedge that lights up and does nothing. Ask the
   same question the order does, so it dims instead. */
static void vrwDropSalvageCorvettes(SelectCommand* selection)
{
    sdword i;

    for (i = 0; i < selection->numShips;)
    {
        if (selection->ShipPtr[i]->shiptype == SalCapCorvette)
        {
            selection->numShips--;
            selection->ShipPtr[i] = selection->ShipPtr[selection->numShips];
            continue;
        }
        i++;
    }
}

bool32 vrWorldCommandEnabled(vrworldcommand cmd, sdword arg)
{
    udword mask;
    MaxSelection capable;

    if (!vrw.worldValid)
    {
        return FALSE;
    }
    /* Navigation, and the full-screen managers, stay available at all times.
       The managers are deliberately NOT gated on the MAM_* action mask: those
       bits describe what a right-click on one particular ship should offer,
       where that ship is the context. A global wheel has no such context, and
       the keyboard equivalents prove the point - mrResearch takes no selection
       at all, and mrBuildShips and mrLaunch both fall back to the player's own
       mothership. Masking them meant Research simply could not be opened with
       a fighter selected. */
    switch (cmd)
    {
        case VRW_CMD_SELECT_ALL:
        case VRW_CMD_MOTHERSHIP:
        case VRW_CMD_FOCUS_NEXT:
        case VRW_CMD_FOCUS_PREV:
        case VRW_CMD_SENSORS:
        case VRW_CMD_UNDO:
        case VRW_CMD_SCALE_UP:
        case VRW_CMD_SCALE_DOWN:
        /* never gated: this is how the player reaches save, options and quit,
           and it is the wheel's job to always offer a way out */
        case VRW_CMD_MENU:
            return TRUE;
        case VRW_CMD_BUILD:
        case VRW_CMD_LAUNCH:
        case VRW_CMD_RESEARCH:
            return !vrwOrdersLocked();
        case VRW_CMD_GROUP_RECALL:
            return vrWorldGroupSize(arg) > 0;
        case VRW_CMD_HYPERSPACE:
            /* PC VR 0.22: in the campaign this is the end-of-mission jump,
               offered when the mission allows it - no selection needed */
            if (singlePlayerGame)
            {
                return vrWorldHyperspaceReady();
            }
            break;
        case VRW_CMD_GROUP_STORE:
            return selSelected.numShips > 0;
        case VRW_CMD_VIEW_DISTANCE:
        case VRW_CMD_HUD:
        case VRW_CMD_PAUSE:
            return TRUE;
        default:
            break;
    }
    if (selSelected.numShips == 0)
    {
        return FALSE;
    }

    mask = mrSelectionActionMask();
    if (vrwCommandIsFormation(cmd))
    {
        return (mask & MAM_Formations) != 0
            && selSelected.numShips >= MIN_SHIPS_IN_FORMATION;
    }
    switch (cmd)
    {
        case VRW_CMD_TACTIC_EVASIVE:
        case VRW_CMD_TACTIC_NEUTRAL:
        case VRW_CMD_TACTIC_AGGRESSIVE: return (mask & MAM_Tactics) != 0;
        /* Ask the same question the order itself asks, rather than trusting
           the ship-type menu bits as a proxy. MAM_Harvest is set for exactly
           one hull in mrMenuActionsByShipType, so anything else that can
           collect would have been dimmed despite the order being legal. */
        case VRW_CMD_HARVEST:
            return MakeShipsHarvestCapable((SelectCommand*)&capable,
                                           (SelectCommand*)&selSelected) != 0;
        case VRW_CMD_DOCK:
            capable = selSelected;
            makeShipsDockCapable((SelectCommand*)&capable);
            return capable.numShips > 0;
        case VRW_CMD_RETIRE:            return (mask & MAM_Retire) != 0;
        case VRW_CMD_SCUTTLE:           return (mask & MAM_Scuttle) != 0;
        case VRW_CMD_HYPERSPACE:        return (mask & MAM_Hyperspace) != 0;
        case VRW_CMD_KAMIKAZE:
            if (vrwOrdersLocked())
            {
                return FALSE;
            }
            capable = selSelected;
            return MakeSelectionKamikazeCapable((SelectCommand*)&capable) != 0;
        case VRW_CMD_SPECIAL:
            if (vrwOrdersLocked())
            {
                return FALSE;
            }
            capable = selSelected;
            MakeShipsSpecialActivateCapable((SelectCommand*)&capable);
            vrwDropSalvageCorvettes((SelectCommand*)&capable);
            return capable.numShips > 0;
        case VRW_CMD_HALT:              return !vrwOrdersLocked();
        default:                        return FALSE;
    }
}

/* PC VR 0.22: the campaign's "Hyperspace" (end of mission) is available */
bool32 vrWorldHyperspaceReady(void)
{
    extern bool32 hyperspaceOverride;

    return vrw.worldValid && singlePlayerGame
        && (singlePlayerGameInfo.playerCanHyperspace || hyperspaceOverride)
        && singlePlayerGameInfo.hyperspaceState == NO_HYPERSPACE
        && universe.curPlayerPtr != NULL
        && universe.curPlayerPtr->PlayerMothership != NULL;
}

bool32 vrWorldCommandActive(vrworldcommand cmd)
{
    if (cmd == VRW_CMD_HYPERSPACE)
    {
        return vrWorldHyperspaceReady();            //lit when it is on offer
    }
    if (!vrw.worldValid || selSelected.numShips == 0)
    {
        return FALSE;
    }
    if (vrwCommandIsFormation(cmd))
    {
        return clSelectionAlreadyInFormation(&universe.mainCommandLayer,
                                            (SelectCommand*)&selSelected)
            == vrwCommandFormation[cmd - VRW_CMD_FORM_DELTA];
    }
    if (cmd >= VRW_CMD_TACTIC_EVASIVE && cmd <= VRW_CMD_TACTIC_AGGRESSIVE)
    {
        return selSelected.ShipPtr[0]->tacticstype == vrwCommandTactic(cmd);
    }
    return FALSE;
}

/* "Select all visible" cannot borrow the keyboard path: mainrgn's E key runs
   selRectSelect over a full-screen rect against the mono camera, which in VR
   is an invisible frustum unrelated to what the player sees. Select the
   player's selectable ships out of the render list instead. */
static bool32 vrwSelectAllVisible(void)
{
    Node* node;
    bool32 changed = FALSE;

    for (node = universe.RenderList.head;
         node != NULL && selSelected.numShips < COMMAND_MAX_SHIPS;
         node = node->next)
    {
        SpaceObjRotImpTarg* obj = (SpaceObjRotImpTarg*)listGetStructOfNode(node);

        if (vrwPlayerShipSelectable(obj)
            && !selShipInSelection(selSelected.ShipPtr, selSelected.numShips,
                                   (Ship*)obj))
        {
            selSelectionAddSingleShip(&selSelected, (Ship*)obj);
            changed = TRUE;
        }
    }
    if (changed)
    {
        ioUpdateShipTotals();
        tutGameMessage("Game_SelectingRect");
        vrwSelectionVoice();
    }
    return changed;
}

/* PC VR 0.15: a warship is a fighter, corvette, frigate, destroyer or heavy
   cruiser that actually fights - the game gives an attack routine to
   carriers, collectors and support ships too, which made "every warship"
   pick them up */
static bool32 vrwIsWarship(Ship const* ship)
{
    sdword cls = (sdword)ship->staticinfo->shipclass;

    if (cls != CLASS_Fighter && cls != CLASS_Corvette && cls != CLASS_Frigate
        && cls != CLASS_Destroyer && cls != CLASS_HeavyCruiser)
    {
        return FALSE;
    }
    switch (ship->shiptype)
    {
        case RepairCorvette: case SalCapCorvette: case AdvanceSupportFrigate:
        case ResourceController: case DFGFrigate: case DefenseFighter:
        case CloakGenerator: case GravWellGenerator: case ProximitySensor:
        case SensorArray: case ResearchShip: case Probe:
            return FALSE;
        default:
            return TRUE;
    }
}

/* PC VR 0.12: every combat ship in view (anything that can attack),
   replacing the selection */
bool32 vrWorldSelectCombat(void)
{
    MaxSelection all, capable;
    Node* node;

    all.numShips = 0;
    for (node = universe.RenderList.head;
         node != NULL && all.numShips < COMMAND_MAX_SHIPS; node = node->next)
    {
        SpaceObjRotImpTarg* obj = (SpaceObjRotImpTarg*)listGetStructOfNode(node);

        if (vrwPlayerShipSelectable(obj) && vrwIsWarship((Ship*)obj))
        {
            all.ShipPtr[all.numShips++] = (Ship*)obj;
        }
    }
    if (all.numShips == 0
        || !MakeShipsAttackCapable((SelectCommand*)&capable, (SelectCommand*)&all)
        || capable.numShips == 0)
    {
        return FALSE;
    }
    selSelectNone();
    {
        sdword i;

        for (i = 0; i < capable.numShips; i++)
        {
            selSelectionAddSingleShip(&selSelected, capable.ShipPtr[i]);
        }
    }
    ioUpdateShipTotals();
    tutGameMessage("Game_SelectingRect");
    vrwSelectionVoice();
    {
        char names[256];
        sdword i, used = 0;

        names[0] = '\0';
        for (i = 0; i < selSelected.numShips && used < (sdword)sizeof(names) - 40; i++)
        {
            used += snprintf(names + used, sizeof(names) - (size_t)used, "%s%s",
                             i ? ", " : "", ShipTypeToStr(selSelected.ShipPtr[i]->shiptype));
        }
        SDL_Log("VR: selected %d combat ship(s): %s", (int)selSelected.numShips, names);
    }
    return TRUE;
}

/* PC VR 0.12: the next saved group after 'after' that has ships in it, in
   keyboard order 1..9 then 0; -1 if none */
sdword vrWorldNextGroup(sdword after)
{
    sdword k, start = after < 0 ? 0 : (after == 0 ? 10 : after);

    for (k = 1; k <= 10; k++)
    {
        sdword key = (start + k - 1) % 10 + 1;              //1..10
        sdword group = key == 10 ? 0 : key;

        if (vrWorldGroupSize(group) > 0)
        {
            return group;
        }
    }
    return -1;
}

/*-----------------------------------------------------------------------------
    Selection editing for the VR ship list (PC VR 0.9). Each returns TRUE when
    the selection changed. Ships come in as void* so the header needs no
    game-object includes; every one is checked against the live selection
    before it is used.
----------------------------------------------------------------------------*/
static bool32 vrwSelectionChanged(bool32 changed)
{
    if (changed)
    {
        ioUpdateShipTotals();
    }
    return changed;
}

bool32 vrWorldSelectionRemoveType(sdword shiptype)
{
    bool32 changed = FALSE;
    sdword i;

    for (i = selSelected.numShips - 1; i >= 0; i--)
    {
        if ((sdword)selSelected.ShipPtr[i]->shiptype == shiptype)
        {
            selSelectionRemoveSingleShip(&selSelected, selSelected.ShipPtr[i]);
            changed = TRUE;
        }
    }
    return vrwSelectionChanged(changed);
}

bool32 vrWorldSelectionKeepType(sdword shiptype)
{
    bool32 changed = FALSE;
    sdword i;

    for (i = selSelected.numShips - 1; i >= 0; i--)
    {
        if ((sdword)selSelected.ShipPtr[i]->shiptype != shiptype)
        {
            selSelectionRemoveSingleShip(&selSelected, selSelected.ShipPtr[i]);
            changed = TRUE;
        }
    }
    return vrwSelectionChanged(changed);
}

/* every ship of this type in view, as the double-trigger type select does */
bool32 vrWorldSelectionAddType(sdword shiptype)
{
    Node* node;
    bool32 changed = FALSE;

    for (node = universe.RenderList.head;
         node != NULL && selSelected.numShips < COMMAND_MAX_SHIPS;
         node = node->next)
    {
        SpaceObjRotImpTarg* candidate =
            (SpaceObjRotImpTarg*)listGetStructOfNode(node);

        if (vrwPlayerShipSelectable(candidate)
            && (sdword)((Ship*)candidate)->shiptype == shiptype
            && !selShipInSelection(selSelected.ShipPtr, selSelected.numShips,
                                   (Ship*)candidate))
        {
            selSelectionAddSingleShip(&selSelected, (Ship*)candidate);
            changed = TRUE;
        }
    }
    return vrwSelectionChanged(changed);
}

bool32 vrWorldSelectionRemoveShip(void* ship)
{
    if (ship == NULL
        || !selShipInSelection(selSelected.ShipPtr, selSelected.numShips, (Ship*)ship))
    {
        return FALSE;
    }
    selSelectionRemoveSingleShip(&selSelected, (Ship*)ship);
    return vrwSelectionChanged(TRUE);
}

bool32 vrWorldSelectionOnlyShip(void* ship)
{
    if (ship == NULL
        || !selShipInSelection(selSelected.ShipPtr, selSelected.numShips, (Ship*)ship)
        || selSelected.numShips == 1)
    {
        return FALSE;
    }
    selSelectionSetSingleShip((Ship*)ship);
    return vrwSelectionChanged(TRUE);
}

bool32 vrWorldSelectionClear(void)
{
    if (selSelected.numShips == 0)
    {
        return FALSE;
    }
    selSelectNone();
    return vrwSelectionChanged(TRUE);
}

static bool32 vrwGroupStore(sdword group)
{
    if (group < 0 || group >= SEL_NumberHotKeyGroups
        || selSelected.numShips == 0)
    {
        return FALSE;
    }
    selHotKeyGroupRemoveReferences(group);
    selSelectionCopy((MaxAnySelection*)&selHotKeyGroup[group],
                     (MaxAnySelection*)&selSelected);
    selHotKeyNumbersSet(group);
    /* The fleet says it has been grouped, as it does on the desktop. There
       is no visible confirmation anywhere for this - the wheel has already
       closed - so without it the assignment happens in silence and there is
       nothing at all to tell you it took. */
    speechEvent(selHotKeyGroup[group].ShipPtr[0], COMM_AssGrp_Select, group);
    return TRUE;
}

static bool32 vrwGroupRecall(sdword group)
{
    if (vrWorldGroupSize(group) == 0)
    {
        return FALSE;
    }
    selSelectHotKeyGroup(&selHotKeyGroup[group]);
    selHotKeyNumbersSet(group);
    ioUpdateShipTotals();
    /* Same pair the desktop plays on a recall: the click acknowledges the
       press, the callout names the group. Assigning one already spoke; only
       selecting one was silent. */
    soundEvent(NULL, UI_Click);
    speechEvent(selHotKeyGroup[group].ShipPtr[0], COMM_AssGrp_Select, group);
    return TRUE;
}

bool32 vrWorldCommand(vrworldcommand cmd, sdword arg)
{
    MaxSelection capable;

    if (!vrWorldCommandEnabled(cmd, arg))
    {
        if (vrwOrdersLocked() && selSelected.numShips > 0)
        {
            vrw.ordersRefused = TRUE;
        }
        SDL_Log("VR: wheel command %d rejected (arg=%d)", (int)cmd, (int)arg);
        return FALSE;
    }
    if (vrwCommandIsFormation(cmd))
    {
        /* mrSetTheFormation, not the TAB path: TAB only stages a name and a
           timer, committing later from mrRegionDraw after MR_FormationDelay.
           This applies it now, parade special-case and speech included. */
        mrSetTheFormation(vrwCommandFormation[cmd - VRW_CMD_FORM_DELTA]);
        return TRUE;
    }

    switch (cmd)
    {
        case VRW_CMD_TACTIC_EVASIVE:    mrEvasiveTactics(NULL, NULL);   break;
        case VRW_CMD_TACTIC_NEUTRAL:    mrNeutralTactics(NULL, NULL);   break;
        case VRW_CMD_TACTIC_AGGRESSIVE: mrAgressiveTactics(NULL, NULL); break;

        /* Both of these run makeShipsControllable on the selection they are
           given, which TRIMS IT IN PLACE - so they get a copy, or issuing the
           order would quietly delete ships from the player's own selection. */
        case VRW_CMD_HALT:
            capable = selSelected;
            clWrapHalt(&universe.mainCommandLayer, (SelectCommand*)&capable);
            break;
        case VRW_CMD_SPECIAL:
            /* Self-activate, as Z-release does - and exactly as it does it.
               Passing the raw selection with NULL targets segfaulted inside
               clWrapSpecial: ships with no special ability reached
               ability-specific code. The keyboard path copies and then filters
               with MakeShipsSpecialActivateCapable for precisely that reason,
               and checks again afterwards because the filter can empty it.
               Salvage Corvettes survive that filter - they do have a special
               activate - but theirs is salvage, which needs a target, so they
               come out too. See vrwDropSalvageCorvettes. */
            capable = selSelected;
            MakeShipsSpecialActivateCapable((SelectCommand*)&capable);
            vrwDropSalvageCorvettes((SelectCommand*)&capable);
            if (capable.numShips == 0)
            {
                return FALSE;
            }
            tutGameMessage("KB_Special");
            clWrapSpecial(&universe.mainCommandLayer, (SelectCommand*)&capable,
                          NULL);
            break;
        case VRW_CMD_KAMIKAZE:
            capable = selSelected;
            if (!MakeSelectionKamikazeCapable((SelectCommand*)&capable))
            {
                return FALSE;
            }
            /* The desktop clicks before ordering this and says nothing
               else; halt genuinely is silent there too, so VR matches by
               doing nothing for it. */
            soundEvent(NULL, UI_Click);
            clWrapSetKamikaze(&universe.mainCommandLayer,
                              (SelectCommand*)&capable);
            break;

        case VRW_CMD_HARVEST:    mrHarvestResources(NULL, NULL); break;
        case VRW_CMD_DOCK:       mrDockingOrders(NULL, NULL);    break;
        case VRW_CMD_RETIRE:     mrRetire(NULL, NULL);           break;
        case VRW_CMD_SCUTTLE:    mrScuttle(NULL, NULL);          break;

        /* Managers are mutually exclusive, and the mr* entry points do not
           close each other, so switching straight from one to another has to
           close the incumbent first - otherwise the request is swallowed and
           the player is stuck in whichever manager they already had open. */
        case VRW_CMD_BUILD:
            vrWorldCloseManagers();
            mrBuildShips(NULL, NULL);
            break;
        case VRW_CMD_LAUNCH:
            vrWorldCloseManagers();
            mrLaunch(NULL, NULL);
            break;
        case VRW_CMD_RESEARCH:
            vrWorldCloseManagers();
            mrResearch(NULL, NULL);
            break;
        case VRW_CMD_HYPERSPACE:
            /* PC VR 0.22: straight to the campaign's own jump. mrHyperspace
               is a menu callback and dereferences its (NULL) atom. */
            if (!singlePlayerGame || !vrWorldHyperspaceReady())
            {
                return FALSE;
            }
            SDL_Log("VR: hyperspace - leaving the mission");
            spHyperspaceButtonPushed();
            break;

        case VRW_CMD_SELECT_ALL: return vrwSelectAllVisible();
        case VRW_CMD_MOTHERSHIP:
            VRW_KEEP_HEADING(ccFocusOnMyMothership(&universe.mainCameraCommand));
            break;
        case VRW_CMD_FOCUS_NEXT:
            VRW_KEEP_HEADING(ccForwardFocus(&universe.mainCameraCommand));
            break;
        case VRW_CMD_FOCUS_PREV:
            VRW_KEEP_HEADING(ccCancelFocus(&universe.mainCameraCommand));
            break;
        case VRW_CMD_SENSORS:
            /* Not the manager. The map's whole content is already geometry in
               game-world space, and the world is already a hologram in the
               room, so the sensor view is a change of representation rather
               than a screen to open - which is what the design document
               argues for and what leaves every world verb working, since
               smSensorsActive is what gates them off.

               The manager still exists and still runs for mission briefings,
               which KAS opens directly through kasfOpenSensors. */
            vrWorldCloseManagers();
            vrWorldToggleSensors();
            break;
        case VRW_CMD_UNDO:       udLatestThingUndo();            break;

        case VRW_CMD_GROUP_RECALL: return vrwGroupRecall(arg);
        case VRW_CMD_GROUP_STORE:  return vrwGroupStore(arg);
        case VRW_CMD_VIEW_DISTANCE:
            vrWorldViewDistanceCycle();
            return TRUE;

        default:
            return FALSE;
    }
    SDL_Log("VR: wheel command %d issued (arg=%d, selection=%d)", (int)cmd,
            (int)arg, (int)selSelected.numShips);
    return TRUE;
}

/*-----------------------------------------------------------------------------
    Rays and picking
----------------------------------------------------------------------------*/
static void vrwLocalToWorld(real32 const posMetres[3], vector* out)
{
    vector local, cam;

    local.x = posMetres[0] * vrw.scale;
    local.y = posMetres[1] * vrw.scale;
    local.z = posMetres[2] * vrw.scale;
    vrwTransformPoint(vrw.anchorInv, &local, &cam);
    vrwTransformPoint(vrw.lookatInv, &cam, out);
}

static void vrwLocalDirToWorld(real32 const dir[3], vector* out)
{
    vector local, cam;
    real32 mag;

    local.x = dir[0];
    local.y = dir[1];
    local.z = dir[2];
    vrwTransformDir(vrw.anchorInv, &local, &cam);
    vrwTransformDir(vrw.lookatInv, &cam, out);
    mag = fsqrt(out->x * out->x + out->y * out->y + out->z * out->z);
    if (mag > 0.0f)
    {
        out->x /= mag; out->y /= mag; out->z /= mag;
    }
}

/* Something this player may be ordered to shoot at. Mirrors the enemy branch
   of vrWorldContextIntent; the game's own MakeTargetsOnlyNonForceAttackTargets
   does the final pruning at commit. */
static bool32 vrwAttackable(SpaceObjRotImpTarg const* obj)
{
    if (obj == NULL || (obj->flags & SOF_Dead))
    {
        return FALSE;
    }
    if (obj->objtype == OBJ_DerelictType)
    {
        return TRUE;
    }
    return obj->objtype == OBJ_ShipType
        && ((Ship const*)obj)->playerowner != universe.curPlayerPtr
        && !allianceIsShipAlly((Ship*)obj, universe.curPlayerPtr);
}

static bool32 vrwPlayerShipSelectable(SpaceObjRotImpTarg const* obj)
{
    udword const blocked = SOF_Dead | SOF_Hide | SOF_Disabled
                         | SOF_Crazy | SOF_Hyperspace;

    return obj != NULL && obj->objtype == OBJ_ShipType
        && ((Ship const*)obj)->playerowner == universe.curPlayerPtr
        && ((Ship const*)obj)->shiptype != Drone
        && (obj->flags & SOF_Selectable)
        && !(obj->flags & blocked);
}

/* Best ray/sphere hit along the render list. selectableOnly restricts to the
   current player's selectable ships.

   Candidates are ranked by how directly the beam points at their centre, in
   plain angle, with depth only breaking near-ties. Two earlier attempts got
   this wrong in instructive ways:

   Ranking by the depth at which the ray ENTERS the sphere fails because a
   large sphere's surface begins far ahead of its centre - the Mothership's
   hull starts some 2600 units in front of its own middle, so it beat every
   fighter parked ahead of it however precisely the beam was on the fighter.

   Ranking by centre depth with a penalty for miss distance expressed as a
   FRACTION OF THE OBJECT'S OWN RADIUS fails for the same underlying reason,
   just less obviously. A Mothership's effective radius is around 2800 units,
   so nearly any aim is "well centred" for it, while a fighter's is under 100
   and a 30-unit tremor already reads as badly off. Normalising by size
   therefore favours whatever is biggest - the precise opposite of what is
   needed. Absolute angle does not care how big the target is, which is what
   makes it match the player's intent: the ship they are pointing most
   directly at is the ship they mean. */
/* How big this object should be treated as, for anything that answers "did
   you mean this one" - the ray test, the sweep brush, and every ring drawn to
   show what is hovered, targeted or selected. All of them go through here so
   they cannot disagree with each other, which is what happened when the
   Mothership's selection ring was shrunk on its own and the hover ring around
   it stayed full size. See VRW_MOTHERSHIP_SCALE for why it is special.

   Not for anything about the ship's actual extent: waypoint arrival distance
   and panel anchoring want the real sphere. */
static real32 vrwHullRadius(SpaceObjRotImpTarg const* obj)
{
    real32 hull = obj->staticinfo->staticheader.staticCollInfo.collspheresize;

    if (obj->objtype == OBJ_ShipType
        && ((Ship const*)obj)->shiptype == Mothership)
    {
        hull *= VRW_MOTHERSHIP_SCALE;
    }
    return hull;
}

static SpaceObjRotImpTarg* vrwPick(vrwray const* ray, bool32 selectableOnly,
                                   SpaceObjRotImpTarg const* preferred, real32* hitT)
{
    Node* node;
    SpaceObjRotImpTarg* best = NULL;
    real32 bestAngle = REALlyBig;
    real32 bestT = REALlyBig;
    real32 bestSurface = 0.0f;

    for (node = universe.RenderList.head; node != NULL; node = node->next)
    {
        SpaceObjRotImpTarg* obj = (SpaceObjRotImpTarg*)listGetStructOfNode(node);
        vector toObj;
        real32 radius, tCentre, distSqr, discr, root;
        real32 hull, margin, assist, angle;
        bool32 better;

        if (obj->objtype != OBJ_ShipType && obj->objtype != OBJ_AsteroidType
            && obj->objtype != OBJ_DustType && obj->objtype != OBJ_GasType
            && obj->objtype != OBJ_DerelictType)
        {
            continue;
        }
        if (selectableOnly)
        {
            if (!vrwPlayerShipSelectable(obj))
            {
                continue;
            }
        }
        if (obj->flags & SOF_Dead)
        {
            continue;
        }

        vecSub(toObj, obj->collInfo.collPosition, ray->origin);
        tCentre = vecDotProduct(toObj, ray->dir);
        if (tCentre < 0.0f)
        {
            continue;                                       //behind the controller
        }

        /* Aim assists are added, not multiplied, and capped in absolute
           units. A 25% margin is a handful of units on a fighter and a
           650-unit dead zone around the Mothership, which is precisely how
           a capital ship ends up swallowing its own escorts. */
        hull = vrwHullRadius(obj);
        margin = hull * (VRW_PICK_MARGIN - 1.0f);
        if (margin > VRW_PICK_MARGIN_MAX)
        {
            margin = VRW_PICK_MARGIN_MAX;
        }
        assist = tCentre * (vrw.pickConeSet ? vrw.pickConeTan : VRW_PICK_CONE_TAN);
        if (assist > VRW_PICK_CONE_MAX)
        {
            assist = VRW_PICK_CONE_MAX;
        }
        radius = hull + margin + assist;

        distSqr = vecMagnitudeSquared(toObj) - tCentre * tCentre;
        discr = radius * radius - distSqr;
        if (discr < 0.0f)
        {
            continue;
        }
        root = fsqrt(discr);

        /* angle between the beam and this object's centre, in radians */
        angle = fsqrt(distSqr) / (tCentre > 1.0f ? tCentre : 1.0f);
        if (obj == preferred)
        {
            /* hysteresis in the ranking rather than the geometry: inflating
               the previous target's sphere made big ships stickier than small
               ones, which is backwards */
            angle -= VRW_PICK_STICKY_ANGLE;
            if (angle < 0.0f)
            {
                angle = 0.0f;
            }
        }
        /* clearly better aim wins; among aims too close to tell apart, the
           nearer centre wins, so a ship in front beats one behind it */
        better = angle < bestAngle - VRW_PICK_TIE_ANGLE
              || (angle < bestAngle + VRW_PICK_TIE_ANGLE && tCentre < bestT);
        if (better)
        {
            if (angle < bestAngle)
            {
                bestAngle = angle;
            }
            bestT = tCentre;
            best = obj;
            /* the drawn beam still wants the surface, not the centre. The
               controller can sit inside a capital ship's sphere, so fall
               through to the forward exit rather than a negative distance
               that would draw the ray back through the hand. */
            bestSurface = tCentre - root;
            if (bestSurface < 0.0f)
            {
                bestSurface = tCentre + root;
            }
        }
    }

    if (best != NULL && hitT != NULL)
    {
        *hitT = bestSurface;
    }
    return best;
}

/*-----------------------------------------------------------------------------
    Name        : vrwSensorsPick
    Description : Ray against the sensors map: blobs first, then the ships
                  inside whichever blob was hit.

                  The map is not the render list. Its objects are the
                  collision blobs, most of which the player cannot see into,
                  and a blob is a sphere already - so unlike vrwPick there is
                  no hull to inflate and no aim assist to apply. Blobs are
                  thousands of units across; the beam either enters one or it
                  does not.

                  Second tier: once the ray is inside the winning blob, the
                  ships in it are what the player means. That is the whole
                  reason the desktop map has a band box and a click - one
                  picks the region, the other picks what is in it.
    Inputs      : ray - a ray already in game-world space
                  outShip - filled with the ship under the ray inside the
                      chosen blob, or NULL when the ray is outside it
                  hitT - ray parameter of the surface hit, for the drawn beam
    Outputs     :
    Return      : the blob under the ray, or NULL
----------------------------------------------------------------------------*/
static blob* vrwSensorsPick(vrwray const* ray, SpaceObjRotImpTarg** outShip,
                            real32* hitT)
{
    Node* node;
    blob* best = NULL;
    real32 bestAngle = REALlyBig;
    real32 bestT = REALlyBig;
    real32 bestSurface = 0.0f;
    bool32 bestInside = FALSE;
    sdword sensorLevel = universe.curPlayerPtr->sensorLevel;

    if (outShip != NULL)
    {
        *outShip = NULL;
    }

    for (node = universe.collBlobList.head; node != NULL; node = node->next)
    {
        blob* thisBlob = (blob*)listGetStructOfNode(node);
        vector toBlob;
        real32 tCentre, distSqr, discr, root, angle, surface;
        bool32 inside, better;

        /* Exactly what smBlobsDraw draws a shell for. Pointing at a blob
           that is not on the map would select through the fog. */
        if (!((thisBlob->flags & (BTF_Explored | BTF_ProbeDroid))
              || (sensorLevel == 2
                  && bitTest(thisBlob->flags, BTF_UncloakedEnemies))))
        {
            continue;
        }

        vecSub(toBlob, thisBlob->centre, ray->origin);
        distSqr = vecMagnitudeSquared(toBlob);
        inside = (distSqr <= thisBlob->radius * thisBlob->radius);
        tCentre = vecDotProduct(toBlob, ray->dir);
        if (tCentre < 0.0f && !inside)
        {
            continue;                                       //behind the hand
        }

        distSqr -= tCentre * tCentre;
        discr = thisBlob->radius * thisBlob->radius - distSqr;
        if (discr < 0.0f)
        {
            continue;
        }
        root = fsqrt(discr);
        surface = tCentre - root;
        if (surface < 0.0f)
        {
            surface = tCentre + root;                       //hand is within
        }

        angle = fsqrt(distSqr > 0.0f ? distSqr : 0.0f)
              / (tCentre > 1.0f ? tCentre : 1.0f);

        /* A blob the hand is standing in beats every blob it merely points
           through, however well aimed. Otherwise walking into a sphere would
           hand the pick to whatever lay beyond it. */
        better = (inside && !bestInside)
              || (inside == bestInside
                  && (angle < bestAngle - VRW_PICK_TIE_ANGLE
                      || (angle < bestAngle + VRW_PICK_TIE_ANGLE
                          && tCentre < bestT)));
        if (better)
        {
            bestAngle = angle;
            bestT = tCentre;
            best = thisBlob;
            bestSurface = surface;
            bestInside = inside;
        }
    }

    if (best == NULL)
    {
        return NULL;
    }
    if (hitT != NULL)
    {
        *hitT = bestSurface;
    }

    /* Second tier. Only from inside: a blob seen from across the map is a
       region, and resolving it to one of the ships stacked along the line of
       sight would be a guess the player cannot see well enough to correct. */
    if (bestInside && outShip != NULL && best->blobObjects != NULL)
    {
        SpaceObjRotImpTarg* bestShip = NULL;
        real32 shipAngle = REALlyBig;
        real32 shipT = REALlyBig;
        sdword index;

        for (index = 0; index < best->blobObjects->numSpaceObjs; index++)
        {
            SpaceObj* obj = best->blobObjects->SpaceObjPtr[index];
            SpaceObjRotImpTarg* targ = (SpaceObjRotImpTarg*)obj;
            vector toObj;
            real32 radius, tc, dSqr, ang;

            if (obj->objtype != OBJ_ShipType && obj->objtype != OBJ_AsteroidType
                && obj->objtype != OBJ_DustType && obj->objtype != OBJ_GasType
                && obj->objtype != OBJ_DerelictType)
            {
                continue;
            }
            if (obj->flags & (SOF_Dead | SOF_Hide))
            {
                continue;
            }

            vecSub(toObj, targ->collInfo.collPosition, ray->origin);
            tc = vecDotProduct(toObj, ray->dir);
            if (tc < 0.0f)
            {
                continue;
            }
            /* The map draws ships as points, so there is no hull on screen
               to aim at and the pick has to be a cone about the beam. */
            radius = vrwHullRadius(targ);
            radius += tc * VRW_PICK_CONE_TAN;     /* map dots: always assisted */
            dSqr = vecMagnitudeSquared(toObj) - tc * tc;
            if (radius * radius - dSqr < 0.0f)
            {
                continue;
            }
            ang = fsqrt(dSqr > 0.0f ? dSqr : 0.0f) / (tc > 1.0f ? tc : 1.0f);
            if (ang < shipAngle - VRW_PICK_TIE_ANGLE
                || (ang < shipAngle + VRW_PICK_TIE_ANGLE && tc < shipT))
            {
                shipAngle = ang;
                shipT = tc;
                bestShip = targ;
            }
        }
        *outShip = bestShip;
    }

    return best;
}

/* Remember where the brush has been, so the overlay can show the region
   actually swept rather than only which objects it happened to catch. Shared
   by both sweeps - selecting ships and picking attack targets use the same
   brush, so they should look the same while in progress. */
static void vrwSweepTrailRecord(vrwray const* ray)
{
    vector farEdge;

    if (!(vrw.sweepReach > 0.0f))
    {
        return;
    }
    farEdge.x = ray->origin.x + ray->dir.x * vrw.sweepReach;
    farEdge.y = ray->origin.y + ray->dir.y * vrw.sweepReach;
    farEdge.z = ray->origin.z + ray->dir.z * vrw.sweepReach;
    if (vrw.sweepTrailCount == 0
        || vrwDistance(&farEdge, &vrw.sweepTrail[vrw.sweepTrailCount - 1])
           > vrw.sweepReach * 0.02f)
    {
        if (vrw.sweepTrailCount >= VRW_SWEEP_TRAIL)
        {
            sdword i;

            /* keep the whole stroke by halving resolution, as the path
               sampler does, rather than dropping the start of it */
            for (i = 0; i * 2 < vrw.sweepTrailCount; i++)
            {
                vrw.sweepTrail[i] = vrw.sweepTrail[i * 2];
            }
            vrw.sweepTrailCount = i;
        }
        vrw.sweepTrail[vrw.sweepTrailCount++] = farEdge;
    }
}

/* Same brush as selection sweeping, aimed at things to shoot rather than
   things to command, so "paint over them" feels identical either way. */
static void vrwTargetSweepAccumulate(vrwray const* ray)
{
    Node* node;
    sdword i;

    vrwSweepTrailRecord(ray);
    for (node = universe.RenderList.head;
         node != NULL && vrw.targetSweep.numTargets < VRW_MAX_SWEEP_TARGETS;
         node = node->next)
    {
        SpaceObjRotImpTarg* obj = (SpaceObjRotImpTarg*)listGetStructOfNode(node);
        vector toObj;
        real32 radius, tCentre, distSqr, margin;
        bool32 already = FALSE;

        if (!vrwAttackable(obj))
        {
            continue;
        }
        vecSub(toObj, obj->collInfo.collPosition, ray->origin);
        tCentre = vecDotProduct(toObj, ray->dir);
        if (tCentre < 0.0f)
        {
            continue;
        }
        radius = vrwHullRadius(obj);
        margin = radius * (VRW_SWEEP_MARGIN - 1.0f);
        radius += margin > VRW_PICK_MARGIN_MAX ? VRW_PICK_MARGIN_MAX : margin;
        radius += tCentre * VRW_SWEEP_CONE_TAN;
        distSqr = vecMagnitudeSquared(toObj) - tCentre * tCentre;
        if (distSqr > radius * radius)
        {
            continue;
        }
        for (i = 0; i < vrw.targetSweep.numTargets; i++)
        {
            if (vrw.targetSweep.TargetPtr[i] == obj)
            {
                already = TRUE;
                break;
            }
        }
        if (!already)
        {
            vrw.targetSweep.TargetPtr[vrw.targetSweep.numTargets++] = obj;
        }
    }
}

bool32 vrWorldSetRay(sdword hand, real32 const origin[3], real32 const dir[3], bool32 valid)
{
    vrwray* ray = &vrw.ray[hand];
    SpaceObjRotImpTarg* oldHover = ray->hover;

    /* One choke point for hiding the hands during a mission briefing: an
       invalid ray draws nothing, picks nothing, and so pulses nothing. */
    ray->valid = valid && vrw.worldValid && !vrWorldSensorsBriefing();
    ray->hover = NULL;
    ray->hoverBlob = NULL;
    ray->limitT = 0.0f;
    if (!ray->valid)
    {
        return FALSE;
    }
    vrw.dbgLocalPos[hand].x = origin[0];
    vrw.dbgLocalPos[hand].y = origin[1];
    vrw.dbgLocalPos[hand].z = origin[2];
    vrw.dbgLocalDir[hand].x = dir[0];
    vrw.dbgLocalDir[hand].y = dir[1];
    vrw.dbgLocalDir[hand].z = dir[2];
    vrwLocalToWorld(origin, &ray->origin);
    vrwLocalDirToWorld(dir, &ray->dir);
    if (vrWorldSensorsActive())
    {
        /* The map has its own contents. Picking the render list here would
           aim at ships drawn nowhere the player is looking - the main view
           is not even rendering while a manager holds it down. */
        ray->hoverBlob = vrwSensorsPick(ray, &ray->hover, &ray->hoverT);
        if (ray->hoverBlob == NULL)
        {
            ray->hoverT = 0.0f;
        }
    }
    else
    {
        ray->hover = vrwPick(ray, FALSE, oldHover, &ray->hoverT);
        /* With the overlay up the ships are still drawn and still the thing
           orders act on, so ship picking stays exactly as it was. The blob
           is picked alongside it, for the shell highlight and for region
           work - it never displaces a ship the player is aiming at. */
        if (vrw.sensorsOverlay)
        {
            vrw.ray[hand].hoverBlob = vrwSensorsPick(ray, NULL, NULL);
        }
    }
    if (hand == 1 && vrw.debugFrame % VRW_DEBUG_INTERVAL == 1)
    {
        vector backCam, backLocal, backCamDir, backLocalDir;
        real32 backMag, dirDot;

        vrwTransformPoint(vrw.lookatFwd, &ray->origin, &backCam);
        vrwTransformPoint(vrw.anchorFwd, &backCam, &backLocal);
        vrwTransformDir(vrw.lookatFwd, &ray->dir, &backCamDir);
        vrwTransformDir(vrw.anchorFwd, &backCamDir, &backLocalDir);
        backMag = fsqrt(backLocalDir.x * backLocalDir.x
                      + backLocalDir.y * backLocalDir.y
                      + backLocalDir.z * backLocalDir.z);
        if (backMag > 0.0f)
        {
            backLocalDir.x /= backMag;
            backLocalDir.y /= backMag;
            backLocalDir.z /= backMag;
        }
        dirDot = backLocalDir.x * vrw.dbgLocalDir[1].x
               + backLocalDir.y * vrw.dbgLocalDir[1].y
               + backLocalDir.z * vrw.dbgLocalDir[1].z;
        SDL_Log("VRDBG RAY frame=%u local=(%.4f %.4f %.4f) "
                "minusZ=(%.4f %.4f %.4f) world=(%.1f %.1f %.1f) "
                "dirW=(%.4f %.4f %.4f) hover=%d hitT=%.2f",
                (unsigned)vrw.debugFrame, origin[0], origin[1], origin[2],
                dir[0], dir[1], dir[2], ray->origin.x, ray->origin.y,
                ray->origin.z, ray->dir.x, ray->dir.y, ray->dir.z,
                ray->hover != NULL, ray->hover != NULL ? ray->hoverT : -1.0f);
        SDL_Log("VRDBG ROUNDTRIP frame=%u local*S=(%.2f %.2f %.2f) "
                "back=(%.2f %.2f %.2f) dirBack=(%.5f %.5f %.5f) dot=%.7f",
                (unsigned)vrw.debugFrame, origin[0] * vrw.scale,
                origin[1] * vrw.scale, origin[2] * vrw.scale,
                backLocal.x, backLocal.y, backLocal.z,
                backLocalDir.x, backLocalDir.y, backLocalDir.z, dirDot);
    }

    if (vrw.targetSweepActive && vrw.targetSweepPainting
        && hand == vrw.targetSweepHand)
    {
        vrwTargetSweepAccumulate(ray);
    }

    /* Move order rides the ray at the cursor depth. A controller has six
       degrees of freedom, so unlike the mouse pie plate this needs no
       horizontal plane to project onto - and therefore has no degenerate
       angle where the projection flies off across the map. */
    if (vrw.moveActive && hand == vrw.moveHand)
    {
        /* Point at something and the order goes there, whatever the zoom.
           Without this the reach is stuck near the seeded depth, which tracks
           camera distance - so close in, a beam pointing at a distant rock
           would drop the order a few hundred units from the hand. Drawing a
           path is exempt: a curve that snapped to passing ships would kink. */
        vrwMoveRecompute(hand);
    }
    return ray->hover != NULL && ray->hover != oldHover;
}

/* PC VR 0.32: the ship a hand's laser is on, or NULL */
void* vrWorldHandShip(sdword hand)
{
    SpaceObjRotImpTarg* obj;

    if (hand < 0 || hand >= VRW_HAND_COUNT || !vrw.ray[hand].valid)
    {
        return NULL;
    }
    obj = vrw.ray[hand].hover;
    if (obj == NULL || (obj->flags & SOF_Dead) || obj->objtype != OBJ_ShipType)
    {
        return NULL;
    }
    return obj;
}

bool32 vrWorldHandHasTarget(sdword hand)
{
    /* A blob counts. On the sensors map it is often the only thing there is
       to point at, and without it the beam would draw to infinity and the
       haptic tick would never fire over a sphere the size of a battle.
       Outside the map hoverBlob is always NULL, so nothing else changes. */
    /* PC VR 0.16: sensor spheres no longer count - only real objects */
    return vrw.ray[hand].valid && vrw.ray[hand].hover != NULL;
}

bool32 vrWorldSensorsOverlayActive(void)
{
    return vrw.sensorsOverlay;
}

blob* vrWorldSensorsHoverBlob(void)
{
    sdword hand;

    if (!vrWorldSensorsActive() && !vrw.sensorsOverlay)
    {
        return NULL;
    }
    for (hand = 0; hand < VRW_HAND_COUNT; hand++)
    {
        if (vrw.ray[hand].valid && vrw.ray[hand].hoverBlob != NULL)
        {
            return vrw.ray[hand].hoverBlob;
        }
    }
    return NULL;
}

bool32 vrWorldHandHasSelectable(sdword hand)
{
    SpaceObjRotImpTarg* obj = vrw.ray[hand].valid ? vrw.ray[hand].hover : NULL;

    return vrwPlayerShipSelectable(obj);
}

real32 vrWorldHandHitDistance(sdword hand)
{
    if (!vrWorldHandHasTarget(hand) || vrw.scale <= 0.0f)
    {
        return -1.0f;
    }
    return vrw.ray[hand].hoverT / vrw.scale;
}

/*-----------------------------------------------------------------------------
    PC VR 0.29: the listener. Sound is panned from where the player's head
    faces and faded by how far the head is from each ship, both in the game
    world - so turning the head moves sounds between the ears, and zooming
    in close to a ship makes it louder.
----------------------------------------------------------------------------*/
static struct
{
    bool32 valid;
    vector pos, fwd, right;
} vrwHead;

void vrWorldSetHead(real32 const pos[3], real32 const fwd[3], real32 const right[3], bool32 valid)
{
    vrwHead.valid = valid && vrw.worldValid;
    if (!vrwHead.valid)
    {
        return;
    }
    vrwLocalToWorld(pos, &vrwHead.pos);
    vrwLocalDirToWorld(fwd, &vrwHead.fwd);
    vrwLocalDirToWorld(right, &vrwHead.right);
}

bool32 vrWorldListener(void* posOut, void* fwdOut, void* rightOut)
{
    /* PC VR 0.33.4: not during a cutscene - the headset view isn't drawn, so
       the head's place in the battle is stale (detail levels, sparks and
       sound then follow the cutscene camera, as in the original game) */
    if (!vrwHead.valid || !vrw.worldValid || vrWorldSensorsActive() || vrCinemaActive())
    {
        return FALSE;
    }
    if (posOut != NULL)   *(vector*)posOut = vrwHead.pos;
    if (fwdOut != NULL)   *(vector*)fwdOut = vrwHead.fwd;
    if (rightOut != NULL) *(vector*)rightOut = vrwHead.right;
    return TRUE;
}

void vrWorldSetRayLimit(sdword hand, real32 metres)
{
    /* The game world and wrist screen are separate OpenXR layers. Stop the
       projection-layer beam just in front of the quad, then let the exact
       panel-space reticle drawn by vr.c finish the visual connection. */
    real32 visibleMetres = metres > 0.012f ? metres - 0.012f : metres;

    vrw.ray[hand].limitT = visibleMetres * vrw.scale;
}

void vrWorldSetIntent(sdword hand, vrworldintent intent)
{
    if (hand >= 0 && hand < VRW_HAND_COUNT
        && intent >= VRW_INTENT_IDLE && intent <= VRW_INTENT_INVALID)
    {
        vrw.ray[hand].intent = intent;
    }
}

/*-----------------------------------------------------------------------------
    Selection
----------------------------------------------------------------------------*/
/* PC VR 0.14: the selection answers, as it does to a mouse click */
static void vrwSelectionVoice(void)
{
    if (selSelected.numShips > 0 && selSelected.ShipPtr[0] != NULL)
    {
        speechEvent(selSelected.ShipPtr[0], COMM_Selection, 0);
    }
}

/* the plain question, for greying things out and colouring the beam */
static bool32 vrwOrdersLocked(void)
{
    return (universePause && !opPauseOrders) || mrDisabled;
}

static bool32 vrwOrdersBlocked(void)
{
    bool32 blocked = vrwOrdersLocked();

    /* PC VR 0.13: remember that an order was refused, so the player gets
       told why instead of a button that seems to do nothing */
    if (blocked && selSelected.numShips > 0)
    {
        vrw.ordersRefused = TRUE;
    }
    return blocked;
}

bool32 vrWorldTakeOrdersRefused(void)
{
    bool32 was = vrw.ordersRefused;

    vrw.ordersRefused = FALSE;
    return was;
}

char const* vrWorldOrdersLockReason(void)
{
    if (mrDisabled)
    {
        return "the mission has orders locked for now";
    }
    if (universePause && !opPauseOrders)
    {
        return "the game is paused";
    }
    return "";
}

bool32 vrWorldSelectClick(sdword hand, bool32 additive)
{
    SpaceObjRotImpTarg* obj = vrw.ray[hand].valid ? vrw.ray[hand].hover : NULL;
    bool32 changed = FALSE;

    if (!vrwPlayerShipSelectable(obj))
    {
        /* Only genuinely empty space clears the selection. Pointing at an
           enemy or a resource and pulling the trigger used to deselect the
           whole fleet, which is the opposite of what the mouse path does -
           there, clicking a hostile target orders the selection to act on it. */
        if (obj == NULL && !additive && selSelected.numShips > 0)
        {
            selSelectNone();
            ioUpdateShipTotals();
            changed = TRUE;
        }
        return changed;
    }

    if (additive)
    {
        if (selShipInSelection(selSelected.ShipPtr, selSelected.numShips, (Ship*)obj))
        {
            selSelectionRemoveSingleShip(&selSelected, (Ship*)obj);
        }
        else
        {
            selSelectionAddSingleShip(&selSelected, (Ship*)obj);
        }
        changed = TRUE;
    }
    else
    {
        changed = selSelected.numShips != 1 || selSelected.ShipPtr[0] != (Ship*)obj;
        selSelectionSetSingleShip((Ship*)obj);
    }
    ioUpdateShipTotals();
    /* PC VR 0.14: the ship answers, as it does to a mouse click */
    if (selShipInSelection(selSelected.ShipPtr, selSelected.numShips, (Ship*)obj))
    {
        speechEvent((Ship*)obj, COMM_Selection, 0);
    }
    return changed;
}

bool32 vrWorldSelectType(sdword hand, bool32 additive)
{
    SpaceObjRotImpTarg* obj = vrw.ray[hand].valid ? vrw.ray[hand].hover : NULL;
    Ship* target;
    Node* node;
    bool32 changed = FALSE;

    if (!vrwPlayerShipSelectable(obj))
    {
        return FALSE;
    }
    target = (Ship*)obj;
    if (!additive && selSelected.numShips > 0)
    {
        selSelectNone();
        changed = TRUE;
    }
    /* Match the desktop double-click feel by limiting the expansion to the
       current render list rather than selecting that type across the map. */
    for (node = universe.RenderList.head;
         node != NULL && selSelected.numShips < COMMAND_MAX_SHIPS;
         node = node->next)
    {
        SpaceObjRotImpTarg* candidate =
            (SpaceObjRotImpTarg*)listGetStructOfNode(node);

        if (vrwPlayerShipSelectable(candidate)
            && ((Ship*)candidate)->shiptype == target->shiptype
            && !selShipInSelection(selSelected.ShipPtr, selSelected.numShips,
                                   (Ship*)candidate))
        {
            selSelectionAddSingleShip(&selSelected, (Ship*)candidate);
            changed = TRUE;
        }
    }
    if (changed)
    {
        ioUpdateShipTotals();
        tutGameMessage("Game_SelectingRect");
        vrwSelectionVoice();
    }
    return changed;
}

/* How far down the beam to draw the brush. The capture cone is unbounded, so
   pick a reach the player can judge: the fleet's depth along the ray, since
   that is where their ships are and therefore where the width matters. */
static real32 vrwSweepReachFor(sdword hand)
{
    vrwray const* ray = &vrw.ray[hand];
    vector toFleet;
    real32 reach;

    if (selSelected.numShips > 0)
    {
        selCentrePointCompute();
    }
    vecSub(toFleet, selCentrePoint, ray->origin);
    reach = vecDotProduct(toFleet, ray->dir);
    return reach > 1000.0f ? reach : 3.0f * vrw.scale;      //else 3m of hologram
}

bool32 vrWorldSweepCommit(sdword hand, bool32 additive)
{
    sdword i;
    bool32 changed = FALSE;

    if (!vrw.sweepActive || hand != vrw.sweepHand)
    {
        return FALSE;
    }
    vrw.sweepActive = FALSE;
    if (!additive)
    {
        if (selSelected.numShips > 0)
        {
            selSelectNone();
            changed = TRUE;
        }
    }
    for (i = 0; i < vrw.sweepPreview.numShips; i++)
    {
        if (!selShipInSelection(selSelected.ShipPtr, selSelected.numShips, vrw.sweepPreview.ShipPtr[i]))
        {
            selSelectionAddSingleShip(&selSelected, vrw.sweepPreview.ShipPtr[i]);
            changed = TRUE;
        }
    }
    if (changed)
    {
        ioUpdateShipTotals();
        tutGameMessage("Game_SelectingRect");
        vrwSelectionVoice();
    }
    SDL_Log("VR: sweep brush caught %d ship(s), selection now %d (additive=%d)",
            (int)vrw.sweepPreview.numShips, (int)selSelected.numShips,
            (int)additive);
    vrw.sweepPreview.numShips = 0;
    vrw.sweepTrailCount = 0;
    return changed;
}

void vrWorldTargetSweepBegin(sdword hand)
{
    SpaceObjRotImpTarg* obj = vrw.ray[hand].valid ? vrw.ray[hand].hover : NULL;

    vrw.targetSweepActive = TRUE;
    vrw.targetSweepPainting = TRUE;
    vrw.targetSweepHand = hand;
    vrw.targetSweep.numTargets = 0;
    /* the two sweeps are mutually exclusive - one needs the trigger free, the
       other needs it during an order preview - so they share the brush state
       the gizmo draws from */
    vrw.sweepHand = hand;
    vrw.sweepTrailCount = 0;
    vrw.sweepReach = vrwSweepReachFor(hand);
    /* seed with whatever the order preview is already aimed at, so the first
       target does not have to be swept over a second time */
    if (vrwAttackable(obj))
    {
        vrw.targetSweep.TargetPtr[vrw.targetSweep.numTargets++] = obj;
    }
    SDL_Log("VR: attack target sweep begin, seeded %d",
            (int)vrw.targetSweep.numTargets);
}

void vrWorldTargetSweepPaint(bool32 painting)
{
    if (vrw.targetSweepActive)
    {
        vrw.targetSweepPainting = painting;
    }
}

sdword vrWorldTargetSweepCount(void)
{
    return vrw.targetSweepActive ? vrw.targetSweep.numTargets : 0;
}

bool32 vrWorldTargetSweepCommit(void)
{
    MaxSelection attackers;
    MaxAnySelection targets;

    if (!vrw.targetSweepActive)
    {
        return FALSE;
    }
    vrw.targetSweepActive = FALSE;
    vrw.targetSweepPainting = FALSE;
    targets = vrw.targetSweep;
    vrw.targetSweep.numTargets = 0;
    if (targets.numTargets == 0 || selSelected.numShips == 0
        || vrwOrdersBlocked())
    {
        return FALSE;
    }
    if (!MakeShipsAttackCapable((SelectCommand*)&attackers,
                                (SelectCommand*)&selSelected))
    {
        return FALSE;
    }
    /* the game's own filter decides what is legitimately shootable without a
       force-attack, exactly as the ctrl-band-box path does */
    MakeTargetsOnlyNonForceAttackTargets((SelectAnyCommand*)&targets,
                                         universe.curPlayerPtr);
    if (targets.numTargets == 0)
    {
        return FALSE;
    }
    MakeShipMastersIncludeSlaves((SelectCommand*)&targets);
    /* as for any fresh order: a follower still feeding move legs to these
       ships would otherwise override the attack a fraction of a second later */
    vrWorldPathCancel();
    clWrapAttack(&universe.mainCommandLayer, (SelectCommand*)&attackers,
                 (SelectAnyCommand*)&targets);
    tutGameMessage("Game_ClickAttack");
    SDL_Log("VR: multi-attack issued: %d ships -> %d targets",
            (int)attackers.numShips, (int)targets.numTargets);
    return TRUE;
}

void vrWorldTargetSweepCancel(void)
{
    vrw.targetSweepActive = FALSE;
    vrw.targetSweepPainting = FALSE;
    vrw.targetSweep.numTargets = 0;
}

/* PC VR 0.11: the band box. vr.c owns the geometry - a rectangle of view
   tangents in a frame fixed to the head when the box started - and this
   gathers what lies inside it, as seen from the eye. That is the desktop
   band-box exactly: a frustum, so depth does not matter. */
static bool32 vrwBoxContains(SpaceObjRotImpTarg const* obj, real32 const eye[3],
                             real32 const axes[3][3], real32 const rect[4])
{
    vector cam, local;
    real32 q[3], x, y, z;

    vrwTransformPoint(vrw.lookatFwd, &obj->collInfo.collPosition, &cam);
    vrwTransformPoint(vrw.anchorFwd, &cam, &local);
    q[0] = local.x / vrw.scale - eye[0];
    q[1] = local.y / vrw.scale - eye[1];
    q[2] = local.z / vrw.scale - eye[2];
    z = q[0] * axes[2][0] + q[1] * axes[2][1] + q[2] * axes[2][2];
    if (!(z > 0.01f))
    {
        return FALSE;
    }
    x = (q[0] * axes[0][0] + q[1] * axes[0][1] + q[2] * axes[0][2]) / z;
    y = (q[0] * axes[1][0] + q[1] * axes[1][1] + q[2] * axes[1][2]) / z;
    return x >= rect[0] && x <= rect[2] && y >= rect[1] && y <= rect[3];
}

sdword vrWorldBoxUpdate(bool32 attack, real32 const eye[3],
                        real32 const axes[3][3], real32 const rect[4])
{
    Node* node;

    vrw.boxActive = vrw.worldValid && vrw.scale > 0.0f;
    vrw.boxAttack = attack;
    vrw.sweepPreview.numShips = 0;
    vrw.targetSweep.numTargets = 0;
    if (!vrw.boxActive)
    {
        return 0;
    }
    for (node = universe.RenderList.head; node != NULL; node = node->next)
    {
        SpaceObjRotImpTarg* obj = (SpaceObjRotImpTarg*)listGetStructOfNode(node);

        if (attack)
        {
            if (vrw.targetSweep.numTargets >= VRW_MAX_SWEEP_TARGETS)
            {
                break;
            }
            if (vrwAttackable(obj) && obj->objtype == OBJ_ShipType
                && vrwBoxContains(obj, eye, axes, rect))
            {
                vrw.targetSweep.TargetPtr[vrw.targetSweep.numTargets++] = obj;
            }
        }
        else
        {
            if (vrw.sweepPreview.numShips >= COMMAND_MAX_SHIPS)
            {
                break;
            }
            if (vrwPlayerShipSelectable(obj) && vrwBoxContains(obj, eye, axes, rect))
            {
                vrw.sweepPreview.ShipPtr[vrw.sweepPreview.numShips++] = (Ship*)obj;
            }
        }
    }
    return attack ? vrw.targetSweep.numTargets : vrw.sweepPreview.numShips;
}

bool32 vrWorldBoxCommit(sdword hand, bool32 additive)
{
    bool32 issued;

    if (!vrw.boxActive)
    {
        return FALSE;
    }
    vrw.boxActive = FALSE;
    if (vrw.boxAttack)
    {
        vrw.targetSweepActive = TRUE;
        issued = vrWorldTargetSweepCommit();
        SDL_Log("VR: attack box issued=%d", (int)issued);
        return issued;
    }
    vrw.sweepActive = TRUE;
    vrw.sweepHand = hand;
    return vrWorldSweepCommit(hand, additive);
}

void vrWorldBoxCancel(void)
{
    vrw.boxActive = FALSE;
    vrw.sweepPreview.numShips = 0;
    vrw.targetSweep.numTargets = 0;
}

static bool32 vrwInBox(SpaceObjRotImpTarg const* obj)
{
    sdword i;

    if (!vrw.boxActive)
    {
        return FALSE;
    }
    if (vrw.boxAttack)
    {
        for (i = 0; i < vrw.targetSweep.numTargets; i++)
        {
            if (vrw.targetSweep.TargetPtr[i] == obj) return TRUE;
        }
        return FALSE;
    }
    return selShipInSelection(vrw.sweepPreview.ShipPtr, vrw.sweepPreview.numShips,
                              (Ship*)obj);
}

void vrWorldSweepCancel(void)
{
    vrw.sweepActive = FALSE;
    vrw.sweepPreview.numShips = 0;
    vrw.sweepTrailCount = 0;
}

/*-----------------------------------------------------------------------------
    Orders
----------------------------------------------------------------------------*/
/* PC VR 0.20: guard is the right shoulder button - see vrWorldGuardPointed */
static SpaceObjRotImpTarg* vrwNearestShipToRay(vrwray const* ray, bool32 enemiesOnly);
static bool32 vrwBoxContains(SpaceObjRotImpTarg const* obj, real32 const eye[3],
                             real32 const axes[3][3], real32 const rect[4]);
static bool32 vrwGuardTool = FALSE;

/* can 'obj' be guarded by the current selection? */
static bool32 vrwGuardable(SpaceObjRotImpTarg const* obj)
{
    MaxSelection capable;

    if (obj == NULL || obj->objtype != OBJ_ShipType || (obj->flags & SOF_Dead)
        || selSelected.numShips == 0 || vrwOrdersLocked())
    {
        return FALSE;
    }
    if (!(((Ship*)obj)->playerowner == universe.curPlayerPtr
          || allianceIsShipAlly((Ship*)obj, universe.curPlayerPtr))
        || ShipInSelection((SelectCommand*)&selSelected, (Ship*)obj))
    {
        return FALSE;
    }
    capable = selSelected;
    MakeShipsGuardCapable((SelectCommand*)&capable);
    return capable.numShips > 0;
}

/* the selection guards 'targets' (as Homeworld's guard click / guard box) */
static bool32 vrwGuardThese(MaxSelection* targets)
{
    MaxSelection guards;

    if (targets->numShips == 0 || selSelected.numShips == 0 || vrwOrdersBlocked())
    {
        return FALSE;
    }
    guards = selSelected;
    MakeShipsGuardCapable((SelectCommand*)&guards);
    if (guards.numShips == 0)
    {
        return FALSE;
    }
    MakeShipMastersIncludeSlaves((SelectCommand*)targets);
    vrWorldPathCancel();
    speechEvent(guards.ShipPtr[0], COMM_Guard, 0);
    clWrapProtect(&universe.mainCommandLayer, (SelectCommand*)&guards,
                  (ProtectCommand*)targets);
    tutGameMessage("Game_ClickGuard");
    SDL_Log("VR: %d ship(s) guard %d ship(s) (first %s)", (int)guards.numShips,
            (int)targets->numShips, ShipTypeToStr(targets->ShipPtr[0]->shiptype));
    return TRUE;
}

void vrWorldSetGuardTool(bool32 active)
{
    vrwGuardTool = active;
}

bool32 vrWorldGuardPointed(sdword hand)
{
    vrwray const* ray;
    SpaceObjRotImpTarg* obj;
    MaxSelection one;

    if (hand < 0 || hand >= VRW_HAND_COUNT || !vrw.worldValid)
    {
        return FALSE;
    }
    ray = &vrw.ray[hand];
    if (!ray->valid)
    {
        return FALSE;
    }
    obj = ray->hover;
    if (!vrwGuardable(obj))
    {
        SpaceObjRotImpTarg* nearShip = vrwNearestShipToRay(ray, FALSE);

        obj = vrwGuardable(nearShip) ? nearShip : NULL;
    }
    if (obj == NULL)
    {
        SDL_Log("VR: guard - nothing guardable under the laser");
        return FALSE;
    }
    one.numShips = 1;
    one.ShipPtr[0] = (Ship*)obj;
    return vrwGuardThese(&one);
}

bool32 vrWorldGuardBox(real32 const eye[3], real32 const axes[3][3], real32 const rect[4])
{
    Node* node;
    MaxSelection group;

    if (!vrw.worldValid || vrw.scale <= 0.0f)
    {
        return FALSE;
    }
    group.numShips = 0;
    for (node = universe.RenderList.head;
         node != NULL && group.numShips < COMMAND_MAX_SHIPS; node = node->next)
    {
        SpaceObjRotImpTarg* obj = (SpaceObjRotImpTarg*)listGetStructOfNode(node);

        if (vrwGuardable(obj) && vrwBoxContains(obj, eye, axes, rect))
        {
            group.ShipPtr[group.numShips++] = (Ship*)obj;
        }
    }
    if (group.numShips == 0)
    {
        SDL_Log("VR: guard box - no ships of yours inside");
        return FALSE;
    }
    return vrwGuardThese(&group);
}

vrworldintent vrWorldContextIntent(sdword hand)
{
    SpaceObjRotImpTarg* obj = vrw.ray[hand].valid ? vrw.ray[hand].hover : NULL;
    MaxSelection capable;

    if (obj == NULL)
    {
        return VRW_INTENT_MOVE;
    }
    if (selSelected.numShips == 0 || vrwOrdersLocked())
    {
        return VRW_INTENT_INVALID;
    }
    /* Single-click-special ships take precedence, as in mrObjectClick: a
       Salvage Corvette pointed at a derelict salvages it, a Repair Corvette
       at a damaged ship repairs it. Checked before the plain harvest and
       attack cases because the same target means something different when
       these ships are in the selection. */
    if (obj->objtype == OBJ_ShipType || obj->objtype == OBJ_DerelictType)
    {
        if (MakeShipsSingleClickSpecialCapable((SelectCommand*)&capable,
                                               (SelectCommand*)&selSelected))
        {
            MaxAnySelection targets;

            targets.numTargets = 1;
            targets.TargetPtr[0] = obj;
            if (ShiptypeInSelection((SelectCommand*)&capable, SalCapCorvette))
            {
                MakeTargetsSalvageable((SelectAnyCommand*)&targets,
                                       universe.curPlayerPtr);
            }
            else
            {
                MakeTargetsOnlyNonForceAttackTargets((SelectAnyCommand*)&targets,
                                                     universe.curPlayerPtr);
            }
            if (targets.numTargets > 0)
            {
                return VRW_INTENT_SPECIAL;
            }
        }
    }
    if (obj->objtype == OBJ_AsteroidType || obj->objtype == OBJ_DustType
        || obj->objtype == OBJ_GasType)
    {
        return MakeShipsHarvestCapable((SelectCommand*)&capable,
                                       (SelectCommand*)&selSelected)
             ? VRW_INTENT_HARVEST : VRW_INTENT_INVALID;
    }
    if (obj->objtype != OBJ_ShipType)
    {
        return VRW_INTENT_INVALID;
    }
    if (((Ship*)obj)->playerowner == universe.curPlayerPtr)
    {
        if (!((Ship*)obj)->staticinfo->canReceiveSomething)
        {
            return VRW_INTENT_INVALID;
        }
        capable = selSelected;
        makeShipsDockCapable((SelectCommand*)&capable);
        return capable.numShips > 0 ? VRW_INTENT_DOCK : VRW_INTENT_INVALID;
    }
    if (allianceIsShipAlly((Ship*)obj, universe.curPlayerPtr))
    {
        return VRW_INTENT_INVALID;
    }
    return MakeShipsAttackCapable((SelectCommand*)&capable,
                                  (SelectCommand*)&selSelected)
         ? VRW_INTENT_ATTACK : VRW_INTENT_INVALID;
}

bool32 vrWorldContextOrder(sdword hand)
{
    SpaceObjRotImpTarg* obj = vrw.ray[hand].valid ? vrw.ray[hand].hover : NULL;
    MaxSelection tempSelection;
    vrworldintent intent = vrWorldContextIntent(hand);

    if (obj != NULL && vrwOrdersBlocked())
    {
        return FALSE;                                       //says why on the HUD
    }
    if (obj == NULL || intent == VRW_INTENT_MOVE || intent == VRW_INTENT_INVALID)
    {
        return FALSE;
    }
    /* a fresh order supersedes whatever path was being flown */
    vrWorldPathCancel();

    if (intent == VRW_INTENT_HARVEST)
    {                                                       //harvest
        if (MakeShipsHarvestCapable((SelectCommand*)&tempSelection, (SelectCommand*)&selSelected))
        {
            clWrapCollectResource(&universe.mainCommandLayer, (SelectCommand*)&tempSelection,
                                  (Resource*)obj);
            tutGameMessage("Game_ClickHarvest");
            return TRUE;
        }
        return FALSE;
    }

    if (intent == VRW_INTENT_SPECIAL)
    {                                                       //salvage / repair / support
        MaxAnySelection targets;

        if (!MakeShipsSingleClickSpecialCapable((SelectCommand*)&tempSelection,
                                                (SelectCommand*)&selSelected))
        {
            return FALSE;
        }
        targets.numTargets = 1;
        targets.TargetPtr[0] = obj;
        if (ShiptypeInSelection((SelectCommand*)&tempSelection, SalCapCorvette))
        {
            MakeTargetsSalvageable((SelectAnyCommand*)&targets,
                                   universe.curPlayerPtr);
        }
        else
        {
            MakeTargetsOnlyNonForceAttackTargets((SelectAnyCommand*)&targets,
                                                 universe.curPlayerPtr);
        }
        if (targets.numTargets == 0)
        {
            return FALSE;
        }
        clWrapSpecial(&universe.mainCommandLayer, (SelectCommand*)&tempSelection,
                      (SpecialCommand*)&targets);
        return TRUE;
    }

    if (intent == VRW_INTENT_DOCK)
    {                                                       //own ship: dock at it
        tempSelection = selSelected;
        makeShipsDockCapable((SelectCommand*)&tempSelection);
        if (tempSelection.numShips > 0)
        {
            clWrapDock(&universe.mainCommandLayer, (SelectCommand*)&tempSelection,
                       DOCK_AT_SPECIFIC_SHIP, (Ship*)obj);
            tutGameMessage("Game_DoubleClickDock");
            return TRUE;
        }
        return FALSE;
    }

    /* non-allied enemy: attack */
    if (intent == VRW_INTENT_ATTACK
        && MakeShipsAttackCapable((SelectCommand*)&tempSelection,
                                  (SelectCommand*)&selSelected))
    {
        MaxAnySelection attackOne;

        attackOne.numTargets = 1;
        attackOne.TargetPtr[0] = obj;
        MakeShipMastersIncludeSlaves((SelectCommand*)&attackOne);
        clWrapAttack(&universe.mainCommandLayer, (SelectCommand*)&tempSelection,
                     (SelectAnyCommand*)&attackOne);
        tutGameMessage("Game_ClickAttack");
        return TRUE;
    }
    return FALSE;
}

/* PC VR 0.13: aim help for the attack button. Fighters are small and fast,
   so if the beam is not on something attackable, take the enemy ship
   nearest the beam within a wider cone than selection uses. */
#define VRW_ATTACK_ASSIST_TAN 0.10f      /* about 6 degrees */
/* the ship nearest the beam within the assist cone; enemiesOnly limits it
   to things the attack button may shoot */
static SpaceObjRotImpTarg* vrwNearestShipToRay(vrwray const* ray, bool32 enemiesOnly)
{
    SpaceObjRotImpTarg* best = NULL;
    real32 bestTan = VRW_ATTACK_ASSIST_TAN;
    Node* node;

    for (node = universe.RenderList.head; node != NULL; node = node->next)
    {
        SpaceObjRotImpTarg* obj = (SpaceObjRotImpTarg*)listGetStructOfNode(node);
        vector to;
        real32 along, off, tanOff;

        if (obj->objtype != OBJ_ShipType || (obj->flags & SOF_Dead)
            || (enemiesOnly && !vrwAttackable(obj))
            || ((Ship*)obj)->shiptype == Drone
            || ((obj->flags & SOF_Cloaked)
                && ((Ship*)obj)->playerowner != universe.curPlayerPtr
                && !proximityCanPlayerSeeShip(universe.curPlayerPtr, (Ship*)obj)))
        {
            continue;
        }
        vecSub(to, obj->collInfo.collPosition, ray->origin);
        along = vecDotProduct(to, ray->dir);
        if (along <= 0.0f)
        {
            continue;
        }
        off = vecMagnitudeSquared(to) - along * along;
        off = off > 0.0f ? fsqrt(off) : 0.0f;
        off -= vrwHullRadius(obj);                          //edge, not centre
        tanOff = (off > 0.0f ? off : 0.0f) / along;
        if (tanOff < bestTan)
        {
            bestTan = tanOff;
            best = obj;
        }
    }
    return best;
}

static SpaceObjRotImpTarg* vrwAttackTarget(sdword hand)
{
    vrwray const* ray = &vrw.ray[hand];

    if (!ray->valid)
    {
        return NULL;
    }
    if (vrwAttackable(ray->hover))
    {
        return ray->hover;
    }
    return vrwNearestShipToRay(ray, TRUE);
}

bool32 vrWorldHandAttackable(sdword hand)
{
    SpaceObjRotImpTarg* obj = vrwAttackTarget(hand);
    MaxSelection capable;

    return vrwAttackable(obj) && selSelected.numShips > 0
        && !vrwOrdersLocked()
        && MakeShipsAttackCapable((SelectCommand*)&capable,
                                  (SelectCommand*)&selSelected) != 0;
}

/* Deliberately built on the same two filters the swept multi-attack uses -
   vrwAttackable to decide what the ray may pick up, then the game's own
   MakeTargetsOnlyNonForceAttackTargets to decide what may be shot without a
   force-attack. One target or twenty, the button means the same thing. */
/* while the attack button is held (before the box opens), light up the
   ship a tap would attack; hand < 0 clears it */
void vrWorldAttackPreview(sdword hand)
{
    vrw.attackPreview = (hand >= 0 && hand < VRW_HAND_COUNT) ? vrwAttackTarget(hand) : NULL;
}

bool32 vrWorldAttackOrder(sdword hand)
{
    SpaceObjRotImpTarg* obj = vrwAttackTarget(hand);
    MaxSelection attackers;
    MaxAnySelection targets;

    if (!vrwAttackable(obj) || selSelected.numShips == 0 || vrwOrdersBlocked())
    {
        return FALSE;
    }
    if (!MakeShipsAttackCapable((SelectCommand*)&attackers,
                                (SelectCommand*)&selSelected))
    {
        return FALSE;
    }
    targets.numTargets = 1;
    targets.TargetPtr[0] = obj;
    MakeTargetsOnlyNonForceAttackTargets((SelectAnyCommand*)&targets,
                                         universe.curPlayerPtr);
    if (targets.numTargets == 0)
    {
        return FALSE;
    }
    MakeShipMastersIncludeSlaves((SelectCommand*)&targets);
    /* a fresh order supersedes whatever path was being flown */
    vrWorldPathCancel();
    clWrapAttack(&universe.mainCommandLayer, (SelectCommand*)&attackers,
                 (SelectAnyCommand*)&targets);
    tutGameMessage("Game_ClickAttack");
    SDL_Log("VR: attack issued: %d ship(s) -> 1 target",
            (int)attackers.numShips);
    return TRUE;
}

bool32 vrWorldMoveBegin(sdword hand)
{
    vrwray const* ray = &vrw.ray[hand];
    vector toSelection;

    if (selSelected.numShips == 0 || vrwOrdersBlocked() || !ray->valid)
    {
        SDL_Log("VR: no move preview: selected=%d paused=%d disabled=%d ray=%d",
                (int)selSelected.numShips, (int)universePause, (int)mrDisabled,
                (int)ray->valid);
        return FALSE;
    }
    selCentrePointCompute();
    vrw.moveActive = TRUE;
    vrw.moveAimFresh = TRUE;
    vrw.moveHand = hand;
    vrw.cursorManual = FALSE;
    vrw.movePlaneZ = selCentrePoint.z;
    vrw.moveHeight = 0.0f;
    vrw.moveSnapped = FALSE;
    vrw.moveDestination = selCentrePoint;

    /* Seed the depth at the fleet's own, measured ALONG the ray rather than
       straight-line to the centroid. Straight-line puts the cursor on a
       sphere around the hand, so aiming away from the fleet drops the cursor
       off the fleet's depth and the destination appears to lunge. Projecting
       onto the ray instead starts it level with the ships wherever you point.

       Note there is deliberately no ray-pick here: this is only reached when
       the beam is on empty space (vrWorldContextIntent only yields
       VRW_INTENT_MOVE for a NULL hover), so a pick could only ever miss. */
    vecSub(toSelection, selCentrePoint, ray->origin);
    vrw.cursorDist = vecDotProduct(toSelection, ray->dir);
    if (!(vrw.cursorDist > VRW_CURSOR_MIN))
    {
        /* pointing away from the fleet: fall back to its true distance */
        vrw.cursorDist = fsqrt(vecMagnitudeSquared(toSelection));
        if (!(vrw.cursorDist > VRW_CURSOR_MIN))
        {
            vrw.cursorDist = VRW_CURSOR_MIN;
        }
    }
    vrwMoveRecompute(hand);
    SDL_Log("VR: move begun on the plane %.0f along the beam (fleet %.0f away)",
            vrw.cursorDist, fsqrt(vecMagnitudeSquared(toSelection)));
    tutGameMessage("Game_Move");
    return TRUE;
}

/* depthDelta is a fractional change for this frame: it scales the cursor
   distance rather than adding a height, so the same flick feels equally
   responsive whether the fleet is 2000 or 60000 units out. */
void vrWorldMoveUpdate(sdword hand, real32 depthDelta)
{
    if (!vrw.moveActive || hand != vrw.moveHand)
    {
        return;
    }
    if (depthDelta != 0.0f)
    {
        /* PC VR 0.10: the stick raises and lowers the destination off the
           movement plane, Homeworld's height. depthDelta is a fraction of
           the camera distance, so it feels the same at any zoom. */
        real32 range = vrwActualCamera()->distance;

        vrw.cursorManual = TRUE;
        vrw.moveHeight += depthDelta * (range > 100.0f ? range : 100.0f);
        vrwMoveRecompute(hand);
        tutGameMessage("Game_MoveZ");
    }
    else
    {
        tutGameMessage("Game_MoveXY");
    }
}

bool32 vrWorldMoveCommit(void)
{
    if (!vrw.moveActive)
    {
        return FALSE;
    }
    vrw.moveActive = FALSE;
    if (selSelected.numShips == 0 || vrwOrdersBlocked())
    {
        return FALSE;
    }
    vrWorldPathCancel();                //a plain move replaces a flown path
    MakeShipsMobile((SelectCommand*)&selSelected);
    if (selSelected.numShips > 0)
    {
        clWrapMove(&universe.mainCommandLayer, (SelectCommand*)&selSelected,
                   selCentrePoint, vrw.moveDestination);
        tutGameMessage("Game_MoveIssued");
        /* The pilots acknowledge, as they do on the desktop path. NOT
           UI_MoveChimes, which is the movement GUI's proximity click while
           a destination is being placed rather than a confirmation that one
           was taken - a plausible-looking wrong answer. In a headset this
           matters more than on a monitor: the destination is often behind
           you or across the room, so the callback is frequently the only
           sign the order landed. */
        speechEvent(selSelected.ShipPtr[0], COMM_Move, 0);
        return TRUE;
    }
    return FALSE;
}

void vrWorldMoveCancel(void)
{
    if (vrw.moveActive)
    {
        vrw.moveActive = FALSE;
        tutGameMessage("Game_MoveQuit");
    }
}

bool32 vrWorldMoveActive(void)
{
    return vrw.moveActive;
}

/* The move preview is sitting on an object: release should give the
   object's own order (go to, dock, harvest, salvage, attack) instead. */
bool32 vrWorldMoveSnapped(void)
{
    return vrw.moveActive && vrw.moveSnapped;
}

real32 vrWorldCursorDist(void)
{
    return vrw.cursorDist;
}

/*-----------------------------------------------------------------------------
    Freehand flight paths

    Homeworld has no waypoint order. MoveCommand is one heading and one
    destination, and clMove either overwrites them or replaces the command
    outright; there is no list and no "and then". So a drawn curve has to be
    flown from out here.

    Not as a chain of destinations, though. Handing the fleet each point in
    turn and waiting for it to arrive fails twice over: ChangeOrderToMove runs
    InitShipsForAI, which zeroes ship->aistate and drops every hull back into
    STATE_POINT_IN_DIRECTION - a brake and a pivot at every point - and the
    arrival radius needed to make a spread-out group ever count as "there"
    is wider than the gap between the points, so they are consumed as fast as
    the clock ticks and the curve evaporates.

    Instead the curve is a carrot. One destination slides along it, kept a
    lead distance ahead of where the fleet has actually got to, and the
    command layer is steered rather than re-ordered: move.destination, the
    heading and each ship's moveTo are written directly, leaving aistate
    alone, so nothing pivots, no engine restarts and nothing flashes. The
    ships are always chasing a point far enough ahead to be worth full
    throttle, and always one that lies on the drawn curve.

    Steering the command layer behind its own back is a single-player liberty:
    in a network game orders have to travel as orders, so there the follower
    falls back to a rate-limited clWrapMove and accepts the pivots.

    The stroke itself is a centripetal Catmull-Rom spline through the swept
    points, resampled to even arc length so that "the point s units along"
    costs one divide and one lerp however fast the hand moved.
----------------------------------------------------------------------------*/
static real32 vrwDistance(vector const* a, vector const* b)
{
    vector d;

    vecSub(d, *a, *b);
    return fsqrt(vecMagnitudeSquared(d));
}

static void vrwLerp(vector* out, vector const* a, vector const* b, real32 s)
{
    out->x = a->x + (b->x - a->x) * s;
    out->y = a->y + (b->y - a->y) * s;
    out->z = a->z + (b->z - a->z) * s;
}

/* Centripetal Catmull-Rom through p1..p2, with p0/p3 setting the tangents.

   The uniform form this replaced spaces its knots evenly no matter how far
   apart the points actually are. A hand that slows through a turn and speeds
   up out of it lays down a short segment next to a long one, and uniform
   knots answer that with an overshoot: the curve bulges past the point it is
   meant to pass through, and where the stroke doubles back it ties a small
   loop. Both read as the path "wobbling" rather than curving.

   Spacing the knots by the square root of chord length (alpha = 0.5, the
   centripetal case) is the standard cure and is provably free of cusps and
   self-intersections, whatever the sampling does. Evaluated with the
   Barry-Goldman pyramid, which stays well behaved as intervals get small. */
static void vrwSpline(vector const* p0, vector const* p1, vector const* p2,
                      vector const* p3, real32 t, vector* out)
{
    real32 t0, t1, t2, t3, tt;
    vector a1, a2, a3, b1, b2;

    /* knot spacing: sqrt of chord length, floored so coincident samples
       cannot divide by zero */
    t0 = 0.0f;
    t1 = t0 + fsqrt(vrwDistance(p0, p1));
    t2 = t1 + fsqrt(vrwDistance(p1, p2));
    t3 = t2 + fsqrt(vrwDistance(p2, p3));
    if (t1 - t0 < VRW_PATH_KNOT_MIN) t1 = t0 + VRW_PATH_KNOT_MIN;
    if (t2 - t1 < VRW_PATH_KNOT_MIN) t2 = t1 + VRW_PATH_KNOT_MIN;
    if (t3 - t2 < VRW_PATH_KNOT_MIN) t3 = t2 + VRW_PATH_KNOT_MIN;

    tt = t1 + t * (t2 - t1);

    vrwLerp(&a1, p0, p1, (tt - t0) / (t1 - t0));
    vrwLerp(&a2, p1, p2, (tt - t1) / (t2 - t1));
    vrwLerp(&a3, p2, p3, (tt - t2) / (t3 - t2));
    vrwLerp(&b1, &a1, &a2, (tt - t0) / (t2 - t0));
    vrwLerp(&b2, &a2, &a3, (tt - t1) / (t3 - t1));
    vrwLerp(out, &b1, &b2, (tt - t1) / (t2 - t1));
}

/* Hand tremor rides on the samples at a far higher frequency than the shape
   being drawn, and an interpolating spline is obliged to reproduce every
   wobble of it faithfully. A couple of [1 2 1] passes first, with the ends
   pinned so the stroke still starts and finishes exactly where the hand did,
   means the spline draws the stroke that was intended. */
static void vrwPathSmoothSamples(void)
{
    vector smoothed[VRW_PATH_MAX_SAMPLES];
    sdword i, pass;

    if (vrw.pathSampleCount < 3)
    {
        return;
    }
    for (pass = 0; pass < VRW_PATH_SMOOTH_PASSES; pass++)
    {
        smoothed[0] = vrw.pathSample[0];
        smoothed[vrw.pathSampleCount - 1] = vrw.pathSample[vrw.pathSampleCount - 1];
        for (i = 1; i + 1 < vrw.pathSampleCount; i++)
        {
            smoothed[i].x = (vrw.pathSample[i - 1].x
                             + 2.0f * vrw.pathSample[i].x
                             + vrw.pathSample[i + 1].x) * 0.25f;
            smoothed[i].y = (vrw.pathSample[i - 1].y
                             + 2.0f * vrw.pathSample[i].y
                             + vrw.pathSample[i + 1].y) * 0.25f;
            smoothed[i].z = (vrw.pathSample[i - 1].z
                             + 2.0f * vrw.pathSample[i].z
                             + vrw.pathSample[i + 1].z) * 0.25f;
        }
        memcpy(vrw.pathSample, smoothed,
               sizeof(vector) * (size_t)vrw.pathSampleCount);
    }
}

/* Point at parameter t within raw segment index, ends clamped */
static void vrwSplineAt(sdword segment, real32 t, vector* out)
{
    sdword last = vrw.pathSampleCount - 1;
    sdword i0 = segment - 1 < 0 ? 0 : segment - 1;
    sdword i1 = segment;
    sdword i2 = segment + 1 > last ? last : segment + 1;
    sdword i3 = segment + 2 > last ? last : segment + 2;

    vrwSpline(&vrw.pathSample[i0], &vrw.pathSample[i1], &vrw.pathSample[i2],
              &vrw.pathSample[i3], t, out);
}

/* Halve the stroke in place when it fills up, so an arbitrarily long sweep
   keeps being recorded at progressively coarser resolution. */
static void vrwPathDecimate(void)
{
    sdword i, kept = 0;

    for (i = 0; i < vrw.pathSampleCount; i += 2)
    {
        vrw.pathSample[kept++] = vrw.pathSample[i];
    }
    vrw.pathSampleCount = kept;
    vrw.pathMinSampleDist *= 2.0f;
}

void vrWorldPathBegin(sdword hand)
{
    if (!vrw.moveActive || hand != vrw.moveHand)
    {
        return;
    }
    /* A new stroke replaces whatever was being flown. They share pathPoint,
       so leaving the follower running would have it indexing a curve that is
       being overwritten - and drawing a fresh route is the player saying the
       old one is finished with anyway. */
    vrWorldPathCancel();
    vrw.pathDrawing = TRUE;
    vrw.pathHand = hand;
    vrw.pathSampleCount = 0;
    vrw.pathCount = 0;
    vrw.pathSpacing = 0.0f;
    /* start fine: a short stroke should keep its shape, and decimation
       coarsens this on demand for long ones */
    vrw.pathMinSampleDist = 0.03f * vrw.scale;
    vrw.pathSample[vrw.pathSampleCount++] = vrw.moveDestination;
    SDL_Log("VR: path draw begin hand=%d minSample=%.1f", (int)hand,
            vrw.pathMinSampleDist);
}

void vrWorldPathSample(sdword hand)
{
    vector const* point = &vrw.moveDestination;

    if (!vrw.pathDrawing || hand != vrw.pathHand)
    {
        return;
    }
    if (vrw.pathSampleCount > 0
        && vrwDistance(point, &vrw.pathSample[vrw.pathSampleCount - 1])
           < vrw.pathMinSampleDist)
    {
        return;
    }
    if (vrw.pathSampleCount >= VRW_PATH_MAX_SAMPLES)
    {
        vrwPathDecimate();
    }
    vrw.pathSample[vrw.pathSampleCount++] = *point;
}

/* The point a given arc length along the curve. Even spacing is what buys
   this: no table search, just an index and a fraction. */
static void vrwPathPointAt(real32 s, vector* out)
{
    sdword i;
    real32 f;

    if (vrw.pathCount <= 0)
    {
        vecZeroVector(*out);
        return;
    }
    if (s <= 0.0f || vrw.pathSpacing <= 0.0f)
    {
        *out = vrw.pathPoint[0];
        return;
    }
    i = (sdword)(s / vrw.pathSpacing);
    if (i >= vrw.pathCount - 1)
    {
        *out = vrw.pathPoint[vrw.pathCount - 1];
        return;
    }
    f = (s - (real32)i * vrw.pathSpacing) / vrw.pathSpacing;
    vrwLerp(out, &vrw.pathPoint[i], &vrw.pathPoint[i + 1], f);
}

/* Trigger released: smooth the stroke and resample it to even arc length. */
bool32 vrWorldPathFinishStroke(void)
{
    sdword segment, step, emitted;
    real32 total = 0.0f, spacing, acc = 0.0f;
    vector previous, current;

    if (!vrw.pathDrawing)
    {
        return FALSE;
    }
    vrw.pathDrawing = FALSE;
    vrw.pathCount = 0;
    vrw.pathLength = 0.0f;
    vrw.pathSpacing = 0.0f;
    if (vrw.pathSampleCount < 2)
    {
        SDL_Log("VR: path stroke too short (%d samples)",
                (int)vrw.pathSampleCount);
        return FALSE;
    }

    vrwPathSmoothSamples();

    /* pass one: how long the smoothed curve actually is */
    previous = vrw.pathSample[0];
    for (segment = 0; segment + 1 < vrw.pathSampleCount; segment++)
    {
        for (step = 1; step <= VRW_PATH_SPLINE_STEPS; step++)
        {
            vrwSplineAt(segment, (real32)step / (real32)VRW_PATH_SPLINE_STEPS,
                        &current);
            total += vrwDistance(&previous, &current);
            previous = current;
        }
    }
    spacing = total / (real32)(VRW_PATH_MAX_POINTS - 1);
    if (total <= 0.0f || spacing <= 0.0f)
    {
        return FALSE;
    }

    /* Pass two: emit a point at every multiple of the spacing, interpolating
       within whichever spline step straddles it. Walking the curve a second
       time rather than keeping the thousand-odd fine points around - they are
       only wanted for their lengths, and this is not a hot path. */
    vrw.pathPoint[0] = vrw.pathSample[0];
    emitted = 1;
    previous = vrw.pathSample[0];
    for (segment = 0; segment + 1 < vrw.pathSampleCount; segment++)
    {
        for (step = 1; step <= VRW_PATH_SPLINE_STEPS; step++)
        {
            real32 segLen;

            vrwSplineAt(segment, (real32)step / (real32)VRW_PATH_SPLINE_STEPS,
                        &current);
            segLen = vrwDistance(&previous, &current);
            while (emitted < VRW_PATH_MAX_POINTS - 1 && segLen > 0.0f
                   && (real32)emitted * spacing <= acc + segLen)
            {
                real32 f = ((real32)emitted * spacing - acc) / segLen;

                vrwLerp(&vrw.pathPoint[emitted], &previous, &current, f);
                emitted++;
            }
            acc += segLen;
            previous = current;
        }
    }
    /* rounding can leave the tail a point or two short; pad, then finish
       exactly where the hand stopped */
    while (emitted < VRW_PATH_MAX_POINTS)
    {
        vrw.pathPoint[emitted++] = previous;
    }
    vrw.pathPoint[VRW_PATH_MAX_POINTS - 1] =
        vrw.pathSample[vrw.pathSampleCount - 1];
    vrw.pathCount = VRW_PATH_MAX_POINTS;
    vrw.pathSpacing = spacing;
    vrw.pathLength = total;

    SDL_Log("VR: path stroke done: %d samples, length=%.0f -> %d points "
            "spaced %.0f", (int)vrw.pathSampleCount, total,
            (int)vrw.pathCount, spacing);
    return TRUE;
}

bool32 vrWorldPathCommit(void)
{
    sdword i;
    real32 maxColl = 0.0f, paceVel = 0.0f, leadCap;
    vector first;

    if (vrw.pathCount <= 0)
    {
        return FALSE;
    }
    if (selSelected.numShips == 0 || vrwOrdersBlocked())
    {
        vrWorldPathCancel();
        return FALSE;
    }

    vrw.pathSelection = selSelected;
    MakeShipsMobile((SelectCommand*)&vrw.pathSelection);
    if (vrw.pathSelection.numShips == 0)
    {
        vrWorldPathCancel();
        return FALSE;
    }
    for (i = 0; i < vrw.pathSelection.numShips; i++)
    {
        Ship* ship = vrw.pathSelection.ShipPtr[i];
        real32 coll = ship->staticinfo->staticheader.staticCollInfo.collspheresize;
        real32 vel = tacticsGetShipsMaxVelocity(ship);

        if (coll > maxColl)
        {
            maxColl = coll;
        }
        /* the slowest hull sets the pace: lead the group by more than its
           laggard can cover and the fast ships simply run off the front */
        if (paceVel <= 0.0f || vel < paceVel)
        {
            paceVel = vel;
        }
    }

    /* Ten seconds of travel is where the game's own velocity controller stops
       throttling back (see VRW_PATH_LEAD_SECONDS), capped so a short stroke
       keeps its shape and floored so the carrot is always clear of the
       group's own hulls and of MOVE_ARRIVE_TOLERANCE. */
    vrw.pathLead = paceVel * VRW_PATH_LEAD_SECONDS;
    leadCap = vrw.pathLength * VRW_PATH_LEAD_MAX_FRAC;
    if (vrw.pathLead > leadCap)
    {
        vrw.pathLead = leadCap;
    }
    if (vrw.pathLead < maxColl * VRW_PATH_LEAD_HULLS + vrw.pathSpacing)
    {
        vrw.pathLead = maxColl * VRW_PATH_LEAD_HULLS + vrw.pathSpacing;
    }
    vrw.pathArrive = maxColl * 3.0f + vrw.pathSpacing;

    selCentrePointCompute();
    vrw.pathActive = TRUE;
    vrw.pathSampleCount = 0;            //the drawn stroke has served its purpose
    vrw.pathProgress = 0.0f;
    vrw.pathStallWhere = selCentrePoint;
    vrw.pathStallSince = universe.totaltimeelapsed;
    vrw.pathLastUpdate = universe.totaltimeelapsed;
    vrw.pathSteering = !multiPlayerGame;

    /* One real order, so the command layer, formation and speech all see a
       move being given. Everything after this steers that same command. */
    vrwPathPointAt(vrw.pathLead, &first);
    vrw.pathIssued = first;
    clWrapMove(&universe.mainCommandLayer, (SelectCommand*)&vrw.pathSelection,
               selCentrePoint, first);
    tutGameMessage("Game_MoveIssued");
    SDL_Log("VR: path commit: %d ships, length=%.0f lead=%.0f arrive=%.0f "
            "steering=%d, first target (%.0f %.0f %.0f)",
            (int)vrw.pathSelection.numShips, vrw.pathLength, vrw.pathLead,
            vrw.pathArrive, (int)vrw.pathSteering, first.x, first.y, first.z);
    return TRUE;
}

void vrWorldPathCancel(void)
{
    if (vrw.pathDrawing || vrw.pathActive || vrw.pathCount > 0)
    {
        SDL_Log("VR: path cancelled (drawing=%d active=%d %.0f/%.0f flown)",
                (int)vrw.pathDrawing, (int)vrw.pathActive, vrw.pathProgress,
                vrw.pathLength);
    }
    vrw.pathDrawing = FALSE;
    vrw.pathActive = FALSE;
    vrw.pathSampleCount = 0;
    vrw.pathCount = 0;
    vrw.pathLength = 0.0f;
    vrw.pathProgress = 0.0f;
    vrw.pathSelection.numShips = 0;
}

bool32 vrWorldPathDrawing(void)
{
    return vrw.pathDrawing;
}

sdword vrWorldPathPointCount(void)
{
    return vrw.pathCount;
}

bool32 vrWorldPathPending(void)
{
    return vrw.pathCount > 0 && !vrw.pathActive;
}

/* How far along the curve the fleet has actually got. Searched forward only,
   and only within a window a couple of leads wide: nearest-point over the
   whole remaining curve would let a stroke that doubles back teleport the
   carrot across the loop, and searching backwards would let a group that
   overshoots a corner undo its own progress. */
static void vrwPathAdvance(vector const* centre)
{
    sdword first = (sdword)(vrw.pathProgress / vrw.pathSpacing);
    sdword window = (sdword)((vrw.pathLead * VRW_PATH_SEARCH_LEADS)
                             / vrw.pathSpacing) + 2;
    sdword last = first + window;
    sdword i, best = first;
    real32 bestSqr = -1.0f;

    if (last >= vrw.pathCount)
    {
        last = vrw.pathCount - 1;
    }
    for (i = first; i <= last; i++)
    {
        vector d;
        real32 sqr;

        vecSub(d, vrw.pathPoint[i], *centre);
        sqr = vecMagnitudeSquared(d);
        if (bestSqr < 0.0f || sqr < bestSqr)
        {
            bestSqr = sqr;
            best = i;
        }
    }
    if ((real32)best * vrw.pathSpacing > vrw.pathProgress)
    {
        vrw.pathProgress = (real32)best * vrw.pathSpacing;
    }
}

/* Has something else given these ships orders? A fresh order of any kind
   supersedes the route: the player pointing somewhere new means it, and going
   on steering would drag the fleet back a tick later. This catches the orders
   that never pass through here at all - the Sensors map's own move, the
   wheel's Halt and Dock, a mission script - as well as the ones that do.

   A missing command is not a takeover. It is what arriving looks like, and the
   follower's job at that point is to push the group on to the next stretch. */
static bool32 vrwPathTakenOver(void)
{
    CommandToDo* command =
        IsSelectionAlreadyDoingSomething(&universe.mainCommandLayer,
                                         (SelectCommand*)&vrw.pathSelection);

    if (command == NULL)
    {
        return FALSE;
    }
    if (command->ordertype.order != COMMAND_MOVE)
    {
        return TRUE;                    //attack, halt, dock, harvest...
    }
    /* A move destination that is not the one we last wrote. Compared with a
       tolerance rather than exactly: in a network game it has been through a
       packet, and the carrot never moves this far in a single tick anyway. */
    return vrwDistance(&command->move.destination, &vrw.pathIssued)
         > vrw.pathArrive;
}

/* Point the fleet's existing move command at a new destination without
   re-issuing it. ChangeOrderToMove would do the same three writes and then
   call InitShipsForAI, whose ship->aistate = 0 is exactly the brake-and-pivot
   this whole approach exists to avoid; aistatecommand is reset because that
   one is the outer "have I arrived" latch, and a ship that tripped it would
   otherwise sit steady while the carrot moved on without it.

   The command is looked up fresh every tick rather than cached: clProcess
   frees a move command the moment processMoveToDo reports everyone done, and
   the player can replace it from the wheel at any time. */
static bool32 vrwPathSteer(vector const* from, vector const* to)
{
    CommandToDo* command;
    bool32 formation;
    sdword i;

    if (!vrw.pathSteering)
    {
        return FALSE;
    }
    command = IsSelectionAlreadyDoingSomething(&universe.mainCommandLayer,
                                               (SelectCommand*)&vrw.pathSelection);
    if (command == NULL || command->ordertype.order != COMMAND_MOVE
        || (command->ordertype.attributes & COMMAND_MASK_ATTACKING_AND_MOVING))
    {
        return FALSE;                   //not ours to steer any more
    }
    command->move.destination = *to;
    vecSub(command->move.heading, *to, *from);
    vecNormalize(&command->move.heading);
    CalculateMoveToPoints(command->selection, *from, *to);

    /* In formation only the leader is flown - processMoveLeaderToDo reads
       move.destination directly and the rest hold station around it. */
    formation = (command->ordertype.attributes & COMMAND_MASK_FORMATION) != 0;
    for (i = 0; i < command->selection->numShips; i++)
    {
        Ship* ship = command->selection->ShipPtr[i];

        ship->moveFrom = ship->posinfo.position;
        if (i == 0 || !formation)
        {
            ship->aistatecommand = 0;
        }
    }
    return TRUE;
}

/* Advance the committed path. Called once per frame from vrWorldFrameBegin;
   gated on universe time so the extra rndFlush passes a manager triggers
   cannot run the follower several times against one tick of simulation. */
static void vrwPathFollow(void)
{
    vector centre, target;
    sdword i, alive = 0;
    real32 invAlive, toEnd;

    if (!vrw.pathActive)
    {
        return;
    }
    if (!(universe.totaltimeelapsed > vrw.pathLastUpdate))
    {
        return;
    }
    vrw.pathLastUpdate = universe.totaltimeelapsed;

    /* drop casualties; abandon the path if the group is gone */
    vecZeroVector(centre);
    for (i = 0; i < vrw.pathSelection.numShips; i++)
    {
        Ship* ship = vrw.pathSelection.ShipPtr[i];

        if (ship->flags & SOF_Dead)
        {
            continue;
        }
        vrw.pathSelection.ShipPtr[alive++] = ship;
        vecAddTo(centre, ship->collInfo.collPosition);
    }
    vrw.pathSelection.numShips = alive;
    if (alive == 0)
    {
        SDL_Log("VR: path abandoned, no ships left");
        vrWorldPathCancel();
        return;
    }
    vecDivideByScalar(centre, (real32)alive, invAlive);

    if (vrwPathTakenOver())
    {
        SDL_Log("VR: path released at %.0f/%.0f, the fleet has new orders",
                vrw.pathProgress, vrw.pathLength);
        vrw.pathActive = FALSE;
        vrw.pathCount = 0;
        vrw.pathSelection.numShips = 0;
        return;
    }

    vrwPathAdvance(&centre);

    /* Done when the group is at the far end. Progress has to agree, or a
       curve that loops back past its own start would finish on the spot. */
    toEnd = vrwDistance(&centre, &vrw.pathPoint[vrw.pathCount - 1]);
    if (vrw.pathProgress >= vrw.pathLength - vrw.pathSpacing
        && toEnd <= vrw.pathArrive)
    {
        SDL_Log("VR: path complete (%.0f units flown)", vrw.pathLength);
        vrw.pathActive = FALSE;
        vrw.pathCount = 0;
        vrw.pathSelection.numShips = 0;
        return;
    }

    /* Stuck means the ships have stopped moving, not that the curve has
       stopped being consumed: the run in to the start of a long path can eat
       a lot of clock without advancing any arc length at all, and measuring
       progress along the curve would call that a stall and give up on it. */
    if (vrwDistance(&centre, &vrw.pathStallWhere) > vrw.pathArrive)
    {
        vrw.pathStallWhere = centre;
        vrw.pathStallSince = universe.totaltimeelapsed;
    }
    else if (universe.totaltimeelapsed - vrw.pathStallSince
             > VRW_PATH_STALL_TIME)
    {
        SDL_Log("VR: path stalled at %.0f/%.0f, releasing the fleet",
                vrw.pathProgress, vrw.pathLength);
        vrw.pathActive = FALSE;
        vrw.pathCount = 0;
        vrw.pathSelection.numShips = 0;
        return;
    }

    vrwPathPointAt(vrw.pathProgress + vrw.pathLead, &target);

    /* Steering is free, so it happens every tick and the carrot slides
       smoothly. Re-ordering is not - it flashes the ships, restarts their
       engines and pivots them - so the fallback waits until the target has
       moved a worthwhile fraction of the lead. */
    if (!vrwPathSteer(&centre, &target))
    {
        if (vrwDistance(&target, &vrw.pathIssued)
            > vrw.pathLead * VRW_PATH_REISSUE_FRAC)
        {
            clWrapMove(&universe.mainCommandLayer,
                       (SelectCommand*)&vrw.pathSelection, centre, target);
            vrw.pathIssued = target;
            SDL_Log("VR: path re-ordered at %.0f/%.0f -> (%.0f %.0f %.0f)",
                    vrw.pathProgress, vrw.pathLength, target.x, target.y,
                    target.z);
        }
    }
    else
    {
        vrw.pathIssued = target;
    }

    if (vrw.debugFrame % VRW_DEBUG_INTERVAL == 1)
    {
        SDL_Log("VR: path %.0f/%.0f flown, %d ship(s), lead=%.0f, %.0f to end",
                vrw.pathProgress, vrw.pathLength, (int)alive, vrw.pathLead,
                toEnd);
    }
}

/*-----------------------------------------------------------------------------
    Camera (grab gestures land here; residuals return to vr.c for folding
    into the free transform)
----------------------------------------------------------------------------*/
/* Camera gestures must mutate BOTH the focus stack's remembercam (the
   tween target CameraChase eases actualcamera toward) and actualcamera
   itself, and flag the motion as user-controlled - exactly what the mouse
   path in ccControl does. Mutating actualcamera alone gets tweened away. */
static bool32 vrwCameraLocked(void)
{
    extern bool32 nisIsRunning;

    return !vrw.worldValid
        || nisIsRunning
        || (universe.mainCameraCommand.ccMode & CCMODE_LOCK_OUT_USER_INPUT) != 0;
}

static Camera* vrwActualCamera(void)
{
    return &universe.mainCameraCommand.actualcamera;
}

static Camera* vrwRememberCamera(void)
{
    return &currentCameraStackEntry(&universe.mainCameraCommand)->remembercam;
}

/* PC VR 0.33.1: Homeworld's focus commands turn the camera to face a far
   target from where it was (and popping the focus stack restores whatever
   heading that entry last had). On a monitor that's a swoop; in the
   headset the camera's heading is which way the whole battle faces around
   the player, so they arrived turned somewhere new. Every focus change the
   VR controls make keeps the heading and tilt the player had: the view
   slides to the new target instead. */
static real32 vrwKeepAngle, vrwKeepDecl;

static void vrwKeepHeadingBegin(void)
{
    vrwKeepAngle = vrwActualCamera()->angle;
    vrwKeepDecl = vrwActualCamera()->declination;
}

static void vrwKeepHeadingEnd(void)
{
    Camera* remember = vrwRememberCamera();
    real32 turn = remember->angle - vrwKeepAngle;

    while (turn > PI) turn -= TWOPI;
    while (turn < -PI) turn += TWOPI;
    if (turn > 0.09f || turn < -0.09f
        || remember->declination - vrwKeepDecl > 0.09f || remember->declination - vrwKeepDecl < -0.09f)
    {
        SDL_Log("VR: jump kept your heading (the game would have turned %.0f deg, tilted %.0f deg)",
                turn * 57.29578f, (remember->declination - vrwKeepDecl) * 57.29578f);
    }
    remember->angle = vrwKeepAngle;
    remember->declination = vrwKeepDecl;
    cameraSetEyePosition(remember);
}


static void vrwCameraTouched(sdword flags)
{
    universe.mainCameraCommand.UserControlled |= flags;
    if (flags & CAM_USER_ZOOMED)
    {
        universe.mainCameraCommand.zoomInCloseAsPossible = FALSE;
    }
}

/* PC VR 0.33.2: a zoom that respects a group framed further out than the
   camera's usual limit - zooming in from there goes smoothly in, rather
   than snapping straight back to the limit; zooming further out stops */
static void vrwZoomCamera(Camera* c, real32 ratio)
{
    if (c->distance > c->farthestZoom && !c->ignoreZoom)
    {
        if (ratio < 1.0f)
        {
            c->distance *= ratio;
        }
        return;
    }
    cameraZoom(c, ratio, TRUE);
}

/* PC VR 0.33.2: focus the camera on a group, keeping every ship in it.
   Homeworld's focus drops any ship more than 10 km from the group's average
   position - out of the selection itself, not just the camera's copy - so a
   spread-out group lost its outliers and the view went to one cluster.
   Then frame them all: the first press zooms out only if the group doesn't
   fit; pressing again (the game's "zoom in close") frames it exactly,
   about a metre across in the room, rather than diving into its middle. */
static void vrwFocusAll(FocusCommand* sel)
{
    extern real32 RENDER_VIEWABLE_DISTANCE_SQR;
    CameraCommand* cc = &universe.mainCameraCommand;
    real32 saved = RENDER_VIEWABLE_DISTANCE_SQR;
    Camera* remember;
    CameraStackEntry* entry;
    real32 lo[3], hi[3], centre[3], r2 = 0.0f, fit;
    sdword i, k;
    bool32 again;
    CameraStackEntry* before;

    if (sel->numShips <= 0)
    {
        return;
    }
    vrw.freeLook = FALSE;                           //go to the group, not where the glide left the view
    before = currentCameraStackEntry(cc);
    cc->zoomInCloseAsPossible = FALSE;              //PC VR 0.33.3: only this focus may set it
    RENDER_VIEWABLE_DISTANCE_SQR = 1.0e18f;         //keep every ship
    VRW_KEEP_HEADING(ccFocus(cc, sel));
    RENDER_VIEWABLE_DISTANCE_SQR = saved;
    again = cc->zoomInCloseAsPossible;
    cc->zoomInCloseAsPossible = FALSE;

    entry = currentCameraStackEntry(cc);
    if (entry == before && !again)
    {
        return;                                     //the game refused the focus (a tutorial step)
    }
    if (entry->focus.numShips <= 0)
    {
        return;
    }
    for (k = 0; k < 3; k++)
    {
        lo[k] = 1e30f; hi[k] = -1e30f;
    }
    for (i = 0; i < entry->focus.numShips; i++)
    {
        real32 const* p = (real32 const*)&entry->focus.ShipPtr[i]->posinfo.position;

        for (k = 0; k < 3; k++)
        {
            lo[k] = p[k] < lo[k] ? p[k] : lo[k];
            hi[k] = p[k] > hi[k] ? p[k] : hi[k];
        }
    }
    for (k = 0; k < 3; k++)
    {
        centre[k] = (lo[k] + hi[k]) * 0.5f;
    }
    for (i = 0; i < entry->focus.numShips; i++)
    {
        Ship* ship = entry->focus.ShipPtr[i];
        real32 const* p = (real32 const*)&ship->posinfo.position;
        real32 dx = p[0] - centre[0], dy = p[1] - centre[1], dz = p[2] - centre[2];
        real32 rad = ship->staticinfo->staticheader.staticCollInfo.approxcollspheresize;
        real32 d = fsqrt(dx * dx + dy * dy + dz * dz) + rad;

        r2 = d * d > r2 ? d * d : r2;
    }
    /* the group's radius about half a metre in the room */
    fit = fsqrt(r2) * vrViewSizeMetres() / 0.5f;
    remember = vrwRememberCamera();
    if (fit < remember->closestZoom)
    {
        fit = remember->closestZoom;
    }
    if (again || remember->distance < fit)
    {
        SDL_Log("VR: framing %d ship(s), %.0f across: camera %.0f -> %.0f%s",
                (int)entry->focus.numShips, fsqrt(r2) * 2.0f, remember->distance, fit,
                again ? " (pressed again)" : "");
        remember->distance = fit;
        cameraSetEyePosition(remember);
    }
}

real32 vrWorldCameraZoom(real32 ratio)
{
    real32 before, appliedRatio;

    if (vrwCameraLocked() || ratio <= 0.0f)
    {
        return 1.0f;
    }
    before = vrwActualCamera()->distance;
    vrwZoomCamera(vrwRememberCamera(), ratio);
    vrwZoomCamera(vrwActualCamera(), ratio);
    appliedRatio = vrwActualCamera()->distance / before;
    vrwCameraTouched(CAM_USER_MOVED | CAM_USER_ZOOMED);
    return ratio / appliedRatio;                            //residual ratio
}

void vrWorldCameraFocusSelection(void)
{
    /* PC VR 0.15: from the sensor view, come back down to the normal view
       (which focuses the selection on the way) - focusing with the map still
       drawn left its coverage spheres over the battle */
    if (vrw.sensorsOverlay)
    {
        vrWorldToggleSensors();
        return;
    }
    if (vrw.worldValid && selSelected.numShips > 0)
    {
        vrwFocusAll((FocusCommand*)&selSelected);
        tutGameMessage("KB_Focus");
    }
}

/* PC VR 0.15: the right stick click. Follows the selection - one ship is
   locked on and orbited; several are framed together - and from the sensor
   view comes back down to them. Nothing selected: does nothing. */
bool32 vrWorldFollowSelection(void)
{
    if (!vrw.worldValid || selSelected.numShips == 0 || vrwCameraLocked())
    {
        return FALSE;
    }
    if (vrw.sensorsOverlay)
    {
        vrWorldToggleSensors();                     //exits focused on the selection
    }
    else
    {
        vrwFocusAll((FocusCommand*)&selSelected);
        tutGameMessage("KB_Focus");
    }
    vrw.followShip = selSelected.numShips == 1 ? (void*)selSelected.ShipPtr[0] : NULL;
    return TRUE;
}

/* PC VR 0.16: the left trigger - follow whatever that hand's laser is on,
   whether or not it can be ordered: your ships, allies, enemies, asteroids,
   dust clouds, derelicts. The right stick then orbits and zooms around it,
   exactly as following the selection does; gliding lets go. */
static void vrwFreeLookStart(void);

bool32 vrWorldFollowPointed(sdword hand)
{
    vrwray const* ray;
    SpaceObjRotImpTarg* obj;
    MaxSelection one;

    if (hand < 0 || hand >= VRW_HAND_COUNT || !vrw.worldValid || vrwCameraLocked())
    {
        return FALSE;
    }
    ray = &vrw.ray[hand];
    if (!ray->valid)
    {
        return FALSE;
    }
    obj = ray->hover;
    if (obj == NULL || (obj->flags & SOF_Dead))
    {
        obj = vrwNearestShipToRay(ray, FALSE);          //small ships: near enough
    }
    if (obj == NULL || (obj->flags & SOF_Dead)
        || !(obj->objtype == OBJ_ShipType || obj->objtype == OBJ_AsteroidType
             || obj->objtype == OBJ_NebulaType || obj->objtype == OBJ_GasType
             || obj->objtype == OBJ_DustType || obj->objtype == OBJ_DerelictType))
    {
        SDL_Log("VR: left trigger follow - nothing under the laser");
        return FALSE;
    }
    if (vrw.sensorsOverlay)
    {
        vrWorldToggleSensors();                     //down to the normal view first
    }
    vrw.freeLook = FALSE;
    one.numShips = 1;
    one.ShipPtr[0] = (Ship*)obj;
    VRW_KEEP_HEADING(ccFocus(&universe.mainCameraCommand, (FocusCommand*)&one));
    vrw.followShip = (void*)obj;
    SDL_Log("VR: left trigger follow objtype %d", (int)obj->objtype);
    return TRUE;
}

/* PC VR 0.18: the left trigger's box - focus the view on everything inside
   it that can be seen (any side, resources and derelicts too) and follow
   the group; the right stick orbits its centre */
bool32 vrWorldFocusBox(real32 const eye[3], real32 const axes[3][3], real32 const rect[4])
{
    Node* node;
    MaxSelection group;

    if (!vrw.worldValid || vrw.scale <= 0.0f || vrwCameraLocked())
    {
        return FALSE;
    }
    group.numShips = 0;
    for (node = universe.RenderList.head;
         node != NULL && group.numShips < COMMAND_MAX_SHIPS; node = node->next)
    {
        SpaceObjRotImpTarg* obj = (SpaceObjRotImpTarg*)listGetStructOfNode(node);

        if ((obj->flags & (SOF_Dead | SOF_Hide))
            || !(obj->objtype == OBJ_ShipType || obj->objtype == OBJ_AsteroidType
                 || obj->objtype == OBJ_NebulaType || obj->objtype == OBJ_GasType
                 || obj->objtype == OBJ_DustType || obj->objtype == OBJ_DerelictType))
        {
            continue;
        }
        if (obj->objtype == OBJ_ShipType
            && (((Ship*)obj)->shiptype == Drone
                || ((obj->flags & SOF_Cloaked)
                    && ((Ship*)obj)->playerowner != universe.curPlayerPtr
                    && !proximityCanPlayerSeeShip(universe.curPlayerPtr, (Ship*)obj))))
        {
            continue;
        }
        if (vrwBoxContains(obj, eye, axes, rect))
        {
            group.ShipPtr[group.numShips++] = (Ship*)obj;
        }
    }
    if (group.numShips == 0)
    {
        SDL_Log("VR: focus box - nothing inside");
        return FALSE;
    }
    if (vrw.sensorsOverlay)
    {
        vrWorldToggleSensors();                     //down to the normal view first
    }
    vrw.freeLook = FALSE;
    VRW_KEEP_HEADING(ccFocus(&universe.mainCameraCommand, (FocusCommand*)&group));
    vrw.followShip = group.numShips == 1 ? (void*)group.ShipPtr[0] : NULL;
    SDL_Log("VR: focus box - following %d object(s)", (int)group.numShips);
    return TRUE;
}

/* PC VR 0.19: d-pad down - the selection's own special ability (Homeworld's
   Z): cloak, defense field, gravity well and the like. Returns how many
   ships used it, and describes it in 'what'. */
sdword vrWorldSpecialActivate(char* what, sdword whatSize)
{
    MaxSelection capable;
    sdword n;

    if (what != NULL && whatSize > 0)
    {
        what[0] = '\0';
    }
    if (!vrw.worldValid || selSelected.numShips == 0)
    {
        if (what) snprintf(what, (size_t)whatSize, "No ships selected");
        return 0;
    }
    capable = selSelected;
    MakeShipsSpecialActivateCapable((SelectCommand*)&capable);
    vrwDropSalvageCorvettes((SelectCommand*)&capable);
    n = capable.numShips;
    if (n == 0)
    {
        if (what) snprintf(what, (size_t)whatSize, "No special ability in this selection");
        return 0;
    }
    if (!vrWorldCommand(VRW_CMD_SPECIAL, 0))
    {
        if (what) snprintf(what, (size_t)whatSize, "Special ability unavailable now");
        return 0;
    }
    if (what)
    {
        if (n == selSelected.numShips)
        {
            snprintf(what, (size_t)whatSize, "%d ship%s used %s special ability",
                     (int)n, n == 1 ? "" : "s", n == 1 ? "its" : "their");
        }
        else
        {
            snprintf(what, (size_t)whatSize, "%d of %d ships used their special ability",
                     (int)n, (int)selSelected.numShips);
        }
    }
    return n;
}

bool32 vrWorldSensorsActive(void)
{
    /* Not during the zoom transition either way - smViewportProcess ignores
       input then, and steering a camera mid-flight fights the animation. Nor
       during a mission briefing: that map is the mission's to drive, and the
       sticks bypass the smFleetIntel guards Sensors.c uses on the mouse. */
    return smSensorsActive && !smZoomingIn && !smZoomingOut && !smFleetIntel;
}

/* PC VR 0.34.1: would the game take its pause key now? The same tests as
   mainrgn's P key (and mrKeyPress before it): single player, input not
   disabled by the mission, and allowed by the training. */
bool32 vrWorldPauseAllowed(void)
{
    if (!gameIsRunning || multiPlayerGame || mrDisabled)
    {
        return FALSE;
    }
    if (tutorial == TUTORIAL_ONLY && !tutEnable.bPauseGame)
    {
        return FALSE;
    }
    return TRUE;
}

/* PC VR 0.36: Homeworld's quick save (Shift+F6), for the tablet. The same
   rule as its key - not while the mission has input disabled - and never in
   a cutscene or a network game. */
bool32 vrWorldQuickSaveAllowed(void)
{
    return gameIsRunning && !multiPlayerGame && !mrDisabled && !nisIsRunning;
}

bool32 vrWorldQuickSave(void)
{
    return vrWorldQuickSaveAllowed() && gpQuickSave();
}

/* PC VR 0.36: stop the battle because the player has gone - headset off, or
   the SteamVR dashboard open. TRUE once it is paused; FALSE to ask again
   (a cutscene, or the start of a mission, cannot be paused yet). */
bool32 vrWorldPauseAway(void)
{
    if (universePause)
    {
        return TRUE;
    }
    if (!vrWorldPauseAllowed() || nisIsRunning)
    {
        return FALSE;
    }
    universePause = TRUE;
    return TRUE;
}

bool32 vrWorldSensorsBriefing(void)
{
    return smFleetIntel && (smSensorsActive || smZoomingIn || smZoomingOut);
}

/* How far from the view's centre your own coverage reaches (blobs holding
   your or allied ships, or your probes), never less than a modest floor. */
static real32 vrwSensorsCoverSpan(void)
{
    Node* node;
    real32 span = VRW_SENSOR_OPEN_MIN;
    vector const* look = &mrCamera->lookatpoint;

    for (node = universe.collBlobList.head; node != NULL; node = node->next)
    {
        blob* thisBlob = (blob*)listGetStructOfNode(node);
        vector d;
        real32 reach;

        if (!(thisBlob->flags & (BTF_Explored | BTF_ProbeDroid)))
        {
            continue;
        }
        vecSub(d, thisBlob->centre, *look);
        reach = fsqrt(vecMagnitudeSquared(d)) + thisBlob->radius;
        if (reach > span)
        {
            span = reach;
        }
    }
    return span;
}

bool32 vrWorldToggleSensors(void)
{
    if (smZoomingIn || smZoomingOut)
    {
        return smSensorsActive;                             //mid-transition
    }
    /* A briefing can leave the engine's own manager up. Close it gracefully,
       the way the screen's own Close button does - it plays the zoom back to
       the fleet rather than cutting out - and treat that as the toggle. */
    if (smSensorsActive)
    {
        smSensorsClose(NULL, NULL);
        return FALSE;
    }
    vrw.sensorsOverlay ^= TRUE;
    /* The map's own sounds. Pulling back to the sensor view is a moment in
       Homeworld and the audio is most of why - the SFX duck away, the intro
       sting plays over the zoom, and the sound of space comes back when the
       fleet does. */
    if (vrw.sensorsOverlay)
    {
        /* Framing is the game camera's, not the hologram scale's. The eye
           view and the anchor model both carry vr.worldScale and it cancels
           out of the composition - that is what makes the near and far
           planes stay valid at any scale - so worldScale sets stereo
           separation and how big the world feels to move your head in, and
           changes nothing about how much of it is on screen. Pulling back to
           the whole battlespace means moving the camera.

           And moving it is not enough on its own: the main view's far plane
           is set for a battle, so everything past it is simply absent. That
           is correct in the game and wrong here, where seeing the far side
           of the map is the point. The manager gives its own camera
           SM_ClipNear and SM_ClipFar for exactly this reason; borrow them. */
        Camera* actual;
        Camera* remember;
        /* PC VR 0.13: open on your own forces - the space your ships and
           probes cover, around where you were looking - rather than on the
           whole map, where on a big map that is a speck. Zooming out still
           reaches the whole battlespace. */
        real32 want = vrwSensorsCoverSpan() * VRW_SENSOR_CAM_FACTOR;
        real32 full = vrWorldSensorsSpan() * VRW_SENSOR_CAM_FACTOR;

        if (want > full)
        {
            want = full;
        }

        /* Cancel focus BEFORE taking the camera pointers. ccCancelFocus pops
           the focus stack, and vrwActualCamera/vrwRememberCamera resolve
           through currentCameraStackEntry - so pointers taken first are
           left addressing the entry that was just popped, and everything
           written through them lands on a camera nobody is looking out of.
           That is what made the view open at whatever close-up the pop had
           restored instead of at the whole battlespace. */
        VRW_KEEP_HEADING(ccCancelFocus(&universe.mainCameraCommand));

        actual = vrwActualCamera();
        remember = vrwRememberCamera();

        vrw.camDistanceBefore = actual->distance;
        vrw.camNearBefore = actual->clipPlaneNear;
        vrw.camFarBefore = actual->clipPlaneFar;
        vrw.sensorDistance = want;
        vrw.sensorLookat = actual->lookatpoint;
        vrw.lookatBefore = actual->lookatpoint;

        actual->distance = remember->distance = want;
        actual->clipPlaneNear = remember->clipPlaneNear = SM_ClipNear;
        actual->clipPlaneFar = remember->clipPlaneFar = SM_ClipFar;
        vrwCameraTouched(CAM_USER_MOVED | CAM_USER_ZOOMED);
        SDL_Log("VR: sensor view camera %.0f -> %.0f, far %.0f -> %.0f",
                vrw.camDistanceBefore, want, vrw.camFarBefore, (real32)SM_ClipFar);

        soundEventStopSFX(0.5f);
        soundEvent(NULL, UI_SensorsIntro);
    }
    else
    {
        /* Leave the view where the player was working. The map has always
           behaved this way - clicking a blob closes it and takes the camera
           there - and having pulled back to pick something out, coming down
           anywhere else would throw away the only thing the trip was for.
           Falls back to whatever the ray was on when nothing is selected. */
        if (vrw.camDistanceBefore > 0.0f)
        {
            Camera* actual = vrwActualCamera();
            Camera* remember = vrwRememberCamera();

            actual->distance = remember->distance = vrw.camDistanceBefore;
            actual->clipPlaneNear = remember->clipPlaneNear = vrw.camNearBefore;
            actual->clipPlaneFar = remember->clipPlaneFar = vrw.camFarBefore;
            vrwCameraTouched(CAM_USER_MOVED | CAM_USER_ZOOMED);
        }
        if (selSelected.numShips > 0)
        {
            vrWorldCameraFocusSelection();
        }
        else
        {
            /* PC VR 0.16: nothing selected - back to where the view was
               before the map opened (the spheres are no longer pointed at) */
            vrwFreeLookStart();
            vrw.freeLookat = vrw.freeTarget = vrw.lookatBefore;
            vrwCameraTouched(CAM_USER_MOVED);
        }
        soundEvent(NULL, UI_SensorsExit);
        soundEvent(NULL, UI_SoundOfSpace);
    }
    SDL_Log("VR: sensor overlay %s", vrw.sensorsOverlay ? "on" : "off");
    return vrw.sensorsOverlay;
}

/*-----------------------------------------------------------------------------
    Name        : vrWorldSensorsSpan
    Description : How wide the sensor view needs to be, in game units, for
                  everything worth seeing to fit.

                  The navigation disc is a fixed ring, so that is the floor;
                  blobs outside it push it wider. Returned as a radius about
                  the hologram's anchor, which is the game camera's lookat.
    Inputs      : void
    Outputs     :
    Return      : radius in game units, always positive
----------------------------------------------------------------------------*/
/* PC VR 0.15.2: the middle of the player's own forces - the Mothership if
   there is one, else the average of their ships, else the camera's lookat */
static void vrwSensorsFleetCentre(vector* out)
{
    Node* node;
    sdword n = 0;
    Player* me = universe.curPlayerPtr;

    if (me != NULL && me->PlayerMothership != NULL
        && !(me->PlayerMothership->flags & SOF_Dead))
    {
        *out = me->PlayerMothership->posinfo.position;
        return;
    }
    out->x = out->y = out->z = 0.0f;
    for (node = universe.ShipList.head; node != NULL; node = node->next)
    {
        Ship* ship = (Ship*)listGetStructOfNode(node);

        if (me != NULL && ship->playerowner == me && !(ship->flags & SOF_Dead))
        {
            vecAddTo(*out, ship->posinfo.position);
            n++;
        }
    }
    if (n > 0)
    {
        out->x /= (real32)n;
        out->y /= (real32)n;
        out->z /= (real32)n;
    }
    else
    {
        *out = mrCamera->lookatpoint;
    }
}

real32 vrWorldSensorsSpan(void)
{
    Node* node;
    real32 span = (smZoomMin + smZoomMax) / 2.0f * smWorldPlaneDistanceFactor;
    sdword sensorLevel = universe.curPlayerPtr != NULL
                       ? universe.curPlayerPtr->sensorLevel : 0;
    vector anchor;
    vector const* look = &anchor;

    /* PC VR 0.15.2: measured from the fleet, not from where the camera is
       looking - gliding the map to its edge used to let the zoom go further
       out than it could from the middle */
    vrwSensorsFleetCentre(&anchor);

    for (node = universe.collBlobList.head; node != NULL; node = node->next)
    {
        blob* thisBlob = (blob*)listGetStructOfNode(node);
        vector d;
        real32 reach;

        if (!((thisBlob->flags & (BTF_Explored | BTF_ProbeDroid))
              || (sensorLevel == 2
                  && bitTest(thisBlob->flags, BTF_UncloakedEnemies))))
        {
            continue;
        }
        vecSub(d, thisBlob->centre, *look);
        reach = fsqrt(vecMagnitudeSquared(d)) + thisBlob->radius;
        if (reach > span)
        {
            span = reach;
        }
    }
    return span > 1.0f ? span : 1.0f;
}

real32 vrWorldSensorsViewMetres(void)
{
    return VRW_SENSOR_VIEW_METRES;
}

void vrWorldSensorsOrbit(real32 deltaYaw, real32 deltaPitch)
{
    if (!vrWorldSensorsActive())
    {
        return;
    }
    cameraRotAngle(&smCamera, deltaYaw);
    cameraRotDeclination(&smCamera, deltaPitch);
}

bool32 vrWorldSensorsZoom(real32 ratio)
{
    bool32 atLimit = FALSE;

    if (ratio <= 0.0f)
    {
        return FALSE;
    }
    if (vrw.sensorsOverlay)
    {
        real32 span = vrWorldSensorsSpan();
        real32 want = vrw.sensorDistance * ratio;
        real32 lo = span * VRW_SENSOR_ZOOM_MIN;
        real32 hi = span * VRW_SENSOR_ZOOM_MAX;

        atLimit = (want < lo && ratio < 1.0f) || (want > hi && ratio > 1.0f);
        vrw.sensorDistance = want < lo ? lo : (want > hi ? hi : want);

        /* Come in on what the player is working with rather than on the
           middle of the map. Focusing rather than writing the lookat
           directly is what makes it hold: the focus stack recomputes the
           lookat from its bounding box every tick, so anything set behind
           its back is gone by the next one. It sets a distance as well,
           which the per-frame hold then replaces with ours. */
        /* (PC VR 0.15: it no longer re-centres on the selection when
           zooming in - the jump was disorienting; pan with the left stick) */
        /* Applied here, on input, rather than held every frame - see
           vrWorldFrameBegin for why holding it was worse than the problem
           it solved. Both cameras together, with the user flags set, or
           CameraChase eases it straight back. */
        {
            Camera* actual = vrwActualCamera();
            Camera* remember = vrwRememberCamera();

            actual->distance = remember->distance = vrw.sensorDistance;
            actual->lookatpoint = remember->lookatpoint = vrw.sensorLookat;
            vrwCameraTouched(CAM_USER_MOVED | CAM_USER_ZOOMED);
        }
        return atLimit;
    }
    if (!vrWorldSensorsActive())
    {
        return FALSE;
    }
    /* FALSE: the strategic view is not bound by ship distances the way the
       main camera is, which is the whole point of it */
    cameraZoom(&smCamera, ratio, FALSE);
    return FALSE;
}

/*-----------------------------------------------------------------------------
    PC VR 0.10 navigation: glide and jump.

    Homeworld's camera always looks at the focus stack's ships, recomputing
    the lookat from their bounding box every tick, so there is no way to
    point it at open space. Free look is that missing piece: while it is on,
    the camera's NewSetFocusPoint takes the lookat from here instead. The
    focus stack itself is left alone (an empty focus would make the game
    pop to the sensors manager), and free look ends by itself the moment
    that stack changes - the player focusing on something, a mission
    focusing for them - so it can never fight the game's own camera.
----------------------------------------------------------------------------*/
/* Homeworld only lets the camera look within 15000 units of a ship of
   yours or an ally's (CameraCommand.c's MaxCameraDistanceFromPlayer): past
   that, a few seconds later it snaps back to the fleet - the fog of war is
   the sensor view's job. Keep glides and jumps inside that range, so the
   view stops at the edge rather than jumping home unbidden. */
#define VRW_FREE_LOOK_RANGE 14000.0f

static void vrwClampToAllies(vector* p)
{
    Node* node;
    Ship* nearest = NULL;
    real32 best = REALlyBig;

    for (node = universe.ShipList.head; node != NULL; node = node->next)
    {
        Ship* ship = (Ship*)listGetStructOfNode(node);
        vector d;
        real32 dist;

        if (ship->objtype != OBJ_ShipType || (ship->flags & SOF_Dead)
            || !allianceIsShipAlly(ship, universe.curPlayerPtr))
        {
            continue;
        }
        vecSub(d, *p, ship->posinfo.position);
        dist = vecMagnitudeSquared(d);
        if (dist < best)
        {
            best = dist;
            nearest = ship;
        }
    }
    if (nearest != NULL && best > VRW_FREE_LOOK_RANGE * VRW_FREE_LOOK_RANGE)
    {
        vector d;
        real32 k;

        vecSub(d, *p, nearest->posinfo.position);
        k = VRW_FREE_LOOK_RANGE / fsqrt(best);
        p->x = nearest->posinfo.position.x + d.x * k;
        p->y = nearest->posinfo.position.y + d.y * k;
        p->z = nearest->posinfo.position.z + d.z * k;
    }
}

static void vrwFreeLookStart(void)
{
    CameraStackEntry* entry = currentCameraStackEntry(&universe.mainCameraCommand);

    if (!vrw.freeLook)
    {
        vrw.freeLookat = vrwRememberCamera()->lookatpoint;
        vrw.freeTarget = vrw.freeLookat;
        SDL_Log("VR: free look on at (%.0f %.0f %.0f)", vrw.freeLookat.x,
                vrw.freeLookat.y, vrw.freeLookat.z);
    }
    vrw.freeLook = TRUE;
    vrw.followShip = NULL;                          //gliding lets go of a followed ship
    vrw.freeEntry = entry;
    vrw.freeShipCount = entry->focus.numShips;
    vrw.freeFirstShip = entry->focus.numShips > 0 ? (void*)entry->focus.ShipPtr[0] : NULL;
}

bool32 vrWorldFreeLookat(void* stackEntry, real32 out[3])
{
    CameraStackEntry* entry = (CameraStackEntry*)stackEntry;

    /* PC VR 0.15.1: on the sensor map the view stays where the left stick
       puts it. Without this the focus stack re-aimed the camera at the
       focused ships every tick, so a glide was pulled straight back (and the
       next zoom, which applies the glided point, jumped). */
    if (vrw.sensorsOverlay)
    {
        out[0] = vrw.sensorLookat.x;
        out[1] = vrw.sensorLookat.y;
        out[2] = vrw.sensorLookat.z;
        return TRUE;
    }
    if (!vrw.freeLook)
    {
        return FALSE;
    }
    if (entry != vrw.freeEntry || entry->focus.numShips != vrw.freeShipCount
        || (entry->focus.numShips > 0
            && (void*)entry->focus.ShipPtr[0] != vrw.freeFirstShip))
    {
        SDL_Log("VR: free look off (the focus changed: entry %p->%p, ships %d->%d)",
                vrw.freeEntry, (void*)entry, (int)vrw.freeShipCount,
                (int)entry->focus.numShips);
        vrw.freeLook = FALSE;
        return FALSE;
    }
    /* ease toward a jump's target; a glide moves both together */
    vrw.freeLookat.x += (vrw.freeTarget.x - vrw.freeLookat.x) * 0.18f;
    vrw.freeLookat.y += (vrw.freeTarget.y - vrw.freeLookat.y) * 0.18f;
    vrw.freeLookat.z += (vrw.freeTarget.z - vrw.freeLookat.z) * 0.18f;
    out[0] = vrw.freeLookat.x;
    out[1] = vrw.freeLookat.y;
    out[2] = vrw.freeLookat.z;
    return TRUE;
}

/* PC VR 0.15.1: keep a sensor-view glide over the part of the map the player
   can see - within reach of an explored or probed region, or one showing
   uncloaked enemies under a Sensors Array - so the map cannot be lost off
   the edge. Measured flat, since the glide is flat. TRUE if it pulled the
   point back. */
static bool32 vrwSensorsKeepOnMap(vector* p)
{
    Node* node;
    blob* best = NULL;
    /* PC VR 0.33.1: a fixed share of the map, not of the zoom distance - with
       the zoom, zooming out let the view wander far off and zooming back in
       shrank the allowed area, so the next glide snapped it to a corner */
    real32 bestGap = 0.0f, margin = vrWorldSensorsSpan() * 0.25f;
    sdword sensorLevel = universe.curPlayerPtr != NULL
                       ? universe.curPlayerPtr->sensorLevel : 0;

    for (node = universe.collBlobList.head; node != NULL; node = node->next)
    {
        blob* thisBlob = (blob*)listGetStructOfNode(node);
        real32 dx, dy, gap;

        if (!((thisBlob->flags & (BTF_Explored | BTF_ProbeDroid))
              || (sensorLevel == 2
                  && bitTest(thisBlob->flags, BTF_UncloakedEnemies))))
        {
            continue;
        }
        dx = p->x - thisBlob->centre.x;
        dy = p->y - thisBlob->centre.y;
        gap = fsqrt(dx * dx + dy * dy) - thisBlob->radius;
        if (best == NULL || gap < bestGap)
        {
            best = thisBlob;
            bestGap = gap;
        }
    }
    if (best == NULL || bestGap <= margin)
    {
        return FALSE;
    }
    {
        real32 dx = p->x - best->centre.x;
        real32 dy = p->y - best->centre.y;
        real32 d = fsqrt(dx * dx + dy * dy);
        real32 keep = best->radius + margin;

        if (d < 1e-3f)
        {
            return FALSE;
        }
        p->x = best->centre.x + dx * keep / d;
        p->y = best->centre.y + dy * keep / d;
    }
    return TRUE;
}

void vrWorldGlideStop(void)
{
    vrw.glideVel[0] = vrw.glideVel[1] = 0.0f;
}

void vrWorldGlide(real32 forward, real32 right, real32 yawFromView, real32 seconds)
{
    Camera* cam = vrwRememberCamera();
    real32 fx, fy, mag, c, s, gx, gy, speed;
    vector step;

    if (!vrw.worldValid || vrwCameraLocked() || seconds <= 0.0f)
    {
        return;
    }
    fx = cam->lookatpoint.x - cam->eyeposition.x;
    fy = cam->lookatpoint.y - cam->eyeposition.y;
    mag = fsqrt(fx * fx + fy * fy);
    if (mag < 1e-3f)
    {
        fx = 1.0f; fy = 0.0f;
    }
    else
    {
        fx /= mag; fy /= mag;
    }
    /* turn the view's forward to the player's heading (Z is up; positive
       angles turn left in both frames, since the mapping is a rotation) */
    c = (real32)cos(yawFromView);
    s = (real32)sin(yawFromView);
    gx = fx * c - fy * s;
    gy = fx * s + fy * c;
    /* the same stick deflection covers the same share of the view at any
       zoom: speed follows the camera's distance */
    /* PC VR 0.15: the sensor view moved at the same share of the camera
       distance as the battle view, which on the map is most of the screen a
       second - far too fast to steer. Slower there, and both ease in and
       out instead of starting and stopping dead. */
    /* PC VR 0.33.1: on the map, never faster than the map's own size allows -
       zoomed right out, a short push used to cross half the map */
    if (vrw.sensorsOverlay)
    {
        real32 span = vrWorldSensorsSpan();
        real32 basis = vrw.sensorDistance < span * 0.8f ? vrw.sensorDistance : span * 0.8f;

        speed = basis * 0.28f;
    }
    else
    {
        speed = cam->distance * 0.8f;
    }
    {
        real32 tx = (gx * forward + gy * right) * speed;
        real32 ty = (gy * forward - gx * right) * speed;
        real32 ease = 1.0f - (real32)exp(-(double)seconds / 0.16);

        if (vrw.glideInSensors != vrw.sensorsOverlay)
        {
            vrw.glideVel[0] = vrw.glideVel[1] = 0.0f;     //new frame of reference
            vrw.glideInSensors = vrw.sensorsOverlay;
        }
        vrw.glideVel[0] += (tx - vrw.glideVel[0]) * ease;
        vrw.glideVel[1] += (ty - vrw.glideVel[1]) * ease;
        if (forward == 0.0f && right == 0.0f
            && vrw.glideVel[0] * vrw.glideVel[0] + vrw.glideVel[1] * vrw.glideVel[1]
               < (speed * 0.01f) * (speed * 0.01f))
        {
            vrw.glideVel[0] = vrw.glideVel[1] = 0.0f;
            return;                                         //at rest: leave the camera alone
        }
        step.x = vrw.glideVel[0] * seconds;
        step.y = vrw.glideVel[1] * seconds;
        step.z = 0.0f;
    }

    if (vrw.sensorsOverlay)
    {
        Camera* actual = vrwActualCamera();

        vecAddTo(vrw.sensorLookat, step);
        if (vrwSensorsKeepOnMap(&vrw.sensorLookat))
        {
            vrw.glideVel[0] = vrw.glideVel[1] = 0.0f;         //at the edge: stop
        }
        actual->lookatpoint = cam->lookatpoint = vrw.sensorLookat;
        vrwCameraTouched(CAM_USER_MOVED);
        return;
    }
    vrwFreeLookStart();
    vecAddTo(vrw.freeLookat, step);
    vecAddTo(vrw.freeTarget, step);
    vrwClampToAllies(&vrw.freeLookat);
    vrwClampToAllies(&vrw.freeTarget);
    vrwCameraTouched(CAM_USER_MOVED);
}

/* Where a hand's beam meets the horizontal plane through z, or FALSE if it
   runs parallel, points away, or would land absurdly far off. */
static bool32 vrwRayPlane(vrwray const* ray, real32 z, real32 maxT, vector* out)
{
    real32 t;

    if (!(ray->dir.z > 1e-4f || ray->dir.z < -1e-4f))
    {
        return FALSE;
    }
    t = (z - ray->origin.z) / ray->dir.z;
    if (!(t > 0.0f) || t > maxT)
    {
        return FALSE;
    }
    out->x = ray->origin.x + ray->dir.x * t;
    out->y = ray->origin.y + ray->dir.y * t;
    out->z = z;
    return TRUE;
}

/*-----------------------------------------------------------------------------
    Overlays (drawn per eye in game-world space)
----------------------------------------------------------------------------*/
/* PC VR 0.12.2: a Proximity Sensor's real detection range, as a level ring
   around each of yours - the one sensor in the game with a fixed radius
   (everything else sees the cluster it is in, shown in the sensor view). */
static void vrwProximityRingsDraw(void)
{
    Node* node;

    if (universe.curPlayerPtr == NULL)
    {
        return;
    }
    for (node = universe.ShipList.head; node != NULL; node = node->next)
    {
        Ship* ship = (Ship*)listGetStructOfNode(node);
        ProximitySensorStatics* stat;
        real32 r;
        sdword seg, pass;

        if (ship->shiptype != ProximitySensor || ship->playerowner != universe.curPlayerPtr
            || (ship->flags & (SOF_Dead | SOF_Hide)) || ship->staticinfo == NULL)
        {
            continue;
        }
        stat = (ProximitySensorStatics*)ship->staticinfo->custstatinfo;
        if (stat == NULL || !(stat->SearchRadius > 0.0f))
        {
            continue;
        }
        r = stat->SearchRadius;
        for (pass = 0; pass < 2; pass++)
        {
            glLineWidth(pass == 0 ? 3.0f : 1.5f);
            if (pass == 0)
            {
                glColor4ub(0, 0, 0, 90);
            }
            else
            {
                glColor4ub(colRed(VRW_PROX_RING_COLOR), colGreen(VRW_PROX_RING_COLOR),
                           colBlue(VRW_PROX_RING_COLOR), 150);
            }
            glBegin(GL_LINE_LOOP);
            for (seg = 0; seg < 72; seg++)
            {
                real32 a = (real32)seg * (2.0f * PI) / 72.0f;

                glVertex3f(ship->posinfo.position.x + (real32)cos((double)a) * r,
                           ship->posinfo.position.y + (real32)sin((double)a) * r,
                           ship->posinfo.position.z);
            }
            glEnd();
        }
        glLineWidth(1.0f);
    }
}

/* still following: the camera's focus is exactly this one ship */
static bool32 vrwFollowing(SpaceObjRotImpTarg const* obj)
{
    FocusCommand* focus = currentFocus(&universe.mainCameraCommand);

    return !vrw.freeLook && focus != NULL && focus->numShips == 1
        && (void*)focus->ShipPtr[0] == (void*)obj;
}

void vrWorldDrawOverlays(void)
{
    sdword hand, i;
    sdword oldLighting, oldTexture;
    GLint oldMatrixMode, modelDepthBefore, projectionDepthBefore;
    GLint modelDepthAfter, projectionDepthAfter;
    GLboolean oldFog;
    GLenum entryError, exitError;
    bool32 overlayChecks;
    color const hoverColor = colRGB(255, 200, 60);
    color const selColor = colRGB(90, 255, 120);
    color const moveColor = colRGB(255, 255, 255);

    if (!vrw.worldValid)
    {
        return;
    }

    /* Trust nothing about the state the world render ended in: load the
       per-eye matrices captured during this eye's render explicitly, and
       force the fixed-function state the primitives need. */
    /* PC VR 0.32: these checks used to run every frame, and an error left by
       any earlier draw was logged every frame too (tens of thousands of
       lines). Now only on the debug interval, or always with HW_GL_CHECK. */
    {
        static int glCheck = -1;

        if (glCheck < 0)
        {
            glCheck = getenv("HW_GL_CHECK") != NULL;
        }
        overlayChecks = glCheck || vrw.debugFrame % VRW_DEBUG_INTERVAL == 1;
    }
    entryError = overlayChecks ? glGetError() : GL_NO_ERROR;
    glGetIntegerv(GL_MATRIX_MODE, &oldMatrixMode);
    modelDepthBefore = projectionDepthBefore = 0;
    if (overlayChecks)
    {
        glGetIntegerv(GL_MODELVIEW_STACK_DEPTH, &modelDepthBefore);
        glGetIntegerv(GL_PROJECTION_STACK_DEPTH, &projectionDepthBefore);
    }
    oldFog = glIsEnabled(GL_FOG);
    oldLighting = rndLightingEnable(FALSE);
    oldTexture = rndTextureEnable(FALSE);

    glMatrixMode(GL_PROJECTION);
    glPushMatrix();
    glLoadMatrixf((GLfloat const*)&rndProjectionMatrix);
    glMatrixMode(GL_MODELVIEW);
    glPushMatrix();
    glLoadMatrixf((GLfloat const*)&rndCameraMatrix);

    /* The one pair of numbers that settles where a misplaced ray comes from.
       Overlays are drawn with whatever rndCameraMatrix holds at this instant,
       while ray->origin was placed with lookatInv - and the two only cancel
       if this matrix really is (eye view * the captured game lookat).

       Read the translation. Composed with the game lookat it is game-scale,
       tens of thousands of units. A bare eye view is head-scale, a metre or
       two: that would mean the world was never drawn this pass and the rays
       are being drawn in head space, which is exactly what "stuck to my head"
       looks like. */
    if (vrw.debugFrame % VRW_DEBUG_INTERVAL == 1)
    {
        real32 const* m = (real32 const*)&rndCameraMatrix;

        SDL_Log("VRDBG OVERLAY frame=%u drawMatrix row0=(%.3f %.3f %.3f) "
                "t=(%.1f %.1f %.1f) |t|=%.1f manager=%s",
                (unsigned)vrw.debugFrame, m[0], m[4], m[8],
                m[12], m[13], m[14],
                fsqrt(m[12] * m[12] + m[13] * m[13] + m[14] * m[14]),
                vrWorldManagerName());
    }
    glDisable(GL_LIGHTING);
    glDisable(GL_TEXTURE_2D);
    glDisable(GL_FOG);

    /* PC VR 0.10.1: friend-or-foe halos. A faint ring around every ship in
       view, facing the eye - green for yours, yellow for allies, red for
       enemies - brighter on the ship a beam is on. Sized to the hull (the
       same radius picking uses) so it reads as an outline. Not in the sensor
       view, which has its own colour code, and never around an enemy the
       player cannot see (cloaked). */
    if (!vrw.sensorsOverlay && universe.curPlayerPtr != NULL)
    {
        real32 const* vm = (real32 const*)&rndCameraMatrix;
        vector camRight, camUp;
        Node* node;
        /* test aid (scripted input only): where an enemy is, now and then,
           so a test can aim at one */
        static sdword testMode = -1;
        bool32 testLog;
        sdword testEnemies = 0;
        real32 testEnemy[3] = {0.0f, 0.0f, 0.0f};
        real32 testEnemyDir[2] = {0.0f, 0.0f};

        if (testMode < 0)
        {
            testMode = getenv("HW_VR_TEST_INPUT") != NULL;
        }
        {
            static udword testCalls = 0;

            testLog = testMode && (testCalls++ % 40) == 1;
        }

        camRight.x = vm[0]; camRight.y = vm[4]; camRight.z = vm[8];
        camUp.x    = vm[1]; camUp.y    = vm[5]; camUp.z    = vm[9];
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        for (node = universe.RenderList.head; node != NULL; node = node->next)
        {
            SpaceObjRotImpTarg* obj = (SpaceObjRotImpTarg*)listGetStructOfNode(node);
            Ship* ship;
            bool32 hovered;
            bool32 enemy = FALSE, marker;
            ubyte r, g, b, a;
            real32 radius;
            sdword seg, pass;
#define VRW_HALO_V(u, v) \
    glVertex3f(obj->collInfo.collPosition.x + camRight.x * (u) + camUp.x * (v), \
               obj->collInfo.collPosition.y + camRight.y * (u) + camUp.y * (v), \
               obj->collInfo.collPosition.z + camRight.z * (u) + camUp.z * (v))

            if (obj->objtype != OBJ_ShipType || (obj->flags & SOF_Dead))
            {
                continue;
            }
            ship = (Ship*)obj;
            if (ship->shiptype == Drone)
            {
                continue;
            }
            if (ship->playerowner == universe.curPlayerPtr)
            {
                r = 90; g = 255; b = 120;
            }
            else if (allianceIsShipAlly(ship, universe.curPlayerPtr))
            {
                r = 240; g = 220; b = 70;
            }
            else
            {
                if (obj->flags & SOF_Cloaked)
                {
                    continue;
                }
                r = 255; g = 50; b = 50;
                enemy = TRUE;
                if (testLog)
                {
                    vector cam, local;

                    vrwTransformPoint(vrw.lookatFwd, &obj->collInfo.collPosition, &cam);
                    vrwTransformPoint(vrw.anchorFwd, &cam, &local);
                    real32 const* p = &obj->collInfo.collPosition.x;
                    real32 cx = vm[0] * p[0] + vm[4] * p[1] + vm[8] * p[2] + vm[12];
                    real32 cy = vm[1] * p[0] + vm[5] * p[1] + vm[9] * p[2] + vm[13];
                    real32 cz = vm[2] * p[0] + vm[6] * p[1] + vm[10] * p[2] + vm[14];

                    testEnemies++;
                    testEnemy[0] = local.x / vrw.scale;
                    testEnemy[1] = local.y / vrw.scale;
                    testEnemy[2] = local.z / vrw.scale;
                    /* direction from this eye, degrees right and up */
                    testEnemyDir[0] = (real32)atan2((double)cx, (double)-cz) * 57.2958f;
                    testEnemyDir[1] = (real32)atan2((double)cy,
                                       sqrt((double)(cx * cx + cz * cz))) * 57.2958f;
                }
            }
            hovered = (vrw.ray[0].valid && vrw.ray[0].hover == obj)
                   || (vrw.ray[1].valid && vrw.ray[1].hover == obj)
                   || vrwInBox(obj) || obj == vrw.attackPreview
                   || ((void*)obj == vrw.followShip && vrwFollowing(obj));
            radius = vrwHullRadius(obj) * 1.15f;
            /* PC VR 0.12.1: a ring sized to the hull is a pixel or two on a
               ship tens of kilometres off, so below a minimum size in the
               eye the ship gets a fixed-size diamond marker instead. Enemies
               are drawn stronger than your own ships, and every mark has a
               dark edge so red still reads against a red nebula. */
            {
                real32 depth = -(vm[2] * obj->collInfo.collPosition.x
                                 + vm[6] * obj->collInfo.collPosition.y
                                 + vm[10] * obj->collInfo.collPosition.z + vm[14]);
                real32 minRadius = depth * 0.011f;           //about 1.25 degrees across

                marker = depth > 0.0f && radius < minRadius;
                if (marker)
                {
                    radius = minRadius;
                }
            }
            a = hovered ? 240
              : (enemy ? (marker ? 230 : 170)
                       : (ship->playerowner == universe.curPlayerPtr ? (marker ? 140 : 90)
                                                                     : (marker ? 190 : 130)));
            for (pass = 0; pass < 2; pass++)
            {
                if (pass == 0)
                {
                    glLineWidth(3.5f);
                    glColor4ub(0, 0, 0, (ubyte)(a * 2 / 3));
                }
                else
                {
                    glLineWidth(1.6f);
                    glColor4ub(r, g, b, a);
                }
                glBegin(GL_LINE_LOOP);
                if (marker)
                {
                    VRW_HALO_V(0.0f, radius);
                    VRW_HALO_V(radius, 0.0f);
                    VRW_HALO_V(0.0f, -radius);
                    VRW_HALO_V(-radius, 0.0f);
                }
                else
                {
                    for (seg = 0; seg < 24; seg++)
                    {
                        real32 ang = (real32)seg * (2.0f * PI) / 24.0f;

                        VRW_HALO_V((real32)cos((double)ang) * radius,
                                   (real32)sin((double)ang) * radius);
                    }
                }
                glEnd();
            }
            glLineWidth(1.0f);
            if (marker && enemy)
            {
                real32 dot = radius * 0.35f;

                glColor4ub(r, g, b, a);
                glBegin(GL_QUADS);
                VRW_HALO_V(0.0f, dot);
                VRW_HALO_V(dot, 0.0f);
                VRW_HALO_V(0.0f, -dot);
                VRW_HALO_V(-dot, 0.0f);
                glEnd();
            }

            /* PC VR 0.12: Homeworld's health bar, over every selected ship
               and over whatever a beam is on - green, yellow, red as the
               game colours it */
            if ((hovered || (ship->playerowner == universe.curPlayerPtr
                             && selShipInSelection(selSelected.ShipPtr,
                                                   selSelected.numShips, ship)))
                && ship->staticinfo != NULL && ship->staticinfo->maxhealth > 0.0f)
            {
                real32 factor = ship->health / ship->staticinfo->maxhealth;
                /* sized like the hull, but kept to a readable size in the
                   eye: never wider than about 5 degrees or narrower than 1.5 */
                real32 depth = -(vm[2] * obj->collInfo.collPosition.x
                                 + vm[6] * obj->collInfo.collPosition.y
                                 + vm[10] * obj->collInfo.collPosition.z + vm[14]);
                real32 half = radius * 0.8f;
                real32 tall;

                if (depth > 1.0f)
                {
                    half = half > depth * 0.045f ? depth * 0.045f : half;
                    half = half < depth * 0.013f ? depth * 0.013f : half;
                }
                tall = half * 0.11f;
                real32 lift = radius * 1.12f;
                real32 fill;
                vector base;
                color hc;

                factor = factor < 0.0f ? 0.0f : (factor > 1.0f ? 1.0f : factor);
                hc = factor > selShipHealthGreenFactor ? selShipHealthGreen
                   : (factor > selShipHealthYellowFactor ? selShipHealthYellow
                                                          : selShipHealthRed);
                base.x = obj->collInfo.collPosition.x + camUp.x * lift;
                base.y = obj->collInfo.collPosition.y + camUp.y * lift;
                base.z = obj->collInfo.collPosition.z + camUp.z * lift;
                fill = -half + 2.0f * half * factor;
#define VRW_BAR_V(u, v) glVertex3f(base.x + camRight.x * (u) + camUp.x * (v), \
                                   base.y + camRight.y * (u) + camUp.y * (v), \
                                   base.z + camRight.z * (u) + camUp.z * (v))
                glColor4ub(0, 0, 0, 150);
                glBegin(GL_QUADS);
                VRW_BAR_V(-half, 0.0f); VRW_BAR_V(half, 0.0f);
                VRW_BAR_V(half, tall);  VRW_BAR_V(-half, tall);
                glEnd();
                glColor4ub(colRed(hc), colGreen(hc), colBlue(hc), 230);
                glBegin(GL_QUADS);
                VRW_BAR_V(-half, 0.0f); VRW_BAR_V(fill, 0.0f);
                VRW_BAR_V(fill, tall);  VRW_BAR_V(-half, tall);
                glEnd();
                glColor4ub(colRed(hc), colGreen(hc), colBlue(hc), 160);
                glBegin(GL_LINE_LOOP);
                VRW_BAR_V(-half, 0.0f); VRW_BAR_V(half, 0.0f);
                VRW_BAR_V(half, tall);  VRW_BAR_V(-half, tall);
                glEnd();
#undef VRW_BAR_V
            }
        }
#undef VRW_HALO_V
        vrwProximityRingsDraw();
        if (testLog)
        {
            SDL_Log("VRTEST enemies=%d one at local (%.2f %.2f %.2f), "
                    "%.0f deg right %.0f deg up of this eye",
                    (int)testEnemies, testEnemy[0], testEnemy[1], testEnemy[2],
                    testEnemyDir[0], testEnemyDir[1]);
        }
    }

    /* Sensor representation, drawn into the world the player is standing in
       rather than onto a panel. Same blobs the map draws, same visibility
       test, same primitive - only the camera differs, and here it is the
       player's own head. The blob the ray is on is drawn at Relic's full
       density in white, which is what the map has always done for the blob
       under the movement cursor. */
    if (vrw.sensorsOverlay)
    {
        blob const* hovered = vrWorldSensorsHoverBlob();
        Node* node;
        sdword sensorLevel = universe.curPlayerPtr->sensorLevel;
        vector planeCentre;
        vector camRight, camUp;
        real32 const* vm = (real32 const*)&rndCameraMatrix;
        toicon* icon;
        /* Sized off the camera range, not off vrWorldSensorsSpan(). Span is
           a max over live blob positions, so it moves every frame as ships
           do and as blobs re-form - which made every glyph and selection
           ring breathe. Distance is what apparent size actually depends on,
           and the player owns it, so it holds still. */
        real32 glyphSize = vrw.sensorDistance * VRW_SENSOR_GLYPH_FRAC;
        /* The manual's legend calls selected ships flashing green. The
           normal selection rings are drawn at hull radius, which at this
           camera distance is well under a pixel - which is why selection
           looked as though it vanished the moment it was made. */
        bool32 flashOn = (((sdword)(universe.totaltimeelapsed
                                    / VRW_SENSOR_FLASH_PERIOD)) & 1) == 0;

        /* Camera basis for the region glow, taken from this eye's own view
           matrix rather than the game camera: a billboard built from the
           mono camera would sit at a different depth in each eye and read as
           a smear rather than a sphere. Rows of the rotation part are the
           camera's world axes. */
        camRight.x = vm[0]; camRight.y = vm[4]; camRight.z = vm[8];
        camUp.x    = vm[1]; camUp.y    = vm[5]; camUp.z    = vm[9];

        /* The navigation disc, at the world plane the map uses. Its ring is a
           fixed radius, so this is the same frame of reference for direction
           and distance the map has always drawn - only now the player can
           walk around it. */
        planeCentre.x = planeCentre.y = planeCentre.z = 0.0f;
        smWorldPlaneDraw(&planeCentre, TRUE, smWorldPlaneColor);

        /* Regions first, then shells over them: the glow is additive and
           would wash the wireframe out if it went on top. */
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE);
        for (node = universe.collBlobList.head; node != NULL; node = node->next)
        {
            blob* thisBlob = (blob*)listGetStructOfNode(node);
            color c;
            sdword seg;

            if (!((thisBlob->flags & (BTF_Explored | BTF_ProbeDroid))
                  || (sensorLevel == 2
                      && bitTest(thisBlob->flags, BTF_UncloakedEnemies))))
            {
                continue;
            }
            /* PC VR 0.12.2: green where your own ships or probes are - the
               space your sensors cover - and the usual blue for clusters
               seen only through the sensor array */
            c = (thisBlob->flags & (BTF_Explored | BTF_ProbeDroid))
                ? VRW_SENSOR_COVER_COLOR : VRW_SENSOR_BLOB_COLOR;

            /* Camera-facing disc, bright at the centre and transparent at the
               rim, which is what the map's filled blob reads as. A real
               translucent sphere would be the honest shape, but it costs a
               shell per blob per eye for something the eye reads as a haze
               either way. */
            glBegin(GL_TRIANGLE_FAN);
            glColor4ub(colRed(c), colGreen(c), colBlue(c),
                       (thisBlob != hovered && (thisBlob->flags & (BTF_Explored | BTF_ProbeDroid)))
                       ? VRW_SENSOR_COVER_ALPHA : VRW_SENSOR_GLOW_ALPHA);
            glVertex3fv((GLfloat const*)&thisBlob->centre);
            for (seg = 0; seg <= VRW_SENSOR_GLOW_SEGMENTS; seg++)
            {
                real32 a = (real32)seg * (2.0f * PI) / (real32)VRW_SENSOR_GLOW_SEGMENTS;
                real32 ca = (real32)cos((double)a) * thisBlob->radius;
                real32 sa = (real32)sin((double)a) * thisBlob->radius;
                vector rim;

                rim.x = thisBlob->centre.x + camRight.x * ca + camUp.x * sa;
                rim.y = thisBlob->centre.y + camRight.y * ca + camUp.y * sa;
                rim.z = thisBlob->centre.z + camRight.z * ca + camUp.z * sa;
                glColor4ub(colRed(c), colGreen(c), colBlue(c), 0);
                glVertex3fv((GLfloat const*)&rim);
            }
            glEnd();
        }
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

        /* the edge of your coverage: a thin green rim on every covered
           cluster, so where you can see ends is a line, not a fade */
        for (node = universe.collBlobList.head; node != NULL; node = node->next)
        {
            blob* thisBlob = (blob*)listGetStructOfNode(node);
            sdword seg;

            if (!(thisBlob->flags & (BTF_Explored | BTF_ProbeDroid)))
            {
                continue;
            }
            glColor4ub(colRed(VRW_SENSOR_COVER_COLOR), colGreen(VRW_SENSOR_COVER_COLOR),
                       colBlue(VRW_SENSOR_COVER_COLOR), 70);
            glBegin(GL_LINE_LOOP);
            for (seg = 0; seg < 40; seg++)
            {
                real32 a = (real32)seg * (2.0f * PI) / 40.0f;
                real32 ca = (real32)cos((double)a) * thisBlob->radius;
                real32 sa = (real32)sin((double)a) * thisBlob->radius;

                glVertex3f(thisBlob->centre.x + camRight.x * ca + camUp.x * sa,
                           thisBlob->centre.y + camRight.y * ca + camUp.y * sa,
                           thisBlob->centre.z + camRight.z * ca + camUp.z * sa);
            }
            glEnd();
        }
        vrwProximityRingsDraw();

        /* PC VR 0.15: resources. The map drew ships only, so asteroid
           fields were invisible on it. Every rock and dust cloud as a fixed-
           size amber-brown point with a dark edge, so they read at any zoom
           and against any backdrop. (Resources were never secret in
           Homeworld's sensor manager.) */
        {
            Node* rnode;
            sdword pass;

            glDisable(GL_TEXTURE_2D);
            for (pass = 0; pass < 2; pass++)
            {
                glPointSize(pass == 0 ? 5.0f : 3.0f);
                glBegin(GL_POINTS);
                for (rnode = universe.ResourceList.head; rnode != NULL; rnode = rnode->next)
                {
                    SpaceObj* r = (SpaceObj*)listGetStructOfNode(rnode);
                    color rc = VRW_SENSOR_RESOURCE_COLOR;

                    if (r->flags & (SOF_Dead | SOF_Hide))
                    {
                        continue;
                    }
                    if (r->objtype != OBJ_AsteroidType)
                    {
                        rc = colRGB(190, 170, 130);                  //dust and gas: paler
                    }
                    if (pass == 0) glColor4ub(0, 0, 0, 200);
                    else glColor4ub(colRed(rc), colGreen(rc), colBlue(rc), 255);
                    glVertex3f(r->posinfo.position.x, r->posinfo.position.y,
                               r->posinfo.position.z);
                }
                glEnd();
            }
            glPointSize(1.0f);
        }

        /* Pings. These are how the game points at things - the objectives
           the first mission tells you to destroy, where a battle has broken
           out, what a Proximity Sensor has found. The map draws them and the
           overlay did not, so mission targets simply were not on it.

           Drawn here rather than by pingListDraw because that projects to
           screen coordinates, which in a stereo pass puts the marker at the
           same pixel in both eyes. Ring in the camera-facing plane, at the
           ping's own colour and size, following its owner when it has one. */
        {
            Node* pnode;

            for (pnode = pingList.head; pnode != NULL; pnode = pnode->next)
            {
                ping* thisPing = (ping*)listGetStructOfNode(pnode);
                vector centre = thisPing->centre;
                real32 r = max(thisPing->size, thisPing->minSize);
                sdword seg;

                if (thisPing->owner != NULL)
                {
                    if (thisPing->owner->flags & SOF_Dead)
                    {
                        continue;
                    }
                    centre = thisPing->owner->posinfo.position;
                }
                /* Never smaller than a class glyph. A ping sized in metres
                   against a battlespace measured in tens of thousands would
                   otherwise be a point nobody could find, which is the exact
                   failure being fixed. */
                if (r < glyphSize * VRW_SENSOR_PING_MIN)
                {
                    r = glyphSize * VRW_SENSOR_PING_MIN;
                }
                if (flashOn)
                {
                    r *= VRW_SENSOR_PING_PULSE;
                }

                glBegin(GL_LINE_LOOP);
                for (seg = 0; seg < VRW_SENSOR_GLOW_SEGMENTS; seg++)
                {
                    real32 a = (real32)seg * (2.0f * PI)
                             / (real32)VRW_SENSOR_GLOW_SEGMENTS;
                    real32 ca = (real32)cos((double)a) * r;
                    real32 sa = (real32)sin((double)a) * r;
                    vector pv;

                    pv.x = centre.x + camRight.x * ca + camUp.x * sa;
                    pv.y = centre.y + camRight.y * ca + camUp.y * sa;
                    pv.z = centre.z + camRight.z * ca + camUp.z * sa;
                    glColor3ub(colRed(thisPing->c), colGreen(thisPing->c),
                               colBlue(thisPing->c));
                    glVertex3fv((GLfloat const*)&pv);
                }
                glEnd();
            }
        }

        /* Selection, drawn last so it sits over the fleet. A ring at glyph
           scale rather than at the ship's hull, because the point of the
           marker is to be findable in a view of the whole battlespace. */
        if (flashOn)
        {
            sdword si;

            for (si = 0; si < selSelected.numShips; si++)
            {
                Ship* sel = selSelected.ShipPtr[si];

                if (sel == NULL || (((SpaceObj*)sel)->flags & SOF_Dead))
                {
                    continue;
                }
                primCircleOutline3(&sel->posinfo.position,
                                   glyphSize * VRW_SENSOR_SEL_RING, 12, 0,
                                   VRW_SENSOR_SEL_COLOR, Z_AXIS);
                primPointSize3(&sel->posinfo.position,
                               VRW_SENSOR_SHIP_POINT * 1.8f,
                               VRW_SENSOR_SEL_COLOR);
            }
        }

        for (node = universe.collBlobList.head; node != NULL; node = node->next)
        {
            blob* thisBlob = (blob*)listGetStructOfNode(node);

            if (!((thisBlob->flags & (BTF_Explored | BTF_ProbeDroid))
                  || (sensorLevel == 2
                      && bitTest(thisBlob->flags, BTF_UncloakedEnemies))))
            {
                continue;
            }
            /* screenRadius is the map's own LOD input and is stale or zero
               while the map is closed, so the shell is drawn at a fixed
               tessellation here rather than reusing it. */
            /* PC VR 0.16: never highlighted - the spheres only show
               what can be seen; they are not things to point at */
            smBlobSphereDraw(thisBlob,
                             (thisBlob->flags & (BTF_Explored | BTF_ProbeDroid))
                             ? VRW_SENSOR_COVER_SHELL : VRW_SENSOR_BLOB_COLOR,
                             60, 10);

            /* The fleet. Pulled back this far the ships are sub-pixel as
               meshes, which is exactly why the map draws each one as a
               point instead - without them the view has regions and no
               contents. Colours are the manual's legend: green yours,
               yellow an ally's, red an enemy's. */
            if (thisBlob->blobObjects != NULL)
            {
                sdword oi;
#define VRW_SENSOR_V(u, v) \
    glVertex3f(obj->posinfo.position.x + camRight.x * (u) + camUp.x * (v), \
               obj->posinfo.position.y + camRight.y * (u) + camUp.y * (v), \
               obj->posinfo.position.z + camRight.z * (u) + camUp.z * (v))

                for (oi = 0; oi < thisBlob->blobObjects->numSpaceObjs; oi++)
                {
                    SpaceObj* obj = thisBlob->blobObjects->SpaceObjPtr[oi];
                    Ship* ship = (Ship*)obj;
                    color pc;

                    if (obj->objtype != OBJ_ShipType
                        || (obj->flags & (SOF_Dead | SOF_Hide)))
                    {
                        continue;
                    }
                    if (ship->playerowner == universe.curPlayerPtr)
                    {
                        pc = VRW_SENSOR_OWN_COLOR;
                    }
                    else if (allianceIsShipAlly(ship, universe.curPlayerPtr))
                    {
                        pc = VRW_SENSOR_ALLY_COLOR;
                    }
                    else
                    {
                        /* a cloaked enemy is not on the map unless a
                           Proximity Sensor has found it */
                        if ((obj->flags & SOF_Cloaked)
                            && !proximityCanPlayerSeeShip(universe.curPlayerPtr, ship))
                        {
                            continue;
                        }
                        pc = VRW_SENSOR_ENEMY_COLOR;
                        /* PC VR 0.13: enemies get a filled diamond with a
                           dark edge, sized off the view like the glyphs, so
                           an enemy group stands out at any zoom */
                        {
                            real32 dr = glyphSize * VRW_SENSOR_ENEMY_MARK;
                            sdword pass;

                            glColor4ub(colRed(pc), colGreen(pc), colBlue(pc), 200);
                            glBegin(GL_QUADS);
                            VRW_SENSOR_V(0.0f, dr);
                            VRW_SENSOR_V(dr, 0.0f);
                            VRW_SENSOR_V(0.0f, -dr);
                            VRW_SENSOR_V(-dr, 0.0f);
                            glEnd();
                            for (pass = 0; pass < 2; pass++)
                            {
                                glLineWidth(pass == 0 ? 3.0f : 1.4f);
                                if (pass == 0) glColor4ub(0, 0, 0, 170);
                                else glColor4ub(255, 140, 130, 230);
                                glBegin(GL_LINE_LOOP);
                                VRW_SENSOR_V(0.0f, dr);
                                VRW_SENSOR_V(dr, 0.0f);
                                VRW_SENSOR_V(0.0f, -dr);
                                VRW_SENSOR_V(-dr, 0.0f);
                                glEnd();
                            }
                            glLineWidth(1.0f);
                        }
                    }
                    primPointSize3(&obj->posinfo.position,
                                   VRW_SENSOR_SHIP_POINT, pc);

                    /* Class glyph, as the map's tactical overlay draws it -
                       billboarded, and sized off the view span so it holds
                       the same apparent size however far back the camera
                       has been pulled.

                       loc[].y carries a 4:3 term baked in by toVertexAdd
                       for the 2D path's benefit; a billboard must not
                       carry it again. Same correction as Sensors.c. */
                    icon = toClassIcon[ship->staticinfo->shipclass];
                    if (icon != NULL && icon->nPoints > 1)
                    {
                        /* PC VR 0.15: a dark edge under every glyph so it
                           reads against nebulae */
                        real32 gs = glyphSize;
                        sdword ip, pass;

                        for (pass = 0; pass < 2; pass++)
                        {
                            glLineWidth(pass == 0 ? 3.0f : 1.3f);
                            if (pass == 0) glColor4ub(0, 0, 0, 170);
                            else glColor4ub(colRed(pc), colGreen(pc), colBlue(pc), 255);
                            glBegin(GL_LINE_LOOP);
                            for (ip = icon->nPoints - 1; ip >= 0; ip--)
                            {
                                real32 gx = icon->loc[ip].x * gs;
                                real32 gy = icon->loc[ip].y * gs * SM_IconAspectUndo;

                                VRW_SENSOR_V(gx, gy);
                            }
                            glEnd();
                        }
                        glLineWidth(1.0f);
                    }
                }
            }
        }

        /* PC VR 0.15: your Mothership. The map keeps it out of the blobs
           (it draws it as a model), so it never got a glyph; give it its
           own unmistakable marker - a hexagon inside two rings, sized off
           the fighter glyph so it scales with the others. */
        if (universe.curPlayerPtr != NULL
            && universe.curPlayerPtr->PlayerMothership != NULL
            && !(universe.curPlayerPtr->PlayerMothership->flags & (SOF_Dead | SOF_Hide)))
        {
            SpaceObj* obj = (SpaceObj*)universe.curPlayerPtr->PlayerMothership;
            toicon const* ref = toClassIcon[CLASS_Fighter];
            real32 ext = 0.0f, r;
            sdword ip, pass, ring, seg;
            color pc = VRW_SENSOR_OWN_COLOR;

            if (ref != NULL)
            {
                for (ip = 0; ip < ref->nPoints; ip++)
                {
                    real32 ex = (real32)fabs((double)ref->loc[ip].x);
                    real32 ey = (real32)fabs((double)(ref->loc[ip].y * SM_IconAspectUndo));

                    if (ex > ext) ext = ex;
                    if (ey > ext) ext = ey;
                }
            }
            if (ext <= 0.0f) ext = 1.0f;
            r = glyphSize * ext * 2.2f;

            glDisable(GL_TEXTURE_2D);
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            for (pass = 0; pass < 2; pass++)
            {
                glLineWidth(pass == 0 ? 4.0f : 2.0f);
                if (pass == 0) glColor4ub(0, 0, 0, 170);
                else glColor4ub(colRed(pc), colGreen(pc), colBlue(pc), 255);
                glBegin(GL_LINE_LOOP);
                for (seg = 0; seg < 6; seg++)
                {
                    real32 a = (real32)seg * (2.0f * PI) / 6.0f + PI / 6.0f;

                    VRW_SENSOR_V((real32)cos((double)a) * r, (real32)sin((double)a) * r);
                }
                glEnd();
                for (ring = 0; ring < 2; ring++)
                {
                    real32 rr = r * (ring == 0 ? 1.45f : 1.75f);

                    glBegin(GL_LINE_LOOP);
                    for (seg = 0; seg < 32; seg++)
                    {
                        real32 a = (real32)seg * (2.0f * PI) / 32.0f;

                        VRW_SENSOR_V((real32)cos((double)a) * rr, (real32)sin((double)a) * rr);
                    }
                    glEnd();
                }
            }
            glLineWidth(1.0f);
        }
    }

    for (hand = 0; hand < VRW_HAND_COUNT; hand++)
    {
        vrwray const* ray = &vrw.ray[hand];
        vector end;
        real32 length, threadTo = 0.0f;     /* PC VR 0.29: faint thread past the tip */
        color rayColor;

        if (!ray->valid)
        {
            continue;
        }
        switch (ray->intent)
        {
            case VRW_INTENT_SELECT:     rayColor = colRGB(90, 255, 120); break;
            case VRW_INTENT_ADD_SELECT: rayColor = colRGB(80, 255, 230); break;
            case VRW_INTENT_ATTACK:     rayColor = colRGB(255, 70, 70); break;
            case VRW_INTENT_HARVEST:    rayColor = colRGB(255, 190, 55); break;
            case VRW_INTENT_DOCK:       rayColor = colRGB(80, 220, 255); break;
            case VRW_INTENT_GUARD:      rayColor = colRGB(150, 255, 190); break;
            case VRW_INTENT_SPECIAL:    rayColor = colRGB(190, 130, 255); break;
            case VRW_INTENT_MOVE:       rayColor = colRGB(255, 255, 255); break;
            case VRW_INTENT_PANEL:      rayColor = colRGB(70, 220, 255); break;
            case VRW_INTENT_INVALID:    rayColor = colRGB(150, 150, 160); break;
            default:                    rayColor = colRGB(80, 160, 255); break;
        }
        /* A panel can be farther away than the normal free-space beam,
           especially when a manager is attached to a distant ship. */
        if (ray->limitT > 0.0f)
        {
            /* Input routing has already decided that the panel owns this
               ray. Do not let a projection-layer world pick shorten it. */
            length = ray->limitT;
        }
        else if (vrw.moveActive && hand == vrw.moveHand)
        {
            /* End the beam at the destination. Otherwise it runs to a fixed
               2.5m and, zoomed in closer than that, visibly overshoots where
               the order would actually land. */
            length = vrw.cursorDist;
        }
        else if (vrw.sensorsOverlay)
        {
            /* PC VR 0.15: on the map, end the beam on what it points at -
               a cluster, or the map's plane - and never far past the map */
            vector hit;
            real32 cap = 1.6f * vrw.scale;

            length = cap;
            if (ray->hover != NULL && ray->hoverT > 0.0f)
            {
                length = ray->hoverT < cap ? ray->hoverT : cap;
            }
            else if (vrwRayPlane(ray, 0.0f, cap, &hit))
            {
                vector to;

                vecSub(to, hit, ray->origin);
                length = fsqrt(vecMagnitudeSquared(to));
            }
        }
        else
        {
            /* PC VR 0.29: a short pointer - 0.9 m, or less when it meets
               something nearer. Past that, only a faint thread runs on to
               the ship it is on, so aiming far away still reads. (Was 2.5 m,
               or all the way to whatever it touched.) */
            real32 shortLen = VRW_POINTER_LENGTH * vrw.scale;

            length = shortLen;
            if (ray->hover != NULL && ray->hoverT > 0.0f)
            {
                if (ray->hoverT <= shortLen)
                {
                    length = ray->hoverT;
                }
                else
                {
                    threadTo = ray->hoverT;
                }
            }
        }
        end.x = ray->origin.x + ray->dir.x * length;
        end.y = ray->origin.y + ray->dir.y * length;
        end.z = ray->origin.z + ray->dir.z * length;
        if (vrwGuardTool && hand == VRW_HAND_COUNT - 1)
        {
            bool32 ok = vrwGuardable(ray->hover)
                     || vrwGuardable(vrwNearestShipToRay(ray, FALSE));

            rayColor = ok ? VRW_GUARD_COLOR : colRGB(150, 150, 160);
        }
        primLine3(&ray->origin, &end, rayColor);
        if (threadTo > length)
        {
            vector threadEnd;
            color faint = colRGB(colRed(rayColor) * 30 / 100, colGreen(rayColor) * 30 / 100,
                                 colBlue(rayColor) * 30 / 100);

            threadEnd.x = ray->origin.x + ray->dir.x * threadTo;
            threadEnd.y = ray->origin.y + ray->dir.y * threadTo;
            threadEnd.z = ray->origin.z + ray->dir.z * threadTo;
            primLine3(&end, &threadEnd, faint);
        }

        /* PC VR 0.20: a shield at the tip while the guard (shoulder) button
           is held - violet over something the selection can guard */
        if (vrwGuardTool && hand == VRW_HAND_COUNT - 1)
        {
            vector up = {0.0f, 0.0f, 1.0f}, side, top;
            real32 a = length * 0.035f, mag;
            real32 const sx[6] = {-1.0f, 1.0f, 1.0f, 0.0f, -1.0f, -1.0f};
            real32 const sy[6] = { 1.0f, 1.0f, -0.1f, -1.3f, -0.1f, 1.0f};
            sdword k, pass;

            vecCrossProduct(side, ray->dir, up);
            mag = fsqrt(vecMagnitudeSquared(side));
            if (mag < 1e-4f)
            {
                side.x = 1.0f; side.y = 0.0f; side.z = 0.0f; mag = 1.0f;
            }
            vecDivideByScalar(side, mag, mag);
            vecCrossProduct(top, side, ray->dir);
            for (pass = 0; pass < 2; pass++)
            {
                color c = pass == 0 ? colRGB(10, 6, 20) : rayColor;

                glLineWidth(pass == 0 ? 5.0f : 2.5f);
                for (k = 0; k < 5; k++)
                {
                    vector p0, p1;

                    p0.x = end.x + (side.x * sx[k] + top.x * sy[k]) * a;
                    p0.y = end.y + (side.y * sx[k] + top.y * sy[k]) * a;
                    p0.z = end.z + (side.z * sx[k] + top.z * sy[k]) * a;
                    p1.x = end.x + (side.x * sx[k + 1] + top.x * sy[k + 1]) * a;
                    p1.y = end.y + (side.y * sx[k + 1] + top.y * sy[k + 1]) * a;
                    p1.z = end.z + (side.z * sx[k + 1] + top.z * sy[k + 1]) * a;
                    primLine3(&p0, &p1, c);
                }
            }
            glLineWidth(1.0f);
        }

        /* controller gizmo: three axis rings around the hand position */
        {
            real32 gizmoRadius = 0.02f * vrw.scale;

            primCircleOutline3(&ray->origin, gizmoRadius, 12, 0, rayColor, X_AXIS);
            primCircleOutline3(&ray->origin, gizmoRadius, 12, 0, rayColor, 1);
            primCircleOutline3(&ray->origin, gizmoRadius, 12, 0, rayColor, Z_AXIS);
        }

        if (ray->hover != NULL && ray->intent != VRW_INTENT_PANEL)
        {
            primCircleOutline3(&ray->hover->collInfo.collPosition,
                               vrwHullRadius(ray->hover),
                               24, 0, rayColor, Z_AXIS);
        }
    }

    for (i = 0; i < selSelected.numShips; i++)
    {
        Ship* ship = selSelected.ShipPtr[i];

        primCircleOutline3(&ship->collInfo.collPosition,
                           vrwHullRadius((SpaceObjRotImpTarg*)ship) * 1.1f,
                           24, 0, selColor, Z_AXIS);
    }

    /* Sweep gizmo. The brush is a cone widening from the hand, not a box, so
       that is what gets drawn - a box would misstate which ships are actually
       inside it. Rings down the ray show the capture volume, and the trail of
       recent far-edge positions shows the region already swept. */
    if (((vrw.targetSweepActive && vrw.targetSweepPainting))
        && vrw.sweepHand >= 0
        && vrw.ray[vrw.sweepHand].valid && vrw.sweepReach > 0.0f)
    {
        vrwray const* ray = &vrw.ray[vrw.sweepHand];
        color const brush = colRGB(90, 220, 255);
        color const trailColor = colRGB(50, 130, 170);
        sdword const rings = 4;
        sdword step;

        for (step = 1; step <= rings; step++)
        {
            real32 t = vrw.sweepReach * (real32)step / (real32)rings;
            vector centre;

            centre.x = ray->origin.x + ray->dir.x * t;
            centre.y = ray->origin.y + ray->dir.y * t;
            centre.z = ray->origin.z + ray->dir.z * t;
            /* same radius the accumulator uses at this depth, so the gizmo
               cannot promise a reach the picker does not honour */
            primCircleOutline3(&centre, t * VRW_SWEEP_CONE_TAN, 20, 0, brush,
                               Z_AXIS);
        }
        for (i = 1; i < vrw.sweepTrailCount; i++)
        {
            primLine3(&vrw.sweepTrail[i - 1], &vrw.sweepTrail[i], trailColor);
        }
        if (vrw.sweepTrailCount > 0)
        {
            primLine3(&ray->origin, &vrw.sweepTrail[0], trailColor);
            primLine3(&ray->origin,
                      &vrw.sweepTrail[vrw.sweepTrailCount - 1], trailColor);
        }
    }

    if (vrw.targetSweepActive)
    {
        color const attackColor = colRGB(255, 80, 70);

        for (i = 0; i < vrw.targetSweep.numTargets; i++)
        {
            SpaceObjRotImpTarg* obj = vrw.targetSweep.TargetPtr[i];

            primCircleOutline3(&obj->collInfo.collPosition,
                               vrwHullRadius(obj) * 1.3f,
                               20, 0, attackColor, Z_AXIS);
        }
    }

    for (i = 0; i < vrw.sweepPreview.numShips; i++)
    {
        Ship* ship = vrw.sweepPreview.ShipPtr[i];

        primCircleOutline3(&ship->collInfo.collPosition,
                           vrwHullRadius((SpaceObjRotImpTarg*)ship) * 1.2f,
                           16, 0, hoverColor, Z_AXIS);
    }

    /* Freehand path. While the hand is still drawing, the live spline through
       the raw samples; after that, the resampled curve the follower is
       actually working from. It keeps drawing once committed - dimmed behind
       the fleet, lit ahead of it, with a ring on the carrot - because seeing
       the route being tracked is the whole point of having drawn one. */
    if (vrw.pathDrawing || vrw.pathCount > 0)
    {
        color const strokeColor = colRGB(120, 200, 255);
        color const flownColor = colRGB(45, 75, 100);
        color const pointColor = colRGB(255, 235, 140);
        real32 ringSize = selAverageSize > 0.0f ? selAverageSize : 150.0f;
        sdword segment, step;

        /* only while the hand is still moving: once the stroke is finished the
           resampled curve below is the same shape, and drawing both doubles
           every line */
        if (vrw.pathDrawing && vrw.pathSampleCount >= 2)
        {
            vector previous = vrw.pathSample[0];

            for (segment = 0; segment + 1 < vrw.pathSampleCount; segment++)
            {
                for (step = 1; step <= VRW_PATH_SPLINE_STEPS; step++)
                {
                    vector current;

                    vrwSplineAt(segment,
                                (real32)step / (real32)VRW_PATH_SPLINE_STEPS,
                                &current);
                    primLine3(&previous, &current, strokeColor);
                    previous = current;
                }
            }
        }
        for (i = 1; i < vrw.pathCount; i++)
        {
            bool32 flown = vrw.pathActive
                && (real32)i * vrw.pathSpacing <= vrw.pathProgress;

            primLine3(&vrw.pathPoint[i - 1], &vrw.pathPoint[i],
                      flown ? flownColor : strokeColor);
        }
        /* Ends only. At this resolution a ring per point would be a tube. */
        if (vrw.pathCount > 0)
        {
            primCircleOutline3(&vrw.pathPoint[0], ringSize, 12, 0, pointColor,
                               Z_AXIS);
            primCircleOutline3(&vrw.pathPoint[vrw.pathCount - 1], ringSize, 12,
                               0, pointColor, Z_AXIS);
        }
        if (vrw.pathActive)
        {
            vector carrot;

            vrwPathPointAt(vrw.pathProgress + vrw.pathLead, &carrot);
            primCircleOutline3(&carrot, ringSize * 1.4f, 16, 0, moveColor,
                               Z_AXIS);
        }
    }

    if (vrw.moveActive)
    {
        /* The cursor is free in space now, so depth has to be readable some
           other way: drop it onto the selection's plane with a vertical line
           and ring the shadow, then join the shadow to the fleet. That trio
           is what tells the eye how far out and how high the point is. */
        vector shadow = vrw.moveDestination;
        real32 ring = selAverageSize > 0.0f ? selAverageSize : 100.0f;

        /* Recompute where the fleet is, every frame. selCentrePoint is a
           global that only moves when somebody calls this, and the last
           caller was whatever began the order - so a selection that is under
           way leaves the line trailing back to where it set off from, drawn
           to a point in empty space the ships have long since passed. */
        selCentrePointCompute();
        shadow.z = selCentrePoint.z;
        /* PC VR 0.12: Homeworld's movement disc. A faint plate on the
           movement plane around the fleet, reaching just past the
           destination, with range rings at round distances and spokes - the
           thing that makes distance and direction readable at a glance. */
        {
            real32 dx = shadow.x - selCentrePoint.x;
            real32 dy = shadow.y - selCentrePoint.y;
            real32 dist = fsqrt(dx * dx + dy * dy);
            real32 plate = dist * 1.15f;
            real32 step = 1.0f;
            real32 rr;
            sdword seg;

            if (plate < ring * 4.0f)
            {
                plate = ring * 4.0f;
            }
            while (step * 10.0f < plate / 4.0f) step *= 10.0f;
            if (step * 5.0f <= plate / 4.0f) step *= 5.0f;
            else if (step * 2.0f <= plate / 4.0f) step *= 2.0f;

            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            glColor4ub(colRed(moveColor), colGreen(moveColor), colBlue(moveColor), 22);
            glBegin(GL_TRIANGLE_FAN);
            glVertex3f(selCentrePoint.x, selCentrePoint.y, selCentrePoint.z);
            for (seg = 0; seg <= 64; seg++)
            {
                real32 a = (real32)seg * (2.0f * PI) / 64.0f;

                glVertex3f(selCentrePoint.x + (real32)cos((double)a) * plate,
                           selCentrePoint.y + (real32)sin((double)a) * plate,
                           selCentrePoint.z);
            }
            glEnd();
            glColor4ub(colRed(moveColor), colGreen(moveColor), colBlue(moveColor), 70);
            for (rr = step; rr <= plate + 0.5f; rr += step)
            {
                glBegin(GL_LINE_LOOP);
                for (seg = 0; seg < 64; seg++)
                {
                    real32 a = (real32)seg * (2.0f * PI) / 64.0f;

                    glVertex3f(selCentrePoint.x + (real32)cos((double)a) * rr,
                               selCentrePoint.y + (real32)sin((double)a) * rr,
                               selCentrePoint.z);
                }
                glEnd();
            }
            glBegin(GL_LINES);
            for (seg = 0; seg < 12; seg++)
            {
                real32 a = (real32)seg * (2.0f * PI) / 12.0f;

                glVertex3f(selCentrePoint.x + (real32)cos((double)a) * step,
                           selCentrePoint.y + (real32)sin((double)a) * step,
                           selCentrePoint.z);
                glVertex3f(selCentrePoint.x + (real32)cos((double)a) * plate,
                           selCentrePoint.y + (real32)sin((double)a) * plate,
                           selCentrePoint.z);
            }
            glEnd();
            glColor4ub(colRed(moveColor), colGreen(moveColor), colBlue(moveColor), 140);
            glBegin(GL_LINE_LOOP);
            for (seg = 0; seg < 64; seg++)
            {
                real32 a = (real32)seg * (2.0f * PI) / 64.0f;

                glVertex3f(selCentrePoint.x + (real32)cos((double)a) * dist,
                           selCentrePoint.y + (real32)sin((double)a) * dist,
                           selCentrePoint.z);
            }
            glEnd();
        }
        primCircleOutline3(&shadow, ring * 2.0f, 32, 0, moveColor, Z_AXIS);
        primLine3(&shadow, &vrw.moveDestination, moveColor);
        primLine3(&selCentrePoint, &shadow, moveColor);
        primCircleOutline3(&vrw.moveDestination, ring, 16, 0, hoverColor, Z_AXIS);
        /* Ghost of the formation: each ship's place relative to the
           selection's centre, carried to the destination. Not when the order
           is going to an object - there it would claim a formation the ships
           will not take up. */
        if (!vrw.moveSnapped)
        {
            sdword i;
            sdword count = selSelected.numShips < 64 ? selSelected.numShips : 64;

            for (i = 0; i < count; i++)
            {
                Ship const* ship = selSelected.ShipPtr[i];
                vector ghost;
                real32 r = vrwHullRadius((SpaceObjRotImpTarg const*)ship);

                ghost.x = vrw.moveDestination.x + ship->posinfo.position.x - selCentrePoint.x;
                ghost.y = vrw.moveDestination.y + ship->posinfo.position.y - selCentrePoint.y;
                ghost.z = vrw.moveDestination.z + ship->posinfo.position.z - selCentrePoint.z;
                primCircleOutline3(&ghost, r > 10.0f ? r : 10.0f, 12, 0, moveColor, Z_AXIS);
            }
        }
    }

    rndTextureEnable(oldTexture);
    rndLightingEnable(oldLighting);
    if (oldFog) glEnable(GL_FOG); else glDisable(GL_FOG);
    glMatrixMode(GL_MODELVIEW);
    glPopMatrix();
    glMatrixMode(GL_PROJECTION);
    glPopMatrix();
    glMatrixMode((GLenum)oldMatrixMode);

    modelDepthAfter = modelDepthBefore;
    projectionDepthAfter = projectionDepthBefore;
    exitError = GL_NO_ERROR;
    if (overlayChecks)
    {
        glGetIntegerv(GL_MODELVIEW_STACK_DEPTH, &modelDepthAfter);
        glGetIntegerv(GL_PROJECTION_STACK_DEPTH, &projectionDepthAfter);
        exitError = glGetError();
    }
    if (vrw.debugFrame % VRW_DEBUG_INTERVAL == 1
        || modelDepthBefore != modelDepthAfter
        || projectionDepthBefore != projectionDepthAfter
        || entryError != GL_NO_ERROR || exitError != GL_NO_ERROR)
    {
        SDL_Log("VRDBG OVERLAY frame=%u stacks=%d/%d->%d/%d "
                "mode=0x%x entryErr=0x%x exitErr=0x%x blue=-Z",
                (unsigned)vrw.debugFrame, (int)modelDepthBefore,
                (int)projectionDepthBefore, (int)modelDepthAfter,
                (int)projectionDepthAfter, (unsigned)oldMatrixMode,
                (unsigned)entryError, (unsigned)exitError);
    }
}

/* PC VR 0.32: zoom so that `target` stays where it is in the room while
   everything grows or shrinks around it - the left stick's zoom toward what
   the left laser is on. FALSE when the ship is gone or the view can't zoom. */
bool32 vrWorldZoomAround(void* target, real32 ratio)
{
    Node* node;
    Ship* ship = NULL;
    real32 before, applied;
    vector p, shift;

    if (!vrw.worldValid || vrwCameraLocked() || vrw.sensorsOverlay || target == NULL || ratio <= 0.0f)
    {
        return FALSE;
    }
    for (node = universe.ShipList.head; node != NULL; node = node->next)
    {
        if (listGetStructOfNode(node) == target)
        {
            ship = (Ship*)target;
            break;
        }
    }
    if (ship == NULL || (ship->flags & SOF_Dead))
    {
        return FALSE;
    }
    p = ship->collInfo.collPosition;
    before = vrwActualCamera()->distance;
    vrwZoomCamera(vrwRememberCamera(), ratio);
    vrwZoomCamera(vrwActualCamera(), ratio);
    applied = vrwActualCamera()->distance / before;
    /* a zoom about the focus point, then the focus slid toward the ship by
       the same proportion: together, a zoom about the ship */
    vrwFreeLookStart();
    shift.x = (p.x - vrw.freeLookat.x) * (1.0f - applied);
    shift.y = (p.y - vrw.freeLookat.y) * (1.0f - applied);
    shift.z = (p.z - vrw.freeLookat.z) * (1.0f - applied);
    vecAddTo(vrw.freeLookat, shift);
    vecAddTo(vrw.freeTarget, shift);
    vrwClampToAllies(&vrw.freeLookat);
    vrwClampToAllies(&vrw.freeTarget);
    vrwCameraTouched(CAM_USER_MOVED | CAM_USER_ZOOMED);
    return TRUE;
}


#endif /* HW_ENABLE_VR */
