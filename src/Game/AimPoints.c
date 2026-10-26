/*=============================================================================
    Name    : AimPoints.c
    Purpose : PC VR 0.31 - varied aim points on enemy ships (see AimPoints.h),
              plus a test aid that stages battles and tallies hit rates.
=============================================================================*/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "AimPoints.h"
#include "SpaceObj.h"
#include "Universe.h"
#include "UnivUpdate.h"
#include "ClassDefs.h"
#include "Matrix.h"
#include "CommandLayer.h"
#include "ShipSelect.h"
#include "LinkedList.h"
#include "ObjTypes.h"
#include "RaceDefs.h"
#include <SDL2/SDL.h>

bool32 aimBeamContext = FALSE;

static bool32 aimCentreOnly(void)
{
    static int centre = -1;

    if (centre < 0)
    {
        centre = getenv("HW_AIM_CENTRE") != NULL ? 1 : 0;
    }
    return centre;
}

static udword aimHash(udword x)
{
    x ^= x >> 16; x *= 0x7feb352du;
    x ^= x >> 15; x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

static real32 aimU(udword h)
{
    return (real32)(h & 0xffffff) / 16777215.0f;
}

/* a point on/in the target, in its own (object) coordinates */
static void aimLocalPoint(Ship const *t, udword seed, bool32 strafer, vector *local)
{
    StaticCollInfo const *sc = &t->staticinfo->staticheader.staticCollInfo;
    bool32 big = t->staticinfo->shipclass <= CLASS_Frigate;
    vector lo, hi, c, half;
    sdword nLights = (sdword)t->nDamageLights;
    sdword nGuns = t->staticinfo->gunStaticInfo != NULL ? t->staticinfo->gunStaticInfo->numGuns : 0;
    udword h = aimHash(seed);

    if (sc->uplength <= 0.0f)
    {
        *local = sc->collsphereoffset;
        return;
    }
    lo = sc->collrectoffset;
    hi.x = lo.x + sc->uplength; hi.y = lo.y + sc->rightlength; hi.z = lo.z + sc->forwardlength;
    c.x = 0.5f * (lo.x + hi.x); c.y = 0.5f * (lo.y + hi.y); c.z = 0.5f * (lo.z + hi.z);
    half.x = 0.5f * sc->uplength; half.y = 0.5f * sc->rightlength; half.z = 0.5f * sc->forwardlength;

    /* big ships: mostly the model's own hull points - where its damage
       effects show, and its gun mounts */
    /* fighters and corvettes strafe past with fixed guns: they keep to the
       middle of anything they shoot at, or they would miss more */
    if (strafer)
    {
        big = FALSE;
    }
    if (big && nLights + nGuns > 0 && aimU(h) < 0.75f)
    {
        sdword i = (sdword)(aimHash(h ^ 0x9e3779b9u) % (udword)(nLights + nGuns));

        if (i < nLights)
        {
            vecScalarMultiply(*local, t->damageLights[i].position, t->magnitudeSquared);
        }
        else
        {
            *local = t->staticinfo->gunStaticInfo->gunstatics[i - nLights].position;
        }
        /* pulled a third of the way to the middle (mounts sit at the edges),
           and kept inside the box, so the shot still meets the ship */
        local->x += (c.x - local->x) * 0.35f; local->y += (c.y - local->y) * 0.35f; local->z += (c.z - local->z) * 0.35f;
        local->x = local->x < lo.x ? lo.x : local->x > hi.x ? hi.x : local->x;
        local->y = local->y < lo.y ? lo.y : local->y > hi.y ? hi.y : local->y;
        local->z = local->z < lo.z ? lo.z : local->z > hi.z ? hi.z : local->z;
        return;
    }
    /* otherwise somewhere in the middle of the box: the middle half on
       fighters and corvettes, so hit rates on small fast ships hold */
    {
        real32 frac = big ? 0.6f : 0.45f;

        local->x = c.x + half.x * frac * (2.0f * aimU(aimHash(h + 1)) - 1.0f);
        local->y = c.y + half.y * frac * (2.0f * aimU(aimHash(h + 2)) - 1.0f);
        local->z = c.z + half.z * frac * (2.0f * aimU(aimHash(h + 3)) - 1.0f);
    }
}

static void aimToWorld(Ship const *t, vector const *local, vector *out)
{
    vector w;

    matMultiplyMatByVec(&w, (matrix *)&t->rotinfo.coordsys, (vector *)local);
    vecAdd(*out, w, t->posinfo.position);
}

void aimPointGet(Ship const *shooter, SpaceObjRotImpTarg const *target, bool32 beam, vector *out)
{
    Ship const *t;
    udword pair, k;
    real32 period, phase, tt, f;
    vector a, b;
    bool32 strafer;

    *out = target->collInfo.collPosition;
    if (aimCentreOnly() || shooter == NULL || target->objtype != OBJ_ShipType)
    {
        return;
    }
    t = (Ship const *)target;
    if (t->staticinfo == NULL || t->playerowner == shooter->playerowner)
    {
        return;                         /* friends (docking, guarding, repairs): the centre as before */
    }
    pair = ((udword)shooter->shipID.shipNumber << 16) ^ (udword)t->shipID.shipNumber;
    period = 3.0f + (real32)(aimHash(pair) % 4000u) / 1000.0f;          /* 3-7 s per point */
    phase = aimU(aimHash(pair ^ 0x5bd1e995u)) * period;
    tt = (universe.totaltimeelapsed + phase) / period;
    k = (udword)floorf(tt);
    f = tt - floorf(tt);
    strafer = shooter->staticinfo != NULL && shooter->staticinfo->shipclass >= CLASS_Corvette;
    aimLocalPoint(t, pair + k * 0x632be5abu, strafer, &a);
    if (beam)
    {
        /* a beam drags from one point to the next */
        aimLocalPoint(t, pair + (k + 1) * 0x632be5abu, strafer, &b);
        f = f * f * (3.0f - 2.0f * f);
        a.x += (b.x - a.x) * f; a.y += (b.y - a.y) * f; a.z += (b.z - a.z) * f;
    }
    aimToWorld(t, &a, out);
}

void aimPointForMissile(udword missileNumber, Ship const *launcher, SpaceObjRotImpTarg const *target, vector *out)
{
    Ship const *t;
    vector a;

    *out = target->collInfo.collPosition;
    if (aimCentreOnly() || target->objtype != OBJ_ShipType)
    {
        return;
    }
    t = (Ship const *)target;
    if (t->staticinfo == NULL || (launcher != NULL && t->playerowner == launcher->playerowner))
    {
        return;
    }
    aimLocalPoint(t, (missileNumber * 0x9e3779b1u) ^ ((udword)t->shipID.shipNumber << 16), FALSE, &a);
    aimToWorld(t, &a, out);
}

/*=============================================================================
    Test aid: HW_TEST_BATTLE=1 stages small battles away from the player's
    Mothership in each mission and logs shots, hits and damage by attacker
    and target class ("AIMTEST" lines). Run once with HW_AIM_CENTRE=1 and
    once without to compare old and new aiming.
=============================================================================*/
#define AIM_CLASSES 9
#define AIM_GROUPS  5
#define AIM_SIDE    8

static int aimBattle = -1;
static double aimShots[AIM_CLASSES][AIM_CLASSES][3], aimHits[AIM_CLASSES][AIM_CLASSES][3], aimDmg[AIM_CLASSES][AIM_CLASSES][3];

static bool32 aimBattleOn(void)
{
    if (aimBattle < 0)
    {
        aimBattle = getenv("HW_TEST_BATTLE") != NULL ? 1 : 0;
    }
    return aimBattle;
}

static sdword aimClassOf(void const *obj)
{
    SpaceObj const *o = (SpaceObj const *)obj;
    sdword c;

    if (o == NULL || o->objtype != OBJ_ShipType)
    {
        return -1;
    }
    c = ((Ship const *)o)->staticinfo->shipclass;
    return (c >= 0 && c < AIM_CLASSES) ? c : -1;
}

void aimStatShot(Ship const *shooter, void const *target, sdword kind)
{
    sdword a = aimClassOf(shooter), b = aimClassOf(target);

    if (aimBattleOn() && a >= 0 && b >= 0 && kind >= 0 && kind < 3)
    {
        aimShots[a][b][kind] += 1.0;
    }
}

void aimStatHit(Ship const *shooter, void const *target, sdword kind, real32 damage)
{
    sdword a = aimClassOf(shooter), b = aimClassOf(target);

    if (aimBattleOn() && a >= 0 && b >= 0 && kind >= 0 && kind < 3)
    {
        aimHits[a][b][kind] += 1.0;
        aimDmg[a][b][kind] += damage;
    }
}

typedef struct
{
    sdword type[2];                     /* player side, enemy side */
    sdword count[2];
    Ship *ships[2][AIM_SIDE];
    sdword alive[2];
    real32 endTime;                     /* when one side was wiped out, or -1 */
} aimgroup;

static aimgroup aimGroups[AIM_GROUPS];
static sdword aimWave = 0;
static bool32 aimWaveActive = FALSE;
static real32 aimWaveStart = 0.0f, aimLastOrders = 0.0f, aimLastTime = 0.0f;
static double aimKillTime[AIM_GROUPS], aimKillCount[AIM_GROUPS];

static bool32 aimShipAlive(Ship *s)
{
    Node *node;

    for (node = universe.ShipList.head; node != NULL; node = node->next)
    {
        if ((Ship *)listGetStructOfNode(node) == s)
        {
            return !bitTest(s->flags, SOF_Dead);
        }
    }
    return FALSE;
}

static void aimOrder(aimgroup *g, sdword side)
{
    SelectCommand *sel = malloc(sizeofSelectCommand(AIM_SIDE));
    SelectAnyCommand *tgt = malloc(sizeof(SelectAnyCommand) + sizeof(TargetPtr) * AIM_SIDE);
    sdword i;

    if (sel == NULL || tgt == NULL)
    {
        free(sel); free(tgt);
        return;
    }
    sel->numShips = 0;
    tgt->numTargets = 0;
    for (i = 0; i < g->count[side]; i++)
    {
        if (g->ships[side][i] != NULL)
        {
            sel->ShipPtr[sel->numShips++] = g->ships[side][i];
        }
    }
    for (i = 0; i < g->count[!side]; i++)
    {
        if (g->ships[!side][i] != NULL)
        {
            tgt->TargetPtr[tgt->numTargets++] = (TargetPtr)g->ships[!side][i];
        }
    }
    if (sel->numShips > 0 && tgt->numTargets > 0)
    {
        clAttack(&universe.mainCommandLayer, sel, (AttackCommand *)tgt);
    }
    free(sel);
    free(tgt);
}

static void aimReport(char const *when)
{
    static char const *names[AIM_CLASSES] = {"Mothership", "HeavyCruiser", "Carrier", "Destroyer", "Frigate", "Corvette", "Fighter", "Resource", "NonCombat"};
    static char const *kinds[3] = {"bullet", "beam", "missile"};
    sdword a, b, k, g;

    SDL_Log("AIMTEST %s (centre aiming %s), waves %d", when, aimCentreOnly() ? "ON" : "off", (int)aimWave);
    for (a = 0; a < AIM_CLASSES; a++)
    {
        for (b = 0; b < AIM_CLASSES; b++)
        {
            for (k = 0; k < 3; k++)
            {
                if (aimShots[a][b][k] > 0.0 || aimHits[a][b][k] > 0.0)
                {
                    SDL_Log("AIMTEST %-10s -> %-10s %-7s shots %7.0f hits %7.0f (%5.1f%%) damage %9.0f",
                            names[a], names[b], kinds[k], aimShots[a][b][k], aimHits[a][b][k],
                            aimShots[a][b][k] > 0.0 ? 100.0 * aimHits[a][b][k] / aimShots[a][b][k] : 0.0, aimDmg[a][b][k]);
                }
            }
        }
    }
    for (g = 0; g < AIM_GROUPS; g++)
    {
        if (aimKillCount[g] > 0.0)
        {
            SDL_Log("AIMTEST group %d: wiped out in %d waves, mean %.1f s", (int)g, (int)aimKillCount[g], aimKillTime[g] / aimKillCount[g]);
        }
    }
}

void aimTestBattleThink(void)
{
    /* candidates per group side, first loaded one wins (a mission only
       loads the ship types it needs) */
    static sdword const cand[AIM_GROUPS][2][4] = {
        {{LightInterceptor, HeavyInterceptor, AttackBomber, DefenseFighter}, {LightInterceptor, HeavyInterceptor, AttackBomber, DefenseFighter}},
        {{HeavyInterceptor, LightInterceptor, AttackBomber, -1}, {StandardFrigate, DDDFrigate, DFGFrigate, -1}},
        {{HeavyCorvette, LightCorvette, MultiGunCorvette, -1}, {LightCorvette, HeavyCorvette, MultiGunCorvette, -1}},
        {{IonCannonFrigate, -1, -1, -1}, {StandardFrigate, DDDFrigate, DFGFrigate, -1}},
        {{MissileDestroyer, StandardDestroyer, HeavyCruiser, Carrier}, {StandardDestroyer, MissileDestroyer, HeavyCruiser, Carrier}},
    };
    static sdword const counts[AIM_GROUPS][2] = {{8, 8}, {8, 3}, {4, 4}, {2, 2}, {1, 1}};
    real32 now = universe.totaltimeelapsed;
    Player *me = universe.curPlayerPtr, *them;
    Ship *mother;
    sdword g, side, i;

    if (!aimBattleOn())
    {
        return;
    }
    {
        static real32 lastNote = -100.0f;

        if (now - lastNote > 20.0f || now < lastNote)
        {
            SDL_Log("AIMTEST state: t=%.1f players=%d me=%p mother=%p", now, (int)universe.numPlayers, (void *)me,
                    me != NULL ? (void *)me->PlayerMothership : NULL);
            lastNote = now;
        }
    }
    if (me == NULL || universe.numPlayers < 2)
    {
        return;
    }
    if (now < aimLastTime - 1.0f)
    {
        aimWaveActive = FALSE;          /* a new mission: the old ships are gone */
    }
    aimLastTime = now;
    them = &universe.players[me == &universe.players[0] ? 1 : 0];
    mother = me->PlayerMothership;
    if (mother == NULL)
    {
        Node *node;

        for (node = universe.ShipList.head; node != NULL && mother == NULL; node = node->next)
        {
            Ship *s = (Ship *)listGetStructOfNode(node);

            if (s->playerowner == me)
            {
                mother = s;             /* any of the player's ships will do as a reference */
            }
        }
        if (mother == NULL)
        {
            return;
        }
    }
    if (!aimWaveActive)
    {
        if (now < 8.0f)
        {
            return;
        }
        for (g = 0; g < AIM_GROUPS; g++)
        {
            aimgroup *gr = &aimGroups[g];

            sdword race[2];

            memset(gr, 0, sizeof(*gr));
            gr->endTime = -1.0f;
            for (side = 0; side < 2; side++)
            {
                sdword c, r;

                gr->type[side] = -1;
                for (c = 0; c < 4 && gr->type[side] < 0; c++)
                {
                    for (r = R1; r <= R2 && cand[g][side][c] >= 0; r++)
                    {
                        ShipStaticInfo *si = GetShipStaticInfo((ShipType)cand[g][side][c], (ShipRace)r);

                        if (si != NULL && (si->staticheader.infoFlags & IF_InfoLoaded) && si->staticheader.pMexData != NULL)
                        {
                            gr->type[side] = cand[g][side][c];
                            race[side] = r;
                            break;
                        }
                    }
                }
            }
            if (gr->type[0] < 0 || gr->type[1] < 0)
            {
                gr->type[0] = gr->type[1] = -1;
                continue;                       /* not available in this mission */
            }
            SDL_Log("AIMTEST group %d: %s x%d vs %s x%d", (int)g, ShipTypeToStr((ShipType)gr->type[0]), (int)counts[g][0],
                    ShipTypeToStr((ShipType)gr->type[1]), (int)counts[g][1]);
            for (side = 0; side < 2; side++)
            {
                gr->count[side] = counts[g][side];
                for (i = 0; i < gr->count[side]; i++)
                {
                    vector pos = mother->posinfo.position;

                    pos.x += 9000.0f + (real32)g * 3500.0f;
                    pos.y += (side == 0 ? -1200.0f : 1200.0f) + (real32)((i % 4) - 2) * 250.0f;
                    pos.z += (real32)(i / 4) * 250.0f;
                    gr->ships[side][i] = univAddShip((ShipType)gr->type[side], (ShipRace)race[side], &pos, side == 0 ? me : them, 0);
                }
            }
        }
        aimWaveActive = TRUE;
        aimWave++;
        aimWaveStart = now;
        aimLastOrders = -100.0f;
        SDL_Log("AIMTEST wave %d started", (int)aimWave);
    }
    /* tidy up the dead, note when a group is decided */
    for (g = 0; g < AIM_GROUPS; g++)
    {
        aimgroup *gr = &aimGroups[g];

        for (side = 0; side < 2; side++)
        {
            gr->alive[side] = 0;
            for (i = 0; i < gr->count[side]; i++)
            {
                if (gr->ships[side][i] != NULL && !aimShipAlive(gr->ships[side][i]))
                {
                    gr->ships[side][i] = NULL;
                }
                gr->alive[side] += gr->ships[side][i] != NULL;
            }
        }
        if (gr->endTime < 0.0f && (gr->alive[0] == 0 || gr->alive[1] == 0))
        {
            gr->endTime = now;
            aimKillTime[g] += now - aimWaveStart;
            aimKillCount[g] += 1.0;
        }
    }
    if (now - aimLastOrders > 8.0f)
    {
        for (g = 0; g < AIM_GROUPS; g++)
        {
            aimOrder(&aimGroups[g], 0);
            aimOrder(&aimGroups[g], 1);
        }
        aimLastOrders = now;
    }
    if (now - aimWaveStart > 75.0f)
    {
        aimReport("so far");
        aimWaveActive = FALSE;          /* next wave, alongside what is left */
    }
}
