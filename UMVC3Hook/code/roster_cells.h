#pragma once

// Two more cells in the character select screen's book: the ones next to
// Jill, where the page shows the CAPCOM logo. See "The book's spare cells" in
// doc/native_character_select.md.
//
// The book's models are changed as they load, in every mode, in ways that
// show nothing until a caller asks for the tiles:
//  - the two cursor-frame models' pieces for the two cells, which the game
//    keeps on top of RANDOM ONE, are laid on the vertices of a plate those
//    models have over the two cells;
//  - player 2's "picked" tag model's pieces for them, which span the row, draw
//    their texture on their own cell: these two carry the tiles;
//  - player 1's tag pieces and the cursor glow's are folded away (the first
//    would be under the tiles, the second has no animation to be lit with).

namespace rostercells {

// Installs the hooks (the model loader's two, the background's cell lighting). False if any failed: the
// models are then left as they are and ShowTiles does nothing.
bool Install();

// Game thread, once a tick while the roster of a session with the two cells
// is up: shows the NONE and Galactus tiles on the book. `background` is the
// screen's uMenuChrSelBgMain. The tiles' art is built from the game's own
// files the first time.
void ShowTiles(void* background);

// Game thread. Puts Galactus's picture for the player card (made from the
// game's own files the first time) into `host`, a loaded texture resource
// nothing else draws, which is then kept for the life of the process: his
// silhouette, as every character has one for the card while they are being
// chosen, or with `color` the same cut-out in his own colors, for once he is
// picked. Each needs a host of its own. True once it is there: the card can
// be given `host` as his body texture.
bool HostGalactusCard(void* host, bool color);

} // namespace rostercells
