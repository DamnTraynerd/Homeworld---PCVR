/*=============================================================================
    Name    : AimPoints.h
    Purpose : PC VR 0.31 - where on an enemy ship each attacker aims.

    The original game aimed every gun and missile at the centre of the
    target's collision box, so all hits landed in one spot. Now each attacker
    picks its own point on each target - on big ships one of the model's own
    hull points (damage lights, gun mounts), on small ones somewhere in the
    middle half of the box - and moves to another every few seconds. Beams
    sweep smoothly from one point to the next. Missiles keep the point they
    were launched with.

    The points come from a hash of the two ships' numbers and the game clock
    (no random numbers are drawn), so every machine in a multiplayer game
    aims identically.

    HW_AIM_CENTRE=1 restores the original centre aiming (test aid).
=============================================================================*/

#ifndef ___AIMPOINTS_H
#define ___AIMPOINTS_H

#include "Types.h"
#include "Vector.h"

struct Ship;
struct SpaceObjRotImpTarg;

/* the world point `shooter` should aim at on `target` (its collision centre
   when nothing better applies). beam: sweep rather than hold */
void aimPointGet(struct Ship const *shooter, struct SpaceObjRotImpTarg const *target, bool32 beam, vector *out);
/* a missile's own aim point, fixed for its flight */
void aimPointForMissile(udword missileNumber, struct Ship const *launcher, struct SpaceObjRotImpTarg const *target, vector *out);

extern bool32 aimBeamContext;          /* set while a beam gun is aiming */

/* test aid (HW_TEST_BATTLE): shot and hit tallies */
void aimStatShot(struct Ship const *shooter, void const *target, sdword kind);
void aimStatHit(struct Ship const *shooter, void const *target, sdword kind, real32 damage);
void aimTestBattleThink(void);

#endif
