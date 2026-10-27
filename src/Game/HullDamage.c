/*=============================================================================
    Name    : HullDamage.c
    Purpose : PC VR 0.29 - persistent battle damage (see HullDamage.h).

    Each ship that has been hit gets a small record of up to HD_MARKS hit
    spots, kept by the ship's address so it simply travels with the ship
    object - including through docking and the hyperspace jump between
    missions, where the player's ships are carried over in memory. Hits close
    to an existing mark deepen it (a beam playing over one spot burns it in)
    instead of using up another.

    Saved games: the marks are written beside the save as "<save>.dmg", keyed
    by each ship's number in that save, and matched back to the loaded ships.
    The save itself is untouched, so saves stay compatible both ways; a save
    without the .dmg file just loads clean hulls.

    PC VR 0.30: marks are drawn as decals (gun, missile, beam, or heavy for
    merged hits). Health the ship regains - repair corvettes, docking, the
    Mothership - pays off the marks oldest first, and a paid-off mark is
    shown patched over with scrap plate; at full health they all are. A new
    hit on a patch tears it open again.
=============================================================================*/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "HullDamage.h"
#include "SpaceObj.h"
#include "Universe.h"
#include "LinkedList.h"
#include "Matrix.h"
#include "File.h"
#include "Debug.h"
#include "ClassDefs.h"
#include <SDL2/SDL.h>

#define HD_TABLE_SIZE   4096            /* power of two, >> ships alive */
#define HD_FILE_MAGIC   "HWDMG003"
#define HD_FILE_MAGIC2  "HWDMG002"          /* 0.29 files: no kinds, nothing repaired */

typedef struct
{
    Ship *ship;
    sdword count;
    real32 lastHealth;                  /* PC VR 0.30: to see repairs happen */
    hdmark mark[HD_MARKS];
    real32 nextSmoke[HD_MARKS];         /* PC VR 0.30: effect timers (not saved) */
    real32 nextFx[HD_MARKS];
    real32 burnUntil[HD_MARKS];         /* PC VR 0.31: burning until then */
    real32 nextBurnRoll[HD_MARKS];
} hdentry;

/* the 0.29 mark, for reading old .dmg files */
typedef struct
{
    real32 x, y, z, dx, dy, dz, radius, strength, hitTime;
} hdmark2;

static hdentry *hdTable[HD_TABLE_SIZE];
static sdword hdLive = 0;
/* PC VR 0.33.3: a destroyed ship's slot holds this marker, its record freed;
   once a quarter of the table is markers it is rebuilt, so lookups never
   end up walking a table full of the dead (it used to fill over a long
   campaign, and every undamaged ship then scanned all of it, every frame) */
static hdentry hdDeadMarker;
#define HD_DEAD (&hdDeadMarker)
static sdword hdDead = 0;

static udword hdHash(Ship *ship)
{
    uintptr_t p = (uintptr_t)ship;

    p ^= p >> 17;
    p *= 0x9E3779B1u;
    return (udword)(p >> 7) & (HD_TABLE_SIZE - 1);
}

static hdentry **hdFind(Ship *ship, bool32 create)
{
    udword i = hdHash(ship), n;
    hdentry **firstFree = NULL;

    for (n = 0; n < HD_TABLE_SIZE; n++, i = (i + 1) & (HD_TABLE_SIZE - 1))
    {
        hdentry *e = hdTable[i];

        if (e == NULL)
        {
            if (firstFree == NULL)
            {
                firstFree = &hdTable[i];
            }
            break;
        }
        if (e == HD_DEAD)
        {
            if (firstFree == NULL)
            {
                firstFree = &hdTable[i];
            }
            continue;
        }
        if (e->ship == ship)
        {
            return &hdTable[i];
        }
    }
    if (!create || firstFree == NULL || hdLive >= HD_TABLE_SIZE * 3 / 4)
    {
        return NULL;
    }
    {
        hdentry *fresh = calloc(1, sizeof(hdentry));

        if (fresh == NULL)
        {
            return NULL;
        }
        if (*firstFree == HD_DEAD)
        {
            hdDead--;
        }
        *firstFree = fresh;
    }
    (*firstFree)->ship = ship;
    (*firstFree)->lastHealth = ship->health;
    hdLive++;
    return firstFree;
}

/*-----------------------------------------------------------------------------
    Name        : hdHit
    Description : remember a hit on a ship
    Inputs      : worldHit - where the shot met the ship's collision box
                  worldDir - the shot's direction (the mark is drawn on the
                    hull surfaces facing it, around its line of flight, as the
                    box can sit some way off the hull)
                  damage - hit points it took
----------------------------------------------------------------------------*/
sdword hdCap(Ship *ship)
{
    switch (ship->staticinfo->shipclass)
    {
        case CLASS_Mothership:
        case CLASS_HeavyCruiser:
        case CLASS_Carrier:
        case CLASS_Destroyer:   return 64;
        case CLASS_Frigate:     return 32;
        case CLASS_Corvette:    return 4;       /* PC VR 0.32.1: was 16 */
        case CLASS_Fighter:     return 4;       /* PC VR 0.32.1: was 8 */
        default:                return 16;
    }
}

static void hdfxShipGone(Ship *ship);

static real32 hdRand01(void)
{
    return (real32)(rand() % 10000) / 10000.0f;
}

/* PC VR 0.31: not every hit leaves a mark. The chance grows with the
   weapon's punch, the size of the hit against the ship's toughness, and how
   worn the ship already is; heavy armour on capital ships shrugs more off.
   P = weapon x size x armour x wear, at most 1. */
/* PC VR 0.32: test switches read once (getenv walks the whole environment) */
static bool32 hdEnv(sdword which)
{
    static sdword cached[2] = {-1, -1};
    static char const *const names[2] = {"HW_TEST_DAMAGE", "HW_TEST_BURN"};

    if (cached[which] < 0)
    {
        cached[which] = getenv(names[which]) != NULL ? 1 : 0;
    }
    return cached[which];
}

static bool32 hdMarkRoll(Ship *ship, real32 damage, sdword kind)
{
    static real32 const weapon[4] = {0.25f, 0.9f, 0.6f, 0.9f};     /* gun, missile/shell, beam, heavy */
    real32 maxHealth = ship->staticinfo->maxhealth > 1.0f ? ship->staticinfo->maxhealth : 1.0f;
    real32 s = damage / maxHealth, size, armour, wear, h, p;

    if (hdEnv(0))
    {
        return TRUE;                    /* test hits always mark */
    }
    size = 0.35f + 15.0f * s;
    size = size < 0.35f ? 0.35f : size > 1.6f ? 1.6f : size;
    switch (ship->staticinfo->shipclass)
    {
        case CLASS_Mothership: case CLASS_HeavyCruiser: case CLASS_Carrier: case CLASS_Destroyer:
            armour = 0.6f; break;
        case CLASS_Frigate:
            armour = 0.8f; break;
        default:
            armour = 1.0f; break;
    }
    h = ship->health / maxHealth;
    h = h < 0.0f ? 0.0f : h > 1.0f ? 1.0f : h;
    wear = 0.6f + 0.8f * (1.0f - h);
    p = weapon[kind & 3] * size * armour * wear;
    return hdRand01() < p;
}

