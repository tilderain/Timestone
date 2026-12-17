#pragma once

// The game's own "HERE COMES A NEW CHALLENGER" over a running battle: the
// banner layout, the battle paused under it and the sounds, as the fight
// request of the native online modes shows it. Game thread only.
// See doc/native_lobby_ui.md, "Training from the room".

namespace lobby {

// Starts it. False if the banner's layout cannot be had here (its archive is
// the battle's), in which case nothing was changed.
bool Challenger_Begin();
// Once per game tick while it is up. False once it has played out.
bool Challenger_Tick();
// Takes the banner down and lifts the pause. Safe when nothing is up.
void Challenger_End();
// The units died with an area change: only the pointer is dropped.
void Challenger_Forget();

} // namespace lobby
