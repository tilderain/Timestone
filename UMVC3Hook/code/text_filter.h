#pragma once

// Steam's text filter (ISteamUtils::FilterText) over the text other players
// wrote: names, lobby names, chat. It is applied where such text is drawn,
// never to what is stored, sent or written to a file.

#include <cstddef>
#include <cstdint>

// The values are what Timestone.ini holds ([Lobby] TextFilter). There is no
// plain "on": Steam's filter does what the player's Steam preferences say and
// cannot be made to do more.
enum class TextFilterMode : int {
    Off = 0,  // nothing is filtered
    Auto = 2, // as the player's Steam preferences say (the default)
};

enum class TextFilterKind : int {
    Name, // a player's name, or the name they gave a lobby
    Chat, // something a player said
};

TextFilterMode TextFilter_GetMode();
// False when the setting could not be saved; it is in force either way.
bool TextFilter_SetMode(TextFilterMode mode);
// Goes up whenever the same text may now come out differently (the mode was
// changed), for whoever keeps filtered text.
uint32_t TextFilter_Generation();

// What Auto amounts to for this player right now: Steam has no call that says
// what its filter is set to, so a strong word is put through it as a
// stranger's chat to see whether it comes back changed. 1 it does (Steam is
// filtering), 0 it does not, -1 not known (Steam's filter is not available).
int TextFilter_SteamFilters();

// `text` as it is to be shown. `author` is the Steam id of whoever wrote it,
// 0 when that is not known. Returns `text` itself when nothing in it is
// filtered, otherwise `buffer` holding the filtered text (cut to fit).
const char* TextFilter_Show(TextFilterKind kind, uint64_t author, const char* text,
                            char* buffer, size_t capacity);

// TextFilter_Show for the length of an expression or a scope:
//   ImGui::TextUnformatted(ShownText(TextFilterKind::Name, id, name));
class ShownText {
public:
    ShownText(TextFilterKind kind, uint64_t author, const char* text)
        : text_(TextFilter_Show(kind, author, text, buffer_, sizeof(buffer_))) {}
    ShownText(const ShownText&) = delete;
    ShownText& operator=(const ShownText&) = delete;
    operator const char*() const { return text_; }
    const char* c_str() const { return text_; }

private:
    char buffer_[512];
    const char* text_;
};
