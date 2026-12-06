// The lobby's REPLAYS screen (top menu): the saved replays, newest first.
// What a replay is and how it is played is replay.cpp's; this lists what the
// ReplaySource hands over and asks it to play or delete one.
#include "lobby_ui.h"
#include "lobby_ui_internal.h"

#include <cstdio>

namespace lobby {

namespace {

constexpr int kReplayRows = 7;
enum ReplayFilter { REPLAYS_ALL, REPLAYS_DESYNC, REPLAYS_CRASH, kReplayFilters };
const char* const kReplayFilterNames[kReplayFilters] = {"ALL", "DESYNCS", "CRASHES"};

bool Passes(const ReplayItem& item, int filter)
{
    return filter == REPLAYS_DESYNC ? item.desync : filter == REPLAYS_CRASH ? item.crash : true;
}

} // namespace

void LobbyUi::RefreshReplays()
{
    replayList_.clear();
    const int count = replays_.refresh ? replays_.refresh() : 0;
    ReplayItem item;
    for (int i = 0; i < count; ++i)
        if (replays_.item && replays_.item(i, &item) && Passes(item, replayFilter_))
            replayList_.push_back(i);
    const int shown = static_cast<int>(replayList_.size());
    if (replayCursor_ >= shown) replayCursor_ = shown > 0 ? shown - 1 : 0;
    if (replayScroll_ > replayCursor_) replayScroll_ = replayCursor_;
}

void LobbyUi::ReturnToReplays()
{
    GoTo(Screen::Replays);
    screenFrame_ = kTransitionFrames; // no slide-in: it was just left
    RefreshReplays();
}

void LobbyUi::DeleteReplay()
{
    if (replayCursor_ < 0 || replayCursor_ >= static_cast<int>(replayList_.size())) return;
    if (!replays_.remove || !replays_.remove(replayList_[replayCursor_]))
        ShowNotice("The replay could not be deleted.");
    RefreshReplays();
}

void LobbyUi::UpdateReplays(const Input& input)
{
    const int count = static_cast<int>(replayList_.size());
    MoveCursor(replayCursor_, count, input, false);
    if (replayCursor_ < replayScroll_) replayScroll_ = replayCursor_;
    if (replayCursor_ >= replayScroll_ + kReplayRows) replayScroll_ = replayCursor_ - kReplayRows + 1;
    if (replayScroll_ < 0) replayScroll_ = 0;

    if (input.cancel) {
        Play(SFX_CANCEL);
        GoTo(Screen::Top);
        return;
    }
    if (input.left || input.right) {
        replayFilter_ = (replayFilter_ + (input.right ? 1 : kReplayFilters - 1)) % kReplayFilters;
        replayCursor_ = replayScroll_ = 0;
        RefreshReplays();
        Play(SFX_MOVE);
        return;
    }
    if (count == 0) return;
    if (input.confirm || input.actionX) {
        Play(SFX_CONFIRM);
        // The flow boots it from here; the list stays up under its notice.
        if (!replays_.play || !replays_.play(replayList_[replayCursor_], input.actionX))
            ShowNotice("This replay could not be opened.");
        return;
    }
    if (input.actionY) {
        confirm_ = Confirm::DeleteReplay;
        confirmCursor_ = 1;
        Play(SFX_CONFIRM);
    }
}

const char* LobbyUi::DrawReplays(Canvas& canvas) const
{
    const float t = EaseOut(screenFrame_ / static_cast<float>(kTransitionFrames));
    const Painter p(canvas, t, (1.0f - t) * 36.0f);

    p.Text("REPLAYS", 76.0f, 70.0f, 0.62f, A_ML, kText, FONT_HEADING);
    // The filter, stepped with left and right.
    for (int i = 0; i < kReplayFilters; ++i)
        p.Label(kReplayFilterNames[i], 900.0f + i * 120.0f, 76.0f, 0.62f, A_MC,
                i == replayFilter_ ? kYellow : kFaint);

    p.Label("PLAYED", 84.0f, 122.0f, 0.6f, A_ML, kYellow);
    p.Label("PLAYER 1", 500.0f, 122.0f, 0.6f, A_MR, kYellow);
    p.Label("PLAYER 2", 780.0f, 122.0f, 0.6f, A_ML, kYellow);
    p.Label("STAGE", 1210.0f, 122.0f, 0.6f, A_MR, kYellow);

    const int count = static_cast<int>(replayList_.size());
    const float rowWidth = kSafeRight - kSafeLeft;
    for (int row = 0; row < kReplayRows; ++row) {
        const int index = replayScroll_ + row;
        if (index >= count) break;
        ReplayItem item = {};
        if (!replays_.item || !replays_.item(replayList_[index], &item)) continue;
        const float y = 178.0f + row * 66.0f;
        const bool selected = index == replayCursor_;

        // The lobby list's row plate; a crash's is red, a desync's amber.
        const Color plate = item.crash
            ? (selected ? Color{0.52f, 0.26f, 0.26f, 0.96f} : Color{0.32f, 0.14f, 0.15f, 0.9f})
            : item.desync
            ? (selected ? Color{0.5f, 0.42f, 0.22f, 0.96f} : Color{0.3f, 0.24f, 0.1f, 0.9f})
            : (selected ? Color{0.42f, 0.44f, 0.5f, 0.96f} : Color{0.2f, 0.22f, 0.28f, 0.9f});
        p.Box(TEX_SLANT_ROW, kSafeLeft, y - 29.0f, rowWidth, 58.0f, plate);
        if (selected) {
            const float pulse = 0.5f + 0.22f * SelectionWave(frame_);
            p.Box(TEX_SLANT_SEL, kSafeLeft, y - 29.0f, rowWidth, 58.0f, WithAlpha(kWhite, pulse));
        }

        char length[16];
        snprintf(length, sizeof(length), "%d:%02d", item.frames / 3600, item.frames / 60 % 60);
        p.Text(item.when, 84.0f, y - 10.0f, 0.56f, A_ML, kText);
        p.Text(length, 84.0f, y + 12.0f, 0.5f, A_ML, kDim);

        // Each player's name and team, facing each other across the "VS".
        for (int team = 0; team < 2; ++team) {
            const float side = team == 0 ? -1.0f : 1.0f;
            const bool won = item.winner == team;
            const float nameY = won ? y - 8.0f : y;
            // A replay does not say who its players were, only their names.
            p.TextFit(ShownName(service_, 0, item.names[team]), 640.0f + side * 140.0f, nameY, 0.7f,
                      220.0f,
                      team == 0 ? A_MR : A_ML, kText);
            if (won)
                p.Text("WIN", 640.0f + side * 140.0f, y + 14.0f, 0.44f, team == 0 ? A_MR : A_ML,
                       kYellow);
            for (int member = 0; member < 3; ++member) {
                const int32_t id = item.chars[team][member];
                if (id < 1 || id > 50) continue;
                // The point character nearest the middle.
                const float x = 640.0f + side * (34.0f + member * 34.0f);
                p.Sprite(CharacterFace(id, item.colors[team][member]), x, y, 32.0f,
                         32.0f * kFaceAspect, kFaceUv, A_MC);
            }
        }
        p.Text("VS", 640.0f, y, 0.46f, A_MC, kFaint);

        const char* stage = roster_.stageName ? roster_.stageName(item.stage) : nullptr;
        const char* tag = item.crash && item.desync ? "DESYNC + CRASH" : item.crash ? "CRASH"
                        : item.desync ? "DESYNC" : item.otherVersion ? "OTHER VERSION" : nullptr;
        p.TextFit(stage ? stage : "", 1210.0f, tag ? y - 10.0f : y, 0.5f, 250.0f, A_MR, kDim);
        if (tag)
            p.Text(tag, 1210.0f, y + 12.0f, 0.46f, A_MR,
                   item.crash ? kRed : item.desync ? kYellow : kFaint);
    }

    if (count == 0) {
        p.Label(replayFilter_ == REPLAYS_ALL ? "No replays yet." : "None of these.", kScreenW * 0.5f,
                340.0f, 1.0f, A_MC);
        if (replayFilter_ == REPLAYS_ALL)
            p.Label("Every online match you play is saved here.", kScreenW * 0.5f, 384.0f, 0.7f,
                    A_MC, kDim);
    } else {
        char page[32];
        snprintf(page, sizeof(page), "%d / %d", replayCursor_ + 1, count);
        p.Label(page, kSafeRight, 640.0f, 0.62f, A_MR, kDim);
    }
    return "Left and right filter the list.";
}

} // namespace lobby
