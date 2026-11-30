#pragma once

void GameUI_SetWaitingForOpponent(bool active);
void GameUI_SetBattlePaused(bool paused);
void GameUI_TryShowOpponentDisconnected();
void GameUI_ResetOpponentDisconnectedPopup();
void GameUI_DrawOpponentDisconnectedFallback(bool visible);