void hdHit(Ship *ship, vector const *worldHit, vector const *worldDir, real32 damage, sdword kind)
{
    hdentry **slot, *e;
    vector rel, local, dirLocal;
    real32 dirLen;
    real32 shipR, r, maxR, maxHealth, weakest = 1e30f;
    sdword i, nearest = -1, weakestIndex = 0;
    real32 nearestD2 = 1e30f;

    if (ship == NULL || ship->objtype != OBJ_ShipType || ship->staticinfo == NULL || damage <= 0.0f)
    {
        return;
    }
    if ((slot = hdFind(ship, TRUE)) == NULL)
    {
        return;
    }
    e = *slot;
    hdRepairUpdate(ship);                       /* settle repairs made before this hit */
    shipR = ship->staticinfo->staticheader.staticCollInfo.approxcollspheresize;
    maxHealth = ship->staticinfo->maxhealth > 1.0f ? ship->staticinfo->maxhealth : 1.0f;
    vecSub(rel, *worldHit, ship->posinfo.position);
    matMultiplyVecByMat(&local, &rel, &ship->rotinfo.coordsys);     /* into the ship's own axes */
    matMultiplyVecByMat(&dirLocal, (vector *)worldDir, &ship->rotinfo.coordsys);
    dirLen = sqrtf(dirLocal.x * dirLocal.x + dirLocal.y * dirLocal.y + dirLocal.z * dirLocal.z);
    if (dirLen < 1e-6f)
    {
        return;
    }
    dirLocal.x /= dirLen; dirLocal.y /= dirLen; dirLocal.z /= dirLen;
    /* a heavy shell punches a hole like a missile does */
    if (kind == HD_GUN && damage > 0.04f * maxHealth)
    {
        kind = HD_MISSILE;
    }

    /* bigger for heavier hits, measured against the ship's toughness */
    r = shipR * (0.06f + 0.16f * (damage / maxHealth > 0.25f ? 1.0f : damage / maxHealth * 4.0f));
    if (kind == HD_MISSILE && r < shipR * 0.1f)
    {
        r = shipR * 0.1f;
    }
    maxR = shipR * 0.3f;
    for (i = 0; i < e->count; i++)
    {
        hdmark *m = &e->mark[i];
        real32 dx = m->x - local.x, dy = m->y - local.y, dz = m->z - local.z;
        real32 d2 = dx * dx + dy * dy + dz * dz;
        /* a patched mark is the first to go when the list is full, then the oldest */
        real32 keep = (m->repaired ? 0.0f : 1e6f) + m->hitTime;

        if (d2 < nearestD2)
        {
            nearestD2 = d2;
            nearest = i;
        }
        if (keep < weakest)
        {
            weakest = keep;
            weakestIndex = i;
        }
    }
    if (nearest >= 0)
    {
        hdmark *m = &e->mark[nearest];
        real32 reach = 0.7f * (m->radius > r ? m->radius : r);

        if (nearestD2 < reach * reach)
        {
            if (m->repaired)
            {
                /* the patch is torn open: fresh damage here, of this kind */
                if (!hdMarkRoll(ship, damage, kind))
                {
                    return;
                }
                i = nearest;
                goto fresh;
            }
            m->strength += 0.06f + 2.0f * damage / maxHealth;
            m->strength = m->strength > 1.0f ? 1.0f : m->strength;
            m->owed += damage;
            m->hitTime = universe.totaltimeelapsed;
            if (m->merged < 255)
            {
                m->merged++;
            }
            /* a spot hit again and again becomes torn, buckled plating */
            if (m->kind != HD_HEAVY && m->kind != HD_BEAM && (m->merged >= 4 || m->strength >= 0.9f))
            {
                m->kind = HD_HEAVY;
                m->radius *= 1.25f;
            }
            else if (m->kind == HD_HEAVY)
            {
                m->radius *= 1.01f;
            }
            m->radius = m->radius > maxR ? maxR : m->radius;
            return;
        }
    }
    if (!hdMarkRoll(ship, damage, kind))
    {
        return;
    }
    {
        static udword created = 0;

        if ((++created % 50) == 1)
        {
            SDL_Log("Hull damage: %u marks made, %d ships marked", (unsigned)created, (int)hdLive);
        }
    }
    i = e->count < hdCap(ship) ? e->count++ : weakestIndex;
fresh:
    e->mark[i].x = local.x;
    e->mark[i].y = local.y;
    e->mark[i].z = local.z;
    e->mark[i].dx = dirLocal.x;
    e->mark[i].dy = dirLocal.y;
    e->mark[i].dz = dirLocal.z;
    e->mark[i].radius = r > maxR ? maxR : r;
    e->mark[i].strength = 0.45f + 2.0f * damage / maxHealth;
    e->mark[i].strength = e->mark[i].strength > 1.0f ? 1.0f : e->mark[i].strength;
    e->mark[i].hitTime = universe.totaltimeelapsed;
    e->mark[i].spin = hdRand01() * 6.2831853f;
    e->mark[i].owed = damage;
    e->mark[i].kind = (ubyte)kind;
    e->mark[i].variant = (ubyte)(rand() % 4);
    e->mark[i].repaired = 0;
    e->mark[i].merged = 1;
    e->mark[i].surf = -1.0f;
    e->nextSmoke[i] = 0.0f;
    e->nextFx[i] = 0.0f;
    e->burnUntil[i] = 0.0f;
    e->nextBurnRoll[i] = 0.0f;
}

