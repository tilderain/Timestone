#pragma once
#include <cstddef>
#include <cstdint>

// Character data check: a player whose character files are not the other
// player's (a mod that edits a character's stats or moves) plays a different
// game from the same inputs, and the match desyncs at its first check
// (2026-12-19: a faster walk in one player's 0030_param.arc, four games).
//
// What decides how a character plays is a set of files (the action scripts,
// attack data, hit spheres, commands, status, shots and the animations they
// are played on). The game ships them in nativePCx64/chr/archive/
// NNNN_param.arc and NNNN_cmn.arc, but it finds a file by its name in
// whatever archive it loaded, and a moveset mod can be a costume archive
// holding all of them. So they are looked for by type in the three archives a
// character loads: param, cmn and its colour's NNNN_CC.arc. Models, textures,
// effects and sounds are not looked at. At every boot of a netplay game each
// player sends one value a character for the six on the roster. Which side
// has the mod can only be said for a stock character (chardata_stock.h); for
// any other, or where neither side's is stock, the warning says only that
// the two differ.
// Not covered: gameplay files a mod puts in an archive of another name.

// Game thread, once the roster of a netplay game is known. p1 and p2 are the
// three character ids of each team, the colours their archive numbers.
void CharData_OnBoot(const int32_t p1[3], const int32_t p2[3], const int32_t p1Colors[3],
                     const int32_t p2Colors[3]);
// Game thread: an extension packet. True if it was this module's.
bool CharData_HandleExtension(const void* data, size_t size);
// Game thread, once a frame: sends what has not left yet.
void CharData_Update();
// Whether the two players' files differ for the game being played.
bool CharData_Differs();
// The warning, while it is due. Any thread that draws ImGui.
void CharData_Draw();
