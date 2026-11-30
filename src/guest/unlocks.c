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

/*
 * Cheats: Unlock levels (unlock_levels).
 *
 * The level select (the start script's IsLevelAvailable) opens levels two
 * ways. In versus, the first five always; the next two if a joined player
 * has RegisteredPlayerList.HaveBeatLevelDecal for it, the King's fortress
 * HaveHighStuntsOnAllLevelsDecal, the castle HaveHighAttacksOnAllLevelsDecal
 * (as the compiled script asks: the source text kept in the level file is
 * older and shows HaveBeatLevelDecal for all four). Answered yes like the
 * characters above. In the story, by the slot's count of levels completed
 * (1: five levels, 5: six, 7: the King's, 8: the castle), which
 * UpdateLevelsCompleted reads through GetStoryLevelsCompletedCount. The
 * same count decides when the story makes you recruit a character
 * (MustRecruitCharacter), so it is not raised everywhere: only for the
 * read that follows UpdateLevelsCompleted's own log line, "Updating story
 * levels completed count" (BaseScript.LogString, a no-op in the retail
 * game). The natives' numbers in the script's registration (0x001305A0
 * calls) agree: HaveAllDecals 0x11, GetStoryLevelsCompletedCount 0x32;
 * BaseScript's PrintString, PrintNumber, LogString, LogNumber 0x0A-0x0D.
 */

static bool level_count_next;   /* the next count read is the level select's */

/* BaseScript.LogString's thunk (its arguments' block at [esp+12]; its
 * first entry points at the string's slot, which holds the string object:
 * its length, then the characters from +6) */
void sub_001AD2C0_enter(void)
{
    static const char marker[] = "Updating story levels completed count";
    uint32_t args = MEM32(g_esp + 12u), slot = args ? MEM32(args) : 0, str = slot ? MEM32(slot) : 0;
    uint32_t i;

    if (!str || MEM32(str) != sizeof marker - 1)
        return;
    for (i = 0; i < sizeof marker - 1; i++)
        if (MEM8(str + 6u + i) != (uint8_t)marker[i])
            return;
    level_count_next = true;
}

/* RegisteredPlayerList.GetStoryLevelsCompletedCount (its answer an int) */
extern void sub_000930C0_gen(void);
void sub_000930C0(void)
{
    uint32_t answer = MEM32(g_esp + 4u);
    bool for_select = level_count_next;

    level_count_next = false;
    sub_000930C0_gen();
    if (for_select && mdr_settings_get()->unlock_levels && answer && MEM32(answer) < 9u)
        MEM32(answer) = 9u;            /* every story level completed */
}

/* RegisteredPlayerList.HaveBeatLevelDecal (versus) */
extern void sub_00091BD0_gen(void);
void sub_00091BD0(void)
{
    uint32_t answer = MEM32(g_esp + 4u);
    sub_00091BD0_gen();
    if (mdr_settings_get()->unlock_levels && answer)
        MEM8(answer) = 1;
}

/* RegisteredPlayerList.HaveHighStuntsOnAllLevelsDecal (versus: the King's fortress) */
extern void sub_00092460_gen(void);
void sub_00092460(void)
{
    uint32_t answer = MEM32(g_esp + 4u);
    sub_00092460_gen();
    if (mdr_settings_get()->unlock_levels && answer)
        MEM8(answer) = 1;
}

/* RegisteredPlayerList.HaveHighAttacksOnAllLevelsDecal (versus: the castle) */
extern void sub_00092330_gen(void);
void sub_00092330(void)
{
    uint32_t answer = MEM32(g_esp + 4u);
    sub_00092330_gen();
    if (mdr_settings_get()->unlock_levels && answer)
        MEM8(answer) = 1;
}