/*-----------------------------------------------------------------------------
    Name        : hdRepairUpdate
    Description : PC VR 0.30 - health the ship has regained since last looked
                  at pays off its marks, oldest first; a mark fully paid off
                  is patched. At full health every mark is patched.
----------------------------------------------------------------------------*/
void hdRepairUpdate(Ship *ship)
{
    hdentry **slot = hdFind(ship, FALSE);
    hdentry *e;
    real32 gain, maxHealth;

    if (slot == NULL)
    {
        return;
    }
    e = *slot;
    if (hdEnv(0))       /* test hits do no real damage: leave them be */
    {
        return;
    }
    maxHealth = ship->staticinfo->maxhealth - 0.01f;
    gain = ship->health - e->lastHealth;
    e->lastHealth = ship->health;
    if (gain <= 0.0f && ship->health < maxHealth)
    {
        return;
    }
    while (gain > 0.0f || ship->health >= maxHealth)
    {
        sdword i, oldest = -1;

        for (i = 0; i < e->count; i++)
        {
            if (!e->mark[i].repaired && (oldest < 0 || e->mark[i].hitTime < e->mark[oldest].hitTime))
            {
                oldest = i;
            }
        }
        if (oldest < 0)
        {
            break;
        }
        if (ship->health >= maxHealth || gain >= e->mark[oldest].owed)
        {
            gain -= e->mark[oldest].owed;
            e->mark[oldest].owed = 0.0f;
            e->mark[oldest].repaired = 1;
        }
        else
        {
            e->mark[oldest].owed -= gain;
            gain = 0.0f;
        }
    }
}

hdmark const *hdMarks(Ship *ship, sdword *count)
{
    hdentry **slot = hdFind(ship, FALSE);

    if (slot == NULL || (*slot)->count == 0)
    {
        *count = 0;
        return NULL;
    }
    hdRepairUpdate(ship);
    *count = (*slot)->count;
    return (*slot)->mark;
}

/* rebuild the table without the dead markers */
static void hdRehash(void)
{
    static hdentry *live[HD_TABLE_SIZE];
    sdword i, n = 0;

    for (i = 0; i < HD_TABLE_SIZE; i++)
    {
        if (hdTable[i] != NULL && hdTable[i] != HD_DEAD)
        {
            live[n++] = hdTable[i];
        }
        hdTable[i] = NULL;
    }
    hdDead = 0;
    for (i = 0; i < n; i++)
    {
        udword h = hdHash(live[i]->ship);

        while (hdTable[h] != NULL)
        {
            h = (h + 1) & (HD_TABLE_SIZE - 1);
        }
        hdTable[h] = live[i];
    }
}

/* the ship is being freed - forget it (its address may be reused) */
void hdShipGone(Ship *ship)
{
    hdentry **slot = hdFind(ship, FALSE);

    hdfxShipGone(ship);
    if (slot != NULL)
    {
        free(*slot);
        *slot = HD_DEAD;
        hdLive--;
        hdDead++;
        if (hdDead > HD_TABLE_SIZE / 4)
        {
            hdRehash();
        }
    }
}

void hdClear(void)
{
    sdword i;

    for (i = 0; i < HD_TABLE_SIZE; i++)
    {
        if (hdTable[i] != HD_DEAD)
        {
            free(hdTable[i]);
        }
        hdTable[i] = NULL;
    }
    hdLive = 0;
    hdDead = 0;
    hdfxShipGone(NULL);                 /* PC VR 0.30: drop all arcs (they point at ships) */
}

static void hdSideName(char *out, size_t size, char const *saveFileName)
{
    snprintf(out, size, "%s", filePathPrepend((char *)saveFileName, FF_UserSettingsPath));
    if (strlen(out) + 5 < size)
    {
        strcat(out, ".dmg");
    }
}

/* written after the save itself, keyed by ship number */
void hdSave(char const *saveFileName)
{
    char path[PATH_MAX];
    FILE *f;
    sdword i;
    udword n = 0;

    hdSideName(path, sizeof(path), saveFileName);
    if ((f = fopen(path, "wb")) == NULL)
    {
        return;
    }
    fwrite(HD_FILE_MAGIC, 1, 8, f);
    for (i = 0; i < HD_TABLE_SIZE; i++)
    {
        hdentry *e = hdTable[i];

        if (e != NULL && e != HD_DEAD && e->count > 0)
        {
            udword number = e->ship->shipID.shipNumber;

            fwrite(&number, sizeof(number), 1, f);
            fwrite(&e->count, sizeof(e->count), 1, f);
            fwrite(e->mark, sizeof(hdmark), (size_t)e->count, f);
            n++;
        }
    }
    fclose(f);
    SDL_Log("Hull damage: saved marks for %d ships", (int)n);
}

/* after a save has loaded: give the marks back to the ships they belong to */
void hdLoad(char const *saveFileName)
{
    char path[PATH_MAX], magic[8];
    FILE *f;
    udword number;
    sdword count, matched = 0;
    bool32 old;
    hdmark marks[HD_MARKS];

    hdClear();
    hdSideName(path, sizeof(path), saveFileName);
    if ((f = fopen(path, "rb")) == NULL)
    {
        return;
    }
    if (fread(magic, 1, 8, f) != 8 || (memcmp(magic, HD_FILE_MAGIC, 8) != 0 && memcmp(magic, HD_FILE_MAGIC2, 8) != 0))
    {
        fclose(f);
        return;
    }
    old = memcmp(magic, HD_FILE_MAGIC2, 8) == 0;
    while (fread(&number, sizeof(number), 1, f) == 1 && fread(&count, sizeof(count), 1, f) == 1)
    {
        Node *node;

        if (count < 0 || count > HD_MARKS)
        {
            break;
        }
        if (old)
        {
            hdmark2 m2[HD_MARKS];
            sdword k;

            if (fread(m2, sizeof(hdmark2), (size_t)count, f) != (size_t)count)
            {
                break;
            }
            memset(marks, 0, sizeof(marks));
            for (k = 0; k < count; k++)
            {
                marks[k].x = m2[k].x; marks[k].y = m2[k].y; marks[k].z = m2[k].z;
                marks[k].dx = m2[k].dx; marks[k].dy = m2[k].dy; marks[k].dz = m2[k].dz;
                marks[k].radius = m2[k].radius; marks[k].strength = m2[k].strength;
                marks[k].spin = (real32)k * 2.39996f;
                marks[k].kind = m2[k].strength > 0.85f ? HD_HEAVY : HD_GUN;
                marks[k].variant = (ubyte)(k % 4);
                marks[k].merged = 1;
                marks[k].surf = -1.0f;
            }
        }
        else if (fread(marks, sizeof(hdmark), (size_t)count, f) != (size_t)count)
        {
            break;
        }
        for (node = universe.ShipList.head; node != NULL; node = node->next)
        {
            Ship *ship = (Ship *)listGetStructOfNode(node);

            if (ship->shipID.shipNumber == number)
            {
                hdentry **slot = hdFind(ship, TRUE);

                if (slot != NULL)
                {
                    sdword k;

                    (*slot)->count = count;
                    (*slot)->lastHealth = ship->health;
                    memcpy((*slot)->mark, marks, sizeof(hdmark) * (size_t)count);
                    for (k = 0; k < count; k++)
                    {
                        (*slot)->mark[k].hitTime = -1000.0f;    /* no fresh glow */
                    }
                    matched++;
                }
                break;
            }
        }
    }
    fclose(f);
    SDL_Log("Hull damage: restored marks on %d ships", (int)matched);
}

