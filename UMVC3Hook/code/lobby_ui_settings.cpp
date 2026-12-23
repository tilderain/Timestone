// The lobby's SETTINGS screen (top menu) and its resolution list.
#include "lobby_ui.h"
#include "lobby_ui_internal.h"

#include <cstdio>

namespace lobby {

namespace {

// Settings-screen rows, all the plugin's own settings (SettingsSource).
enum SettingsRow {
    SETTINGS_RESOLUTION, SETTINGS_FULLSCREEN, SETTINGS_VSYNC, SETTINGS_ROUTING, SETTINGS_DELAY,
    SETTINGS_NET_STATS,
    SETTINGS_SPECTATOR, SETTINGS_SCORE, SETTINGS_TEXT_FILTER, SETTINGS_DISCORD,
    SETTINGS_PAIN_VOICE, SETTINGS_AUTO_UPLOAD, SETTINGS_HOTKEYS,
    SETTINGS_ROWS
};
constexpr Setting kSettingsRowSource[SETTINGS_ROWS] = {
    Setting::Count, Setting::Fullscreen, Setting::Vsync, Setting::RelayOnly, Setting::Count,
    Setting::Count, Setting::Count, Setting::ScoreDisplay, Setting::TextFilter, Setting::DiscordPresence,
    Setting::PainVoiceFix, Setting::AutoUploadLogs, Setting::Count};
// The rows that are a Level, and what each calls its values (0, 1, 2).
constexpr Level kSettingsRowLevel[SETTINGS_ROWS] = {
    Level::Count, Level::Count, Level::Count, Level::Count, Level::Count, Level::NetStats,
    Level::SpectatorOverlay, Level::Count, Level::Count, Level::Count, Level::Count, Level::Count, Level::Count};
// Rows on screen at once: the rest are scrolled to, and a bar on the panel's
// right edge shows where the window is in the list.
constexpr int kSettingsVisible = SETTINGS_ROWS < 8 ? SETTINGS_ROWS : 8;
constexpr float kSettingsRowH = 46.0f;
constexpr const char* kLevelNames[static_cast<int>(Level::Count)][3] = {
    {"OFF", "COMPACT", "FULL"}, {"NONE", "COMPACT", "FULL"}};
constexpr int kResolutionRows = 9; // modes visible at once in the resolution list

// The KEYBOARD SHORTCUTS list, by Hotkey.
struct HotkeyRow {
    const char* label;
    const char* help;
};
constexpr HotkeyRow kHotkeyRows[kHotkeyCount] = {
    {"PERFORMANCE TEST", "Shows how well both players' PCs are keeping up."},
    {"NETWORK STATS", "Changes the match stats. Offline, opens the pause menu."},
    {"SCORE DISPLAY", "Shows or hides the set score in a lobby match."},
    {"RESTART MATCH", "Restarts the match. In a lobby, only if its host allows hotkeys."},
    {"CHARACTER SELECT", "Goes back to pick characters. In a lobby, only if its host allows hotkeys."},
    {"RANDOM TEAMS", "Restarts with random teams. Does nothing in a lobby match."},
    {"DELAY DOWN", "Lowers your input delay. In a lobby, only if its host allows hotkeys."},
    {"DELAY UP", "Raises your input delay. In a lobby, only if its host allows hotkeys."},
    {"UNPAUSE", "Continues the match after a desync warning."},
};

// What NETWORK STATS shows in a match, with made-up numbers: the readout
// framestepper.cpp draws (FrameStepper_Draw) in the match's top-left corner,
// as the host sees it, in the same corner of this screen. Keep the lines in
// step with that function. Off draws nothing.
void DrawNetStatsPreview(const Painter& p, int mode)
{
    constexpr float kBoxLeft = 12.0f, top = 12.0f; // as the readout's window
    constexpr float kScale = 0.4f, kLine = 14.0f, kPad = 6.0f;
    constexpr Color kHost = Color{1.0f, 0.9f, 0.1f, 1.0f};
    const char* const full[] = {"--HOST--", "Ping: 48ms", "FPS: 60.0", "Loss: 0.0% / 0.0%",
                                "Jitter: 2ms", "Delay: 2  Rollback: 1"};
    const char* const compact[] = {"Ping 48", "FPS 60", "2D 1R"};
    const char* const* lines = mode == 2 ? full : compact;
    const int count = mode == 2 ? 6 : mode == 1 ? 3 : 0;
    if (count == 0) return;
    float width = 0.0f;
    for (int i = 0; i < count; ++i) {
        const float w = TextWidth(lines[i]) * kScale;
        if (w > width) width = w;
    }
    const float left = kBoxLeft + kPad;
    const float centerX = left + width * 0.5f;
    p.Fill(left - kPad, top, width + 2.0f * kPad, count * kLine + 2.0f * kPad,
           Color{0.0f, 0.0f, 0.0f, 0.55f});
    for (int i = 0; i < count; ++i) {
        const float y = top + kPad + (i + 0.5f) * kLine;
        // The role heads the full readout, centred over the rest.
        if (mode == 2 && i == 0) p.Text(lines[i], centerX, y, kScale, A_MC, kHost);
        else p.Text(lines[i], left, y, kScale, A_ML, kHost);
    }
}

// What SPECTATOR OVERLAY leaves over a match being watched, with made-up
// players. Full is what the battle HUD has at the top centre
// (the set score, SPECTATING under it) and the two name
// plates under the life bars; compact is the name plates alone; none draws
// nothing.
// The name plates are the game's own text units, Font_UserName_1P and _2P of
// ui\game\ga_sprite\ga_pos05 (uBtScore's layout), and are drawn as that
// layout has them: the body font at mScale (0.85, 0.9), player 1 at
// (218, 146) anchored left and player 2 at (1060, 146) anchored right, each
// with a shadow 2 px down-right at alpha 0.749. A text unit's size on screen
// goes with mScale squared and a single line hangs from its anchor (see
// NativeCanvas::Text in lobby_native.cpp), so that is 0.7225 by 0.81 of the
// 32 px cell with its top at y 146. The game shades each from mColor at
// the top to mColor1 (1P 1, 0.494, 0; 2P 0.8, 0, 1); the canvas has one
// colour per text, so this is mColor alone.
void DrawNamePlate(const Painter& p, const char* name, float x, Anchor anchor, Color color,
                   Color shadow)
{
    constexpr float kScale = 0.85f * 0.85f, kStretch = (0.9f * 0.9f) / kScale;
    constexpr float kY = 146.0f + 16.0f * 0.9f * 0.9f; // the line's middle
    p.Text(name, x + 2.0f, kY + 2.0f, kScale, anchor, shadow, FONT_BODY, kStretch);
    p.Text(name, x, kY, kScale, anchor, color, FONT_BODY, kStretch);
}

void DrawSpectatorPreview(const Painter& p, int level)
{
    if (level <= 0) return;
    if (level == 2) {
        p.Text("2 - 1", kScreenW * 0.5f, 20.0f, 0.68f, A_MC);
        p.Text("SPECTATING", kScreenW * 0.5f, 38.0f, 0.5f, A_MC, Color{0.47f, 0.86f, 1.0f, 1.0f});
    }
    DrawNamePlate(p, "Gamer", 218.0f, A_ML, Color{1.0f, 1.0f, 0.2f, 1.0f},
                  Color{0.2f, 0.094f, 0.0f, 0.749f});
    DrawNamePlate(p, "Animelover", 1060.0f, A_MR, Color{0.937f, 0.392f, 1.0f, 1.0f},
                  Color{0.094f, 0.0f, 0.2f, 0.749f});
}

// What SCORE DISPLAY shows over a match being played, with a made-up set: the
// two lines DrawTopText (rollback_hooks.cpp) puts along the top, the score in
// the centre and the set's format ending at x 1050. Keep them in step with
// that function. Off draws nothing.
void DrawScorePreview(const Painter& p, bool shown)
{
    if (!shown) return;
    p.Text("2 - 1", kScreenW * 0.5f, 20.0f, 0.68f, A_MC);
    p.Text("FT3", 1050.0f, 20.0f, 0.68f, A_MR);
}

} // namespace

// A setting that cannot work here (DISCORD RICH PRESENCE under Wine) is still
// listed, grayed out, and cannot be changed.
bool LobbyUi::SettingAvailable(Setting setting) const
{
    return setting == Setting::Count || !settings_.available || settings_.available(setting);
}

int LobbyUi::SettingLevel(Level setting) const
{
    const int level = settings_.level ? settings_.level(setting) : 1;
    return level >= 0 && level <= 2 ? level : 1;
}

// RESOLUTION has too many values to step through, and KEYBOARD SHORTCUTS is many
// settings: confirm lists them.
const char* LobbyUi::SettingsRowOpens() const
{
    return settingsCursor_ == SETTINGS_RESOLUTION ? "Resolutions"
         : settingsCursor_ == SETTINGS_HOTKEYS ? "Open" : nullptr;
}

// Not under a message or question: that takes the input, keyboard and all.
bool LobbyUi::WantsKey() const
{
    return hotkeysOpen_ && hotkeyPicking_ && !notice_[0] && !busy_[0] && !updateActive_ &&
           confirm_ == Confirm::None;
}

bool LobbyUi::SettingOn(Setting setting) const
{
    return settings_.get && settings_.get(setting);
}

// The display's modes. Nothing changes while the list is moved through: the
// one confirmed is applied, and the list closes.
void LobbyUi::UpdateResolutionList(const Input& input)
{
    const int count = settings_.resolutionCount ? settings_.resolutionCount() : 0;
    if (input.cancel || input.menu || count <= 0) {
        resolutionOpen_ = false;
        Play(SFX_CANCEL);
        return;
    }
    if (resolutionCursor_ >= count) resolutionCursor_ = count - 1;
    MoveCursor(resolutionCursor_, count, input);
    if (!input.confirm) return;
    resolutionOpen_ = false;
    if (!settings_.setResolution(resolutionCursor_)) {
        Play(SFX_CANCEL);
        ShowNotice("The resolution could not be changed.");
        return;
    }
    Play(SFX_CONFIRM);
}

// Confirm on a hotkey waits for its new key. A key another hotkey has is
// taken from it, and that one gets the old key: none is ever without.
void LobbyUi::UpdateHotkeys(const Input& input)
{
    if (hotkeyPicking_) {
        constexpr int kEscape = 0x1B;
        if (input.key == kEscape || (!input.key && (input.cancel || input.menu))) {
            hotkeyPicking_ = false;
            hotkeyNote_[0] = '\0';
            Play(SFX_CANCEL);
            return;
        }
        if (!input.key) return;
        Hotkey swapped = Hotkey::Count;
        const Hotkey hotkey = static_cast<Hotkey>(hotkeyCursor_);
        const HotkeyChange change = settings_.setHotkey(hotkey, input.key, &swapped);
        if (change == HotkeyChange::Reserved) {
            snprintf(hotkeyNote_, sizeof(hotkeyNote_),
                     "That key can't be used. Press another one, or Esc to cancel.");
            Play(SFX_CANCEL);
            return;
        }
        hotkeyPicking_ = false;
        hotkeyNote_[0] = '\0';
        if (change == HotkeyChange::NotSaved)
            snprintf(hotkeyNote_, sizeof(hotkeyNote_),
                     "Changed, but it could not be saved: it lasts until you close the game.");
        else if (change == HotkeyChange::Swapped)
            snprintf(hotkeyNote_, sizeof(hotkeyNote_), "%s had that key. It is now on %s.",
                     kHotkeyRows[static_cast<int>(swapped)].label,
                     settings_.hotkeyName(swapped).text);
        Play(SFX_CONFIRM);
        return;
    }
    if (MoveCursor(hotkeyCursor_, kHotkeyCount + 1, input)) hotkeyNote_[0] = '\0';
    if (input.cancel || input.menu) {
        hotkeysOpen_ = false;
        Play(SFX_CANCEL);
        return;
    }
    if (!input.confirm) return;
    hotkeyNote_[0] = '\0';
    if (hotkeyCursor_ < kHotkeyCount) {
        hotkeyPicking_ = true;
    } else {
        snprintf(hotkeyNote_, sizeof(hotkeyNote_), "%s", settings_.resetHotkeys()
                     ? "Every shortcut is back on its default key."
                     : "Reset, but it could not be saved: it lasts until you close the game.");
    }
    Play(SFX_CONFIRM);
}

// RESOLUTION and KEYBOARD SHORTCUTS open a list. DEFAULT DELAY and the levels step through their
// values. Every other row is one of two: left, right and confirm all flip
// it, and it takes effect at once.
void LobbyUi::UpdateSettings(const Input& input)
{
    // The scroll bar's thumb glides to where the window went.
    settingsScrollShown_ += (settingsScroll_ - settingsScrollShown_) * 0.35f;
    if (resolutionOpen_) {
        UpdateResolutionList(input);
        return;
    }
    if (hotkeysOpen_) {
        UpdateHotkeys(input);
        return;
    }
    MoveCursor(settingsCursor_, SETTINGS_ROWS, input);
    // The window follows the cursor, keeping the row after it (or before it)
    // in view so the list is seen to go on.
    if (settingsCursor_ - 1 < settingsScroll_) settingsScroll_ = settingsCursor_ - 1;
    if (settingsCursor_ + 2 > settingsScroll_ + kSettingsVisible)
        settingsScroll_ = settingsCursor_ + 2 - kSettingsVisible;
    if (settingsScroll_ > SETTINGS_ROWS - kSettingsVisible)
        settingsScroll_ = SETTINGS_ROWS - kSettingsVisible;
    if (settingsScroll_ < 0) settingsScroll_ = 0;
    if (input.cancel) {
        Play(SFX_CANCEL);
        GoTo(Screen::Top);
        return;
    }
    if (settingsCursor_ == SETTINGS_RESOLUTION) {
        if (!input.confirm) return;
        const int count = settings_.resolutionCount ? settings_.resolutionCount() : 0;
        if (count <= 0) {
            Play(SFX_CANCEL);
            return;
        }
        // Open on the mode in use, if the list has it.
        int width = 0, height = 0;
        resolutionCursor_ = 0;
        if (settings_.resolution(-1, &width, &height)) {
            for (int i = 0; i < count; ++i) {
                int w = 0, h = 0;
                if (settings_.resolution(i, &w, &h) && w == width && h == height)
                    resolutionCursor_ = i;
            }
        }
        resolutionOpen_ = true;
        Play(SFX_CONFIRM);
        return;
    }
    if (settingsCursor_ == SETTINGS_HOTKEYS) {
        if (!input.confirm) return;
        if (!settings_.hotkeyName || !settings_.setHotkey || !settings_.resetHotkeys) {
            Play(SFX_CANCEL);
            return;
        }
        hotkeyCursor_ = 0;
        hotkeyNote_[0] = '\0';
        hotkeysOpen_ = true;
        Play(SFX_CONFIRM);
        return;
    }
    if (!input.left && !input.right && !input.confirm) return;
    if (settingsCursor_ == SETTINGS_DELAY) {
        // AUTO, then 0 up to the highest delay; it goes round at either end.
        const int count = kMaxDelayPick + 1;
        const int pick = prefs_.delayPick >= kDelayPickAuto && prefs_.delayPick < count
            ? prefs_.delayPick : kDelayPickAuto;
        prefs_.delayPick = (pick + (input.left ? count - 1 : 1)) % count;
        prefsDirty_ = true;
        Play(SFX_MOVE);
        return;
    }
    if (const Level level = kSettingsRowLevel[settingsCursor_]; level != Level::Count) {
        // Shown as FULL, COMPACT, OFF: right goes down the list, as F3 does.
        const int next = (SettingLevel(level) + (input.left ? 1 : 2)) % 3;
        if (!settings_.setLevel || !settings_.setLevel(level, next)) {
            Play(SFX_CANCEL);
            ShowNotice("This setting could not be changed.");
            return;
        }
        Play(SFX_MOVE);
        return;
    }
    const Setting setting = kSettingsRowSource[settingsCursor_];
    if (!SettingAvailable(setting)) {
        Play(SFX_CANCEL);
        return;
    }
    const bool on = !SettingOn(setting);
    if (!settings_.set || !settings_.set(setting, on)) {
        Play(SFX_CANCEL);
        ShowNotice("This setting could not be changed.");
        return;
    }
    Play(SFX_MOVE);
}

const char* LobbyUi::DrawSettings(Canvas& canvas) const
{
    if (hotkeysOpen_) return DrawHotkeys(canvas);
    const float t = EaseOut(screenFrame_ / static_cast<float>(kTransitionFrames));
    const Painter p(canvas, t, (1.0f - t) * 36.0f);

    // On NETWORK STATS, SPECTATOR OVERLAY and SCORE DISPLAY what the value
    // shows in a match is previewed where a match has it. The top of the
    // screen is the match's there, so the title is not drawn on those rows,
    // whatever the value: off and none preview as nothing at all.
    const Level previewed = kSettingsRowLevel[settingsCursor_];
    if (settingsCursor_ == SETTINGS_SCORE) DrawScorePreview(p, SettingOn(Setting::ScoreDisplay));
    else if (previewed == Level::Count)
        p.Text("SETTINGS", 76.0f, 70.0f, 0.62f, A_ML, kText, FONT_HEADING);
    else if (previewed == Level::NetStats) DrawNetStatsPreview(p, SettingLevel(previewed));
    else DrawSpectatorPreview(p, SettingLevel(previewed));

    const float panelX = 170.0f, panelY = 180.0f, panelW = 940.0f;
    // 24 px of panel above the first row and below the last.
    constexpr float kPanelPad = 24.0f;
    const float panelH = 2.0f * kPanelPad + kSettingsVisible * kSettingsRowH;
    p.Box(TEX_PANEL_DARK, panelX, panelY, panelW, panelH);

    // The scroll bar, in the margin right of the rows: a faint track the
    // height of the rows and a thumb covering the part of the list on screen,
    // its corners cut by a pixel.
    if (kSettingsVisible < SETTINGS_ROWS) {
        constexpr float kBarW = 6.0f;
        const float barX = panelX + panelW - 13.0f - kBarW * 0.5f;
        const float trackY = panelY + kPanelPad + 4.0f;
        const float trackH = kSettingsVisible * kSettingsRowH - 8.0f;
        const float thumbH = trackH * kSettingsVisible / SETTINGS_ROWS;
        const float thumbY = trackY + trackH * settingsScrollShown_ / SETTINGS_ROWS;
        p.Fill(barX + 2.0f, trackY, kBarW - 4.0f, trackH, Color{1.0f, 1.0f, 1.0f, 0.16f});
        p.Fill(barX, thumbY + 1.0f, kBarW, thumbH - 2.0f, kDim);
        p.Fill(barX + 1.0f, thumbY, kBarW - 2.0f, thumbH, kDim);
    }

    const char* const labels[SETTINGS_ROWS] = {"RESOLUTION", "FULLSCREEN", "VSYNC",
                                               "STEAM ROUTING", "DEFAULT DELAY",
                                               "NETWORK STATS",
                                               "SPECTATOR OVERLAY", "SCORE DISPLAY",
                                               "CHAT FILTER", "DISCORD RICH PRESENCE",
                                               "PAIN VOICE FIX", "AUTO UPLOAD LOGS",
                                               "KEYBOARD SHORTCUTS"};
    char resolution[32] = "-", delay[8] = "AUTO";
    if (prefs_.delayPick > kDelayPickAuto && prefs_.delayPick <= kMaxDelayPick)
        snprintf(delay, sizeof(delay), "%d", prefs_.delayPick - 1);
    int width = 0, height = 0;
    if (settings_.resolution && settings_.resolution(-1, &width, &height))
        snprintf(resolution, sizeof(resolution), "%dx%d", width, height);
    for (int row = settingsScroll_; row < settingsScroll_ + kSettingsVisible; ++row) {
        const float y = panelY + kPanelPad + 23.0f + (row - settingsScroll_) * kSettingsRowH;
        const bool selected = row == settingsCursor_;
        const bool available = SettingAvailable(kSettingsRowSource[row]);
        if (selected)
            p.Box(TEX_ROW_SEL, panelX + 26.0f, y - 23.0f, panelW - 52.0f, 46.0f,
                  WithAlpha(kWhite, SelectionPulse(frame_)));
        p.Text(labels[row], panelX + 64.0f, y, 0.86f, A_ML,
               !available ? kFaint : selected ? kText : kDim);
        const char* value;
        if (!available) value = "DISABLED ON WINE";
        else if (row == SETTINGS_RESOLUTION) value = resolution;
        else if (row == SETTINGS_ROUTING)
            value = SettingOn(Setting::RelayOnly) ? "RELAY ONLY" : "AUTOMATIC";
        else if (row == SETTINGS_DELAY) value = delay;
        else if (row == SETTINGS_HOTKEYS) value = "CHANGE KEYS";
        else if (const Level level = kSettingsRowLevel[row]; level != Level::Count)
            value = kLevelNames[static_cast<int>(level)][SettingLevel(level)];
        else {
            value = settings_.valueText ? settings_.valueText(kSettingsRowSource[row]) : nullptr;
            // The text filter has no plain "on": it does what Steam is set to.
            if (!value && row == SETTINGS_TEXT_FILTER)
                value = SettingOn(Setting::TextFilter) ? "AUTO" : "OFF";
            if (!value) value = SettingOn(kSettingsRowSource[row]) ? "ON" : "OFF";
        }
        const float valueX = panelX + 660.0f;
        p.TextFit(value, valueX, y, 0.86f, kValueTextWidth, A_MC, available ? kText : kFaint);
        // The resolution and the hotkeys have a list instead of arrows,
        // and a grayed-out row has nothing to change to.
        if (selected && available && row != SETTINGS_RESOLUTION && row != SETTINGS_HOTKEYS)
            DrawValueArrows(p, frame_, valueX, y, kValueArrowSpan);
    }

    if (resolutionOpen_) {
        DrawResolutionList(canvas);
        return nullptr;
    }
    // Three of them name the key that does the same in a match.
    static char statsHelp[128], spectatorHelp[128], scoreHelp[128];
    if (settings_.hotkeyName) {
        const HotkeyName stats = settings_.hotkeyName(Hotkey::NetStats);
        const HotkeyName score = settings_.hotkeyName(Hotkey::ScoreDisplay);
        snprintf(statsHelp, sizeof(statsHelp),
                 "Ping, delay and rollback shown during a match. %s changes it in a match too.",
                 stats.text);
        snprintf(spectatorHelp, sizeof(spectatorHelp),
                 "What is drawn over a match you are watching. %s changes it while watching too.",
                 stats.text);
        snprintf(scoreHelp, sizeof(scoreHelp),
                 "The set score shown at the top while you play. %s changes it in a match too.",
                 score.text);
    }
    const char* const help[SETTINGS_ROWS] = {
        "Choose the game's resolution from the ones your display offers.",
        "Fill the screen, or play in a window.",
        "On makes frame pacing consistent in exchange for adding input lag.",
        "Relay only hides your IP from your opponent. Automatic can be faster.",
        "Set the default delay offered to you before a match.",
        statsHelp, spectatorHelp, scoreHelp,
        "Go to Steam settings->Friends & Chat->Chat Filtering to change.",
        "Displays joinable lobby, and match stats on Discord profile.",
        "Restores the pain sounds from the Xbox 360 version. Ah, ah, DAMMIT.",
        "Sends the game log on exit and the crash log on a crash. Names and Steam IDs are removed.",
        "Choose the keys for Timestone's shortcuts.",
    };
    if (!SettingAvailable(kSettingsRowSource[settingsCursor_]))
        return "Disabled on Wine: the Discord app cannot be reached from Wine or Proton.";
    return help[settingsCursor_];
}

const char* LobbyUi::DrawHotkeys(Canvas& canvas) const
{
    const Painter p(canvas, 1.0f, 0.0f);
    p.Text("KEYBOARD SHORTCUTS", 76.0f, 70.0f, 0.62f, A_ML, kText, FONT_HEADING);

    constexpr float kRowH = 44.0f, kPanelPad = 20.0f;
    constexpr int kRows = kHotkeyCount + 1;
    const float panelX = 170.0f, panelY = 160.0f, panelW = 940.0f;
    p.Box(TEX_PANEL_DARK, panelX, panelY, panelW, 2.0f * kPanelPad + kRows * kRowH);
    for (int row = 0; row < kRows; ++row) {
        const float y = panelY + kPanelPad + (row + 0.5f) * kRowH;
        const bool selected = row == hotkeyCursor_;
        if (selected)
            p.Box(TEX_ROW_SEL, panelX + 26.0f, y - 22.0f, panelW - 52.0f, 44.0f,
                  WithAlpha(kWhite, SelectionPulse(frame_)));
        p.Text(row < kHotkeyCount ? kHotkeyRows[row].label : "RESET TO DEFAULTS",
               panelX + 64.0f, y, 0.82f, A_ML, selected ? kText : kDim);
        if (row == kHotkeyCount) continue;
        const float valueX = panelX + 660.0f;
        if (selected && hotkeyPicking_) {
            p.Text("PRESS A KEY", valueX, y, 0.82f, A_MC, kYellow);
        } else {
            const HotkeyName name = settings_.hotkeyName(static_cast<Hotkey>(row));
            p.TextFit(name.text, valueX, y, 0.82f, kValueTextWidth, A_MC, kText);
        }
    }

    if (hotkeyNote_[0]) return hotkeyNote_;
    if (hotkeyPicking_) return "Press the new key on your keyboard. Esc cancels.";
    return hotkeyCursor_ < kHotkeyCount ? kHotkeyRows[hotkeyCursor_].help
                                        : "Put every shortcut back on its default key.";
}

void LobbyUi::DrawResolutionList(Canvas& canvas) const
{
    const Painter p(canvas, 1.0f, 0.0f);
    p.Fill(0.0f, 0.0f, kScreenW, kScreenH, Color{0.0f, 0.0f, 0.0f, 0.55f});
    const int count = settings_.resolutionCount ? settings_.resolutionCount() : 0;
    const int rows = count < kResolutionRows ? count : kResolutionRows;
    const float w = 440.0f;
    const float h = 136.0f + rows * 44.0f;
    const float x = (kScreenW - w) * 0.5f;
    const float y = (kScreenH - h) * 0.5f - 10.0f;
    p.Box(TEX_PANEL_DARK, x, y, w, h);
    p.Text("RESOLUTION", x + w * 0.5f, y + 40.0f, 0.38f, A_MC, kYellow, FONT_HEADING);

    // Keep the cursor in the middle of the window where the list allows it.
    int first = resolutionCursor_ - rows / 2;
    if (first > count - rows) first = count - rows;
    if (first < 0) first = 0;
    int currentW = 0, currentH = 0;
    settings_.resolution(-1, &currentW, &currentH);
    for (int row = 0; row < rows; ++row) {
        const int index = first + row;
        int width = 0, height = 0;
        if (!settings_.resolution(index, &width, &height)) continue;
        const float rowY = y + 88.0f + row * 44.0f;
        const bool selected = index == resolutionCursor_;
        if (selected)
            p.Box(TEX_ROW_SEL, x + 22.0f, rowY - 24.0f, w - 44.0f, 48.0f,
                  WithAlpha(kWhite, SelectionPulse(frame_)));
        char label[32];
        snprintf(label, sizeof(label), "%dx%d", width, height);
        // The mode in use is cyan, as the track playing is in the music list.
        p.Text(label, x + w * 0.5f, rowY, 0.8f, A_MC,
               width == currentW && height == currentH ? kCyan : selected ? kText : kDim);
    }
    char position[24];
    snprintf(position, sizeof(position), "%d / %d", resolutionCursor_ + 1, count);
    p.Text(position, x + w - 48.0f, y + h - 30.0f, 0.62f, A_MR, kDim);
}

} // namespace lobby
