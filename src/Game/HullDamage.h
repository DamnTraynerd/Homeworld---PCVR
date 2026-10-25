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

#define HD_MARKS 24                     /* remembered per ship */

typedef struct
{
    real32 x, y, z;                     /* where it met the hull's collision box, ship space */
    real32 dx, dy, dz;                  /* the shot's direction, ship space (unit) */
    real32 radius;                      /* game units */
    real32 strength;                    /* 0..1: how burnt */
    real32 hitTime;                     /* universe time of the latest hit, for the glow */
} hdmark;

struct Ship;

void hdHit(struct Ship *ship, vector const *worldHit, vector const *worldDir, real32 damage);
hdmark const *hdMarks(struct Ship *ship, sdword *count);
void hdShipGone(struct Ship *ship);
void hdClear(void);
void hdSave(char const *saveFileName);
void hdLoad(char const *saveFileName);
void hdTestInject(struct Ship *ship);   /* test aid: HW_TEST_DAMAGE=<marks> */

#endif