/*-----------------------------------------------------------------------------
    Name        : hdTestInject
    Description : test aid - with HW_TEST_DAMAGE set, the player's ships take
                  a stream of harmless "hits" from random directions, found
                  with the same hull test real bullets use, until each carries
                  HW_TEST_DAMAGE marks. Lets the scorch marks be seen without
                  waiting for a battle.
----------------------------------------------------------------------------*/
#include "Collision.h"

void hdTestInject(struct Ship *ship)
{
    static int want = -1;
    sdword count;
    vector dir, origin, back, hit;
    real32 r, dist, len;
    sdword side;

    if (want < 0)
    {
        char const *v = getenv("HW_TEST_DAMAGE");

        want = v != NULL ? atoi(v) : 0;
        want = want > HD_MARKS ? HD_MARKS : want;
    }
    if (want <= 0 || ship == NULL || ship->playerowner != universe.curPlayerPtr)
    {
        return;
    }
    hdMarks(ship, &count);
    if (count >= want || count >= hdCap(ship))
    {
        return;
    }
    r = ship->staticinfo->staticheader.staticCollInfo.approxcollspheresize;
    dir.x = (real32)(rand() % 2001 - 1000);
    dir.y = (real32)(rand() % 2001 - 1000);
    dir.z = (real32)(rand() % 2001 - 1000);
    len = sqrtf(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
    if (len < 1.0f)
    {
        return;
    }
    vecDivideByScalar(dir, len, len);
    vecScalarMultiply(origin, dir, r * 2.0f);
    vecAddTo(origin, ship->posinfo.position);
    vecCopyAndNegate(back, dir);
    dist = collCheckRectLine((SpaceObjRotImp *)ship, &origin, &back, r * 4.0f, &side);
    if (dist > 0.0f)
    {
        vecScalarMultiply(hit, back, dist);
        vecAddTo(hit, origin);
        sdword kind = getenv("HW_TEST_KIND") != NULL ? atoi(getenv("HW_TEST_KIND")) : rand() % 3;

        hdHit(ship, &hit, &back, ship->staticinfo->maxhealth * (getenv("HW_TEST_DAMAGE_BIG") ? 0.3f : 0.01f + (rand() % 100) * 0.0008f), kind);
        if (getenv("HW_TEST_REPAIR") != NULL)
        {
            hdentry **slot = hdFind(ship, FALSE);
            sdword k;

            for (k = 0; slot != NULL && k < (*slot)->count; k++)
            {
                (*slot)->mark[k].repaired = 1;
            }
        }
    }
}

/*=============================================================================
    PC VR 0.30: effects at the marks. The worst few unrepaired marks on each
    ship in view smoke and burn (the game's own capital-ship damage effect,
    fired at the mark on a timer, as the game itself does at its damage
    points), and spit sparks (missile holes, heavy damage) or crackle with
    electrical arcs (beam gouges). All stop once a mark is patched.
=============================================================================*/
#if defined(HW_ENABLE_VR)
#include "glinc.h"
#include "ETG.h"
#include "Damage.h"
#include "render.h"
#include "vr.h"
#include "Mesh.h"
#include "LOD.h"
#include "vrworld.h"

#define HDFX_SPARKS 1500
#define HDFX_ARCS   96

typedef struct { vector p, v; real32 born, life, fall, size; } hdspark;
/* PC VR 0.31.1: an arc is a main bolt plus up to two forks, a flash where it lands */
typedef struct { Ship *ship; real32 pt[3][10][3]; sdword n[3]; sdword lines; real32 born, until, size; } hdarc;

static hdspark hdSparks[HDFX_SPARKS];
static sdword hdSparkCount = 0;
static hdarc hdArcs[HDFX_ARCS];
static sdword hdArcCount = 0;
static real32 hdfxLastTime = -1.0f;

static void hdfxShipGone(Ship *ship)
{
    sdword i, n = 0;

    if (ship == NULL)                   /* everything */
    {
        hdArcCount = 0;
        hdSparkCount = 0;
        return;
    }
    for (i = 0; i < hdArcCount; i++)
    {
        if (hdArcs[i].ship != ship)
        {
            hdArcs[n++] = hdArcs[i];
        }
    }
    hdArcCount = n;
}

/* --- where the shot's line meets the hull mesh (once per mark) --- */
static bool32 hdRayTri(real32 const o[3], real32 const d[3], real32 const a[3], real32 const b[3], real32 const c[3], real32 *t)
{
    real32 e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
    real32 p[3] = {d[1] * e2[2] - d[2] * e2[1], d[2] * e2[0] - d[0] * e2[2], d[0] * e2[1] - d[1] * e2[0]};
    real32 det = e1[0] * p[0] + e1[1] * p[1] + e1[2] * p[2], inv, s[3], u, v, q[3];

    if (fabsf(det) < 1e-9f)
    {
        return FALSE;
    }
    inv = 1.0f / det;
    s[0] = o[0] - a[0]; s[1] = o[1] - a[1]; s[2] = o[2] - a[2];
    u = (s[0] * p[0] + s[1] * p[1] + s[2] * p[2]) * inv;
    if (u < 0.0f || u > 1.0f)
    {
        return FALSE;
    }
    q[0] = s[1] * e1[2] - s[2] * e1[1]; q[1] = s[2] * e1[0] - s[0] * e1[2]; q[2] = s[0] * e1[1] - s[1] * e1[0];
    v = (d[0] * q[0] + d[1] * q[1] + d[2] * q[2]) * inv;
    if (v < 0.0f || u + v > 1.0f)
    {
        return FALSE;
    }
    *t = (e2[0] * q[0] + e2[1] * q[1] + e2[2] * q[2]) * inv;
    return TRUE;
}

static void hdRayObject(polygonobject *obj, hmatrix *parent, real32 const o[3], real32 const d[3], real32 *best)
{
    hmatrix m;
    polygonobject *child;
    sdword i;

    hmatMultiplyHMatByHMat(&m, parent, &obj->localMatrix);
    for (i = 0; i < obj->nPolygons; i++)
    {
        polyentry *poly = &obj->pPolygonList[i];
        real32 v[3][3], t;
        sdword k;
        uword idx[3] = {poly->iV0, poly->iV1, poly->iV2};

        for (k = 0; k < 3; k++)
        {
            vertexentry *ve = &obj->pVertexList[idx[k]];

            v[k][0] = m.m11 * ve->x + m.m12 * ve->y + m.m13 * ve->z + m.m14;
            v[k][1] = m.m21 * ve->x + m.m22 * ve->y + m.m23 * ve->z + m.m24;
            v[k][2] = m.m31 * ve->x + m.m32 * ve->y + m.m33 * ve->z + m.m34;
        }
        if (hdRayTri(o, d, v[0], v[1], v[2], &t) && t > 0.0f && t < *best)
        {
            *best = t;
        }
    }
    for (child = obj->pDaughter; child != NULL; child = child->pSister)
    {
        hdRayObject(child, &m, o, d, best);
    }
}

static void hdFindSurface(Ship *ship, hdmark *m)
{
    lodinfo *lod = ship->staticinfo->staticheader.LOD;
    real32 r = ship->staticinfo->staticheader.staticCollInfo.approxcollspheresize;
    real32 o[3], d[3] = {m->dx, m->dy, m->dz}, best = 1e30f;
    polygonobject *obj;
    meshdata *mesh;

    m->surf = 0.0f;
    if (lod == NULL || lod->nLevels < 1 || (lod->level[0].flags & LM_LODType) != LT_Mesh || lod->level[0].pData == NULL)
    {
        return;
    }
    mesh = (meshdata *)lod->level[0].pData;
    /* start a little before the box (the hull can poke out of it) */
    o[0] = m->x - d[0] * r * 0.25f; o[1] = m->y - d[1] * r * 0.25f; o[2] = m->z - d[2] * r * 0.25f;
    for (obj = &mesh->object[0]; obj != NULL; obj = obj->pSister)
    {
        hdRayObject(obj, &IdentityHMatrix, o, d, &best);
    }
    if (best < 1e29f && best < r * 2.5f)
    {
        m->surf = best - r * 0.25f;
    }
}

static void hdLocalToWorld(Ship *ship, real32 const l[3], vector *w)
{
    vector lv = {l[0], l[1], l[2]};

    matMultiplyMatByVec(w, &ship->rotinfo.coordsys, &lv);
    vecAddTo(*w, ship->posinfo.position);
}

static void hdBasis(real32 const d[3], real32 a1[3], real32 a2[3])
{
    real32 up[3] = {0.0f, 1.0f, 0.0f}, l;

    if (fabsf(d[1]) > 0.9f) { up[0] = 1.0f; up[1] = 0.0f; }
    a1[0] = d[1] * up[2] - d[2] * up[1]; a1[1] = d[2] * up[0] - d[0] * up[2]; a1[2] = d[0] * up[1] - d[1] * up[0];
    l = sqrtf(a1[0] * a1[0] + a1[1] * a1[1] + a1[2] * a1[2]);
    a1[0] /= l; a1[1] /= l; a1[2] /= l;
    a2[0] = d[1] * a1[2] - d[2] * a1[1]; a2[1] = d[2] * a1[0] - d[0] * a1[2]; a2[2] = d[0] * a1[1] - d[1] * a1[0];
}

static sdword hdEmitterCap(Ship *ship)
{
    switch (ship->staticinfo->shipclass)
    {
        case CLASS_Mothership:
        case CLASS_HeavyCruiser:
        case CLASS_Carrier:
        case CLASS_Destroyer:   return 6;
        case CLASS_Frigate:     return 3;
        case CLASS_Corvette:    return 2;       /* PC VR 0.32.1: fire only, near death */
        case CLASS_Fighter:     return 0;       /* PC VR 0.32.1: marks only */
        default:                return 2;
    }
}

void dmgCoordSysFromVector(matrix* m, vector* axis);    /* Damage.c */

static void hdSpawnSmoke(Ship *ship, real32 const pos[3], real32 const out[3], real32 size)
{
    etglod *table;
    etgeffectstatic *stat;
    matrix cs, local;
    vector world, axis = {out[0], out[1], out[2]};
    /* sized to the mark, not the whole ship as the game's own damage is */
    real32 floatSize = size;
    udword intDamage = Real32ToUdword(ship->health * ship->staticinfo->oneOverMaxHealth), intSize = Real32ToUdword(floatSize);

#if ETG_DISABLEABLE
    if (!(etgEffectsEnabled && etgDamageEffectsEnabled))
    {
        return;
    }
#endif
    table = etgDamageEffectTable[ship->staticinfo->shipclass][DMG_Heavy];
    if (table == NULL)
    {
        table = etgDamageEffectTable[ship->staticinfo->shipclass][DMG_Light];
    }
    if (table == NULL || ship->currentLOD >= table->nLevels)
    {
        return;
    }
    stat = table->level[ship->currentLOD];
    if (stat == NULL || etgFrequencyExceeded(stat))
    {
        return;
    }
    /* PC VR 0.32: a fleet-wide budget of about 8 smoke puffs a second (bursts
       of 12), so a big battle full of burning ships can't flood the frame
       with smoke particles. Each puff lasts seconds, so there's no visible gap. */
    {
        static real32 tokens = 12.0f, last = -1.0f;
        real32 now = universe.totaltimeelapsed;

        if (last >= 0.0f && now > last)
        {
            tokens += (now - last) * 8.0f;
            tokens = tokens > 12.0f ? 12.0f : tokens;
        }
        last = now;
        if (tokens < 1.0f)
        {
            return;
        }
        tokens -= 1.0f;
    }
    dmgCoordSysFromVector(&local, &axis);
    matMultiplyMatByMat(&cs, &ship->rotinfo.coordsys, &local);
    hdLocalToWorld(ship, pos, &world);
    etgEffectCreate(stat, ship, &world, &ship->posinfo.velocity, &cs, ship->magnitudeSquared,
                    EAF_NLips | EAF_Velocity, 2, SCALECAST(intDamage), SCALECAST(intSize));
}

static void hdSpawnSparks(Ship *ship, real32 const pos[3], real32 const out[3], real32 size, sdword count)
{
    real32 a1[3], a2[3];
    vector w, dirW, dl;
    sdword k;

    if (count > 1 && vrEffectsReduced())
    {
        count = (count + 1) / 2;            /* PC VR 0.32.1: Effects -> Reduced */
    }
    hdBasis(out, a1, a2);
    hdLocalToWorld(ship, pos, &w);
    for (k = 0; k < count; k++)
    {
        hdspark *s;
        real32 spread = 0.75f, u = (hdRand01() - 0.5f) * 2.0f * spread, v = (hdRand01() - 0.5f) * 2.0f * spread;
        real32 speed = size * (1.4f + 3.2f * hdRand01());   /* 0.30.1: slower, heavier */
        real32 l;

        dl.x = out[0] + a1[0] * u + a2[0] * v;
        dl.y = out[1] + a1[1] * u + a2[1] * v;
        dl.z = out[2] + a1[2] * u + a2[2] * v;
        l = sqrtf(dl.x * dl.x + dl.y * dl.y + dl.z * dl.z);
        vecDivideByScalar(dl, l, l);
        matMultiplyMatByVec(&dirW, &ship->rotinfo.coordsys, &dl);
        if (hdSparkCount < HDFX_SPARKS)
        {
            s = &hdSparks[hdSparkCount++];
        }
        else
        {
            s = &hdSparks[rand() % HDFX_SPARKS];
        }
        s->p = w;
        vecScalarMultiply(s->v, dirW, speed);
        vecAddTo(s->v, ship->posinfo.velocity);
        s->born = universe.totaltimeelapsed;
        s->life = 0.9f + 1.1f * hdRand01();
        s->fall = size * (2.2f + 1.6f * hdRand01());          /* they arc down as they cool */
        s->size = size;
    }
}

static void hdArcLine(real32 out_pts[10][3], sdword n, real32 const p0[3], real32 const p1[3], real32 const side[3], real32 const out[3], real32 jag)
{
    sdword k, c;

    for (k = 0; k < n; k++)
    {
        real32 t = (real32)k / (n - 1), j = (k == 0 || k == n - 1) ? 0.0f : jag;
        real32 js = (hdRand01() - 0.5f) * 2.0f * j, jo = (hdRand01() - 0.5f) * j;

        for (c = 0; c < 3; c++)
        {
            out_pts[k][c] = p0[c] + (p1[c] - p0[c]) * t + side[c] * js + out[c] * jo;
        }
    }
}

static void hdSpawnArc(Ship *ship, real32 const pos[3], real32 const out[3], real32 size, real32 spin)
{
    real32 a1[3], a2[3], p0[3], p1[3], cs = cosf(spin), sn = sinf(spin), along[3], across[3];
    hdarc *arc;
    sdword k, f;

    if (hdArcCount >= HDFX_ARCS)
    {
        return;
    }
    hdBasis(out, a1, a2);
    for (k = 0; k < 3; k++)
    {
        along[k] = a1[k] * cs + a2[k] * sn;         /* the gouge's long axis (the decal's turn) */
        across[k] = -a1[k] * sn + a2[k] * cs;
    }
    {
        real32 s0 = (hdRand01() - 0.5f) * 1.6f, s1 = s0 + (hdRand01() - 0.5f) * 1.5f;
        real32 c0 = (hdRand01() - 0.5f) * 0.3f, c1 = (hdRand01() - 0.5f) * 1.3f;

        for (k = 0; k < 3; k++)
        {
            p0[k] = pos[k] + (along[k] * s0 + across[k] * c0) * size + out[k] * size * 0.04f;
            p1[k] = pos[k] + (along[k] * s1 + across[k] * c1) * size + out[k] * size * 0.04f;
        }
    }
    arc = &hdArcs[hdArcCount++];
    arc->ship = ship;
    arc->n[0] = 10;
    hdArcLine(arc->pt[0], 10, p0, p1, across, out, size * 0.3f);
    /* one or two forks off the main bolt, like lightning */
    arc->lines = 1 + (hdRand01() < 0.7f) + (hdRand01() < 0.35f);
    for (f = 1; f < arc->lines; f++)
    {
        sdword from = 2 + rand() % 6;
        real32 q1[3], len = size * (0.3f + 0.35f * hdRand01()), dir[3], l;

        for (k = 0; k < 3; k++)
        {
            dir[k] = across[k] * (hdRand01() - 0.5f) * 2.0f + along[k] * (hdRand01() - 0.5f) + out[k] * 0.3f * hdRand01();
        }
        l = sqrtf(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]) + 1e-6f;
        for (k = 0; k < 3; k++)
        {
            q1[k] = arc->pt[0][from][k] + dir[k] / l * len;
        }
        arc->n[f] = 5;
        hdArcLine(arc->pt[f], 5, arc->pt[0][from], q1, across, out, size * 0.18f);
    }
    arc->born = universe.totaltimeelapsed;
    arc->size = size;
    arc->until = arc->born + 0.08f + 0.17f * hdRand01();
    /* a few tiny sparks where it touches down */
    hdSpawnSparks(ship, p1, out, size * 0.35f, 2 + rand() % 3);
}

