# Discord rich presence

Timestone can show what you are doing on your Discord profile: the lobby you
are in, whether a set is being played, who you are playing, both teams, the
score and how long the match has run. Public rooms with a free seat also get a
**Join** button.

It talks to the Discord **desktop** app over its local pipe. There is no SDK
DLL, no sign-in and no server involved. It is on by default; turned off,
Timestone does not look for Discord at all: no pipe, no registry, no process
list.

## Turning it on and off

It is on by default on Windows. Under Wine or Proton both switches are shown
grayed out with a "disabled on Wine" note (see Linux and Proton below).

- Online lobby → SETTINGS → **DISCORD RICH PRESENCE**, ON or OFF.
- Launcher (`-launcher`) → Settings → **Show on Discord status (lobby,
  opponent, match time)**, below the Steam routing option. Pressing Save
  without changing the box saves nothing.

`Timestone.ini`, beside `umvc3.exe`:

```ini
[Discord]
ShowDiscordStatus=1
```

`ShowDiscordStatus`: `0` is **Off**: no pipe is opened and nothing is sent.
Anything else, or a missing key, is **On**. If Discord refuses the status,
turning it off and on again retries.

The choice is saved immediately. Turning it off clears the activity within a
second, stops the worker and removes the Join protocol (below); turning it on
again starts it.

## What it publishes

| Where | Details | State |
|---|---|---|
| Online lobby, no room | In Menus | — |
| In a room | Lobby: `<name>` | Connected / Seated P`<n>` / Queued (#`<n>`) / Starting a match |
| Playing a room match | `<wins>`-`<losses>` (FT`<n>`) · `<your team>` | vs `<opponent>`: `<their team>`, with a match timer |
| Watching a room match | Watching a game | `<player 1>` vs `<player 2>` |
| In the game's main menu | In Menus | — |
| Launcher training | Training | — |
| Launcher two-window training | Training | — |
| Launcher direct IP match | Playing: versus | with a match timer |

A match is laid out to fit Discord's card (about 50 characters a line)
without "...": the teams use short names (Doom, Cap, Wright, Joe, Shuma,
Rocket, Strange, Ammy) and the opponent's name is cut at 16 characters.

Teams are the ones actually being played, so a member left to chance shows
the character the launch drew for it.

A **Join lobby** button appears only for a room that is public (neither
invitation-only nor friends-only) and has a free seat. It is a link, not
Discord's built-in Join: it opens `https://hero.rehab/join#<lobby>`, the same
link as Copy Lobby Link, whose page hands off to Steam, so Steam starts the
game if it is not running.
Private and friends-only rooms publish neither the button nor the room id.

Not published, by design: Discord's built-in Join with a join secret (the two
cannot be shown together, and a secret can only be delivered to a game that is
already running on the clicking player's PC), character portraits or other
Capcom art, and anything about your Steam account beyond the persona name other
players already see in the room.

## Join, and what it can and cannot do

The button needs nothing but Steam on the other player's side: no Timestone
running, no Discord presence, no particular device. They still need Timestone
installed to actually play a room.

The plugin still writes `HKCU\Software\Classes\discord-1544202390536982610`,
pointing at `steam://rungameid/357190`, left over from Discord's own Join. The
button does not use it, and with no join secret published Discord shows neither
Join nor Ask to Join. Turning the status off in a settings menu deletes that
key; editing `ShowDiscordStatus=0` by hand does not, until the next time it is
turned off in a menu.

The link carries the room: the page joins it directly, whether or not the game
was already running.

## Linux and Proton

The pipe lives on the same machine as the Discord client, and under Wine or
Proton the game sees a Windows prefix with no Discord. The plugin detects Wine
and grays the setting out there (DISABLED ON WINE in the lobby, a disabled
checkbox in the launcher); presence never starts, whatever the ini says.
