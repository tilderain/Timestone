# Logs and privacy

Timestone can send logs to its developers to help fix bugs. Nothing is sent
unless you agree.

**When.** Automatic upload is off until you choose SEND LOGS when the lobby
asks; SETTINGS > AUTO UPLOAD LOGS changes it. With it on, the game log is sent
when you close the game and the crash log if the game crashes. Otherwise a log
is sent only when you press Send Log to Developer in the Esc menu, or say yes
to the question after a crash.

**What.** A copy of the log with player and lobby names, Steam IDs, IP
addresses and personal folder names removed. What remains is what the game
did, your PC's hardware, the overlays loaded into the game and, for a crash,
the game's memory at the crash. Removal is automatic and can miss something;
the copy that was sent is saved next to the log as `Timestone.sanitized.log`
so you can read it. Each upload carries a random install ID
(`[Diagnostics] InstallId` in `Timestone.ini`), not derived from your Steam
account.

**Who.** Only the mod's developers can read uploads. They are used to fix
bugs and are not shared with anyone else.

**How long.** Uploads are deleted after 30 days.

**Deleting yours.** Send your `InstallId` to a developer on the Timestone
Discord or open an issue at
https://github.com/tilderain/UMVC3Rollback/issues.