void hdEffectsThink(Ship *ship)
{
    hdentry **slot;
    hdentry *e;
    sdword cap, chosen[8], nChosen = 0, i, k;
    real32 score[8], now = universe.totaltimeelapsed, angular;
    bool32 small;

    if (!vrBattleDamageShown() || ship->currentLOD > 2 || (slot = hdFind(ship, FALSE)) == NULL)
    {
        return;
    }
    e = *slot;
    hdRepairUpdate(ship);
    cap = hdEmitterCap(ship);
    /* PC VR 0.32.1: fighters and corvettes keep at most 4 marks (older saves
       may hold more) and never spark or arc; fighters never burn either, and
       corvettes only when near death (20% health or less) */
    small = ship->staticinfo->shipclass == CLASS_Fighter || ship->staticinfo->shipclass == CLASS_Corvette;
    if (e->count > hdCap(ship))
    {
        e->count = hdCap(ship);
    }
    if (cap <= 0)
    {
        return;
    }
    /* PC VR 0.32: how big the ship looks (its radius over its distance from
       the view) - tiny ones get no sparks or arcs, and smoke less often */
    {
        real32 d2 = ship->cameraDistanceSquared;
        vector head;

        /* PC VR 0.33.3: from the player's head when there is one, as the
           detail levels are - leaning in to a ship should show its sparks */
        if (vrWorldListener(&head, NULL, NULL))
        {
            vector d;

            vecSub(d, ship->posinfo.position, head);
            d2 = vecMagnitudeSquared(d);
        }
        d2 = d2 > 1.0f ? d2 : 1.0f;
        angular = ship->staticinfo->staticheader.staticCollInfo.approxcollspheresize / sqrtf(d2);
    }
    /* the worst few unrepaired marks: heavy damage, then missile holes, then beam gouges */
    for (i = 0; i < e->count; i++)
    {
        static real32 const weight[4] = {0.0f, 2.0f, 1.5f, 3.0f};
        hdmark *m = &e->mark[i];
        real32 sc = weight[m->kind & 3] * m->strength;

        if (m->repaired || sc <= 0.0f)
        {
            continue;
        }
        /* PC VR 0.31: a mark catches fire by chance, rolled every 8 s - more
           likely the deeper it is and the worse the ship's condition (never
           above 85% health, certain-ish below 25%); a fire burns 15-45 s */
        if (now >= e->nextBurnRoll[i])
        {
            static real32 const kindChance[4] = {0.0f, 0.5f, 0.35f, 0.8f};
            real32 h = ship->health * ship->staticinfo->oneOverMaxHealth, t, cond;

            t = (0.85f - h) / 0.6f;
            t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
            cond = t * t * (3.0f - 2.0f * t);
            if (small)
            {
                cond = h <= 0.20f ? 1.0f : 0.0f;
            }
            if (hdEnv(1))
            {
                cond = 1.0f;
            }
            if (now >= e->burnUntil[i] && hdRand01() < kindChance[m->kind & 3] * m->strength * cond)
            {
                e->burnUntil[i] = now + 15.0f + 30.0f * hdRand01();
            }
            e->nextBurnRoll[i] = now + 8.0f;
        }
        if (small && ship->health * ship->staticinfo->oneOverMaxHealth > 0.20f)
        {
            e->burnUntil[i] = 0.0f;
        }
        if (now >= e->burnUntil[i])
        {
            /* PC VR 0.31.1: a beam gouge that isn't burning still shorts out
               now and then - a single arc every few seconds */
            if (m->kind == HD_BEAM && !small && now >= e->nextFx[i] && angular >= 0.012f)
            {
                real32 pos[3], out[3];

                if (m->surf < 0.0f)
                {
                    hdFindSurface(ship, m);
                }
                pos[0] = m->x + m->dx * m->surf; pos[1] = m->y + m->dy * m->surf; pos[2] = m->z + m->dz * m->surf;
                out[0] = -m->dx; out[1] = -m->dy; out[2] = -m->dz;
                if (e->nextFx[i] > 0.0f)
                {
                    hdSpawnArc(ship, pos, out, m->radius * 2.0f, m->spin);
                }
                e->nextFx[i] = now + 2.5f + 4.0f * hdRand01();
            }
            continue;                   /* not burning */
        }
        if (nChosen < cap)
        {
            chosen[nChosen] = i; score[nChosen++] = sc;
        }
        else
        {
            sdword low = 0;

            for (k = 1; k < nChosen; k++)
            {
                low = score[k] < score[low] ? k : low;
            }
            if (sc > score[low])
            {
                chosen[low] = i; score[low] = sc;
            }
        }
    }
    for (k = 0; k < nChosen; k++)
    {
        hdmark *m;
        real32 pos[3], out[3];

        i = chosen[k];
        m = &e->mark[i];
        if (m->surf < 0.0f)
        {
            hdFindSurface(ship, m);
        }
        pos[0] = m->x + m->dx * m->surf; pos[1] = m->y + m->dy * m->surf; pos[2] = m->z + m->dz * m->surf;
        out[0] = -m->dx; out[1] = -m->dy; out[2] = -m->dz;
        if (now >= e->nextSmoke[i])
        {
            hdSpawnSmoke(ship, pos, out, m->radius * (m->kind == HD_HEAVY ? 4.5f : 3.4f));
            e->nextSmoke[i] = now + (m->kind == HD_HEAVY ? 0.9f : m->kind == HD_MISSILE ? 1.6f : 2.6f) * (0.8f + 0.5f * hdRand01())
                                * (angular < 0.02f ? 3.0f : 1.0f);
        }
        if (angular < 0.012f || small)
        {
            continue;                   /* too small to see sparks or arcs (small craft: never) */
        }
        if (now >= e->nextFx[i])
        {
            if (m->kind == HD_BEAM)
            {
                sdword n = 2 + rand() % 3;          /* PC VR 0.31.1: crackling bursts of 2-4 */

                while (n-- > 0)
                {
                    hdSpawnArc(ship, pos, out, m->radius * 2.4f, m->spin);
                }
                e->nextFx[i] = now + 0.03f + 0.32f * hdRand01();
            }
            else
            {
                hdSpawnSparks(ship, pos, out, m->radius * 1.0f, m->kind == HD_HEAVY ? 30 + rand() % 18 : 18 + rand() % 14);
                e->nextFx[i] = now + 1.4f + 2.6f * hdRand01();
            }
        }
        else if (m->kind != HD_BEAM && hdRand01() < 0.08f)
        {
            hdSpawnSparks(ship, pos, out, m->radius * 0.8f, 1);       /* the odd stray spark */
        }
    }
}

