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

    Repairs and docking clear the game's own fire and smoke as before (they
    follow the ship's health); the scorch marks stay.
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
#include <SDL2/SDL.h>

#define HD_TABLE_SIZE   4096            /* power of two, >> ships alive */
#define HD_TOMBSTONE    ((Ship *)(intptr_t)-1)
#define HD_FILE_MAGIC   "HWDMG002"

typedef struct
{
    Ship *ship;
    sdword count;
    hdmark mark[HD_MARKS];
} hdentry;

static hdentry *hdTable[HD_TABLE_SIZE];
static sdword hdLive = 0;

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
        if (e->ship == HD_TOMBSTONE)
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
    if (*firstFree != NULL)
    {
        free(*firstFree);                       /* a tombstone */
    }
    *firstFree = calloc(1, sizeof(hdentry));
    if (*firstFree == NULL)
    {
        return NULL;
    }
    (*firstFree)->ship = ship;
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
void hdHit(Ship *ship, vector const *worldHit, vector const *worldDir, real32 damage)
{
    hdentry **slot, *e;
    vector rel, local, dirLocal;
    real32 dirLen;
    real32 shipR, r, maxR, maxHealth, weakest = 2.0f;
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

    /* bigger for heavier hits, measured against the ship's toughness */
    r = shipR * (0.06f + 0.16f * (damage / maxHealth > 0.25f ? 1.0f : damage / maxHealth * 4.0f));
    maxR = shipR * 0.24f;
    for (i = 0; i < e->count; i++)
    {
        hdmark *m = &e->mark[i];
        real32 dx = m->x - local.x, dy = m->y - local.y, dz = m->z - local.z;
        real32 d2 = dx * dx + dy * dy + dz * dz;

        if (d2 < nearestD2)
        {
            nearestD2 = d2;
            nearest = i;
        }
        if (m->strength < weakest)
        {
            weakest = m->strength;
            weakestIndex = i;
        }
    }
    if (nearest >= 0)
    {
        hdmark *m = &e->mark[nearest];
        real32 reach = 0.7f * (m->radius > r ? m->radius : r);

        if (nearestD2 < reach * reach)
        {
            m->strength += 0.06f + 2.0f * damage / maxHealth;
            m->strength = m->strength > 1.0f ? 1.0f : m->strength;
            m->radius *= 1.02f;
            m->radius = m->radius > maxR ? maxR : m->radius;
            m->hitTime = universe.totaltimeelapsed;
            return;
        }
    }
    {
        static udword created = 0;

        if ((++created % 50) == 1)
        {
            SDL_Log("Hull damage: %u marks made, %d ships marked", (unsigned)created, (int)hdLive);
        }
    }
    i = e->count < HD_MARKS ? e->count++ : weakestIndex;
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
}

hdmark const *hdMarks(Ship *ship, sdword *count)
{
    hdentry **slot = hdFind(ship, FALSE);

    if (slot == NULL || (*slot)->count == 0)
    {
        *count = 0;
        return NULL;
    }
    *count = (*slot)->count;
    return (*slot)->mark;
}

/* the ship is being freed - forget it (its address may be reused) */
void hdShipGone(Ship *ship)
{
    hdentry **slot = hdFind(ship, FALSE);

    if (slot != NULL)
    {
        (*slot)->ship = HD_TOMBSTONE;
        (*slot)->count = 0;
        hdLive--;
    }
}

void hdClear(void)
{
    sdword i;

    for (i = 0; i < HD_TABLE_SIZE; i++)
    {
        free(hdTable[i]);
        hdTable[i] = NULL;
    }
    hdLive = 0;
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

        if (e != NULL && e->ship != HD_TOMBSTONE && e->count > 0)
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
    hdmark marks[HD_MARKS];

    hdClear();
    hdSideName(path, sizeof(path), saveFileName);
    if ((f = fopen(path, "rb")) == NULL)
    {
        return;
    }
    if (fread(magic, 1, 8, f) != 8 || memcmp(magic, HD_FILE_MAGIC, 8) != 0)
    {
        fclose(f);
        return;
    }
    while (fread(&number, sizeof(number), 1, f) == 1 && fread(&count, sizeof(count), 1, f) == 1)
    {
        Node *node;

        if (count < 0 || count > HD_MARKS || fread(marks, sizeof(hdmark), (size_t)count, f) != (size_t)count)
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
    if (count >= want)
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
        hdHit(ship, &hit, &back, ship->staticinfo->maxhealth * (getenv("HW_TEST_DAMAGE_BIG") ? 0.3f : 0.01f + (rand() % 100) * 0.0008f));
    }
}
