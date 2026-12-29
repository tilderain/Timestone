# Logs and privacy

Timestone can send logs to its developers to help fix bugs. Nothing is sent
unless you agree.

**When.** Automatic upload is off until you choose SEND LOGS when the lobby
asks; SETTINGS > AUTO UPLOAD LOGS changes it. With it on, the game log is sent
when you close the game, the crash log if the game crashes (with the replay of
the netplay game the crash ended), and the replay of a netplay game that
desyncs when that game ends. Otherwise a log is sent only
when you press Send Log to Developer in the Esc menu, or say yes to the
question after a crash (which sends the crash log and that game's replay).

**What.** A copy of the log with player and lobby names, Steam IDs, IP
addresses and personal folder names removed. What remains is what the game
did, your PC's hardware and monitors, the overlays loaded into the game, the names
of programs with a window over the game as a netplay game ends and, for a crash,
the game's memory at the crash. That includes game stats for netplay games:
the teams and stage picked, and how each game ended (which side won, or that
it was left, restarted or disconnected). To see exactly what was sent, open
`Timestone.sanitized.log` in the game folder. The replay of a desynced or
crashed game is the file kept in `TimestoneReplays` (its name ends in
`_DESYNC` or `_CRASH`) with both player names blanked: the teams and stage,
both players' button inputs, and the rollbacks and checksums of your side. Each upload carries a random ID
(`[Diagnostics] InstallId` in `Timestone.ini`).

**Who.** Only the mod's developers can read uploads. They are used to fix
bugs and to gather game stats, and developers may use AI tools to help analyze them. They are not
shared with anyone else.

**How long.** Uploads are deleted from the server after 30 days. Developers
may keep copies longer to fix bugs.

**Deleting yours.** Send your `InstallId` to a developer on the Timestone
Discord, or add `rain3321` on Discord.