/* PC VR 0.32: how many pixels a game unit covers at a world point, for the
   view being drawn - sparks, arcs and flashes are sized from it, so a ship
   far away no longer lights up with a blob bigger than itself */
static real32 hdfxMv[16], hdfxPpu;

static real32 hdfxPixelsPerUnit(vector const *w)
{
    real32 z = hdfxMv[2] * w->x + hdfxMv[6] * w->y + hdfxMv[10] * w->z + hdfxMv[14];

    return z < -1.0f ? hdfxPpu / -z : hdfxPpu;
}

/* 0 below `lo` pixels across, 1 above `lo + span` */
static real32 hdfxFade(real32 px, real32 lo, real32 span)
{
    real32 f = (px - lo) / span;

    return f < 0.0f ? 0.0f : f > 1.0f ? 1.0f : f;
}

/* PC VR 0.33.3: the game clock moves in ticks (about 64 a second) while the
   headset draws more often, so sparks stepped rather than flew. Between
   ticks the clock is carried on by real time, never more than a tick
   ahead - so a paused game still holds them still. */
static real32 hdfxClock(void)
{
    static real32 lastUniv = -1.0f;
    static Uint64 realAt = 0;
    Uint64 nowReal = SDL_GetPerformanceCounter();
    real32 extra;

    if (universe.totaltimeelapsed != lastUniv)
    {
        lastUniv = universe.totaltimeelapsed;
        realAt = nowReal;
    }
    extra = (real32)((double)(nowReal - realAt) / (double)SDL_GetPerformanceFrequency());
    extra = extra < 0.0f ? 0.0f : extra > 1.0f / 64.0f ? 1.0f / 64.0f : extra;
    return lastUniv + extra;
}

