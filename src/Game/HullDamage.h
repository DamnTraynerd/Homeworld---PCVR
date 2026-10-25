/*=============================================================================
    Name    : HullDamage.h
    Purpose : PC VR 0.29 - persistent battle damage. Where shots land on a
              ship is remembered (in the ship's own space), so the hull can
              show scorch marks there for the rest of the ship's life -
              through repairs, docking, hyperspace between missions and
              saved games.
=============================================================================*/

#ifndef ___HULLDAMAGE_H
#define ___HULLDAMAGE_H

#include "Types.h"
#include "Vector.h"

#define HD_MARKS 64                     /* remembered per ship (PC VR 0.30: was 24; fewer on small ships) */

/* PC VR 0.30: what made a mark - picks its row of the decal sheet */
#define HD_GUN      0                   /* bullets: scorches and pits */
#define HD_MISSILE  1                   /* missiles and heavy shells: blast holes */
#define HD_BEAM     2                   /* ion beams: melted gouges */
#define HD_HEAVY    3                   /* several hits merged: buckled, torn plating */

typedef struct
{
    real32 x, y, z;                     /* where it met the hull's collision box, ship space */
    real32 dx, dy, dz;                  /* the shot's direction, ship space (unit) */
    real32 radius;                      /* game units */
    real32 strength;                    /* 0..1: how hard it was hit */
    real32 hitTime;                     /* universe time of the latest hit, for the glow */
    real32 spin;                        /* PC VR 0.30: decal turned this far (radians) */
    real32 owed;                        /* PC VR 0.30: hit points still to repair */
    ubyte kind, variant;                /* PC VR 0.30: decal sheet row, column */
    ubyte repaired;                     /* PC VR 0.30: patched over */
    ubyte merged;                       /* PC VR 0.30: hits merged into it */
    real32 surf;                        /* PC VR 0.30: hull surface this far along dir, or < 0 not yet found */
} hdmark;

struct Ship;

void hdHit(struct Ship *ship, vector const *worldHit, vector const *worldDir, real32 damage, sdword kind);
void hdRepairUpdate(struct Ship *ship);
sdword hdCap(struct Ship *ship);        /* PC VR 0.30: marks kept on this ship, by its size */  /* health regained -> marks patched, oldest first */
hdmark const *hdMarks(struct Ship *ship, sdword *count);
void hdShipGone(struct Ship *ship);
void hdClear(void);
void hdSave(char const *saveFileName);
void hdLoad(char const *saveFileName);
void hdTestInject(struct Ship *ship);   /* test aid: HW_TEST_DAMAGE=<marks> */
void hdEffectsThink(struct Ship *ship); /* PC VR 0.30: smoke, fire, sparks, arcs at the worst marks */
void hdfxRender(void);                  /* PC VR 0.30: draw the sparks and arcs (world modelview) */

#endif
