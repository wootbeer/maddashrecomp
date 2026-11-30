/*
 * Cheats: Unlock characters (the menu's Cheats page, unlock_characters in
 * maddashrecomp.ini).
 *
 * The versus character select (the start script's SyncActiveCharacters)
 * unlocks six characters by asking the registered player list, for each
 * joined player, whether that player's save holds a decal:
 *
 *   Roscoe        HaveTokenChallengeAllLevelsDecal
 *   Tremmel King  Have100PercentTokensAllLevelsDecal
 *   Synder        HaveRecordTimeOnAllLevelsDecal
 *   Gex           HaveAllDecals
 *   Tek-9         HaveBeatAllLevelsDecal
 *   Hex           HaveWonAllMainCharactersDecal
 *
 * Those are natives of the script class RegisteredPlayerList; its natives
 * lie in the order the script declares them (ResavePlayerToDisk at
 * 0x000918F0, then the 22 decal checks, one taking a level name for each
 * "...OnLevel..." one, then the records). Each is thiscall (the list),
 * its answer through a bool pointer, the player index after it (`ret 8`),
 * and reads a bit of the player's saved decal flags. With the option on,
 * the answer is yes: the six characters can be chosen, and the save is
 * not changed (the game reads the flags, it never writes them here).
 */

#include "recomp_types.h"
#include "config.h"

/* The answer (the bool the native writes) as yes, the option on. */
static void unlocked(uint32_t answer)
{
    if (mdr_settings_get()->unlock_characters && answer)
        MEM8(answer) = 1;
}

/* RegisteredPlayerList.HaveAllDecals (Gex) */
extern void sub_00091930_gen(void);
void sub_00091930(void)
{
    uint32_t answer = MEM32(g_esp + 4u);
    sub_00091930_gen();
    unlocked(answer);
}

/* RegisteredPlayerList.HaveWonAllMainCharactersDecal (Hex) */
extern void sub_00091970_gen(void);
void sub_00091970(void)
{
    uint32_t answer = MEM32(g_esp + 4u);
    sub_00091970_gen();
    unlocked(answer);
}

/* RegisteredPlayerList.HaveBeatAllLevelsDecal (Tek-9) */
extern void sub_00091B90_gen(void);
void sub_00091B90(void)
{
    uint32_t answer = MEM32(g_esp + 4u);
    sub_00091B90_gen();
    unlocked(answer);
}

/* RegisteredPlayerList.HaveRecordTimeOnAllLevelsDecal (Synder) */
extern void sub_00091CC0_gen(void);
void sub_00091CC0(void)
{
    uint32_t answer = MEM32(g_esp + 4u);
    sub_00091CC0_gen();
    unlocked(answer);
}

/* RegisteredPlayerList.Have100PercentTokensAllLevelsDecal (Tremmel King) */
extern void sub_00091DF0_gen(void);
void sub_00091DF0(void)
{
    uint32_t answer = MEM32(g_esp + 4u);
    sub_00091DF0_gen();
    unlocked(answer);
}

/* RegisteredPlayerList.HaveTokenChallengeAllLevelsDecal (Roscoe) */
extern void sub_00092200_gen(void);
void sub_00092200(void)
{
    uint32_t answer = MEM32(g_esp + 4u);
    sub_00092200_gen();
    unlocked(answer);
}
