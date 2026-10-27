/*=============================================================================
    Name    : vr.h
    Purpose : OpenXR presentation layer (Meta Quest / Android).

    "Theater mode": the game renders its normal mono frame into the window
    framebuffer; each frame is copied into an OpenXR swapchain and shown on
    a large virtual screen (composition quad layer) in the headset.

    Created 24/07/2026
=============================================================================*/

#ifndef ___VR_H
#define ___VR_H

#include "Types.h"

#ifdef HW_ENABLE_VR

/* Initialize OpenXR against the current EGL context. width/height is the
   size of the frames the game renders (and of the swapchain). Returns TRUE
   on success; on failure the game simply keeps running flat. */
bool32 vrInit(sdword width, sdword height);

/* TRUE when an OpenXR session is up (init succeeded and not shut down). */
bool32 vrActive(void);
bool32 vrCinemaActive(void);                /* cutscene on the cinema screen */

/* Present the frame currently in the window framebuffer to the headset.
   Called from rndFlush() before SDL_GL_SwapWindow. Also pumps OpenXR
   events; no-op while inactive. */
void vrFrame(void);

void vrShutdown(void);

/* Stereo world rendering hooks, called from rglu.c during the per-eye
   passes. Outside an eye pass both are no-ops. */

/* Replaces the symmetric game frustum with the eye's asymmetric one.
   Returns TRUE when it did (caller returns without building its own). */
bool32 vrEyeProjection(real32 zNear, real32 zFar);

/* Pre-multiplies the head-tracking eye view onto the modelview stack,
   so the game's own lookat applies on top of it. */
void vrEyeApplyView(void);

/* TRUE while a per-eye world render pass is running. Frame statistics
   (AutoLOD polygon counts etc.) must only accumulate in the mono pass. */
bool32 vrEyePassActive(void);

/* TRUE while the in-game interface is shown on a see-through HUD panel: the
   mono view behind it is cleared to transparent (see mainrgn.c), and screen
   overlays that only make sense over the flat view are skipped. */
bool32 vrHudTransparent(void);

/* TRUE when the game's own mouse cursor should not be drawn: on the
   see-through HUD while no hand is pointing at it, so it does not hang in
   mid-air where the pointer last left the interface. */
bool32 vrHudCursorHidden(void);

/* PC VR 0.11: TRUE in the mono pass when its world render is not needed
   (the eyes draw the world; the HUD is see-through), and TRUE in the one
   pass per frame that feeds auto-LOD its polygon count. */
bool32 vrMonoWorldSkipped(void);
bool32 vrLodCountingPass(void);

/* Pixels per degree at the centre of the current eye pass, or 0 outside one. */
real32 vrEyePixelsPerDegree(void);
real32 vrEyeLineScale(void);
bool32 vrBloomApply(unsigned int srcTex, int w, int h, unsigned int dstFbo, int level);
void vrBloomCaptureBackground(unsigned int srcFbo, int w, int h, unsigned int format);
void vrEyeBackgroundDone(void);
sdword vrEyeLightingMode(void);
bool32 vrLitBegin(real32 const* vertices, sdword count, sdword stride, void const* part);  /* PC VR 0.30: the part's vertices, for culling marks */
void vrLitMaterial(void);
void vrLitEnd(void);
bool32 vrLitOutlineBegin(real32 partRadius);   /* PC VR 0.28: cel ink lines; 0.29: sized */
void vrLitShipSize(real32 radius);          /* PC VR 0.29: ship about to be drawn, or 0 */
void vrLitShipDamage(void *ship);           /* PC VR 0.29: its scorch marks (a Ship*) */
bool32 vrBattleDamageShown(void);           /* PC VR 0.30: Display -> Battle damage On */
bool32 vrEffectsReduced(void);
real32 vrViewSizeMetres(void);              /* PC VR 0.33.2 */              /* PC VR 0.32.1: Display -> Effects Reduced */
void vrGlCheckpoint(char const* where);     /* PC VR 0.32 test aid (HW_GL_CHECK=1) */
void vrLitOutlineEnd(void);
real32 vrCelOutlineWidth(void);
void vrLitShipMatrix(real32 const* world);
void vrLitEyeBegin(void);
void vrShadowRender(real32 const center[3], real32 radius);
void vrShadowSkip(void);

#ifndef HW_VR_GL4ES
/* PC VR: MSAA sample count for the eye renders (default 4, 0 = off). Read
   when the eye buffers are created, so set it before the session starts. */
extern sdword vrMsaaRequested;
#endif

/* Keep the head out of the next rgluLookAt, for code that needs the game
   camera on its own. Restore with the value Suspend returned. */
bool32 vrEyeViewSuspend(void);
void   vrEyeViewResume(bool32 previous);

/* Diagnostic hooks used by render.c.  They are deliberately cheap outside
   the periodic VRDBG sample frame. */
void vrDebugRenderPass(real32 const view[16], real32 const projection[16],
                       real32 const eye[3], real32 const lookat[3]);
void vrDebugRenderObject(sdword objtype, real32 const worldPos[3], sdword lod);

#endif /* HW_ENABLE_VR */

#endif