void hdfxRender(void)
{
    real32 now = hdfxClock(), dt, scale = vrEyeLineScale();
    sdword i, n;
    sdword wasAdditive, wasTex, wasLit;
    GLboolean depthWrite, blendOn;

    if (scale <= 0.0f)
    {
        scale = 1.0f;
    }
    dt = hdfxLastTime < 0.0f ? 0.0f : now - hdfxLastTime;
    if (dt < 0.0f || dt > 0.5f)
    {
        dt = 0.0f;
    }
    hdfxLastTime = now;
    for (i = n = 0; i < hdSparkCount; i++)
    {
        hdspark *s = &hdSparks[i];

        if (now - s->born < s->life)
        {
            real32 drag = 1.0f - 0.7f * dt;

            /* weight: a pull down (the world's down, as the player sees it)
               and drag, so sparks loft, slow and fall away */
            s->v.z -= s->fall * dt;
            s->v.x *= drag; s->v.y *= drag; s->v.z *= drag;
            s->p.x += s->v.x * dt; s->p.y += s->v.y * dt; s->p.z += s->v.z * dt;
            hdSparks[n++] = *s;
        }
    }
    hdSparkCount = n;
    for (i = n = 0; i < hdArcCount; i++)
    {
        if (now < hdArcs[i].until)
        {
            hdArcs[n++] = hdArcs[i];
        }
    }
    hdArcCount = n;
    if (hdSparkCount == 0 && hdArcCount == 0)
    {
        return;
    }
    {
        real32 proj[16];
        GLint vp[4];

        glGetFloatv(GL_MODELVIEW_MATRIX, hdfxMv);
        glGetFloatv(GL_PROJECTION_MATRIX, proj);
        glGetIntegerv(GL_VIEWPORT, vp);
        hdfxPpu = proj[5] * (real32)vp[3] * 0.5f;
    }
    wasTex = rndTextureEnable(FALSE);
    wasLit = rndLightingEnable(FALSE);
    wasAdditive = rndAdditiveBlends(TRUE);
    blendOn = glIsEnabled(GL_BLEND);
    glGetBooleanv(GL_DEPTH_WRITEMASK, &depthWrite);
    glDepthMask(GL_FALSE);
    glEnable(GL_BLEND);
    /* two passes: a soft wide glow, then the hot core */
    for (n = 0; n < 2; n++)
    {
        glLineWidth((n == 0 ? 6.0f : 2.4f) * scale);
        glBegin(GL_LINES);
        for (i = 0; i < hdSparkCount; i++)
        {
            hdspark *s = &hdSparks[i];
            real32 life = (now - s->born) / s->life, r, g, b, a;
            vector tail;

            if (life < 0.3f)      { r = 1.0f; g = 0.98f; b = 0.85f - life; }
            else if (life < 0.65f){ r = 1.0f; g = 0.85f - (life - 0.3f) * 1.4f; b = 0.25f; }
            else                  { r = 1.0f - (life - 0.65f) * 1.8f; g = 0.3f - (life - 0.65f) * 0.6f; b = 0.08f; }
            a = (n == 0 ? 0.28f : 1.0f) * hdfxFade(s->size * hdfxPixelsPerUnit(&s->p), 10.0f, 30.0f);
            if (a <= 0.0f)
            {
                continue;
            }
            vecScalarMultiply(tail, s->v, -0.07f);
            vecAddTo(tail, s->p);
            glColor4f(r * a, g * a, b * a, 1.0f);
            glVertex3fv((GLfloat *)&s->p);
            glColor4f(r * a * 0.2f, g * a * 0.2f, b * a * 0.2f, 1.0f);
            glVertex3fv((GLfloat *)&tail);
        }
        glEnd();
        for (i = 0; i < hdArcCount; i++)
        {
            hdarc *arc = &hdArcs[i];
            sdword k, f;

            vector mid;
            real32 px, fade, core;

            /* PC VR 0.31.1: they stutter on and off while alive */
            if ((((sdword)((now - arc->born) * 60.0f)) + (sdword)i * 7) % 3 == 1)
            {
                continue;
            }
            /* PC VR 0.32: sized to the arc on screen; gone on distant ships */
            hdLocalToWorld(arc->ship, arc->pt[0][arc->n[0] / 2], &mid);
            px = arc->size * hdfxPixelsPerUnit(&mid);
            fade = hdfxFade(px, 25.0f, 50.0f);
            if (fade <= 0.0f)
            {
                continue;
            }
            core = px * 0.03f;
            core = core < 1.0f ? 1.0f : core > 3.0f * scale ? 3.0f * scale : core;
            for (f = 0; f < arc->lines; f++)
            {
                real32 w = (n == 0 ? core * 3.3f : core) * (f == 0 ? 1.0f : 0.7f);

                glLineWidth(w < 1.0f ? 1.0f : w);
                glBegin(GL_LINE_STRIP);
                if (n == 0)
                {
                    glColor4f(0.30f * fade, 0.55f * fade, 1.0f * fade, 1.0f);
                }
                else
                {
                    glColor4f(0.92f * fade, 0.97f * fade, 1.0f * fade, 1.0f);
                }
                for (k = 0; k < arc->n[f]; k++)
                {
                    vector w;

                    hdLocalToWorld(arc->ship, arc->pt[f][k], &w);
                    glVertex3fv((GLfloat *)&w);
                }
                glEnd();
            }
        }
    }
    /* a blue-white flash where each arc lands, for its first moments */
    glEnable(GL_POINT_SMOOTH);
    for (n = 0; n < 2; n++)
    {
        for (i = 0; i < hdArcCount; i++)
        {
            hdarc *arc = &hdArcs[i];
            real32 age = now - arc->born, fl = 1.0f - age / 0.07f, px, ps;
            vector w;

            if (fl <= 0.0f)
            {
                continue;
            }
            hdLocalToWorld(arc->ship, arc->pt[0][arc->n[0] - 1], &w);
            px = arc->size * hdfxPixelsPerUnit(&w);
            fl *= hdfxFade(px, 25.0f, 50.0f);
            if (fl <= 0.0f)
            {
                continue;
            }
            ps = px * (n == 0 ? 0.25f : 0.09f);
            ps = ps > (n == 0 ? 26.0f : 9.0f) * scale ? (n == 0 ? 26.0f : 9.0f) * scale : ps;
            if (ps < 1.0f)
            {
                continue;
            }
            glPointSize(ps);
            glBegin(GL_POINTS);
            if (n == 0)
            {
                glColor4f(0.25f * fl, 0.45f * fl, 0.9f * fl, 1.0f);
            }
            else
            {
                glColor4f(0.9f * fl, 0.95f * fl, 1.0f * fl, 1.0f);
            }
            glVertex3fv((GLfloat *)&w);
            glEnd();
        }
    }
    glDisable(GL_POINT_SMOOTH);
    glPointSize(1.0f);
    glLineWidth(1.0f);
    glDepthMask(depthWrite);
    if (!blendOn)
    {
        glDisable(GL_BLEND);
    }
    rndAdditiveBlends(wasAdditive);
    rndLightingEnable(wasLit);
    rndTextureEnable(wasTex);
}
#else
static void hdfxShipGone(Ship *ship) { (void)ship; }
void hdEffectsThink(Ship *ship) { (void)ship; }
void hdfxRender(void) { }
#endif
